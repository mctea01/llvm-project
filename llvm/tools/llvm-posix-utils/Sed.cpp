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
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include <map>
#include <optional>
#ifndef _WIN32
#include <unistd.h>
#endif
#ifdef __linux__
#include <sys/xattr.h>
#endif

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
  unsigned MaxGroup = 0;            // the highest group in To
  std::map<unsigned, unsigned> Map; // y
  bool Global = false, Print = false, Same = false;
  size_t Nth = 1;
  size_t Jump = 0; // b, t, T, and the end of a block
  int Exit = 0;
  std::optional<size_t> Width; // l
  // The state of a range.  One that starts at a line number starts only once.
  enum { Waiting, Open, Over } Range = Waiting;
  size_t End = 0; // the last line, for ADDR,+N and ADDR,~N

  bool isRange() const { return A2.K != SedAddr::None; }
  /// "0,/RE/" looks for its end from the first line on.
  bool isOpenAtStart() const {
    return isRange() && A1.K == SedAddr::Line && A1.N == 0;
  }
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

  unsigned Flags = PosixRegex::Escapes | PosixRegex::Strict;
  bool Quiet = false, InPlace = false, Separate = false, Unbuffered = false;
  bool Sandbox = false, FollowLinks = false;
  char Delim = '\n';
  size_t Width = 70; // where l folds lines, or 0
  std::string Suffix;
  int BadScript = 1; // the exit status when parsing fails

private:
  ShellState &S;
  std::vector<SedCmd> Cmds;
  std::map<std::string, size_t> Labels;
  std::vector<size_t> Blocks;
  std::map<std::string, std::unique_ptr<SedOutput>> WFiles;
  std::map<std::string, std::shared_ptr<LineReader>> RFiles;
  std::shared_ptr<PosixRegex> LastRE;
  // The input.
  Strings Files;
  size_t NextFile = 0;
  std::shared_ptr<LineReader> In, StdIn;
  FileRef Edited; // the file that -i reads
  std::string FileName;
  int RC = 0;
  int Fatal = 0; // not 0: the exit status of an error that ends all
  size_t LineNo = 0;
  // The two spaces, and whether what is in them ends with a newline.
  std::string PS, Hold;
  bool Ended = true, HoldEnded = true;
  bool Subst = false; // for t: s changed something since the last line was read
  SedOutput *Out = nullptr;
  std::unique_ptr<SedOutput> StdOut;
  std::vector<std::pair<char, std::string>> Append; // a or r

  bool error(const Twine &M) {
    S.fail("sed", ("-e expression #1: " + M).str());
    return false;
  }
  bool delimited(StringRef T, char D, size_t &I, std::string &R);
  enum class Escape { None, Done, Bad };
  static Escape escape(StringRef T, size_t &I, std::string &R);
  static bool characters(StringRef T, char D, size_t &I, std::string &R);
  bool regex(StringRef T, unsigned More, std::shared_ptr<PosixRegex> &P);
  bool address(StringRef T, size_t &I, SedAddr &A);
  bool replacement(StringRef T, SedCmd &C);
  bool openW(const std::string &N);
  bool sandboxed() {
    return Sandbox && !error("commands that use other files are not allowed");
  }
  bool finish();

  // A character is a byte with LC_ALL=C.
  unsigned nextChar(StringRef T, size_t &I) const {
    return Flags & PosixRegex::Bytes ? static_cast<unsigned char>(T[I++])
                                     : decodeChar(T, I);
  }
  void addChar(unsigned C, std::string &To) const {
    if (Flags & PosixRegex::Bytes)
      To += static_cast<char>(C);
    else
      encodeChar(C, To);
  }
  bool fatal(const Twine &M, int Status) {
    Fatal = S.fail("sed", M.str(), Status);
    return false;
  }
  /// The expression to use for P; null after an error.
  PosixRegex *lastUsed(const std::shared_ptr<PosixRegex> &P) {
    if (P)
      LastRE = P;
    if (!LastRE)
      fatal("no previous regular expression", 1);
    return LastRE.get();
  }

  std::shared_ptr<LineReader> standardInput();
  bool followLinks();
  bool open();
  bool readFailed(const LineReader &R, StringRef Name);
  bool isLast();
  bool readLine(bool Join);
  void print() { Out->line(PS, Delim, Ended); }
  void printFirst(SedOutput &To);
  void insert(StringRef Text);
  void flushAppend();
  SedOutput &file(const std::string &N) { return *WFiles.find(N)->second; }
  bool written(const std::string &N);
  bool hit(const SedAddr &A);
  bool startsRange(SedCmd &C);
  bool endsRange(const SedCmd &C);
  bool selected(SedCmd &C);
  bool substitute(SedCmd &C);
  /// Forgets what must not go from one file to the next with -s and -i.
  void startInput();
  std::error_code backupName(std::string &To);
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
    if (T[I] == '\n')
      return false;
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

