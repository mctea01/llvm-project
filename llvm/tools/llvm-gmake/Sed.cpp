//===- Sed.cpp - The stream editor ----------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Applets.h"
#include "Files.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Process.h"
#include <map>
#include <optional>

using namespace llvm;

namespace gmake {

namespace {
struct SedAddr {
  enum { None, Line, Last, RE, Step, Plus, Multiple } K = None;
  size_t N = 0, M = 0;
  std::shared_ptr<PosixRegex> P; // null: the last one used
};

/// What s puts in the place of a match.
struct Piece {
  enum { Text, Group, Upper, Lower, UpperOne, LowerOne, Stop } K = Text;
  std::string T;
  unsigned N = 0;
};

struct SedCmd {
  SedAddr A1, A2;
  bool Negate = false;
  char C = 0;
  std::string Text;              // a i c, labels, file names
  std::shared_ptr<PosixRegex> P; // s; null: the last one used
  std::vector<Piece> To;
  std::map<unsigned, unsigned> Map; // y
  bool Global = false, Print = false, Same = false;
  size_t Nth = 1;
  size_t Jump = 0; // b, t, T, and the end of a block
  int Exit = 0;
  // The state of a range; one that starts at a line number does so once.
  bool Active = false, Used = false;
  size_t End = 0;
};

/// Text that ends without a newline gets one only if more comes.
class SedOutput {
public:
  explicit SedOutput(ShellState &S) : W(S) {}
  explicit SedOutput(FileRef F) : W(std::move(F)) {}
  void line(StringRef T, char End, bool Ended = true) {
    text(T);
    if (Ended)
      W.put(End);
    Missing = !Ended;
    MissingEnd = End;
  }
  void text(StringRef T) {
    if (Missing)
      W.put(MissingEnd);
    Missing = false;
    W.put(T);
  }
  Writer W;

private:
  bool Missing = false;
  char MissingEnd = '\n';
};

class Sed {
public:
  explicit Sed(ShellState &S) : S(S) {}

  bool parse(StringRef T);
  int run(const Strings &Files);

  unsigned Flags = PosixRegex::Escapes;
  bool Quiet = false, InPlace = false, Separate = false, Unbuffered = false;
  char Delim = '\n';
  std::string Suffix;

private:
  ShellState &S;
  std::vector<SedCmd> Cmds;
  std::map<std::string, size_t> Labels;
  std::vector<size_t> Blocks;
  std::map<std::string, std::unique_ptr<SedOutput>> WFiles;
  std::map<std::string, std::unique_ptr<LineReader>> RFiles;
  std::shared_ptr<PosixRegex> LastRE;

  // The input.
  Strings Files;
  size_t NextFile = 0;
  std::unique_ptr<LineReader> In;
  std::string FileName;
  int RC = 0;
  size_t LineNo = 0;
  std::string PS, Hold;
  bool Ended = true;  // the line had a newline
  bool Subst = false; // an s succeeded since the last line was read, or t
  bool Fatal = false; // the rest of the script does not run
  SedOutput *Out = nullptr;
  std::unique_ptr<SedOutput> StdOut;
  std::vector<std::pair<char, std::string>> Append;

  bool error(const Twine &M) {
    S.fail("sed", ("-e expression #1: " + M).str());
    return false;
  }
  bool delimited(StringRef T, char D, size_t &I, std::string &R);
  bool regex(StringRef T, unsigned More, std::shared_ptr<PosixRegex> &P);
  bool address(StringRef T, size_t &I, SedAddr &A);
  bool replacement(StringRef T, SedCmd &C);
  bool openW(const std::string &N);
  bool finish();
  bool matches(const std::shared_ptr<PosixRegex> &P) {
    if (P)
      LastRE = P;
    if (LastRE)
      return LastRE->match(PS);
    die("no previous regular expression", 1);
    return false;
  }

