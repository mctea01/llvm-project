//===- TextApplets.cpp - Text utilities: sed, grep, expr, ... -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Applets.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/Regex.h"
#include "llvm/Support/raw_ostream.h"
#include <map>
#include <optional>
#include <set>

using namespace llvm;

namespace gmake {

//===----------------------------------------------------------------------===//
// Regular expressions
//===----------------------------------------------------------------------===//

/// Copies a bracket expression to Out and returns the position after it.
static size_t copyBracket(StringRef P, size_t I, std::string &Out) {
  size_t J = I + 1;
  if (J < P.size() && P[J] == '^')
    ++J;
  if (J < P.size() && P[J] == ']')
    ++J;
  while (J < P.size() && P[J] != ']') {
    if (P[J] == '[' && J + 1 < P.size() &&
        StringRef(":.=").contains(P[J + 1])) {
      size_t E = P.find(StringRef(P.data() + J + 1, 1).str() + "]", J + 2);
      J = E == StringRef::npos ? P.size() : E + 2;
    } else {
      ++J;
    }
  }
  if (J >= P.size()) {
    Out += "\\[";
    return I + 1;
  }
  StringRef B = P.slice(I, J + 1);
  for (size_t K = 0; K < B.size(); ++K) {
    // GNU: \n and \t mean the characters here too.
    if (B[K] == '\\' && K + 1 < B.size() &&
        (B[K + 1] == 'n' || B[K + 1] == 't'))
      Out += B[++K] == 'n' ? '\n' : '\t';
    else
      Out += B[K];
  }
  return J + 1;
}

/// Translates a basic (or extended) POSIX expression with the common GNU
/// extensions to the extended syntax of llvm::Regex.
static std::string toERE(StringRef P, bool Extended) {
  std::string R;
  bool Start = true; // where '*' is a character and '^' an anchor
  for (size_t I = 0; I < P.size();) {
    char C = P[I];
    if (C == '[') {
      I = copyBracket(P, I, R);
      Start = false;
      continue;
    }
    if (C == '\\' && I + 1 < P.size()) {
      char D = P[I + 1];
      I += 2;
      switch (D) {
      case 'n':
        R += '\n';
        break;
      case 't':
        R += '\t';
        break;
      case 'w':
        R += "[[:alnum:]_]";
        break;
      case 'W':
        R += "[^[:alnum:]_]";
        break;
      case 's':
        R += "[[:space:]]";
        break;
      case 'S':
        R += "[^[:space:]]";
        break;
      case '<':
        R += "[[:<:]]";
        break;
      case '>':
        R += "[[:>:]]";
        break;
      case '`':
        R += '^';
        break;
      case '\'':
        R += '$';
        break;
      default:
        if (!Extended && StringRef("(){}|+?").contains(D)) {
          R += D;
          Start = D == '(' || D == '|';
          continue;
        }
        if (isAlnum(D) && !isDigit(D))
          R += D;
        else {
          R += '\\';
          R += D;
        }
      }
      Start = false;
      continue;
    }
    ++I;
    if (!Extended) {
      if (C == '*' && Start) {
        R += "\\*";
        Start = false;
        continue;
      }
      if (C == '^' && !Start) {
        R += "\\^";
        continue;
      }
      if (C == '$' && I < P.size() && !P.substr(I).starts_with("\\)") &&
          !P.substr(I).starts_with("\\|")) {
        R += "\\$";
        continue;
      }
      if (StringRef("(){}|+?").contains(C))
        R += '\\';
    }
    R += C;
    Start = C == '^' && Start;
  }
  return R;
}

namespace {
struct Pattern {
  std::shared_ptr<Regex> RE;
  bool Anchored = false;