/// Adds the character that \a, \f, \r, \t, \v, \cX, \dNNN, \oNNN or \xHH stands
/// for.  I is at the letter, and behind the escape afterwards.
Sed::Escape Sed::escape(StringRef T, size_t &I, std::string &R) {
  char D = T[I];
  size_t K = StringRef("afrtv").find(D);
  if (K != StringRef::npos) {
    R += "\a\f\r\t\v"[K];
    ++I;
    return Escape::Done;
  }
  if (D == 'c') {
    // A backslash is written as two here, too.
    if (++I == T.size() || (T[I] == '\\' && !T.substr(I).starts_with("\\\\")))
      return Escape::Bad;
    R += static_cast<char>(toUpper(T[I]) ^ 0x40);
    I += T[I] == '\\' ? 2 : 1;
    return Escape::Done;
  }
  unsigned Radix = D == 'x' ? 16 : D == 'd' ? 10 : D == 'o' ? 8 : 0, V;
  size_t E = I + 1, Max = D == 'x' ? 2 : 3;
  while (E < T.size() && E - I - 1 < Max && hexDigitValue(T[E]) < Radix)
    ++E;
  if (!Radix || T.slice(I + 1, E).getAsInteger(Radix, V))
    return Escape::None;
  R += static_cast<char>(V);
  I = E;
  return Escape::Done;
}

/// Reads one of the strings of y up to the delimiter.
bool Sed::characters(StringRef T, char D, size_t &I, std::string &R) {
  while (I < T.size() && T[I] != D && T[I] != '\n') {
    if (T[I] != '\\' || I + 1 == T.size()) {
      R += T[I++];
      continue;
    }
    ++I;
    if (T[I] != D) {
      if (T[I] == 'n') {
        R += '\n';
        ++I;
        continue;
      }
      Escape E = escape(T, I, R);
      if (E == Escape::Bad)
        return false;
      if (E == Escape::Done)
        continue;
    }
    R += T[I++];
  }
  return I < T.size() && T[I++] == D;
}

