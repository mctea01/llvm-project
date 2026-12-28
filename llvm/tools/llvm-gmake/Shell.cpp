//===- Shell.cpp - POSIX shell interpreter --------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Shell.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include <functional>
#include <optional>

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

ShellState::ShellState() {
  for (int I = 0; I < 3; ++I)
    FDs[I] = stdFile(I);
}

const std::string *ShellState::get(StringRef Name) const {
  auto It = Vars.find(Name.str());
  return It == Vars.end() || !It->second.Set ? nullptr : &It->second.Value;
}

void ShellState::set(StringRef Name, StringRef Value, int Export) {
  ShellVar &V = Vars[Name.str()];
#ifdef _WIN32
  V.Value = Name == "PATH" ? unixPathList(Value) : Value.str();
#else
  V.Value = Value.str();
#endif
  V.Set = true;
  if (Export >= 0)
    V.Exported = Export;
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
    set(N, StringRef(E).substr(Eq + 1), 1);
  }
}

void ShellState::out(StringRef S) {
  auto It = FDs.find(1);
  if (It != FDs.end() && It->second)
    writeFD(It->second->fd(), S);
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

/// The state kept while a shell runs, beside its ShellState.
class Interp {
public:
  explicit Interp(ShellState &S) : S(S) {}
  ~Interp() { waitJobs(); }

  int runText(StringRef Text);
  int runTop(StringRef Text);
  int exec(const NodeRef &N);
  int command(const Strings &Args, bool SkipFunctions = false);

  ShellState &S;
  enum Flow { None, Break, Continue, Return, Exit } F = None;
  unsigned FlowCount = 0;
  unsigned Loops = 0, FunctionDepth = 0, NoErrExit = 0;
  std::string ExitTrap;
  int TrapStatus = -1; // in the EXIT trap
  unsigned Substitutions = 0, CurLine = 0;
  std::vector<std::thread> Jobs;
  std::string Pid = std::to_string(sys::Process::getProcessId());
  bool ExpandError = false;

  void waitJobs() {
    for (std::thread &T : Jobs)
      T.join();
    Jobs.clear();
  }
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
  void expandInto(Out &O, StringRef Raw, bool InDouble, bool Split);
  void expandDollar(Out &O, StringRef Ref, bool Quoted, bool Split);
  void expandBrace(Out &O, StringRef Body, bool Quoted, bool Split);
  void addPositional(Out &O, char C, bool Quoted, bool Split);
  bool parameter(StringRef Name, std::string &V);
  std::string commandOutput(StringRef Script);
  std::string arithmetic(StringRef Expr);
  /// All fields of the words of a command, with pathname expansion.
  Strings expandWords(const std::vector<Word> &Ws);
  /// One string, without field splitting.
  std::string expandOne(StringRef Raw);
  std::string expandPattern(StringRef Raw);
  std::string expandHereDoc(StringRef Body);

  //===--- Commands ---===//
  bool redirect(const std::vector<Redirect> &Rs, std::map<int, FileRef> *Saved);
  int simple(const Node &N);
  int pipeline(const Node &N);
  int subshell(const std::function<int(Interp &)> &Fn);
  int external(const Strings &Args);
  int script(const std::string &Path, const Strings &Args);
  int builtin(const Strings &Args, bool *Handled);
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
  if (Name == "$") {
    V = Pid;
    return true;
  }
  if (Name == "!") {
    V = Pid;
    return true;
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
  if (Quoted && C == '*') {
    StringRef IFS = ifsOf(S);
    std::string Sep = IFS.empty() ? "" : IFS.take_front(1).str();
    add(O, llvm::join(S.Positional, Sep), true);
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
  if (B.size() > 1 && B[0] == '#' && B != "#-" && B != "#?") {
    StringRef N = B.drop_front();
    if (N == "@" || N == "*")
      return Emit(std::to_string(S.Positional.size()));
    parameter(N, V);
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
    if (!IsSet && S.NoUnset) {
      S.err((S.Arg0 + ": " + Name + ": parameter not set\n").str());
      ExpandError = true;
    }
    return Emit(V);
  }
  bool Colon = Op.consume_front(":");
  if (Op.empty())
    return Bad();
  char C = Op[0];
  StringRef W = Op.drop_front();
  if (StringRef("-=?+").contains(C)) {
    bool Use = IsSet && !(Colon && V.empty());
    switch (C) {
    case '-':
      if (!Use)
        return expandInto(O, W, Quoted, Split);
      break;
    case '+':
      if (Use)
        expandInto(O, W, Quoted, Split);
      return;
    case '=':
      if (!Use) {
        V = expandOne(W);
        S.set(Name, V);
      }
      break;
    case '?':
      if (!Use) {
        std::string M = expandOne(W);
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

void Interp::expandInto(Out &O, StringRef Raw, bool InDouble, bool Split) {
  bool Double = InDouble;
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
      Double = !Double;
      O.Started = true;
      ++I;
      continue;
    }
    if (C == '\'' && !Double) {
      size_t E = Raw.find('\'', I + 1);
      add(O, Raw.slice(I + 1, E), true);
      I = E == StringRef::npos ? Raw.size() : E + 1;
      continue;
    }
    if (C == '$' || C == '`') {
      size_t E = skipExpansion(Raw, I);
      if (E == StringRef::npos)
        E = Raw.size();
      // "$@" without arguments is no field at all.
      StringRef R = Raw.slice(I, E);
      if (Double && Split && S.Positional.empty() &&
          (R == "$@" || R == "${@}") && Raw.size() == R.size() + 2)
        O.Started = false;
      expandDollar(O, R, Double, Split);
      if (Double && Split && S.Positional.empty() &&
          (R == "$@" || R == "${@}") && Raw.size() == R.size() + 2)
        return;
      I = E;
      continue;
    }
    size_t E = Raw.find_first_of("\\\"'$`", I + 1);
    if (E == StringRef::npos)
      E = Raw.size();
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

Strings Interp::expandWords(const std::vector<Word> &Ws) {
  Strings Result;
  for (const Word &W : Ws) {
    // Plain words are by far the most common.
    if (StringRef(W.Raw).find_first_of("\\\"'$`*?[~") == StringRef::npos) {
      Result.push_back(W.Raw);
      continue;
    }
    Out O;
    StringRef Raw = W.Raw;
    std::string Tilde;
    if (Raw[0] == '~' && (Raw.size() == 1 || Raw[1] == '/'))
      if (const std::string *H = S.get("HOME")) {
        add(O, *H, true);
        Raw = Raw.drop_front();
      }
    expandInto(O, Raw, false, true);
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

std::string Interp::expandOne(StringRef Raw) {
  if (Raw.find_first_of("\\\"'$`~") == StringRef::npos)
    return Raw.str();
  Out O;
  if (Raw[0] == '~' && (Raw.size() == 1 || Raw[1] == '/'))
    if (const std::string *H = S.get("HOME")) {
      add(O, *H, true);
      Raw = Raw.drop_front();
    }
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
      size_t E = skipExpansion(Body, I);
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
  std::thread T([&] {
    ShellState Local = std::move(Sub);
    Sub.FDs.clear();
    Interp I(Local);
    RC = I.runTop(Text);
  });
  std::string Out;
  char Buf[8192];
  long N;
  while ((N = readFD(R->fd(), Buf, sizeof(Buf))) > 0)
    Out.append(Buf, N);
  T.join();
  S.Status = RC;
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
  Arith(ShellState &S, StringRef T) : S(S), T(T) {}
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
  unsigned Off = 0; // in a branch that is not evaluated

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
    const std::string *P = S.get(N);
    if (!P || StringRef(*P).trim().empty())
      return 0;
    bool Ok;
    long long V = Arith(S, *P).eval(&Ok);
    Bad |= !Ok;
    return V;
  }
  long long assign() {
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
    if (eat("!", "="))
      return !unary();
    if (eat("~"))
      return ~unary();
    if (eat("-"))
      return -unary();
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
    I = E;
    if (W.empty()) {
      Bad = true;
      return 0;
    }
    if (isDigit(W[0])) {
      long long V;
      unsigned Radix = 0;
      if (W.size() > 1 && W[0] == '0' && isDigit(W[1]))
        Radix = 8;
      if (W.getAsInteger(Radix, V))
        Bad = true;
      return V;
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
  if (!Ok) {
    S.err(S.Arg0 + ": arithmetic expression: syntax error: \"" + O.Cur.Text +
          "\"\n");
    ExpandError = true;
    return "";
  }
  return std::to_string(V);
}

//===--- Commands ---------------------------------------------------------===//

bool Interp::redirect(const std::vector<Redirect> &Rs,
                      std::map<int, FileRef> *Saved) {
  for (const Redirect &R : Rs) {
    if (Saved && !Saved->count(R.FD)) {
      auto It = S.FDs.find(R.FD);
      (*Saved)[R.FD] = It == S.FDs.end() ? nullptr : It->second;
    }
    if (R.K == Redirect::HereDoc) {
      std::string Body = R.Expand ? expandHereDoc(R.Body) : R.Body;
      FileRef Rd, Wr;
      if (!makePipe(Rd, Wr))
        return false;
      if (Body.size() <= 4096) {
        writeFD(Wr->fd(), Body);
      } else {
        // Larger than a pipe may hold: write it while the command reads.
        Jobs.emplace_back(
            [Body = std::move(Body), Wr] { writeFD(Wr->fd(), Body); });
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

int Interp::subshell(const std::function<int(Interp &)> &Fn) {
  ShellState Sub = S;
  Interp I(Sub);
  I.NoErrExit = NoErrExit;
  int RC = Fn(I);
  if (!I.ExitTrap.empty()) {
    std::string T = std::move(I.ExitTrap);
    I.F = None;
    I.TrapStatus = RC;
    I.runText(T);
  }
  I.waitJobs();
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
    std::vector<std::thread> Threads;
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
      unsigned NE = NoErrExit;
      Threads.emplace_back([Sub, K, Res, NE]() mutable {
        Interp P(*Sub);
        P.NoErrExit = NE;
        *Res = P.exec(K);
        P.waitJobs();
        // The pipe ends close here, not with the last stage.
        Sub->FDs.clear();
      });
    }
    In.reset();
    for (std::thread &T : Threads)
      T.join();
    if (!RC)
      RC = RCs.back();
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
      auto Sub = std::make_shared<ShellState>(S);
      Sub->FDs[0] = openFile("/dev/null", OpenMode::Read, nullptr);
      NodeRef K = N->Kids[I];
      Jobs.emplace_back([Sub, K] {
        Interp J(*Sub);
        J.exec(K);
      });
      S.Status = 0;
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
    ExpandError = false;
    return S.Status = checkErrExit(1);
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
    if (ExpandError) {
      ExpandError = false;
      RC = 1;
      break;
    }
    ++Loops;
    for (const std::string &V : Items) {
      S.set(N->Name, V);
      RC = exec(N->Kids[0]);
      if (LoopFlow())
        break;
    }
    --Loops;
    break;
  }
  case Node::Case: {
    std::string V = expandOne(N->Words[0].Raw);
    bool Matched = false;
    for (const CaseItem &C : N->Items) {
      if (!Matched)
        for (const Word &P : C.Patterns)
          if (globMatch(expandPattern(P.Raw), V)) {
            Matched = true;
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
  Strings Args = expandWords(N.Words);
  if (ExpandError) {
    ExpandError = false;
    doExit(2);
    return 2;
  }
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
    ExpandError = false;
    if (Special)
      doExit(1);
    return 1;
  }
  if (Args.empty()) {
    for (const auto &A : N.Assigns) {
      std::string V = expandOne(A.second.Raw);
      auto It = S.Vars.find(A.first);
      if (It != S.Vars.end() && It->second.ReadOnly) {
        S.err(S.Arg0 + ": " + A.first + ": is read only\n");
        doExit(2);
        break;
      }
      S.set(A.first, V);
      if (S.XTrace)
        S.err("+ " + A.first + "=" + V + "\n");
    }
    restoreFDs(S, Saved);
    if (ExpandError) {
      ExpandError = false;
      doExit(2);
    }
    // The status of the last command substitution, if there was one.
    if (F != Exit && Ran == Substitutions)
      S.Status = 0;
    return S.Status;
  }
  S.Status = Before;
  std::vector<std::pair<std::string, std::optional<ShellVar>>> Old;
  for (const auto &A : N.Assigns) {
    std::string V = expandOne(A.second.Raw);
    if (!Special) {
      auto It = S.Vars.find(A.first);
      Old.push_back({A.first, It == S.Vars.end()
                                  ? std::nullopt
                                  : std::optional<ShellVar>(It->second)});
      S.set(A.first, V, 1);
    } else {
      S.set(A.first, V);
    }
  }
  if (S.XTrace)
    S.err("+ " + llvm::join(Args, " ") + "\n");
  int RC = command(Args);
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
  bool Handled = false;
  int RC = builtin(Args, &Handled);
  if (Handled)
    return RC;
  if (Applet A = findApplet(Args[0]))
    return A(S, Args);
  return external(Args);
}

int Interp::script(const std::string &Path, const Strings &Args) {
  ErrorOr<std::string> Buf = readText(Path);
  if (!Buf)
    return S.fail(S.Arg0, Args[0] + ": " + Buf.getError().message(), 126);
  ShellState Sub;
  Sub.FDs = S.FDs;
  Sub.Cwd = S.Cwd;
  Sub.importEnvironment(S.envStrings());
  Sub.Umask = S.Umask;
  Sub.Arg0 = Args[0];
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
    if (Base == "bash" || Base == "dash" || Args[0] == "bash" ||
        Args[0] == "dash")
      Base = "sh";
    if (!Base.empty())
      if (Applet A = findApplet(Base)) {
        Strings B = Args;
        B[0] = Base.str();
        return A(S, B);
      }
    bool Slash = StringRef(Args[0]).contains('/');
    if (Slash && sys::fs::exists(S.path(Args[0])))
      return S.fail(S.Arg0, Args[0] + ": Permission denied", 126);
    return S.fail(S.Arg0, Args[0] + ": not found", 127);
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
        I = 1;
      if (I < W.size()) {
        StringRef Name = W[I].contains('/') ? W[I].rsplit('/').second : W[I];
        if (Name == "sh" || Name == "dash" || Name == "ksh" ||
            (Name == "bash" &&
             findProgram("bash", Path ? *Path : "", S.Cwd).empty())) {
          return script(P, Args);
        }
#ifdef _WIN32
        std::string IP = findProgram(Name, Path ? *Path : "", S.Cwd);
        if (IP.empty())
          return S.fail(S.Arg0, Args[0] + ": " + Name.str() + ": not found",
                        127);
        Full[0] = P;
        for (size_t J = W.size(); J-- > I + 1;)
          Full.insert(Full.begin(), W[J].str());
        Full.insert(Full.begin(), IP);
        P = IP;
#endif
      }
    } else if (N >= 0 && !H.contains('\0') &&
               !H.starts_with("\x7f"
                              "ELF") &&
               !H.starts_with("MZ")) {
      // POSIX: a file that is not an executable is a script of this shell.
      return script(P, Args);
    }
  }
  FileRef FDs[3];
  for (int I = 0; I < 3; ++I) {
    auto It = S.FDs.find(I);
    if (It != S.FDs.end())
      FDs[I] = It->second;
  }
  std::string Err;
  int RC = runProcess(P, Full, S.envStrings(), S.Cwd, FDs, &Err, S.Umask);
  if (RC < 0)
    return S.fail(S.Arg0, Args[0] + ": " + Err, 126);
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

int Interp::builtin(const Strings &Args, bool *Handled) {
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
  if (C == "cd") {
    size_t I = 1;
    while (I < N && (Args[I] == "-L" || Args[I] == "-P" || Args[I] == "--"))
      ++I;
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
    std::string New = cleanPath(S.path(D));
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
    if (N > 1 && Args[1] == "-P") {
      SmallString<128> R;
      if (!sys::fs::real_path(D, R))
        D = cleanPath(R);
    }
    S.out(D + "\n");
    return 0;
  }
  if (C == "exit") {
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
    ErrorOr<std::string> Buf = readText(P);
    if (!Buf) {
      S.fail(S.Arg0, ".: cannot open " + Args[1], 2);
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
    int RC = command(A, true);
    doExit(RC);
    return RC;
  }
  if (C == "command") {
    size_t I = 1;
    bool V = false;
    while (I < N && StringRef(Args[I]).starts_with("-")) {
      V |= Args[I] == "-v" || Args[I] == "-V";
      ++I;
    }
    if (I >= N)
      return 0;
    if (!V)
      return command(Strings(Args.begin() + I, Args.end()), true);
    bool H = S.Functions.count(Args[I]) || findApplet(Args[I]) ||
             Args[I] == "make" ||
             StringSwitch<bool>(Args[I])
                 .Cases({":",       ".",    "[",     "cd",    "test",
                         "echo",    "eval", "exec",  "exit",  "export",
                         "read",    "set",  "shift", "trap",  "unset",
                         "command", "type", "true",  "false", "umask"},
                        true)
                 .Default(false);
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
    if (C == "hash")
      return 0;
    int RC = 0;
    for (size_t I = 1; I < N; ++I) {
      const std::string *Path = S.get("PATH");
      std::string P = findProgram(Args[I], Path ? *Path : "", S.Cwd);
      if (S.Functions.count(Args[I]))
        S.out(Args[I] + " is a shell function\n");
      else if (findApplet(Args[I]))
        S.out(Args[I] + " is a shell builtin\n");
      else if (!P.empty())
        S.out(Args[I] + " is " + P + "\n");
      else {
        S.out(Args[I] + ": not found\n");
        RC = 127;
      }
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
      auto [Name, Value] = StringRef(Args[I]).split('=');
      if (!isName(Name))
        return S.fail(S.Arg0, C.str() + ": " + Args[I] + ": bad variable name",
                      2);
      if (StringRef(Args[I]).contains('=')) {
        S.set(Name, Value);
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
      else if (Fn)
        S.Functions.erase(Args[I]);
      else
        S.Vars.erase(Args[I]);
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
      for (size_t J = 1; J < A.size(); ++J) {
        char O = A[J];
        if (O == 'o' && I + 1 < N) {
          O = StringSwitch<char>(Args[++I])
                  .Case("errexit", 'e')
                  .Case("nounset", 'u')
                  .Case("xtrace", 'x')
                  .Case("noglob", 'f')
                  .Case("noexec", 'n')
                  .Default(0);
        }
        switch (O) {
        case 'e':
          S.ErrExit = On;
          break;
        case 'u':
          S.NoUnset = On;
          break;
        case 'x':
          S.XTrace = On;
          break;
        case 'f':
          S.NoGlob = On;
          break;
        case 'n':
          S.NoExec = On;
          break;
        }
      }
    }
    if (I < N)
      S.Positional.assign(Args.begin() + I, Args.end());
    return 0;
  }
  if (C == "trap") {
    if (N < 3) {
      if (N == 2 && (Args[1] == "0" || Args[1] == "EXIT"))
        ExitTrap.clear();
      return 0;
    }
    for (size_t I = 2; I < N; ++I)
      if (Args[I] == "0" || Args[I] == "EXIT")
        ExitTrap = Args[1] == "-" ? "" : Args[1];
    return 0; // there are no other signals to catch in this process
  }
  if (C == "wait") {
    waitJobs();
    return 0;
  }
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
        if (!Silent)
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
      Raw |= Args[I] == "-r";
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
      if (I + 1 == N) {
        S.set(Args[I], StringRef(Line).slice(B, E));
        break;
      }
      while (P < E && !IsSep(P))
        ++P;
      S.set(Args[I], StringRef(Line).slice(B, P));
      while (P < E && IsWS(P))
        ++P;
      if (P < E && IsSep(P)) {
        ++P;
        while (P < E && IsWS(P))
          ++P;
      }
    }
    return Eof;
  }
  *Handled = false;
  return 0;
}

int Interp::runText(StringRef Text) {
  std::string Err;
  NodeRef N = parseShell(Text, &Err);
  if (!N) {
    S.err(S.Arg0 + ": " + Err + "\n");
    doExit(2);
    return 2;
  }
  if (N->Kids.empty())
    return S.Status = 0;
  return exec(N);
}

int Interp::runTop(StringRef Text) {
  runText(Text);
  int RC = S.Status;
  if (!ExitTrap.empty()) {
    std::string T = std::move(ExitTrap);
    ExitTrap.clear();
    F = None;
    TrapStatus = RC;
    runText(T);
    if (F == Exit)
      RC = S.Status;
  }
  waitJobs();
  return RC;
}

int ShellState::run(StringRef Script) {
  Interp I(*this);
  return Status = I.runTop(Script);
}

int ShellState::runCommand(const Strings &Args) {
  Interp I(*this);
  return I.command(Args);
}

int runShellScript(StringRef Script, const std::string &Cwd, const Strings &Env,
                   const FileRef (&FDs)[3], const Strings &Args,
                   StringRef Flags) {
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
  S.ErrExit = Flags.contains('e');
  S.XTrace = Flags.contains('x');
  S.NoUnset = Flags.contains('u');
  return S.run(Script);
}

} // namespace gmake