  bool compile(StringRef P, bool Extended, bool ICase, std::string *Err) {
    std::string E = toERE(P, Extended);
    Anchored = !E.empty() && E[0] == '^' && !StringRef(E).contains('|');
    if (E.empty())
      E = "()";
    RE = std::make_shared<Regex>(E, ICase ? Regex::IgnoreCase : Regex::NoFlags);
    return RE->isValid(*Err);
  }
  bool match(StringRef S, SmallVectorImpl<StringRef> *M = nullptr) const {
    return RE->match(S, M);
  }
};

/// Writes through a buffer; the descriptor belongs to the shell.
struct Writer {
  explicit Writer(FileRef F) : F(std::move(F)) {}
  ~Writer() { flush(); }
  void put(StringRef S) {
    Buf += S;
    if (Buf.size() > 32768)
      flush();
  }
  void flush() {
    if (F && !Buf.empty())
      Ok &= writeFD(F->fd(), Buf);
    Buf.clear();
  }
  FileRef F;
  std::string Buf;
  bool Ok = true;
};
} // namespace

static FileRef fdOf(ShellState &S, int N) {
  auto It = S.FDs.find(N);
  return It == S.FDs.end() ? nullptr : It->second;
}

static SmallVector<StringRef, 0> splitLines(StringRef T,
                                            bool *NoNewline = nullptr) {
  SmallVector<StringRef, 0> L;
  if (NoNewline)
    *NoNewline = !T.empty() && T.back() != '\n';
  if (T.empty())
    return L;
  T.split(L, '\n');
  if (T.back() == '\n')
    L.pop_back();
  return L;
}

/// Reads the operands (or descriptor 0) one after the other.
static int eachFile(ShellState &S, StringRef Name, const Strings &Files,
                    function_ref<void(StringRef, std::string &)> Fn) {
  int RC = 0;
  Strings L = Files;
  if (L.empty())
    L.push_back("-");
  for (const std::string &F : L) {
    std::string T, Err;
    if (!slurp(S, F, T, &Err)) {
      RC = S.fail(Name, F + ": " + Err, 2);
      continue;
    }
    Fn(F, T);
  }
  return RC;
}

//===----------------------------------------------------------------------===//
// echo, printf
//===----------------------------------------------------------------------===//

/// Expands backslash escapes; returns false at \c.
static bool escapes(StringRef S, std::string &Out, bool Octal0) {
  for (size_t I = 0; I < S.size(); ++I) {
    if (S[I] != '\\' || I + 1 >= S.size()) {
      Out += S[I];
      continue;
    }
    char C = S[++I];
    switch (C) {
    case 'a':
      Out += '\a';
      break;
    case 'b':
      Out += '\b';
      break;
    case 'c':
      return false;
    case 'e':
      Out += '\033';
      break;
    case 'f':
      Out += '\f';
      break;
    case 'n':
      Out += '\n';
      break;
    case 'r':
      Out += '\r';
      break;
    case 't':
      Out += '\t';
      break;
    case 'v':
      Out += '\v';
      break;
    case '\\':
      Out += '\\';
      break;
    default:
      if (C >= '0' && C <= '7') {
        size_t Max = Octal0 && C == '0' ? 4 : 3;
        unsigned V = 0;
        size_t N = 0;
        while (N < Max && I < S.size() && S[I] >= '0' && S[I] <= '7') {
          V = V * 8 + (S[I++] - '0');
          ++N;
        }
        --I;
        Out += char(V);
      } else {
        Out += '\\';
        Out += C;
      }
    }
  }
  return true;
}

static int doEcho(ShellState &S, const Strings &Args) {
  // Backslashes stay as they are without -e, as in bash; Windows paths
  // depend on it.
  bool NL = true, Esc = false;
  size_t I = 1;
  for (; I < Args.size(); ++I) {
    StringRef A = Args[I];
    if (A.size() < 2 || A[0] != '-' ||
        A.find_first_not_of("neE", 1) != StringRef::npos)
      break;
    for (char C : A.drop_front()) {
      if (C == 'n')
        NL = false;
      else
        Esc = C == 'e';
    }
  }
  std::string Out;
  for (size_t J = I; J < Args.size(); ++J) {
    if (J > I)
      Out += ' ';
    if (!Esc)
      Out += Args[J];
    else if (!escapes(Args[J], Out, true)) {
      NL = false;
      break;
    }
  }
  if (NL)
    Out += '\n';
  S.out(Out);
  return 0;
}

static int doPrintf(ShellState &S, const Strings &Args) {
  if (Args.size() < 2)
    return S.fail("printf", "usage: printf format [arguments]", 2);
  size_t First = Args[1] == "--" ? 2 : 1;
  if (First >= Args.size())
    return 2;
  StringRef F = Args[First];
  size_t A = First + 1;
  std::string Out;
  int RC = 0;
  bool Stop = false;
  do {
    size_t Start = A;
    for (size_t I = 0; I < F.size() && !Stop;) {
      if (F[I] == '\\') {
        size_t N = 2;
        if (I + 1 < F.size() && F[I + 1] >= '0' && F[I + 1] <= '7')
          while (N < 4 && I + N < F.size() && F[I + N] >= '0' &&
                 F[I + N] <= '7')
            ++N;
        Stop = !escapes(F.substr(I, N), Out, false);
        I += N;
        continue;
      }
      if (F[I] != '%') {
        Out += F[I++];
        continue;
      }
      if (F.substr(I + 1).starts_with("%")) {
        Out += '%';
        I += 2;
        continue;
      }
      std::string Spec = "%";
      ++I;
      auto Next = [&]() -> std::string {
        return A < Args.size() ? Args[A++] : std::string();
      };
      while (I < F.size() && StringRef("-+ #0123456789.*").contains(F[I])) {
        if (F[I] == '*')
          Spec += Next();
        else
          Spec += F[I];
        ++I;
      }
      if (I >= F.size())
        break;
      char C = F[I++];
      std::string V = Next();
      char Buf[512];
      auto Int = [&]() -> long long {
        StringRef T = V;
        if (T.empty())
          return 0;
        if ((T[0] == '\'' || T[0] == '"') && T.size() > 1)
          return (unsigned char)T[1];
        long long N = 0;
        if (T.getAsInteger(0, N))
          RC = S.fail("printf", V + ": expected numeric value");
        return N;
      };
      switch (C) {
      case 'd':
      case 'i':
      case 'u':
      case 'o':
      case 'x':
      case 'X':
        Spec += "ll";
        Spec += C;
        snprintf(Buf, sizeof(Buf), Spec.c_str(), Int());
        Out += Buf;
        break;
      case 'f':
      case 'e':
      case 'g':
      case 'E':
      case 'G': {
        double D = 0;
        StringRef(V).getAsDouble(D);
        Spec += C;
        snprintf(Buf, sizeof(Buf), Spec.c_str(), D);
        Out += Buf;
        break;
      }
      case 'c':
        if (!V.empty())
          Out += V[0];
        break;
      case 'b':
      case 's': {
        if (C == 'b') {
          std::string E;
          Stop = !escapes(V, E, true);
          V = E;
        }
        bool Left = StringRef(Spec).contains('-');
        auto [W, P] = StringRef(Spec).ltrim("%-+ #0").split('.');
        size_t Width = 0, Prec;
        W.getAsInteger(10, Width);
        if (StringRef(Spec).contains('.')) {
          Prec = 0;
          P.getAsInteger(10, Prec);
          V = V.substr(0, Prec);
        }
        std::string Pad(Width > V.size() ? Width - V.size() : 0, ' ');
        Out += Left ? V + Pad : Pad + V;
        break;
      }
      default:
        return S.fail("printf", Spec + C + ": invalid directive");
      }
    }
    if (A == Start)
      break;
  } while (A < Args.size() && !Stop);
  S.out(Out);
  return RC;
}

//===----------------------------------------------------------------------===//
// sed
//===----------------------------------------------------------------------===//

namespace {
struct SedAddr {
  enum { None, Line, Last, RE, Step, Plus } K = None;
  size_t N = 0, M = 0;
  Pattern P;
  bool EmptyRE = false;
};

struct SedCmd {
  SedAddr A1, A2;
  bool Negate = false;
  char C = 0;
  std::string Text; // a i c, labels, file names, the y tables
  std::string To;   // y
  Pattern P;        // s
  bool EmptyRE = false;
  bool Global = false, Print = false;
  size_t Nth = 1;
  size_t Jump = 0; // b, t, and the end of a block
  // The state of a range.
  bool Active = false;
  size_t End = 0;
};

class Sed {
public:
  Sed(ShellState &S, bool Extended) : S(S), Extended(Extended) {}

  bool parse(StringRef T);
  int run(const Strings &Files, bool Quiet, bool InPlace, StringRef Suffix);

private:
  ShellState &S;
  bool Extended;
  std::vector<SedCmd> Cmds;
  std::map<std::string, size_t> Labels;
  std::vector<size_t> Blocks;
  std::map<std::string, FileRef> WFiles;
  const Pattern *LastRE = nullptr;