bool Sed::regex(StringRef T, unsigned More, std::shared_ptr<PosixRegex> &P) {
  if (T.empty()) {
    if (More)
      return error("cannot specify modifiers on empty regexp");
    P = nullptr;
    return true;
  }
  // The characters that escapes stand for are part of the expression as if they
  // were written there: "\x5e" is an anchor, and "\^" is not.
  std::string R, Err;
  for (size_t I = 0; I < T.size();) {
    if (T[I] != '\\' || I + 1 == T.size()) {
      R += T[I++];
      continue;
    }
    ++I;
    Escape E = escape(T, I, R);
    if (E == Escape::Bad)
      return error("invalid use of \\c");
    if (E == Escape::None) {
      R += '\\';
      R += T[I++];
    }
  }
  P = PosixRegex::compile(R, Flags | More, &Err);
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
  if (isDigit(T[I])) {
    A.K = SedAddr::Line;
    A.N = Num();
    Space();
    if (I < T.size() && T[I] == '~') {
      ++I;
      Space();
      A.M = Num();
      // "N~0" is line N.
      if (A.M)
        A.K = SedAddr::Step;
    }
  } else if (T[I] == '$') {
    A.K = SedAddr::Last;
    ++I;
  } else if (T[I] == '+' || T[I] == '~') {
    A.K = T[I++] == '+' ? SedAddr::Plus : SedAddr::Multiple;
    Space();
    A.N = Num();
  } else if (T[I] == '/' || T[I] == '\\') {
    char D = '/';
    if (T[I] == '\\' && ++I >= T.size())
      return error("unexpected end of the script");
    D = T[I++];
    std::string R;
    if (D == '\n' || !delimited(T, D, I, R))
      return error("unterminated address regex");
    unsigned More = 0;
    for (Space(); I < T.size() && (T[I] == 'I' || T[I] == 'M'); Space())
      More |= T[I++] == 'I' ? PosixRegex::IgnoreCase : PosixRegex::Multiline;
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
      C.MaxGroup = std::max<unsigned>(C.MaxGroup, D - '0');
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
    case 'a':
    case 'f':
    case 'r':
    case 't':
    case 'v':
    case 'c':
    case 'd':
    case 'o':
    case 'x': {
      std::string R;
      Escape E = escape(T, I, R);
      if (E == Escape::Bad)
        return error("invalid use of \\c");
      if (E == Escape::Done) {
        Text(R);
        --I;
      } else {
        Text(T.substr(I, 1));
      }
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
  if (W)
    return true;
  if (N == "/dev/stdout") {
    W = std::make_unique<SedOutput>(S);
    return true;
  }
  std::string Err;
  FileRef F =
      N == "/dev/stderr" ? fdOf(S, 2) : S.open(N, OpenMode::Write, &Err);
  if (!F) {
    BadScript = S.fail("sed", "couldn't open file " + N + ": " + Err, 4);
    return false;
  }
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
      if (I == 0 && T.starts_with("#n"))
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
      if (C.Negate)
        return error("multiple `!'s");
      C.Negate = true;
      ++I;
      Space();
    }
    if (I >= T.size())
      return error("missing command");
    C.C = T[I++];
    // A label ends at a space, too.
    auto Label = [&](StringRef Ends) {
      Space();
      size_t E = std::min(T.find_first_of(Ends, I), T.size());
      std::string L = T.slice(I, E).str();
      I = E;
      return L;
    };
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
      std::string L = Label(" \t\r\n;}");
      if (L.empty())
        return error("\":\" lacks a label");
      Labels[L] = Cmds.size();
      continue;
    }
    case 'b':
    case 't':
    case 'T':
      Space();
      if (I < T.size() && T[I] == '#')
        break;
      C.Text = Label(" \t\r\n;}");
      Cmds.push_back(std::move(C));
      continue;
    case 'a':
    case 'i':
    case 'c': {
      Space();
      if (I >= T.size())
        return error("expected \\ after `a', `c' or `i'");
      if (T[I] == '\\') {
        // Without a line for the text, there is none, not even an empty one.
        if (++I >= T.size())
          break;
        if (T[I] == '\n')
          ++I; // and "a\  text" keeps its spaces
      }
      while (I < T.size() && T[I] != '\n') {
        if (T[I] == '\\') {
          // The script ends where a line should follow.
          if (I + 1 == T.size()) {
            ++I;
            break;
          }
          if (T[++I] == 'n') {
            C.Text += '\n';
            ++I;
            continue;
          }
          size_t Next = I;
          if (escape(T, Next, C.Text) == Escape::Done) {
            I = Next;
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
      if (sandboxed())
        return false;
      if (toLower(C.C) == 'w' && !openW(C.Text))
        return false;
      break;
    }
    case 's':
    case 'y': {
      char D = I < T.size() ? T[I++] : '\n';
      std::string RE, To;
      if (C.C == 'y') {
        std::string From;
        if (D == '\n' || D == '\\' || !characters(T, D, I, From) ||
            !characters(T, D, I, To))
          return error("unterminated `y' command");
        size_t A = 0, B = 0;
        while (A < From.size() && B < To.size()) {
          unsigned Ch = nextChar(From, A);
          C.Map.try_emplace(Ch, nextChar(To, B));
        }
        if (A < From.size() || B < To.size())
          return error("strings for `y' command are different lengths");
        break;
      }
      if (D == '\n' || D == '\\' || !delimited(T, D, I, RE))
        return error("unterminated `s' command");
      // The text keeps its escapes, but "\D" is D.
      bool Closed = false;
      while (I < T.size() && !Closed) {
        if (T[I] == D) {
          Closed = true;
          ++I;
        } else if (T[I] == '\\' && I + 1 < T.size()) {
          if (T[I + 1] == D && D != '&')
            To += D;
          else
            To += T.substr(I, 2);
          I += 2;
        } else if (T[I] == '\n') {
          break;
        } else {
          To += T[I++];
        }
      }
      if (!Closed)
        return error("unterminated `s' command");
      unsigned More = 0;
      bool HasNth = false;
      for (bool Go = true; Go && I < T.size();) {
        switch (T[I]) {
        case 'g':
        case 'p': {
          bool &Flag = T[I] == 'g' ? C.Global : C.Print;
          if (Flag)
            return error("multiple `" + Twine(T[I]) +
                         "' options to `s' command");
          Flag = true;
          break;
        }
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
          if (sandboxed() || !openW(C.Text))
            return false;
          Go = false;
          continue;
        }
        case ' ':
        case '\t':
          break;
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
          if (HasNth)
            return error("multiple number options to `s' command");
          HasNth = true;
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
    case 'l': {
      Space();
      size_t E = I, N;
      while (E < T.size() && isDigit(T[E]))
        ++E;
      if (E > I)
        C.Width = T.slice(I, E).getAsInteger(10, N) ? 0 : N;
      I = E;
      break;
    }
    case 'v': {
      // What version of GNU sed the script needs.
      std::string Needed = Label(" \t\r\n;}");
      StringRef V = Needed;
      constexpr unsigned Known[] = {4, 9, 0};
      int Newer = 0;
      for (unsigned K : Known) {
        auto [First, Rest] = V.split('.');
        unsigned N = 0;
        if (!First.empty() && First.getAsInteger(10, N))
          Newer = 1;
        if (!Newer)
          Newer = N > K ? 1 : N < K ? -1 : 0;
        V = Rest;
      }
      if (Newer > 0)
        return error("the script needs a newer version of sed");
      continue;
    }
    case '=':
    case 'd':
    case 'D':
    case 'F':
    case 'g':
    case 'G':
    case 'h':
    case 'H':
    case 'n':
    case 'N':
    case 'p':
    case 'P':
    case 'x':
    case 'z':
      break;
    default:
      return error(
          (C.C == 'e' ? "unsupported command: `" : "unknown command: `") +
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
      if (It == Labels.end()) {
        BadScript = 4;
        return error("can't find label for jump to `" + C.Text + "'");
      }
      C.Jump = It->second;
    }
  return true;
}

//===----------------------------------------------------------------------===//
// Input
//===----------------------------------------------------------------------===//

std::shared_ptr<LineReader> Sed::standardInput() {
  // Both "-" and "R /dev/stdin" take lines from it.
  if (!StdIn)
    StdIn = std::make_shared<LineReader>(openInput(S, "-", nullptr), &StdOut->W,
                                         Delim);
  return StdIn;
}

/// Replaces FileName by what it leads to.
bool Sed::followLinks() {
  std::string First = FileName;
  for (int Links = 0; isLink(S.path(FileName)); ++Links) {
    SmallString<128> To;
    std::error_code EC =
        Links == 40
            ? std::make_error_code(std::errc::too_many_symbolic_link_levels)
            : sys::fs::readlink(S.path(FileName), To);
    if (!EC && !sys::path::is_absolute(To)) {
      size_t Dir = FileName.size() - sys::path::filename(FileName).size();
      To.insert(To.begin(), FileName.begin(), FileName.begin() + Dir);
    }
    if (!EC && !fileExists(S.path(std::string(To))))
      EC = std::make_error_code(std::errc::no_such_file_or_directory);
    if (EC)
      return fatal("couldn't follow the link " + First + ": " + EC.message(),
                   4);
    FileName = std::string(To);
  }
  return true;
}

/// Opens the next file that can be read.
bool Sed::open() {
  In.reset();
  while (NextFile < Files.size()) {
    FileName = Files[NextFile++];
    if (FileName == "-" && !InPlace) {
      In = standardInput();
      return true;
    }
    if (FollowLinks && !followLinks())
      return false;
    std::string P = S.path(FileName), Err;
    if (InPlace && fileExists(P, /*Follow=*/true) &&
        !sys::fs::is_regular_file(P))
      return fatal("couldn't edit " + FileName + ": not a regular file", 4);
    if (sys::fs::is_directory(P))
      return fatal("error reading " + FileName + ": Is a directory", 4);
    FileRef F = S.open(FileName, OpenMode::Read, &Err);
    if (!F) {
      RC = S.fail("sed", "can't read " + FileName + ": " + Err, 2);
      continue;
    }
    In = std::make_shared<LineReader>(F, &StdOut->W, Delim);
    if (InPlace)
      Edited = F;
    return true;
  }
  return false;
}

/// Part of a file must not pass for all of it.
bool Sed::readFailed(const LineReader &R, StringRef Name) {
  if (!R.Error)
    return false;
  fatal("error reading " + (Name == "-" ? "stdin" : Name) + ": " +
            R.Error.message(),
        4);
  return true;
}

/// Also true after an error, which sets Fatal.
bool Sed::isLast() {
  while (!In || !In->more())
    if ((In && readFailed(*In, FileName)) || Separate || !open())
      return true;
  return false;
}

bool Sed::readLine(bool Join) {
  if (isLast())
    return false;
  StringRef L;
  In->next(L);
  if (readFailed(*In, FileName))
    return false;
  Ended = !In->Unended;
  Subst = false;
  ++LineNo;
  if (Join)
    PS += Delim;
  else
    PS.clear();
  PS += L;
  return true;
}

/// Prints the pattern space up to the first newline.
void Sed::printFirst(SedOutput &To) {
  StringRef L = StringRef(PS).split(Delim).first;
  To.line(L, Delim, Ended || L.size() < PS.size());
}

/// Prints the text of i or c.
void Sed::insert(StringRef Text) {
  if (Text.consume_back("\n"))
    Out->line(Text, Delim);
}

void Sed::flushAppend() {
  for (auto &A : Append) {
    std::string T, E;
    if (A.first == 'r')
      slurp(S,
            A.second == "/dev/stdin" ? "-"
            : A.second == "-"        ? "./-"
                                     : A.second,
            T, &E);
    else
      T = A.second;
    Out->text(T);
  }
  Append.clear();
  if (Unbuffered)
    Out->W.flush();
}

/// Checks what was written to a file of w.
bool Sed::written(const std::string &N) {
  // Another command may read it, or may have it open.
  Writer &W = file(N).W;
  W.flush();
  return !W.Error ||
         fatal("couldn't write to " + N + ": " + W.Error.message(), 4);
}

//===----------------------------------------------------------------------===//
// Running
//===----------------------------------------------------------------------===//

bool Sed::hit(const SedAddr &A) {
  switch (A.K) {
  case SedAddr::Line:
    return LineNo == A.N;
  case SedAddr::Last:
    return isLast();
  case SedAddr::Step:
    return LineNo >= A.N && (LineNo - A.N) % A.M == 0;
  case SedAddr::RE: {
    PosixRegex *RE = lastUsed(A.P);
    return RE && RE->match(PS);
  }
  default:
    return true;
  }
}

/// Whether a range that is not open starts here.
bool Sed::startsRange(SedCmd &C) {
  if (C.A1.K == SedAddr::Line) {
    // n and N may have taken the line that the range should start with; what is
    // left of the range still counts.
    if (C.Range == SedCmd::Over || LineNo < C.A1.N ||
        (LineNo > C.A1.N && C.A2.K == SedAddr::Line && LineNo > C.A2.N))
      return false;
  } else if (!hit(C.A1)) {
    return false;
  }
  if (C.A2.K == SedAddr::Plus)
    C.End = LineNo + std::min(C.A2.N, SIZE_MAX - LineNo);
  else if (C.A2.K == SedAddr::Multiple) // always one after this line
    C.End = C.A2.N ? (LineNo / C.A2.N + 1) * C.A2.N : LineNo;
  return true;
}

/// Whether this line is the last one of an open range.
bool Sed::endsRange(const SedCmd &C) {
  switch (C.A2.K) {
  case SedAddr::Line:
    return LineNo >= C.A2.N;
  case SedAddr::Plus:
  case SedAddr::Multiple:
    return LineNo >= C.End;
  default:
    return hit(C.A2);
  }
}

bool Sed::selected(SedCmd &C) {
  if (!C.isRange())
    return hit(C.A1);
  bool Starts = C.Range != SedCmd::Open;
  if (Starts && !startsRange(C))
    return false;
  // An expression is not tried on the line that starts the range.
  bool Ends = !(Starts && C.A2.K == SedAddr::RE) && endsRange(C);
  if (!Ends)
    C.Range = SedCmd::Open;
  else
    C.Range = C.A1.K == SedAddr::Line ? SedCmd::Over : SedCmd::Waiting;
  // Once n or N went past the line that a number names, the range is over.
  return Starts || C.A2.K != SedAddr::Line || LineNo <= C.A2.N;
}

bool Sed::substitute(SedCmd &C) {
  PosixRegex *P = lastUsed(C.P);
  if (!P)
    return false;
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
      if (C.MaxGroup > P->groups())
        return fatal("invalid reference \\" + Twine(C.MaxGroup) +
                         " on `s' command's RHS",
                     1);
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
          unsigned Ch = nextChar(T, K);
          int How = One != Piece::Stop ? One : Case;
          One = Piece::Stop;
          bool Letter = Ch < 0x80 || !(Flags & PosixRegex::Bytes);
          if (Letter && (How == Piece::Upper || How == Piece::UpperOne))
            Ch = upperChar(Ch);
          else if (Letter && (How == Piece::Lower || How == Piece::LowerOne))
            Ch = lowerChar(Ch);
          addChar(Ch, New);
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
      nextChar(In, Pos);
    }
  }
  if (!Any)
    return false;
  New += In.substr(Copied);
  PS = std::move(New);
  return true;
}

/// The unambiguous form that l prints.
static std::string visible(StringRef T, size_t Width, char Delim) {
  std::string Out, Line;
  auto Put = [&](StringRef X) {
    if (Width && Line.size() + X.size() > Width - 1) {
      Out += Line + "\\" + Delim;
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

void Sed::startInput() {
  LineNo = 0;
  Hold.clear();
  for (SedCmd &C : Cmds)
    C.Range = C.isOpenAtStart() ? SedCmd::Open : SedCmd::Waiting;
  // R starts again with the first line of a file.
  for (auto &[Name, R] : RFiles)
    if (Name != "/dev/stdin" && sys::fs::is_regular_file(S.path(Name)))
      R->restart();
}

int Sed::lines() {
  startInput();
  bool Restart = false;
  while (Out->W.ok() && (Restart || readLine(false))) {
    Restart = false;
    bool Delete = false;
    for (size_t PC = 0; PC < Cmds.size() && !Delete;) {
      SedCmd &C = Cmds[PC];
      bool Selected = selected(C);
      if (Fatal)
        return Fatal;
      if (Selected == C.Negate) {
        PC = C.C == '{' ? C.Jump : PC + 1;
        continue;
      }
      ++PC;
      switch (C.C) {
      case '=':
        Out->line(std::to_string(LineNo), Delim);
        break;
      case 'F':
        Out->line(FileName, Delim);
        break;
      case 'a':
      case 'r':
        Append.push_back({C.C, C.Text});
        break;
      case 'R': {
        auto &R = RFiles[C.Text];
        if (!R && C.Text == "/dev/stdin")
          R = standardInput();
        if (!R) {
          std::string Err;
          if (sys::fs::is_directory(S.path(C.Text)))
            return fatal("error reading " + C.Text + ": Is a directory", 4),
                   Fatal;
          R = std::make_shared<LineReader>(S.open(C.Text, OpenMode::Read, &Err),
                                           nullptr, Delim);
        }
        StringRef L;
        bool Have = R->next(L);
        if (readFailed(*R, C.Text))
          return Fatal;
        if (Have)
          Append.push_back(
              {C.C, L.str() + (R->Unended ? "" : std::string(1, Delim))});
        break;
      }
      case 'i':
        insert(C.Text);
        break;
      case 'c':
        if (C.Range != SedCmd::Open || C.Negate)
          insert(C.Text);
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
        Ended = HoldEnded;
        break;
      case 'G':
        PS += Delim + Hold;
        Ended = HoldEnded;
        break;
      case 'h':
        Hold = PS;
        HoldEnded = Ended;
        break;
      case 'H':
        Hold += Delim + PS;
        HoldEnded = Ended;
        break;
      case 'x':
        std::swap(PS, Hold);
        std::swap(Ended, HoldEnded);
        break;
      case 'z':
        PS.clear();
        break;
      case 'l':
        Out->line(visible(PS, C.Width.value_or(Width), Delim), Delim);
        break;
      case 'n':
      case 'N':
        // Without another line, both end the script (and the file, if each is
        // edited on its own).
        if (isLast()) {
          if (Fatal)
            return Fatal;
          if (!Quiet)
            print();
          Delete = true;
          break;
        }
        if (C.C == 'n' && !Quiet)
          print();
        flushAppend();
        if (!readLine(C.C == 'N'))
          return Fatal;
        break;
      case 'p':
        print();
        break;
      case 'P':
        printFirst(*Out);
        break;
      case 'q':
      case 'Q':
        if (C.C == 'q') {
          if (!Quiet)
            print();
          Out->text(""); // the last line gets its newline
          flushAppend();
        }
        return C.Exit;
      case 'w':
      case 'W':
        // It may be the standard output.
        StdOut->W.flush();
        if (C.C == 'w')
          file(C.Text).line(PS, Delim, Ended);
        else
          printFirst(file(C.Text));
        if (!written(C.Text))
          return Fatal;
        break;
      case 'y': {
        std::string New;
        for (size_t K = 0; K < PS.size();) {
          unsigned Ch = nextChar(PS, K);
          auto It = C.Map.find(Ch);
          addChar(It == C.Map.end() ? Ch : It->second, New);
        }
        PS = std::move(New);
        break;
      }
      case 's':
        if (!substitute(C)) {
          if (Fatal)
            return Fatal;
          break;
        }
        Subst = true;
        if (C.Print)
          print();
        if (!C.Text.empty()) {
          StdOut->W.flush();
          file(C.Text).line(PS, Delim, Ended);
          if (!written(C.Text))
            return Fatal;
        }
        break;
      }
    }
    if (!Quiet && !Delete)
      print();
    // Without a new line to read, D goes on before the text of a and r.
    if (!Restart)
      flushAppend();
  }
  return Fatal ? Fatal : -1;
}

#ifndef _WIN32
/// Gives a new file, which only its owner can use so far, the owner, the group
/// and the permissions of another one, as far as this user may do that.  Both
/// are open, as their names could mean other files by now.
static void keepAccess(int From, int To) {
  sys::fs::file_status St;
  if (sys::fs::status(From, St))
    return;
  // The owner goes first: a program of someone else must not run as this user.
  bool Same = ::fchown(To, St.getUser(), St.getGroup()) == 0;
  if (!Same && ::fchown(To, -1, St.getGroup()))
    (void)0; // the group of this user, then
  // Only root passes on the right to run as the owner or the group.  Where the
  // group can't run the file, the bit for that means something else.
  unsigned Mode = St.permissions();
  if (!Same || ::geteuid() != 0)
    Mode &= Mode & 010 ? ~06000 : ~04000;
#ifdef __linux__
  // With a list of who may do what, the group's permissions are only its limit.
  // The new file may have got one from the directory.
  const char *List = "system.posix_acl_access";
  std::string Value(std::max<ssize_t>(::fgetxattr(From, List, nullptr, 0), 0),
                    '\0');
  if (Value.empty())
    ::fremovexattr(To, List);
  else if (::fgetxattr(From, List, Value.data(), Value.size()) !=
               static_cast<ssize_t>(Value.size()) ||
           ::fsetxattr(To, List, Value.data(), Value.size(), 0))
    Mode &= ~070;
#endif
  if (sys::fs::setPermissions(To, static_cast<sys::fs::perms>(Mode)))
    sys::fs::setPermissions(To, static_cast<sys::fs::perms>(Mode & 0777));
}
#endif

/// Sets To to the path that -i renames the file to.
std::error_code Sed::backupName(std::string &To) {
  if (!StringRef(Suffix).contains('*')) {
    To = S.path(FileName + Suffix);
    return std::error_code();
  }
  // "*" is the name as it was given, with its directories.
  std::string Name;
  for (char C : Suffix) {
    if (C != '*') {
      Name += C;
      continue;
    }
#ifdef _WIN32
    // Behind other text, a drive letter would name a stream of a file.
    if (!Name.empty() && StringRef(FileName).contains(':'))
      return std::make_error_code(std::errc::invalid_argument);
#endif
    Name += FileName;
  }
  To = S.path(Name);
  return std::error_code();
}

int Sed::run(const Strings &L) {
  if (!finish())
    return BadScript;
  Files = L;
  if (Files.empty() && InPlace)
    return S.fail("sed", "no input files", 4);
  if (Files.empty())
    Files.push_back("-");
  StdOut = std::make_unique<SedOutput>(S);
  Out = StdOut.get();
  int Exit = -1;
  if (!Separate)
    Exit = lines();
  while (Separate && Exit < 0 && open()) {
    if (!InPlace) {
      Exit = lines();
      continue;
    }
    std::string P = S.path(FileName);
    // The file itself changes only once the new one is complete.
    std::string Err, Tmp;
    FileRef F = openTemporary(P, Tmp, &Err, 077);
    if (!F)
      return S.fail("sed", "couldn't open temporary file " + Tmp + ": " + Err,
                    4);
    SedOutput New(F);
    Out = &New;
    Exit = lines();
    Out = StdOut.get();
    New.W.flush();
    std::error_code EC = New.W.Error;
#ifndef _WIN32
    if (!EC && !Fatal)
      keepAccess(Edited->fd(), F->fd());
#endif
    F.reset();
    In.reset();
    Edited.reset();
    if (Fatal) {
      sys::fs::remove(Tmp);
      return Fatal;
    }
#ifdef _WIN32
    if (!EC)
      if (auto Perm = sys::fs::getPermissions(P))
        sys::fs::setPermissions(Tmp, *Perm);
#endif
    std::string Backup;
    if (!EC && !Suffix.empty()) {
      EC = backupName(Backup);
      if (!EC)
        EC = sys::fs::rename(P, Backup);
      if (EC) {
        sys::fs::remove(Tmp);
        return S.fail("sed", "cannot rename " + FileName + ": " + EC.message(),
                      4);
      }
    }
    if (!EC)
      EC = sys::fs::rename(Tmp, P);
    if (EC) {
      sys::fs::remove(Tmp);
      // Better no backup than no file.
      if (!Backup.empty() && !fileExists(P))
        sys::fs::rename(Backup, P);
      return S.fail("sed", "couldn't write " + FileName + ": " + EC.message(),
                    4);
    }
  }
  // A file that could not be read matters more than the status of q.
  return Fatal ? Fatal : RC || Exit < 0 ? RC : Exit;
}

int doSed(ShellState &S, const Strings &Args) {
  Options O;
  // The long options without a short one have a letter that is not in the list.
  if (!O.parse(S, Args, "nErse:f:uzi::bl:",
               {{"quiet", 'n'},
                {"silent", 'n'},
                {"expression", 'e'},
                {"file", 'f'},
                {"regexp-extended", 'E'},
                {"separate", 's'},
                {"unbuffered", 'u'},
                {"null-data", 'z'},
                {"zero-terminated", 'z'},
                {"in-place", 'i'},
                {"line-length", 'l'},
                {"binary", 'b'}, // as it always is
                {"follow-symlinks", 'F'},
                {"sandbox", 'S'}}))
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
        return S.fail("sed", "couldn't open file " + F.second + ": " + Err, 4);
      Script += "\n";
      Have = true;
    }
  }
  // The newlines only separate the parts; one more at the end would be an empty
  // line of text for a command like "a\".
  if (Have) {
    Script.pop_back();
  } else {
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
  X.Sandbox = O.has('S');
  X.FollowLinks = O.has('F');
  if (O.has('l')) {
    StringRef V = O.value('l');
    if (V.consumeInteger(10, X.Width))
      X.Width = 0;
  }
  if (O.has('z')) {
    X.Delim = '\0';
    X.Flags |= PosixRegex::NulLines;
  }
  if (!X.parse(Script))
    return X.BadScript;
  return X.run(O.Rest);
}

} // namespace gmake
