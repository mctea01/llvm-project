//===- TextApplets.cpp - Text utilities -----------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Applets.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/FileSystem.h"
#include <array>
#include <cmath>
#include <map>
#include <queue>
#include <set>

using namespace llvm;

namespace gmake {

static std::string pad(StringRef T, size_t Width) {
  return std::string(T.size() < Width ? Width - T.size() : 0, ' ') + T.str();
}

//===----------------------------------------------------------------------===//
// echo, printf
//===----------------------------------------------------------------------===//

bool expandEscapes(StringRef S, std::string &Out, bool Octal0) {
  for (size_t I = 0; I < S.size(); ++I) {
    if (S[I] != '\\' || I + 1 >= S.size()) {
      Out += S[I];
      continue;
    }
    char C = S[++I];
    size_t W = StringRef("abefnrtv\\").find(C);
    if (W != StringRef::npos) {
      Out += "\a\b\033\f\n\r\t\v\\"[W];
    } else if (C == 'c') {
      return false;
    } else if (C >= '0' && C <= '7') {
      size_t Max = Octal0 && C == '0' ? 4 : 3;
      unsigned V = 0;
      size_t N = 0;
      for (; N < Max && I < S.size() && S[I] >= '0' && S[I] <= '7'; ++N)
        V = V * 8 + (S[I++] - '0');
      --I;
      Out += static_cast<char>(V);
    } else if ((C == 'x' || C == 'u' || C == 'U') && I + 1 < S.size() &&
               isHexDigit(S[I + 1])) {
      size_t Max = C == 'x' ? 2 : C == 'u' ? 4 : 8;
      unsigned V = 0;
      for (size_t N = 0; N < Max && I + 1 < S.size() && isHexDigit(S[I + 1]);
           ++N)
        V = V * 16 + hexDigitValue(S[++I]);
      if (C == 'x')
        Out += static_cast<char>(V);
      else
        encodeChar(V, Out);
    } else {
      Out += '\\';
      Out += C;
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
    else if (!expandEscapes(Args[J], Out, true)) {
      NL = false;
      break;
    }
  }
  if (NL)
    Out += '\n';
  S.out(Out);
  return 0;
}

/// Before the character whose code is the number.
static bool isQuote(char C) { return C == '\'' || C == '"'; }

/// The number that S starts with, as strtoll() reads it, or the code of a
/// character after a quote.  Bits beyond a signed number are kept.
static unsigned long long printfInt(ShellState &S, const std::string &V,
                                    int &RC) {
  if (V.empty())
    return 0;
  if (isQuote(V[0])) {
    size_t I = 1;
    return V.size() > 1 ? decodeChar(V, I) : 0;
  }
  char *End;
  errno = 0;
  unsigned long long N = std::strtoll(V.c_str(), &End, 0);
  if (errno == ERANGE && !StringRef(V).ltrim().starts_with("-")) {
    errno = 0;
    N = std::strtoull(V.c_str(), &End, 0);
  }
  if (errno == ERANGE)
    RC = S.fail("printf", V + ": number too large");
  else if (*End || End == V.c_str())
    RC = S.fail("printf", V + ": expected a numeric value");
  return N;
}

static int doPrintf(ShellState &S, const Strings &Args) {
  size_t First = Args.size() > 1 && Args[1] == "--" ? 2 : 1;
  if (First >= Args.size())
    return S.fail("printf", "usage: printf format [arguments]", 2);
  StringRef F = Args[First];
  if (First == 1 && F.size() > 1 && F[0] == '-' && isAlpha(F[1]))
    return S.fail("printf", "unsupported option '" + F.str() + "'", 2);
  size_t A = First + 1;
  std::string Out;
  int RC = 0;
  bool Stop = false;
  auto Next = [&]() -> std::string {
    return A < Args.size() ? Args[A++] : std::string();
  };
  do {
    size_t Start = A;
    for (size_t I = 0; I < F.size() && !Stop;) {
      if (F[I] == '\\') {
        size_t N = 2;
        if (F.substr(I + 1).starts_with("\"") ||
            F.substr(I + 1).starts_with("'") ||
            F.substr(I + 1).starts_with("?")) {
          Out += F[I + 1];
          I += 2;
          continue;
        }
        auto Digits = [&](size_t Max, bool Hex) {
          while (
              N < Max && I + N < F.size() &&
              (Hex ? isHexDigit(F[I + N]) : F[I + N] >= '0' && F[I + N] <= '7'))
            ++N;
        };
        char C = I + 1 < F.size() ? F[I + 1] : 0;
        if (C >= '0' && C <= '7')
          Digits(4, false);
        else if (C == 'x' || C == 'u' || C == 'U')
          Digits(C == 'x' ? 4 : C == 'u' ? 6 : 10, true);
        Stop = !expandEscapes(F.substr(I, N), Out, false);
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
      std::string Flags;
      ++I;
      while (I < F.size() && StringRef("-+ #0'").contains(F[I]))
        Flags += F[I++];
      auto Number = [&]() -> int {
        if (I < F.size() && F[I] == '*') {
          ++I;
          return static_cast<int>(printfInt(S, Next(), RC));
        }
        unsigned N = 0;
        while (I < F.size() && isDigit(F[I]))
          N = N * 10 + (F[I++] - '0');
        return static_cast<int>(N);
      };
      int Width = Number(), Prec = -1;
      if (Width < 0) {
        Flags += '-';
        Width = -Width;
      }
      if (I < F.size() && F[I] == '.') {
        ++I;
        Prec = Number();
      }
      if (Width < 0 || Width > (1 << 28) || Prec > (1 << 28))
        return S.fail("printf", "field width or precision too large");
      while (I < F.size() && StringRef("hlLqjzt").contains(F[I]) &&
             I + 1 < F.size() && isAlpha(F[I + 1]))
        ++I;
      if (I >= F.size())
        return S.fail("printf", "missing format character");
      char C = F[I++];
      auto Format = [&](StringRef Length, auto V) {
        std::string Spec =
            "%" + Flags + "*" + (Prec < 0 ? "" : ".*") + Length.str() + C;
        auto Print = [&](char *Buf, size_t N) {
          return Prec < 0 ? snprintf(Buf, N, Spec.c_str(), Width, V)
                          : snprintf(Buf, N, Spec.c_str(), Width, Prec, V);
        };
        int N = Print(nullptr, 0);
        if (N < 0)
          return;
        std::string Buf(N + 1, 0);
        Print(Buf.data(), Buf.size());
        Out.append(Buf, 0, N);
      };
      switch (C) {
      case 'd':
      case 'i':
      case 'u':
      case 'o':
      case 'x':
      case 'X':
        Format("ll", printfInt(S, Next(), RC));
        break;
      case 'f':
      case 'F':
      case 'e':
      case 'E':
      case 'g':
      case 'G':
      case 'a':
      case 'A': {
        std::string V = Next();
        char *End = nullptr;
        double D = 0;
        if (!V.empty() && isQuote(V[0]))
          D = printfInt(S, V, RC);
        else
          D = std::strtod(V.c_str(), &End);
        if (End && !V.empty() && (*End || End == V.c_str()))
          RC = S.fail("printf", V + ": expected a numeric value");
        Format("", D);
        break;
      }
      case 'c':
      case 'b':
      case 's': {
        std::string V = Next();
        if (C == 'b') {
          std::string E;
          Stop = !expandEscapes(V, E, true);
          V = std::move(E);
        }
        if (C == 'c') {
          Prec = 1;
          if (V.empty())
            V = '\0';
        }
        if (Prec >= 0 && size_t(Prec) < V.size())
          V.resize(Prec);
        std::string Fill(size_t(Width) > V.size() ? Width - V.size() : 0, ' ');
        Out += StringRef(Flags).contains('-') ? V + Fill : Fill + V;
        break;
      }
      default:
        S.out(Out);
        return S.fail("printf",
                      "%" + std::string(1, C) + ": unsupported directive");
      }
    }
    if (A == Start)
      break;
  } while (A < Args.size() && !Stop);
  S.out(Out);
  return RC;
}

//===----------------------------------------------------------------------===//
// sort
//===----------------------------------------------------------------------===//

/// Compares two decimal numbers of any length.
static int compareNumbers(StringRef A, StringRef B) {
  struct Num {
    bool Neg;
    StringRef Whole, Part;
  };
  auto Parse = [](StringRef V) {
    V = V.ltrim(" \t\n");
    Num N;
    N.Neg = V.consume_front("-");
    N.Whole = V.take_while(isDigit);
    V = V.drop_front(N.Whole.size());
    if (V.consume_front("."))
      N.Part = V.take_while(isDigit).rtrim('0');
    N.Whole = N.Whole.ltrim('0');
    if (N.Whole.empty() && N.Part.empty())
      N.Neg = false;
    return N;
  };
  Num X = Parse(A), Y = Parse(B);
  if (X.Neg != Y.Neg)
    return X.Neg ? -1 : 1;
  int C = X.Whole.size() != Y.Whole.size()
              ? (X.Whole.size() < Y.Whole.size() ? -1 : 1)
              : X.Whole.compare(Y.Whole);
  if (!C)
    C = X.Part.compare(Y.Part);
  return X.Neg ? -C : C;
}

/// Compares the way versions are read: digits as numbers, '~' before all else.
static int compareVersionParts(StringRef A, StringRef B) {
  auto Order = [](StringRef V) {
    return V.empty() || isDigit(V[0]) ? 0
           : isAlpha(V[0])            ? (unsigned char)V[0]
           : V[0] == '~'              ? -1
                                      : (unsigned char)V[0] + 256;
  };
  while (!A.empty() || !B.empty()) {
    while ((!A.empty() && !isDigit(A[0])) || (!B.empty() && !isDigit(B[0]))) {
      int X = Order(A), Y = Order(B);
      if (X != Y)
        return X < Y ? -1 : 1;
      A = A.drop_front(!A.empty());
      B = B.drop_front(!B.empty());
    }
    StringRef X = A.take_while(isDigit), Y = B.take_while(isDigit);
    A = A.drop_front(X.size());
    B = B.drop_front(Y.size());
    if (int C = compareNumbers(X, Y))
      return C;
  }
  return 0;
}

/// The same for names of files, as the manual of GNU coreutils describes it.
static int compareVersions(StringRef A, StringRef B) {
  // Hidden files come first, and before them these.
  auto Rank = [](StringRef V) {
    return V.empty()            ? 0
           : V == "."           ? 1
           : V == ".."          ? 2
           : V.starts_with(".") ? 3
                                : 4;
  };
  int X = Rank(A), Y = Rank(B);
  if (X != Y || X < 3)
    return X - Y;
  // Without suffixes like ".tar.gz" first.
  auto Stem = [](StringRef V) {
    size_t End = V.size();
    for (size_t I = End; --I > 0;) { // the dot of a hidden file is no suffix
      if (V[I] == '.') {
        if (I + 1 == End || !(isAlpha(V[I + 1]) || V[I + 1] == '~'))
          break;
        End = I;
      } else if (!isAlnum(V[I]) && V[I] != '~') {
        break;
      }
    }
    return V.take_front(End);
  };
  int C = compareVersionParts(Stem(A), Stem(B));
  return C ? C : compareVersionParts(A, B);
}

static int compareSizes(StringRef A, StringRef B) {
  // As GNU: of the small letters only k, so that 1e3 has no unit.
  auto Unit = [](StringRef V) {
    V = V.ltrim(" \t\n");
    bool Neg = V.consume_front("-");
    bool Zero = V.take_while([](char C) {
                   return isDigit(C) || C == '.';
                 }).find_first_not_of("0.") == StringRef::npos;
    V = V.drop_while([](char C) { return isDigit(C) || C == '.'; });
    int U = V.empty() || Zero
                ? 0
                : static_cast<int>(
                      StringRef("KMGTPEZYRQ").find(V[0] == 'k' ? 'K' : V[0])) +
                      1;
    return Neg ? -U : U;
  };
  int X = Unit(A), Y = Unit(B);
  return X != Y ? (X < Y ? -1 : 1) : compareNumbers(A, B);
}

static int compareMonths(StringRef A, StringRef B) {
  auto Month = [](StringRef V) {
    std::string M = V.ltrim().take_front(3).upper();
    size_t P = M.size() == 3
                   ? StringRef("JANFEBMARAPRMAYJUNJULAUGSEPOCTNOVDEC").find(M)
                   : StringRef::npos;
    return P == StringRef::npos || P % 3 ? 0 : static_cast<int>(P / 3 + 1);
  };
  return Month(A) - Month(B);
}

static int compareFloats(StringRef A, StringRef B) {
  auto Parse = [](StringRef V, double &D) {
    std::string T = V.str();
    char *End;
    D = std::strtod(T.c_str(), &End);
    return End == T.c_str() ? 0 : std::isnan(D) ? 1 : 2;
  };
  double X, Y;
  int P = Parse(A, X), Q = Parse(B, Y);
  if (P != Q || P != 2)
    return P - Q;
  return X < Y ? -1 : X > Y;
}

static int doSort(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "unrfbdighMVsczCmo:k:t:T:S:\1:",
               {{"unique", 'u'},
                {"numeric-sort", 'n'},
                {"reverse", 'r'},
                {"ignore-case", 'f'},
                {"ignore-leading-blanks", 'b'},
                {"dictionary-order", 'd'},
                {"ignore-nonprinting", 'i'},
                {"general-numeric-sort", 'g'},
                {"human-numeric-sort", 'h'},
                {"month-sort", 'M'},
                {"version-sort", 'V'},
                {"stable", 's'},
                {"check", 'c'},
                {"zero-terminated", 'z'},
                {"merge", 'm'},
                {"output", 'o'},
                {"key", 'k'},
                {"field-separator", 't'},
                {"temporary-directory", 'T'},
                {"buffer-size", 'S'},
                {"parallel", '\1'}}))
    return 2;
  struct Key {
    size_t F1 = 1, C1 = 1, F2 = 0, C2 = 0;
    bool B1 = false, B2 = false;
    std::string Flags;
  };
  std::string Global;
  for (const auto &F : O.Found)
    if (StringRef("nrfbdighMV").contains(F.first))
      Global += F.first;
  std::vector<Key> Keys;
  for (const auto &F : O.Found)
    if (F.first == 'k') {
      Key K;
      bool Ok = true;
      auto Part = [&](StringRef P, size_t &Fd, size_t &Ch, bool &Blank) {
        Ok &= !P.consumeInteger(10, Fd) && Fd;
        if (P.consume_front("."))
          Ok &= !P.consumeInteger(10, Ch) && (Ch || &Ch == &K.C2);
        Ok &= P.find_first_not_of("nrfbdighMV") == StringRef::npos;
        Blank = P.contains('b');
        for (char C : P)
          if (C != 'b')
            K.Flags += C;
      };
      auto [A, B] = StringRef(F.second).split(',');
      Part(A, K.F1, K.C1, K.B1);
      if (StringRef(F.second).contains(','))
        Part(B, K.F2, K.C2, K.B2);
      if (!Ok)
        return S.fail("sort", "invalid key '" + F.second + "'", 2);
      if (K.Flags.empty() && !K.B1 && !K.B2) {
        K.Flags = Global;
        K.B1 = K.B2 = O.has('b');
      }
      Keys.push_back(K);
    }
  // Each of these is an order of its own.
  auto Conflict = [](StringRef Flags) {
    std::string L;
    for (char C : StringRef("dfghiMnV"))
      if (Flags.contains(C))
        L += C;
    StringRef Kinds = Flags.find_first_of("di") != StringRef::npos ? "V" : "";
    unsigned N = !Kinds.empty();
    for (char C : StringRef("ghMn"))
      N += Flags.contains(C);
    N += Kinds.empty() && Flags.contains('V');
    return N > 1 ? L : "";
  };
  std::string Bad = Keys.empty() ? Conflict(Global) : "";
  for (const Key &K : Keys)
    if (Bad.empty())
      Bad = Conflict(K.Flags);
  if (Bad.empty() && (O.has('c') || O.has('C'))) {
    if (O.has('o'))
      Bad = O.has('c') ? "co" : "Co";
    else if (O.has('c') && O.has('C'))
      Bad = "cC";
  }
  if (!Bad.empty())
    return S.fail("sort", "options '-" + Bad + "' are incompatible", 2);
  bool HasSep = O.has('t');
  char Sep = 0;
  if (HasSep) {
    StringRef T = O.value('t');
    if (T == "\\0")
      Sep = 0;
    else if (T.size() == 1)
      Sep = T[0];
    else
      return S.fail("sort",
                    T.empty() ? "empty separator"
                              : "unsupported separator '" + T.str() +
                                    "': more than one byte",
                    2);
  }
  auto FieldStart = [&](StringRef L, size_t F) {
    size_t P = 0;
    for (size_t I = 1; I < F && P < L.size(); ++I) {
      if (HasSep) {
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
    auto Blanks = [&](size_t P) {
      while (P < L.size() && isSpace(L[P]))
        ++P;
      return P;
    };
    size_t B = FieldStart(L, K.F1);
    if (K.B1)
      B = Blanks(B);
    B = std::min(B + K.C1 - 1, L.size());
    size_t E = L.size();
    if (K.F2 && K.C2) {
      E = FieldStart(L, K.F2);
      if (K.B2)
        E = Blanks(E);
      E = std::min(E + K.C2, L.size());
    } else if (K.F2) {
      E = FieldStart(L, K.F2 + 1);
      if (HasSep && E > 0 && L[E - 1] == Sep &&
          StringRef(L.take_front(E)).count(Sep) == K.F2)
        --E;
    }
    return L.slice(B, std::max(B, E));
  };
  auto Filter = [](StringRef L, StringRef Flags) {
    std::string R;
    for (char C : L) {
      if (Flags.contains('d') && !isAlnum(C) && !isSpace(C))
        continue;
      if (Flags.contains('i') && !isPrint(C))
        continue;
      R += Flags.contains('f') ? toUpper(C) : C;
    }
    return R;
  };
  auto Cmp = [&](StringRef A, StringRef B, StringRef Flags) {
    int C;
    if (Flags.contains('n'))
      C = compareNumbers(A, B);
    else if (Flags.contains('h'))
      C = compareSizes(A, B);
    else if (Flags.contains('g'))
      C = compareFloats(A, B);
    else if (Flags.contains('M'))
      C = compareMonths(A, B);
    else if (Flags.find_first_of("dif") != StringRef::npos) {
      std::string X = Filter(A, Flags), Y = Filter(B, Flags);
      C = Flags.contains('V') ? compareVersions(X, Y) : StringRef(X).compare(Y);
    } else if (Flags.contains('V'))
      C = compareVersions(A, B);
    else
      C = A.compare(B);
    return Flags.contains('r') ? -C : C;
  };
  auto Full = [&](StringRef A, StringRef B) {
    if (Keys.empty())
      return Cmp(O.has('b') ? A.ltrim() : A, O.has('b') ? B.ltrim() : B,
                 Global);
    for (const Key &K : Keys)
      if (int C = Cmp(Extract(A, K), Extract(B, K), K.Flags))
        return C;
    return 0;
  };
  bool Unique = O.has('u'), Stable = Unique || O.has('s');
  auto Compare = [&](StringRef A, StringRef B) {
    int C = Full(A, B);
    if (!C && !Stable) {
      C = A.compare(B);
      if (O.has('r'))
        C = -C;
    }
    return C;
  };

  char Delim = O.has('z') ? '\0' : '\n';
  if (O.has('c') || O.has('C')) {
    if (O.Rest.size() > 1)
      return S.fail("sort", "extra operand '" + O.Rest[1] + "'", 2);
    int RC = 0;
    int Bad = eachInput(S, "sort", O.Rest, 2, [&](StringRef F, FileRef In) {
      LineReader R(std::move(In), nullptr, Delim);
      std::string Prev;
      StringRef L;
      for (size_t N = 1; R.next(L); ++N) {
        int C = N == 1 ? -1 : Compare(Prev, L);
        if (C > 0 || (Unique && C == 0)) {
          if (!O.has('C'))
            S.fail("sort", F.str() + ":" + std::to_string(N) +
                               ": disorder: " + L.str());
          RC = 1;
          break;
        }
        Prev = L.str();
      }
      return true;
    });
    return Bad ? Bad : RC;
  }

  std::vector<std::string> Texts;
  std::vector<StringRef> Lines;
  int RC = eachInput(S, "sort", O.Rest, 2, [&](StringRef F, FileRef In) {
    char Buf[32768];
    std::string T;
    for (long N; In && (N = readFD(In->fd(), Buf, sizeof(Buf))) > 0;)
      T.append(Buf, N);
    Texts.push_back(std::move(T));
    return true;
  });
  if (RC)
    return RC;
  std::vector<size_t> Starts;
  for (const std::string &T : Texts) {
    StringRef R = T;
    Starts.push_back(Lines.size());
    while (!R.empty()) {
      auto [L, Tail] = R.split(Delim);
      Lines.push_back(L);
      R = Tail;
    }
  }
  if (O.has('m')) {
    // Each file is taken to be in order, and its lines stay in theirs.
    Starts.push_back(Lines.size());
    std::vector<StringRef> All = std::move(Lines);
    using Head = std::pair<size_t, size_t>; // a file and a line
    auto After = [&](Head A, Head B) {
      int C = Compare(All[A.second], All[B.second]);
      return C ? C > 0 : A.first > B.first;
    };
    std::priority_queue<Head, std::vector<Head>, decltype(After)> Next(After);
    auto Add = [&](size_t File, size_t L) {
      if (L < Starts[File + 1])
        Next.push({File, L});
    };
    for (size_t I = 0; I + 1 < Starts.size(); ++I)
      Add(I, Starts[I]);
    Lines.clear();
    while (!Next.empty()) {
      auto [File, L] = Next.top();
      Next.pop();
      Lines.push_back(All[L]);
      Add(File, L + 1);
    }
  } else {
    std::stable_sort(Lines.begin(), Lines.end(), [&](StringRef A, StringRef B) {
      return Compare(A, B) < 0;
    });
  }
  if (Unique)
    Lines.erase(
        std::unique(Lines.begin(), Lines.end(),
                    [&](StringRef A, StringRef B) { return Full(A, B) == 0; }),
        Lines.end());
  auto Print = [&](Writer &W) {
    for (StringRef L : Lines) {
      W.put(L);
      W.put(Delim);
    }
  };
  if (!O.has('o')) {
    Writer W(S);
    Print(W);
    return 0;
  }
  std::string Err;
  FileRef F = openFile(S.path(O.value('o')), OpenMode::Write, &Err, S.Umask);
  if (!F)
    return S.fail("sort", "open failed: " + O.value('o').str() + ": " + Err, 2);
  Writer W(F);
  Print(W);
  W.flush();
  if (W.Error)
    return S.fail(
        "sort",
        "write failed: " + O.value('o').str() + ": " + W.Error.message(), 2);
  return 0;
}

//===----------------------------------------------------------------------===//
// uniq, tr
//===----------------------------------------------------------------------===//

static int doUniq(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "cdDuizf:s:w:",
               {{"count", 'c'},
                {"repeated", 'd'},
                {"unique", 'u'},
                {"ignore-case", 'i'},
                {"zero-terminated", 'z'},
                {"skip-fields", 'f'},
                {"skip-chars", 's'},
                {"check-chars", 'w'}}))
    return 1;
  if (O.has('D') && O.has('c'))
    return S.fail("uniq", "options -D and -c cannot be used together");
  if (O.Rest.size() > 2)
    return S.fail("uniq", "extra operand '" + O.Rest[2] + "'");
  size_t Fields = 0, Skip = 0, Check = StringRef::npos;
  for (auto &F : O.Found) {
    size_t *N = F.first == 'f'   ? &Fields
                : F.first == 's' ? &Skip
                : F.first == 'w' ? &Check
                                 : nullptr;
    if (N && StringRef(F.second).getAsInteger(10, *N))
      return S.fail("uniq", F.second + ": invalid number");
  }
  auto Part = [&](StringRef L) {
    for (size_t I = 0; I < Fields; ++I) {
      L = L.ltrim(" \t");
      L = L.drop_while([](char C) { return C != ' ' && C != '\t'; });
    }
    return L.substr(std::min(Skip, L.size())).take_front(Check);
  };
  std::string Err;
  std::string InName = O.Rest.empty() ? "-" : O.Rest[0];
  FileRef In = openInput(S, InName, &Err);
  if (!In && InName != "-")
    return S.fail("uniq", InName + ": " + Err);
  FileRef To;
  if (O.Rest.size() > 1 && O.Rest[1] != "-") {
    To = openFile(S.path(O.Rest[1]), OpenMode::Write, &Err, S.Umask);
    if (!To)
      return S.fail("uniq", O.Rest[1] + ": " + Err);
  }
  std::unique_ptr<Writer> W =
      To ? std::make_unique<Writer>(To) : std::make_unique<Writer>(S);
  char Delim = O.has('z') ? '\0' : '\n';
  LineReader R(In, W.get(), Delim);
  std::string Prev, Before; // the first line of a group, and the last so far
  size_t N = 0;
  auto Show = [&] {
    if (!N || O.has('D') || (O.has('d') && N < 2) || (O.has('u') && N > 1))
      return;
    if (O.has('c'))
      W->put(pad(std::to_string(N), 7) + " ");
    W->put(Prev);
    W->put(Delim);
  };
  StringRef L;
  while (W->ok() && R.next(L)) {
    if (N && (O.has('i') ? Part(L).equals_insensitive(Part(Prev))
                         : Part(L) == Part(Prev))) {
      if (O.has('D') && O.has('u')) {
        // As GNU: all but the last one.
        W->put((N == 1 ? Prev : Before) + Delim);
        Before = L.str();
      } else if (O.has('D')) {
        if (N == 1)
          W->put(Prev + Delim);
        W->put(L);
        W->put(Delim);
      }
      ++N;
      continue;
    }
    Show();
    Prev = L.str();
    N = 1;
  }
  Show();
  W->flush();
  if (W->Error)
    return S.fail("uniq", "write error: " + W->Error.message());
  return 0;
}

namespace {
/// A set of tr, in order.
struct TrSet {
  std::vector<unsigned> L;
  size_t Fill = StringRef::npos;                   // where "[c*]" grows
  std::vector<std::pair<size_t, StringRef>> Cases; // where [:upper:] stands
  unsigned FillChar = 0;
  bool Raw = false; // bytes that are no UTF-8