  bool error(const Twine &M) {
    S.fail("sed", ("-e expression #1: " + M).str());
    return false;
  }
  bool regex(StringRef T, char Delim, size_t &I, Pattern &P, bool &Empty,
             bool ICaseFlag, std::string *Raw);
  bool address(StringRef T, size_t &I, SedAddr &A);
  bool finish();
  FileRef wfile(const std::string &N) {
    FileRef &F = WFiles[N];
    std::string Err;
    if (!F)
      F = S.open(N, OpenMode::Write, &Err);
    return F;
  }
  bool matches(const Pattern &P, bool Empty, StringRef T) {
    const Pattern *Q = Empty ? LastRE : &P;
    if (!Q)
      return false;
    LastRE = Q;
    return Q->match(T);
  }
};
} // namespace

/// Reads up to the delimiter; I is after the opening one.
bool Sed::regex(StringRef T, char Delim, size_t &I, Pattern &P, bool &Empty,
                bool, std::string *Raw) {
  std::string R;
  while (I < T.size() && T[I] != Delim) {
    if (T[I] == '\n' && !Raw)
      return error("unterminated address regex");
    if (T[I] == '[') {
      // The delimiter may stand in a bracket expression.
      size_t J = I + 1;
      if (J < T.size() && T[J] == '^')
        ++J;
      if (J < T.size() && T[J] == ']')
        ++J;
      while (J < T.size() && T[J] != ']' && T[J] != '\n') {
        if (T[J] == '[' && J + 1 < T.size() && T[J + 1] == ':') {
          size_t E = T.find(":]", J + 2);
          if (E != StringRef::npos) {
            J = E + 2;
            continue;
          }
        }
        ++J;
      }
      if (J < T.size() && T[J] == ']') {
        R += T.slice(I, J + 1);
        I = J + 1;
        continue;
      }
    }
    if (T[I] == '\\' && I + 1 < T.size()) {
      if (T[I + 1] == Delim) {
        // "\/" is the character itself; "\|" with '|' as the delimiter too.
        if (StringRef("()[]{}.*+?^$|\\").contains(Delim) &&
            (Extended || StringRef(".*[]^$").contains(Delim)))
          R += '\\';
        R += Delim;
      } else {
        R += T.substr(I, 2);
      }
      I += 2;
      continue;
    }
    R += T[I++];
  }
  if (I >= T.size())
    return error("unterminated regex");
  ++I;
  if (Raw) {
    *Raw = R;
    return true;
  }
  Empty = R.empty();
  bool IC = false;
  while (I < T.size() && (T[I] == 'I' || T[I] == 'M'))
    IC |= T[I++] == 'I';
  std::string Err;
  if (!Empty && !P.compile(R, Extended, IC, &Err))
    return error("char " + Twine(I) + ": " + Err);
  return true;
}

bool Sed::address(StringRef T, size_t &I, SedAddr &A) {
  if (I >= T.size())
    return true;
  auto Num = [&] {
    size_t N = 0;
    while (I < T.size() && isDigit(T[I]))
      N = N * 10 + (T[I++] - '0');
    return N;
  };
  if (isDigit(T[I])) {
    A.K = SedAddr::Line;
    A.N = Num();
    if (I < T.size() && T[I] == '~') {
      ++I;
      A.K = SedAddr::Step;
      A.M = Num();
    }
  } else if (T[I] == '$') {
    A.K = SedAddr::Last;
    ++I;
  } else if (T[I] == '+' && I + 1 < T.size() && isDigit(T[I + 1])) {
    ++I;
    A.K = SedAddr::Plus;
    A.N = Num();
  } else if (T[I] == '/' || T[I] == '\\') {
    char D = '/';
    if (T[I] == '\\')
      D = ++I < T.size() ? T[I] : '/';
    ++I;
    A.K = SedAddr::RE;
    return regex(T, D, I, A.P, A.EmptyRE, true, nullptr);
  }
  return true;
}

bool Sed::parse(StringRef T) {
  size_t I = 0;
  auto Space = [&] {
    while (I < T.size() && (T[I] == ' ' || T[I] == '\t'))
      ++I;
  };
  while (I < T.size()) {
    while (I < T.size() && (isSpace(T[I]) || T[I] == ';'))
      ++I;
    if (I >= T.size())
      break;
    if (T[I] == '#') {
      I = std::min(T.find('\n', I), T.size());
      continue;
    }
    SedCmd C;
    if (!address(T, I, C.A1))
      return false;
    Space();
    if (C.A1.K != SedAddr::None && I < T.size() && T[I] == ',') {
      ++I;
      Space();
      if (!address(T, I, C.A2))
        return false;
      if (C.A2.K == SedAddr::None)
        return error("unexpected `,'");
      Space();
    }
    while (I < T.size() && T[I] == '!') {
      C.Negate = true;
      ++I;
      Space();
    }
    if (I >= T.size())
      return error("missing command");
    C.C = T[I++];
    switch (C.C) {
    case '{':
      Blocks.push_back(Cmds.size());
      break;
    case '}':
      if (Blocks.empty())
        return error("unexpected `}'");
      Cmds[Blocks.back()].Jump = Cmds.size();
      Blocks.pop_back();
      continue;
    case ':': {
      Space();
      size_t E = std::min(T.find_first_of("\n;", I), T.size());
      Labels[T.slice(I, E).trim().str()] = Cmds.size();
      I = E;
      continue;
    }
    case 'b':
    case 't':
    case 'T': {
      Space();
      size_t E = std::min(T.find_first_of("\n;}", I), T.size());
      C.Text = T.slice(I, E).trim().str();
      I = E;
      break;
    }
    case 'a':
    case 'i':
    case 'c': {
      Space();
      if (I < T.size() && T[I] == '\\') {
        ++I;
        size_t Save = I;
        Space();
        if (I < T.size() && T[I] == '\n')
          ++I;
        else
          I = Save;
      }
      while (I < T.size() && T[I] != '\n') {
        if (T[I] == '\\' && I + 1 < T.size())
          ++I;
        C.Text += T[I++];
      }
      C.Text += '\n';
      break;
    }
    case 'r':
    case 'w': {
      Space();
      size_t E = std::min(T.find('\n', I), T.size());
      C.Text = T.slice(I, E).str();
      I = E;
      if (C.C == 'w')
        wfile(C.Text);
      break;
    }
    case 's':
    case 'y': {
      if (I >= T.size())
        return error("unterminated command");
      char D = T[I++];
      std::string RE;
      if (!regex(T, D, I, C.P, C.EmptyRE, false, &RE))
        return false;
      std::string R;
      while (I < T.size() && T[I] != D) {
        if (T[I] == '\\' && I + 1 < T.size()) {
          if (T[I + 1] == D && D != '&' && !isDigit(D)) {
            R += D;
            I += 2;
            continue;
          }
          R += T.substr(I, 2);
          I += 2;
          continue;
        }
        R += T[I++];
      }
      if (I >= T.size())
        return error("unterminated `" + Twine(C.C) + "' command");
      ++I;
      if (C.C == 'y') {
        auto Un = [](StringRef X) {
          std::string O;
          for (size_t K = 0; K < X.size(); ++K) {
            if (X[K] == '\\' && K + 1 < X.size()) {
              ++K;
              O += X[K] == 'n' ? '\n' : X[K] == 't' ? '\t' : X[K];
            } else {
              O += X[K];
            }
          }
          return O;
        };
        C.Text = Un(RE);
        C.To = Un(R);
        if (C.Text.size() != C.To.size())
          return error("strings for `y' command are different lengths");
        break;
      }
      C.Text = R;
      bool IC = false;
      for (; I < T.size() && !isSpace(T[I]) && T[I] != ';' && T[I] != '}';) {
        char F = T[I];
        if (F == 'g')
          C.Global = true;
        else if (F == 'p')
          C.Print = true;
        else if (F == 'I' || F == 'i')
          IC = true;
        else if (isDigit(F)) {
          C.Nth = 0;
          while (I < T.size() && isDigit(T[I]))
            C.Nth = C.Nth * 10 + (T[I++] - '0');
          continue;
        } else if (F == 'w') {
          size_t E = std::min(T.find('\n', I), T.size());
          C.To = T.slice(I + 1, E).trim().str();
          wfile(C.To);
          I = E;
          break;
        } else if (F != 'M' && F != 'm')
          return error("unknown option to `s'");
        ++I;
      }
      C.EmptyRE = RE.empty();
      std::string Err;
      if (!C.EmptyRE && !C.P.compile(RE, Extended, IC, &Err))
        return error(Err);
      break;
    }
    case 'q':
    case 'Q': {
      Space();
      size_t E = I;
      while (E < T.size() && isDigit(T[E]))
        ++E;
      C.Text = T.slice(I, E).str();
      I = E;
      break;
    }
    case '=':
    case 'd':
    case 'D':
    case 'g':
    case 'G':
    case 'h':
    case 'H':
    case 'n':
    case 'N':
    case 'p':
    case 'P':
    case 'x':
      break;
    default:
      return error("unknown command: `" + Twine(C.C) + "'");
    }
    Cmds.push_back(std::move(C));
    if (Cmds.back().C == '{')
      continue;
    Space();
    if (I < T.size() && !isSpace(T[I]) && T[I] != ';' && T[I] != '}' &&
        T[I] != '#')
      return error("extra characters after command");
  }
  return true;
}

bool Sed::finish() {
  if (!Blocks.empty())
    return error("unmatched `{'");
  for (SedCmd &C : Cmds)
    if (C.C == 'b' || C.C == 't' || C.C == 'T') {
      if (C.Text.empty()) {
        C.Jump = Cmds.size();
        continue;
      }
      auto It = Labels.find(C.Text);
      if (It == Labels.end())
        return error("can't find label for jump to `" + C.Text + "'");
      C.Jump = It->second;
    }
  return true;
}

int Sed::run(const Strings &Files, bool Quiet, bool InPlace, StringRef Suffix) {
  if (!finish())
    return 1;
  int RC = 0, Exit = -1;
  Strings L = Files;
  if (L.empty())
    L.push_back("-");
  // Without -i all files are one stream.
  struct Group {
    std::string File;
    std::vector<std::string> Lines;
    bool NoNewline = false;
  };
  std::vector<Group> Groups;
  for (const std::string &F : L) {
    std::string T, Err;
    if (!slurp(S, F, T, &Err)) {
      RC = S.fail("sed", "can't read " + F + ": " + Err, 2);
      continue;
    }
    if (Groups.empty() || InPlace)
      Groups.push_back({F, {}, false});
    Group &G = Groups.back();
    for (StringRef X : splitLines(T, &G.NoNewline))
      G.Lines.push_back(X.str());
  }
  for (Group &G : Groups) {
    std::string Err;
    std::string Tmp = S.path(G.File) + ".sed-tmp";
    FileRef OutF =
        InPlace ? openFile(Tmp, OpenMode::Write, &Err, S.Umask) : fdOf(S, 1);
    if (InPlace && !OutF)
      return S.fail("sed", "couldn't open temporary file: " + Err, 4);
    {
      Writer W(OutF);
      std::string Hold, PS;
      size_t LineNo = 0;
      bool Restart = false;
      std::vector<std::pair<char, std::string>> Append;
      auto Print = [&](StringRef T) {
        W.put(T);
        if (!(LineNo == G.Lines.size() && G.NoNewline))
          W.put("\n");
      };
      auto Flush = [&] {
        for (auto &A : Append) {
          if (A.first == 'a') {
            W.put(A.second);
            continue;
          }
          std::string T, E;
          if (slurp(S, A.second, T, &E))
            W.put(T);
        }
        Append.clear();
      };
      while ((Restart || LineNo < G.Lines.size()) && Exit < 0) {
        if (!Restart)
          PS = G.Lines[LineNo++];
        Restart = false;
        bool Subst = false, Delete = false;
        for (size_t PC = 0; PC < Cmds.size();) {
          SedCmd &C = Cmds[PC];
          auto Hit = [&](SedAddr &A) {
            switch (A.K) {
            case SedAddr::Line:
              return LineNo == A.N;
            case SedAddr::Last:
              return LineNo == G.Lines.size();
            case SedAddr::Step:
              return A.M ? LineNo >= A.N && (LineNo - A.N) % A.M == 0
                         : LineNo == A.N;
            case SedAddr::RE:
              return matches(A.P, A.EmptyRE, PS);
            default:
              return true;
            }
          };
          bool Sel;
          if (C.A1.K == SedAddr::None) {
            Sel = true;
          } else if (C.A2.K == SedAddr::None) {
            Sel = Hit(C.A1);
          } else if (C.Active) {
            Sel = true;
            if (C.A2.K == SedAddr::RE || C.A2.K == SedAddr::Last)
              C.Active = !Hit(C.A2);
            else {
              if (LineNo > C.End)
                Sel = Hit(C.A1);
              C.Active = LineNo < C.End;
            }
          } else {
            Sel = (C.A1.K == SedAddr::Line && C.A1.N == 0) || Hit(C.A1);
            if (Sel) {
              C.End = C.A2.K == SedAddr::Plus ? LineNo + C.A2.N : C.A2.N;
              C.Active = C.A2.K == SedAddr::RE     ? true
                         : C.A2.K == SedAddr::Last ? LineNo < G.Lines.size()
                                                   : LineNo < C.End;
              if (C.A1.K == SedAddr::Line && C.A1.N == 0)
                C.Active = !Hit(C.A2);
            }
          }
          if (Sel == C.Negate) {
            PC = C.C == '{' ? C.Jump : PC + 1;
            continue;
          }
          ++PC;
          switch (C.C) {
          case '=':
            W.put(std::to_string(LineNo) + "\n");
            break;
          case 'a':
            Append.push_back({'a', C.Text});
            break;
          case 'i':
            W.put(C.Text);
            break;
          case 'c':
            if (C.A2.K == SedAddr::None || !C.Active || C.Negate)
              W.put(C.Text);
            Delete = true;
            break;
          case 'b':
            PC = C.Jump;
            break;
          case 't':
            if (Subst)
              PC = C.Jump;
            Subst = false;
            break;
          case 'T':
            if (!Subst)
              PC = C.Jump;
            Subst = false;
            break;
          case 'd':
            Delete = true;
            break;
          case 'D': {
            size_t E = PS.find('\n');
            Delete = true;
            if (E != std::string::npos) {
              PS.erase(0, E + 1);
              Restart = true;
            }
            break;
          }
          case 'g':
            PS = Hold;
            break;
          case 'G':
            PS += "\n" + Hold;
            break;
          case 'h':
            Hold = PS;
            break;
          case 'H':
            Hold += "\n" + PS;
            break;
          case 'x':
            std::swap(PS, Hold);
            break;
          case 'n':
            if (LineNo >= G.Lines.size()) {
              if (!Quiet)
                Print(PS);
              Delete = true;
              Exit = 0;
              break;
            }
            if (!Quiet)
              Print(PS);
            Flush();
            PS = G.Lines[LineNo++];
            break;
          case 'N':
            if (LineNo >= G.Lines.size()) {
              if (!Quiet)
                Print(PS);
              Delete = true;
              Exit = 0;
              break;
            }
            Flush();
            PS += "\n" + G.Lines[LineNo++];
            break;
          case 'p':
            Print(PS);
            break;
          case 'P':
            W.put(StringRef(PS).split('\n').first);
            W.put("\n");
            break;
          case 'q':
          case 'Q':
            Exit = 0;
            StringRef(C.Text).getAsInteger(10, Exit);
            if (C.C == 'Q')
              Delete = true;
            PC = Cmds.size();
            break;
          case 'r':
            Append.push_back({'r', C.Text});
            break;
          case 'w':
            if (FileRef F = wfile(C.Text))
              writeFD(F->fd(), PS + "\n");
            break;
          case 'y':
            for (char &Ch : PS) {
              size_t P = C.Text.find(Ch);
              if (P != std::string::npos)
                Ch = C.To[P];
            }
            break;
          case 's': {
            const Pattern *P = C.EmptyRE ? LastRE : &C.P;
            if (!P)
              break;
            LastRE = P;
            StringRef In = PS;
            std::string Out;
            size_t Pos = 0, Count = 0;
            bool Any = false, PrevMatch = false;
            SmallVector<StringRef, 10> M;
            while (Pos <= In.size() && !(Pos && P->Anchored) &&
                   P->match(In.substr(Pos), &M)) {
              size_t B = M[0].data() - In.data(), N = M[0].size();
              if (N == 0 && PrevMatch && B == Pos) {
                // No empty match right after the previous one.
                if (Pos >= In.size())
                  break;
                Out += In[Pos++];
                PrevMatch = false;
                continue;
              }
              Out += In.slice(Pos, B);
              if (++Count < C.Nth) {
                Out += M[0];
              } else {
                Any = true;
                char Case = 0, One = 0;
                auto Add = [&](StringRef X) {
                  for (char Ch : X) {
                    char Mode = One ? One : Case;
                    One = 0;
                    Out += Mode == 'U' || Mode == 'u'   ? toUpper(Ch)
                           : Mode == 'L' || Mode == 'l' ? toLower(Ch)
                                                        : Ch;
                  }
                };
                StringRef R = C.Text;
                for (size_t K = 0; K < R.size(); ++K) {
                  if (R[K] == '&') {
                    Add(M[0]);
                  } else if (R[K] == '\\' && K + 1 < R.size()) {
                    char D = R[++K];
                    if (isDigit(D)) {
                      if (size_t(D - '0') < M.size())
                        Add(M[D - '0']);
                    } else if (D == 'n') {
                      Out += '\n';
                    } else if (D == 't') {
                      Out += '\t';
                    } else if (StringRef("ULE").contains(D)) {
                      Case = D == 'E' ? 0 : D;
                      One = 0;
                    } else if (D == 'u' || D == 'l') {
                      One = D;
                    } else {
                      Out += D;
                    }
                  } else {
                    Add(R.substr(K, 1));
                  }
                }
              }
              Pos = B + N;
              PrevMatch = true;
              if (N == 0) {
                if (Pos >= In.size()) {
                  ++Pos;
                  break;
                }
                Out += In[Pos++];
                PrevMatch = false;
              }
              if (Any && !C.Global)
                break;
            }
            if (!Any)
              break;
            if (Pos <= In.size())
              Out += In.substr(Pos);
            PS = std::move(Out);
            Subst = true;
            if (C.Print)
              Print(PS);
            if (!C.To.empty())
              if (FileRef F = wfile(C.To))
                writeFD(F->fd(), PS + "\n");
            break;
          }
          }
          if (Delete)
            break;
        }
        if (!Quiet && !Delete)
          Print(PS);
        Flush();
      }
    }
    if (InPlace) {
      OutF.reset();
      std::string P = S.path(G.File);
      if (auto Perm = sys::fs::getPermissions(P))
        sys::fs::setPermissions(Tmp, *Perm);
      if (!Suffix.empty())
        sys::fs::rename(P, P + Suffix);
      if (std::error_code EC = sys::fs::rename(Tmp, P))
        return S.fail("sed", "cannot rename " + Tmp + ": " + EC.message(), 4);
    }
    if (Exit > 0)
      return Exit;
  }
  return RC;
}

static int doSed(ShellState &S, const Strings &Args) {
  // -i takes its suffix only when attached.
  Strings A;
  bool InPlace = false;
  std::string Suffix;
  for (const std::string &X : Args) {
    if (StringRef(X).starts_with("-i")) {
      InPlace = true;
      Suffix = X.substr(2);
      continue;
    }
    if (StringRef(X).starts_with("--in-place")) {
      InPlace = true;
      Suffix = StringRef(X).split('=').second.str();
      continue;
    }
    A.push_back(X);
  }
  Options O;
  if (!O.parse(S, A, "nErse:f:u",
               {{"quiet", 'n'},
                {"silent", 'n'},
                {"expression", 'e'},
                {"file", 'f'},
                {"regexp-extended", 'E'},
                {"posix", 'u'}}))
    return 1;
  std::string Script;
  bool Have = false;
  for (const auto &F : O.Found) {
    if (F.first == 'e') {
      Script += F.second + "\n";
      Have = true;
    } else if (F.first == 'f') {
      std::string Err;
      if (!slurp(S, F.second, Script, &Err))
        return S.fail("sed", "couldn't open file " + F.second + ": " + Err);
      Script += "\n";
      Have = true;
    }
  }
  if (!Have) {
    if (O.Rest.empty())
      return S.fail("sed", "no script specified");
    Script = O.Rest[0];
    O.Rest.erase(O.Rest.begin());
  }
  Sed X(S, O.has('E') || O.has('r'));
  if (!X.parse(Script))
    return 1;
  return X.run(O.Rest, O.has('n'), InPlace, Suffix);
}

//===----------------------------------------------------------------------===//
// grep
//===----------------------------------------------------------------------===//

static int doGrep(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "EFGivnclLqshHwxoarRe:f:m:",
               {{"extended-regexp", 'E'},
                {"fixed-strings", 'F'},
                {"ignore-case", 'i'},
                {"invert-match", 'v'},
                {"line-number", 'n'},
                {"count", 'c'},
                {"files-with-matches", 'l'},
                {"quiet", 'q'},
                {"silent", 'q'},
                {"no-messages", 's'},
                {"word-regexp", 'w'},
                {"line-regexp", 'x'},
                {"only-matching", 'o'},
                {"recursive", 'r'}}))
    return 2;
  bool Fixed = O.has('F') || O.Name == "fgrep";
  bool Ext = O.has('E') || O.Name == "egrep";
  Strings Pats;
  auto AddPats = [&](StringRef T) {
    SmallVector<StringRef, 4> L;
    T.split(L, '\n');
    for (StringRef X : L)
      Pats.push_back(X.str());
  };
  for (const auto &F : O.Found) {
    if (F.first == 'e')
      AddPats(F.second);
    else if (F.first == 'f') {
      std::string T, Err;
      if (!slurp(S, F.second, T, &Err))
        return S.fail("grep", F.second + ": " + Err, 2);
      for (StringRef X : splitLines(T))
        Pats.push_back(X.str());
    }
  }
  if (!O.has('e') && !O.has('f')) {
    if (O.Rest.empty())
      return S.fail("grep", "usage: grep [options] pattern [file...]", 2);
    AddPats(O.Rest[0]);
    O.Rest.erase(O.Rest.begin());
  }
  std::vector<Pattern> Ps;
  for (std::string &P : Pats) {
    std::string Err;
    std::string E = Fixed ? Regex::escape(P) : toERE(P, Ext);
    if (O.has('w') && !E.empty())
      E = "[[:<:]](" + E + ")[[:>:]]";
    if (O.has('x'))
      E = "^(" + (E.empty() ? "()" : E) + ")$";
    Pattern Q;
    if (E.empty())
      E = "()";
    Q.RE = std::make_shared<Regex>(E, O.has('i') ? Regex::IgnoreCase
                                                 : Regex::NoFlags);
    if (!Q.RE->isValid(Err))
      return S.fail("grep", Err, 2);
    Ps.push_back(Q);
  }
  if (O.has('r') || O.has('R')) {
    ShellState Sub = S;
    FileRef R, W;
    makePipe(R, W);
    Strings Found;
    std::function<void(const std::string &)> Walk = [&](const std::string &D) {
      if (!sys::fs::is_directory(S.path(D))) {
        Found.push_back(D);
        return;
      }
      std::error_code EC;
      Strings Kids;
      for (sys::fs::directory_iterator I(S.path(D), EC), E; I != E && !EC;
           I.increment(EC))
        Kids.push_back(StringRef(I->path()).rsplit('/').second.str());
      llvm::sort(Kids);
      for (const std::string &K : Kids)
        Walk(joinPath(D, K));
    };
    if (O.Rest.empty())
      O.Rest.push_back(".");
    for (const std::string &F : O.Rest)
      Walk(F);
    O.Rest = Found;
  }
  bool Names = (O.Rest.size() > 1 || O.has('H') || O.has('r')) && !O.has('h');
  bool AnyMatch = false;
  size_t Max = ~size_t(0);
  if (O.has('m'))
    O.value('m').getAsInteger(10, Max);
  int RC = 0;
  Strings L = O.Rest;
  if (L.empty())
    L.push_back("-");
  Writer W(fdOf(S, 1));
  for (const std::string &F : L) {
    std::string T, Err;
    if (!slurp(S, F, T, &Err)) {
      if (!O.has('s'))
        S.fail("grep", F + ": " + Err);
      RC = 2;
      continue;
    }
    size_t N = 0, Count = 0;
    std::string Prefix = Names ? (F == "-" ? "(standard input)" : F) + ":" : "";
    for (StringRef X : splitLines(T)) {
      ++N;
      if (Count >= Max)
        break;
      bool M = llvm::any_of(Ps, [&](Pattern &P) { return P.match(X); });
      if (M == O.has('v'))
        continue;
      ++Count;
      AnyMatch = true;
      if (O.has('q'))
        return 0;
      if (O.has('l') || O.has('L'))
        break;
      if (O.has('c'))
        continue;
      std::string Num = O.has('n') ? std::to_string(N) + ":" : "";
      if (O.has('o') && !O.has('v')) {
        SmallVector<StringRef, 4> G;
        StringRef Rest = X;
        for (;;) {
          StringRef Best;
          for (Pattern &P : Ps)
            if (P.match(Rest, &G) && !G[0].empty() &&
                (Best.empty() || G[0].data() < Best.data()))
              Best = G[0];
          if (Best.empty())
            break;
          W.put(Prefix + Num + Best.str() + "\n");
          Rest = Rest.substr(Best.end() - Rest.begin());
        }
        continue;
      }
      W.put(Prefix + Num);
      W.put(X);
      W.put("\n");
    }
    if (O.has('l') ? Count > 0 : O.has('L') && !Count)
      W.put(F + "\n");
    else if (O.has('c'))
      W.put(Prefix + std::to_string(Count) + "\n");
  }
  return RC ? RC : !AnyMatch;
}

