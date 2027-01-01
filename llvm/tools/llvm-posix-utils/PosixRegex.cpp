//===- PosixRegex.cpp - Regular expressions over UTF-8 --------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// An expression becomes a small program (a nondeterministic automaton).  Its
// states are combined on demand to a deterministic one, which finds where a
// match is; the groups are only looked for within that.  Back references need
// a search with backtracking.
//
//===----------------------------------------------------------------------===//

#include "PosixRegex.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/ConvertUTF.h"
#include "llvm/Support/Unicode.h"
#include "llvm/Support/xxhash.h"
#include <bitset>
#include <map>
#include <unordered_map>
#include <vector>

using namespace llvm;

namespace gmake {

//===----------------------------------------------------------------------===//
// Characters
//===----------------------------------------------------------------------===//

static constexpr unsigned BadByte = 0x110000;
static constexpr char BadRepeat[] = "nothing that could be repeated";

unsigned decodeChar(StringRef S, size_t &I) {
  unsigned char B = S[I];
  if (B < 0x80) {
    ++I;
    return B;
  }
  unsigned N = getNumBytesForUTF8(B);
  const UTF8 *P = reinterpret_cast<const UTF8 *>(S.data() + I);
  if (I + N <= S.size() && isLegalUTF8Sequence(P, P + N)) {
    unsigned C = B & (0xFF >> (N + 1));
    for (unsigned K = 1; K < N; ++K)
      C = C << 6 | (P[K] & 0x3F);
    I += N;
    return C;
  }
  ++I;
  return BadByte | B;
}

void encodeChar(unsigned C, std::string &Out) {
  if (C < 0x80 || C >= BadByte) {
    Out += static_cast<char>(C);
    return;
  }
  char Buf[4], *P = Buf;
  if (ConvertCodePointToUTF8(C, P))
    Out.append(Buf, P - Buf);
}

size_t countChars(StringRef S) {
  size_t N = 0;
  for (size_t I = 0; I < S.size(); ++N)
    decodeChar(S, I);
  return N;
}

namespace {
/// The pairs of letters that differ only in case, from the folding of Unicode.
struct CaseTable {
  std::unordered_map<unsigned, unsigned> Lower, Upper;
  CaseTable() {
    for (unsigned C = 0x80; C < 0x1E944; ++C) {
      int F = sys::unicode::foldCharSimple(C);
      // Some signs fold to a letter that is not their counterpart.
      if (F == static_cast<int>(C) || F < 0x80 || C == 0xB5 || C == 0x345)
        continue;
      Lower.try_emplace(C, F);
      Upper.try_emplace(F, C);
    }
    Upper[0xB5] = 0x39C; // the micro sign
    Upper[0xFF] = 0x178;
    for (auto It = Lower.begin(); It != Lower.end();)
      It = Upper.count(It->first) || Upper[It->second] != It->first
               ? Lower.erase(It)
               : std::next(It);
    Upper[0x3C2] = 0x3A3; // the final sigma
    Upper.erase(0xDF);    // the sharp s has a capital letter only on demand
  }
};
} // namespace

static const CaseTable &cases() {
  static const CaseTable T;
  return T;
}

unsigned upperChar(unsigned C) {
  if (C < 0x80)
    return toUpper(static_cast<char>(C));
  auto It = cases().Upper.find(C);
  return It == cases().Upper.end() ? C : It->second;
}

unsigned lowerChar(unsigned C) {
  if (C < 0x80)
    return toLower(static_cast<char>(C));
  auto It = cases().Lower.find(C);
  return It == cases().Lower.end() ? C : It->second;
}

static bool isSpaceChar(unsigned C) {
  return C < 0x80
             ? isSpace(static_cast<char>(C))
             : C == 0x1680 || (C >= 0x2000 && C <= 0x200A && C != 0x2007) ||
                   C == 0x2028 || C == 0x2029 || C == 0x205F || C == 0x3000;
}

bool isAlphaChar(unsigned C) {
  if (C < 0x80)
    return isAlpha(static_cast<char>(C));
  // Without a table of categories: what is no letter comes in blocks.
  if (C < 0xAA || C >= 0xE0000 || C == 0xD7 || C == 0xF7)
    return false;
  if (C < 0xC0)
    return C == 0xAA || C == 0xB5 || C == 0xBA;
  static const std::pair<unsigned, unsigned> Not[] = {
      {0x2000, 0x20FF}, // punctuation, currency
      {0x2190, 0x2BFF}, // arrows, mathematics, boxes, symbols
      {0x2E00, 0x2E7F}, {0x3000, 0x3004},  {0x3006, 0x3006}, {0x3008, 0x3020},
      {0x3030, 0x3030}, {0xD800, 0xF8FF}, // surrogates, private use
      {0xFE00, 0xFE6F}, {0xFEFF, 0xFF20},  {0xFF3B, 0xFF40}, {0xFF5B, 0xFF65},
      {0xFFE0, 0xFFFF}, {0x1F000, 0x1FFFF}};
  return llvm::none_of(
      Not, [&](const auto &R) { return C >= R.first && C <= R.second; });
}

static bool isPrintChar(unsigned C) {
  if (C < 0x80)
    return isPrint(static_cast<char>(C));
  return C >= 0xA0 && C < BadByte && C != 0x2028 && C != 0x2029 &&
         !(C >= 0xD800 && C < 0xE000);
}

bool inClass(StringRef Name, unsigned C, bool *Known) {
  enum {
    Alpha,
    Digit,
    Alnum,
    Upper,
    Lower,
    Space,
    Blank,
    Punct,
    Print,
    Graph,
    Cntrl,
    XDigit,
    None
  } K = StringSwitch<decltype(K)>(Name)
            .Case("alpha", Alpha)
            .Case("digit", Digit)
            .Case("alnum", Alnum)
            .Case("upper", Upper)
            .Case("lower", Lower)
            .Case("space", Space)
            .Case("blank", Blank)
            .Case("punct", Punct)
            .Case("print", Print)
            .Case("graph", Graph)
            .Case("cntrl", Cntrl)
            .Case("xdigit", XDigit)
            .Default(None);
  if (Known)
    *Known = K != None;
  bool IsDigit = C >= '0' && C <= '9';
  switch (K) {
  case Alpha:
    return isAlphaChar(C);
  case Digit:
    return IsDigit;
  case Alnum:
    return IsDigit || isAlphaChar(C);
  case Upper:
    return C < 0x80 ? isUpper(static_cast<char>(C)) : lowerChar(C) != C;
  case Lower:
    return C < 0x80 ? isLower(static_cast<char>(C))
                    : C == 0xDF || upperChar(C) != C;
  case Space:
    return isSpaceChar(C);
  case Blank:
    return C == ' ' || C == '\t' ||
           (C >= 0x80 && isSpaceChar(C) && C != 0x2028);
  case Punct:
    return isPrintChar(C) && !isSpaceChar(C) && !IsDigit && !isAlphaChar(C);
  case Print:
    return isPrintChar(C);
  case Graph:
    return isPrintChar(C) && !isSpaceChar(C);
  case Cntrl:
    return C < 0x20 || (C >= 0x7F && C < 0xA0);
  case XDigit:
    return C < 0x80 && isHexDigit(static_cast<char>(C));
  case None:
    break;
  }
  return false;
}

static bool isWordChar(unsigned C) {
  return C == '_' || (C >= '0' && C <= '9') || isAlphaChar(C);
}

//===----------------------------------------------------------------------===//
// The program
//===----------------------------------------------------------------------===//

namespace {

struct CharSet {
  std::bitset<128> Ascii;
  std::vector<std::pair<unsigned, unsigned>> Ranges;
  std::vector<std::string> Classes;
  bool Negated = false;

