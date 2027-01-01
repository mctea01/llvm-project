//===- Shell.cpp - POSIX shell interpreter --------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Shell.h"
#include "Files.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/SaveAndRestore.h"
#include "llvm/Support/Signals.h"
#include <functional>
#include <limits>
#include <optional>
#ifndef _WIN32
#include <pwd.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

using namespace llvm;

namespace gmake {

//===----------------------------------------------------------------------===//
// Patterns
//===----------------------------------------------------------------------===//

bool hasGlob(StringRef S) {
  for (size_t I = 0; I < S.size(); ++I) {
    if (S[I] == '\\')
      ++I;
    else if (S[I] == '*' || S[I] == '?' ||
             (S[I] == '[' && S.find(']', I + 2) != StringRef::npos))
      return true;
  }
  return false;
}

/// Matches the bracket expression at P ("[...") and returns the pattern
/// after it, or npos in *End if it is not one.
static bool matchBracket(StringRef P, unsigned U, size_t *End) {
  char C = U < 0x80 ? U : 0;
  size_t I = 1;
  bool Neg = I < P.size() && (P[I] == '!' || P[I] == '^');
  if (Neg)
    ++I;
  bool Found = false, First = true;
  while (I < P.size() && (P[I] != ']' || First)) {
    First = false;
    if (P[I] == '[' && P.substr(I + 1).starts_with(":")) {
      size_t E = P.find(":]", I + 2);
      if (E != StringRef::npos) {
        StringRef N = P.slice(I + 2, E);
        Found |= StringSwitch<bool>(N)
                     .Case("alpha", isAlpha(C))
                     .Case("digit", isDigit(C))
                     .Case("alnum", isAlnum(C))
                     .Case("space", isSpace(C))
                     .Case("upper", C >= 'A' && C <= 'Z')
                     .Case("lower", C >= 'a' && C <= 'z')
                     .Case("punct", isPunct(C))
                     .Case("xdigit", isHexDigit(C))
                     .Case("blank", C == ' ' || C == '\t')
                     .Case("cntrl", U < 32 || U == 127)
                     .Case("print", U >= 32 && U < 127)
                     .Case("graph", U > 32 && U < 127)
                     .Default(false);
        I = E + 2;
        continue;
      }
    }
    if (P[I] == '\\' && I + 1 < P.size())
      ++I;
    unsigned Lo = nextChar(P, I), Hi = Lo;
    if (I + 1 < P.size() && P[I] == '-' && P[I + 1] != ']') {
      ++I;
      if (P[I] == '\\' && I + 1 < P.size())
        ++I;
      Hi = nextChar(P, I);
    }
    Found |= U >= Lo && U <= Hi;
  }
  if (I >= P.size()) {
    *End = StringRef::npos;
    return false;
  }
  *End = I + 1;
  return Found != Neg;
}

bool globMatch(StringRef P, StringRef S) {
  size_t I = 0, J = 0, Star = StringRef::npos, Mark = 0;
  while (J < S.size()) {
    if (I < P.size()) {
      if (P[I] == '*') {
        Star = I++;
        Mark = J;
        continue;
      }
      if (P[I] == '?') {
        ++I;
        nextChar(S, J);
        continue;
      }
      if (P[I] == '[') {
        size_t End;
        size_t Next = J;
        bool M = matchBracket(P.substr(I), nextChar(S, Next), &End);
        if (End != StringRef::npos) {
          if (M) {
            I += End;
            J = Next;
            continue;
          }
          goto Retry;
        }
      }
      size_t K = P[I] == '\\' && I + 1 < P.size() ? I + 1 : I;
      if (P[K] == S[J]) {
        I = K + 1;
        ++J;
        continue;
      }
    }
  Retry:
    if (Star == StringRef::npos)
      return false;
    I = Star + 1;
    J = ++Mark;
  }
  while (I < P.size() && P[I] == '*')
    ++I;
  return I == P.size();
}

static std::string unescape(StringRef S) {
  std::string R;
  for (size_t I = 0; I < S.size(); ++I) {
    if (S[I] == '\\' && I + 1 < S.size())
      ++I;
    R += S[I];
  }
  return R;
}

Strings globPaths(StringRef Pattern, const std::string &Cwd) {
  // Prefixes found so far; components are matched one at a time.
  Strings Prefixes = {""};
  StringRef Rest = Pattern;
  size_t Lead = 0;
  while (Lead < Rest.size() && Rest[Lead] == '/')
    ++Lead;
  Prefixes[0] = Rest.take_front(Lead).str();
  Rest = Rest.drop_front(Lead);
  while (!Rest.empty() && !Prefixes.empty()) {
    size_t E = Rest.find('/');
    StringRef Comp = Rest.take_front(E);
    size_t Next = E;
    while (Next != StringRef::npos && Next < Rest.size() && Rest[Next] == '/')
      ++Next;
    StringRef Slashes =
        E == StringRef::npos ? StringRef() : Rest.slice(E, Next);
    Rest = E == StringRef::npos ? StringRef() : Rest.substr(Next);
    Strings Found;
    for (const std::string &P : Prefixes) {
      if (!hasGlob(Comp)) {
        std::string N = P + unescape(Comp);
        sys::fs::file_status St;
        if (!sys::fs::status(joinPath(Cwd, N), St, false))
          Found.push_back(N + Slashes.str());
        continue;
      }
      std::string Dir = P.empty() ? Cwd : joinPath(Cwd, P);
      std::error_code EC;
      Strings Names;
      for (sys::fs::directory_iterator D(Dir.empty() ? "." : Dir, EC), DE;
           D != DE && !EC; D.increment(EC)) {
        std::string N = sys::path::filename(D->path()).str();
        if (N[0] == '.' && !Comp.starts_with("."))
          continue;
        if (!globMatch(Comp, N))
          continue;
        if (!Slashes.empty() && !sys::fs::is_directory(D->path()))
          continue;
        Names.push_back(N);
      }
      if (Comp.starts_with("."))
        for (const char *Dot : {".", ".."})
          if (globMatch(Comp, Dot))
            Names.push_back(Dot);
      llvm::sort(Names);
      for (const std::string &N : Names)
        Found.push_back(P + N + Slashes.str());
    }
    Prefixes = std::move(Found);
  }
  return Prefixes;
}

//===----------------------------------------------------------------------===//
// ShellState
//===----------------------------------------------------------------------===//

ShellState::ShellState() : Process(std::make_shared<ShellProcess>()) {
  for (int I = 0; I < 3; ++I)
    FDs[I] = stdFile(I);
#ifndef _WIN32
  for (int I : inheritedDescriptors())
    FDs[I] = std::make_shared<File>(I, false);
#endif
  ShellProcess::identify(Process);
  Pid = Process->Pid;
}

int ShellState::deadly() const {
  if (int N = interruption(); N && !Interrupted && !(Ignored >> N & 1))
    return N;
  int N = Process->Signal.load(std::memory_order_relaxed);
  return N && !(N < 32 && N != 9 && (Process->Trapped >> N & 1)) ? N : 0;
}

int ShellState::sleep(double Seconds) {
  // A year is as good as for ever.
  auto Time = std::chrono::duration<double>(std::min(Seconds, 3.2e7));
  waitUntil(
      std::chrono::steady_clock::now() +
          std::chrono::duration_cast<std::chrono::steady_clock::duration>(Time),
      [&] { return deadly() != 0; });
  int N = deadly();
  return N ? 128 + N : 0;
}

namespace {
struct ShellOption {
  char Letter;
  const char *Name;
  bool ShellState::*Flag; // null: no effect in this shell
};
} // namespace

static const ShellOption ShellOptions[] = {
    {'e', "errexit", &ShellState::ErrExit},
    {'u', "nounset", &ShellState::NoUnset},
    {'x', "xtrace", &ShellState::XTrace},
    {'f', "noglob", &ShellState::NoGlob},
    {'n', "noexec", &ShellState::NoExec},
    {'a', "allexport", &ShellState::AllExport},
    {'C', "noclobber", &ShellState::NoClobber},
    {0, "pipefail", &ShellState::PipeFail},
    // These are for speed or for a terminal, or say what is so anyway.
    {'h', "hashall", nullptr},
    {0, "posix", nullptr},
    {0, "nolog", nullptr},
};

bool ShellState::option(StringRef Name, bool On) {
  for (const ShellOption &O : ShellOptions)
    if (Name == O.Name ||
        (Name.size() == 1 && O.Letter && Name[0] == O.Letter)) {
      if (O.Flag)
        this->*O.Flag = On;
      return true;
    }
  return false;
}

const std::string *ShellState::get(StringRef Name) const {
  auto It = Vars.find(Name.str());
  return It == Vars.end() || !It->second.Set ? nullptr : &It->second.Value;
}

void ShellState::set(StringRef Name, StringRef Value, int Export) {
  ShellVar &V = Vars[Name.str()];
  if (V.ReadOnly) {
    err((Arg0 + ": " + Name + ": is read only\n").str());
    Refused = true;
    return;
  }
#ifdef _WIN32
  V.Value = Name == "PATH" ? unixPathList(Value) : Value.str();
#else
  V.Value = Value.str();
#endif
  V.Set = true;
  if (Export >= 0)
    V.Exported = Export;
  else if (AllExport)
    V.Exported = true;
}

FileRef ShellState::open(StringRef P, OpenMode M, std::string *Err) const {
  int N = StringSwitch<int>(P)
              .Case("/dev/stdin", 0)
              .Case("/dev/stdout", 1)
              .Case("/dev/stderr", 2)
              .Default(-1);
  StringRef D = P;
  if (N < 0 && (!D.consume_front("/dev/fd/") || D.getAsInteger(10, N)))
    return openFile(path(P), M, Err, Umask);
  auto It = FDs.find(N);
  if (It != FDs.end() && It->second)
    return It->second;
  if (Err)
    *Err = "bad file descriptor";
  return nullptr;
}

Strings ShellState::envStrings() const {
  Strings Out;
  for (const auto &V : Vars)
    if (V.second.Exported && V.second.Set)
      Out.push_back(V.first + "=" + V.second.Value);
  return Out;
}

void ShellState::importEnvironment(const Strings &Env) {
  for (const std::string &E : Env) {
    size_t Eq = E.find('=', 1);
    if (Eq == std::string::npos)
      continue;
    std::string N = E.substr(0, Eq);
#ifdef _WIN32
    if (N[0] == '=')
      continue; // per-drive directories
    if (StringRef(N).equals_insensitive("path"))
      N = "PATH";
#endif
    if (N != "IFS" && N != "PPID") // POSIX: these are its own
      set(N, StringRef(E).substr(Eq + 1), 1);
  }
}

void ShellState::out(StringRef S) {
  auto It = FDs.find(1);
  std::error_code EC;
  if (It != FDs.end() && It->second)
    writeFD(It->second->fd(), S, &EC);
  else if (!S.empty())
    EC = std::make_error_code(std::errc::bad_file_descriptor);
  if (EC == std::errc::broken_pipe)
    Broken = true;
  else if (EC)
    WriteError = EC;
  // Whoever ended this shell wants no more of it.
  if (deadly())
    Broken = true;
}

void ShellState::err(StringRef S) {
  auto It = FDs.find(2);
  if (It != FDs.end() && It->second)
    writeFD(It->second->fd(), S);
}

int ShellState::fail(StringRef Name, StringRef Message, int RC) {
  err((Name + ": " + Message + "\n").str());
  return RC;
}

//===----------------------------------------------------------------------===//
// Interpreter
//===----------------------------------------------------------------------===//

namespace {
/// A command in the background.
struct BackgroundJob {
  std::shared_ptr<ShellProcess> Process = std::make_shared<ShellProcess>();
};
} // namespace

/// The state kept while a shell runs, beside its ShellState.
class Interp {
public:
  /// Owner: what is sent to the process of the shell is for this one, and not
  /// for one that it waits for.
  Interp(ShellState &S, bool Owner) : S(S), Owner(Owner) {
    // What is ignored stays so in all that a shell starts.
    for (int N = 1; N < 32; ++N)
      if (S.Ignored >> N & 1)
        Traps[N];
    if (Owner)
      S.Process->Trapped = S.Ignored;
  }
  ~Interp() { endHelpers(); }