  /// Second: the last set; Mapped: characters become those in it.
  bool parse(ShellState &S, StringRef T, bool Bytes, bool Second, bool Mapped);
  void grow(size_t N) {
    if (Fill != StringRef::npos && L.size() < N)
      L.insert(L.begin() + Fill, N - L.size(), FillChar);
  }
};
} // namespace

bool TrSet::parse(ShellState &S, StringRef T, bool Bytes, bool Second,
                  bool Mapped) {
  // The characters, and whether a backslash quotes them.
  std::vector<std::pair<unsigned, bool>> C;
  for (size_t I = 0; I < T.size();) {
    if (T[I] == '\\' && I + 1 < T.size()) {
      // Bytes in octal may make up a character.
      std::string E;
      size_t J = I;
      while (J + 1 < T.size() && T[J] == '\\') {
        size_t N = 2;
        while (N < 4 && J + N < T.size() && T[J + 1] >= '0' &&
               T[J + 1] <= '7' && T[J + N] >= '0' && T[J + N] <= '7')
          ++N;
        bool Octal = T[J + 1] >= '0' && T[J + 1] <= '7';
        if (Octal || StringRef("abfnrtv\\").contains(T[J + 1]))
          expandEscapes(T.substr(J, N), E, false);
        else
          E += T[J + 1];
        J += N;
        if (!Octal || static_cast<unsigned char>(E.back()) < 0x80)
          break;
      }
      for (size_t K = 0; K < E.size();) {
        unsigned X = Bytes ? (unsigned char)E[K++] : decodeChar(E, K);
        Raw |= X > 0x10FFFF;
        C.push_back({X, true});
      }
      // The rest of a character that a backslash quotes.
      I = J;
      continue;
    }
    unsigned X = Bytes ? (unsigned char)T[I++] : decodeChar(T, I);
    Raw |= X > 0x10FFFF;
    C.push_back({X, false});
  }
  auto Is = [&](size_t I, char X) {
    return I < C.size() && !C[I].second && C[I].first == unsigned(X);
  };
  for (size_t I = 0; I < C.size();) {
    if (Is(I, '[') && (Is(I + 1, ':') || Is(I + 1, '='))) {
      char K = Is(I + 1, ':') ? ':' : '=';
      size_t J = I + 2;
      std::string Name;
      while (J < C.size() && !(Is(J, K) && Is(J + 1, ']')))
        encodeChar(C[J++].first, Name);
      if (J < C.size()) {
        if (K == '=') {
          if (J != I + 3) {
            S.fail("tr", "invalid equivalence class '[=" + Name + "=]'");
            return false;
          }
          L.push_back(C[I + 2].first);
        } else {
          bool Known = true;
          StringRef Case = Name == "upper"   ? "upper"
                           : Name == "lower" ? "lower"
                                             : "";
          if (!Case.empty())
            Cases.push_back({L.size(), Case});
          else if (Second && Mapped) {
            S.fail("tr", "only [:upper:] and [:lower:] can stand in the set "
                         "that characters become");
            return false;
          }
          for (unsigned X = 0; X < 128; ++X)
            if (inClass(Name, X, &Known))
              L.push_back(X);
          if (!Known) {
            S.fail("tr", "invalid character class '" + Name + "'");
            return false;
          }
        }
        I = J + 2;
        continue;
      }
    }
    if (Is(I, '[') && Is(I + 2, '*')) {
      size_t J = I + 3;
      std::string N;
      while (J < C.size() && C[J].first < 128 && isDigit(char(C[J].first)))
        N += char(C[J++].first);
      if (Is(J, ']')) {
        unsigned long Count = 0;
        StringRef(N).getAsInteger(StringRef(N).starts_with("0") ? 8 : 10,
                                  Count);
        if (!Count && (!Second || Fill != StringRef::npos)) {
          S.fail("tr", Second ? "only one [c*] can stand in a set"
                              : "[c*] can't stand in the first set");
          return false;
        }
        if (Count) {
          L.insert(L.end(), std::min(Count, 0x10FFFFul), C[I + 1].first);
        } else {
          Fill = L.size();
          FillChar = C[I + 1].first;
        }
        I = J + 1;
        continue;
      }
    }
    if (Is(I + 1, '-') && I + 2 < C.size()) {
      if (C[I].first > C[I + 2].first) {
        std::string A;
        encodeChar(C[I].first, A);
        A += '-';
        encodeChar(C[I + 2].first, A);
        S.fail("tr", "range '" + A + "' is in reverse order");
        return false;
      }
      for (unsigned X = C[I].first; X <= C[I + 2].first; ++X)
        L.push_back(X);
      I += 3;
      continue;
    }
    L.push_back(C[I++].first);
  }
  return true;
}

static int doTr(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "cCdst",
               {{"complement", 'c'},
                {"delete", 'd'},
                {"squeeze-repeats", 's'},
                {"truncate-set1", 't'}},
               false))
    return 1;
  bool Del = O.has('d'), Squeeze = O.has('s'), Not = O.has('c') || O.has('C');
  size_t N = O.Rest.size();
  if (N == 0 || (N == 1 && Del == Squeeze))
    return S.fail("tr", "missing operand");
  if (N > 2 || (N == 2 && Del && !Squeeze))
    return S.fail("tr", "extra operand '" + O.Rest.back() + "'");
  TrSet A, B;
  bool Bytes = byteLocale(S);
  for (int Try = 0; Try < 2; ++Try) {
    A = B = TrSet();
    if (!A.parse(S, O.Rest[0], Bytes, false, false) ||
        (N == 2 && !B.parse(S, O.Rest[1], Bytes, true, !Del)))
      return 1;
    if (Bytes || !(A.Raw || B.Raw))
      break;
    // Someone who writes \200-\377 thinks of bytes.
    Bytes = true;
  }
  bool Map = N == 2 && !Del;
  std::set<unsigned> InA(A.L.begin(), A.L.end());
  std::vector<unsigned> Sorted(InA.begin(), InA.end());
  if (Map) {
    B.grow(Not ? (Bytes ? 256 - Sorted.size() : 1) : A.L.size());
    if (!Not)
      for (const auto &C : B.Cases)
        if (none_of(A.Cases, [&](auto &X) { return X.first == C.first; }))
          return S.fail("tr", "misaligned [:upper:] or [:lower:]");
    if (B.L.empty())
      return S.fail("tr", "when not truncating set1, string2 must be "
                          "non-empty");
    if (O.has('t') && !Not && A.L.size() > B.L.size()) {
      A.L.resize(B.L.size());
      InA = std::set<unsigned>(A.L.begin(), A.L.end());
    }
  }
  std::map<unsigned, unsigned> To;
  if (Map && !Not)
    for (size_t I = 0; I < A.L.size(); ++I)
      To[A.L[I]] = I < B.L.size() ? B.L[I] : B.L.back();
  std::set<unsigned> SqueezeSet =
      N == 2 ? std::set<unsigned>(B.L.begin(), B.L.end()) : InA;
  bool SqueezeNot = N == 1 && Not;
  auto First = [&](unsigned C) { return (InA.count(C) != 0) != Not; };

  std::string Err;
  FileRef In = openInput(S, "-", &Err);
  if (!In)
    return S.fail("tr", "-: " + Err);
  Writer W(S);
  std::string T;
  char Buf[32768];
  unsigned Last = ~0u;
  for (long Got = 1; Got > 0 && W.ok();) {
    Got = readFD(In->fd(), Buf, sizeof(Buf));
    T.append(Buf, std::max(Got, 0L));
    std::string Out;
    size_t I = 0;
    // The last character may not be complete.
    size_t End = T.size();
    if (Got > 0 && !Bytes)
      for (size_t K = 1; K <= 3 && K <= T.size(); ++K) {
        unsigned char C = T[T.size() - K];
        if (C >= 0xC0) {
          if (K < (C >= 0xF0 ? 4u : C >= 0xE0 ? 3u : 2u))
            End = T.size() - K;
          break;
        }
        if (C < 0x80)
          break;
      }
    while (I < End) {
      unsigned C = Bytes ? (unsigned char)T[I++] : decodeChar(T, I);
      if (Del && First(C))
        continue;
      if (Map && First(C)) {
        if (Not) {
          size_t Rank = C - (llvm::lower_bound(Sorted, C) - Sorted.begin());
          C = Rank < B.L.size() ? B.L[Rank] : B.L.back();
        } else {
          C = To[C];
        }
      }
      if (Squeeze && C == Last && (SqueezeSet.count(C) != 0) != SqueezeNot)
        continue;
      Last = C;
      if (Bytes)
        Out += static_cast<char>(C);
      else
        encodeChar(C, Out);
    }
    T.erase(0, End);
    W.put(Out);
    W.flush();
  }
  return 0;
}