  void add(unsigned A, unsigned B) {
    for (unsigned C = A; C <= B && C < 128; ++C)
      Ascii.set(C);
    if (B >= 128)
      Ranges.push_back({A, B});
  }
  bool addClass(StringRef Name) {
    bool Known;
    inClass(Name, 'a', &Known);
    if (!Known)
      return false;
    for (unsigned C = 0; C < 128; ++C)
      if (inClass(Name, C))
        Ascii.set(C);
    Classes.push_back(Name.str());
    return true;
  }
  bool has(unsigned C, bool Bytes) const {
    if (C < 128)
      return Ascii[C];
    for (const auto &R : Ranges)
      if (C >= R.first && C <= R.second)
        return true;
    if (!Bytes)
      for (const std::string &N : Classes)
        if (inClass(N, C))
          return true;
    return false;
  }
  bool match(unsigned C, bool ICase, bool Bytes) const {
    bool M = has(C, Bytes) ||
             (ICase && (has(lowerChar(C), Bytes) || has(upperChar(C), Bytes)));
    return M != Negated;
  }
};

struct Inst {
  enum Op {
    Char, // X
    Any,
    Set,   // X: which
    Split, // to X, then to Y
    Jump,  // X
    Save,  // X: which
    Check, // fails if nothing was taken since Save X
    Assert,
    Back, // X: which group
    Match
  } K;
  int X = 0, Y = 0;
};

enum AssertKind {
  LineStart,
  LineEnd,
  TextStart,
  TextEnd,
  WordStart,
  WordEnd,
  Boundary,
  NoBoundary
};

/// A parsed expression.
struct Node {
  enum Kind { Empty, Leaf, Seq, Alt, Repeat, Group } K = Empty;
  Inst Code{Inst::Any};
  std::vector<std::unique_ptr<Node>> Kids;
  int Min = 0, Max = -1; // Repeat
  int Number = 0;        // Group
};
using NodeP = std::unique_ptr<Node>;

} // namespace

struct PosixRegex::Impl {
  unsigned Flags = 0;
  bool ICase = false, Bytes = false;
  std::vector<Inst> Code;
  std::vector<CharSet> Sets;
  unsigned NumGroups = 0;    // without the whole match
  unsigned NumSaved = 0;     // positions that are kept
  SmallVector<bool, 8> Done; // whether a group can be referred to
  bool HasBack = false;
  std::vector<bool> Referred; // the groups that a back reference is for
  bool OnlyAtStart = false;
  std::string Prefix; // every match starts with it
  bool AllPrefix = false;

  unsigned next(StringRef S, size_t &I) const {
    if (Bytes)
      return static_cast<unsigned char>(S[I++]);
    return decodeChar(S, I);
  }

  //===--- Parser ---===//
  StringRef P;
  size_t At = 0;
  std::string Error;
  unsigned Depth = 0;

  NodeP leaf(Inst::Op K, int X = 0) {
    auto N = std::make_unique<Node>();
    N->K = Node::Leaf;
    N->Code.K = K;
    N->Code.X = X;
    return N;
  }
  NodeP set(CharSet S) {
    Sets.push_back(std::move(S));
    return leaf(Inst::Set, Sets.size() - 1);
  }
  bool ext() const { return Flags & Extended; }
  bool strict() const { return Flags & Strict; }
  /// What ends a line for Multiline.
  unsigned newline() const { return Flags & NulLines ? '\0' : '\n'; }
  /// True if an operator (as in extended expressions) comes next.
  bool isOp(char C, size_t I) const {
    return ext() ? P.substr(I).starts_with(StringRef(&C, 1))
                 : I + 1 < P.size() && P[I] == '\\' && P[I + 1] == C;
  }
  bool op(char C) {
    if (!isOp(C, At))
      return false;
    At += ext() ? 1 : 2;
    return true;
  }
  NodeP parseAlt();
  NodeP parseSeq();
  NodeP parseAtom(bool Start);
  bool parseBracket(CharSet &S);
  bool parseBounds(int &Min, int &Max);
  NodeP parseEscape();
  void emit(const Node &N);
  static bool nullable(const Node &N);
  bool compile(StringRef Pattern);