  int runText(StringRef Text);
  int runParser(ShellParser &P);
  int runTop(StringRef Text);
  int finish();
  int exec(const NodeRef &N);
  int command(const Strings &Args, bool SkipFunctions = false);

  ShellState &S;
  bool Owner;
  enum Flow { None, Break, Continue, Return, Exit } F = None;
  unsigned FlowCount = 0;
  unsigned Loops = 0, FunctionDepth = 0, NoErrExit = 0;
  std::map<int, std::string> Traps; // 0: EXIT
  int TrapStatus = -1;              // in the EXIT trap
  unsigned Substitutions = 0, CurLine = 0;
  int SubstStatus = 0;
  std::vector<std::unique_ptr<BackgroundJob>> Jobs;
  // Each writes a here-document, which is read from the file.
  std::vector<std::pair<std::weak_ptr<File>, llvm::thread>> Helpers;
  bool ExpandError = false;
  bool ByCommand = false; // the next command is an operand of "command"
  bool NotRun = false;    // external() could not run the program

  /// True once after an assignment to a variable that is read only.
  bool refused() { return std::exchange(S.Refused, false); }

  /// After an expansion that failed, which ends the shell.
  bool expandFailed() {
    if (!std::exchange(ExpandError, false))
      return false;
    doExit(2);
    return true;
  }

  /// Ends what writes here-documents.  What nobody has read is left over.
  void endHelpers() {
    for (auto &[Document, Writer] : Helpers) {
      FileRef Left = Document.lock();
      for (auto It = S.FDs.begin(); It != S.FDs.end();)
        It = Left && It->second == Left ? S.FDs.erase(It) : std::next(It);
      Left.reset();
      Writer.join();
    }
    Helpers.clear();
  }
  void checkSignals();
  void setTrap(int Signal, const std::string *Action);
  int runExitTrap(int RC);
  int background(const NodeRef &N);
  int wait(const Strings &Args);
  int kill(const Strings &Args);
  int ulimit(const Strings &Args);
  void doExit(int RC) {
    S.Status = RC;
    F = Exit;
  }

  //===--- Expansion ---===//
  struct Field {
    std::string Text;
    std::string Quoted; // one flag per character
  };
  struct Out {
    std::vector<Field> Fields;
    Field Cur;
    bool Started = false; // Cur exists even if it is empty
    bool AfterSpace = false;
    bool EmptyAt = false; // "$@" without arguments
    bool Assign = false;  // for an assignment, where a tilde may follow a ':'
  };
  void add(Out &O, StringRef T, bool Q) {
    O.Cur.Text += T;
    O.Cur.Quoted.append(T.size(), Q ? 1 : 0);
    if (Q || !T.empty()) {
      O.Started = true;
      O.AfterSpace = false;
    }
  }
  void endField(Out &O) {
    O.Fields.push_back(std::move(O.Cur));
    O.Cur = Field();
    O.Started = false;
  }
  void addSplit(Out &O, StringRef T);
  /// InDouble: the text of ${name-text} within double quotes.  SplitText: the
  /// same without quotes, where also what is not an expansion is split.
  void expandInto(Out &O, StringRef Raw, bool InDouble, bool Split,
                  bool SplitText = false);
  void expandDollar(Out &O, StringRef Ref, bool Quoted, bool Split);
  void expandBrace(Out &O, StringRef Body, bool Quoted, bool Split);
  void addPositional(Out &O, char C, bool Quoted, bool Split);
  bool parameter(StringRef Name, std::string &V);
  std::string commandOutput(StringRef Script);
  std::string arithmetic(StringRef Expr);
  /// All fields of the words of a command, with pathname expansion.
  Strings expandWords(const std::vector<Word> &Ws, bool Command = false);
  /// One string, without field splitting.
  std::string expandOne(StringRef Raw, bool Assign = false,
                        bool InDouble = false);
  std::string expandPattern(StringRef Raw);
  std::string expandHereDoc(StringRef Body);