//===----------------------------------------------------------------------===//
// head, tail, wc, cut, seq
//===----------------------------------------------------------------------===//

/// Copies the first N lines or bytes.  The rest stays unread, for the next
/// reader of a file, and what writes to a pipe need not end first.
static bool copyHead(ShellState &S, const FileRef &In, size_t N, bool Bytes) {
  Writer W(S);
  char Buf[8192];
  while (N && W.ok()) {
    long Got = readFD(In->fd(), Buf, Bytes ? std::min(N, sizeof(Buf)) : 8192);
    if (Got <= 0)
      break;
    StringRef T(Buf, Got);
    size_t Take = Bytes ? T.size() : 0;
    if (Bytes)
      N -= Take;
    while (Take < T.size() && N) {
      size_t Q = T.find('\n', Take);
      if (Q != StringRef::npos)
        --N;
      Take = Q == StringRef::npos ? T.size() : Q + 1;
    }
    W.put(T.take_front(Take));
    W.flush();
    if (Take < T.size())
      unreadFD(In->fd(), T.size() - Take);
  }
  return W.ok();
}

uint64_t unitOf(StringRef Suffix) {
  uint64_t Base = 1024;
  if (Suffix.size() == 2 && Suffix[1] == 'B')
    Base = 1000;
  else if (Suffix.size() == 3 && Suffix.ends_with("iB"))
    Base = 1024;
  else if (Suffix.size() > 1)
    return 0;
  if (Suffix.empty())
    return 1;
  if (Suffix == "b")
    return 512;
  size_t Power = StringRef("kMGTPE").find(Suffix[0] == 'K'   ? 'k'
                                          : Suffix[0] == 'm' ? 'M'
                                                             : Suffix[0]);
  if (Power == StringRef::npos)
    return 0;
  uint64_t R = Base;
  while (Power--)
    R *= Base;
  return R;
}

