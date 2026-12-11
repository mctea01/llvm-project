//===- Builder.cpp - NMAKE dependency evaluation and command execution ----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Builds the dependency graph of the requested targets, decides which targets
// are out of date and runs their commands. Commands of one target always run
// in order; with /J N up to N targets build at the same time and each job's
// output is printed as a unit when it finishes. Batch-mode rules collect all
// out-of-date targets that are ready and run them in as few invocations as
// the job limit allows.
//
//===----------------------------------------------------------------------===//

#include "NMake.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/raw_ostream.h"
#include <thread>

using namespace llvm;

namespace nmake {

int Builder::resolve(const std::string &Name, const std::string &From) {
  std::string Key = targetKey(Name);
  auto It = NodeIndex.find(Key);
  if (It != NodeIndex.end()) {
    if (Nodes[It->second].St == Node::Visiting)
      fatal("", 1071,
            "cycle in dependency tree for target '" + unquote(Name) + "'");
    return It->second;
  }
  int Idx = (int)Nodes.size();
  NodeIndex[Key] = Idx;
  Nodes.emplace_back();
  Nodes[Idx].Name = unquote(Name);
  Nodes[Idx].St = Node::Visiting;
  Target *T = MF.findTarget(Name);
  Nodes[Idx].T = T;

  std::vector<std::string> Deps;
  std::set<std::string> Seen;
  if (T) {
    for (const Block &B : T->Blocks) {
      for (const std::string &D : B.Deps)
        if (Seen.insert(targetKey(D)).second)
          Deps.push_back(D);
    }
  }
  // The inferred source is a dependent even when the target has its own
  // commands; those commands then run instead of the rule's.
  if (!(T && T->DoubleColon)) {
    int MaxRank = 1 << 30;
    for (const std::string &D : Deps) {
      int R = MF.suffixRank(extensionOf(D));
      if (R >= 0 && R < MaxRank)
        MaxRank = R;
    }
    std::string Src;
    if (const InferenceRule *R = MF.findRule(Nodes[Idx].Name, &Src, MaxRank)) {
      Nodes[Idx].Rule = R;
      Nodes[Idx].Inferred = Src;
      if (Seen.insert(targetKey(Src)).second)
        Deps.insert(Deps.begin(), Src);
    }
  }
  for (const std::string &D : Deps) {
    int DI = resolve(D, Nodes[Idx].Name);
    Nodes[Idx].Deps.push_back(DI);
    Nodes[DI].Parents.push_back(Idx);
  }
  Nodes[Idx].Pending = (int)Nodes[Idx].Deps.size();
  Nodes[Idx].St = Node::Waiting;
  if (Nodes[Idx].Pending == 0)
    Ready.push_back(Idx);
  (void)From;
  return Idx;
}

static std::string formatTime(const std::optional<TimePoint> &T) {
  if (!T)
    return "(target does not exist)";
  std::string S;
  raw_string_ostream OS(S);
  OS << *T;
  return S;
}

bool Builder::outOfDate(Node &Nd, const std::vector<int> &Deps,
                        std::vector<std::string> &Newer) {
  bool OOD = false;
  for (int D : Deps) {
    Node &Dep = Nodes[D];
    bool N = Opts.BuildAll || !Nd.Exists || Dep.Rebuilt ||
             Dep.Time > Nd.Time ||
             (Opts.BuildIfEqual && Dep.Time == Nd.Time);
    if (N) {
      Newer.push_back(Dep.Name);
      OOD = true;
    }
  }
  if (!Nd.Exists || Opts.BuildAll)
    OOD = true;
  return OOD;
}

static size_t findInlineMarker(const std::string &S, size_t From) {
  return S.find("<<", From);
}

// File macros name files as written in the dependency, so a name with
// spaces keeps its quotes when it reaches a command.
static std::string commandName(const std::string &Name) {
  if (Name.find_first_of(" \t") == std::string::npos ||
      (Name.size() >= 2 && Name.front() == '"' && Name.back() == '"'))
    return Name;
  return "\"" + Name + "\"";
}

void Builder::addCommands(Job &J, const std::vector<Command> &Cmds,
                          FileMacros &Plain) {
  FileMacros FM;
  FM.Target = commandName(Plain.Target);
  for (const std::string &S : Plain.All)
    FM.All.push_back(commandName(S));
  for (const std::string &S : Plain.Newer)
    FM.Newer.push_back(commandName(S));
  for (const std::string &S : Plain.Inferred)
    FM.Inferred.push_back(commandName(S));
  for (const Command &C : Cmds) {
    StringRef Rest = C.Text;
    bool Echo = true, Ignore = false, Repeat = false;
    int MaxOk = -1;
    while (true) {
      Rest = Rest.ltrim(" \t");
      if (Rest.consume_front("@")) {
        Echo = false;
      } else if (Rest.consume_front("!")) {
        Repeat = true;
      } else if (Rest.consume_front("-")) {
        Ignore = true;
        size_t E = 0;
        while (E < Rest.size() && isDigit(Rest[E]))
          ++E;
        if (E) {
          MaxOk = std::stoi(Rest.substr(0, E).str());
          Rest = Rest.drop_front(E);
        }
      } else {
        break;
      }
    }

    auto Emit = [&](const FileMacros &F) {
      // In a command NMAKE turns %% into a single %, so a makefile can write
      // "for %%V in (...)" for cmd.exe.
      std::string Text;
      {
        std::string E = MF.expand(Rest, &F);
        for (size_t I = 0; I < E.size(); ++I) {
          Text += E[I];
          if (E[I] == '%' && I + 1 < E.size() && E[I + 1] == '%')
            ++I;
        }
      }
      std::vector<JobCommand::InlineOut> Inlines;
      size_t Pos = 0;
      for (const InlineFile &IF : C.Inlines) {
        Pos = findInlineMarker(Text, Pos);
        if (Pos == std::string::npos)
          break;
        size_t E = inlineNameEnd(Text, Pos + 2);
        std::string Ref = Text.substr(Pos + 2, E - Pos - 2);
        std::string Path = unquote(Ref);
        if (Path.empty()) {
          Path = tempFile("nm", "tmp");
          // The generated name lives in TEMP, which may contain spaces.
          Ref = Path.find_first_of(" \t") == std::string::npos
                    ? Path
                    : "\"" + Path + "\"";
        }
        std::string Content;
        for (const std::string &L : IF.Lines)
          Content += MF.expand(L, &F) + "\n";
        // Absolute paths are known now; relative ones are recorded for
        // deletion once runJob resolves them against the job's directory.
        if (!IF.Keep && sys::path::is_absolute(Path))
          J.TempFiles.push_back(Path);
        Inlines.push_back({Path, Content, !IF.Keep});
        Text.replace(Pos, E - Pos, Ref);
        Pos += Ref.size();
      }
      if (StringRef(Text).trim().empty())
        return;
      JobCommand JC;
      JC.Text = Text;
      JC.Echo = Echo && !Opts.Silent && !MF.SilentAll;
      JC.IgnoreError = Ignore || Opts.IgnoreErrors || MF.IgnoreAll;
      JC.MaxOk = Ignore ? MaxOk : -1;
      JC.Inlines = std::move(Inlines);
      J.Commands.push_back(std::move(JC));
    };

    bool UsesAll = Rest.contains("$**") || Rest.contains("$(**");
    bool UsesNewer = Rest.contains("$?") || Rest.contains("$(?");
    if (Repeat && (UsesAll || UsesNewer)) {
      for (const std::string &Item : UsesAll ? FM.All : FM.Newer) {
        FileMacros F = FM;
        if (UsesAll)
          F.All = {Item};
        if (UsesNewer)
          F.Newer = {Item};
        Emit(F);
      }
    } else {
      Emit(FM);
    }
  }
}

bool Builder::touch(const std::string &Name) {
  int FD;
  if (sys::fs::openFileForWrite(Name, FD, sys::fs::CD_OpenAlways,
                                sys::fs::OF_Append)) {
    error("", 1078, "cannot touch '" + Name + "'");
    return false;
  }
  std::error_code EC = sys::fs::setLastAccessAndModificationTime(
      FD, std::chrono::system_clock::now());
  sys::Process::SafelyCloseFileDescriptor(FD);
  if (EC) {
    error("", 1078, "cannot touch '" + Name + "'");
    return false;
  }
  return true;
}

void Builder::evaluate(int N) {
  Node &Nd = Nodes[N];
  for (int D : Nd.Deps)
    if (Nodes[D].St == Node::Failed) {
      finish(N, false, false);
      return;
    }
  std::optional<TimePoint> FT = fileTime(Nd.Name);
  Nd.Exists = FT.has_value();
  Nd.Time = FT ? *FT : TimePoint();
  if (Opts.ShowTimes)
    outs() << "  " << formatTime(FT) << "  " << Nd.Name << "\n";

  Target *T = Nd.T;
  if ((!T || T->Blocks.empty()) && !Nd.Rule) {
    if (!Nd.Exists) {
      error("", 1073, "don't know how to make '" + Nd.Name + "'");
      finish(N, false, false);
      return;
    }
    finish(N, true, false);
    return;
  }

  auto J = std::make_unique<Job>();
  J->Nodes.push_back(N);
  bool AnyOOD = false;

  if (T && T->DoubleColon) {
    if (!Opts.Question && !Opts.Touch && deferForBatches(N))
      return;
    for (const Block &B : T->Blocks) {
      std::vector<int> Deps;
      for (const std::string &D : B.Deps)
        Deps.push_back(NodeIndex[targetKey(D)]);
      std::vector<std::string> Newer;
      if (!outOfDate(Nodes[N], Deps, Newer))
        continue;
      AnyOOD = true;
      FileMacros FM;
      FM.Target = Nodes[N].Name;
      for (int D : Deps)
        FM.All.push_back(Nodes[D].Name);
      FM.Newer = Newer;
      if (!Opts.Question && !Opts.Touch)
        addCommands(*J, B.Commands, FM);
    }
  } else {
    const std::vector<Command> *Cmds = nullptr;
    if (T) {
      for (const Block &B : T->Blocks) {
        if (B.Commands.empty())
          continue;
        if (Cmds)
          warning(B.Where, 4004, "too many rules for target '" + Nd.Name +
                                     "'");
        else
          Cmds = &B.Commands;
      }
    }
    bool ByRule = false;
    if (!Cmds && Nd.Rule) {
      Cmds = &Nd.Rule->Commands;
      ByRule = true;
    }
    std::vector<std::string> Newer;
    AnyOOD = outOfDate(Nodes[N], Nodes[N].Deps, Newer);
    if (AnyOOD && Cmds && !Opts.Question && !Opts.Touch) {
      if (ByRule && Nd.Rule->Batch && !Opts.NoBatch) {
        AnyOutOfDate = true;
        Nodes[N].St = Node::Pooled;
        Pools[Nd.Rule].push_back(N);
        return;
      }
      if (deferForBatches(N))
        return;
      FileMacros FM;
      FM.Target = Nodes[N].Name;
      for (int D : Nodes[N].Deps)
        FM.All.push_back(Nodes[D].Name);
      FM.Newer = Newer;
      if (!Nodes[N].Inferred.empty())
        FM.Inferred.push_back(Nodes[N].Inferred);
      addCommands(*J, *Cmds, FM);
    } else if (AnyOOD && !Cmds && !Nodes[N].Exists && !T) {
      error("", 1073, "don't know how to make '" + Nodes[N].Name + "'");
      finish(N, false, false);
      return;
    }
  }

  if (!AnyOOD) {
    finish(N, true, false);
    return;
  }
  AnyOutOfDate = true;
  if (Opts.Touch) {
    if (!Opts.Silent)
      outs() << "\ttouch " << Nodes[N].Name << "\n";
    bool Ok = Opts.DryRun || touch(Nodes[N].Name);
    finish(N, Ok, true);
    return;
  }
  if (J->Commands.empty() && J->TempFiles.empty() && J->Output.empty()) {
    finish(N, true, true);
    return;
  }
  Nodes[N].St = Node::Running;
  startJob(std::move(J));
}

// Serial builds keep NMAKE's order: pending batches run, and must succeed,
// before any other command. Start them and evaluate N again once they are
// done; if one fails the build stops and N never runs.
bool Builder::deferForBatches(int N) {
  if (Opts.Jobs > 1 || Pools.empty())
    return false;
  flushBatches();
  Ready.push_front(N);
  return true;
}

void Builder::finish(int N, bool Ok, bool Rebuilt) {
  Node &Nd = Nodes[N];
  Nd.St = Ok ? Node::Done : Node::Failed;
  Nd.Rebuilt = Rebuilt;
  if (Rebuilt) {
    std::optional<TimePoint> FT = fileTime(Nd.Name);
    Nd.Exists = FT.has_value();
    Nd.Time = FT ? *FT : std::chrono::system_clock::now();
  }
  if (!Ok) {
    AnyFailed = true;
    if (!Opts.KeepGoing)
      Stopping = true;
  }
  for (int P : Nd.Parents)
    if (--Nodes[P].Pending == 0 && Nodes[P].St == Node::Waiting)
      Ready.push_front(P); // depth first, like a serial NMAKE
}

void Builder::startJob(std::unique_ptr<Job> J) {
  J->Env = Env;
  std::lock_guard<std::mutex> L(Mu);
  Queue.push_back(std::move(J));
  WorkCV.notify_one();
}

void Builder::flushBatches() {
  auto Pools2 = std::move(Pools);
  Pools.clear();
  for (auto &P : Pools2) {
    const InferenceRule *R = P.first;
    std::vector<int> &Members = P.second;
    size_t Chunks = std::max<size_t>(1, std::min<size_t>(Opts.Jobs,
                                                         Members.size()));
    size_t Per = (Members.size() + Chunks - 1) / Chunks;
    for (size_t I = 0; I < Members.size(); I += Per) {
      auto J = std::make_unique<Job>();
      FileMacros FM;
      for (size_t K = I; K < std::min(Members.size(), I + Per); ++K) {
        int N = Members[K];
        J->Nodes.push_back(N);
        Nodes[N].St = Node::Running;
        FM.Inferred.push_back(Nodes[N].Inferred);
      }
      FM.Target = Nodes[J->Nodes.front()].Name;
      FM.All = FM.Inferred;
      FM.Newer = FM.Inferred;
      addCommands(*J, R->Commands, FM);
      if (J->Commands.empty()) {
        for (int N : J->Nodes)
          finish(N, true, true);
        continue;
      }
      startJob(std::move(J));
    }
  }
}

static bool sameEnvName(StringRef A, StringRef B) {
#ifdef _WIN32
  return A.equals_insensitive(B);
#else
  return A == B;
#endif
}

// After expansion cmd.exe removes the ^ escape outside double quotes.
static std::string removeCarets(StringRef V) {
  std::string Out;
  bool InQuote = false;
  for (size_t I = 0; I < V.size(); ++I) {
    if (V[I] == '"')
      InQuote = !InQuote;
    if (V[I] == '^' && !InQuote) {
      if (I + 1 < V.size())
        Out += V[++I];
      continue;
    }
    Out += V[I];
  }
  return Out;
}

// cmd.exe expands %NAME% in set before storing the value; do the same for
// the set that runs inside NMAKE. Unknown names stay as written.
static std::string expandEnvRefs(StringRef V,
                                 const std::vector<std::string> &Env) {
  std::string Out;
  while (!V.empty()) {
    size_t A = V.find('%');
    size_t B = A == StringRef::npos ? StringRef::npos : V.find('%', A + 1);
    if (B == StringRef::npos) {
      Out += V.str();
      break;
    }
    StringRef Name = V.slice(A + 1, B);
    const std::string *Hit = nullptr;
    if (!Name.empty())
      for (const std::string &E : Env)
        if (sameEnvName(StringRef(E).split('=').first, Name))
          Hit = &E;
    Out += V.take_front(A).str();
    if (Hit) {
      Out += StringRef(*Hit).split('=').second.str();
      V = V.drop_front(B + 1);
    } else {
      Out += "%";
      V = V.drop_front(A + 1);
    }
  }
  return Out;
}

// An unquoted, unescaped & | < or > needs the shell.
static bool hasShellOperator(StringRef S) {
  bool InQuote = false;
  for (size_t I = 0; I < S.size(); ++I) {
    char C = S[I];
    if (C == '"')
      InQuote = !InQuote;
    else if (InQuote)
      continue;
    else if (C == '^')
      ++I;
    else if (C == '&' || C == '|' || C == '<' || C == '>')
      return true;
  }
  return false;
}

static std::string toHex(int V) {
  std::string S;
  raw_string_ostream OS(S);
  OS << format_hex((unsigned)V, 0);
  return S;
}

void Builder::runJob(Job &J) {
  bool Capture = Opts.Jobs > 1;
  std::string Dir = Cwd;
  std::vector<std::string> &JobEnv = J.Env;
  auto Print = [&](const std::string &S, bool Err) {
    if (Capture) {
      J.Output += S;
      return;
    }
    std::lock_guard<std::mutex> L(Mu);
    if (Err) {
      outs().flush();
      errs() << S;
      errs().flush();
    } else {
      outs() << S;
      outs().flush();
    }
  };
  if (!Capture && !J.Output.empty()) {
    Print(J.Output, false);
    J.Output.clear();
  }

  for (const JobCommand &C : J.Commands) {
    if (C.Echo || Opts.DryRun)
      Print("\t" + C.Text + "\n", false);
    for (const JobCommand::InlineOut &IF : C.Inlines) {
      if (Opts.DumpInline)
        Print(IF.Path + " :\n" + IF.Content, false);
      if (Opts.DryRun)
        continue;
      // A relative name refers to the job's directory after any cd.
      std::string Path = IF.Path;
      if (!sys::path::is_absolute(Path)) {
        SmallString<256> Abs(Path);
        sys::path::make_absolute(Dir, Abs);
        Path = std::string(Abs);
        if (IF.Temp)
          J.TempFiles.push_back(Path);
      }
      std::error_code EC;
      raw_fd_ostream F(Path, EC, sys::fs::OF_Text);
      if (EC) {
        Print("NMAKE : fatal error U1007: cannot create inline file '" +
                  IF.Path + "' : " + EC.message() + "\n",
              true);
        J.Ok = false;
        break;
      }
      F << IF.Content;
    }
    if (!J.Ok)
      break;
    if (Opts.DryRun)
      continue;

// Built-in commands that change the state of later commands in the same
    // description block.
    StringRef T = StringRef(C.Text).trim();
    StringRef First = T.take_until([](char Ch) { return Ch == ' ' || Ch == '\t'; });
    StringRef Arg = T.drop_front(First.size()).trim();
    if (!hasShellOperator(T)) {
      if ((First.equals_insensitive("cd") || First.equals_insensitive("chdir")) &&
          !Arg.empty()) {
        if (Arg.starts_with_insensitive("/d "))
          Arg = Arg.drop_front(3).trim();
        std::string NewDir = unquote(Arg);
        SmallString<256> Abs(NewDir);
        if (!sys::path::is_absolute(Abs)) {
          Abs = Dir;
          sys::path::append(Abs, NewDir);
        }
        sys::path::remove_dots(Abs, true);
        if (sys::fs::is_directory(Abs)) {
          Dir = std::string(Abs);
          continue;
        }
      }
#ifdef _WIN32
      if (T.size() == 2 && isAlpha(T[0]) && T[1] == ':') {
        Dir = T.str() + "\\";
        continue;
      }
#endif
      // set /a and set /p have their own syntax; cmd.exe runs those.
      if (First.equals_insensitive("set") && Arg.contains('=') &&
          !Arg.starts_with("/")) {
        // set "NAME=value": cmd.exe takes the text between the first and the
        // last quote and ignores anything after the last one.
        if (Arg.front() == '"') {
          size_t Last = Arg.rfind('"');
          Arg = Last > 0 ? Arg.slice(1, Last) : Arg.drop_front();
        }
        size_t Eq = Arg.find('=');
        std::string Name = Arg.substr(0, Eq).trim().str();
        std::string Val =
            removeCarets(expandEnvRefs(Arg.substr(Eq + 1), JobEnv));
        bool Found = false;
        for (std::string &E : JobEnv) {
          StringRef EN = StringRef(E).split('=').first;
#ifdef _WIN32
          bool Same = EN.equals_insensitive(Name);
#else
          bool Same = EN == Name;
#endif
          if (Same) {
            E = Name + "=" + Val;
            Found = true;
          }
        }
        if (!Found)
          JobEnv.push_back(Name + "=" + Val);
        if (Val.empty())
          llvm::erase_if(JobEnv, [&](const std::string &E) {
            return StringRef(E).split('=').first.equals_insensitive(Name);
          });
        J.EnvChanged = true;
        continue;
      }
    }

    std::string OutFile = Capture ? tempFile("nmout", "txt") : "";
    int Status = runShell(C.Text, Dir == Cwd ? "" : Dir, JobEnv, OutFile);
    if (Capture) {
      if (auto Buf = MemoryBuffer::getFile(OutFile))
        J.Output += (*Buf)->getBuffer().str();
      sys::fs::remove(OutFile);
    }
    if (Status == 0)
      continue;
    if (Status < 0) {
      Print("NMAKE : fatal error U1045: spawn failed for '" + C.Text + "'\n",
            true);
      J.Ok = false;
      break;
    }
    if (C.IgnoreError && (C.MaxOk < 0 || Status <= C.MaxOk))
      continue;
    Print(std::string("NMAKE : ") +
              (Opts.KeepGoing ? "error" : "fatal error") + " U1077: '" +
              C.Text + "' : return code '" + toHex(Status) + "'\n",
          true);
    J.Ok = false;
    break;
  }
}

void Builder::worker() {
  while (true) {
    std::unique_ptr<Job> J;
    {
      std::unique_lock<std::mutex> L(Mu);
      WorkCV.wait(L, [&] { return Shutdown || !Queue.empty(); });
      if (Queue.empty())
        return;
      J = std::move(Queue.front());
      Queue.pop_front();
      ++Running;
    }
    runJob(*J);
    {
      std::lock_guard<std::mutex> L(Mu);
      --Running;
      Finished.push_back(std::move(J));
    }
    DoneCV.notify_one();
  }
}

void Builder::complete(Job &J) {
  // NMAKE runs set in its own process, so later targets see the change.
  // Parallel jobs that change it apply in the order they finish.
  if (J.EnvChanged)
    Env = std::move(J.Env);
  // Temporary inline files live for the whole session, so later targets may
  // reuse them; run() deletes them at the end.
  SessionTemps.insert(SessionTemps.end(), J.TempFiles.begin(),
                      J.TempFiles.end());
  if (!J.Output.empty()) {
    outs() << J.Output;
    outs().flush();
  }
  for (int N : J.Nodes)
    finish(N, J.Ok, true);
}

std::vector<std::string> Builder::buildEnvironment() const {
  std::vector<std::string> Out;
  std::set<std::string> Done;
  for (const std::string &E : environmentStrings()) {
    size_t Eq = E.find('=', 1);
    if (Eq == std::string::npos || E[0] == '=') {
      Out.push_back(E);
      continue;
    }
    std::string Name = E.substr(0, Eq);
    std::string Upper = StringRef(Name).upper();
    if (Upper == "MAKEFLAGS")
      continue;
    if (MF.EnvNames.count(Upper)) {
      Done.insert(Upper);
      if (!MF.getMacro(Upper))
        continue;
      Out.push_back(Name + "=" + MF.lookup(Upper, nullptr, 0));
      continue;
    }
    Out.push_back(E);
  }
  // Recursive sessions inherit command-line macros, including ones that
  // were not in the environment.
  for (const auto &P : Opts.CmdMacros) {
    std::string Key = StringRef(P.first).upper();
    if (Key == "MAKEFLAGS" || Done.count(Key) || !MF.getMacro(P.first))
      continue;
    bool Present = false;
    for (const std::string &E : Out) {
      StringRef N = StringRef(E).split('=').first;
#ifdef _WIN32
      Present = N.equals_insensitive(P.first);
#else
      Present = N == P.first;
#endif
      if (Present)
        break;
    }
    if (Present)
      continue;
    Done.insert(Key);
    Out.push_back(P.first + "=" + MF.lookup(P.first, nullptr, 0));
  }
  Out.push_back("MAKEFLAGS=" + Opts.makeFlags());
  return Out;
}

int Builder::run() {
  std::vector<std::string> Tops = Opts.Targets;
  if (Tops.empty()) {
    if (MF.FirstTarget.empty())
      fatal("", 1064, "MAKEFILE not found and no target specified");
    Tops.push_back(MF.FirstTarget);
  }
  std::vector<int> TopIdx;
  for (const std::string &Name : Tops) {
    int N = resolve(Name, "");
    Nodes[N].Top = true;
    TopIdx.push_back(N);
  }

  SmallString<256> C;
  sys::fs::current_path(C);
  Cwd = std::string(C);
  Env = buildEnvironment();

  std::vector<std::thread> Workers;
  unsigned NW = std::max(1u, Opts.Jobs);
  for (unsigned I = 0; I < NW; ++I)
    Workers.emplace_back([this] { worker(); });

  while (true) {
    auto Busy = [&] {
      std::lock_guard<std::mutex> L(Mu);
      return Running + (unsigned)Queue.size() + (unsigned)Finished.size();
    };
    // Evaluate only while a worker is free, so a failing command stops the
    // build before later targets start.
    while (!Ready.empty() && !Stopping && Busy() < NW) {
      int N = Ready.front();
      Ready.pop_front();
      if (Nodes[N].St == Node::Waiting)
        evaluate(N);
    }
    std::deque<std::unique_ptr<Job>> Done;
    {
      std::lock_guard<std::mutex> L(Mu);
      Done.swap(Finished);
    }
    for (auto &J : Done)
      complete(*J);
    if (!Done.empty())
      continue;
    unsigned NowBusy = Busy();
    if (!Ready.empty() && !Stopping && NowBusy < NW)
      continue;
    if (!Pools.empty() && !Stopping && NowBusy < NW) {
      flushBatches();
      continue;
    }
    if (NowBusy == 0)
      break;
    std::unique_lock<std::mutex> L(Mu);
    DoneCV.wait(L, [&] { return !Finished.empty(); });
  }

  {
    std::lock_guard<std::mutex> L(Mu);
    Shutdown = true;
  }
  WorkCV.notify_all();
  for (std::thread &W : Workers)
    W.join();
  for (const std::string &F : SessionTemps)
    sys::fs::remove(F);

  if (!Stopping && !Opts.Question)
    for (int N : TopIdx)
      if (Nodes[N].St == Node::Done && !Nodes[N].Rebuilt && Nodes[N].Exists &&
          !Opts.Quiet)
        outs() << "'" << Nodes[N].Name << "' is up-to-date\n";
  outs().flush();

  if (AnyFailed) {
    if (!Opts.KeepGoing) {
      errs() << "Stop.\n";
      return 2;
    }
    return 1;
  }
  if (Opts.Question && AnyOutOfDate)
    return 1;
  return 0;
}

} // namespace nmake