  //===--- Commands ---===//
  bool redirect(const std::vector<Redirect> &Rs, std::map<int, FileRef> *Saved);
  int simple(const Node &N);
  int pipeline(const Node &N);
  int subshell(const std::function<int(Interp &)> &Fn);
  int external(const Strings &Args);
  int script(const std::string &Path, const Strings &Args, bool Bash,
             const Strings &Options = {});
  int notRun(const std::string &Message, int RC) {
    NotRun = true;
    return S.fail(S.Arg0, Message, RC);
  }
  /// Mild: an error in a special builtin does not end the shell.
  int builtin(const Strings &Args, bool *Handled, bool Mild);
  int checkErrExit(int RC) {
    if (RC && S.ErrExit && !NoErrExit && F == None)
      doExit(RC);
    return RC;
  }
};

static StringRef ifsOf(const ShellState &S) {
  const std::string *I = S.get("IFS");
  return I ? StringRef(*I) : StringRef(" \t\n");
}

void Interp::addSplit(Out &O, StringRef T) {
  StringRef IFS = ifsOf(S);
  for (char C : T) {
    if (!IFS.contains(C)) {
      add(O, StringRef(&C, 1), false);
      continue;
    }
    if (C == ' ' || C == '\t' || C == '\n') {
      if (O.Started) {
        endField(O);
        O.AfterSpace = true;
      }
      continue;
    }
    if (O.AfterSpace && !O.Started) {
      O.AfterSpace = false; // belongs to the delimiter that ended the field
      continue;
    }
    endField(O);
  }
}

bool Interp::parameter(StringRef Name, std::string &V) {
  unsigned N;
  if (!Name.getAsInteger(10, N)) {
    if (N == 0) {
      V = S.Arg0;
      return true;
    }
    if (N > S.Positional.size())
      return false;
    V = S.Positional[N - 1];
    return true;
  }
  if (Name == "?") {
    V = std::to_string(S.Status);
    return true;
  }
  if (Name == "#") {
    V = std::to_string(S.Positional.size());
    return true;
  }
  if (Name == "PPID" && !S.Vars.count("PPID")) {
    long long Own = sys::Process::getProcessId();
#ifndef _WIN32
    if (S.Pid == Own)
      Own = ::getppid();
#endif
    V = std::to_string(Own);
    return true;
  }
  if (Name == "$") {
    V = std::to_string(S.Pid);
    return true;
  }
  if (Name == "!") {
    V = S.LastJob ? std::to_string(S.LastJob) : "";
    return S.LastJob != 0;
  }
  if (Name == "-") {
    V = "";
    if (S.ErrExit)
      V += 'e';
    if (S.NoGlob)
      V += 'f';
    if (S.NoUnset)
      V += 'u';
    if (S.XTrace)
      V += 'x';
    if (S.AllExport)
      V += 'a';
    if (S.NoClobber)
      V += 'C';
    return true;
  }
  if (Name == "@" || Name == "*") {
    V = llvm::join(S.Positional, " ");
    return !S.Positional.empty();
  }
  const std::string *P = S.get(Name);
  if (!P && Name == "LINENO") {
    V = std::to_string(CurLine);
    return true;
  }
  if (!P)
    return false;
  V = *P;
  return true;
}

void Interp::addPositional(Out &O, char C, bool Quoted, bool Split) {
  if (Quoted && C == '@' && S.Positional.empty()) {
    O.EmptyAt = true;
    return;
  }
  if (C == '*' && (Quoted || !Split)) {
    StringRef IFS = ifsOf(S);
    std::string Sep = IFS.empty() ? "" : IFS.take_front(1).str();
    add(O, llvm::join(S.Positional, Sep), Quoted);
    return;
  }
  for (size_t I = 0; I < S.Positional.size(); ++I) {
    if (I) {
      if (Split) {
        if (O.Started || Quoted)
          endField(O);
      } else {
        add(O, " ", Quoted);
      }
    }
    if (Quoted)
      add(O, S.Positional[I], true);
    else if (Split)
      addSplit(O, S.Positional[I]);
    else
      add(O, S.Positional[I], false);
  }
}

static std::string expandTildes(ShellState &S, StringRef Raw, bool Assign);

void Interp::expandBrace(Out &O, StringRef B, bool Quoted, bool Split) {
  auto Emit = [&](StringRef V) {
    if (!Quoted && Split)
      addSplit(O, V);
    else
      add(O, V, Quoted);
  };
  auto Bad = [&] {
    S.err((S.Arg0 + ": bad substitution: ${" + B + "}\n").str());
    ExpandError = true;
  };
  std::string V;
  auto Unset = [&](StringRef Name) {
    if (!S.NoUnset || Name == "@" || Name == "*")
      return;
    S.err((S.Arg0 + ": " + Name + ": parameter not set\n").str());
    ExpandError = true;
  };
  if (B.size() > 1 && B[0] == '#' && B != "#-" && B != "#?") {
    StringRef N = B.drop_front();
    if (N == "@" || N == "*")
      return Emit(std::to_string(S.Positional.size()));
    if (!parameter(N, V))
      Unset(N);
    unsigned Len = 0;
    for (size_t I = 0; I < V.size(); ++Len)
      nextChar(V, I);
    return Emit(std::to_string(Len));
  }
  size_t E = 0;
  if (E < B.size() && (isAlpha(B[0]) || B[0] == '_'))
    while (E < B.size() && (isAlnum(B[E]) || B[E] == '_'))
      ++E;
  else if (E < B.size() && isDigit(B[0]))
    while (E < B.size() && isDigit(B[E]))
      ++E;
  else if (!B.empty())
    E = 1;
  StringRef Name = B.take_front(E), Op = B.drop_front(E);
  if (Name.empty())
    return Bad();
  bool IsSet = parameter(Name, V);
  if (Op.empty()) {
    if (Name == "@" || Name == "*")
      return addPositional(O, Name[0], Quoted, Split);
    if (!IsSet)
      Unset(Name);
    return Emit(V);
  }
  bool Colon = Op.consume_front(":");
  if (Op.empty())
    return Bad();
  char C = Op[0];
  StringRef W = Op.drop_front();
  if (StringRef("-=?+").contains(C)) {
    bool Use = IsSet && !(Colon && V.empty());
    auto Text = [&] {
      if (Quoted || !W.contains('~'))
        expandInto(O, W, Quoted, Split, Split);
      else
        expandInto(O, expandTildes(S, W, O.Assign), false, Split, Split);
    };
    switch (C) {
    case '-':
      if (!Use)
        return Text();
      break;
    case '+':
      if (Use)
        Text();
      else if (Name == "@")
        O.EmptyAt = Quoted && S.Positional.empty();
      return;
    case '=':
      if (!Use) {
        V = expandOne(W, false, Quoted);
        S.set(Name, V);
        ExpandError |= refused();
      }
      break;
    case '?':
      if (!Use) {
        std::string M = expandOne(W, false, Quoted);
        S.err((S.Arg0 + ": " + Name + ": " +
               (M.empty() ? "parameter null or not set" : M) + "\n")
                  .str());
        ExpandError = true;
        return;
      }
      break;
    }
    if (Name == "@" || Name == "*")
      return addPositional(O, Name[0], Quoted, Split);
    return Emit(V);
  }
  if ((C == '%' || C == '#') && !Colon) {
    if (!IsSet)
      Unset(Name);
    bool Longest = W.consume_front(StringRef(&C, 1));
    std::string P = expandPattern(W);
    StringRef VR = V;
    // The numbers of bytes that can be taken off: whole characters.
    std::vector<size_t> Cuts = {0};
    for (size_t I = 0; I < VR.size(); Cuts.push_back(I))
      nextChar(VR, I);
    if (C == '%') {
      std::reverse(Cuts.begin(), Cuts.end());
      for (size_t &K : Cuts)
        K = VR.size() - K;
    }
    if (Longest)
      std::reverse(Cuts.begin(), Cuts.end());
    for (size_t K : Cuts) {
      if (globMatch(P, C == '#' ? VR.take_front(K) : VR.take_back(K))) {
        VR = C == '#' ? VR.drop_front(K) : VR.drop_back(K);
        break;
      }
    }
    return Emit(VR);
  }
  Bad();
}

void Interp::expandDollar(Out &O, StringRef R, bool Quoted, bool Split) {
  if (ExpandError) // nothing after an error is run
    return;
  auto Emit = [&](StringRef V) {
    if (!Quoted && Split)
      addSplit(O, V);
    else
      add(O, V, Quoted);
  };
  if (R[0] == '`') {
    // Within double quotes \" is a quote as well.
    std::string T;
    StringRef B = R.drop_front().drop_back();
    for (size_t I = 0; I < B.size(); ++I) {
      if (B[I] == '\\' && I + 1 < B.size() &&
          (StringRef("\\`$").contains(B[I + 1]) || (Quoted && B[I + 1] == '"')))
        ++I;
      T += B[I];
    }
    return Emit(commandOutput(T));
  }
  if (R.size() == 1)
    return add(O, "$", Quoted);
  if (R.starts_with("$((") && R.ends_with("))"))
    return Emit(arithmetic(R.drop_front(3).drop_back(2)));
  if (R.starts_with("$("))
    return Emit(commandOutput(R.drop_front(2).drop_back()));
  if (R.starts_with("${"))
    return expandBrace(O, R.drop_front(2).drop_back(), Quoted, Split);
  expandBrace(O, R.drop_front(), Quoted, Split);
}

void Interp::expandInto(Out &O, StringRef Raw, bool InDouble, bool Split,
                        bool SplitText) {
  bool Double = InDouble, OuterEmptyAt = false;
  for (size_t I = 0; I < Raw.size();) {
    char C = Raw[I];
    if (C == '\\' && I + 1 < Raw.size()) {
      char D = Raw[I + 1];
      if (D == '\n') {
        // removed
      } else if (Double && !StringRef("$`\"\\").contains(D) &&
                 !(InDouble && D == '}')) {
        add(O, Raw.substr(I, 2), true);
      } else {
        add(O, Raw.substr(I + 1, 1), true);
      }
      I += 2;
      continue;
    }
    if (C == '"') {
      ++I;
      if (InDouble) // still quoted by the ones around the expansion
        continue;
      Double = !Double;
      if (Double)
        OuterEmptyAt = std::exchange(O.EmptyAt, false);
      else if (!std::exchange(O.EmptyAt, OuterEmptyAt))
        O.Started = true;
      continue;
    }
    if (C == '\'' && !Double) {
      size_t E = Raw.find('\'', I + 1);
      add(O, Raw.slice(I + 1, E), true);
      I = E == StringRef::npos ? Raw.size() : E + 1;
      continue;
    }
    if (C == '$' || C == '`') {
      size_t E = Double ? skipQuotedExpansion(Raw, I) : skipExpansion(Raw, I);
      if (E == StringRef::npos)
        E = Raw.size();
      expandDollar(O, Raw.slice(I, E), Double, Split);
      if (InDouble) // the text of "${name-$@}" is there, if empty
        O.EmptyAt = false;
      I = E;
      continue;
    }
    size_t E = Raw.find_first_of("\\\"'$`", I + 1);
    if (E == StringRef::npos)
      E = Raw.size();
    if (SplitText && !Double)
      addSplit(O, Raw.slice(I, E));
    else
      add(O, Raw.slice(I, E), Double);
    I = E;
  }
}

/// Quotes the characters of a field that must not act as a pattern.
static std::string patternOf(const std::string &T, const std::string &Q) {
  std::string P;
  for (size_t I = 0; I < T.size(); ++I) {
    if (Q[I] && StringRef("*?[]\\-!^").contains(T[I]))
      P += '\\';
    P += T[I];
  }
  return P;
}

/// The home of ~Name; empty if there is none.
static std::string homeOf(ShellState &S, StringRef Name) {
  if (Name.empty()) {
    const std::string *H = S.get("HOME");
    return H ? *H : "";
  }
#ifndef _WIN32
  if (const passwd *P = ::getpwnam(Name.str().c_str()))
    return P->pw_dir;
#endif
  return "";
}

/// Puts homes in place of the tildes that stand for them, quoted: the one that
/// Raw begins with, and in assignments those after a ':' as well.
static std::string expandTildes(ShellState &S, StringRef Raw, bool Assign) {
  std::string R;
  bool At = true;
  for (size_t I = 0; I < Raw.size();) {
    if (At && Raw[I] == '~') {
      size_t E = I + 1;
      while (E < Raw.size() && (isAlnum(Raw[E]) || Raw[E] == '_' ||
                                Raw[E] == '-' || Raw[E] == '.'))
        ++E;
      std::string H;
      if (E == Raw.size() || Raw[E] == '/' || (Assign && Raw[E] == ':'))
        H = homeOf(S, Raw.slice(I + 1, E));
      if (!H.empty()) {
        R += "'";
        for (char C : H)
          R += C == '\'' ? std::string("'\\''") : std::string(1, C);
        R += "'";
        I = E;
        At = false;
        continue;
      }
    }
    if (!Assign)
      return R + Raw.substr(I).str();
    At = Raw[I] == ':';
    size_t E = std::min(skipQuoted(Raw, I), Raw.size());
    R += Raw.slice(I, E);
    I = E;
  }
  return R;
}

/// True if the words so far name a command whose "name=value" operands are
/// expanded as assignments are: into one field, without patterns.
static bool declares(const Strings &Args) {
  for (const std::string &A : Args)
    if (A != "command" && A != "-p")
      return A == "export" || A == "readonly" || A == "local" || A == "alias";
  return false;
}

/// Command: the words are those of a command, and not of a "for".
Strings Interp::expandWords(const std::vector<Word> &Ws, bool Command) {
  Strings Result;
  for (const Word &W : Ws) {
    // Plain words are by far the most common.
    if (StringRef(W.Raw).find_first_of("\\\"'$`*?[~") == StringRef::npos) {
      Result.push_back(W.Raw);
      continue;
    }
    if (size_t Eq = Command ? W.Raw.find('=') : std::string::npos;
        Eq != std::string::npos && isName(StringRef(W.Raw).take_front(Eq)) &&
        declares(Result)) {
      Result.push_back(W.Raw.substr(0, Eq + 1) +
                       expandOne(StringRef(W.Raw).substr(Eq + 1), true));
      continue;
    }
    Out O;
    if (W.Raw[0] == '~')
      expandInto(O, expandTildes(S, W.Raw, false), false, true);
    else
      expandInto(O, W.Raw, false, true);
    if (O.Started)
      endField(O);
    for (Field &Fd : O.Fields) {
      bool Glob = false;
      if (!S.NoGlob)
        for (size_t I = 0; I < Fd.Text.size() && !Glob; ++I)
          Glob = !Fd.Quoted[I] && StringRef("*?[").contains(Fd.Text[I]);
      if (Glob) {
        std::string P = patternOf(Fd.Text, Fd.Quoted);
        if (hasGlob(P)) {
          Strings M = globPaths(P, S.Cwd);
          if (!M.empty()) {
            Result.insert(Result.end(), M.begin(), M.end());
            continue;
          }
        }
      }
      Result.push_back(std::move(Fd.Text));
    }
  }
  return Result;
}

std::string Interp::expandOne(StringRef Raw, bool Assign, bool InDouble) {
  if (Raw.find_first_of("\\\"'$`~") == StringRef::npos)
    return Raw.str();
  Out O;
  O.Assign = Assign;
  if (InDouble)
    expandInto(O, Raw, true, false);
  else if (Raw.contains('~'))
    expandInto(O, expandTildes(S, Raw, Assign), false, false);
  else
    expandInto(O, Raw, false, false);
  return std::move(O.Cur.Text);
}

std::string Interp::expandPattern(StringRef Raw) {
  Out O;
  expandInto(O, Raw, false, false);
  return patternOf(O.Cur.Text, O.Cur.Quoted);
}

std::string Interp::expandHereDoc(StringRef Body) {
  Out O;
  for (size_t I = 0; I < Body.size();) {
    char C = Body[I];
    if (C == '\\' && I + 1 < Body.size() &&
        StringRef("$`\\\n").contains(Body[I + 1])) {
      if (Body[I + 1] != '\n')
        add(O, Body.substr(I + 1, 1), true);
      I += 2;
    } else if (C == '$' || C == '`') {
      size_t E = skipQuotedExpansion(Body, I);
      if (E == StringRef::npos)
        E = Body.size();
      expandDollar(O, Body.slice(I, E), true, false);
      I = E;
    } else {
      size_t E = std::min(Body.find_first_of("\\$`", I + 1), Body.size());
      add(O, Body.slice(I, E), true);
      I = E;
    }
  }
  return std::move(O.Cur.Text);
}

std::string Interp::commandOutput(StringRef Script) {
  FileRef R, W;
  if (!makePipe(R, W))
    return "";
  int RC = 0;
  std::string Text = Script.str();
  ShellState Sub = S;
  Sub.FDs[1] = W;
  W.reset();
  llvm::thread T([&] {
    ShellState Local = std::move(Sub);
    Sub.FDs.clear();
    Interp I(Local, false);
    RC = I.runTop(Text);
  });
  std::string Out;
  char Buf[8192];
  long N;
  while ((N = readFD(R->fd(), Buf, sizeof(Buf))) > 0)
    Out.append(Buf, N);
  T.join();
  // "$?" in the rest of the command is still that of the command before.
  SubstStatus = RC;
  ++Substitutions;
#ifdef _WIN32
  // Native programs end lines with CR LF.
  std::string U;
  for (size_t I = 0; I < Out.size(); ++I)
    if (Out[I] != '\r' || I + 1 >= Out.size() || Out[I + 1] != '\n')
      U += Out[I];
  Out = decodeText(U, /*Console=*/true);
#endif
  while (!Out.empty() && Out.back() == '\n')
    Out.pop_back();
  return Out;
}

//===--- Arithmetic -------------------------------------------------------===//

namespace {
class Arith {
public:
  Arith(ShellState &S, StringRef T, unsigned Level = 0)
      : S(S), T(T), Level(Level) {}
  long long eval(bool *Ok) {
    long long V = comma();
    skip();
    *Ok = !Bad && I >= T.size();
    return V;
  }

private:
  ShellState &S;
  StringRef T;
  size_t I = 0;
  bool Bad = false;
  unsigned Off = 0;   // in a branch that is not evaluated
  unsigned Level = 0; // of variables that hold expressions
  size_t AfterMinus = StringRef::npos;

  void skip() {
    while (I < T.size() && isSpace(T[I]))
      ++I;
  }
  bool eat(StringRef O, StringRef NotAfter = "") {
    skip();
    if (!T.substr(I).starts_with(O))
      return false;
    if (I + O.size() < T.size() && NotAfter.contains(T[I + O.size()]))
      return false;
    I += O.size();
    return true;
  }
  long long comma() {
    long long V = assign();
    while (eat(","))
      V = assign();
    return V;
  }
  long long value(StringRef N) {
    if (Off)
      return 0;
    const std::string *P = S.get(N);
    if (!P || StringRef(*P).trim().empty())
      return 0;
    // x=x
    if (Level > 100) {
      Bad = true;
      return 0;
    }
    bool Ok;
    long long V = Arith(S, std::string(*P), Level + 1).eval(&Ok);
    Bad |= !Ok;
    return V;
  }
  /// False, with Bad set, where parentheses or operators go too deep.
  bool deeper() {
    if (++Nest < 5000)
      return true;
    Bad = true;
    I = T.size();
    return false;
  }
  unsigned Nest = 0;