  bool open();
  bool isLast();
  bool readLine(bool Join);
  void print() { Out->line(PS, Delim, Ended); }
  void flushAppend();
  void writeTo(const std::string &N, StringRef T);
  bool hit(SedAddr &A);
  bool selected(SedCmd &C);
  /// "0,/RE/" is a range before the first line; no other one is.
  void startRanges() {
    for (SedCmd &C : Cmds)
      C.Active = C.Used = C.A1.K == SedAddr::Line && C.A1.N == 0;
  }
  /// Reports what makes sed end at once, with status Status.
  void die(const Twine &Msg, int Status) {
    RC = S.fail("sed", Msg.str(), Status);
    Fatal = true;
  }
  /// True if reading from Name went wrong.
  bool readFailed(StringRef Name) {
    std::error_code EC = takeReadError();
    if (EC)
      die("read error on " + Name + ": " + EC.message(), 4);
    return bool(EC);
  }
  bool substitute(SedCmd &C);
  /// Runs the script for the lines of the open input; an exit status, or -1.
  int lines();
};
} // namespace

//===----------------------------------------------------------------------===//
// Parsing
//===----------------------------------------------------------------------===//

/// Reads up to the delimiter; I is after the opening one.  "\D" stands for the
/// delimiter itself.
bool Sed::delimited(StringRef T, char D, size_t &I, std::string &R) {
  while (I < T.size() && T[I] != D) {
    if (T[I] == '\\' && I + 1 < T.size()) {
      if (T[I + 1] == D) {
        // It is then an ordinary character, even one like '.' or '|'.
        if (StringRef("()[]{}.*+?^$|").contains(D))
          R += (Flags & PosixRegex::Extended) || StringRef(".*[]^$").contains(D)
                   ? "\\"
                   : "";
        R += D;
      } else {
        R += T.substr(I, 2);
      }
      I += 2;
      continue;
    }
    // In a bracket expression the delimiter is an ordinary character.
    if (T[I] == '[') {
      size_t J = I + 1;
      J += T.substr(J).starts_with("^");
      J += T.substr(J).starts_with("]");
      while (J < T.size() && T[J] != ']' && T[J] != '\n') {
        StringRef Kind = T.substr(J, 2);
        size_t E = StringRef::npos;
        if (Kind == "[:" || Kind == "[." || Kind == "[=")
          E = T.find((Kind.drop_front() + "]").str(), J + 2);
        J = E == StringRef::npos ? J + 1 : E + 2;
      }
      if (J < T.size() && T[J] == ']') {
        R += T.slice(I, J + 1);
        I = J + 1;
        continue;
      }
    }
    R += T[I++];
  }
  if (I >= T.size())
    return false;
  ++I;
  return true;
}

bool Sed::regex(StringRef T, unsigned More, std::shared_ptr<PosixRegex> &P) {
  if (T.empty()) {
    if (More)
      return error("cannot specify modifiers on empty regexp");
    P = nullptr;
    return true;
  }
  std::string Err;
  P = PosixRegex::compile(T, Flags | More, &Err);
  return P || error(Err);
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
  auto Space = [&] {
    while (I < T.size() && (T[I] == ' ' || T[I] == '\t'))
      ++I;
  };
  bool Digit = I + 1 < T.size() && isDigit(T[I + 1]);
  if (isDigit(T[I])) {
    A.K = SedAddr::Line;
    A.N = Num();
    Space();
    if (I < T.size() && T[I] == '~') {
      ++I;
      Space();
      A.K = SedAddr::Step;
      A.M = Num();
    }
  } else if (T[I] == '$') {
    A.K = SedAddr::Last;
    ++I;
  } else if ((T[I] == '+' || T[I] == '~') && Digit) {
    A.K = T[I++] == '+' ? SedAddr::Plus : SedAddr::Multiple;
    A.N = Num();
  } else if (T[I] == '/' || T[I] == '\\') {
    char D = '/';
    if (T[I] == '\\' && ++I >= T.size())
      return error("unexpected end of the script");
    D = T[I++];
    std::string R;
    if (!delimited(T, D, I, R))
      return error("unterminated address regex");
    unsigned More = 0;
    for (; I < T.size() && (T[I] == 'I' || T[I] == 'M'); ++I)
      More |= T[I] == 'I' ? PosixRegex::IgnoreCase : PosixRegex::Multiline;
    A.K = SedAddr::RE;
    return regex(R, More, A.P);
  }
  return true;
}

bool Sed::replacement(StringRef T, SedCmd &C) {
  auto Text = [&](StringRef X) {
    if (C.To.empty() || C.To.back().K != Piece::Text)
      C.To.push_back({});
    C.To.back().T += X;
  };
  auto Add = [&](decltype(Piece::K) K, unsigned N = 0) {
    Piece P;
    P.K = K;
    P.N = N;
    C.To.push_back(P);
  };
  for (size_t I = 0; I < T.size(); ++I) {
    if (T[I] == '&') {
      Add(Piece::Group);
      continue;
    }
    if (T[I] != '\\' || I + 1 >= T.size()) {
      Text(T.substr(I, 1));
      continue;
    }
    char D = T[++I];
    if (isDigit(D)) {
      if (C.P && unsigned(D - '0') > C.P->groups())
        return error("invalid reference \\" + Twine(D) +
                     " on `s' command's RHS");
      Add(Piece::Group, D - '0');
      continue;
    }
    switch (D) {
    case 'U':
      Add(Piece::Upper);
      break;
    case 'L':
      Add(Piece::Lower);
      break;
    case 'u':
      Add(Piece::UpperOne);
      break;
    case 'l':
      Add(Piece::LowerOne);
      break;
    case 'E':
      Add(Piece::Stop);
      break;
    case 'n':
      Text("\n");
      break;
    case 't':
      Text("\t");
      break;
    case 'a':
      Text("\a");
      break;
    case 'f':
      Text("\f");
      break;
    case 'r':
      Text("\r");
      break;
    case 'v':
      Text("\v");
      break;
    case 'c':
      if (I + 1 >= T.size())
        return error("stray \\c");
      Text(std::string(1, toUpper(T[++I]) ^ 0x40));
      break;
    case 'x':
    case 'd':
    case 'o': {
      unsigned Radix = D == 'x' ? 16 : D == 'd' ? 10 : 8, V;
      size_t E = I + 1, Max = D == 'x' ? 2 : 3;
      while (E < T.size() && E - I - 1 < Max && hexDigitValue(T[E]) < Radix)
        ++E;
      if (T.slice(I + 1, E).getAsInteger(Radix, V)) {
        Text(T.substr(I, 1));
        break;
      }
      Text(std::string(1, static_cast<char>(V)));
      I = E - 1;
      break;
    }
    default:
      Text(T.substr(I, 1));
    }
  }
  return true;
}

bool Sed::openW(const std::string &N) {
  if (N.empty())
    return error("missing filename in r/R/w/W commands");
  auto &W = WFiles[N];
  if (W || N == "/dev/stdout")
    return true;
  std::string Err;
  FileRef F =
      N == "/dev/stderr" ? fdOf(S, 2) : S.open(N, OpenMode::Write, &Err);
  if (!F)
    return S.fail("sed", "couldn't open file " + N + ": " + Err, 4) == 0;
  W = std::make_unique<SedOutput>(F);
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
      if (I == 0 && (T == "#n" || T.starts_with("#n\n")))
        Quiet = true;
      I = std::min(T.find('\n', I), T.size());
      continue;
    }
    SedCmd C;
    if (!address(T, I, C.A1))
      return false;
    if (C.A1.K == SedAddr::Plus || C.A1.K == SedAddr::Multiple)
      return error("unexpected address");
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
    if (C.A1.K == SedAddr::Line && C.A1.N == 0 && C.A2.K != SedAddr::RE)
      return error("invalid usage of line address 0");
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
      if (C.A1.K != SedAddr::None)
        return error("} doesn't want any addresses");
      Cmds[Blocks.back()].Jump = Cmds.size();
      Blocks.pop_back();
      break;
    case ':': {
      if (C.A1.K != SedAddr::None)
        return error(": doesn't want any addresses");
      Space();
      size_t E = std::min(T.find_first_of("\n;", I), T.size());
      std::string L = T.slice(I, E).trim().str();
      if (L.empty())
        return error("\":\" lacks a label");
      Labels[L] = Cmds.size();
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
      if (I >= T.size())
        return error("expected \\ after `a', `c' or `i'");
      if (T[I] == '\\') {
        ++I;
        size_t Save = I;
        Space();
        if (I < T.size() && T[I] == '\n') {
          ++I;
        } else {
          I = Save; // "a\  text" keeps its spaces
          if (I >= T.size())
            break; // no text at all
        }
      }
      while (I < T.size() && T[I] != '\n') {
        if (T[I] == '\\' && I + 1 < T.size()) {
          size_t K = StringRef("afnrtv").find(T[++I]);
          if (K != StringRef::npos) {
            C.Text += "\a\f\n\r\t\v"[K];
            ++I;
            continue;
          }
        }
        C.Text += T[I++];
      }
      C.Text += '\n';
      break;
    }
    case 'r':
    case 'R':
    case 'w':
    case 'W': {
      Space();
      size_t E = std::min(T.find('\n', I), T.size());
      C.Text = T.slice(I, E).str();
      I = E;
      if (C.Text.empty())
        return error("missing filename in r/R/w/W commands");
      if (toLower(C.C) == 'w' && !openW(C.Text))
        return false;
      break;
    }
    case 's':
    case 'y': {
      char D = I < T.size() ? T[I++] : '\n';
      std::string RE, To;
      if (D == '\n' || D == '\\' || !delimited(T, D, I, RE))
        return error("unterminated `" + Twine(C.C) + "' command");
      // The text keeps its escapes, but "\D" is D.
      bool Closed = false;
      while (I < T.size() && !Closed) {
        if (T[I] == D) {
          Closed = true;
          ++I;
        } else if (T[I] == '\\' && I + 1 < T.size()) {
          if (T[I + 1] == D && D != '&' && !isDigit(D))
            To += D;
          else
            To += T.substr(I, 2);
          I += 2;
        } else {
          To += T[I++];
        }
      }
      if (!Closed)
        return error("unterminated `" + Twine(C.C) + "' command");
      if (C.C == 'y') {
        auto Chars = [&](StringRef X) {
          std::vector<unsigned> L;
          for (size_t K = 0; K < X.size();) {
            if (X[K] == '\\' && K + 1 < X.size() &&
                (X[K + 1] == 'n' || X[K + 1] == 't' || X[K + 1] == '\\' ||
                 X[K + 1] == 'r')) {
              char E = X[K + 1];
              L.push_back(E == 'n'   ? '\n'
                          : E == 't' ? '\t'
                          : E == 'r' ? '\r'
                                     : E);
              K += 2;
            } else {
              L.push_back(decodeChar(X, K));
            }
          }
          return L;
        };
        // The delimiter was quoted for a regular expression.
        std::string From;
        for (size_t K = 0; K < RE.size(); ++K) {
          if (RE[K] == '\\' && K + 1 < RE.size() && RE[K + 1] == D)
            ++K;
          From += RE[K];
        }
        std::vector<unsigned> A = Chars(From), B = Chars(To);
        if (A.size() != B.size())
          return error("strings for `y' command are different lengths");
        for (size_t K = 0; K < A.size(); ++K)
          C.Map.try_emplace(A[K], B[K]);
        break;
      }
      unsigned More = 0;
      for (bool Go = true; Go && I < T.size();) {
        switch (T[I]) {
        case 'g':
          C.Global = true;
          break;
        case 'p':
          C.Print = true;
          break;
        case 'i':
        case 'I':
          More |= PosixRegex::IgnoreCase;
          break;
        case 'm':
        case 'M':
          More |= PosixRegex::Multiline;
          break;
        case 'w': {
          ++I;
          Space();
          size_t E = std::min(T.find('\n', I), T.size());
          C.Text = T.slice(I, E).str();
          I = E;
          if (!openW(C.Text))
            return false;
          Go = false;
          continue;
        }
        case ' ':
        case '\t':
        case '\r':
        case '\n':
        case ';':
        case '}':
        case '#':
          Go = false;
          continue;
        default:
          if (!isDigit(T[I]))
            return error("unknown option to `s'");
          C.Nth = 0;
          while (I < T.size() && isDigit(T[I]))
            C.Nth = C.Nth * 10 + (T[I++] - '0');
          if (!C.Nth)
            return error("number option to `s' command may not be zero");
          continue;
        }
        ++I;
      }
      if (!regex(RE, More, C.P) || !replacement(To, C))
        return false;
      break;
    }
    case 'q':
    case 'Q': {
      if (C.A2.K != SedAddr::None)
        return error("command only uses one address");
      Space();
      size_t E = I;
      while (E < T.size() && isDigit(T[E]))
        ++E;
      if (E > I && T.slice(I, E).getAsInteger(10, C.Exit))
        return error("invalid exit status");
      I = E;
      break;
    }
    case '=':
    case 'd':
    case 'D':
    case 'F':
    case 'g':
    case 'G':
    case 'h':
    case 'H':
    case 'l':
    case 'n':
    case 'N':
    case 'p':
    case 'P':
    case 'x':
    case 'z':
      break;
    default:
      return error((C.C == 'e' || C.C == 'v' ? "unsupported command: `"
                                             : "unknown command: `") +
                   Twine(C.C) + "'");
    }
    char Which = C.C;
    if (Which != '}')
      Cmds.push_back(std::move(C));
    if (Which == '{')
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