static int doHeadTail(ShellState &S, const Strings &Args) {
  bool Tail = Args[0] == "tail";
  Strings A = Args;
  // head -5, tail +3
  if (A.size() > 1 && A[1].size() > 1 && isDigit(A[1][1]) &&
      (A[1][0] == '-' || (Tail && A[1][0] == '+')))
    A[1] = "-n" + A[1].substr(A[1][0] == '-');
  Options O;
  if (!O.parse(S, A, "n:c:qv",
               {{"lines", 'n'},
                {"bytes", 'c'},
                {"quiet", 'q'},
                {"silent", 'q'},
                {"verbose", 'v'}}))
    return 1;
  bool Bytes = false;
  StringRef V = "10";
  for (const auto &F : O.Found)
    if (F.first == 'n' || F.first == 'c') {
      Bytes = F.first == 'c';
      V = F.second;
    }
  StringRef Given = V;
  bool Plus = V.consume_front("+"), Minus = !Plus && V.consume_front("-");
  size_t N = 0;
  bool Bad = V.consumeInteger(10, N);
  uint64_t Unit = unitOf(V);
  if (Bad || !Unit || N > SIZE_MAX / Unit)
    return S.fail(Args[0], "invalid number: '" + Given.str() + "'");
  N *= Unit;
  if (Tail && !Plus && !N)
    return 0;
  bool Names = (O.Rest.size() > 1 || O.has('v')) && !O.has('q'), First = true;
  return eachInput(S, Args[0], O.Rest, 1, [&](StringRef F, FileRef In) {
    if (Names)
      S.out((First ? "" : "\n") +
            ("==> " + (F == "-" ? "standard input" : F) + " <==\n").str());
    First = false;
    if (!In)
      return true;
    if (!Tail && !Minus)
      return copyHead(S, In, N, Bytes);
    Writer W(S);
    char Buf[32768];
    if (Tail && Plus) {
      size_t Skip = N ? N - 1 : 0;
      for (long Got;
           W.ok() && (Got = readFD(In->fd(), Buf, sizeof(Buf))) > 0;) {
        StringRef T(Buf, Got);
        if (Bytes) {
          size_t K = std::min(Skip, T.size());
          T = T.drop_front(K);
          Skip -= K;
        } else {
          while (Skip && !T.empty()) {
            size_t Q = T.find('\n');
            T = Q == StringRef::npos ? StringRef() : T.substr(Q + 1);
            Skip -= Q != StringRef::npos;
          }
        }
        W.put(T);
        W.flush();
      }
      return W.ok();
    }
    // Keep what may still be in the last N; head prints what falls out of it.
    if (Bytes) {
      std::string Keep;
      for (long Got;
           W.ok() && (Got = readFD(In->fd(), Buf, sizeof(Buf))) > 0;) {
        Keep.append(Buf, Got);
        if (Keep.size() > N && (!Tail || Keep.size() - N > sizeof(Buf))) {
          if (!Tail)
            W.put(StringRef(Keep).drop_back(N));
          Keep.erase(0, Keep.size() - N);
        }
      }
      if (Tail)
        W.put(StringRef(Keep).take_back(N));
      return W.ok();
    }
    std::vector<std::string> Keep;
    size_t At = 0;
    LineReader R(In, &W);
    StringRef L;
    while (W.ok() && R.next(L)) {
      std::string T = L.str() + (R.Unended ? "" : "\n");
      if (Keep.size() < N) {
        Keep.push_back(std::move(T));
        continue;
      }
      if (!Tail)
        W.put(N ? Keep[At] : T);
      if (N) {
        Keep[At] = std::move(T);
        At = (At + 1) % N;
      }
    }
    if (Tail)
      for (size_t I = 0; I < Keep.size(); ++I)
        W.put(Keep[(At + I) % Keep.size()]);
    return W.ok();
  });
}