  long long assign() {
    llvm::scope_exit Up([&] { --Nest; });
    if (!deeper())
      return 0;
    skip();
    size_t Save = I;
    if (I < T.size() && (isAlpha(T[I]) || T[I] == '_')) {
      size_t E = I;
      while (E < T.size() && (isAlnum(T[E]) || T[E] == '_'))
        ++E;
      StringRef N = T.slice(I, E);
      I = E;
      skip();
      for (const char *O :
           {"<<=", ">>=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "="})
        if (T.substr(I).starts_with(O) &&
            !(StringRef(O) == "=" && T.substr(I + 1).starts_with("="))) {
          I += StringRef(O).size();
          long long R = assign(), L = StringRef(O) == "=" ? 0 : value(N);
          R = apply(StringRef(O).drop_back(), L, R);
          if (!Off)
            S.set(N, std::to_string(R));
          return R;
        }
      I = Save;
    }
    return ternary();
  }
  long long apply(StringRef O, long long L, long long R) {
    if (O.empty())
      return R;
    if ((O == "/" || O == "%") && R == 0) {
      Bad |= !Off;
      return 0;
    }
    // The one quotient that does not fit.
    if ((O == "/" || O == "%") && R == -1)
      return O == "/" ? static_cast<long long>(0ULL - L) : 0;
    auto U = [](long long X) { return (unsigned long long)X; };
    return O == "+"    ? (long long)(U(L) + U(R))
           : O == "-"  ? (long long)(U(L) - U(R))
           : O == "*"  ? (long long)(U(L) * U(R))
           : O == "/"  ? L / R
           : O == "%"  ? L % R
           : O == "<<" ? (long long)(U(L) << (R & 63))
           : O == ">>" ? L >> (R & 63)
           : O == "&"  ? (L & R)
           : O == "|"  ? (L | R)
                       : (L ^ R);
  }
  long long ternary() {
    long long C = binary(0);
    if (!eat("?"))
      return C;
    Off += !C;
    long long A = assign();
    Off -= !C;
    if (!eat(":"))
      Bad = true;
    Off += !!C;
    long long B = assign();
    Off -= !!C;
    return C ? A : B;
  }
  long long binary(int Level) {
    if (Level == 10)
      return unary();
    long long L = binary(Level + 1);
    while (!Bad) {
      switch (Level) {
      case 0:
        if (!eat("||"))
          return L;
        Off += !!L;
        {
          long long R = binary(1);
          Off -= !!L;
          L = L || R;
        }
        continue;
      case 1:
        if (!eat("&&"))
          return L;
        Off += !L;
        {
          long long R = binary(2);
          Off -= !L;
          L = L && R;
        }
        continue;
      case 2:
        if (!eat("|", "|="))
          return L;
        L |= binary(3);
        continue;
      case 3:
        if (!eat("^", "="))
          return L;
        L ^= binary(4);
        continue;
      case 4:
        if (!eat("&", "&="))
          return L;
        L &= binary(5);
        continue;
      case 5:
        if (eat("=="))
          L = L == binary(6);
        else if (eat("!="))
          L = L != binary(6);
        else
          return L;
        continue;
      case 6:
        if (eat("<="))
          L = L <= binary(7);
        else if (eat(">="))
          L = L >= binary(7);
        else if (eat("<", "<"))
          L = L < binary(7);
        else if (eat(">", ">"))
          L = L > binary(7);
        else
          return L;
        continue;
      case 7:
        if (eat("<<", "="))
          L = apply("<<", L, binary(8));
        else if (eat(">>", "="))
          L = apply(">>", L, binary(8));
        else
          return L;
        continue;
      case 8:
        if (eat("+", "="))
          L = apply("+", L, binary(9));
        else if (eat("-", "="))
          L = apply("-", L, binary(9));
        else
          return L;
        continue;
      default:
        if (eat("*", "="))
          L = apply("*", L, unary());
        else if (eat("/", "="))
          L = apply("/", L, unary());
        else if (eat("%", "="))
          L = apply("%", L, unary());
        else
          return L;
        continue;
      }
    }
    return L;
  }
  long long unary() {
    llvm::scope_exit Up([&] { --Nest; });
    if (!deeper())
      return 0;
    if (eat("!", "="))
      return !unary();
    if (eat("~"))
      return ~unary();
    if (eat("-")) {
      skip();
      AfterMinus = I;
      return apply("-", 0, unary());
    }
    if (eat("+"))
      return unary();
    if (eat("(")) {
      long long V = comma();
      if (!eat(")"))
        Bad = true;
      return V;
    }
    skip();
    size_t E = I;
    while (E < T.size() && (isAlnum(T[E]) || T[E] == '_'))
      ++E;
    StringRef W = T.slice(I, E);
    bool Negative = I == AfterMinus;
    I = E;
    if (W.empty()) {
      Bad = true;
      return 0;
    }
    if (isDigit(W[0])) {
      unsigned long long Most = std::numeric_limits<long long>::max();
      APInt V;
      unsigned Radix = 0;
      if (W.size() > 1 && W[0] == '0' && isDigit(W[1]))
        Radix = 8;
      // The smallest number is one more than the largest.
      if (W.getAsInteger(Radix, V))
        Bad = true;
      else if (V.getActiveBits() <= 64 && V.getZExtValue() <= Most + Negative)
        return static_cast<long long>(V.getZExtValue());
      else
        Bad |= !Off;
      return 0;
    }
    return value(W);
  }
};
} // namespace

std::string Interp::arithmetic(StringRef Expr) {
  Out O;
  expandInto(O, Expr, true, false);
  if (StringRef(O.Cur.Text).trim().empty())
    return "0";
  bool Ok;
  long long V = Arith(S, O.Cur.Text).eval(&Ok);
  if (refused()) {
    ExpandError = true;
    return "";
  }
  if (!Ok) {
    S.err(S.Arg0 + ": arithmetic expression: syntax error: \"" + O.Cur.Text +
          "\"\n");
    ExpandError = true;
    return "";
  }
  return std::to_string(V);
}

//===--- Commands ---------------------------------------------------------===//

/// A file with the text that has no name any more; null if there is no room.
static FileRef temporaryDocument(StringRef Text) {
  int FD;
  SmallString<128> Path;
  if (sys::fs::createTemporaryFile("posix-utils", "doc", FD, Path))
    return nullptr;
  FileRef Out = std::make_shared<File>(FD), In;
  sys::RemoveFileOnSignal(Path);
  if (writeFD(FD, Text))
    In = openFile(std::string(Path), OpenMode::Read, nullptr);
  Out.reset();
  sys::fs::remove(Path);
  sys::DontRemoveFileOnSignal(Path);
  return In;
}

bool Interp::redirect(const std::vector<Redirect> &Rs,
                      std::map<int, FileRef> *Saved) {
  for (const Redirect &R : Rs) {
    if (Saved && !Saved->count(R.FD)) {
      auto It = S.FDs.find(R.FD);
      (*Saved)[R.FD] = It == S.FDs.end() ? nullptr : It->second;
    }
    if (R.K == Redirect::HereDoc) {
      std::string Body = R.Expand ? expandHereDoc(R.Body) : R.Body;
      if (ExpandError)
        return false;
      // A program in the background may go on when this process has ended and
      // nobody is left to write.
      FileRef Rd, Wr;
      if (Body.size() > 4096 && !S.Process->Pid)
        if (FileRef Document = temporaryDocument(Body)) {
          S.FDs[R.FD] = Document;
          continue;
        }
      if (!makePipe(Rd, Wr))
        return false;
      if (Body.size() <= 4096) {
        writeFD(Wr->fd(), Body);
      } else {
        // Larger than a pipe may hold: write it while the command reads.
        Helpers.emplace_back(
            Rd, [Body = std::move(Body), Wr] { writeFD(Wr->fd(), Body); });
      }
      S.FDs[R.FD] = Rd;
      continue;
    }
    std::string T = expandOne(R.Target.Raw);
    if (ExpandError)
      return false;
    if (R.K == Redirect::DupIn || R.K == Redirect::DupOut) {
      if (T == "-") {
        S.FDs.erase(R.FD);
        continue;
      }
      int N;
      if (StringRef(T).getAsInteger(10, N) || !S.FDs.count(N)) {
        S.err(S.Arg0 + ": " + T + ": bad file descriptor\n");
        return false;
      }
      FileRef Dup = S.FDs[N];
      S.FDs[R.FD] = Dup;
      continue;
    }
    std::string Err;
    OpenMode M = R.K == Redirect::In       ? OpenMode::Read
                 : R.K == Redirect::Out    ? OpenMode::Write
                 : R.K == Redirect::Append ? OpenMode::Append
                                           : OpenMode::ReadWrite;
    if (S.NoClobber && M == OpenMode::Write && !R.Clobber &&
        sys::fs::is_regular_file(S.path(T))) {
      S.err(S.Arg0 + ": cannot create " + T + ": File exists\n");
      return false;
    }
    FileRef Fl = S.open(T, M, &Err);
    if (!Fl) {
      S.err(S.Arg0 + ": cannot " + (M == OpenMode::Read ? "open " : "create ") +
            T + ": " + Err + "\n");
      return false;
    }
    S.FDs[R.FD] = Fl;
  }
  return true;
}

static void restoreFDs(ShellState &S, std::map<int, FileRef> &Saved) {
  for (auto &P : Saved) {
    if (P.second)
      S.FDs[P.first] = P.second;
    else
      S.FDs.erase(P.first);
  }
}

static bool isReserved(StringRef W) {
  return is_contained({"!", "{", "}", "case", "do", "done", "elif", "else",
                       "esac", "fi", "for", "if", "in", "then", "until",
                       "while"},
                      W);
}

static bool isBuiltin(StringRef Name) {
  return is_contained(
      {":",        ".",      "[",      "alias", "break",   "cd",     "command",
       "continue", "echo",   "eval",   "exec",  "exit",    "export", "false",
       "getopts",  "hash",   "kill",   "local", "printf",  "pwd",    "read",
       "readonly", "return", "set",    "shift", "test",    "times",  "trap",
       "true",     "type",   "ulimit", "umask", "unalias", "unset",  "wait"},
      Name);
}

int Interp::subshell(const std::function<int(Interp &)> &Fn) {
  ShellState Sub = S;
  Interp I(Sub, false);
  I.NoErrExit = NoErrExit;
  int RC = I.runExitTrap(Fn(I));
  I.endHelpers();
  S.Signaled = Sub.Signaled;
  return RC;
}

int Interp::runExitTrap(int RC) {
  auto It = Traps.find(0);
  if (It == Traps.end())
    return RC;
  std::string T = std::move(It->second);
  Traps.erase(It);
  F = None;
  TrapStatus = S.Status = RC;
  runText(T);
  return F == Exit ? S.Status : RC;
}

void Interp::setTrap(int Signal, const std::string *Action) {
  if (Action)
    Traps[Signal] = *Action;
  else
    Traps.erase(Signal);
  if (Signal && Action && Action->empty())
    S.Ignored |= 1u << Signal;
  else
    S.Ignored &= ~(1u << Signal);
  if (!Owner || !Signal)
    return;
  if (Action)
    S.Process->Trapped |= 1u << Signal;
  else
    S.Process->Trapped &= ~(1u << Signal);
}

/// Looks for a signal between two commands, and does what is to be done then.
void Interp::checkSignals() {
  int All = S.Interrupted ? 0 : interruption();
  int N = All ? All : S.Process->Signal.load(std::memory_order_relaxed);
  if (!N || F == Exit)
    return;
  auto It = Traps.find(N);
  if (It != Traps.end() && N != 9) {
    if (All)
      S.Interrupted = !takeInterruption();
    else if (!Owner)
      return;
    else
      S.Process->Signal = 0;
    if (It->second.empty())
      return;
    std::string T = It->second;
    int Before = S.Status;
    runText(T);
    if (F == None)
      S.Status = Before;
    return;
  }
  // The shell itself deals with it when this one is done.
  if (!All && !Owner && !S.deadly())
    return;
  doExit(128 + N);
  S.Signaled = true;
}

int Interp::background(const NodeRef &N) {
  auto Sub = std::make_shared<ShellState>(S);
  Sub->FDs[0] = openFile("/dev/null", OpenMode::Read, nullptr);
  auto J = std::make_unique<BackgroundJob>();
  Sub->Process = J->Process;
  Sub->Ignored |= 1u << 2 | 1u << 3; // POSIX: SIGINT and SIGQUIT
  // A native program has a number of its own, which others can use as well.
  auto Runs = [](const Word &W) {
    return StringRef(W.Raw).contains('`') || StringRef(W.Raw).contains("$(");
  };
  if (N->K != Node::Simple || any_of(N->Words, Runs) ||
      any_of(N->Assigns, [&](const auto &A) { return Runs(A.second); }))
    ShellProcess::identify(J->Process);
  // It may outlive the shell; what is no program of its own is waited for at
  // the end of this process, see finishBackground().
  noteBackground(J->Process);
  llvm::thread([Sub, N] {
    int RC;
    {
      Interp I(*Sub, true);
      I.checkSignals();
      // "( ... ) &" is one process, with the traps set in it.
      bool Paren = N->K == Node::Subshell && N->Redirs.empty();
      I.exec(Paren ? N->Kids[0] : N);
      I.checkSignals();
      RC = I.runExitTrap(Sub->Status);
    }
    Sub->FDs.clear();
    ShellProcess::identify(Sub->Process);
    Sub->Process->Status = RC;
    Sub->Process->Done = true;
    wakeWaiters();
  }).detach();
  waitUntil(std::chrono::steady_clock::now() + std::chrono::hours(24),
            [&] { return J->Process->Pid != 0; });
  S.LastJob = J->Process->Pid;
  Jobs.push_back(std::move(J));
  return S.Status = 0;
}

int Interp::wait(const Strings &Args) {
  auto One = [&](BackgroundJob &J) {
    ShellProcess &P = *J.Process;
    int N = 0;
    while (!P.Done) {
      N = S.deadly() ? S.deadly() : S.Process->Signal.load();
      if (N)
        return 128 + N;
      waitUntil(std::chrono::steady_clock::now() + std::chrono::hours(1),
                [&] { return P.Done || S.deadly() || S.Process->Signal; });
    }
    return P.Status;
  };
  if (Args.size() == 1) {
    for (auto &J : Jobs)
      if (int RC = One(*J); !J->Process->Done)
        return RC;
    Jobs.clear();
    return 0;
  }
  int RC = 0;
  for (size_t I = 1; I < Args.size(); ++I) {
    long long N;
    if (StringRef(Args[I]).getAsInteger(10, N))
      return S.fail(S.Arg0, "wait: unsupported operand '" + Args[I] + "'", 2);
    RC = 127;
    for (auto &J : Jobs)
      if (J->Process->Pid == N)
        RC = One(*J);
  }
  return RC;
}

int Interp::kill(const Strings &Args) {
  size_t I = 1;
  int Signal = 15;
  auto Bad = [&](StringRef What) {
    return S.fail(S.Arg0, ("kill: " + What).str(), 2);
  };
  if (I < Args.size() && Args[I] == "-l") {
    if (I + 1 == Args.size()) {
      std::string L;
      for (int N = 1; N < 32; ++N)
        if (!signalName(N).empty())
          L += (L.empty() ? "" : " ") + signalName(N).str();
      S.out(L + "\n");
      return 0;
    }
    int N = signalNumber(Args[I + 1]);
    if (int X; N < 0 && !StringRef(Args[I + 1]).getAsInteger(10, X) && X > 128)
      N = X - 128;
    if (N < 0 || signalName(N).empty())
      return Bad("invalid signal number: " + Args[I + 1]);
    S.out(isDigit(Args[I + 1][0]) ? signalName(N).str() + "\n"
                                  : std::to_string(N) + "\n");
    return 0;
  }
  if (I < Args.size() && Args[I].size() > 1 && Args[I][0] == '-' &&
      Args[I] != "--") {
    StringRef N = StringRef(Args[I]).drop_front();
    if (N == "s" && I + 1 < Args.size())
      N = Args[++I];
    Signal = signalNumber(N);
    if (Signal < 0)
      return Bad(("unknown signal: " + N).str());
    ++I;
  }
  if (I < Args.size() && Args[I] == "--")
    ++I;
  if (I >= Args.size())
    return Bad("usage: kill [-s signal | -signal] pid...");
  int RC = 0;
  for (; I < Args.size(); ++I) {
    long long N;
    if (StringRef(Args[I]).getAsInteger(10, N))
      return Bad("unsupported operand '" + Args[I] + "'");
    if (std::error_code EC = sendSignal(N, Signal))
      RC = S.fail(S.Arg0, "kill: (" + Args[I] + ") - " + EC.message());
  }
  return RC;
}

int Interp::pipeline(const Node &N) {
  int RC = 0;
  if (N.Kids.size() == 1) {
    if (N.Negate)
      ++NoErrExit;
    RC = exec(N.Kids[0]);
    if (N.Negate)
      --NoErrExit;
  } else {
    std::vector<llvm::thread> Threads;
    std::vector<int> RCs(N.Kids.size());
    FileRef In;
    for (size_t I = 0; I < N.Kids.size(); ++I) {
      auto Sub = std::make_shared<ShellState>(S);
      if (In)
        Sub->FDs[0] = In;
      In.reset();
      if (I + 1 < N.Kids.size()) {
        FileRef R, W;
        if (!makePipe(R, W)) {
          RC = S.fail(S.Arg0, "cannot create a pipe");
          break;
        }
        Sub->FDs[1] = W;
        In = R;
      }
      const NodeRef &K = N.Kids[I];
      int *Res = &RCs[I];
      unsigned NE = NoErrExit + N.Negate;
      Threads.emplace_back([Sub, K, Res, NE]() mutable {
        {
          Interp P(*Sub, false);
          P.NoErrExit = NE;
          *Res = P.runExitTrap(P.exec(K));
        }
        // The pipe ends close here, not with the last stage.
        Sub->FDs.clear();
      });
    }
    In.reset();
    for (llvm::thread &T : Threads)
      T.join();
    if (!RC)
      RC = RCs.back();
    if (S.PipeFail)
      for (int R : RCs)
        RC = R ? R : RC;
  }
  if (F == Exit)
    return S.Status;
  if (N.Negate)
    return S.Status = !RC;
  return S.Status = checkErrExit(RC);
}

int Interp::exec(const NodeRef &N) {
  if (F != None)
    return S.Status;
  checkSignals();
  if (F != None || S.NoExec)
    return S.Status;
  SaveAndRestore<unsigned> Level(S.Depth, S.Depth + 1);
  if (S.Depth > 8000) {
    doExit(S.fail(S.Arg0,
                  "commands go too deep; does a function call itself "
                  "for ever?",
                  2));
    return S.Status;
  }
  switch (N->K) {
  case Node::Simple:
    return S.Status = checkErrExit(simple(*N));
  case Node::Pipeline:
    return pipeline(*N);
  case Node::And:
  case Node::Or: {
    ++NoErrExit;
    int RC = exec(N->Kids[0]);
    --NoErrExit;
    if (F != None || (RC == 0) != (N->K == Node::And))
      return RC;
    return exec(N->Kids[1]);
  }
  case Node::List: {
    for (size_t I = 0; I < N->Kids.size() && F == None; ++I) {
      if (!N->Background[I]) {
        exec(N->Kids[I]);
        continue;
      }
      background(N->Kids[I]);
    }
    return S.Status;
  }
  case Node::Function:
    S.Functions[N->Name] = N->Kids[0];
    return S.Status = 0;
  default:
    break;
  }

  std::map<int, FileRef> Saved;
  if (!N->Redirs.empty() && !redirect(N->Redirs, &Saved)) {
    restoreFDs(S, Saved);
    if (expandFailed())
      return S.Status;
    return S.Status = checkErrExit(2);
  }
  int RC = 0;
  // break and continue: true to leave the loop.
  auto LoopFlow = [&] {
    if (F == Break) {
      if (--FlowCount == 0)
        F = None;
      return true;
    }
    if (F == Continue) {
      if (--FlowCount == 0) {
        F = None;
        return false;
      }
      return true;
    }
    return F != None;
  };
  switch (N->K) {
  case Node::Group:
    RC = exec(N->Kids[0]);
    break;
  case Node::Subshell: {
    const NodeRef &K = N->Kids[0];
    RC = subshell([&](Interp &I) { return I.exec(K); });
    checkErrExit(RC);
    break;
  }
  case Node::If: {
    size_t I = 0;
    bool Done = false;
    size_t End = N->Kids.size() - (N->HasElse ? 1 : 0);
    for (; I + 1 < End; I += 2) {
      ++NoErrExit;
      int C = exec(N->Kids[I]);
      --NoErrExit;
      if (F != None) {
        Done = true;
        RC = C;
        break;
      }
      if (C == 0) {
        RC = exec(N->Kids[I + 1]);
        Done = true;
        break;
      }
    }
    if (!Done && N->HasElse)
      RC = exec(N->Kids.back());
    break;
  }
  case Node::While:
  case Node::Until: {
    ++Loops;
    while (F == None) {
      ++NoErrExit;
      int C = exec(N->Kids[0]);
      --NoErrExit;
      if (F != None) {
        if (LoopFlow())
          break;
        continue;
      }
      if ((C == 0) != (N->K == Node::While))
        break;
      RC = exec(N->Kids[1]);
      if (LoopFlow())
        break;
    }
    --Loops;
    break;
  }
  case Node::For: {
    Strings Items = N->HasIn ? expandWords(N->Words) : S.Positional;
    if (expandFailed()) {
      RC = 2;
      break;
    }
    ++Loops;
    for (const std::string &V : Items) {
      S.set(N->Name, V);
      if (refused()) {
        doExit(RC = 2);
        break;
      }
      RC = exec(N->Kids[0]);
      if (LoopFlow())
        break;
    }
    --Loops;
    break;
  }
  case Node::Case: {
    std::string V = expandOne(N->Words[0].Raw);
    if (expandFailed()) {
      RC = 2;
      break;
    }
    bool Matched = false;
    for (const CaseItem &C : N->Items) {
      for (size_t I = 0; I < C.Patterns.size() && !Matched && !ExpandError; ++I)
        Matched = globMatch(expandPattern(C.Patterns[I].Raw), V);
      if (expandFailed()) {
        RC = 2;
        break;
      }
      if (!Matched)
        continue;
      RC = exec(C.Body);
      if (!C.FallThrough || F != None)
        break;
    }
    break;
  }
  default:
    break;
  }
  restoreFDs(S, Saved);
  if (F == Exit)
    return S.Status;
  return S.Status = RC;
}

int Interp::simple(const Node &N) {
  CurLine = N.Line;
  unsigned Ran = Substitutions;
  int Before = S.Status;
  Strings Args = expandWords(N.Words, /*Command=*/true);
  if (expandFailed())
    return 2;
  bool Special = !Args.empty() &&
                 StringSwitch<bool>(Args[0])
                     .Cases({":", ".", "break", "continue", "eval", "exec",
                             "exit", "export", "readonly", "return", "set",
                             "shift", "times", "trap", "unset"},
                            true)
                     .Default(false);
  // exec with only redirections changes the shell itself.
  bool Permanent = Args.size() == 1 && Args[0] == "exec";
  std::map<int, FileRef> Saved;
  if (!redirect(N.Redirs, Permanent ? nullptr : &Saved)) {
    restoreFDs(S, Saved);
    if (!expandFailed() && Special)
      doExit(2);
    return 2;
  }
  if (Args.empty()) {
    for (const auto &A : N.Assigns) {
      std::string V = expandOne(A.second.Raw, true);
      S.set(A.first, V);
      if (refused()) {
        doExit(2);
        break;
      }
      if (S.XTrace)
        S.err("+ " + A.first + "=" + V + "\n");
    }
    restoreFDs(S, Saved);
    expandFailed();
    // The status of the last command substitution, if there was one.
    if (F != Exit)
      S.Status = Ran == Substitutions ? 0 : SubstStatus;
    return S.Status;
  }
  S.Status = Before;
  std::vector<std::pair<std::string, std::optional<ShellVar>>> Old;
  for (const auto &A : N.Assigns) {
    if (S.Refused)
      break;
    std::string V = expandOne(A.second.Raw, true);
    if (ExpandError)
      break;
    if (!Special) {
      auto It = S.Vars.find(A.first);
      Old.push_back({A.first, It == S.Vars.end()
                                  ? std::nullopt
                                  : std::optional<ShellVar>(It->second)});
      S.set(A.first, V, 1);
    } else {
      S.set(A.first, V, Args[0] == "exec" ? 1 : -1);
    }
  }
  bool Failed = expandFailed(), Run = !refused() && !Failed;
  if (S.XTrace && Run)
    S.err("+ " + llvm::join(Args, " ") + "\n");
  int RC = 2;
  if (Run)
    RC = command(Args);
  else
    doExit(2);
  for (auto &P : llvm::reverse(Old)) {
    if (P.second)
      S.Vars[P.first] = *P.second;
    else
      S.Vars.erase(P.first);
  }
  if (!Permanent)
    restoreFDs(S, Saved);
  return RC;
}

int Interp::command(const Strings &Args, bool SkipFunctions) {
  if (!SkipFunctions) {
    auto It = S.Functions.find(Args[0]);
    if (It != S.Functions.end()) {
      NodeRef Body = It->second;
      // More may follow the first program of it.
      ShellProcess::identify(S.Process);
      Strings Pos(Args.begin() + 1, Args.end());
      std::swap(Pos, S.Positional);
      S.Locals.emplace_back();
      ++FunctionDepth;
      int RC = exec(Body);
      --FunctionDepth;
      for (auto &L : S.Locals.back()) {
        if (L.second)
          S.Vars[L.first] = std::move(*L.second);
        else
          S.Vars.erase(L.first);
      }
      S.Locals.pop_back();
      std::swap(Pos, S.Positional);
      if (F == Return) {
        F = None;
        RC = S.Status;
      }
      return RC;
    }
  }
  // These take "--", but otherwise no options in the usual form.
  if (Args.size() > 1 && Args[1] == "--" &&
      is_contained({"export", "readonly", "unset", "local", "umask", "shift",
                    "trap", "wait", ".", "eval", "exec", "command", "type",
                    "sleep", "expr"},
                   StringRef(Args[0]))) {
    Strings A = Args;
    A.erase(A.begin() + 1);
    return command(A, true);
  }
  bool Handled = false;
  S.Broken = false;
  S.Signaled = false;
  S.WriteError = {};
  // $! must not wait for the end of it.
  if (!S.Process->Pid && (isBuiltin(Args[0]) || findApplet(Args[0])))
    ShellProcess::identify(S.Process);
  bool Mild = std::exchange(ByCommand, false);
  int RC = builtin(Args, &Handled, Mild);
  if (refused()) {
    RC = 2;
    if (!Mild && is_contained({"export", "readonly", "local"}, Args[0]))
      doExit(RC);
  }
  std::error_code ReadError;
  if (!Handled) {
    Applet A = findApplet(Args[0]);
    if (!A)
      return external(Args);
    takeReadError();
    RC = A(S, Args);
    ReadError = takeReadError();
    if (Args[0] == "sed") // it stops at such an error, and has told of it
      ReadError = {};
  }
  if (!S.Broken) {
    // Output that got lost, on a full disk for example, is an error, and so is
    // input that went missing.
    bool Lost = S.WriteError && F == None;
    if (Lost || ReadError) {
      std::string Why = (Lost ? S.WriteError : ReadError).message();
      if (Lost)
        S.WriteError = {};
      S.fail(Args[0], (Lost ? "write error: " : "read error: ") + Why);
      if (RC)
        return RC;
      // For these, 1 has another meaning.
      return Args[0] == "sed" ? 4
             : is_contained({"grep", "egrep", "fgrep", "awk", "sort", "diff",
                             "cmp", "expr", "tar"},
                            StringRef(Args[0]))
                 ? 2
                 : 1;
    }
    return RC;
  }
  // What SIGPIPE does: it ends the program that writes, which for a command
  // that is part of the shell is the shell.
  S.Broken = false;
  if (S.deadly())
    return 128 + S.deadly();
  if (auto It = Traps.find(13); It != Traps.end())
    return S.fail(Args[0], "write error: Broken pipe");
  S.Signaled = true;
  if (Handled || Args[0] == "echo" || Args[0] == "printf")
    doExit(141);
  return 141;
}

int Interp::script(const std::string &Path, const Strings &Args, bool Bash,
                   const Strings &Options) {
  ErrorOr<std::string> Buf = readText(Path);
  if (!Buf)
    return notRun(Args[0] + ": " + Buf.getError().message(), 126);
  ShellState Sub;
  if (!S.Process->Pid) {
    // In the background, it is what $! stands for.
    ShellProcess::identify(S.Process);
    Sub.Process = S.Process;
    Sub.Pid = S.Process->Pid;
  }
  Sub.FDs = S.FDs;
  Sub.Cwd = S.Cwd;
  Sub.importEnvironment(S.envStrings());
  Sub.Umask = S.Umask;
  Sub.Limits = S.Limits;
  Sub.Bash = Bash;
  Sub.Ignored = S.Ignored;
  Sub.Depth = S.Depth + 20; // this takes more of the stack
  Sub.Arg0 = Args[0];
  size_t I = 0;
  bool Command = false, Stdin = false;
  if (!Sub.parseOptions(Options, I, Command, Stdin))
    return 2;
  Sub.Positional.assign(Args.begin() + 1, Args.end());
  return Sub.run(*Buf);
}

int Interp::external(const Strings &Args) {
  const std::string *Path = S.get("PATH");
  // Recursive makes stay with this program, whatever make is on the PATH.
  bool Self = Args[0] == "make" || Args[0] == "gmake";
  std::string P =
      Self ? selfPath() : findProgram(Args[0], Path ? *Path : "", S.Cwd);
#ifdef _WIN32
  // What is there is no Windows program (a mounted Unix tree, wine).
  if (StringRef(Args[0]).starts_with("/bin/") ||
      StringRef(Args[0]).starts_with("/usr/bin/"))
    P.clear();
#endif
  if (P.empty()) {
    // /bin/sh, /usr/bin/install and the like, where they do not exist.
    StringRef Base = StringRef(Args[0]).rsplit('/').second;
    if (!Base.empty())
      if (Applet A = findApplet(Base)) {
        Strings B = Args;
        B[0] = Base.str();
        ShellProcess::identify(S.Process);
        return A(S, B);
      }
    bool Slash = StringRef(Args[0]).contains('/');
    if (Slash && pathExists(S.path(Args[0])))
      return notRun(Args[0] + ": Permission denied", 126);
    return notRun(Args[0] + ": not found", 127);
  }
  // Shell scripts run in this process; other "#!" scripts need their
  // interpreter named on Windows.
  Strings Full = Args;
  if (Self) // also when this process runs under the name sh
    Full.insert(Full.begin() + 1, {"--applet", "make"});
  if (FileRef Fl = openFile(P, OpenMode::Read, nullptr)) {
    char Head[256];
    long N = readFD(Fl->fd(), Head, sizeof(Head));
    StringRef H(Head, N > 0 ? N : 0);
    if (H.consume_front("#!")) {
      SmallVector<StringRef, 4> W;
      H.take_until([](char C) { return C == '\n' || C == '\r'; })
          .trim()
          .split(W, ' ', -1, false);
      size_t I = 0;
      if (!W.empty() && W[0].rsplit('/').second == "env")
        I = W.size() > 1 && W[1] == "-S" ? 2 : 1;
      if (I < W.size()) {
        StringRef Name = W[I].contains('/') ? W[I].rsplit('/').second : W[I];
        if (Name == "sh" || Name == "dash" || Name == "ksh" ||
            (Name == "bash" &&
             findProgram("bash", Path ? *Path : "", S.Cwd).empty())) {
          Strings Options; // as in "#!/bin/sh -e"
          for (StringRef O : ArrayRef(W).drop_front(I + 1))
            Options.push_back(O.str());
          return script(P, Args, Name == "bash", Options);
        }
#ifdef _WIN32
        std::string IP = findProgram(Name, Path ? *Path : "", S.Cwd);
        if (IP.empty())
          return notRun(Args[0] + ": " + Name.str() + ": not found", 127);
        Full[0] = P;
        for (size_t J = W.size(); J-- > I + 1;)
          Full.insert(Full.begin(), W[J].str());
        Full.insert(Full.begin(), IP);
        P = IP;
#endif
      }
#ifdef _WIN32
    } else if (StringRef(P).ends_with_insensitive(".bat") ||
               StringRef(P).ends_with_insensitive(".cmd")) {
      // A batch file, which runProcess() gives to cmd.exe.
#endif
    } else if (N >= 0 && !H.contains('\0') &&
               !H.starts_with("\x7f"
                              "ELF") &&
               !H.starts_with("MZ")) {
      // POSIX: a file that is not an executable is a script of this shell.
      return script(P, Args, false);
    }
  }
  FileRef FDs[3];
  for (int I = 0; I < 3; ++I) {
    auto It = S.FDs.find(I);
    if (It != S.FDs.end())
      FDs[I] = It->second;
  }
  std::string Err;
  int RC = runProcess(P, Full, S.envStrings(), S.Cwd, FDs, &Err, S.Umask,
                      &S.FDs, S.Process, &S.Signaled, S.Ignored, &S.Limits);
  if (RC < 0)
    return notRun(Args[0] + ": " + Err, 126);
  return RC;
}

//===--- Built-in commands ------------------------------------------------===//

static std::string quoteValue(StringRef V) {
  std::string R = "'";
  for (char C : V)
    if (C == '\'')
      R += "'\\''";
    else
      R += C;
  return R + "'";
}

/// The limits are those of the programs this shell starts: what it does itself
/// happens in a process that others share.
int Interp::ulimit(const Strings &Args) {
  struct Resource {
    char Letter;
    int Id;
    unsigned Unit;
    const char *Name;
  };
#ifdef _WIN32
  static const Resource All[] = {{'f', 0, 512, "file size (blocks)"}};
#else
  static const Resource All[] = {
      {'c', RLIMIT_CORE, 512, "core file size (blocks)"},
      {'d', RLIMIT_DATA, 1024, "data segment (kbytes)"},
      {'f', RLIMIT_FSIZE, 512, "file size (blocks)"},
      {'n', RLIMIT_NOFILE, 1, "open files"},
      {'s', RLIMIT_STACK, 1024, "stack size (kbytes)"},
      {'t', RLIMIT_CPU, 1, "cpu time (seconds)"},
#ifdef RLIMIT_AS
      {'v', RLIMIT_AS, 1024, "address space (kbytes)"},
#endif
#ifdef RLIMIT_MEMLOCK
      {'l', RLIMIT_MEMLOCK, 1024, "locked memory (kbytes)"},
#endif
#ifdef RLIMIT_NPROC
      {'u', RLIMIT_NPROC, 1, "processes"},
      {'p', RLIMIT_NPROC, 1, "processes"},
#endif
  };
#endif
  const uint64_t None = ~uint64_t(0);
  auto Get = [&](int Id) {
    if (auto It = S.Limits.find(Id); It != S.Limits.end())
      return It->second;
    std::pair<uint64_t, uint64_t> L{None, None};
#ifndef _WIN32
    struct rlimit R;
    if (!::getrlimit(static_cast<decltype(RLIMIT_CPU)>(Id), &R))
      L = {R.rlim_cur == RLIM_INFINITY ? None : uint64_t(R.rlim_cur),
           R.rlim_max == RLIM_INFINITY ? None : uint64_t(R.rlim_max)};
#endif
    return L;
  };
  bool Hard = false, Soft = false, Every = false;
  char Letter = 'f';
  size_t I = 1;
  for (; I < Args.size() && Args[I].size() > 1 && Args[I][0] == '-'; ++I)
    for (char O : StringRef(Args[I]).drop_front()) {
      if (O == 'H')
        Hard = true;
      else if (O == 'S')
        Soft = true;
      else if (O == 'a')
        Every = true;
      else
        Letter = O;
    }
  auto Text = [&](const Resource &R) {
    auto L = Get(R.Id);
    uint64_t V = Hard && !Soft ? L.second : L.first;
    return (V == None ? "unlimited" : std::to_string(V / R.Unit)) + "\n";
  };
  if (Every) {
    for (const Resource &R : All)
      if (R.Letter != 'p')
        S.out("-" + std::string(1, R.Letter) + ": " + R.Name +
              std::string(28 - StringRef(R.Name).size(), ' ') + Text(R));
    return 0;
  }
  const Resource *R =
      find_if(All, [&](const Resource &X) { return X.Letter == Letter; });
  if (R == std::end(All))
    return S.fail(S.Arg0, std::string("ulimit: unsupported option -") + Letter,
                  2);
  if (I >= Args.size()) {
    S.out(Text(*R));
    return 0;
  }
  uint64_t V = None;
  if (Args[I] != "unlimited" && StringRef(Args[I]).getAsInteger(10, V))
    return S.fail(S.Arg0, "ulimit: Illegal number: " + Args[I], 2);
  if (V != None)
    V *= R->Unit;
#ifdef _WIN32
  if (V != None)
    return S.fail(S.Arg0, "ulimit: there are no such limits on this system");
#else
  auto L = Get(R->Id);
  if (Soft == Hard || Hard) {
    if (V > L.second && ::geteuid())
      return S.fail(S.Arg0, "ulimit: error setting limit: Operation not "
                            "permitted");
    L.second = V;
  } else if (V > L.second) {
    return S.fail(S.Arg0, "ulimit: error setting limit: Invalid argument");
  }
  if (Soft == Hard || Soft)
    L.first = V;
  L.first = std::min(L.first, L.second);
  S.Limits[R->Id] = L;
#endif
  return 0;
}

int Interp::builtin(const Strings &Args, bool *Handled, bool Mild) {
  *Handled = true;
  StringRef C = Args[0];
  size_t N = Args.size();
  auto Num = [&](size_t I, int Def) {
    int V = Def;
    if (I < N)
      StringRef(Args[I]).getAsInteger(10, V);
    return V;
  };
  if (C == ":" || C == "true")
    return 0;
  if (C == "false")
    return 1;
  if (C == "test" || C == "[") {
    Strings A(Args.begin() + 1, Args.end());
    if (C == "[") {
      if (A.empty() || A.back() != "]")
        return S.fail("[", "missing ]", 2);
      A.pop_back();
    }
    return evalTest(S, A, C);
  }
  auto Unsupported = [&](StringRef A) {
    return S.fail(S.Arg0, (C + ": unsupported option " + A).str(), 2);
  };
  if (C == "alias") {
    int RC = 0;
    if (N == 1)
      for (const auto &A : S.Aliases)
        S.out(A.first + "=" + quoteValue(A.second) + "\n");
    for (size_t I = 1; I < N; ++I) {
      auto [Name, Value] = StringRef(Args[I]).split('=');
      if (StringRef(Args[I]).contains('='))
        S.Aliases[Name.str()] = Value.str();
      else if (auto It = S.Aliases.find(Args[I]); It != S.Aliases.end())
        S.out(It->first + "=" + quoteValue(It->second) + "\n");
      else
        RC = S.fail(S.Arg0, "alias: " + Args[I] + ": not found");
    }
    return RC;
  }
  if (C == "unalias") {
    int RC = 0;
    for (size_t I = 1; I < N; ++I) {
      if (Args[I] == "-a")
        S.Aliases.clear();
      else if (!S.Aliases.erase(Args[I]))
        RC = S.fail(S.Arg0, "unalias: " + Args[I] + ": not found");
    }
    return RC;
  }
  if (C == "kill")
    return kill(Args);
  if (C == "cd") {
    size_t I = 1;
    bool Real = false;
    for (; I < N && Args[I].size() > 1 && Args[I][0] == '-'; ++I) {
      if (Args[I] == "--") {
        ++I;
        break;
      }
      if (Args[I] != "-L" && Args[I] != "-P")
        return Unsupported(Args[I]);
      Real = Args[I] == "-P";
    }
    std::string D;
    bool Print = false;
    if (I < N) {
      D = Args[I];
      if (D == "-") {
        const std::string *O = S.get("OLDPWD");
        D = O ? *O : ".";
        Print = true;
      }
    } else if (const std::string *H = S.get("HOME")) {
      D = *H;
    }
    // CDPATH is for names, not for "/x", "./x" or "../x".
    if (const std::string *Dirs = S.get("CDPATH");
        Dirs && I < N && !D.empty() && !isAbsolute(D) &&
        !is_contained({".", ".."}, StringRef(D).split('/').first))
      for (StringRef Up : splitPathList(*Dirs)) {
        std::string At = joinPath(Up.empty() ? "." : Up, D);
        if (sys::fs::is_directory(S.path(At))) {
          Print |= !Up.empty() && Args[I] != "-";
          D = At;
          break;
        }
      }
    std::string New = cleanPath(S.path(D));
    if (Real) {
      // Links first and ".." after that, unlike without -P.
      if (std::string R; !realPath(joinPath(S.Cwd, D), MissingParts::None, R))
        New = R;
    }
    if (!D.empty() && !sys::fs::is_directory(New))
      return S.fail(S.Arg0, "cd: can't cd to " + D, 2);
    S.set("OLDPWD", S.Cwd);
    S.Cwd = New;
    S.set("PWD", New);
    if (Print)
      S.out(New + "\n");
    return 0;
  }
  if (C == "pwd") {
    std::string D = S.Cwd;
    if (N > 1 && Args[1] != "-P" && Args[1] != "-L")
      return Unsupported(Args[1]);
    if (N > 1 && Args[1] == "-P") {
      if (std::string R; !realPath(D, MissingParts::None, R))
        D = R;
    }
    S.out(D + "\n");
    return 0;
  }
  if (C == "exit") {
    if (int V; N > 1 && StringRef(Args[1]).getAsInteger(10, V)) {
      S.fail(S.Arg0, "exit: Illegal number: " + Args[1]);
      doExit(2);
      return 2;
    }
    // In the EXIT trap, a plain "exit" keeps the status the shell had.
    doExit(Num(1, TrapStatus >= 0 ? TrapStatus : S.Status) & 0xff);
    return S.Status;
  }
  if (C == "return") {
    S.Status = Num(1, S.Status) & 0xff;
    F = Return;
    return S.Status;
  }
  if (C == "break" || C == "continue") {
    if (Loops) {
      FlowCount = std::min<unsigned>(std::max(Num(1, 1), 1), Loops);
      F = C == "break" ? Break : Continue;
    }
    return 0;
  }
  if (C == "eval") {
    Strings A(Args.begin() + 1, Args.end());
    return runText(llvm::join(A, " "));
  }
  if (C == ".") {
    if (N < 2)
      return S.fail(S.Arg0, ".: file name expected", 2);
    std::string P = S.path(Args[1]);
    if (!StringRef(Args[1]).contains('/')) {
      const std::string *Path = S.get("PATH");
      for (StringRef D : splitPathList(Path ? *Path : ""))
        if (sys::fs::is_regular_file(joinPath(S.path(D), Args[1]))) {
          P = joinPath(S.path(D), Args[1]);
          break;
        }
    }
    ErrorOr<std::string> Buf = std::string();
    std::string Err;
    if (!StringRef(Args[1]).starts_with("/dev/"))
      Buf = readText(P);
    else if (slurp(S, Args[1], *Buf, &Err)) // a descriptor of this shell
      Buf = decodeText(*Buf, /*Console=*/false);
    else
      Buf = std::make_error_code(std::errc::no_such_file_or_directory);
    if (!Buf) {
      S.fail(S.Arg0, ".: cannot open " + Args[1], 2);
      if (!Mild)
        doExit(2);
      return 2;
    }
    int RC = runText(*Buf);
    if (F == Return) {
      F = None;
      RC = S.Status;
    }
    return RC;
  }
  if (C == "exec") {
    if (N == 1)
      return 0;
    Strings A(Args.begin() + 1, Args.end());
    // The program takes the place of the shell and of its traps, unless it
    // cannot be run.
    std::map<int, std::string> Old = Traps;
    for (const auto &T : Old)
      if (!T.second.empty())
        setTrap(T.first, nullptr);
    NotRun = false;
    int RC = command(A, true);
    if (NotRun)
      for (const auto &T : Old)
        setTrap(T.first, &T.second);
    doExit(RC);
    return RC;
  }
  if (C == "command") {
    size_t I = 1;
    bool V = false;
    for (; I < N && StringRef(Args[I]).starts_with("-"); ++I) {
      if (Args[I] != "-v" && Args[I] != "-V" && Args[I] != "-p")
        return Unsupported(Args[I]);
      V |= Args[I] != "-p";
    }
    if (I >= N)
      return 0;
    ByCommand = !V;
    if (!V)
      return command(Strings(Args.begin() + I, Args.end()), true);
    bool H = S.Functions.count(Args[I]) || findApplet(Args[I]) ||
             Args[I] == "make" || isBuiltin(Args[I]) || isReserved(Args[I]);
    if (H) {
      S.out(Args[I] + "\n");
      return 0;
    }
    const std::string *Path = S.get("PATH");
    std::string P = findProgram(Args[I], Path ? *Path : "", S.Cwd);
    if (P.empty())
      return 127;
    S.out(P + "\n");
    return 0;
  }
  if (C == "type" || C == "hash") {
    int RC = 0;
    for (size_t I = 1; I < N; ++I) {
      if (Args[I].size() > 1 && Args[I][0] == '-' &&
          !(C == "hash" && Args[I] == "-r"))
        return Unsupported(Args[I]);
      if (C == "hash")
        continue; // nothing is remembered
      const std::string *Path = S.get("PATH");
      std::string P = findProgram(Args[I], Path ? *Path : "", S.Cwd);
      if (S.Aliases.count(Args[I]))
        S.out(Args[I] + " is an alias for " + S.Aliases[Args[I]] + "\n");
      else if (isReserved(Args[I]))
        S.out(Args[I] + " is a shell keyword\n");
      else if (S.Functions.count(Args[I]))
        S.out(Args[I] + " is a shell function\n");
      else if (isBuiltin(Args[I]) || findApplet(Args[I]))
        S.out(Args[I] + " is a shell builtin\n");
      else if (!P.empty())
        S.out(Args[I] + " is " + P + "\n");
      else
        RC = S.fail(S.Arg0, Args[I] + ": not found", 127);
    }
    return RC;
  }
  if (C == "export" || C == "readonly") {
    if (N == 1 || Args[1] == "-p") {
      for (const auto &V : S.Vars)
        if (C == "export" ? V.second.Exported : V.second.ReadOnly)
          S.out(C.str() + " " + V.first + "=" + quoteValue(V.second.Value) +
                "\n");
      return 0;
    }
    for (size_t I = 1; I < N; ++I) {
      if (Args[I].size() > 1 && Args[I][0] == '-')
        return Unsupported(Args[I]);
      auto [Name, Value] = StringRef(Args[I]).split('=');
      if (!isName(Name))
        return S.fail(S.Arg0, C.str() + ": " + Args[I] + ": bad variable name",
                      2);
      if (StringRef(Args[I]).contains('=')) {
        S.set(Name, Value);
        if (S.Refused)
          return 2;
      } else if (!S.Vars.count(Name.str())) {
        S.Vars[Name.str()].Set = false;
      }
      if (C == "export")
        S.Vars[Name.str()].Exported = true;
      else
        S.Vars[Name.str()].ReadOnly = true;
    }
    return 0;
  }
  if (C == "local") {
    if (S.Locals.empty())
      return S.fail(S.Arg0, "local: not in a function", 2);
    for (size_t I = 1; I < N; ++I) {
      auto [Name, Value] = StringRef(Args[I]).split('=');
      if (!isName(Name))
        return S.fail(S.Arg0, "local: " + Args[I] + ": bad variable name", 2);
      auto It = S.Vars.find(Name.str());
      S.Locals.back().try_emplace(
          Name.str(), It == S.Vars.end() ? std::nullopt
                                         : std::optional<ShellVar>(It->second));
      // Without a value it keeps the one of the caller, as in dash.
      if (StringRef(Args[I]).contains('='))
        S.set(Name, Value);
    }
    return 0;
  }
  if (C == "unset") {
    bool Fn = false;
    for (size_t I = 1; I < N; ++I) {
      if (Args[I] == "-f")
        Fn = true;
      else if (Args[I] == "-v")
        Fn = false;
      else if (Args[I].size() > 1 && Args[I][0] == '-')
        return Unsupported(Args[I]);
      else if (Fn)
        S.Functions.erase(Args[I]);
      else if (auto It = S.Vars.find(Args[I]);
               It != S.Vars.end() && It->second.ReadOnly) {
        if (!Mild)
          doExit(2);
        return S.fail(S.Arg0, "unset: " + Args[I] + ": is read only", 2);
      } else {
        S.Vars.erase(Args[I]);
      }
    }
    return 0;
  }
  if (C == "shift") {
    size_t K = Num(1, 1);
    if (K > S.Positional.size())
      return S.fail(S.Arg0, "shift: can't shift that many", 2);
    S.Positional.erase(S.Positional.begin(), S.Positional.begin() + K);
    return 0;
  }
  if (C == "set") {
    auto Bad = [&](StringRef A) {
      int RC = Unsupported(A);
      if (!S.Bash && !Mild) // POSIX: an error in this one ends the shell
        doExit(RC);
      return RC;
    };
    if (N == 1) {
      for (const auto &V : S.Vars)
        if (V.second.Set && isName(V.first))
          S.out(V.first + "=" + quoteValue(V.second.Value) + "\n");
      return 0;
    }
    size_t I = 1;
    for (; I < N; ++I) {
      StringRef A = Args[I];
      if (A == "--" || A == "-") {
        ++I;
        S.Positional.assign(Args.begin() + I, Args.end());
        return 0;
      }
      if (A.size() < 2 || (A[0] != '-' && A[0] != '+'))
        break;
      bool On = A[0] == '-';
      for (char O : A.drop_front()) {
        if (O != 'o') {
          if (!S.option(StringRef(&O, 1), On))
            return Bad(std::string(1, A[0]) + O);
          continue;
        }
        if (I + 1 < N) {
          if (!S.option(Args[++I], On))
            return Bad("-o " + Args[I]);
          continue;
        }
        for (const ShellOption &X : ShellOptions) {
          bool V = X.Flag && S.*X.Flag;
          S.out(On ? std::string(X.Name) +
                         std::string(16 - strlen(X.Name), ' ') +
                         (V ? "on\n" : "off\n")
                   : std::string("set ") + (V ? "-o " : "+o ") + X.Name + "\n");
        }
      }
    }
    if (I < N)
      S.Positional.assign(Args.begin() + I, Args.end());
    return 0;
  }
  if (C == "trap") {
    if (N == 1) {
      for (const auto &T : Traps)
        S.out("trap -- " + quoteValue(T.second) + " " +
              signalName(T.first).str() + "\n");
      return 0;
    }
    // Only signals: back to what they did before.
    int First;
    bool Reset =
        Args[1] == "-" || N == 2 || !StringRef(Args[1]).getAsInteger(10, First);
    for (size_t I = Args[1] == "-" ? 2 : Reset ? 1 : 2; I < N; ++I) {
      int Signal = signalNumber(Args[I]);
      if (Signal < 0 || (Signal && signalName(Signal).empty()))
        return S.fail(S.Arg0, "trap: " + Args[I] + ": unsupported signal", 1);
      setTrap(Signal, Reset ? nullptr : &Args[1]);
    }
    // Without a trap, a signal ends the process at once.
    if (Owner && !Reset)
      S.needSignals();
    return 0;
  }
  if (C == "wait")
    return wait(Args);
  if (C == "umask") {
    bool Symbolic = N > 1 && Args[1] == "-S";
    if (N == size_t(1) + Symbolic) {
      std::string T;
      if (Symbolic) {
        for (int Shift : {6, 3, 0}) {
          unsigned Bits = (~S.Umask >> Shift) & 7;
          T += Shift == 6 ? "u=" : Shift == 3 ? ",g=" : ",o=";
          T += std::string(Bits & 4 ? "r" : "") + (Bits & 2 ? "w" : "") +
               (Bits & 1 ? "x" : "");
        }
      } else {
        for (int Shift : {9, 6, 3, 0})
          T += char('0' + ((S.Umask >> Shift) & 7));
      }
      S.out(T + "\n");
      return 0;
    }
    const std::string &V = Args[1 + Symbolic];
    unsigned M;
    if (!StringRef(V).getAsInteger(8, M)) {
      S.Umask = M & 0777;
      return 0;
    }
    if (!parseMode(V, 0777 & ~S.Umask, true, M, 0))
      return S.fail(S.Arg0, "umask: Illegal mode: " + V, 2);
    S.Umask = 0777 & ~M;
    return 0;
  }
  if (C == "ulimit")
    return ulimit(Args);
  if (C == "times") {
    S.out("0m0.00s 0m0.00s\n0m0.00s 0m0.00s\n");
    return 0;
  }
  if (C == "getopts") {
    if (N < 3)
      return 2;
    StringRef Opts = Args[1];
    Strings A = N > 3 ? Strings(Args.begin() + 3, Args.end()) : S.Positional;
    int Ind = 1;
    if (const std::string *V = S.get("OPTIND"))
      StringRef(*V).getAsInteger(10, Ind);
    int Off = 1;
    if (const std::string *V = S.get("_OPTOFF"))
      StringRef(*V).getAsInteger(10, Off);
    if (Ind == 1 && !S.get("_OPTOFF"))
      Off = 1;
    if (Ind < 1 || size_t(Ind) > A.size() || A[Ind - 1].size() < 2 ||
        A[Ind - 1][0] != '-' || A[Ind - 1] == "--") {
      if (Ind >= 1 && size_t(Ind) <= A.size() && A[Ind - 1] == "--")
        S.set("OPTIND", std::to_string(Ind + 1));
      S.set(Args[2], "?");
      S.Vars.erase("_OPTOFF");
      return 1;
    }
    S.Vars.erase("OPTARG");
    const std::string &W = A[Ind - 1];
    char O = W[Off++];
    size_t P = Opts.find(O);
    bool Silent = Opts.starts_with(":");
    bool Last = size_t(Off) >= W.size();
    if (O == ':' || P == StringRef::npos) {
      S.set(Args[2], "?");
      if (Silent)
        S.set("OPTARG", std::string(1, O));
      else
        S.err(S.Arg0 + ": Illegal option -" + std::string(1, O) + "\n");
    } else if (Opts.substr(P + 1).starts_with(":")) {
      if (!Last) {
        S.set("OPTARG", StringRef(W).substr(Off));
        Last = true;
      } else if (size_t(Ind) < A.size()) {
        S.set("OPTARG", A[Ind++]);
      } else {
        S.set(Args[2], Silent ? ":" : "?");
        if (Silent)
          S.set("OPTARG", std::string(1, O));
        else
          S.err(S.Arg0 + ": No arg for -" + std::string(1, O) + " option\n");
        S.set("OPTIND", std::to_string(Ind + 1));
        S.Vars.erase("_OPTOFF");
        return 0;
      }
      S.set(Args[2], std::string(1, O));
    } else {
      S.set(Args[2], std::string(1, O));
    }
    if (Last) {
      ++Ind;
      Off = 1;
    }
    S.set("OPTIND", std::to_string(Ind));
    S.set("_OPTOFF", std::to_string(Off));
    return 0;
  }
  if (C == "read") {
    size_t I = 1;
    bool Raw = false;
    while (I < N && StringRef(Args[I]).starts_with("-") && Args[I].size() > 1) {
      if (Args[I] != "-r")
        return Unsupported(Args[I]);
      Raw = true;
      ++I;
    }
    auto It = S.FDs.find(0);
    if (It == S.FDs.end())
      return 1;
    // One character at a time: what follows belongs to the next reader.
    std::string Line, Q;
    bool Eof = false;
    for (;;) {
      char Ch;
      if (readFD(It->second->fd(), &Ch, 1) != 1) {
        Eof = true;
        break;
      }
      if (Ch == '\\' && !Raw) {
        if (readFD(It->second->fd(), &Ch, 1) != 1) {
          Eof = true;
          break;
        }
        if (Ch != '\n') {
          Line += Ch;
          Q += 1;
        }
        continue;
      }
      if (Ch == '\n')
        break;
      Line += Ch;
      Q += char(0);
    }
#ifdef _WIN32
    if (!Line.empty() && Line.back() == '\r') {
      Line.pop_back();
      Q.pop_back();
    }
#endif
    std::string IFS = ifsOf(S).str();
    auto IsSep = [&](size_t P) {
      return !Q[P] && StringRef(IFS).contains(Line[P]);
    };
    auto IsWS = [&](size_t P) { return IsSep(P) && isSpace(Line[P]); };
    size_t P = 0, E = Line.size();
    while (P < E && IsWS(P))
      ++P;
    while (E > P && IsWS(E - 1))
      --E;
    if (I >= N) {
      S.set("REPLY", StringRef(Line).slice(P, E));
      return Eof && Line.empty();
    }
    for (; I < N; ++I) {
      size_t B = P;
      while (P < E && !IsSep(P))
        ++P;
      size_t End = P;
      while (P < E && IsWS(P))
        ++P;
      if (P < E && IsSep(P)) {
        ++P;
        while (P < E && IsWS(P))
          ++P;
      }
      // The last one takes all that is left, if that is more than one field.
      if (I + 1 == N && P < E)
        End = E;
      S.set(Args[I], StringRef(Line).slice(B, End));
    }
    return Eof;
  }
  *Handled = false;
  return 0;
}

int Interp::runText(StringRef Text) {
  // eval and "." take more of the stack than other commands.
  SaveAndRestore<unsigned> Level(S.Depth, S.Depth + 5);
  ShellParser P(Text, S.Bash, &S.Aliases);
  return runParser(P);
}

int Interp::runParser(ShellParser &P) {
  bool Any = false;
  while (F == None) {
    std::string Err;
    NodeRef N = P.next(&Err);
    if (!N) {
      if (!Err.empty()) {
        S.err(S.Arg0 + ": " + Err + "\n");
        doExit(2);
        return 2;
      }
      break;
    }
    Any = true;
    if (!S.NoExec)
      exec(N);
  }
  if (!Any)
    S.Status = 0;
  return S.Status;
}

int Interp::runTop(StringRef Text) {
  runText(Text);
  return finish();
}

int Interp::finish() {
  checkSignals();
  int RC = runExitTrap(S.Status);
  endHelpers();
  return RC;
}

int ShellState::run(StringRef Script) {
  Interp I(*this, true);
  Status = I.runTop(Script);
  // Another shell may use the state.
  Process->Trapped = 0;
  return Status;
}

int ShellState::runInput() {
  Interp I(*this, true);
  std::error_code Error;
  ShellParser P(
      [&](std::string &Line) {
        // "exec <file" makes that the script.
        FileRef F = fdOf(*this, 0);
        if (!F)
          return false;
        bool IsFile = unreadFD(F->fd(), 0);
        char Buf[4096];
        long N;
        while ((N = readFD(F->fd(), Buf, IsFile ? sizeof(Buf) : 1)) > 0) {
          StringRef B(Buf, N);
          size_t E = B.find('\n');
          if (E == StringRef::npos) {
            Line += B;
            continue;
          }
          Line += B.take_front(E + 1);
          unreadFD(F->fd(), N - E - 1);
          return true;
        }
        if (N < 0)
          Error = takeReadError();
        return !Line.empty();
      },
      Bash, &Aliases);
  I.runParser(P);
  if (Error)
    Status = fail(Arg0, "standard input: " + Error.message(), 2);
  Status = I.finish();
  Process->Trapped = 0;
  return Status;
}

int ShellState::runCommand(const Strings &Args) {
  Interp I(*this, false);
  return I.command(Args);
}

bool ShellState::parseOptions(const Strings &Args, size_t &I, bool &Command,
                              bool &Stdin) {
  for (; I < Args.size(); ++I) {
    StringRef A = Args[I];
    if (A == "--" || A == "-") {
      ++I;
      break;
    }
    if (A == "--posix" || A == "--norc" || A == "--noprofile" || A == "--login")
      continue; // there are no such files here
    if (A.size() < 2 || (A[0] != '-' && A[0] != '+'))
      break;
    bool On = A[0] == '-';
    for (char O : A.drop_front()) {
      if (O == 'c' && On)
        Command = true;
      else if (O == 's' && On)
        Stdin = true;
      else if (O == 'o' && I + 1 < Args.size() && option(Args[I + 1], On))
        ++I;
      else if (O != 'l' && (O == 'o' || !option(StringRef(&O, 1), On))) {
        fail(Arg0,
             "unsupported option " + A.str() +
                 (O == 'o' && I + 1 < Args.size() ? " " + Args[I + 1] : ""));
        return false;
      }
    }
  }
  return true;
}

int runShellScript(StringRef Script, const std::string &Cwd, const Strings &Env,
                   const FileRef (&FDs)[3], const Strings &Args,
                   const Strings &Options, bool Bash, bool *Signaled) {
  ShellState S;
  S.Cwd = Cwd;
  S.importEnvironment(Env);
  S.set("PWD", Cwd);
  for (int I = 0; I < 3; ++I) {
    if (FDs[I])
      S.FDs[I] = FDs[I];
    else
      S.FDs.erase(I);
  }
  S.Positional = Args;
  S.Bash = Bash;
  size_t I = 0;
  bool Command = false, Stdin = false;
  if (!S.parseOptions(Options, I, Command, Stdin))
    return 2;
  int RC = S.run(Script);
  if (Signaled)
    *Signaled = S.Signaled;
  return RC;
}

} // namespace gmake