//===----------------------------------------------------------------------===//
// expr
//===----------------------------------------------------------------------===//

namespace {
struct Expr {
  ShellState &S;
  const Strings &A;
  size_t I = 1;
  bool Bad = false;

  static bool isInt(StringRef V, long long &N) {
    return !V.empty() && !V.getAsInteger(10, N);
  }
  std::string toNum(const std::string &V, long long &N) {
    if (!isInt(V, N)) {
      if (!Bad)
        S.fail("expr", "non-integer argument", 2);
      Bad = true;
      N = 0;
    }
    return V;
  }
  static bool isNull(StringRef V) { return V.empty() || V == "0"; }
  bool at(StringRef O) { return I < A.size() && A[I] == O; }

  std::string orExpr() {
    std::string L = andExpr();
    while (at("|")) {
      ++I;
      std::string R = andExpr();
      L = !isNull(L) ? L : !isNull(R) ? R : "0";
    }
    return L;
  }
  std::string andExpr() {
    std::string L = compare();
    while (at("&")) {
      ++I;
      std::string R = compare();
      L = !isNull(L) && !isNull(R) ? L : "0";
    }
    return L;
  }
  std::string compare() {
    std::string L = sum();
    while (at("=") || at("==") || at("!=") || at("<") || at("<=") || at(">") ||
           at(">=")) {
      std::string O = A[I++], R = sum();
      long long X, Y;
      int C = isInt(L, X) && isInt(R, Y) ? (X < Y ? -1 : X > Y)
                                         : StringRef(L).compare(R);
      bool V = O == "=" || O == "==" ? C == 0
               : O == "!="           ? C != 0
               : O == "<"            ? C < 0
               : O == "<="           ? C <= 0
               : O == ">"            ? C > 0
                                     : C >= 0;
      L = V ? "1" : "0";
    }
    return L;
  }
  std::string sum() {
    std::string L = product();
    while (at("+") || at("-")) {
      bool Plus = A[I++] == "+";
      std::string R = product();
      long long X, Y;
      toNum(L, X);
      toNum(R, Y);
      L = std::to_string(Plus ? X + Y : X - Y);
    }
    return L;
  }
  std::string product() {
    std::string L = matchExpr();
    while (at("*") || at("/") || at("%")) {
      char O = A[I++][0];
      std::string R = matchExpr();
      long long X, Y;
      toNum(L, X);
      toNum(R, Y);
      if (O != '*' && Y == 0) {
        if (!Bad)
          S.fail("expr", "division by zero", 2);
        Bad = true;
        return "0";
      }
      L = std::to_string(O == '*' ? X * Y : O == '/' ? X / Y : X % Y);
    }
    return L;
  }
  std::string match(const std::string &V, const std::string &P) {
    Pattern Q;
    std::string Err;
    bool Group = StringRef(P).contains("\\(");
    if (!Q.compile("^" + P, false, false, &Err)) {
      S.fail("expr", Err, 2);
      Bad = true;
      return "";
    }
    // "^\(a\|b\)" keeps its anchor for every branch only inside a group,
    // which toERE() leaves to the caller; a match elsewhere is no match.
    SmallVector<StringRef, 4> M;
    if (!Q.match(V, &M) || M[0].data() != StringRef(V).data())
      return Group ? "" : "0";
    if (Group)
      return M.size() > 1 ? M[1].str() : "";
    return std::to_string(M[0].size());
  }
  std::string matchExpr() {
    std::string L = primary();
    while (at(":")) {
      ++I;
      L = match(L, primary());
    }
    return L;
  }
  std::string primary() {
    if (I >= A.size()) {
      if (!Bad)
        S.fail("expr", "syntax error", 2);
      Bad = true;
      return "";
    }
    std::string W = A[I++];
    if (W == "(") {
      std::string V = orExpr();
      if (at(")"))
        ++I;
      else
        Bad = true;
      return V;
    }
    size_t Left = A.size() - I;
    if (W == "length" && Left >= 1)
      return std::to_string(primary().size());
    if (W == "match" && Left >= 2) {
      std::string V = primary();
      return match(V, primary());
    }
    if (W == "substr" && Left >= 3) {
      std::string V = primary();
      long long P, N;
      toNum(primary(), P);
      toNum(primary(), N);
      if (P < 1 || N < 1 || size_t(P) > V.size())
        return "";
      return V.substr(P - 1, N);
    }
    if (W == "index" && Left >= 2) {
      std::string V = primary();
      size_t P = V.find_first_of(primary());
      return P == std::string::npos ? "0" : std::to_string(P + 1);
    }
    return W;
  }
};
} // namespace