static int doWc(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "lwcmL",
               {{"lines", 'l'},
                {"words", 'w'},
                {"bytes", 'c'},
                {"chars", 'm'},
                {"max-line-length", 'L'}}))
    return 1;
  bool Std = O.Found.empty(), Utf8 = !byteLocale(S);
  // Lines, words, characters, bytes, the longest line
  using Counts = std::array<uint64_t, 5>;
  Counts Total = {};
  size_t Shown = 0;
  for (char C : StringRef("lwmcL"))
    Shown += Std ? C == 'l' || C == 'w' || C == 'c' : O.has(C);
  // The width is that of the largest number there can be.
  size_t Width = 1;
  if (Shown > 1 || O.Rest.size() > 1) {
    uint64_t Sum = 0;
    if (O.Rest.empty()) {
      FileRef In = fdOf(S, 0);
      sys::fs::file_status St;
      if (In && !sys::fs::status(In->fd(), St) &&
          St.type() == sys::fs::file_type::regular_file)
        Sum = St.getSize();
      else
        Width = 7;
    }
    for (const std::string &F : O.Rest) {
      sys::fs::file_status St;
      if (F == "-" || (!sys::fs::status(S.path(F), St) &&
                       St.type() != sys::fs::file_type::regular_file))
        Width = 7;
      else if (sys::fs::exists(St))
        Sum += St.getSize();
    }
    Width = std::max(Width, std::to_string(Sum).size());
  }
  Writer W(S);
  auto Show = [&](const Counts &N, StringRef Name) {
    std::string Line;
    for (size_t I = 0; I < 5; ++I)
      if (Std ? I == 0 || I == 1 || I == 3 : O.has("lwmcL"[I]))
        Line += (Line.empty() ? "" : " ") + pad(std::to_string(N[I]), Width);
    if (!Name.empty())
      Line += " " + Name.str();
    W.put(Line + "\n");
  };
  int RC = eachInput(S, "wc", O.Rest, 1, [&](StringRef F, FileRef In) {
    Counts N = {};
    bool Word = false;
    uint64_t Column = 0;
    char Buf[65536];
    for (long Got; In && (Got = readFD(In->fd(), Buf, sizeof(Buf))) > 0;) {
      N[3] += Got;
      if (!Std && !O.has('l') && !O.has('w') && !O.has('m') && !O.has('L'))
        continue;
      for (unsigned char C : StringRef(Buf, Got)) {
        // Count a character at its first byte.
        bool Starts = !Utf8 || (C & 0xC0) != 0x80;
        N[2] += Starts;
        if (C == '\n' || C == '\r' || C == '\f') {
          N[0] += C == '\n';
          N[4] = std::max(N[4], Column);
          Column = 0;
        } else if (C == '\t') {
          Column = (Column | 7) + 1;
        } else if (C >= ' ') {
          Column += Starts;
        }
        bool Space = isSpace(C);
        N[1] += !Space && !Word;
        Word = !Space;
      }
    }
    N[4] = std::max(N[4], Column);
    for (size_t I = 0; I < 4; ++I)
      Total[I] += N[I];
    Total[4] = std::max(Total[4], N[4]);
    Show(N, O.Rest.empty() ? "" : F);
    return W.ok();
  });
  if (O.Rest.size() > 1)
    Show(Total, "total");
  return RC;
}