//===----------------------------------------------------------------------===//
// Input
//===----------------------------------------------------------------------===//

/// Opens the next file that can be read.
bool Sed::open() {
  In.reset();
  while (NextFile < Files.size()) {
    FileName = Files[NextFile++];
    std::string Err;
    FileRef F = openInput(S, FileName, &Err);
    if (!F && FileName != "-") {
      RC = S.fail("sed", "can't read " + FileName + ": " + Err, 2);
      continue;
    }
    In = std::make_unique<LineReader>(F, &StdOut->W, Delim);
    return true;
  }
  return false;
}

bool Sed::isLast() {
  while (!In || !In->more())
    if (readFailed(FileName) || Separate || !open())
      return true;
  return false;
}

bool Sed::readLine(bool Join) {
  if (isLast())
    return false;
  StringRef L;
  In->next(L);
  if (readFailed(FileName))
    return false;
  Ended = !In->Unended;
  ++LineNo;
  Subst = false;
  if (Join)
    PS += Delim;
  else
    PS.clear();
  PS += L;
  return true;
}

void Sed::flushAppend() {
  for (auto &A : Append) {
    if (A.first == 'a') {
      Out->text(A.second);
      continue;
    }
    if (A.first == 'R') {
      Out->line(A.second, Delim);
      continue;
    }
    std::string E;
    char Buf[32768];
    if (FileRef F = openInput(S, A.second == "/dev/stdin" ? "-" : A.second, &E))
      for (long N; (N = readFD(F->fd(), Buf, sizeof(Buf))) > 0;)
        Out->text(StringRef(Buf, N));
    if (readFailed(A.second))
      break;
  }
  Append.clear();
  if (Unbuffered)
    Out->W.flush();
}

