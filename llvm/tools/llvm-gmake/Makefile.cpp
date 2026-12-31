//===- Makefile.cpp - Reading makefiles and expanding variables -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Archive.h"
#include "JobServer.h"
#include "Make.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SaveAndRestore.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;
namespace fs = llvm::sys::fs;

namespace gmake {

//===----------------------------------------------------------------------===//
// Text helpers
//===----------------------------------------------------------------------===//

static bool isBlank(char C) { return C == ' ' || C == '\t'; }
static bool isWS(char C) { return C == ' ' || (C >= '\t' && C <= '\r'); }

Strings splitWords(StringRef S) {
  Strings W;
  for (size_t I = 0; I < S.size();) {
    while (I < S.size() && isWS(S[I]))
      ++I;
    size_t B = I;
    while (I < S.size() && !isWS(S[I]))
      ++I;
    if (B < I)
      W.push_back(S.slice(B, I).str());
  }
  return W;
}

static std::string joinWords(const Strings &W) { return llvm::join(W, " "); }

/// The position after the reference that starts at I ("$(...)", "${...}",
/// "$x").  npos if it is not closed.
static size_t skipReference(StringRef S, size_t I) {
  if (I + 1 >= S.size())
    return I + 1;
  char O = S[I + 1];
  if (O != '(' && O != '{')
    return I + 2;
  char C = O == '(' ? ')' : '}';
  unsigned Depth = 0;
  for (size_t J = I + 2; J < S.size(); ++J) {
    if (S[J] == O)
      ++Depth;
    else if (S[J] == C && Depth-- == 0)
      return J + 1;
  }
  return StringRef::npos;
}

/// Finds one of Chars outside of variable references.
static size_t findOutside(StringRef S, StringRef Chars, size_t From = 0) {
  for (size_t I = From; I < S.size();) {
    if (S[I] == '$') {
      size_t E = skipReference(S, I);
      if (E == StringRef::npos)
        return E;
      I = E;
      continue;
    }
    if (S[I] == '\\' && I + 1 < S.size() && Chars.contains(S[I + 1])) {
      I += 2;
      continue;
    }
    if (Chars.contains(S[I]))
      return I;
    ++I;
  }
  return StringRef::npos;
}

/// A colon that ends the targets; "C:/x" is a path on Windows.
static size_t findColon(StringRef S, size_t From = 0) {
  size_t I = From;
  while ((I = findOutside(S, ":", I)) != StringRef::npos) {
#ifdef _WIN32
    if (I >= 1 && isAlpha(S[I - 1]) &&
        (I == 1 || isWS(S[I - 2]) || S[I - 2] == '(') && I + 1 < S.size() &&
        (S[I + 1] == '/' || S[I + 1] == '\\')) {
      ++I;
      continue;
    }
#endif
    return I;
  }
  return I;
}

bool patternMatch(StringRef P, StringRef N, std::string *Stem) {
  size_t I = 0;
  std::string Pre;
  // "\%" is a plain percent sign.
  for (; I < P.size() && P[I] != '%'; ++I) {
    if (P[I] == '\\' && I + 1 < P.size() && P[I + 1] == '%')
      ++I;
    Pre += P[I];
  }
  if (I >= P.size()) {
    if (Stem)
      Stem->clear();
    return N == Pre;
  }
  StringRef Suf = P.substr(I + 1);
  if (N.size() < Pre.size() + Suf.size() || !N.starts_with(Pre) ||
      !N.ends_with(Suf))
    return false;
  if (Stem)
    *Stem = N.slice(Pre.size(), N.size() - Suf.size()).str();
  return true;
}

/// Puts the stem in place of the first '%' of each word.
std::string replacePercent(StringRef P, StringRef Stem) {
  std::string R;
  bool Done = false;
  for (char C : P) {
    if (C == '%' && !Done) {
      R += Stem;
      Done = true;
      continue;
    }
    if (isWS(C))
      Done = false;
    R += C;
  }
  return R;
}

//===----------------------------------------------------------------------===//
// Diagnostics
//===----------------------------------------------------------------------===//

std::string Make::where() const {
  if (Loc.File.empty())
    return Program + ": ";
  return Loc.File + ":" + std::to_string(Loc.Line) + ": ";
}

void Make::fatal(const Twine &M, const Location *L) {
  if (L)
    Loc = *L;
  complain(where() + "*** " + M + ".  Stop.\n");
  stop();
}

void Make::warn(const Twine &M) { complain(where() + M + "\n"); }

static bool Entered = false; // also by an earlier Make of this process

void Make::enterDirectory() {
  if (Opts.PrintDir != 1 || Entered || Opts.Question ||
      Opts.Sync == MakeOptions::SyncLine ||
      Opts.Sync == MakeOptions::SyncTarget)
    return; // each piece of output says where it comes from
  Entered = true;
  say(Program + ": Entering directory '" + Cwd + "'\n");
}

void Make::leaveDirectory() {
  if (Entered)
    say(Program + ": Leaving directory '" + Cwd + "'\n");
  Entered = false;
}

void Make::say(const Twine &M) {
  enterDirectory();
  if (Output)
    writeFD(Output->out()->fd(), M.str());
  else
    outs() << M;
}

void Make::complain(const Twine &M) {
  enterDirectory();
  if (Output) {
    writeFD(Output->err()->fd(), M.str());
    return;
  }
  outs().flush();
  errs() << M;
}

std::unique_ptr<OutputBuffer> Make::newOutput() {
  if (Opts.Sync == MakeOptions::SyncNone)
    return nullptr;
  auto B = OutputBuffer::create();
  if (!B) {
    Opts.Sync = MakeOptions::SyncNone;
    complain(Program + ": suppressing output-sync: cannot create a temporary "
                       "file\n");
  }
  return B;
}

void Make::showOutput(OutputBuffer &B) {
  outs().flush();
  if (Opts.PrintDir == 1 && Opts.Sync != MakeOptions::SyncRecurse)
    B.show(Program + ": Entering directory '" + Cwd + "'\n",
           Program + ": Leaving directory '" + Cwd + "'\n");
  else
    B.show("", "");
}

void Make::stop() {
  if (Output)
    showOutput(*Output);
  Output = nullptr;
  // What runs is not left alone.
  if (Running)
    complain(Program + ": *** Waiting for unfinished jobs....\n");
  waitForJobs();
  if (interruption())
    endInterrupted();
  leaveDirectory();
  Server.reset();
  outs().flush();
  errs().flush();
  finishBackground();
  std::_Exit(2);
}

//===----------------------------------------------------------------------===//
// Variables
//===----------------------------------------------------------------------===//

/// Name in the innermost of the first I scopes that has it; I is then the
/// number of the scopes around that one.
Variable *Make::scoped(StringRef Name, size_t &I) {
  const bool Argument = !Name.empty() && isDigit(Name[0]);
  while (I > 0) {
    VarSet &S = *Scopes[--I];
    if (S.IsCall && !Argument) {
      I = S.Outside; // a function that calls itself makes thousands of these
      continue;
    }
    auto It = S.find(Name);
    if (It != S.end())
      return &It->second;
  }
  return nullptr;
}

Variable *Make::find(StringRef Name) {
  size_t I = Scopes.size();
  Variable *V = scoped(Name, I);
  return V ? V : global(Name);
}

Variable *Make::global(StringRef Name) {
  auto It = Globals.find(Name);
  if (It == Globals.end() ||
      (It->second.Private && !Scopes.empty() && Scopes[0] == &OfTarget))
    return nullptr;
  return &It->second;
}

std::string Make::valueOf(StringRef Name, Variable &V, size_t Scope) {
  std::string R;
  // $(eval) in it can give V another value, or another place.
  bool Rec = V.Recursive;
  std::string Text = V.Value;
  if (V.Append) {
    // The value outside comes first.
    size_t I = Scope;
    Variable *O = scoped(Name, I);
    if (!O)
      O = global(Name);
    // Without "override" this adds nothing to what wins over makefiles.
    if (O && !O->Append && O->From > V.From &&
        (O->From == Origin::Override || O->From == Origin::CommandLine ||
         O->From == Origin::EnvOverride))
      return valueOf(Name, *O, I);
    if (O)
      R = valueOf(Name, *O, I);
    if (!R.empty())
      R += ' ';
  }
  return R + (Rec ? Expand(Text) : Text);
}

std::string Make::lookup(StringRef Name) {
  size_t Scope = Scopes.size();
  Variable *V = scoped(Name, Scope);
  if (!V) {
    V = global(Name);
    if (!V) {
      if (Name == "MAKEFLAGS")
        return makeFlags();
      if (Name == "MFLAGS") {
        // The same for older makes, without variables.
        std::string L = StringRef(makeFlags()).split(" -- ").first.str();
        return L.empty() ? "" : L[0] == ' ' ? L.substr(1) : "-" + L;
      }
      if (Name == ".SHELLSTATUS")
        return ShellStatus;
      if (Name == ".DEFAULT_GOAL")
        return DefaultGoal;
      if (Name == ".VARIABLES") {
        Strings N;
        for (const auto &G : Globals)
          N.push_back(G.first().str());
        return joinWords(N);
      }
      if (Opts.WarnUndefined)
        warn("warning: undefined variable '" + Name + "'");
      return "";
    }
  }
  if (!V->Recursive && !V->Append)
    return V->Value;
  if (V->Value.empty() && !V->Append)
    return "";
  if (Expanding.count(Name) && InShellEnv) {
    // $(shell) in the value of an exported variable: its command sees what
    // came from outside.
    for (const std::string &P : ProcessEnv)
      if (StringRef(P).starts_with((Name + "=").str()))
        return P.substr(Name.size() + 1);
    return "";
  }
  if (!Expanding.insert(Name).second)
    fatal("Recursive variable '" + Name + "' references itself (eventually)");
  std::string R = valueOf(Name, *V, Scope);
  Expanding.erase(Name);
  return R;
}

std::string Make::Expand(StringRef S) {
  size_t D = S.find('$');
  if (D == StringRef::npos)
    return S.str();
  std::string R;
  size_t I = 0;
  SaveAndRestore<unsigned> Level(ExpandDepth, ExpandDepth + 1);
  if (ExpandDepth > 50000)
    fatal("references go too deep; does a function call itself for ever?");
  if (interruption())
    endInterrupted();
  while (D != StringRef::npos) {
    R += S.slice(I, D);
    if (D + 1 >= S.size()) {
      R += '$';
      return R;
    }
    char C = S[D + 1];
    if (C == '$') {
      R += '$';
      I = D + 2;
    } else if (C == '(' || C == '{') {
      size_t E = skipReference(S, D);
      if (E == StringRef::npos)
        fatal("unterminated variable reference");
      R += reference(S.slice(D + 2, E - 1));
      I = E;
    } else {
      if (!isWS(C))
        R += lookup(S.substr(D + 1, 1));
      I = D + 2;
    }
    D = S.find('$', I);
  }
  R += S.substr(I);
  return R;
}

static bool isFunction(StringRef N) {
  static const StringSet<> F = {
      "subst",  "patsubst", "strip",    "findstring", "filter",    "filter-out",
      "sort",   "word",     "words",    "wordlist",   "firstword", "lastword",
      "dir",    "notdir",   "suffix",   "basename",   "addsuffix", "addprefix",
      "join",   "wildcard", "realpath", "abspath",    "if",        "or",
      "and",    "foreach",  "call",     "value",      "eval",      "origin",
      "flavor", "error",    "warning",  "info",       "shell",     "file",
      "let",    "intcmp"};
  return F.contains(N);
}

std::string Make::reference(StringRef B) {
  // A function name is followed by white space.
  size_t E = 0;
  while (E < B.size() && (isAlpha(B[E]) || B[E] == '-'))
    ++E;
  if (E < B.size() && isWS(B[E]) && B.take_front(E) == "guile")
    fatal("the 'guile' function is not supported");
  if (E > 1 && E < B.size() && isWS(B[E]) && isFunction(B.take_front(E)))
    return function(B.take_front(E), B.substr(E).ltrim(" \t\n\r\v\f"));
  // $(VAR:a=b)
  size_t C = findOutside(B, ":");
  if (C != StringRef::npos && C > 0) {
    size_t Eq = findOutside(B, "=", C + 1);
    if (Eq != StringRef::npos) {
      std::string Name = Expand(B.take_front(C));
      std::string From = Expand(B.slice(C + 1, Eq)),
                  To = Expand(B.substr(Eq + 1));
      std::string V = lookup(Name);
      if (From.find('%') == std::string::npos) {
        From = "%" + From;
        To = "%" + To;
      }
      Strings W = splitWords(V);
      for (std::string &X : W) {
        std::string Stem;
        if (patternMatch(From, X, &Stem))
          X = replacePercent(To, Stem);
      }
      return joinWords(W);
    }
  }
  if (!B.contains('$'))
    return lookup(B);
  return lookup(Expand(B));
}

/// Splits function arguments at top-level commas; the last one takes the rest.
static SmallVector<StringRef, 4> splitArgs(StringRef A, unsigned Max) {
  SmallVector<StringRef, 4> R;
  size_t B = 0;
  int P = 0, C = 0;
  for (size_t I = 0; I < A.size() && R.size() + 1 < Max; ++I) {
    char X = A[I];
    if (X == '(')
      ++P;
    else if (X == ')')
      --P;
    else if (X == '{')
      ++C;
    else if (X == '}')
      --C;
    else if (X == ',' && P <= 0 && C <= 0) {
      R.push_back(A.slice(B, I));
      B = I + 1;
    }
  }
  R.push_back(A.substr(B));
  return R;
}

static std::string mapWords(StringRef S,
                            function_ref<std::string(StringRef)> Fn) {
  std::string R;
  bool First = true;
  for (const std::string &W : splitWords(S)) {
    std::string X = Fn(W);
    if (!First)
      R += ' ';
    First = false;
    R += X;
  }
  return R;
}

std::string Make::shell(StringRef Cmd, bool AllNewlines) {
  outs().flush();
  FileRef R, W;
  if (!makePipe(R, W))
    return "";
  // The command sees exported variables; one that is expanded for this very
  // environment has its value from outside.
  Strings Env = ProcessEnv;
  if (!InShellEnv) {
    InShellEnv = true;
    Env = *exportedEnv(nullptr);
    InShellEnv = false;
  }
  Variable *SV = find("SHELL");
  std::string Sh = SV ? lookup("SHELL") : "/bin/sh";
  std::string Flags = lookup(".SHELLFLAGS");
  int RC = 0;
  std::string Text = Cmd.str();
  llvm::thread T([&] {
    FileRef FDs[3] = {stdFile(0), std::move(W),
                      Output ? Output->err() : stdFile(2)};
    bool Signaled = false;
    RC = runRecipeLine(Text, Sh, Flags, Cwd, Env, FDs, Signaled);
  });
  std::string Out;
  char Buf[8192];
  long N;
  while ((N = readFD(R->fd(), Buf, sizeof(Buf))) > 0)
    Out.append(Buf, N);
  T.join();
  if (interruption())
    endInterrupted();
  ShellStatus = std::to_string(RC);
  std::string V;
  for (size_t I = 0; I < Out.size(); ++I)
    if (Out[I] != '\r' || I + 1 >= Out.size() || Out[I + 1] != '\n')
      V += Out[I];
  V = decodeText(V, /*Console=*/true);
  // "!=" drops only the last one.
  while (!V.empty() && V.back() == '\n') {
    V.pop_back();
    if (!AllNewlines)
      break;
  }
  std::replace(V.begin(), V.end(), '\n', ' ');
  return V;
}

std::string Make::function(StringRef F, StringRef Raw) {
  auto Args = [&](unsigned N) { // exactly N, expanded
    Strings A;
    for (StringRef X : splitArgs(Raw, N))
      A.push_back(Expand(X));
    if (A.size() < N)
      fatal("insufficient number of arguments (" + Twine(A.size()) +
            ") to function '" + F + "'");
    return A;
  };
  auto Number = [&](StringRef V, StringRef Which) {
    long long N;
    if (V.trim().getAsInteger(10, N))
      fatal("non-numeric " + Which + " argument to '" + F + "' function: '" +
            V + "'");
    return N;
  };
  switch (F[0]) {
  case 'a':
    if (F == "addprefix" || F == "addsuffix") {
      Strings A = Args(2);
      return mapWords(A[1], [&](StringRef W) {
        return F == "addprefix" ? A[0] + W.str() : W.str() + A[0];
      });
    }
    if (F == "abspath")
      return mapWords(Expand(Raw),
                      [&](StringRef W) { return cleanPath(joinPath(Cwd, W)); });
    if (F == "and") {
      std::string V;
      for (StringRef X : splitArgs(Raw, ~0u)) {
        V = Expand(X.trim());
        if (V.empty())
          return V;
      }
      return V;
    }
    break;
  case 'b':
    return mapWords(Expand(Raw), [](StringRef W) {
      size_t S = W.find_last_of("/\\"), D = W.rfind('.');
      if (D == StringRef::npos || (S != StringRef::npos && D < S))
        return W.str();
      return W.take_front(D).str();
    });
  case 'c': { // call
    auto Parts = splitArgs(Raw, ~0u);
    Strings A;
    for (StringRef X : Parts)
      A.push_back(Expand(X));
    std::string Name = StringRef(A[0]).trim().str();
    if (isFunction(Name)) {
      // The arguments are expanded already; '$' must stay as it is.
      std::string J;
      for (size_t I = 1; I < A.size(); ++I) {
        if (I > 1)
          J += ',';
        for (char C : A[I]) {
          J += C;
          if (C == '$')
            J += '$';
        }
      }
      return function(Name, J);
    }
    Variable *V = find(Name);
    if (!V)
      return "";
    VarSet S;
    for (size_t I = 0; I < std::max<size_t>(A.size(), 10); ++I) {
      Variable P;
      P.Value = I == 0 ? Name : I < A.size() ? A[I] : "";
      P.Recursive = false;
      P.From = Origin::Automatic;
      S[std::to_string(I)] = P;
    }
    std::string Body = V->Value;
    bool Rec = V->Recursive;
    S.IsCall = true;
    S.Outside = !Scopes.empty() && Scopes.back()->IsCall
                    ? Scopes.back()->Outside
                    : Scopes.size();
    Scopes.push_back(&S);
    // A function may call itself.
    bool Was = Expanding.erase(Name);
    std::string R = Rec ? Expand(Body) : Body;
    if (Was)
      Expanding.insert(Name);
    Scopes.pop_back();
    return R;
  }
  case 'd':
    return mapWords(Expand(Raw), [](StringRef W) {
#ifdef _WIN32
      size_t S = W.find_last_of("/\\:");
#else
      size_t S = W.rfind('/');
#endif
      return S == StringRef::npos ? std::string("./")
                                  : W.take_front(S + 1).str();
    });
  case 'e':
    if (F == "eval") {
      std::string T = Expand(Raw);
      Location Save = Loc;
      eval(T, Loc.File, Loc.Line);
      Loc = Save;
      return "";
    }
    if (F == "error") {
      fatal(Expand(Raw));
    }
    break;
  case 'f':
    if (F == "findstring") {
      Strings A = Args(2);
      return A[1].find(A[0]) != std::string::npos ? A[0] : "";
    }
    if (F == "filter" || F == "filter-out") {
      Strings A = Args(2);
      Strings P = splitWords(A[0]);
      StringSet<> Exact;
      Strings Pats;
      for (const std::string &X : P)
        if (X.find('%') == std::string::npos)
          Exact.insert(X);
        else
          Pats.push_back(X);
      Strings R;
      for (std::string &W : splitWords(A[1])) {
        bool M = Exact.contains(W) || llvm::any_of(Pats, [&](std::string &X) {
                   return patternMatch(X, W, nullptr);
                 });
        if (M == (F == "filter"))
          R.push_back(std::move(W));
      }
      return joinWords(R);
    }
    if (F == "firstword") {
      Strings W = splitWords(Expand(Raw));
      return W.empty() ? "" : W[0];
    }
    if (F == "foreach") {
      auto A = splitArgs(Raw, 3);
      if (A.size() < 3)
        fatal("insufficient number of arguments (" + Twine(A.size()) +
              ") to function 'foreach'");
      std::string Name = StringRef(Expand(A[0])).trim().str();
      VarSet S;
      Variable &V = S[Name];
      V.Recursive = false;
      V.From = Origin::Automatic;
      std::string R;
      bool First = true;
      Strings L = splitWords(Expand(A[1]));
      Scopes.push_back(&S);
      for (const std::string &W : L) {
        S[Name].Value = W;
        if (!First)
          R += ' ';
        First = false;
        R += Expand(A[2]);
      }
      Scopes.pop_back();
      return R;
    }
    if (F == "flavor") {
      Variable *V = find(StringRef(Expand(Raw)).trim());
      return !V ? "undefined" : V->Recursive ? "recursive" : "simple";
    }
    if (F == "file") {
      auto A = splitArgs(Raw, 2);
      std::string Op = Expand(A[0]);
      StringRef N = StringRef(Op).trim();
      bool App = N.consume_front(">>");
      bool Wr = App || N.consume_front(">");
      std::string Err;
      if (!Wr && !N.consume_front("<"))
        fatal("file: invalid file operation: " + N);
      N = N.trim();
      if (N.empty())
        fatal("file: missing filename");
      if (Wr) {
        FileRef Fl = openFile(joinPath(Cwd, N.trim()),
                              App ? OpenMode::Append : OpenMode::Write, &Err);
        if (!Fl)
          fatal("open: " + N.trim() + ": " + Err);
        if (A.size() > 1) {
          std::string T = Expand(A[1]);
          if (T.empty() || T.back() != '\n')
            T += '\n';
          std::error_code EC;
          if (!writeFD(Fl->fd(), T, &EC))
            fatal("write: " + N.trim() + ": " + EC.message());
        }
        return "";
      }
      ErrorOr<std::string> Buf = readText(joinPath(Cwd, N.trim()));
      if (!Buf && Buf.getError() != std::errc::no_such_file_or_directory)
        fatal("read: " + N.trim() + ": " + Buf.getError().message());
      if (!Buf)
        return "";
      StringRef T = *Buf;
      T.consume_back("\n");
      return T.str();
    }
    break;
  case 'i':
    if (F == "if") {
      auto A = splitArgs(Raw, 3);
      if (!StringRef(Expand(A[0].trim())).empty())
        return A.size() > 1 ? Expand(A[1]) : "";
      return A.size() > 2 ? Expand(A[2]) : "";
    }
    if (F == "info") {
      say(Expand(Raw) + "\n");
      outs().flush();
      return "";
    }
    if (F == "intcmp") {
      auto A = splitArgs(Raw, 5);
      if (A.size() < 2)
        fatal("insufficient number of arguments (" + Twine(A.size()) +
              ") to function 'intcmp'");
      long long X = Number(Expand(A[0]), "first"),
                Y = Number(Expand(A[1]), "second");
      if (A.size() == 2)
        return X == Y ? std::to_string(X) : "";
      if (X < Y)
        return Expand(A[2]);
      if (X == Y)
        return A.size() > 3 ? Expand(A[3]) : "";
      return A.size() > 4 ? Expand(A[4]) : A.size() > 3 ? Expand(A[3]) : "";
    }
    break;
  case 'j': {
    Strings A = Args(2);
    Strings X = splitWords(A[0]), Y = splitWords(A[1]);
    Strings R;
    for (size_t I = 0; I < std::max(X.size(), Y.size()); ++I)
      R.push_back((I < X.size() ? X[I] : "") + (I < Y.size() ? Y[I] : ""));
    return joinWords(R);
  }
  case 'l':
    if (F == "lastword") {
      Strings W = splitWords(Expand(Raw));
      return W.empty() ? "" : W.back();
    }
    if (F == "let") {
      auto A = splitArgs(Raw, 3);
      if (A.size() < 3)
        fatal("insufficient number of arguments (" + Twine(A.size()) +
              ") to function 'let'");
      Strings N = splitWords(Expand(A[0]));
      std::string List = Expand(A[1]);
      StringRef L = List;
      VarSet S;
      for (size_t I = 0; I < N.size(); ++I) {
        L = L.ltrim();
        StringRef W = I + 1 == N.size()
                          ? (L.trim().empty() ? StringRef() : L)
                          : L.take_until([](char C) { return isWS(C); });
        L = L.drop_front(W.size());
        Variable V;
        V.Value = W.str();
        V.Recursive = false;
        V.From = Origin::Automatic;
        S[N[I]] = V;
      }
      Scopes.push_back(&S);
      std::string R = Expand(A[2]);
      Scopes.pop_back();
      return R;
    }
    break;
  case 'n':
    return mapWords(Expand(Raw), [](StringRef W) {
#ifdef _WIN32
      size_t S = W.find_last_of("/\\:");
#else
      size_t S = W.rfind('/');
#endif
      return S == StringRef::npos ? W.str() : W.substr(S + 1).str();
    });
  case 'o':
    if (F == "or") {
      for (StringRef X : splitArgs(Raw, ~0u)) {
        std::string V = Expand(X.trim());
        if (!V.empty())
          return V;
      }
      return "";
    }
    if (F == "origin") {
      std::string N = StringRef(Expand(Raw)).trim().str();
      Variable *V = find(N);
      if (!V)
        return N == "MAKEFLAGS" ? "file" : "undefined";
      switch (V->From) {
      case Origin::Default:
        return "default";
      case Origin::Environment:
        return "environment";
      case Origin::File:
        return "file";
      case Origin::EnvOverride:
        return "environment override";
      case Origin::CommandLine:
        return "command line";
      case Origin::Override:
        return "override";
      case Origin::Automatic:
        return "automatic";
      }
    }
    break;
  case 'p': { // patsubst
    Strings A = Args(3);
    return mapWords(A[2], [&](StringRef W) {
      std::string Stem;
      if (!patternMatch(A[0], W, &Stem))
        return W.str();
      return A[0].find('%') == std::string::npos ? A[1]
                                                 : replacePercent(A[1], Stem);
    });
  }
  case 'r': // realpath
  {
    Strings R;
    for (const std::string &W : splitWords(Expand(Raw))) {
      SmallString<256> P;
      if (!fs::real_path(joinPath(Cwd, W), P))
        R.push_back(cleanPath(P));
    }
    return joinWords(R);
  }
  case 's':
    if (F == "subst") {
      Strings A = Args(3);
      if (A[0].empty())
        return A[2] + A[1];
      std::string R;
      size_t I = 0, P;
      while ((P = A[2].find(A[0], I)) != std::string::npos) {
        R.append(A[2], I, P - I);
        R += A[1];
        I = P + A[0].size();
      }
      return R.append(A[2], I, std::string::npos);
    }
    if (F == "strip")
      return joinWords(splitWords(Expand(Raw)));
    if (F == "sort") {
      Strings W = splitWords(Expand(Raw));
      llvm::sort(W);
      W.erase(std::unique(W.begin(), W.end()), W.end());
      return joinWords(W);
    }
    if (F == "suffix") {
      Strings R;
      for (const std::string &X : splitWords(Expand(Raw))) {
        StringRef W = X;
        size_t S = W.find_last_of("/\\"), D = W.rfind('.');
        if (D != StringRef::npos && (S == StringRef::npos || D > S))
          R.push_back(W.substr(D).str());
      }
      return joinWords(R);
    }
    if (F == "shell")
      return shell(Expand(Raw));
    break;
  case 'v': { // value
    Variable *V = find(StringRef(Expand(Raw)).trim());
    return V ? V->Value : "";
  }
  case 'w':
    if (F == "warning") {
      warn(Expand(Raw));
      return "";
    }
    if (F == "wildcard") {
      Strings R;
      for (const std::string &W : splitWords(Expand(Raw)))
        for (std::string &P : globPaths(W, Cwd))
          R.push_back(std::move(P));
      return joinWords(R);
    }
    if (F == "word") {
      Strings A = Args(2);
      long long N = Number(A[0], "first");
      if (N < 1)
        fatal("first argument to 'word' function must be greater than 0");
      Strings W = splitWords(A[1]);
      return size_t(N) <= W.size() ? W[N - 1] : "";
    }
    if (F == "words")
      return std::to_string(splitWords(Expand(Raw)).size());
    if (F == "wordlist") {
      Strings A = Args(3);
      long long B = Number(A[0], "first"), E = Number(A[1], "second");
      if (B < 1)
        fatal("invalid first argument to 'wordlist' function: '" + A[0] + "'");
      Strings W = splitWords(A[2]), R;
      for (long long I = B; I <= E && size_t(I) <= W.size(); ++I)
        R.push_back(W[I - 1]);
      return joinWords(R);
    }
    break;
  }
  return "";
}

//===----------------------------------------------------------------------===//
// Definitions
//===----------------------------------------------------------------------===//

void Make::setGlobal(StringRef Name, StringRef Value, Origin O,
                     bool Recursive) {
  Variable &V = Globals[Name];
  V.Value = Value.str();
  V.From = O;
  V.Recursive = Recursive;
}

void Make::define(VarSet &S, StringRef Name, StringRef Op, StringRef Value,
                  Origin O, bool IsTarget) {
  if (Name.empty())
    fatal("empty variable name");
  BaseEnvValid = false;
  VarEpoch += IsTarget;
  if (Name == ".EXTRA_PREREQS")
    ExtraPrereqs = true;
  if (!IsTarget && &S == &Globals) {
    if (Name == ".DEFAULT_GOAL") {
      DefaultGoal = StringRef(Expand(Value)).trim().str();
      return;
    }
    if (Name == "MAKEFLAGS") {
      std::string V = Op == "=" ? Value.str() : Expand(Value);
      if (Op == "+=") {
        // What is added are options: before the variables.
        std::string Vars = overrides(), Flags = makeFlags();
        if (!Vars.empty())
          Flags.resize(Flags.size() - Vars.size() - 4);
        V = Flags + " " + V + (Vars.empty() ? "" : " -- " + Vars);
      }
      setGlobal(Name, V, O, false);
      applyMakeFlags();
      Globals.erase("MAKEFLAGS");
      return;
    }
  }
  auto It = S.find(Name);
  Variable *Old = It == S.end() ? nullptr : &It->second;
  // The command line and, with -e, the environment win over makefiles.
  auto Rank = [](Origin X) { return static_cast<int>(X); };
  Variable *G = Old;
  if (IsTarget) {
    auto GI = Globals.find(Name);
    if (GI != Globals.end()) {
      G = &GI->second;
      // A target cannot change what the command line has set.
      if (O != Origin::Override &&
          (G->From == Origin::CommandLine || G->From == Origin::EnvOverride)) {
        if (Old && Old->From == Origin::Override)
          return;
        Variable V = *G;
        V.Export = Old ? Old->Export : -1;
        S[Name] = std::move(V);
        return;
      }
    }
  }
  if (Old && Rank(Old->From) > Rank(O) && Old->From != Origin::Automatic)
    return;
  if (Op == "?=") {
    if (Old || (IsTarget && find(Name)))
      return;
    Op = "=";
  } else if (Op.starts_with("?:") ||
             Op == "?!=") { // the same with a value expanded now
    if (Old || (IsTarget && find(Name)))
      return;
    Op = Op.drop_front();
  }
  Variable V;
  if (Old)
    V.Export = Old->Export;
  V.From = O;
  if (Op == "+=") {
    if (!Old) {
      if (IsTarget) {
        V.Append = true;
        // A simple variable outside makes the addition simple as well.
        Variable *Outer = G;
        V.Recursive = !Outer || Outer->Recursive;
        V.Value = V.Recursive ? Value.str() : Expand(Value);
      } else {
        V.Value = Value.str();
      }
    } else {
      V = *Old;
      V.From = std::max(O, Old->From);
      std::string Add = Old->Recursive ? Value.str() : Expand(Value);
      if (!Add.empty())
        V.Value += (V.Value.empty() ? "" : " ") + Add;
    }
  } else if (Op == "=") {
    V.Value = Value.str();
  } else if (Op == "!=") {
    V.Value = shell(Expand(Value), false);
    V.Recursive = true;
  } else { // := and ::=
    V.Value = Expand(Value);
    V.Recursive = false;
    if (Op == ":::=") {
      std::string Q;
      for (char C : V.Value) {
        Q += C;
        if (C == '$')
          Q += '$';
      }
      V.Value = Q;
      V.Recursive = true;
    }
  }
  S[Name] = std::move(V);
}

//===----------------------------------------------------------------------===//
// Reading makefiles
//===----------------------------------------------------------------------===//

struct Make::ReadState {
  struct Cond {
    bool Active, Taken, Parent, HadElse = false;
  };
  std::vector<Cond> Conds;
  bool active() const { return Conds.empty() || Conds.back().Active; }