static int doCut(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "d:f:c:b:snz\1\2:",
               {{"delimiter", 'd'},
                {"fields", 'f'},
                {"characters", 'c'},
                {"bytes", 'b'},
                {"only-delimited", 's'},
                {"zero-terminated", 'z'},
                {"complement", '\1'},
                {"output-delimiter", '\2'}}))
    return 1;
  char Kind = 0;
  for (const auto &F : O.Found)
    if (F.first == 'f' || F.first == 'c' || F.first == 'b') {
      if (Kind)
        return S.fail("cut", "only one list may be specified");
      Kind = F.first;
    }
  if (!Kind)
    return S.fail("cut", "you must specify a list of bytes, characters, or "
                         "fields");
  if (Kind != 'f' && (O.has('d') || O.has('s')))
    return S.fail("cut", "-d and -s need a list of fields");
  // Characters that -b cuts would be broken; -n keeps them whole.
  if (O.has('n') && Kind == 'b')
    return S.fail("cut", "unsupported option -- 'n'");
  bool Chars = Kind == 'c' && !byteLocale(S);
  std::vector<std::pair<size_t, size_t>> Ranges;
  SmallVector<StringRef, 4> Parts;
  std::string List = O.value(Kind).str();
  llvm::replace(List, ' ', ',');
  StringRef(List).split(Parts, ',');
  for (StringRef P : Parts) {
    size_t A = 1, B = ~size_t(0);
    auto [X, Y] = P.split('-');
    bool Range = P.contains('-');
    if ((X.empty() && Y.empty()) || (!X.empty() && X.getAsInteger(10, A)) ||
        (!Y.empty() && Y.getAsInteger(10, B)) || !A)
      return S.fail("cut", "invalid list '" + List + "'");
    if (!Range)
      B = A;
    if (B < A)
      return S.fail("cut", "invalid decreasing range");
    Ranges.push_back({A, B});
  }
  auto In = [&](size_t N) {
    return any_of(Ranges, [&](auto &R) {
             return N >= R.first && N <= R.second;
           }) != O.has('\1');
  };
  std::string D = O.has('d') ? O.value('d').str() : "\t";
  if (D.empty())
    D.push_back('\0');
  if (countChars(D) != 1)
    return S.fail("cut", "the delimiter must be a single character");
  std::string OutD = O.has('\2') ? O.value('\2').str() : Kind == 'f' ? D : "";
  char Delim = O.has('z') ? '\0' : '\n';
  Writer W(S);
  return eachInput(S, "cut", O.Rest, 1, [&](StringRef, FileRef F) {
    LineReader R(F, &W, Delim);
    StringRef X;
    while (W.ok() && R.next(X)) {
      if (Kind == 'f') {
        if (!X.contains(D)) {
          if (O.has('s'))
            continue;
          W.put(X);
        } else {
          SmallVector<StringRef, 16> L;
          X.split(L, D);
          bool First = true;
          for (size_t I = 0; I < L.size(); ++I)
            if (In(I + 1)) {
              if (!First)
                W.put(OutD);
              First = false;
              W.put(L[I]);
            }
        }
      } else {
        size_t N = 0, Last = 0;
        for (size_t I = 0; I < X.size();) {
          size_t B = I;
          if (Chars)
            decodeChar(X, I);
          else
            ++I;
          if (!In(++N))
            continue;
          if (Last && Last + 1 != N)
            W.put(OutD);
          Last = N;
          W.put(X.slice(B, I));
        }
      }
      W.put(Delim);
    }
    return W.ok();
  });
}