void Sed::writeTo(const std::string &N, StringRef T) {
  auto It = WFiles.find(N);
  SedOutput *W =
      It != WFiles.end() && It->second ? It->second.get() : StdOut.get();
  W->line(T, Delim);
  // Another command may read it, or may have it open.
  bool Failed = bool(W->W.Error);
  W->W.flush();
  if (!Failed && W->W.Error && W != StdOut.get())
    die("couldn't write " + N + ": " + W->W.Error.message(), 4);
}

//===----------------------------------------------------------------------===//
// Running
//===----------------------------------------------------------------------===//

bool Sed::hit(SedAddr &A) {
  switch (A.K) {
  case SedAddr::Line:
    return LineNo == A.N;
  case SedAddr::Last:
    return isLast();
  case SedAddr::Step:
    return A.M ? LineNo >= A.N && (LineNo - A.N) % A.M == 0 : LineNo == A.N;
  case SedAddr::RE:
    return matches(A.P);
  default:
    return true;
  }
}

bool Sed::selected(SedCmd &C) {
  if (C.A1.K == SedAddr::None)
    return true;
  if (C.A2.K == SedAddr::None)
    return hit(C.A1);
  bool Search = C.A2.K == SedAddr::RE || C.A2.K == SedAddr::Last ||
                C.A2.K == SedAddr::Step;
  // N and n can go past a line number.
  if (C.Active) {
    C.Active = Search ? !hit(C.A2) : LineNo < C.End;
    return C.A2.K != SedAddr::Line || LineNo <= C.End;
  }
  if (C.A1.K == SedAddr::Line) {
    if (C.Used || LineNo < C.A1.N)
      return false;
    C.Used = true;
    if (LineNo > C.A1.N && C.A2.K == SedAddr::Line && LineNo > C.A2.N)
      return false;
  } else if (!hit(C.A1)) {
    return false;
  }
  switch (C.A2.K) {
  case SedAddr::RE:
  case SedAddr::Step:
    C.Active = true;
    break;
  case SedAddr::Last:
    C.Active = !isLast();
    break;
  default:
    C.End = C.A2.K == SedAddr::Plus ? LineNo + C.A2.N
            : C.A2.K == SedAddr::Multiple
                ? (C.A2.N ? (LineNo + C.A2.N - 1) / C.A2.N * C.A2.N : LineNo)
                : C.A2.N;
    C.Active = LineNo < C.End;
  }
  return true;
}