  //===--- Matching ---===//
  struct State;
  struct Step {
    State *Next = nullptr;
    bool Known = false;
    bool Accepts = false; // before the character
  };
  struct State {
    std::vector<int> PCs;
    int Before; // what the character before was
    bool Search;
    Step Ascii[129];
    std::unordered_map<unsigned, Step> Wide;
  };
  enum { AtStart, AfterNewline, AfterWord, AfterOther };
  static constexpr unsigned End = ~0u;
  std::map<std::pair<std::vector<int>, int>, std::unique_ptr<State>> States;
  std::vector<unsigned> Mark;
  unsigned Generation = 0;

  bool isWord(unsigned C) const {
    return C < 128 || !Bytes ? isWordChar(C) : false;
  }
  int kind(unsigned C) const {
    return C == newline() ? AfterNewline : isWord(C) ? AfterWord : AfterOther;
  }
  int kindBefore(StringRef T, size_t I) const;
  bool holds(int Assert, int Before, unsigned Next) const;
  bool takes(const Inst &C, unsigned Ch) const {
    switch (C.K) {
    case Inst::Char:
      return unsigned(C.X) == Ch || (ICase && lowerChar(Ch) == lowerChar(C.X));
    case Inst::Any:
      return (Ch != '\n' && Ch != newline()) || !(Flags & Multiline);
    case Inst::Set:
      return Sets[C.X].match(Ch, ICase, Bytes);
    default:
      return false;
    }
  }
  State *state(std::vector<int> PCs, int Before, bool Search);
  Step &step(State &S, unsigned Ch);
  bool exists(StringRef T, size_t From);
  size_t longest(StringRef T, size_t From, size_t *Read = nullptr,
                 size_t Limit = StringRef::npos);
  size_t leftmost(StringRef T, size_t From);
  void capture(StringRef T, size_t B, size_t E, SmallVectorImpl<size_t> &Caps);
  size_t backtrack(StringRef T, size_t From, SmallVectorImpl<size_t> &Caps,
                   size_t Limit = StringRef::npos);
};

PosixRegex::PosixRegex() : I(std::make_unique<Impl>()) {}
PosixRegex::~PosixRegex() = default;
unsigned PosixRegex::groups() const { return I->NumGroups; }

//===----------------------------------------------------------------------===//
// Parser
//===----------------------------------------------------------------------===//

NodeP PosixRegex::Impl::parseAlt() {
  // What one alternative has matched, another one can't refer to.
  SmallVector<bool, 8> Before = Done;
  NodeP First = parseSeq();
  if (!First || !isOp('|', At))
    return First;
  auto N = std::make_unique<Node>();
  N->K = Node::Alt;
  N->Kids.push_back(std::move(First));
  SmallVector<bool, 8> After = Done;
  while (op('|')) {
    Done = Before;
    NodeP X = parseSeq();
    if (!X)
      return nullptr;
    N->Kids.push_back(std::move(X));
    After.resize(std::max(After.size(), Done.size()));
    for (size_t I = 0; I < Done.size(); ++I)
      After[I] |= Done[I];
  }
  Done = After;
  return N;
}

NodeP PosixRegex::Impl::parseSeq() {
  auto N = std::make_unique<Node>();
  N->K = Node::Seq;
  bool Start = true;
  while (At < P.size() && !isOp('|', At) && !(Depth && isOp(')', At))) {
    NodeP X = parseAtom(Start);
    if (!X)
      return nullptr;
    bool Anchor = X->K == Node::Leaf && X->Code.K == Inst::Assert;
    Start = false; // Only a leading '^' is an anchor in a basic expression.
    // Repetitions; "a**" is the same as "a*".
    bool Repeated = false;
    while (At < P.size() &&
           !(Anchor && !ext() && !(strict() && isOp('{', At)))) {
      int Min = 0, Max = -1;
      // In a basic expression, "a*\+" is known, but not "a**" or "a*\{2\}".
      bool Mark = isOp('+', At) || isOp('?', At);
      if (P[At] == '*')
        ++At;
      else if (op('+'))
        Min = 1;
      else if (op('?'))
        Max = 1;
      else if (isOp('{', At)) {
        size_t Save = At;
        if (!parseBounds(Min, Max)) {
          if (!Error.empty())
            return nullptr;
          At = Save;
          break;
        }
      } else
        break;
      if (strict() && (Anchor || (Repeated && !ext() && !Mark))) {
        Error = BadRepeat;
        return nullptr;
      }
      Repeated = true;
      auto R = std::make_unique<Node>();
      R->K = Node::Repeat;
      R->Min = Min;
      R->Max = Max;
      R->Kids.push_back(std::move(X));
      X = std::move(R);
    }
    N->Kids.push_back(std::move(X));
  }
  return N;
}

bool PosixRegex::Impl::parseBounds(int &Min, int &Max) {
  op('{');
  auto Number = [&](int &V) {
    size_t B = At;
    while (At < P.size() && isDigit(P[At]))
      ++At;
    return At > B && !P.slice(B, At).getAsInteger(10, V);
  };
  bool Has = Number(Min);
  if (!Has)
    Min = 0;
  Max = Min;
  if (At < P.size() && P[At] == ',') {
    ++At;
    Has = true;
    if (!Number(Max))
      Max = -1;
  }
  // In an extended expression a brace that starts no bounds is a character.
  if (!Has || !op('}')) {
    if (!ext() || strict())
      Error = "invalid content of \\{\\}";
    return false;
  }
  if (Min > 32767 || Max > 32767)
    Error = "regular expression too big";
  else if (Max >= 0 && Max < Min)
    Error = "invalid content of \\{\\}";
  return Error.empty();
}

NodeP PosixRegex::Impl::parseEscape() {
  // P[At] is a backslash.
  if (At + 1 >= P.size()) {
    Error = "trailing backslash";
    return nullptr;
  }
  char D = P[At + 1];
  auto Class = [&](bool Word, bool Not) {
    CharSet S;
    S.addClass(Word ? "alnum" : "space");
    if (Word)
      S.add('_', '_');
    S.Negated = Not;
    if (Not && (Flags & Multiline) && (Flags & NulLines))
      S.add(newline(), newline());
    return set(std::move(S));
  };
  auto Number = [&](unsigned Radix, size_t Max) -> NodeP {
    size_t B = At + (Radix == 8 && isDigit(D) ? 1 : 2), E = B;
    while (E < P.size() && E - B < Max &&
           (Radix == 16 ? isHexDigit(P[E])
                        : P[E] >= '0' && P[E] < char('0' + Radix)))
      ++E;
    unsigned V;
    if (P.slice(B, E).getAsInteger(Radix, V))
      return nullptr;
    At = E;
    return leaf(Inst::Char,
                V < 0x80 || Bytes ? V & 0xFF : BadByte | (V & 0xFF));
  };
  switch (D) {
  case 'w':
  case 'W':
  case 's':
  case 'S':
    At += 2;
    return Class(toLower(D) == 'w', isUpper(D));
  case '<':
  case '>':
  case 'b':
  case 'B':
  case 'y':
  case '`':
  case '\'':
    if (D == 'y' && !(Flags & AwkBrackets))
      break;
    if (D == 'b' && (Flags & AwkBrackets)) { // a backspace in awk
      At += 2;
      return leaf(Inst::Char, '\b');
    }
    At += 2;
    return leaf(Inst::Assert, D == '<'    ? WordStart
                              : D == '>'  ? WordEnd
                              : D == 'B'  ? NoBoundary
                              : D == '`'  ? TextStart
                              : D == '\'' ? TextEnd
                                          : Boundary);
  default:
    break;
  }
  if (Flags & Escapes) {
    int C = StringSwitch<int>(StringRef(&D, 1))
                .Case("n", '\n')
                .Case("t", '\t')
                .Case("a", '\a')
                .Case("f", '\f')
                .Case("r", '\r')
                .Case("v", '\v')
                .Default(-1);
    if (C >= 0) {
      At += 2;
      return leaf(Inst::Char, C);
    }
    if (D == 'c' && !(Flags & AwkBrackets) && At + 2 < P.size()) {
      At += 3;
      return leaf(Inst::Char, toUpper(P[At - 1]) ^ 0x40);
    }
    NodeP N;
    if (D == 'x')
      N = Number(16, 2);
    else if ((Flags & AwkBrackets) && D >= '0' && D <= '7')
      N = Number(8, 3);
    else if (!(Flags & AwkBrackets) && D == 'o')
      N = Number(8, 3);
    else if (!(Flags & AwkBrackets) && D == 'd')
      N = Number(10, 3);
    if (N)
      return N;
  }
  if (D >= '1' && D <= '9' && !(Flags & AwkBrackets)) {
    if (size_t(D - '0') >= Done.size() || !Done[D - '0']) {
      Error =
          "invalid reference \\" + std::string(1, D) + " in regular expression";
      return nullptr;
    }
    HasBack = true;
    Referred.resize(10);
    Referred[D - '0'] = true;
    At += 2;
    return leaf(Inst::Back, D - '0');
  }
  ++At;
  return leaf(Inst::Char, next(P, At));
}

NodeP PosixRegex::Impl::parseAtom(bool Start) {
  if (op('(')) {
    auto N = std::make_unique<Node>();
    N->K = Node::Group;
    N->Number = ++NumGroups;
    if (++Depth > 1000) {
      Error = "regular expression too big";
      return nullptr;
    }
    NodeP X = parseAlt();
    --Depth;
    if (!X)
      return nullptr;
    if (!op(')')) {
      Error = "unmatched ( or \\(";
      return nullptr;
    }
    Done.resize(std::max<size_t>(Done.size(), N->Number + 1));
    Done[N->Number] = true;
    N->Kids.push_back(std::move(X));
    return N;
  }
  if (isOp(')', At) && (!ext() || strict())) {
    Error = "unmatched ) or \\)";
    return nullptr;
  }
  char C = P[At];
  if (strict() && (isOp('{', At) || (ext() && StringRef("*+?").contains(C)))) {
    Error = BadRepeat;
    return nullptr;
  }
  if (C == '[') {
    CharSet S;
    if (!parseBracket(S))
      return nullptr;
    // REG_NEWLINE: a nonmatching list doesn't match a newline.
    if (S.Negated && (Flags & Multiline)) {
      S.add('\n', '\n');
      S.add(newline(), newline());
    }
    return set(std::move(S));
  }
  if (C == '\\')
    return parseEscape();
  if (C == '.') {
    ++At;
    return leaf(Inst::Any);
  }
  if (C == '^' && (ext() || Start)) {
    ++At;
    return leaf(Inst::Assert, LineStart);
  }
  if (C == '$' && (ext() || At + 1 == P.size() || isOp('|', At + 1) ||
                   (Depth && isOp(')', At + 1)))) {
    ++At;
    return leaf(Inst::Assert, LineEnd);
  }
  return leaf(Inst::Char, next(P, At));
}

bool PosixRegex::Impl::parseBracket(CharSet &S) {
  size_t I = At + 1;
  if (strict()) {
    // This is a mistake for [[:alpha:]], and never meant as it stands.
    StringRef T = P.substr(P.substr(I).starts_with("^") ? I + 1 : I);
    T = T.take_until([](char C) { return C == ']'; });
    if (T.size() > 2 && T.front() == ':' && T.back() == ':') {
      Error = ("a character class is [[" + T + "]], not [" + T + "]").str();
      return false;
    }
  }
  if (I < P.size() && P[I] == '^') {
    S.Negated = true;
    ++I;
  }
  bool First = true;
  auto Fail = [&](StringRef M) {
    Error = M.str();
    return false;
  };
  // One end of a range; -1 for a class.
  auto Item = [&](int &V) {
    if (P[I] == '[' && I + 1 < P.size() &&
        StringRef(":.=").contains(P[I + 1])) {
      char K = P[I + 1];
      size_t E = P.find(std::string(1, K) + "]", I + 2);
      if (E == StringRef::npos)
        return Fail("unmatched [, [^, [:, [., or [=");
      StringRef N = P.slice(I + 2, E);
      I = E + 2;
      if (K == ':') {
        V = -1;
        if (!S.addClass(N))
          return Fail("invalid character class name");
        return true;
      }
      size_t Z = 0;
      V = N.empty() ? 0 : next(N, Z);
      return !N.empty() && Z == N.size() ? true
                                         : Fail("invalid collation character");
    }
    if (P[I] == '\\' && I + 1 < P.size() && (Flags & Escapes)) {
      char D = P[I + 1];
      int C = StringSwitch<int>(StringRef(&D, 1))
                  .Case("n", '\n')
                  .Case("t", '\t')
                  .Case("r", '\r')
                  .Case("f", '\f')
                  .Case("v", '\v')
                  .Default(-1);
      if (C >= 0) {
        V = C;
        I += 2;
        return true;
      }
      if (Flags & AwkBrackets) {
        ++I;
        if (D >= '0' && D <= '7') {
          V = 0;
          for (int N = 0; N < 3 && I < P.size() && P[I] >= '0' && P[I] <= '7';
               ++N)
            V = V * 8 + (P[I++] - '0');
          return true;
        }
      }
    }
    V = next(P, I);
    return true;
  };
  while (true) {
    if (I >= P.size())
      return Fail("unmatched [, [^, [:, [., or [=");
    if (P[I] == ']' && !First)
      break;
    First = false;
    size_t Was = I;
    int A, B;
    if (!Item(A))
      return false;
    // Neither a class nor the end of a range can start one.
    bool Range = I + 1 < P.size() && P[I] == '-' && P[I + 1] != ']';
    if (Range && strict() && (A < 0 || P.slice(Was, Was + 2) == "[="))
      return Fail("invalid range end");
    if (A < 0)
      continue;
    B = A;
    if (Range) {
      ++I;
      if (!Item(B))
        return false;
      if (B < A ||
          (strict() && I + 1 < P.size() && P[I] == '-' && P[I + 1] != ']'))
        return Fail("invalid range end");
    }
    S.add(A, B);
  }
  At = I + 1;
  return true;
}

//===----------------------------------------------------------------------===//
// Code
//===----------------------------------------------------------------------===//

void PosixRegex::Impl::emit(const Node &N) {
  if (Code.size() > 500000) {
    Error = "regular expression too big";
    return;
  }
  auto Add = [&](Inst::Op K, int X = 0, int Y = 0) {
    Inst C{K};
    C.X = X;
    C.Y = Y;
    Code.push_back(C);
    return Code.size() - 1;
  };
  switch (N.K) {
  case Node::Empty:
    break;
  case Node::Leaf:
    Code.push_back(N.Code);
    break;
  case Node::Seq:
    for (const NodeP &K : N.Kids)
      emit(*K);
    break;
  case Node::Group:
    Add(Inst::Save, 2 * N.Number);
    emit(*N.Kids[0]);
    Add(Inst::Save, 2 * N.Number + 1);
    break;
  case Node::Alt: {
    std::vector<size_t> Ends;
    for (size_t I = 0; I < N.Kids.size(); ++I) {
      if (I + 1 == N.Kids.size()) {
        emit(*N.Kids[I]);
        break;
      }
      size_t S = Add(Inst::Split);
      Code[S].X = S + 1;
      emit(*N.Kids[I]);
      Ends.push_back(Add(Inst::Jump));
      Code[S].Y = Code.size();
    }
    for (size_t E : Ends)
      Code[E].X = Code.size();
    break;
  }
  case Node::Repeat: {
    for (int I = 0; I < N.Min; ++I)
      emit(*N.Kids[0]);
    if (N.Max < 0) {
      size_t S = Add(Inst::Split);
      Code[S].X = S + 1;
      emit(*N.Kids[0]);
      Add(Inst::Jump, S);
      Code[S].Y = Code.size();
      break;
    }
    // A round that nobody asks for must take something.
    bool Check = nullable(*N.Kids[0]);
    std::vector<size_t> Exits;
    for (int I = N.Min; I < N.Max; ++I) {
      Exits.push_back(Add(Inst::Split));
      Code.back().X = Code.size();
      if (Check)
        Add(Inst::Save, NumSaved);
      emit(*N.Kids[0]);
      if (Check)
        Add(Inst::Check, NumSaved++);
    }
    for (size_t E : Exits)
      Code[E].Y = Code.size();
    break;
  }
  }
}

bool PosixRegex::Impl::nullable(const Node &N) {
  switch (N.K) {
  case Node::Empty:
    return true;
  case Node::Leaf:
    return N.Code.K == Inst::Assert || N.Code.K == Inst::Back;
  case Node::Repeat:
    return !N.Min || nullable(*N.Kids[0]);
  case Node::Alt:
    return any_of(N.Kids, [](const NodeP &K) { return nullable(*K); });
  default:
    return all_of(N.Kids, [](const NodeP &K) { return nullable(*K); });
  }
}

bool PosixRegex::Impl::compile(StringRef Pattern) {
  P = Pattern;
  NodeP N;
  if (Flags & Literal) {
    N = std::make_unique<Node>();
    N->K = Node::Seq;
    while (At < P.size())
      N->Kids.push_back(leaf(Inst::Char, next(P, At)));
  } else {
    N = parseAlt();
    if (N && At < P.size())
      Error = "unmatched ) or \\)";
  }
  if (!Error.empty())
    return false;
  auto Assert = [&](int K) {
    Inst C{Inst::Assert};
    C.X = K;
    Code.push_back(C);
  };
  if (Flags & WholeLine)
    Assert(LineStart);
  NumSaved = 2 * (NumGroups + 1);
  emit(*N);
  if (Flags & WholeLine)
    Assert(LineEnd);
  Code.push_back(Inst{Inst::Match});
  if (!Error.empty())
    return false;
  Mark.assign(Code.size(), 0);
  // What every match starts with.
  size_t I = 0;
  for (; I < Code.size(); ++I) {
    if (Code[I].K == Inst::Save)
      continue;
    if (Code[I].K == Inst::Assert && Prefix.empty() && !OnlyAtStart &&
        (Code[I].X == TextStart ||
         (Code[I].X == LineStart && !(Flags & Multiline)))) {
      OnlyAtStart = true;
      continue;
    }
    if (Code[I].K != Inst::Char || ICase)
      break;
    if (Bytes)
      Prefix += static_cast<char>(Code[I].X);
    else
      encodeChar(Code[I].X, Prefix);
  }
  AllPrefix = Code[I].K == Inst::Match && !NumGroups && !OnlyAtStart;
  return true;
}

std::shared_ptr<PosixRegex>
PosixRegex::compile(StringRef Pattern, unsigned Flags, std::string *Err) {
  std::shared_ptr<PosixRegex> R(new PosixRegex);
  R->I->Flags = Flags;
  R->I->ICase = Flags & IgnoreCase;
  R->I->Bytes = Flags & Bytes;
  std::string Copy = Pattern.str();
  bool Ok = R->I->compile(Copy);
  R->I->P = StringRef();
  if (Ok)
    return R;
  if (Err)
    *Err = R->I->Error;
  return nullptr;
}

//===----------------------------------------------------------------------===//
// Matching
//===----------------------------------------------------------------------===//

int PosixRegex::Impl::kindBefore(StringRef T, size_t I) const {
  if (!I)
    return AtStart;
  size_t B = I - 1;
  if (!Bytes)
    for (size_t K = 1; K <= 4 && K <= I; ++K) {
      unsigned char C = T[I - K];
      if ((C & 0xC0) == 0x80)
        continue;
      size_t E = I - K;
      unsigned Ch = decodeChar(T, E);
      if (E == I)
        return kind(Ch);
      break;
    }
  return kind(Bytes || !(T[B] & 0x80) ? static_cast<unsigned char>(T[B])
                                      : BadByte);
}

bool PosixRegex::Impl::holds(int A, int Before, unsigned Next) const {
  bool Multi = Flags & Multiline;
  bool W1 = Before == AfterWord, W2 = Next != End && isWord(Next);
  switch (A) {
  case LineStart:
    return Before == AtStart || (Multi && Before == AfterNewline);
  case LineEnd:
    return Next == End || (Multi && Next == newline());
  case TextStart:
    return Before == AtStart;
  case TextEnd:
    return Next == End;
  case WordStart:
    return !W1 && W2;
  case WordEnd:
    return W1 && !W2;
  case Boundary:
    return W1 != W2;
  case NoBoundary:
    return W1 == W2;
  }
  return false;
}

PosixRegex::Impl::State *PosixRegex::Impl::state(std::vector<int> PCs,
                                                 int Before, bool Search) {
  llvm::sort(PCs);
  PCs.erase(llvm::unique(PCs), PCs.end());
  auto &S = States[{PCs, Before * 2 + Search}];
  if (!S) {
    S = std::make_unique<State>();
    S->PCs = std::move(PCs);
    S->Before = Before;
    S->Search = Search;
  }
  return S.get();
}

PosixRegex::Impl::Step &PosixRegex::Impl::step(State &S, unsigned Ch) {
  Step &R = Ch == End ? S.Ascii[128] : Ch < 128 ? S.Ascii[Ch] : S.Wide[Ch];
  if (R.Known)
    return R;
  R.Known = true;
  ++Generation;
  std::vector<int> Work(S.PCs.rbegin(), S.PCs.rend()), To;
  if (S.Search)
    Work.insert(Work.begin(), 0);
  while (!Work.empty()) {
    int PC = Work.back();
    Work.pop_back();
    if (Mark[PC] == Generation)
      continue;
    Mark[PC] = Generation;
    const Inst &C = Code[PC];
    switch (C.K) {
    case Inst::Match:
      R.Accepts = true;
      break;
    case Inst::Split:
      Work.push_back(C.Y);
      Work.push_back(C.X);
      break;
    case Inst::Jump:
      Work.push_back(C.X);
      break;
    case Inst::Save:
    case Inst::Check:
      Work.push_back(PC + 1);
      break;
    case Inst::Assert:
      if (holds(C.X, S.Before, Ch))
        Work.push_back(PC + 1);
      break;
    case Inst::Back:
      // Any text, which tells at least where there is no match.
      if (Ch != End)
        To.push_back(PC);
      Work.push_back(PC + 1);
      break;
    default:
      if (Ch != End && takes(C, Ch))
        To.push_back(PC + 1);
    }
  }
  if (Ch != End)
    R.Next = state(std::move(To), kind(Ch), S.Search);
  return R;
}

bool PosixRegex::Impl::exists(StringRef T, size_t From) {
  State *S = state({}, kindBefore(T, From), true);
  for (size_t I = From; I < T.size();) {
    Step &R = step(*S, next(T, I));
    if (R.Accepts)
      return true;
    S = R.Next;
  }
  return step(*S, End).Accepts;
}

/// The end of the longest match that starts at From and ends at Limit or before
/// it, or npos.  Read grows by what had to be looked at.
size_t PosixRegex::Impl::longest(StringRef T, size_t From, size_t *Read,
                                 size_t Limit) {
  size_t Best = StringRef::npos;
  State *S = state({0}, kindBefore(T, From), false);
  for (size_t I = From; I < T.size();) {
    size_t Here = I;
    if (Here > Limit)
      return Best;
    Step &R = step(*S, next(T, I));
    if (R.Accepts)
      Best = Here;
    S = R.Next;
    if (S->PCs.empty()) {
      if (Read)
        *Read += I - From;
      return Best;
    }
  }
  if (Read)
    *Read += T.size() - From;
  return Limit >= T.size() && step(*S, End).Accepts ? T.size() : Best;
}

/// Where the first match at From or later starts, or npos.  All places are
/// tried at once: slower for each character, but no character is read twice.
size_t PosixRegex::Impl::leftmost(StringRef T, size_t From) {
  size_t Best = StringRef::npos;
  // Where the program is, and where that began: the earliest comes first.
  std::vector<std::pair<int, size_t>> Threads, Then;
  std::vector<int> Work;
  int Before = kindBefore(T, From);
  for (size_t I = From;;) {
    size_t Here = I;
    unsigned Ch = I < T.size() ? next(T, I) : End;
    if (Best == StringRef::npos)
      Threads.push_back({0, Here});
    if (Threads.empty())
      return Best;
    ++Generation;
    Then.clear();
    for (auto [PC0, Start] : Threads) {
      if (Start >= Best)
        break;
      Work.push_back(PC0);
      while (!Work.empty()) {
        int PC = Work.back();
        Work.pop_back();
        if (Mark[PC] == Generation)
          continue;
        Mark[PC] = Generation;
        const Inst &C = Code[PC];
        switch (C.K) {
        case Inst::Match:
          Best = std::min(Best, Start);
          break;
        case Inst::Split:
          Work.push_back(C.Y);
          Work.push_back(C.X);
          break;
        case Inst::Jump:
          Work.push_back(C.X);
          break;
        case Inst::Save:
        case Inst::Check:
          Work.push_back(PC + 1);
          break;
        case Inst::Assert:
          if (holds(C.X, Before, Ch))
            Work.push_back(PC + 1);
          break;
        case Inst::Back: // any text, as in step()
          if (Ch != End)
            Then.push_back({PC, Start});
          Work.push_back(PC + 1);
          break;
        default:
          if (Ch != End && takes(C, Ch))
            Then.push_back({PC + 1, Start});
        }
      }
    }
    if (Ch == End)
      return Best;
    std::swap(Threads, Then);
    while (!Threads.empty() && Threads.back().second >= Best)
      Threads.pop_back();
    Before = kind(Ch);
  }
}

/// Finds the groups of the match from B to E: of all ways, the one that takes
/// the most at each repetition from left to right.
void PosixRegex::Impl::capture(StringRef T, size_t B, size_t E,
                               SmallVectorImpl<size_t> &Caps) {
  size_t N = NumSaved;
  using Saved = std::vector<size_t>;
  std::vector<std::pair<int, Saved>> Now, Then;
  auto Close = [&](int PC0, Saved C0, size_t Pos, int Before, unsigned Ch,
                   std::vector<std::pair<int, Saved>> &L) {
    std::vector<std::pair<int, Saved>> Work;
    Work.push_back({PC0, std::move(C0)});
    while (!Work.empty()) {
      auto [PC, C] = std::move(Work.back());
      Work.pop_back();
      if (Mark[PC] == Generation)
        continue;
      Mark[PC] = Generation;
      const Inst &X = Code[PC];
      switch (X.K) {
      case Inst::Split:
        Work.push_back({X.Y, C});
        Work.push_back({X.X, std::move(C)});
        break;
      case Inst::Jump:
        Work.push_back({X.X, std::move(C)});
        break;
      case Inst::Save:
        C[X.X] = Pos;
        Work.push_back({PC + 1, std::move(C)});
        break;
      case Inst::Check:
        if (C[X.X] != Pos)
          Work.push_back({PC + 1, std::move(C)});
        break;
      case Inst::Assert:
        if (holds(X.X, Before, Ch))
          Work.push_back({PC + 1, std::move(C)});
        break;
      default:
        L.push_back({PC, std::move(C)});
      }
    }
  };
  int Before = kindBefore(T, B);
  std::vector<std::pair<int, Saved>> Threads;
  Threads.push_back({0, Saved(N, StringRef::npos)});
  for (size_t I = B;;) {
    size_t Here = I;
    unsigned Ch = I < T.size() ? next(T, I) : End;
    ++Generation;
    Now.clear();
    for (auto &Th : Threads)
      Close(Th.first, std::move(Th.second), Here, Before, Ch, Now);
    if (Here >= E) {
      for (auto &Th : Now)
        if (Code[Th.first].K == Inst::Match) {
          Caps.assign(Th.second.begin(), Th.second.end());
          break;
        }
      break;
    }
    Threads.clear();
    for (auto &Th : Now)
      if (takes(Code[Th.first], Ch))
        Threads.push_back({Th.first + 1, std::move(Th.second)});
    Before = kind(Ch);
  }
  Caps.resize(N, StringRef::npos);
  Caps[0] = B;
  Caps[1] = E;
}

/// The same with back references: tries one way after the other.
size_t PosixRegex::Impl::backtrack(StringRef T, size_t From,
                                   SmallVectorImpl<size_t> &Best,
                                   size_t Limit) {
  struct Entry {
    int PC; // or -1 - the number of a value to restore
    size_t Pos;
  };
  std::vector<Entry> Stack;
  std::vector<size_t> Caps(NumSaved, StringRef::npos);
  std::vector<size_t> Loop(Code.size(), StringRef::npos);
  size_t BestEnd = StringRef::npos;
  // After a while it notes where it has been: from the same place, with the
  // same text in the groups that count, nothing better can come.
  DenseSet<std::pair<uint64_t, uint64_t>> Seen;
  std::vector<size_t> Key;
  auto New = [&](int PC, size_t Pos) {
    Key.assign({size_t(PC), Pos});
    for (size_t G = 1; G < Referred.size(); ++G)
      if (Referred[G])
        Key.insert(Key.end(), {Caps[2 * G], Caps[2 * G + 1]});
    Key.insert(Key.end(), Caps.begin() + 2 * (NumGroups + 1), Caps.end());
    XXH128_hash_t H =
        xxh3_128bits(ArrayRef(reinterpret_cast<const uint8_t *>(Key.data()),
                              Key.size() * sizeof(size_t)));
    return Seen.insert({H.low64, H.high64}).second;
  };
  Stack.push_back({0, From});
  for (uint64_t Steps = 0; !Stack.empty() && Steps < 50000000; ++Steps) {
    auto [PC, Pos] = Stack.back();
    Stack.pop_back();
    if (PC < 0) {
      size_t K = -1 - PC;
      if (K < Caps.size())
        Caps[K] = Pos;
      else
        Loop[K - Caps.size()] = Pos;
      continue;
    }
    for (bool Go = true; Go; ++Steps) {
      const Inst &C = Code[PC];
      size_t After = Pos;
      unsigned Ch = Pos < T.size() ? next(T, After) : End;
      switch (C.K) {
      case Inst::Match:
        if (Pos <= Limit && (BestEnd == StringRef::npos || Pos > BestEnd)) {
          BestEnd = Pos;
          Best.assign(Caps.begin(), Caps.end());
        }
        if (BestEnd == std::min(T.size(), Limit))
          return BestEnd;
        Go = false;
        break;
      case Inst::Split:
        if (Loop[PC] == Pos) { // an empty round
          PC = C.Y;
          break;
        }
        if (Steps > 10000 && Seen.size() < 5000000 && !New(PC, Pos)) {
          Go = false;
          break;
        }
        Stack.push_back({-1 - int(Caps.size() + PC), Loop[PC]});
        Loop[PC] = Pos;
        Stack.push_back({C.Y, Pos});
        PC = C.X;
        break;
      case Inst::Jump:
        PC = C.X;
        break;
      case Inst::Save:
        Stack.push_back({-1 - C.X, Caps[C.X]});
        Caps[C.X] = Pos;
        ++PC;
        break;
      case Inst::Check:
        Go = Caps[C.X] != Pos;
        ++PC;
        break;
      case Inst::Assert:
        Go = holds(C.X, kindBefore(T, Pos), Ch);
        ++PC;
        break;
      case Inst::Back: {
        size_t B = Caps[2 * C.X], E = Caps[2 * C.X + 1];
        if (B == StringRef::npos || E == StringRef::npos) {
          Go = false;
          break;
        }
        StringRef G = T.slice(B, E), Here = T.substr(Pos, G.size());
        Go = ICase ? Here.equals_insensitive(G) : Here == G;
        Pos += G.size();
        ++PC;
        break;
      }
      default:
        Go = Ch != End && takes(C, Ch);
        Pos = After;
        ++PC;
      }
    }
  }
  return BestEnd;
}

bool PosixRegex::match(StringRef T, size_t From,
                       SmallVectorImpl<StringRef> *Groups) {
  Impl &M = *I;
  if (From > T.size())
    return false;
  if (M.States.size() > 4000)
    M.States.clear();
  auto Found = [&](size_t B, size_t E, SmallVectorImpl<size_t> *Caps) {
    if (!Groups)
      return true;
    SmallVector<size_t, 20> C;
    if (!Caps && M.NumGroups) {
      M.capture(T, B, E, C);
      Caps = &C;
    }
    Groups->clear();
    Groups->push_back(T.slice(B, E));
    for (unsigned G = 1; G <= M.NumGroups; ++G) {
      size_t X = (*Caps)[2 * G], Y = (*Caps)[2 * G + 1];
      Groups->push_back(X == StringRef::npos || Y == StringRef::npos
                            ? StringRef()
                            : T.slice(X, Y));
    }
    return true;
  };
  bool Word = M.Flags & Words;
  size_t Read = 0;
  auto Try = [&](size_t B, bool *Hit) {
    SmallVector<size_t, 20> Caps;
    size_t E = M.longest(T, B, &Read);
    if (M.HasBack && E != StringRef::npos)
      E = M.backtrack(T, B, Caps);
    if (E == StringRef::npos)
      return false;
    if (Word) {
      // Shorter matches at the same place may still be words, but not an empty
      // one.
      auto IsWord = [&](size_t End) {
        size_t K = End;
        return M.kindBefore(T, B) != Impl::AfterWord &&
               (End == T.size() || !M.isWord(M.next(T, K)));
      };
      while (!IsWord(E)) {
        if (E == B)
          return false;
        size_t Less = E - 1;
        while (Less > B && !M.Bytes && (T[Less] & 0xC0) == 0x80)
          --Less;
        E = M.HasBack ? M.backtrack(T, B, Caps, Less)
                      : M.longest(T, B, nullptr, Less);
        if (E == StringRef::npos || E == B)
          return false;
      }
    }
    *Hit = Found(B, E, M.HasBack ? &Caps : nullptr);
    return true;
  };
  bool Hit = false;
  if (M.OnlyAtStart) {
    if (From == 0)
      Try(0, &Hit);
    return Hit;
  }
  if (!M.Prefix.empty()) {
    for (size_t B = From; (B = T.find(M.Prefix, B)) != StringRef::npos; ++B) {
      if (M.AllPrefix && !Word)
        return Found(B, B + M.Prefix.size(), nullptr);
      if (Try(B, &Hit))
        return true;
    }
    return false;
  }
  if (!M.exists(T, From))
    return false;
  if (!M.HasBack && !Groups && !Word)
    return true;
  for (size_t B = From;;) {
    if (Try(B, &Hit))
      return true;
    if (B >= T.size())
      return false;
    M.next(T, B);
    // Long runs that lead to nothing, as with " *$".
    if (Read > 2 * T.size() + 1000) {
      Read = 0;
      B = M.leftmost(T, B);
      if (B == StringRef::npos)
        return false;
    }
  }
}

} // namespace gmake