namespace {
struct SeqOperand {
  long double V = 1;
  /// The digits after the point that show it in full; -1 if it is no decimal
  /// number.
  int Digits = 0;
  /// The characters before the point with no exponent, as it was written; 0 if
  /// it is no decimal number.
  int Front = 1;
  /// Of a natural number the digits with no zeros in front.
  std::string Whole = "1";

  bool parse(const std::string &Arg) {
    char *End;
    V = std::strtold(Arg.c_str(), &End);
    if (End == Arg.c_str() || *End || std::isnan(V))
      return false;
    StringRef A = StringRef(Arg).ltrim();
    A.consume_front("+");
    Whole.clear();
    Digits = -1;
    if (A.find_first_not_of("+-.0123456789eE") != StringRef::npos) {
      // Hexadecimal or infinite.
      if (A.contains_insensitive("0x") && A.find_first_of(".pP") == A.npos)
        Digits = Front = 0;
      return true;
    }
    size_t E = A.find_first_of("eE");
    StringRef Number = A.take_front(E);
    // Too large, or so small that nothing is left of it.
    if (std::isinf(V) ||
        (V == 0 && Number.find_first_of("123456789") != StringRef::npos))
      return false;
    int64_t Exponent = 0;
    if (E != StringRef::npos) {
      StringRef X = A.substr(E + 1);
      X.consume_front("+");
      if (X.getAsInteger(10, Exponent) || std::abs(Exponent) > 20000)
        return false;
    }
    auto [Before, After] = Number.split('.');
    Digits = std::max<int64_t>(0, int64_t(After.size()) - Exponent);
    Front = Before.size() + (Before.empty() || Before == "-") +
            std::max<int64_t>(0, Exponent);
    if (llvm::all_of(A, isDigit)) {
      StringRef W = A.ltrim('0');
      Whole = W.empty() ? "0" : W.str();
    }
    return true;
  }
};
} // namespace