static int doExpr(ShellState &S, const Strings &Args) {
  Expr E{S, Args};
  if (Args.size() > 1 && Args[1] == "--")
    E.I = 2;
  std::string V = E.orExpr();
  if (!E.Bad && E.I != Args.size())
    return S.fail("expr",
                  "syntax error: unexpected argument '" + Args[E.I] + "'", 2);
  if (E.Bad)
    return 2;
  S.out(V + "\n");
  return Expr::isNull(V);
}

//===----------------------------------------------------------------------===//
// sort, uniq, tr, head, tail, wc, cut, cmp, seq
//===----------------------------------------------------------------------===//

static int doSort(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "unrfbdiMho:k:t:cszT:S:", {{"unique", 'u'}}))
    return 2;
  std::string All;
  Strings Store;
  int RC = eachFile(S, "sort", O.Rest, [&](StringRef, std::string &T) {
    for (StringRef X : splitLines(T))
      Store.push_back(X.str());
  });
  struct Key {
    size_t F1 = 1, C1 = 1, F2 = 0, C2 = 0;
    std::string Flags;
  };
  std::vector<Key> Keys;
  for (const auto &F : O.Found)
    if (F.first == 'k') {
      Key K;
      auto Part = [&](StringRef P, size_t &Fd, size_t &Ch) {
        P.consumeInteger(10, Fd);
        if (P.consume_front("."))
          P.consumeInteger(10, Ch);
        K.Flags += P.str();
      };
      auto [A, B] = StringRef(F.second).split(',');
      Part(A, K.F1, K.C1);
      if (!B.empty())
        Part(B, K.F2, K.C2);
      Keys.push_back(K);
    }
  char Sep = O.has('t') && !O.value('t').empty() ? O.value('t')[0] : 0;
  auto FieldStart = [&](StringRef L, size_t F) {
    size_t P = 0;
    for (size_t I = 1; I < F && P < L.size(); ++I) {
      if (Sep) {
        P = std::min(L.find(Sep, P), L.size());
        if (P < L.size())
          ++P;
      } else {
        while (P < L.size() && isSpace(L[P]))
          ++P;
        while (P < L.size() && !isSpace(L[P]))
          ++P;
      }
    }
    return P;
  };
  auto Extract = [&](StringRef L, const Key &K) {
    size_t B = FieldStart(L, K.F1);
    if (!Sep && (StringRef(K.Flags).contains('b') || O.has('b') ||
                 StringRef(K.Flags).contains('n') || O.has('n')))
      while (B < L.size() && isSpace(L[B]))
        ++B;
    B = std::min(B + K.C1 - 1, L.size());
    size_t E = L.size();
    if (K.F2) {
      if (K.C2) {
        E = std::min(FieldStart(L, K.F2) + K.C2, L.size());
      } else {
        E = FieldStart(L, K.F2 + 1);
        if (Sep && E > 0 && E <= L.size() && L[E - 1] == Sep)
          --E;
      }
    }
    return L.slice(B, std::max(B, E));
  };
  auto Cmp = [&](StringRef A, StringRef B, StringRef Flags) {
    bool Num = Flags.contains('n') || O.has('n');
    bool Fold = Flags.contains('f') || O.has('f');
    int C;
    if (Num) {
      double X = 0, Y = 0;
      auto P = [](StringRef V, double &D) {
        V = V.ltrim();
        size_t E = V.find_first_not_of("0123456789.", V.starts_with("-"));
        V.take_front(E).getAsDouble(D);
      };
      P(A, X);
      P(B, Y);
      C = X < Y ? -1 : X > Y;
    } else {
      C = Fold ? A.compare_insensitive(B) : A.compare(B);
    }
    bool Rev = Flags.contains('r') || (O.has('r') && Flags.empty());
    return Rev ? -C : C;
  };
  auto Full = [&](const std::string &A, const std::string &B) {
    if (Keys.empty())
      return Cmp(A, B, "");
    for (const Key &K : Keys)
      if (int C = Cmp(Extract(A, K), Extract(B, K), K.Flags))
        return C;
    return 0;
  };
  std::stable_sort(Store.begin(), Store.end(),
                   [&](const std::string &A, const std::string &B) {
                     if (int C = Full(A, B))
                       return C < 0;
                     if (O.has('u') || O.has('s'))
                       return false;
                     int C = StringRef(A).compare(B);
                     return O.has('r') ? C > 0 : C < 0;
                   });
  if (O.has('u'))
    Store.erase(std::unique(Store.begin(), Store.end(),
                            [&](const std::string &A, const std::string &B) {
                              return Full(A, B) == 0;
                            }),
                Store.end());
  std::string Err;
  Writer W(O.has('o')
               ? openFile(S.path(O.value('o')), OpenMode::Write, &Err, S.Umask)
               : fdOf(S, 1));
  if (!W.F)
    return S.fail("sort", "open failed: " + O.value('o').str() + ": " + Err, 2);
  for (const std::string &L : Store) {
    W.put(L);
    W.put("\n");
  }
  return RC;
}

