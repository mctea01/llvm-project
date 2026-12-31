//===- llvm-posix-utils.cpp - make, a POSIX shell and utilities -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Runs GNUmakefiles without GNU make, a shell or Unix utilities.  Recipes and
// $(shell ...) go to a POSIX shell interpreter in this process (Shell.h) with
// the common utilities built in.
//
// The first argument names the tool: "llvm-posix-utils sed ...".  Under the
// name of a tool, for example "sh" or "sed", the program is that tool, and
// under any other name, such as "llvm-gmake", it is make.  There "llvm-gmake
// --applet NAME ARGS..." runs another tool.
//
//===----------------------------------------------------------------------===//

#include "Make.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/raw_ostream.h"
#ifndef _WIN32
#include <csignal>
#include <unistd.h>
#endif

using namespace llvm;

namespace gmake {

/// The name in messages.
static std::string programName() {
  std::string Name = sys::path::stem(SelfArgv0).str();
  return Name.empty() || isCollection(Name) || findApplet(Name) ? "make" : Name;
}

static const char MakeUsage[] =
    "OVERVIEW: GNU make compatible program maintenance utility with a "
    "built-in POSIX shell\n\n"
    "USAGE: %s [options] [target...] [NAME=value...]\n\n"
    "OPTIONS:\n"
    "  -f FILE, --file=FILE       read FILE as a makefile\n"
    "  -C DIR, --directory=DIR    change to DIR first\n"
    "  -j [N], --jobs[=N]         run N recipes at once\n"
    "  -k, --keep-going           go on after an error\n"
    "  -l [N], --load-average[=N] start no more recipes at a load above N\n"
    "  -L, --check-symlink-times  use the times of links as well\n"
    "  -O [TYPE], --output-sync[=none|line|target|recurse]\n"
    "  -n, --dry-run              print the recipes without running them\n"
    "  -s, --silent               do not print the recipes\n"
    "  -B, --always-make          take every target as out of date\n"
    "  -e, --environment-overrides\n"
    "  -i, --ignore-errors\n"
    "  -I DIR, --include-dir=DIR\n"
    "  -o FILE, --old-file=FILE\n"
    "  -p, --print-data-base\n"
    "  -q, --question\n"
    "  -r, --no-builtin-rules\n"
    "  -R, --no-builtin-variables\n"
    "  -t, --touch\n"
    "  -d, --debug[=a,b,i,j,m,n,p,v,w], --trace\n"
    "  --shuffle[=reverse|none|random|SEED]\n"
    "  --eval=TEXT                read TEXT as a makefile first\n"
    "  -w, --print-directory, --no-print-directory\n"
    "  -W FILE, --what-if=FILE\n"
    "  --warn-undefined-variables\n"
    "  --applet NAME [ARGS...]    run a built-in utility or sh\n"
    "  --list-applets\n"
    "  -v, --version\n";

/// Takes over Args; FromEnv is set for MAKEFLAGS.
static bool parseArgs(const Strings &Args, MakeOptions &O, Strings &Dirs,
                      bool FromEnv) {
  static const std::pair<const char *, const char *> Long[] = {
      {"file", "f:"},
      {"makefile", "f:"},
      {"directory", "C:"},
      {"jobs", "j?"},
      {"keep-going", "k"},
      {"no-keep-going", "S"},
      {"stop", "S"},
      {"dry-run", "n"},
      {"just-print", "n"},
      {"recon", "n"},
      {"silent", "s"},
      {"quiet", "s"},
      {"no-silent", "\1"},
      {"always-make", "B"},
      {"environment-overrides", "e"},
      {"ignore-errors", "i"},
      {"include-dir", "I:"},
      {"old-file", "o:"},
      {"assume-old", "o:"},
      {"what-if", "W:"},
      {"assume-new", "W:"},
      {"new-file", "W:"},
      {"print-data-base", "p"},
      {"question", "q"},
      {"no-builtin-rules", "r"},
      {"no-builtin-variables", "R"},
      {"touch", "t"},
      {"print-directory", "w"},
      {"no-print-directory", "\2"},
      {"warn-undefined-variables", "\3"},
      {"jobserver-auth", "\4:"},
      {"jobserver-fds", "\4:"},
      {"output-sync", "O?"},
      {"sync-mutex", "\7:"},
      {"jobserver-style", "\10:"},
      {"check-symlink-times", "L"},
      {"load-average", "l?"},
      {"max-load", "l?"},
      {"debug", "D?"},
      {"trace", "\5"},
      {"eval", "\6:"},
      {"shuffle", "\11?"},
      {"help", "h"},
      {"version", "v"},
  };
  auto Kinds = [&](StringRef V) {
    SmallVector<StringRef, 4> L;
    V.split(L, ',', -1, false);
    for (StringRef K : L) {
      static const StringMap<const char *> Names = {
          {"a", "bvijmpw"}, {"all", "bvijmpw"}, {"b", "b"},  {"basic", "b"},
          {"v", "bv"},      {"verbose", "bv"},  {"i", "bi"}, {"implicit", "bi"},
          {"j", "j"},       {"jobs", "j"},      {"m", "bm"}, {"makefile", "bm"},
          {"p", "p"},       {"print", "p"},     {"w", "w"},  {"why", "w"},
          {"n", ""},        {"none", ""}};
      auto It = Names.find(K.lower());
      if (It == Names.end())
        return false;
      if (K[0] == 'n')
        O.DebugKinds = 0;
      for (char C : StringRef(It->second))
        O.DebugKinds |= 1u << (C - 'a');
    }
    return true;
  };
  auto Apply = [&](char C, StringRef V) {
    switch (C) {
    case 'f':
      O.Makefiles.push_back(V.str());
      break;
    case 'C':
      Dirs.push_back(V.str());
      break;
    case 'j':
      if (FromEnv && O.JobsFixed)
        break;
      O.JobsFixed = !FromEnv;
      O.JobsForced |= !FromEnv && !O.JobserverAuth.empty();
      O.JobsGiven = true;
      O.Jobs = 0;
      if (!V.empty() && (V.getAsInteger(10, O.Jobs) || O.Jobs == 0)) {
        errs() << programName()
               << ": the '-j' option requires a positive integer "
                  "argument\n";
        return false;
      }
      if (!FromEnv)
        O.JobserverAuth.clear();
      break;
    case 'k':
      O.KeepGoing = true;
      break;
    case 'S':
      O.KeepGoing = false;
      break;
    case 'n':
      O.DryRun = true;
      break;
    case 's':
      O.Silent = true;
      break;
    case 1:
      O.Silent = false;
      break;
    case 'B':
      O.AlwaysMake = true;
      break;
    case 'e':
      O.EnvOverrides = true;
      break;
    case 'i':
      O.IgnoreErrors = true;
      break;
    case 'I':
      if (V == "-")
        O.IncludeDirs.clear();
      else if (!is_contained(O.IncludeDirs, V))
        O.IncludeDirs.push_back(V.str());
      break;
    case 'o':
      O.OldFiles.push_back(V.str());
      break;
    case 'W':
      O.NewFiles.push_back(V.str());
      break;
    case 'p':
      O.PrintData = true;
      break;
    case 'q':
      O.Question = true;
      break;
    case 'r':
      O.NoRules = true;
      break;
    case 'R':
      O.NoRules = O.NoVars = true;
      break;
    case 't':
      O.Touch = true;
      break;
    case 'w':
      O.PrintDir = 1;
      break;
    case 2:
      O.PrintDir = 0;
      break;
    case 3:
      O.WarnUndefined = true;
      break;
    case 4:
      O.JobserverAuth = V.str();
      break;
    case 6:
      if (!is_contained(O.Evals, V))
        O.Evals.push_back(V.str());
      break;
    case 'E':
      O.Evals.push_back(V.str());
      break;
    case 'd':
      O.Debug = "d";
      Kinds("a");
      break;
    case 'D':
      if (!Kinds(V.empty() ? "b" : V)) {
        errs() << programName() << ": *** unknown debug level specification '"
               << V << "'.  Stop.\n";
        return false;
      }
      O.LongDebug = (" --debug=" + V).str();
      break;
    case 5:
      O.Trace = true;
      Kinds("p,w");
      break;
    case 'L':
      O.SymlinkTimes = true;
      break;
    case 8:
#ifdef _WIN32
      if (V != "sem") {
#else
      O.JobserverPipe = V == "pipe";
      if (V != "fifo" && V != "pipe") {
#endif
        errs() << programName() << ": *** unknown jobserver auth style '" << V
               << "'.  Stop.\n";
        return false;
      }
      break;
    case 9: {
      uint32_t Seed;
      if (V == "none" || V == "identity") {
        O.Shuffle.clear();
      } else if (V.empty() || V == "random") {
        O.Shuffle = std::to_string(static_cast<uint32_t>(
            std::chrono::steady_clock::now().time_since_epoch().count() ^
            sys::Process::getProcessId()));
      } else if (V == "reverse" || !V.getAsInteger(10, Seed)) {
        O.Shuffle = V.str();
      } else {
        errs() << programName() << ": *** invalid shuffle mode: '" << V
               << "'.  Stop.\n";
        return false;
      }
      break;
    }
    case 'O':
      O.SyncGiven = true;
      if (V == "none")
        O.Sync = MakeOptions::SyncNone;
      else if (V == "line")
        O.Sync = MakeOptions::SyncLine;
      else if (V.empty() || V == "target")
        O.Sync = MakeOptions::SyncTarget;
      else if (V == "recurse")
        O.Sync = MakeOptions::SyncRecurse;
      else {
        errs() << programName() << ": *** unknown output-sync type '" << V
               << "'.  Stop.\n";
        return false;
      }
      break;
    case 7:
      setSyncMutex(V);
      break;
    case 'l':
      O.Load = -1;
      if (!V.empty() && V.getAsDouble(O.Load)) {
        errs() << programName()
               << ": *** the '-l' option requires a number, not '" << V
               << "'.  Stop.\n";
        return false;
      }
      break;
    case 'h':
      outs() << format(MakeUsage, programName().c_str());
      std::_Exit(lostOutput() ? 1 : 0);
    case 'v':
      outs() << "GNU Make 4.4.1 compatible: llvm-gmake (LLVM)\n";
      std::_Exit(lostOutput() ? 1 : 0);
    }
    return true;
  };
  bool Plain = false; // after "--"
  for (size_t I = 0; I < Args.size(); ++I) {
    StringRef A = Args[I];
    if (A == "--" && !Plain) {
      Plain = true;
      continue;
    }
    if (!Plain && A.consume_front("--")) {
      auto [N, V] = A.split('=');
      bool Eq = A.contains('='), Hit = false;
      for (const auto &L : Long) {
        if (N != L.first)
          continue;
        Hit = true;
        char C = L.second[0], Kind = L.second[1];
        if (Kind == ':' && !Eq) {
          if (I + 1 >= Args.size()) {
            errs() << programName() << ": option '--" << N
                   << "' requires an argument\n";
            return false;
          }
          V = Args[++I];
        }
        if (!Apply(C, V))
          return false;
        break;
      }
      if (!Hit) {
        errs() << programName() << ": unrecognized option '--" << A << "'\n";
        return false;
      }
      continue;
    }
    if (!Plain && A.size() > 1 && A[0] == '-') {
      for (size_t J = 1; J < A.size(); ++J) {
        char C = A[J];
        StringRef V;
        if (StringRef("fCIoWE").contains(C)) {
          V = A.substr(J + 1);
          if (V.empty()) {
            if (I + 1 >= Args.size()) {
              errs() << programName() << ": option requires an argument -- '"
                     << C << "'\n";
              return false;
            }
            V = Args[++I];
          }
          J = A.size();
        } else if (C == 'j' || C == 'l' || C == 'O') {
          StringRef Rest = A.substr(J + 1);
          V = C == 'O' ? Rest : Rest.take_while([](char X) {
            return isDigit(X) || X == '.';
          });
          J += V.size();
          if (V.empty() && Rest.empty() && C != 'O' && I + 1 < Args.size() &&
              !Args[I + 1].empty() && llvm::all_of(Args[I + 1], [&](char X) {
                return isDigit(X) || (C == 'l' && X == '.');
              }))
            V = Args[++I];
        } else if (!StringRef("kSnsBeipqrRtwhvdmbL").contains(C)) {
          errs() << programName() << ": invalid option -- '" << C << "'\n";
          return false;
        }
        if (!Apply(C, V))
          return false;
      }
      continue;
    }
    size_t Eq = A.find('=');
    if (Eq != StringRef::npos && Eq > 0) {
      // The last definition of a name counts.
      StringRef N = A.take_front(Eq).rtrim(":+?!");
      if (A[Eq - 1] != '+')
        llvm::erase_if(O.Assignments, [&](const std::string &X) {
          return StringRef(X).split('=').first.rtrim(":+?!") == N;
        });
      O.Assignments.push_back(A.str());
    } else if (!A.empty() && !FromEnv) {
      O.Goals.push_back(A.str());
    }
  }
  return true;
}

/// Splits MAKEFLAGS: a first word without a dash holds single letters.
static Strings splitFlags(StringRef V) {
  Strings W;
  std::string Cur;
  bool Have = false;
  for (size_t I = 0; I < V.size(); ++I) {
    if (V[I] == '\\' && I + 1 < V.size()) {
      Cur += V[++I];
      Have = true;
    } else if (V[I] == '$' && I + 1 < V.size() && V[I + 1] == '$') {
      Cur += V[++I];
      Have = true;
    } else if (isSpace(V[I])) {
      if (Have)
        W.push_back(Cur);
      Cur.clear();
      Have = false;
    } else {
      Cur += V[I];
      Have = true;
    }
  }
  if (Have)
    W.push_back(Cur);
  if (!W.empty() && !isSpace(V[0]) && W[0][0] != '-' &&
      W[0].find('=') == std::string::npos)
    W[0] = "-" + W[0];
  return W;
}

void Make::applyMakeFlags() {
  Strings Dirs;
  parseArgs(splitFlags(Globals["MAKEFLAGS"].Value), Opts, Dirs, true);
  setGlobal(".INCLUDE_DIRS", llvm::join(Opts.IncludeDirs, " "),
            Origin::Default);
  if (!Opts.NoVars)
    return;
  for (const std::string &N : BuiltinVars)
    if (auto It = Globals.find(N);
        It != Globals.end() && It->second.From == Origin::Default)
      Globals.erase(It);
  BuiltinVars.clear();
}

} // namespace gmake

using namespace gmake;

static const char Usage[] =
    "OVERVIEW: make, a POSIX shell and the common utilities in one program\n\n"
    "USAGE: llvm-posix-utils TOOL [ARGS...]\n\n"
    "A copy of or a link to this program with the name of a tool is that "
    "tool.\n"
    "llvm-gmake is make.\n\n"
    "OPTIONS:\n"
    "  --help\n"
    "  --list-applets  the tools one by one, without make\n\n"
    "TOOLS: make ";

/// To D as the system sees it: "link/.." is beside what link leads to.
static std::error_code changeDirectory(const std::string &D) {
#ifdef _WIN32
  return sys::fs::set_current_path(cleanPath(D));
#else
  return ::chdir(D.c_str()) ? std::error_code(errno, std::generic_category())
                            : std::error_code();
#endif
}

static int makeMain(const Strings &Args) {
  MakeOptions O;
  Strings Dirs;
  unsigned Level = 0;
  for (const std::string &E : environment()) {
    StringRef V = E;
    if (V.consume_front("GNUMAKEFLAGS=") || V.consume_front("MAKEFLAGS=")) {
      if (!parseArgs(splitFlags(V), O, Dirs, true))
        return 2;
    } else if (V.consume_front("MAKELEVEL=")) {
      V.getAsInteger(10, Level);
    }
  }
  if (!parseArgs(Args, O, Dirs, false))
    return 2;
  for (const std::string &D : Dirs)
    if (std::error_code EC = changeDirectory(D)) {
      errs() << programName() << ": *** " << D << ": " << EC.message()
             << ".  Stop.\n";
      return 2;
    }
  if (O.PrintDir < 0)
    O.PrintDir = (!Dirs.empty() || Level) && !O.Silent ? 1 : -1;
  for (int Restarts = 0;; ++Restarts) {
    MakeOptions Now = O;
    Now.Restarts = Restarts;
    int RC;
    {
      Make M(Now);
      if (!M.read())
        return 2;
      if (M.remakeMakefiles() && Restarts < 100)
        continue;
      RC = M.build();
    }
    return RC;
  }
}

static int run(int Argc, char **Argv) {
#ifndef _WIN32
  // A closed pipe is an ordinary write error for the built-in utilities.
  std::signal(SIGPIPE, SIG_IGN);
  currentUmask();
#endif
  SelfArgv0 = Argv[0];
  Strings Args(Argv + 1, Argv + Argc);
  const std::string Called = sys::path::stem(SelfArgv0).str();
  std::string Name = Called;
  if (!Args.empty() && Args[0] == "--list-applets") {
    outs() << llvm::join(appletNames(), "\n") << "\n";
    return 0;
  }
  bool Applet = !Args.empty() && Args[0] == "--applet";
  if (Applet) {
    Args.erase(Args.begin());
    if (Args.empty()) {
      errs() << Called << ": --applet requires a name\n";
      return 2;
    }
    Name = Args[0];
    Args.erase(Args.begin());
  } else if (isCollection(Called)) {
    // Never make just like that, which could run what nobody asked for.
    if (Args.empty() || StringRef(Args[0]).starts_with("-")) {
      bool Help = !Args.empty() && (Args[0] == "--help" || Args[0] == "-h");
      if (!Args.empty() && !Help)
        errs() << Called << ": the first argument has to be a tool, not '"
               << Args[0] << "'\n\n";
      (Help ? outs() : errs())
          << Usage << llvm::join(appletNames(), " ") << "\n";
      return Help ? 0 : 2;
    }
    Applet = true;
    Name = Args[0];
    Args.erase(Args.begin());
  }
#ifdef _WIN32
  Name = StringRef(Name).lower();
#endif
  if (findApplet(Name)) {
    Args.insert(Args.begin(), Name);
    if (Name == "sh" || Name == "bash" || Name == "dash")
      return shellMain(Args);
    ShellState S;
    SmallString<256> P;
    sys::fs::current_path(P);
    S.Cwd = cleanPath(P);
    S.importEnvironment(environment());
    return S.runCommand(Args);
  }
  if (Applet && Name != "make" && Name != "gmake") {
    errs() << Called << ": there is no "
           << (isCollection(Called) ? "tool '" : "applet '") << Name << "'\n";
    return 127;
  }

  reserveProcessNumber();
  watchInterruptions([] {
#ifndef _WIN32
    // Only an interruption from the terminal reaches the others by itself.
    if (interruption() == SIGTERM)
      signalChildren(SIGTERM);
#endif
  });
  return runOnLargeStack([&] { return makeMain(Args); });
}

int main(int Argc, char **Argv) {
#ifndef _WIN32
  noteDescriptors();
#endif
  InitLLVM X(Argc, Argv);
  int RC = run(Argc, Argv);
  finishBackground();
  if (int N = interruption())
    dieOf(N);
  if (std::error_code EC = lostOutput()) {
    // Whoever closed the pipe knows.
    if (EC != std::errc::broken_pipe)
      errs() << sys::path::stem(SelfArgv0) << ": write error: stdout\n";
    return 1;
  }
  return RC;
}