bool Sed::substitute(SedCmd &C) {
  if (C.P)
    LastRE = C.P;
  if (!LastRE) {
    die("no previous regular expression", 1);
    return false;
  }
  std::shared_ptr<PosixRegex> P = LastRE;
  StringRef In = PS;
  std::string New;
  size_t Pos = 0, Copied = 0, Count = 0;
  bool Any = false;
  size_t LastEnd = StringRef::npos;
  SmallVector<StringRef, 10> M;
  while (Pos <= In.size() && P->match(In, Pos, &M)) {
    size_t B = M[0].data() - In.data(), E = B + M[0].size();
    // No empty match right behind the one before.
    if (!(B == E && B == LastEnd) && ++Count >= C.Nth) {
      Any = true;
      New += In.slice(Copied, B);
      Copied = E;
      int Case = Piece::Stop, One = Piece::Stop;
      for (const Piece &X : C.To) {
        if (X.K != Piece::Text && X.K != Piece::Group) {
          if (X.K == Piece::UpperOne || X.K == Piece::LowerOne) {
            One = X.K;
          } else {
            Case = X.K;
            One = Piece::Stop;
          }
          continue;
        }
        StringRef T = X.T;
        if (X.K == Piece::Group)
          T = X.N < M.size() ? M[X.N] : StringRef();
        if (Case == Piece::Stop && One == Piece::Stop) {
          New += T;
          continue;
        }
        for (size_t K = 0; K < T.size();) {
          unsigned Ch = decodeChar(T, K);
          int How = One != Piece::Stop ? One : Case;
          One = Piece::Stop;
          if (How == Piece::Upper || How == Piece::UpperOne)
            Ch = upperChar(Ch);
          else if (How == Piece::Lower || How == Piece::LowerOne)
            Ch = lowerChar(Ch);
          encodeChar(Ch, New);
        }
      }
      if (!C.Global)
        break;
    }
    LastEnd = E;
    Pos = E;
    if (B == E) {
      if (Pos >= In.size())
        break;
      decodeChar(In, Pos);
    }
  }
  if (!Any)
    return false;
  New += In.substr(Copied);
  PS = std::move(New);
  return true;
}