static int doUniq(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "cdui"))
    return 1;
  std::string T, Err;
  if (!slurp(S, O.Rest.empty() ? "-" : O.Rest[0], T, &Err))
    return S.fail("uniq", O.Rest[0] + ": " + Err);
  Writer W(O.Rest.size() > 1
               ? openFile(S.path(O.Rest[1]), OpenMode::Write, &Err, S.Umask)
               : fdOf(S, 1));
  auto L = splitLines(T);
  for (size_t I = 0; I < L.size();) {
    size_t J = I + 1;
    while (J < L.size() &&
           (O.has('i') ? L[J].equals_insensitive(L[I]) : L[J] == L[I]))
      ++J;
    size_t N = J - I;
    if (!(O.has('d') && N < 2) && !(O.has('u') && N > 1)) {
      if (O.has('c')) {
        std::string C = std::to_string(N);
        W.put(std::string(C.size() < 7 ? 7 - C.size() : 0, ' ') + C + " ");
      }
      W.put(L[I]);
      W.put("\n");
    }
    I = J;
  }
  return 0;
}

static std::string trSet(StringRef S) {
  std::string E;
  escapes(S, E, false);
  std::string R;
  for (size_t I = 0; I < E.size(); ++I) {
    StringRef T = StringRef(E).substr(I);
    if (T.starts_with("[:")) {
      size_t J = T.find(":]");
      if (J != StringRef::npos) {
        StringRef C = T.slice(2, J);
        for (int K = 0; K < 256; ++K) {
          char Ch = char(K);
          if (StringSwitch<bool>(C)
                  .Case("alpha", isAlpha(Ch))
                  .Case("digit", isDigit(Ch))
                  .Case("alnum", isAlnum(Ch))
                  .Case("space", isSpace(Ch))
                  .Case("blank", Ch == ' ' || Ch == '\t')
                  .Case("upper", Ch >= 'A' && Ch <= 'Z')
                  .Case("lower", Ch >= 'a' && Ch <= 'z')
                  .Case("punct", K < 128 && isPunct(Ch))
                  .Default(false))
            R += Ch;
        }
        I += J + 1;
        continue;
      }
    }
    if (I + 2 < E.size() && E[I + 1] == '-') {
      for (int K = (unsigned char)E[I]; K <= (unsigned char)E[I + 2]; ++K)
        R += char(K);
      I += 2;
      continue;
    }
    R += E[I];
  }
  return R;
}