  // The rule whose recipe is being read.
  bool InRule = false;
  Strings Names;
  bool Double = false, Grouped = false;
  Strings Deps, OrderOnly;
  std::string DepText; // for the second expansion
  bool Static = false;
  std::string StaticPattern;
  Strings StaticDeps, StaticOrder;
  RecipeRef Commands;
  std::optional<std::string> InlineText; // the recipe after ';', as written
  bool LateStatic = false; // DepText holds the prerequisites of a static rule
};

/// Drops a comment: '#' outside of references that no backslash quotes.
static std::string stripComment(StringRef L) {
  if (!L.contains('#'))
    return L.str();
  std::string R;
  for (size_t I = 0; I < L.size();) {
    if (L[I] == '$') {
      size_t E = skipReference(L, I);
      if (E == StringRef::npos) {
        R += L.substr(I);
        break;
      }
      R += L.slice(I, E);
      I = E;
      continue;
    }
    if (L[I] == '\\') {
      size_t E = I;
      while (E < L.size() && L[E] == '\\')
        ++E;
      size_t N = E - I;
      if (E < L.size() && L[E] == '#') {
        R.append(N / 2, '\\');
        I = E;
        if (N % 2) {
          R += '#';
          ++I;
        }
        continue;
      }
      R.append(N, '\\');
      I = E;
      continue;
    }
    if (L[I] == '#')
      break;
    R += L[I++];
  }
  return R;
}

/// Finds an assignment operator: position in *At, "" if there is none.
static StringRef findAssign(StringRef L, size_t *At) {
  size_t I = 0;
  while (I < L.size() && isBlank(L[I]))
    ++I;
  bool Space = false;
  for (; I < L.size();) {
    char C = L[I];
    if (isWS(C)) {
      Space = true;
      ++I;
      continue;
    }
    for (const char *O : {"?:::=", "?::=", "?:=", "?!=", ":::=", "::=", ":=",
                          "+=", "?=", "!=", "="})
      if (L.substr(I).starts_with(O)) {
        *At = I;
        return O;
      }
    if (C == ':' || C == '#')
      return "";
    if (Space)
      return "";
    if (C == '$') {
      I = skipReference(L, I);
      if (I == StringRef::npos)
        return "";
      continue;
    }
    ++I;
  }
  return "";
}

static StringRef takeWord(StringRef &L) {
  L = L.ltrim(" \t");
  size_t E = L.find_first_of(" \t");
  StringRef W = L.take_front(E);
  L = L.drop_front(W.size()).ltrim(" \t");
  return W;
}

bool Make::condValue(StringRef Kind, StringRef R) {
  R = R.trim(" \t");
  bool Def = Kind == "ifdef" || Kind == "ifndef";
  if (Def) {
    std::string N = StringRef(Expand(R)).trim().str();
    Variable *V = find(N);
    bool Is = V && !V->Value.empty();
    if (!V && (N == "MAKEFLAGS" || N == ".DEFAULT_GOAL"))
      Is = !lookup(N).empty();
    return Is == (Kind == "ifdef");
  }
  std::string A, B;
  if (R.starts_with("(")) {
    int Depth = 0;
    size_t Comma = StringRef::npos, End = StringRef::npos;
    for (size_t I = 1; I < R.size(); ++I) {
      if (R[I] == '(')
        ++Depth;
      else if (R[I] == ')') {
        if (Depth-- == 0) {
          End = I;
          break;
        }
      } else if (R[I] == ',' && Depth == 0 && Comma == StringRef::npos)
        Comma = I;
    }
    if (Comma == StringRef::npos || End == StringRef::npos)
      fatal("invalid syntax in conditional");
    A = Expand(R.slice(1, Comma).rtrim(" \t"));
    B = Expand(R.slice(Comma + 1, End).ltrim(" \t"));
  } else {
    auto Quoted = [&]() -> std::string {
      R = R.ltrim(" \t");
      if (R.empty() || (R[0] != '"' && R[0] != '\''))
        fatal("invalid syntax in conditional");
      size_t E = R.find(R[0], 1);
      if (E == StringRef::npos)
        fatal("invalid syntax in conditional");
      std::string V = Expand(R.slice(1, E));
      R = R.substr(E + 1);
      return V;
    };
    A = Quoted();
    B = Quoted();
  }
  return (A == B) == (Kind == "ifeq");
}

bool Make::conditional(StringRef L, ReadState &R) {
  StringRef Rest = L.ltrim(" \t");
  size_t E = 0;
  while (E < Rest.size() && isAlpha(Rest[E]))
    ++E;
  StringRef W = Rest.take_front(E);
  bool If = W == "ifeq" || W == "ifneq" || W == "ifdef" || W == "ifndef";
  if (!If && W != "else" && W != "endif")
    return false;
  if (E < Rest.size() && !isBlank(Rest[E]) &&
      !(If && StringRef("(\"'").contains(Rest[E])) && Rest[E] != '#')
    return false;
  // "endif = x" and "else: y" are not conditionals.
  size_t At;
  if (!If && (!findAssign(Rest, &At).empty() ||
              Rest.substr(E).ltrim().starts_with(":")))
    return false;
  std::string Clean = stripComment(Rest.substr(E));
  StringRef A = StringRef(Clean).trim();
  if (If) {
    ReadState::Cond C;
    C.Parent = R.active();
    C.Active = C.Parent && condValue(W, A);
    C.Taken = C.Active;
    R.Conds.push_back(C);
    return true;
  }
  if (R.Conds.empty())
    fatal("extraneous '" + W + "'");
  if (W == "endif") {
    R.Conds.pop_back();
    return true;
  }
  ReadState::Cond &C = R.Conds.back();
  if (A.empty()) {
    if (C.HadElse)
      fatal("only one 'else' per conditional");
    C.HadElse = true;
    C.Active = C.Parent && !C.Taken;
    C.Taken = true;
    return true;
  }
  size_t K = 0;
  while (K < A.size() && isAlpha(A[K]))
    ++K;
  StringRef Kind = A.take_front(K);
  if (Kind != "ifeq" && Kind != "ifneq" && Kind != "ifdef" && Kind != "ifndef")
    fatal("invalid syntax in conditional");
  C.Active = C.Parent && !C.Taken && condValue(Kind, A.substr(K));
  C.Taken |= C.Active;
  return true;
}

bool Make::assignment(StringRef L, ReadState &R) {
  bool Override = false, Export = false, Private = false;
  StringRef Rest = L.ltrim(" \t");
  for (;;) {
    size_t At;
    StringRef Op = findAssign(Rest, &At);
    StringRef Save = Rest;
    StringRef W = takeWord(Rest);
    // A variable may be called "export" itself.
    bool Named = !Op.empty() && Save.take_front(At).trim() == W;
    if (!Named && (W == "override" || W == "export" || W == "private")) {
      Override |= W == "override";
      Export |= W == "export";
      Private |= W == "private";
      if (W == "export" && findAssign(Rest, &At).empty() &&
          !Rest.starts_with("define")) {
        finishRule(R);
        if (Rest.trim().empty())
          ExportAll = true;
        for (const std::string &N : splitWords(Expand(Rest))) {
          Variable *V = find(N);
          if (V)
            V->Export = 1;
          else {
            Variable &NV = Globals[N];
            NV.Export = 1;
            NV.From = Origin::File;
          }
        }
        BaseEnvValid = false;
        return true;
      }
      continue;
    }
    if (!Named && W == "unexport") {
      finishRule(R);
      if (Rest.trim().empty())
        ExportAll = false;
      if (StringRef O = findAssign(Rest, &At); !O.empty()) {
        std::string N = StringRef(Expand(Rest.take_front(At))).trim().str();
        define(Globals, N, O, Rest.substr(At + O.size()).ltrim(" \t"),
               Origin::File);
        Globals[N].Export = 0;
        return true;
      }
      for (const std::string &N : splitWords(Expand(Rest)))
        Globals[N].Export = 0;
      BaseEnvValid = false;
      return true;
    }
    if (!Named && W == "undefine") {
      finishRule(R);
      std::string N = StringRef(Expand(Rest)).trim().str();
      Variable *V = find(N);
      if (V && (V->From != Origin::CommandLine || Override))
        Globals.erase(N);
      return true;
    }
    if (Op.empty())
      return false;
    findAssign(Save, &At);
    finishRule(R);
    std::string Name = StringRef(Expand(Save.take_front(At))).trim().str();
    StringRef Value = Save.substr(At + Op.size()).ltrim(" \t");
    define(Globals, Name, Op, Value,
           Override ? Origin::Override : Origin::File);
    if (Export)
      Globals[Name].Export = 1;
    if (Private)
      Globals[Name].Private = true;
    return true;
  }
}

Strings Make::splitNames(StringRef S, bool Glob) {
  Strings Out;
  for (size_t I = 0; I < S.size();) {
    while (I < S.size() && isWS(S[I]))
      ++I;
    if (I >= S.size())
      break;
    std::string N;
    while (I < S.size() && !isWS(S[I])) {
      if (S[I] == '\\' && I + 1 < S.size() &&
          (isBlank(S[I + 1]) || S[I + 1] == ':' || S[I + 1] == '#'))
        ++I;
      N += S[I++];
    }
    while (StringRef(N).starts_with("./") && N.size() > 2) {
      N.erase(0, 2);
      while (!N.empty() && N[0] == '/')
        N.erase(0, 1);
    }
    // LIB(A B) is LIB(A) LIB(B).
    size_t Open = N.find('(');
    if (Open != std::string::npos && Open) {
      std::string Rest = N.substr(Open + 1);
      if (N.back() != ')')
        if (size_t E = S.find(')', I); E != StringRef::npos &&
                                       (E + 1 == S.size() || isWS(S[E + 1])) &&
                                       !S.slice(I, E).contains('(')) {
          Rest += S.slice(I, E + 1);
          I = E + 1;
        }
      if (StringRef(Rest).ends_with(")")) {
        Rest.pop_back();
        std::string Lib = N.substr(0, Open);
        for (const std::string &M : splitWords(Rest)) {
          Strings L;
          // These are the members the library has now.
          if (Glob && hasGlob(M) && M.find('%') == std::string::npos)
            for (const ArchiveMember &A : archiveMembers(joinPath(Cwd, Lib)))
              if (globMatch(M, A.Name))
                L.push_back(A.Name);
          if (L.empty())
            L.push_back(M);
          for (const std::string &X : L)
            Out.push_back(Lib + "(" + X + ")");
        }
        if (!StringRef(Rest).trim().empty())
          continue;
      }
    }
    if (Glob && hasGlob(N) && N.find('%') == std::string::npos) {
      Strings P = globPaths(N, Cwd);
      if (!P.empty()) {
        Out.insert(Out.end(), P.begin(), P.end());
        continue;
      }
    }
    if (!N.empty())
      Out.push_back(std::move(N));
  }
  return Out;
}

void Make::include(StringRef Names, bool Optional) {
  std::string Text = Expand(Names);
  for (const std::string &W : splitWords(Text)) {
    Strings L;
    if (hasGlob(W))
      L = globPaths(W, Cwd);
    if (L.empty())
      L.push_back(W);
    for (const std::string &F : L) {
      std::string P = F;
      if (!isAbsolute(F) && !fs::exists(joinPath(Cwd, F)))
        for (const std::string &D : Opts.IncludeDirs)
          if (fs::exists(joinPath(Cwd, joinPath(D, F)))) {
            P = joinPath(D, F);
            break;
          }
      Location Save = Loc;
      bool Ok = readFile(P, Optional);
      Loc = Save;
      if (!Ok && !Optional)
        MissingIncludes.push_back({P, Loc});
    }
  }
}

bool Make::readFile(const std::string &Path, bool Optional) {
  Included.push_back(Path);
  if (!Optional)
    Required.insert(Path);
#ifdef _WIN32
  if (Path == "/dev/null")
    return true;
#endif
  std::string Full = joinPath(Cwd, Path);
  if (fs::is_directory(Full))
    return false;
  ErrorOr<std::string> Buf = readText(Full);
  if (!Buf)
    return false;
  SaveAndRestore<unsigned> Level(IncludeDepth, IncludeDepth + 1);
  if (IncludeDepth > 1000)
    fatal(Path + ": makefiles include each other too deeply");
  debug('v', "Reading makefile '" + Path + "'...");
  MakefileList.push_back(Path);
  setGlobal("MAKEFILE_LIST", lookup("MAKEFILE_LIST") + " " + Path,
            Origin::File);
  StringRef T = *Buf;
  T.consume_front("\xEF\xBB\xBF");
  eval(T, Path, 1);
  return true;
}

void Make::eval(StringRef Text, const std::string &File, unsigned Line) {
  ReadState R;
  Loc.File = File;
  size_t I = 0;
  bool IsEval = Line != 1;
  unsigned Next = Line;
  std::string Prefix = "\t";
  auto Physical = [&](StringRef &L) {
    if (I >= Text.size())
      return false;
    size_t E = Text.find('\n', I);
    L = Text.slice(I, E);
    I = E == StringRef::npos ? Text.size() : E + 1;
    if (!IsEval)
      ++Next;
    L.consume_back("\r");
    if (size_t Z = L.find('\0'); Z != StringRef::npos) {
      Location Here = Loc;
      Loc.File = File;
      Loc.Line = IsEval ? Line : Next - 1;
      warn("warning: NUL character seen; rest of line ignored");
      Loc = Here;
      L = L.take_front(Z);
    }
    return true;
  };
  auto Continues = [](StringRef L) {
    size_t N = L.size() - L.rtrim('\\').size();
    return N % 2 == 1;
  };
  StringRef L;
  while (true) {
    Loc.Line = Next;
    Loc.File = File;
    if (interruption())
      endInterrupted();
    if (!Physical(L))
      break;
    if (Variable *RP = find(".RECIPEPREFIX"))
      Prefix = RP->Value.empty() ? "\t" : RP->Value.substr(0, 1);
    if (R.InRule && L.starts_with(Prefix)) {
      // A recipe line; continuation lines stay as written.
      std::string C = L.drop_front().str();
      unsigned First = Loc.Line;
      while (Continues(L)) {
        if (!Physical(L))
          break;
        C += '\n';
        C += L.starts_with(Prefix) ? L.drop_front() : L;
      }
      if (!R.active())
        continue;
      if (!R.Commands) {
        R.Commands = std::make_shared<Recipe>();
        R.Commands->Loc = {File, First};
      }
      R.Commands->Lines.push_back(std::move(C));
      R.Commands->Numbers.push_back(First);
      continue;
    }
    std::string Joined;
    R.InlineText.reset();
    if (Continues(L)) {
      // The recipe after a ';' keeps its lines.
      size_t Semi = findOutside(L, ";#");
      if (Semi != StringRef::npos && L[Semi] == ';')
        R.InlineText = L.substr(Semi + 1).str();
      Joined = L.drop_back().rtrim(" \t").str();
      for (;;) {
        StringRef M;
        if (!Physical(M))
          break;
        bool More = Continues(M);
        if (R.InlineText)
          *R.InlineText +=
              "\n" + (M.starts_with(Prefix) ? M.drop_front() : M).str();
        StringRef P = More ? M.drop_back().rtrim(" \t") : M;
        P = P.ltrim(" \t");
        if (!P.empty() || !More)
          Joined += ' ';
        Joined += P;
        if (!More)
          break;
      }
      L = Joined;
    }
    StringRef Trim = L.ltrim(" \t");
    if (Trim.empty() || Trim[0] == '#')
      continue;
    if (conditional(L, R))
      continue;

    // define ... endef, also when it is skipped.
    {
      StringRef D = Trim;
      bool Ov = false, Ex = false;
      while (true) {
        StringRef Save = D;
        StringRef W = takeWord(D);
        if (W == "override")
          Ov = true;
        else if (W == "export")
          Ex = true;
        else {
          D = Save;
          break;
        }
      }
      StringRef Save = D;
      size_t At;
      if (takeWord(D) == "define" && !D.empty() &&
          !(!findAssign(Save, &At).empty() &&
            Save.take_front(At).trim() == "define")) {
        std::string Head = stripComment(D);
        StringRef Op = findAssign(Head, &At);
        std::string Name =
            (Op.empty() ? StringRef(Head) : StringRef(Head).take_front(At))
                .trim()
                .str();
        std::string Body;
        unsigned Nest = 1;
        Location Start = Loc;
        StringRef M;
        bool First = true;
        while (true) {
          if (!Physical(M))
            fatal("missing 'endef', unterminated 'define'", &Start);
          if (!M.starts_with(Prefix)) {
            StringRef X = M;
            StringRef W = takeWord(X);
            if (W == "define")
              ++Nest;
            else if ((W == "endef" || W.starts_with("endef#")) && --Nest == 0)
              break;
          }
          if (!First)
            Body += '\n';
          First = false;
          // Continued lines are joined here, also those of recipes.
          while (Continues(M)) {
            Body += M.drop_back().rtrim(" \t");
            Body += ' ';
            if (!Physical(M))
              M = "";
            M = M.ltrim(" \t");
          }
          Body += M;
        }
        if (!R.active())
          continue;
        finishRule(R);
        Name = Expand(Name);
        define(Globals, Name, Op.empty() ? "=" : Op, Body,
               Ov ? Origin::Override : Origin::File);
        if (Ex)
          Globals[Name].Export = 1;
        continue;
      }
    }
    if (!R.active())
      continue;

    std::string Clean = stripComment(L);
    if (StringRef(Clean).trim().empty())
      continue;
    if (assignment(Clean, R))
      continue;
    StringRef Rest = Clean;
    StringRef W = takeWord(Rest);
    if ((W == "include" || W == "-include" || W == "sinclude") &&
        !Rest.starts_with(":")) {
      finishRule(R);
      include(Rest, W != "include");
      continue;
    }
    if ((W == "load" || W == "-load") && !Rest.empty() &&
        findColon(Clean) == StringRef::npos)
      fatal("the 'load' directive is not supported");
    if (W == "vpath") {
      finishRule(R);
      std::string T = Expand(Rest);
      StringRef V = T;
      std::string P = takeWord(V).str();
      if (P.empty()) {
        VPaths.clear();
      } else if (V.trim().empty()) {
        llvm::erase_if(VPaths, [&](auto &X) { return X.first == P; });
      } else {
        Strings Dirs;
        for (StringRef X : splitPathList(V))
          for (std::string &Y : splitWords(X))
            Dirs.push_back(std::move(Y));
        VPaths.push_back({P, Dirs});
      }
      continue;
    }
    finishRule(R);
    if (L.starts_with("\t") && !IsEval && findColon(Clean) == StringRef::npos)
      fatal("recipe commences before first target");
    // Comments are not removed from a recipe after ';'.
    rule(L, R);
  }
  finishRule(R);
  if (!R.Conds.empty())
    fatal("missing 'endif'");
}

void Make::rule(StringRef Raw, ReadState &R) {
  size_t Semi = findOutside(Raw, ";#");
  std::string Head;
  std::optional<std::string> Inline;
  size_t Colon = findColon(Raw);
  auto CutAt = [&](size_t P) {
    if (P != StringRef::npos && Raw[P] == ';') {
      Head = stripComment(Raw.take_front(P));
      Inline = (R.InlineText ? StringRef(*R.InlineText) : Raw.substr(P + 1))
                   .ltrim(" \t")
                   .str();
    } else {
      Head = stripComment(Raw);
    }
  };
  if (Colon != StringRef::npos) {
    // Target-specific variables may hold a ';'.
    size_t At;
    std::string NoComment = stripComment(Raw);
    size_t C2 = findColon(NoComment);
    if (C2 != StringRef::npos) {
      size_t V = C2 + 1;
      if (StringRef(NoComment).substr(V).starts_with(":"))
        ++V;
      StringRef Rest = StringRef(NoComment).substr(V);
      bool Ov = false, Ex = false, Un = false, Pr = false;
      for (;;) {
        StringRef S = Rest;
        StringRef W = takeWord(Rest);
        if (W == "override")
          Ov = true;
        else if (W == "export")
          Ex = true;
        else if (W == "unexport")
          Un = true;
        else if (W == "private")
          Pr = true;
        else {
          Rest = S;
          break;
        }
      }
      // "all:;@X=1 cmd" is a recipe.
      StringRef Op = findAssign(Rest, &At);
      if (!Op.empty() && !Rest.take_front(At).contains(';')) {
        StringRef Value = Rest.substr(At + Op.size()).ltrim(" \t");
        Origin O = Ov ? Origin::Override : Origin::File;
        for (const std::string &N :
             splitNames(Expand(StringRef(NoComment).take_front(C2)), true)) {
          // The definition can use what the target has already.
          std::vector<VarSet *> Outside = Scopes;
          if (N.find('%') == std::string::npos) {
            Target &T = target(N);
            if (!T.Vars)
              T.Vars = std::make_unique<VarSet>();
            Scopes.push_back(T.Vars.get());
          }
          std::string Name =
              StringRef(Expand(Rest.take_front(At))).trim().str();
          if (N.find('%') != std::string::npos) {
            VarSet Tmp;
            define(Tmp, Name, Op, Value, O, true);
            if (Tmp.count(Name)) {
              Tmp[Name].Export = Ex ? 1 : Un ? 0 : -1;
              Tmp[Name].Private = Pr;
              PatternVars.push_back({N, Name, Tmp[Name]});
            }
            continue;
          }
          Target &T = target(N);
          define(*T.Vars, Name, Op, Value, O, true);
          Scopes = Outside;
          auto It = T.Vars->find(Name);
          if (It != T.Vars->end()) {
            if (Ex || Un)
              It->second.Export = Ex;
            It->second.Private |= Pr;
          }
        }
        return;
      }
    }
  }
  CutAt(Semi);
  Colon = findColon(Head);
  if (Colon == StringRef::npos) {
    Head = Expand(Head);
    if (StringRef(Head).trim().empty() && !Inline)
      return;
    Colon = findColon(Head);
    if (Colon == StringRef::npos)
      fatal(StringRef(Raw).starts_with("        ")
                ? Twine("missing separator (did you mean TAB instead of 8 "
                        "spaces?)")
                : Twine("missing separator"));
    // Expanded already.
    std::string Q;
    for (char C : Head) {
      Q += C;
      if (C == '$')
        Q += '$';
    }
    Head = Q;
    Colon = findColon(Head);
  }
  StringRef H = Head;
  StringRef Left = H.take_front(Colon), Right = H.substr(Colon + 1);
  R.Double = Right.consume_front(":");
  R.Grouped = Left.consume_back("&");
  std::string Names = Expand(Left);
  R.Names = splitNames(Names, true);
  R.Deps.clear();
  R.OrderOnly.clear();
  R.DepText.clear();
  R.Static = false;
  R.Commands.reset();
  // Double expansion keeps the text with one level of '$' removed.
  std::string DepText = Expand(Right);
  R.LateStatic = false;
  size_t C2 = findColon(DepText);
  auto Split = [&](StringRef T, Strings &D, Strings &O, bool Glob) {
    size_t Bar = T.find('|');
    D = splitNames(T.take_front(Bar), Glob);
    if (Bar != StringRef::npos)
      O = splitNames(T.substr(Bar + 1), Glob);
  };
  if (C2 != StringRef::npos) {
    Strings P = splitNames(StringRef(DepText).take_front(C2), false);
    if (P.size() != 1 || P[0].find('%') == std::string::npos)
      fatal(P.empty()      ? "missing target pattern"
            : P.size() > 1 ? "multiple target patterns"
                           : "target pattern contains no '%'");
    R.Static = true;
    R.StaticPattern = P[0];
    if (SecondExpansion && DepText.find('$', C2) != std::string::npos) {
      R.LateStatic = true;
      R.DepText = DepText.substr(C2 + 1);
    }
    R.StaticDeps.clear();
    R.StaticOrder.clear();
    if (!R.LateStatic)
      Split(StringRef(DepText).substr(C2 + 1), R.StaticDeps, R.StaticOrder,
            false);
  } else if (SecondExpansion && DepText.find('$') != std::string::npos) {
    R.DepText = DepText;
  } else {
    Split(DepText, R.Deps, R.OrderOnly, true);
  }
  if (is_contained(R.Names, ".WAIT") &&
      !(R.Deps.empty() && R.OrderOnly.empty()))
    warn(".WAIT should not have prerequisites");
  // Conditionals after this line may look at it, before the recipe ends.
  if (DefaultGoal.empty() && !NoDefaultGoal)
    for (const std::string &N : R.Names)
      if ((N[0] != '.' || N.find('/') != std::string::npos) &&
          N.find('%') == std::string::npos) {
        DefaultGoal = N;
        break;
      }
  R.InRule = true;
  if (Inline) {
    R.Commands = std::make_shared<Recipe>();
    R.Commands->Loc = Loc;
    R.Commands->Lines.push_back(*Inline);
    R.Commands->Numbers.push_back(Loc.Line);
  }
}

void Make::finishRule(ReadState &R) {
  if (!R.InRule)
    return;
  R.InRule = false;
  if (R.Grouped && !R.Commands)
    fatal("grouped targets must provide a recipe");
  if (!R.Static) {
    addRule(R.Names, R.Double, R.Grouped, R.Deps, R.OrderOnly, R.Commands,
            R.DepText, "");
    return;
  }
  for (const std::string &N : R.Names) {
    std::string Stem;
    if (!patternMatch(R.StaticPattern, N, &Stem)) {
      warn("target '" + N + "' doesn't match the target pattern");
      continue;
    }
    Strings D, O;
    std::string Late;
    if (R.LateStatic)
      for (const std::string &X : lateWords(R.DepText))
        Late += (Late.empty() ? "" : " ") + replacePercent(X, Stem);
    for (const std::string &X : R.StaticDeps)
      if (std::string N = replacePercent(X, Stem); !N.empty())
        D.push_back(N);
    for (const std::string &X : R.StaticOrder)
      O.push_back(replacePercent(X, Stem));
    addRule({N}, R.Double, false, D, O, R.Commands, Late, Stem);
  }
}

/// Words of a text for the second expansion: a reference is part of one word.
Strings lateWords(StringRef S) {
  Strings W;
  for (size_t I = 0; I < S.size();) {
    if (isWS(S[I])) {
      ++I;
      continue;
    }
    size_t B = I;
    while (I < S.size() && !isWS(S[I]))
      I = S[I] == '$' ? skipReference(S, I) : I + 1;
    // LIB(A B) is one word as well.
    StringRef X = S.slice(B, I);
    size_t Open = 0;
    while (Open < X.size() && X[Open] != '(')
      Open = X[Open] == '$' ? skipReference(X, Open) : Open + 1;
    if (Open && Open < X.size() && !X.ends_with(")"))
      if (size_t E = S.find(')', I);
          E != StringRef::npos && (E + 1 == S.size() || isWS(S[E + 1])))
        I = E + 1;
    W.push_back(S.slice(B, I).str());
  }
  return W;
}

Target &Make::target(StringRef Name) {
#ifdef _WIN32
  auto &P = Targets[pathKey(Name)];
#else
  auto &P = Targets[Name];
#endif
  if (!P) {
    P = std::make_unique<Target>();
    P->Name = P->Path = Name.str();
  }
  return *P;
}

Target *Make::findTarget(StringRef Name) {
#ifdef _WIN32
  auto It = Targets.find(pathKey(Name));
#else
  auto It = Targets.find(Name);
#endif
  return It == Targets.end() ? nullptr : It->second.get();
}

void Make::specialTarget(StringRef N, const Strings &Deps) {
  auto Into = [&](StringSet<> &S) {
    for (const std::string &D : Deps)
      S.insert(D);
  };
  if (N == ".PHONY") {
    for (const std::string &D : Deps)
      target(D).Phony = target(D).Mentioned = true;
  } else if (N == ".SUFFIXES") {
    if (Deps.empty())
      Suffixes.clear();
    for (const std::string &D : Deps)
      if (!is_contained(Suffixes, D))
        Suffixes.push_back(D);
    setGlobal("SUFFIXES", joinWords(Suffixes), Origin::Default);
  } else if (N == ".SECONDEXPANSION") {
    SecondExpansion = true;
  } else if (N == ".EXPORT_ALL_VARIABLES") {
    ExportAll = true;
  } else if (N == ".NOTPARALLEL") {
    if (Deps.empty())
      NotParallel = true;
    Into(NotParallelSet);
  } else if (N == ".ONESHELL") {
    OneShell = true;
  } else if (N == ".DELETE_ON_ERROR") {
    DeleteOnError = true;
  } else if (N == ".SILENT") {
    if (Deps.empty())
      SilentAll = true;
    Into(SilentSet);
  } else if (N == ".IGNORE") {
    if (Deps.empty())
      IgnoreAll = true;
    Into(IgnoreSet);
  } else if (N == ".LOW_RESOLUTION_TIME") {
    for (const std::string &D : Deps)
      target(D).LowResolution = true;
  } else if (N == ".POSIX") {
    Posix = true;
    auto Default = [&](StringRef Name, StringRef V) {
      auto It = Globals.find(Name);
      if (It == Globals.end() || It->second.From == Origin::Default)
        setGlobal(Name, V, Origin::Default);
    };
    Default(".SHELLFLAGS", "-ec");
    if (!Opts.NoVars) {
      Default("CC", "c99");
      Default("CFLAGS", "-O1");
      Default("FC", "fort77");
      Default("FFLAGS", "-O1");
      Default("SCCSGETFLAGS", "-s");
    }
  } else if (N == ".INTERMEDIATE") {
    for (const std::string &D : Deps)
      target(D).Intermediate = true;
  } else if (N == ".NOTINTERMEDIATE") {
    NoneIntermediate |= Deps.empty();
    NotIntermediate.insert(NotIntermediate.end(), Deps.begin(), Deps.end());
  } else if (N == ".PRECIOUS" || N == ".SECONDARY") {
    const bool Secondary = N == ".SECONDARY";
    Strings &Patterns = Secondary ? SecondaryPatterns : PreciousPatterns;
    if (Secondary) {
      AllSecondary |= Deps.empty();
      for (const std::string &D : Deps)
        target(D).Intermediate = true;
    } else if (Deps.empty()) {
      Patterns.push_back("%");
    }
    Into(Secondary ? SecondarySet : PreciousSet);
    for (const std::string &D : Deps)
      if (D.find('%') != std::string::npos)
        Patterns.push_back(D);
  }
}

void addDeps(std::vector<Dep> &To, const Strings &L, bool OrderOnly) {
  bool Wait = false;
  for (const std::string &N : L) {
    if (N == ".WAIT") {
      Wait = true;
      continue;
    }
    To.push_back({N, OrderOnly, N, false, false, Wait});
    Wait = false;
  }
}

void Make::addRule(const Strings &Names, bool Double, bool Grouped,
                   const Strings &Deps, const Strings &OrderOnly,
                   RecipeRef Commands, StringRef DepText, StringRef Stem) {
  if (Names.empty())
    return;
  bool Pattern = llvm::any_of(Names, [](const std::string &N) {
    return N.find('%') != std::string::npos;
  });
  if (Pattern && Stem.empty()) {
    PatternRule P;
    P.Targets = Names;
    P.Deps = Deps;
    P.OrderOnly = OrderOnly;
    if (!DepText.empty()) {
      P.Deps = lateWords(DepText);
      P.Late = true;
    }
    P.Commands = Commands;
    P.Terminal = Double;
    // A file named here is not intermediate.
    if (!P.Late)
      for (const Strings *L : {&P.Deps, &P.OrderOnly})
        for (const std::string &D : *L)
          if (D != ".WAIT" && D.find('%') == std::string::npos)
            target(D).Named = true;
    // The same pattern again replaces the rule; without a recipe it only
    // cancels it.
    llvm::erase_if(Patterns, [&](const PatternRule &Q) {
      return Q.Targets == P.Targets && Q.Deps == P.Deps;
    });
    if (Commands)
      Patterns.push_back(std::move(P));
    return;
  }
  for (const std::string &N : Names) {
    if (N[0] == '.' && N.size() > 1 && isUpper(N[1])) {
      if (N == ".DEFAULT") {
        DefaultRecipe = Commands;
        continue;
      }
      specialTarget(N, Deps);
      if (N == ".WAIT") {
        Location L = Loc;
        if (Commands)
          Loc = Commands->Loc;
        if (Commands)
          warn(".WAIT should not have commands");
        Loc = L;
        continue;
      }
      if (!Commands)
        continue;
    }
    Target &T = target(N);
    T.Mentioned = true;
    if (T.IsTarget && T.DoubleColon != Double)
      fatal("target file '" + N + "' has both : and :: entries");
    bool First = !T.IsTarget;
    T.IsTarget = true;
    T.DoubleColon = Double;
    T.Grouped |= Grouped;
    if (Grouped)
      for (const std::string &M : Names)
        if (M != N)
          T.Also.push_back(M);
    RuleInst New;
    addDeps(New.Deps, Deps, false);
    addDeps(New.Deps, OrderOnly, true);
    if (!DepText.empty()) {
      Dep D;
      D.Name = DepText.str();
      D.Late = true;
      New.Deps.push_back(std::move(D));
    }
    New.Commands = Commands;
    New.Stem = Stem.str();
    if (First || Double) {
      T.Rules.push_back(std::move(New));
    } else {
      RuleInst &Old = T.Rules[0];
      if (Commands) {
        if (Old.Commands) {
          Location L = Loc;
          Loc = Commands->Loc;
          warn("warning: overriding recipe for target '" + N + "'");
          Loc = Old.Commands->Loc;
          warn("warning: ignoring old recipe for target '" + N + "'");
          Loc = L;
        }
        // The rule with the recipe gives $<.
        Old.Commands = Commands;
        New.Deps.insert(New.Deps.end(), Old.Deps.begin(), Old.Deps.end());
        Old.Deps = std::move(New.Deps);
      } else {
        Old.Deps.insert(Old.Deps.end(), New.Deps.begin(), New.Deps.end());
      }
      if (!Stem.empty())
        Old.Stem = Stem.str();
    }
    for (const Strings *L : {&Deps, &OrderOnly})
      for (const std::string &D : *L)
        if (D != ".WAIT")
          target(D).Mentioned = true;
  }
}

/// Old-fashioned suffix rules become pattern rules.
void Make::addSuffixRules() {
  if (SuffixRulesDone)
    return;
  SuffixRulesDone = true;
  auto Add = [&](const std::string &Name, std::string Tgt, std::string Src) {
    PatternRule P;
    Target *T = findTarget(Name);
    if (T && !T->Rules.empty() && T->Rules[0].Commands &&
        !T->Rules[0].Deps.empty()) {
      if (Posix)
        return; // an ordinary target
      SaveAndRestore<Location> At(Loc, T->Rules[0].Commands->Loc);
      if (Tgt != "(%.o)")
        warn("warning: ignoring prerequisites on suffix rule definition");
    }
    if (T && !T->Rules.empty() && T->Rules[0].Commands)
      P.Commands = T->Rules[0].Commands;
    else if (auto It = BuiltinSuffixRules.find(Name);
             It != BuiltinSuffixRules.end())
      P.Commands = It->second;
    else
      return;
    P.Targets = {std::move(Tgt)};
    P.Deps = {std::move(Src)};
    // A rule in the makefile for the same files comes first.
    if (llvm::any_of(Patterns, [&](const PatternRule &Q) {
          return Q.Targets == P.Targets && Q.Deps == P.Deps;
        }))
      return;
    Patterns.push_back(std::move(P));
  };
  for (const std::string &From : Suffixes) {
    // Files that go into a library.
    Add(From + ".a", "(%.o)", "%" + From);
    Add(From, "%", "%" + From);
    for (const std::string &To : Suffixes)
      Add(From + To, "%" + To, "%" + From);
  }
}

//===----------------------------------------------------------------------===//
// Start
//===----------------------------------------------------------------------===//

void Make::builtins() {
  struct Def {
    const char *N, *V;
  };
  if (!Opts.NoVars) {
    static const Def Vars[] = {
        {"AR", "ar"},
        {"ARFLAGS", "-rv"},
        {"AS", "as"},
        {"CC", "cc"},
        {"CXX", "g++"},
        {"OBJC", "cc"},
        {"CPP", "$(CC) -E"},
        {"LD", "ld"},
        {"LEX", "lex"},
        {"YACC", "yacc"},
        {"MAKEINFO", "makeinfo"},
        {"RM", "rm -f"},
        {"OUTPUT_OPTION", "-o $@"},
        {"COMPILE.c", "$(CC) $(CFLAGS) $(CPPFLAGS) $(TARGET_ARCH) -c"},
        {"COMPILE.cc", "$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(TARGET_ARCH) -c"},
        {"COMPILE.cpp", "$(COMPILE.cc)"},
        {"COMPILE.C", "$(COMPILE.cc)"},
        {"COMPILE.m", "$(OBJC) $(OBJCFLAGS) $(CPPFLAGS) $(TARGET_ARCH) -c"},
        {"FC", "f77"},
        {"F77", "$(FC)"},
        {"F77FLAGS", "$(FFLAGS)"},
        {"PC", "pc"},
        {"M2C", "m2c"},
        {"LINT", "lint"},
        {"GET", "get"},
        {"CO", "co"},
        {"TEX", "tex"},
        {"TEXI2DVI", "texi2dvi"},
        {"WEAVE", "weave"},
        {"CWEAVE", "cweave"},
        {"TANGLE", "tangle"},
        {"CTANGLE", "ctangle"},
        {"COMPILE.f", "$(FC) $(FFLAGS) $(TARGET_ARCH) -c"},
        {"COMPILE.F", "$(FC) $(FFLAGS) $(CPPFLAGS) $(TARGET_ARCH) -c"},
        {"COMPILE.r", "$(FC) $(FFLAGS) $(RFLAGS) $(TARGET_ARCH) -c"},
        {"COMPILE.p", "$(PC) $(PFLAGS) $(CPPFLAGS) $(TARGET_ARCH) -c"},
        {"COMPILE.S", "$(CC) $(ASFLAGS) $(CPPFLAGS) $(TARGET_MACH) -c"},
        {"COMPILE.s", "$(AS) $(ASFLAGS) $(TARGET_MACH)"},
        {"LINK.c", "$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) $(TARGET_ARCH)"},
        {"LINK.cc", "$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(LDFLAGS) $(TARGET_ARCH)"},
        {"LINK.cpp", "$(LINK.cc)"},
        {"LINK.m",
         "$(OBJC) $(OBJCFLAGS) $(CPPFLAGS) $(LDFLAGS) $(TARGET_ARCH)"},
        {"LINK.C", "$(LINK.cc)"},
        {"LINK.f", "$(FC) $(FFLAGS) $(LDFLAGS) $(TARGET_ARCH)"},
        {"LINK.F", "$(FC) $(FFLAGS) $(CPPFLAGS) $(LDFLAGS) $(TARGET_ARCH)"},
        {"LINK.r", "$(FC) $(FFLAGS) $(RFLAGS) $(LDFLAGS) $(TARGET_ARCH)"},
        {"LINK.p", "$(PC) $(PFLAGS) $(CPPFLAGS) $(LDFLAGS) $(TARGET_ARCH)"},
        {"LINK.S", "$(CC) $(ASFLAGS) $(CPPFLAGS) $(LDFLAGS) $(TARGET_MACH)"},
        {"LINK.s", "$(CC) $(ASFLAGS) $(LDFLAGS) $(TARGET_MACH)"},
        {"LEX.l", "$(LEX) $(LFLAGS) -t"},
        {"YACC.y", "$(YACC) $(YFLAGS)"},
        {"PREPROCESS.S", "$(CC) -E $(CPPFLAGS)"},
        {"PREPROCESS.F", "$(FC) $(FFLAGS) $(CPPFLAGS) $(TARGET_ARCH) -F"},
        {"PREPROCESS.r", "$(FC) $(FFLAGS) $(RFLAGS) $(TARGET_ARCH) -F"},
        {"LINK.o", "$(CC) $(LDFLAGS) $(TARGET_ARCH)"},
    };
    for (const Def &D : Vars)
      if (!Globals.count(D.N)) {
        setGlobal(D.N, D.V, Origin::Default, true);
        BuiltinVars.push_back(D.N);
      }
  }
  if (!Opts.NoRules) {
    Suffixes = {".out", ".a",   ".ln", ".o",   ".c",   ".cc",  ".C", ".cpp",
                ".p",   ".f",   ".F",  ".m",   ".r",   ".y",   ".l", ".ym",
                ".lm",  ".s",   ".S",  ".mod", ".sym", ".def", ".h", ".info",
                ".dvi", ".tex", ".sh", ".elc", ".el"};
    auto P = [&](const char *N, const char *C) {
      auto R = std::make_shared<Recipe>();
      R->Lines = {C};
      R->Numbers = {0};
      R->Loc.File = "<builtin>";
      BuiltinSuffixRules[N] = R;
    };
    P(".c.o", "$(COMPILE.c) $(OUTPUT_OPTION) $<");
    P(".cc.o", "$(COMPILE.cc) $(OUTPUT_OPTION) $<");
    P(".cpp.o", "$(COMPILE.cpp) $(OUTPUT_OPTION) $<");
    P(".C.o", "$(COMPILE.C) $(OUTPUT_OPTION) $<");
    P(".m.o", "$(COMPILE.m) $(OUTPUT_OPTION) $<");
    P(".f.o", "$(COMPILE.f) $(OUTPUT_OPTION) $<");
    P(".F.o", "$(COMPILE.F) $(OUTPUT_OPTION) $<");
    P(".r.o", "$(COMPILE.r) $(OUTPUT_OPTION) $<");
    P(".p.o", "$(COMPILE.p) $(OUTPUT_OPTION) $<");
    P(".S.o", "$(COMPILE.S) -o $@ $<");
    P(".s.o", "$(COMPILE.s) -o $@ $<");
    P(".y.c", "$(YACC.y) $< && mv -f y.tab.c $@");
    P(".l.c", "$(RM) $@ && $(LEX.l) $< > $@");
    P(".l.r", "$(LEX.l) $< > $@");
    P(".S.s", "$(PREPROCESS.S) $< > $@");
    P(".F.f", "$(PREPROCESS.F) $(OUTPUT_OPTION) $<");
    P(".r.f", "$(PREPROCESS.r) $(OUTPUT_OPTION) $<");
    P(".tex.dvi", "$(TEX) $<");
    P(".o", "$(LINK.o) $^ $(LOADLIBES) $(LDLIBS) -o $@");
    P(".c", "$(LINK.c) $^ $(LOADLIBES) $(LDLIBS) -o $@");
    P(".cc", "$(LINK.cc) $^ $(LOADLIBES) $(LDLIBS) -o $@");
    P(".cpp", "$(LINK.cpp) $^ $(LOADLIBES) $(LDLIBS) -o $@");
    P(".C", "$(LINK.C) $^ $(LOADLIBES) $(LDLIBS) -o $@");
    P(".m", "$(LINK.m) $^ $(LOADLIBES) $(LDLIBS) -o $@");
    P(".f", "$(LINK.f) $^ $(LOADLIBES) $(LDLIBS) -o $@");
    P(".F", "$(LINK.F) $^ $(LOADLIBES) $(LDLIBS) -o $@");
    P(".r", "$(LINK.r) $^ $(LOADLIBES) $(LDLIBS) -o $@");
    P(".p", "$(LINK.p) $^ $(LOADLIBES) $(LDLIBS) -o $@");
    P(".s", "$(LINK.s) $^ $(LOADLIBES) $(LDLIBS) -o $@");
    P(".S", "$(LINK.S) $^ $(LOADLIBES) $(LDLIBS) -o $@");
    P(".sh", "cat $< >$@ && chmod a+x $@");
  }
  setGlobal("SUFFIXES", joinWords(Suffixes), Origin::Default);
  setGlobal(".LIBPATTERNS", "lib%.so lib%.a", Origin::Default);
}

Make::Make(MakeOptions &O) : Opts(O) {
  Program = sys::path::stem(SelfArgv0).str();
  std::string Command = selfPath();
  bool OtherName = findApplet(Program) != nullptr;
  if (Program.empty() || OtherName)
    Program = "make";
  // The shell knows "make" as this program; a path with spaces would need
  // quotes in every recipe.
  if (OtherName || StringRef(Command).contains(' '))
    Command = "make";
  SmallString<256> P;
  fs::current_path(P);
  Cwd = cleanPath(P);
  ProcessEnv = environment();
  for (const std::string &E : ProcessEnv) {
    size_t Eq = E.find('=', 1);
    if (Eq == std::string::npos || E[0] == '=')
      continue;
    std::string N = E.substr(0, Eq);
#ifdef _WIN32
    if (StringRef(N).equals_insensitive("path"))
      N = "PATH";
#endif
    if (N == "MAKEFLAGS" || N == "GNUMAKEFLAGS" || N == "MAKELEVEL" ||
        N == "SHELL")
      continue;
    Variable &V = Globals[N];
    V.Value = E.substr(Eq + 1);
#ifdef _WIN32
    V.Value = N == "PATH" ? unixPathList(V.Value) : slashPath(V.Value);
#endif
    // '$' in the environment is plain text only for simple variables; GNU
    // make expands these like recursive ones.
    V.Recursive = true;
    V.From = Opts.EnvOverrides ? Origin::EnvOverride : Origin::Environment;
    V.Export = 1; // also with a new value
  }
  unsigned Level = 0;
  for (const std::string &E : ProcessEnv)
    if (StringRef(E).starts_with("MAKELEVEL="))
      StringRef(E).substr(10).getAsInteger(10, Level);
  setGlobal("MAKELEVEL", std::to_string(Level), Origin::Environment);
  if (Level)
    Program += "[" + std::to_string(Level) + "]";
  setGlobal("SHELL", "/bin/sh", Origin::Default);
  setGlobal(".SHELLFLAGS", "-c", Origin::Default);
  setGlobal("CURDIR", Cwd, Origin::File);
  setGlobal("MAKE", "$(MAKE_COMMAND)", Origin::Default, true);
  setGlobal("MAKE_COMMAND", Command, Origin::Default);
  setGlobal("MAKE_VERSION", "4.4.1", Origin::Default);
  setGlobal("MAKE_HOST", LLVM_HOST_TRIPLE, Origin::Default);
  setGlobal(".FEATURES",
            "target-specific order-only second-expansion else-if "
            "shortest-stem undefine oneshell grouped-target extra-prereqs "
            "jobserver jobserver-fifo output-sync archives check-symlink "
            "notintermediate",
            Origin::Default);
  setGlobal(".INCLUDE_DIRS", joinWords(Opts.IncludeDirs), Origin::Default);
  setGlobal("MAKEFILE_LIST", "", Origin::File);
  builtins();
  for (const std::string &A : Opts.Assignments) {
    size_t At;
    StringRef Op = findAssign(A, &At);
    std::string N = StringRef(Expand(StringRef(A).take_front(At))).trim().str();
    std::string V = StringRef(A).substr(At + Op.size()).ltrim(" \t").str();
#ifdef _WIN32
    V = slashPath(V);
#endif
    define(Globals, N, Op, V, Origin::CommandLine);
  }
  setGlobal("MAKECMDGOALS", joinWords(Opts.Goals), Origin::File);
  std::string Given;
  for (const std::string &A : Opts.Assignments) {
    if (!Given.empty())
      Given += ' ';
    for (char C : A) {
      if (C == ' ' || C == '\t' || C == '\\')
        Given += '\\';
      Given += C;
      if (C == '$')
        Given += '$';
    }
  }
  setGlobal("MAKEOVERRIDES", Given, Origin::Environment, /*Recursive=*/true);
}

bool Make::read() {
  ReadOutput = newOutput();
  Output = ReadOutput.get();
  debug('b', "Reading makefiles...");
  if (Opts.Restarts) {
    setGlobal("MAKE_RESTARTS", std::to_string(Opts.Restarts), Origin::File);
    Globals["MAKE_RESTARTS"].Export = 1;
  }
  for (const std::string &E : Opts.Evals)
    eval(E, "", 0);
  NoDefaultGoal = true;
  if (Variable *V = find("MAKEFILES"))
    for (const std::string &F : splitWords(V->Value))
      readFile(F, true);
  NoDefaultGoal = false;
  Strings Files = Opts.Makefiles;
  if (Files.empty())
    for (const char *N : {"GNUmakefile", "makefile", "Makefile"})
      if (fs::exists(joinPath(Cwd, N))) {
        Files.push_back(N);
        break;
      }
  for (const std::string &F : Files) {
    if (F == "-") {
      std::string T;
      char Buf[8192];
      long N;
      while ((N = readFD(0, Buf, sizeof(Buf))) > 0)
        T.append(Buf, N);
      eval(T, "-", 1);
      continue;
    }
    if (!readFile(F, false)) {
      Loc = Location();
      complain(Program + ": " + F + ": No such file or directory\n");
      MissingIncludes.push_back({F, Location()});
    }
  }
  Loc = Location();
  if (Opts.NoRules) // perhaps only since a makefile has said so
    BuiltinSuffixRules.clear();
  addSuffixRules();
  if (!Opts.NoRules) {
    PatternRule P;
    P.Targets = {"(%)"};
    P.Deps = {"%"};
    P.Commands = std::make_shared<Recipe>();
    P.Commands->Lines = {"$(AR) $(ARFLAGS) $@ $<"};
    P.Commands->Numbers = {0};
    P.Commands->Loc.File = "<builtin>";
    if (llvm::none_of(Patterns, [&](const PatternRule &Q) {
          return Q.Targets == P.Targets && Q.Deps == P.Deps;
        }))
      Patterns.push_back(std::move(P));
  }
  // The recipes do not see it.
  if (Opts.Restarts)
    Globals["MAKE_RESTARTS"].Export = 0;
  if (ReadOutput)
    showOutput(*ReadOutput);
  Output = nullptr;
  return true;
}

} // namespace gmake