/// The unambiguous form that l prints.
static std::string visible(StringRef T, size_t Width) {
  std::string Out, Line;
  auto Put = [&](StringRef X) {
    if (Width > 1 && Line.size() + X.size() > Width - 1) {
      Out += Line + "\\\n";
      Line.clear();
    }
    Line += X;
  };
  for (unsigned char C : T) {
    size_t K = StringRef("\\\a\b\f\n\r\t\v").find(static_cast<char>(C));
    if (K != StringRef::npos) {
      Put(std::string("\\") + "\\abfnrtv"[K]);
    } else if (isPrint(C)) {
      Put(std::string(1, static_cast<char>(C)));
    } else {
      char Buf[8];
      snprintf(Buf, sizeof(Buf), "\\%03o", C);
      Put(Buf);
    }
  }
  return Out + Line + "$";
}

int Sed::lines() {
  bool Restart = false;
  while (Out->W.ok() && (Restart || readLine(false))) {
    Restart = false;
    bool Delete = false;
    for (size_t PC = 0; PC < Cmds.size() && !Delete;) {
      SedCmd &C = Cmds[PC];
      bool Hit = selected(C) != C.Negate;
      if (Fatal)
        return RC;
      if (!Hit) {
        PC = C.C == '{' ? C.Jump : PC + 1;
        continue;
      }
      ++PC;
      switch (C.C) {
      case '=':
        Out->text(std::to_string(LineNo) + "\n");
        break;
      case 'F':
        Out->text(FileName + "\n");
        break;
      case 'a':
      case 'r':
        Append.push_back({C.C, C.Text});
        break;
      case 'R': {
        auto &R = RFiles[C.Text];
        std::string Err;
        if (!R)
          R = std::make_unique<LineReader>(
              openInput(S, C.Text == "/dev/stdin" ? "-" : C.Text, &Err),
              nullptr, Delim);
        if (StringRef L; R->next(L))
          Append.push_back({'R', L.str()});
        readFailed(C.Text);
        break;
      }
      case 'i':
        Out->text(C.Text);
        break;
      case 'c':
        if (C.A2.K == SedAddr::None || !C.Active || C.Negate)
          Out->text(C.Text);
        Delete = true;
        break;
      case 'b':
        PC = C.Jump;
        break;
      case 't':
      case 'T':
        if (Subst == (C.C == 't'))
          PC = C.Jump;
        Subst = false;
        break;
      case 'd':
        Delete = true;
        break;
      case 'D': {
        size_t E = PS.find(Delim);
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
        PS += Delim + Hold;
        break;
      case 'h':
        Hold = PS;
        break;
      case 'H':
        Hold += Delim + PS;
        break;
      case 'x':
        std::swap(PS, Hold);
        break;
      case 'z':
        PS.clear();
        break;
      case 'l':
        Out->text(visible(PS, 70) + "\n");
        break;
      case 'n':
      case 'N':
        // Without another line, both end the script (and the file, if each is
        // edited on its own).
        if (isLast()) {
          if (!Quiet && !Fatal)
            print();
          Delete = true;
          break;
        }
        if (C.C == 'n' && !Quiet)
          print();
        flushAppend();
        readLine(C.C == 'N');
        break;
      case 'p':
        print();
        break;
      case 'P':
        Out->line(StringRef(PS).split(Delim).first, Delim);
        break;
      case 'q':
      case 'Q':
        if (C.C == 'q') {
          if (!Quiet)
            print();
          flushAppend();
        }
        return C.Exit;
      case 'w':
        writeTo(C.Text, PS);
        break;
      case 'W':
        writeTo(C.Text, StringRef(PS).split(Delim).first);
        break;
      case 'y': {
        std::string New;
        for (size_t K = 0; K < PS.size();) {
          unsigned Ch = decodeChar(PS, K);
          auto It = C.Map.find(Ch);
          encodeChar(It == C.Map.end() ? Ch : It->second, New);
        }
        PS = std::move(New);
        break;
      }
      case 's':
        if (!substitute(C))
          break;
        Subst = true;
        if (C.Print)
          print();
        if (!C.Text.empty())
          writeTo(C.Text, PS);
        break;
      }
      if (Fatal)
        return RC;
    }
    if (!Quiet && !Delete)
      print();
    flushAppend();
  }
  return Fatal ? RC : -1;
}

int Sed::run(const Strings &L) {
  if (!finish())
    return 1;
  Files = L;
  if (Files.empty())
    Files.push_back("-");
  StdOut = std::make_unique<SedOutput>(S);
  Out = StdOut.get();
  int Exit = -1;
  if (!Separate) {
    startRanges();
    Exit = lines();
    return Exit > 0 ? Exit : RC;
  }
  while (Exit < 0 && open()) {
    // Each file is one on its own.  What R has taken from a pipe is gone.
    LineNo = 0;
    Hold.clear();
    startRanges();
    std::unique_ptr<LineReader> Std = std::move(RFiles["/dev/stdin"]);
    RFiles.clear();
    RFiles["/dev/stdin"] = std::move(Std);
    if (!InPlace) {
      Exit = lines();
      continue;
    }
    std::string P = S.path(FileName);
    if (FileName == "-" || !sys::fs::is_regular_file(P)) {
      RC = S.fail("sed", "couldn't edit " + FileName + ": not a regular file",
                  4);
      continue;
    }
    // The file itself changes only once the new one is complete.
    std::string Err, Tmp;
    FileRef F = openTemporary(P, Tmp, &Err, S.Umask);
    if (!F)
      return S.fail("sed", "couldn't open temporary file " + Tmp + ": " + Err,
                    4);
    SedOutput New(F);
    Out = &New;
    Exit = lines();
    Out = StdOut.get();
    New.W.flush();
    std::error_code EC = New.W.Error;
    F.reset();
    In.reset();
    if (Fatal) { // the file stays as it was
      sys::fs::remove(Tmp);
      return RC;
    }
    if (!EC)
      if (auto Perm = sys::fs::getPermissions(P))
        sys::fs::setPermissions(Tmp, *Perm);
    if (!EC && !Suffix.empty()) {
      // "*" in the suffix is the name of the file.
      auto [Dir, Base] = StringRef(P).rsplit('/');
      std::string To = P + Suffix;
      if (StringRef(Suffix).contains('*')) {
        To.clear();
        for (char C : Suffix)
          To += C == '*' ? Base.str() : std::string(1, C);
        if (!StringRef(To).contains('/'))
          To = (Dir + "/" + To).str();
        To = S.path(To);
      }
      EC = sys::fs::rename(P, To);
    }
    if (!EC)
      EC = sys::fs::rename(Tmp, P);
    if (EC) {
      sys::fs::remove(Tmp);
      return S.fail("sed", "couldn't write " + FileName + ": " + EC.message(),
                    4);
    }
  }
  return Exit > 0 ? Exit : RC;
}

int doSed(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "nErse:f:uzi::",
               {{"quiet", 'n'},
                {"silent", 'n'},
                {"expression", 'e'},
                {"file", 'f'},
                {"regexp-extended", 'E'},
                {"separate", 's'},
                {"unbuffered", 'u'},
                {"null-data", 'z'},
                {"in-place", 'i'}}))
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
  Sed X(S);
  if (O.has('E') || O.has('r'))
    X.Flags |= PosixRegex::Extended;
  if (byteLocale(S))
    X.Flags |= PosixRegex::Bytes;
  X.Quiet = O.has('n');
  X.InPlace = O.has('i');
  X.Suffix = O.value('i').str();
  X.Separate = O.has('s') || O.has('i');
  X.Unbuffered = O.has('u');
  if (O.has('z'))
    X.Delim = '\0';
  if (!X.parse(Script))
    return 1;
  return X.run(O.Rest);
}

} // namespace gmake