static int doTr(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "cCds", {}, false))
    return 1;
  if (O.Rest.empty())
    return S.fail("tr", "missing operand");
  std::string A = trSet(O.Rest[0]);
  if (O.has('c') || O.has('C')) {
    std::string N;
    for (int I = 0; I < 256; ++I)
      if (A.find(char(I)) == std::string::npos)
        N += char(I);
    A = N;
  }
  std::string B = O.Rest.size() > 1 ? trSet(O.Rest[1]) : "";
  std::string T, Err, Out;
  slurp(S, "-", T, &Err);
  bool Del = O.has('d');
  int Map[256];
  for (int I = 0; I < 256; ++I)
    Map[I] = I;
  if (!Del && !B.empty())
    for (size_t I = 0; I < A.size(); ++I)
      Map[(unsigned char)A[I]] =
          (unsigned char)(I < B.size() ? B[I] : B.back());
  StringRef Squeeze = O.has('s') ? StringRef(B.empty() ? A : B) : StringRef();
  std::string SqueezeSet = Squeeze.str();
  for (char C : T) {
    if (Del && A.find(C) != std::string::npos)
      continue;
    char D = char(Map[(unsigned char)C]);
    if (O.has('s') && !Out.empty() && Out.back() == D &&
        SqueezeSet.find(D) != std::string::npos)
      continue;
    Out += D;
  }
  S.out(Out);
  return 0;
}