static int doSeq(ShellState &S, const Strings &Args) {
  std::string Sep = "\n", Format;
  bool Equal = false;
  size_t I = 1;
  auto Value = [&](std::string &To) {
    if (Args[I].size() > 2)
      To = Args[I].substr(2);
    else if (I + 1 < Args.size())
      To = Args[++I];
    else
      return false;
    return true;
  };
  // A negative number is no option.
  for (; I < Args.size() && Args[I].size() > 1 && Args[I][0] == '-' &&
         !isDigit(Args[I][1]) && Args[I][1] != '.';
       ++I) {
    StringRef A = Args[I];
    if (A == "--") {
      ++I;
      break;
    }
    if (A == "-w" || A == "--equal-width")
      Equal = true;
    else if (A.consume_front("--separator="))
      Sep = A.str();
    else if (A.consume_front("--format="))
      Format = A.str();
    else if (A[1] == 's' || A[1] == 'f') {
      if (!Value(A[1] == 's' ? Sep : Format))
        return S.fail("seq", "option '" + A.str() + "' requires an argument");
    } else
      return S.fail("seq", "unsupported option '" + A.str() + "'");
  }
  size_t N = Args.size() - I;
  if (N < 1 || N > 3)
    return S.fail("seq", N ? "extra operand '" + Args[I + 3] + "'"
                           : "missing operand");
  SeqOperand X[3]; // the first, the step and the last
  for (size_t K = 0; K < N; ++K)
    if (!X[N == 1 ? 2 : N == 2 ? K * 2 : K].parse(Args[I + K]))
      return S.fail("seq", "invalid argument '" + Args[I + K] + "'");
  if (X[1].V == 0)
    return S.fail("seq", "invalid zero increment");
  if (Equal && !Format.empty())
    return S.fail("seq", "a format and -w do not go together");
  // Fixed point only if that shows the first and the step as they are.
  bool Fixed = X[0].Digits >= 0 && X[1].Digits >= 0;
  int Digits = std::max({X[0].Digits, X[1].Digits, 0});
  int Width = 0;
  if (Equal && Fixed && X[2].Digits >= 0)
    Width = std::max(X[0].Front, X[2].Front) + (Digits ? Digits + 1 : 0);
  Writer W(S);
  if (Format.empty() && !X[0].Whole.empty() && !X[1].Whole.empty() &&
      X[1].Whole.size() < 19 && (!X[2].Whole.empty() || X[2].V == HUGE_VALL)) {
    // Natural numbers of any size.
    std::string V = X[0].Whole;
    const std::string &Last = X[2].Whole;
    uint64_t Step = std::stoull(X[1].Whole);
    bool Any = false;
    while (W.ok() && (Last.empty() || V.size() < Last.size() ||
                      (V.size() == Last.size() && V <= Last))) {
      if (Any)
        W.put(Sep);
      Any = true;
      if (V.size() < static_cast<size_t>(Width))
        W.put(std::string(Width - V.size(), '0'));
      W.put(V);
      uint64_t Carry = Step;
      for (size_t P = V.size(); Carry && P--; Carry /= 10) {
        Carry += V[P] - '0';
        V[P] = '0' + Carry % 10;
      }
      if (Carry)
        V.insert(0, std::to_string(Carry));
    }
    if (Any)
      W.put('\n');
    return 0;
  }
  std::string Spec = Fixed ? "%0*.*Lf" : "%Lg";
  size_t Before = 0; // what a format prints before the number
  if (!Format.empty()) {
    // One directive for a number, and nothing else.
    size_t P = 0, Count = 0, At = 0;
    while (P < Format.size()) {
      if (Format[P++] != '%') {
        Before += !Count;
        continue;
      }
      if (P < Format.size() && Format[P] == '%') {
        Before += !Count;
        ++P;
        continue;
      }
      P = Format.find_first_not_of("-+ #0123456789.", P);
      if (P == std::string::npos || !StringRef("aefgAEFG").contains(Format[P]))
        return S.fail("seq", "invalid format '" + Format + "'");
      ++Count;
      At = P++;
    }
    if (Count != 1)
      return S.fail("seq", "invalid format '" + Format + "'");
    Spec = Format;
    Spec.insert(At, "L");
  }
  std::vector<char> Buf(512);
  auto Text = [&](long double V) {
    for (;;) {
      size_t Need =
          Format.empty() && Fixed
              ? snprintf(Buf.data(), Buf.size(), Spec.c_str(), Width, Digits, V)
              : snprintf(Buf.data(), Buf.size(), Spec.c_str(), V);
      if (Need < Buf.size())
        return StringRef(Buf.data(), Need);
      Buf.resize(Need + 1);
    }
  };
  bool Any = false;
  auto Beyond = [&](long double V) {
    return X[1].V > 0 ? V > X[2].V : V < X[2].V;
  };
  std::string T, Old;
  for (uint64_t K = 0; W.ok(); ++K, Old = std::move(T)) {
    long double V = K ? X[0].V + K * X[1].V : X[0].V; // which may be -0
    if (K && X[0].V == X[2].V)
      break; // where a step is too small to count
    T = Text(V).str();
    bool Last = Beyond(V);
    // As 0.1 is not exact, what is shown decides if that is beyond the last.
    if (Last && (!K || T == Old || Before >= T.size() ||
                 Beyond(std::strtold(T.c_str() + Before, nullptr))))
      break;
    if (Any)
      W.put(Sep);
    W.put(T);
    Any = true;
    if (Last)
      break;
  }
  if (Any)
    W.put('\n');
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
  M["cmp"] = doCmp;
  M["diff"] = doDiff;
  M["seq"] = doSeq;
}

} // namespace gmake