static int doHeadTail(ShellState &S, const Strings &Args) {
  bool Tail = Args[0] == "tail";
  Strings A = Args;
  // head -5
  if (A.size() > 1 && A[1].size() > 1 && A[1][0] == '-' && isDigit(A[1][1]))
    A[1] = "-n" + A[1].substr(1);
  if (Tail && A.size() > 1 && A[1].size() > 1 && A[1][0] == '+' &&
      isDigit(A[1][1]))
    A[1] = "-n" + A[1];
  Options O;
  if (!O.parse(S, A, "n:c:qvf", {{"lines", 'n'}, {"bytes", 'c'}}))
    return 1;
  bool Bytes = O.has('c');
  StringRef V = Bytes ? O.value('c') : O.has('n') ? O.value('n') : "10";
  bool Plus = V.consume_front("+"), Minus = V.consume_front("-");
  size_t N = 10;
  if (V.getAsInteger(10, N))
    return S.fail(Args[0], "invalid number: '" + V.str() + "'");
  bool Names = O.Rest.size() > 1 && !O.has('q'), First = true;
  return eachFile(S, Args[0], O.Rest, [&](StringRef F, std::string &T) {
    if (Names)
      S.out((First ? "" : "\n") + ("==> " + F + " <==\n").str());
    First = false;
    if (Bytes) {
      StringRef R = T;
      if (!Tail)
        S.out(Minus ? R.drop_back(std::min(N, R.size())) : R.take_front(N));
      else
        S.out(Plus ? R.substr(N ? N - 1 : 0) : R.take_back(N));
      return;
    }
    size_t Lines =
        StringRef(T).count('\n') + (!T.empty() && T.back() != '\n' ? 1 : 0);
    size_t From = 0, To = Lines;
    if (!Tail)
      To = Minus ? (Lines > N ? Lines - N : 0) : std::min(N, Lines);
    else
      From = Plus ? (N ? N - 1 : 0) : (Lines > N ? Lines - N : 0);
    size_t P = 0, L = 0, B = 0, E = T.size();
    if (From >= Lines)
      B = T.size();
    for (; P < T.size() && L < To; ++L) {
      if (L == From)
        B = P;
      size_t Q = T.find('\n', P);
      P = Q == std::string::npos ? T.size() : Q + 1;
    }
    E = P;
    if (B < E)
      S.out(StringRef(T).slice(B, E));
  });
}

static int doWc(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "lwcm"))
    return 1;
  bool All = O.Found.empty();
  size_t Total[3] = {};
  auto Show = [&](size_t L, size_t W, size_t C, StringRef Name) {
    Strings P;
    if (All || O.has('l'))
      P.push_back(std::to_string(L));
    if (All || O.has('w'))
      P.push_back(std::to_string(W));
    if (All || O.has('c') || O.has('m'))
      P.push_back(std::to_string(C));
    std::string Line;
    for (std::string &X : P)
      Line +=
          (Line.empty() ? "" : " ") +
          std::string(P.size() > 1 && X.size() < 7 ? 7 - X.size() : 0, ' ') + X;
    if (Name != "-")
      Line += " " + Name.str();
    S.out(Line + "\n");
  };
  int RC = eachFile(S, "wc", O.Rest, [&](StringRef F, std::string &T) {
    size_t L = StringRef(T).count('\n'), W = 0;
    bool In = false;
    for (char C : T) {
      if (isSpace(C))
        In = false;
      else if (!In) {
        In = true;
        ++W;
      }
    }
    Total[0] += L;
    Total[1] += W;
    Total[2] += T.size();
    Show(L, W, T.size(), F);
  });
  if (O.Rest.size() > 1)
    Show(Total[0], Total[1], Total[2], "total");
  return RC;
}

static int doCut(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "d:f:c:b:s"))
    return 1;
  bool Fields = O.has('f');
  StringRef L = Fields       ? O.value('f')
                : O.has('c') ? O.value('c')
                             : O.value('b');
  std::vector<std::pair<size_t, size_t>> Ranges;
  SmallVector<StringRef, 4> Parts;
  L.split(Parts, ',');
  for (StringRef P : Parts) {
    size_t A = 1, B = ~size_t(0);
    if (P.contains('-')) {
      auto [X, Y] = P.split('-');
      X.getAsInteger(10, A);
      Y.getAsInteger(10, B);
    } else {
      P.getAsInteger(10, A);
      B = A;
    }
    Ranges.push_back({A, B});
  }
  auto In = [&](size_t N) {
    return llvm::any_of(Ranges,
                        [&](auto &R) { return N >= R.first && N <= R.second; });
  };
  char D = O.has('d') && !O.value('d').empty() ? O.value('d')[0] : '\t';
  Writer W(fdOf(S, 1));
  return eachFile(S, "cut", O.Rest, [&](StringRef, std::string &T) {
    for (StringRef X : splitLines(T)) {
      std::string Out;
      if (Fields) {
        if (!X.contains(D)) {
          if (O.has('s'))
            continue;
          Out = X.str();
        } else {
          SmallVector<StringRef, 16> F;
          X.split(F, D);
          bool First = true;
          for (size_t I = 0; I < F.size(); ++I)
            if (In(I + 1)) {
              if (!First)
                Out += D;
              First = false;
              Out += F[I];
            }
        }
      } else {
        for (size_t I = 0; I < X.size(); ++I)
          if (In(I + 1))
            Out += X[I];
      }
      W.put(Out);
      W.put("\n");
    }
  });
}

static int doCmp(ShellState &S, const Strings &Args) {
  Options O;
  bool Diff = Args[0] == "diff";
  if (!O.parse(S, Args, "slqubwBcraN", {{"brief", 'q'}, {"silent", 's'}}))
    return 2;
  if (O.Rest.size() < 2)
    return S.fail(Args[0], "missing operand", 2);
  std::string A, B, Err;
  for (int I = 0; I < 2; ++I)
    if (!slurp(S, O.Rest[I], I ? B : A, &Err))
      return S.fail(Args[0], O.Rest[I] + ": " + Err, 2);
  if (A == B)
    return 0;
  if (O.has('s'))
    return 1;
  if (Diff) {
    // Only whether the files differ; a full listing needs a real diff.
    S.out("Files " + O.Rest[0] + " and " + O.Rest[1] + " differ\n");
    return 1;
  }
  size_t P = std::mismatch(A.begin(), A.begin() + std::min(A.size(), B.size()),
                           B.begin())
                 .first -
             A.begin();
  if (P == std::min(A.size(), B.size()))
    S.err("cmp: EOF on " + O.Rest[A.size() < B.size() ? 0 : 1] + "\n");
  else
    S.out(O.Rest[0] + " " + O.Rest[1] + " differ: char " +
          std::to_string(P + 1) + ", line " +
          std::to_string(StringRef(A).take_front(P).count('\n') + 1) + "\n");
  return 1;
}

static int doSeq(ShellState &S, const Strings &Args) {
  long long V[3] = {1, 1, 1};
  size_t N = Args.size() - 1;
  if (N < 1 || N > 3)
    return S.fail("seq", "missing operand");
  long long X[3];
  for (size_t I = 0; I < N; ++I)
    if (StringRef(Args[I + 1]).getAsInteger(10, X[I]))
      return S.fail("seq", "invalid argument '" + Args[I + 1] + "'");
  V[0] = N > 1 ? X[0] : 1;
  V[1] = N > 2 ? X[1] : 1;
  V[2] = X[N - 1];
  if (!V[1])
    return S.fail("seq", "invalid zero increment");
  Writer W(fdOf(S, 1));
  for (long long I = V[0]; V[1] > 0 ? I <= V[2] : I >= V[2]; I += V[1])
    W.put(std::to_string(I) + "\n");
  return 0;
}

void registerTextApplets(StringMap<Applet> &M) {
  M["echo"] = doEcho;
  M["printf"] = doPrintf;
  M["awk"] = doAwk;
  M["sed"] = doSed;
  M["grep"] = M["egrep"] = M["fgrep"] = doGrep;
  M["expr"] = doExpr;
  M["sort"] = doSort;
  M["uniq"] = doUniq;
  M["tr"] = doTr;
  M["head"] = M["tail"] = doHeadTail;
  M["wc"] = doWc;
  M["cut"] = doCut;
  M["cmp"] = M["diff"] = doCmp;
  M["seq"] = doSeq;
}

} // namespace gmake
