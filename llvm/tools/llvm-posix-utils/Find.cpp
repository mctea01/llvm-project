//===- Find.cpp - find, xargs and ls --------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Files.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/Path.h"
#include <atomic>
#include <functional>
#include <mutex>
#include <optional>

#ifndef _WIN32
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#endif

using namespace llvm;
namespace fs = llvm::sys::fs;

namespace gmake {

static char typeLetter(const fs::file_status &St, bool Link) {
  if (Link)
    return 'l';
  switch (St.type()) {
  case fs::file_type::directory_file:
    return 'd';
  case fs::file_type::symlink_file:
    return 'l';
  case fs::file_type::block_file:
    return 'b';
  case fs::file_type::character_file:
    return 'c';
  case fs::file_type::fifo_file:
    return 'p';
  case fs::file_type::socket_file:
    return 's';
  default:
    return 'f';
  }
}

static std::string linkTarget(const std::string &P) {
  SmallString<256> L;
  if (fs::readlink(P, L))
    return "";
  return std::string(L);
}

//===----------------------------------------------------------------------===//
// find
//===----------------------------------------------------------------------===//

namespace {
class Find {
public:
  Find(ShellState &S, const Strings &A) : S(S), A(A), W(S) {}
  int run();

private:
  ShellState &S;
  const Strings &A;
  Writer W;
  size_t Start = 0, I = 0;
  bool Parsing = true; // the first time: look for errors, do nothing
  bool Bad = false, HasAction = false, DepthFirst = false, SameDevice = false,
       DepthGiven = false, Prunes = false, Deletes = false;
  enum { Never, Operands, Always } Follow = Never;
  int MaxDepth = 1 << 30, MinDepth = 0;
  int RC = 0;
  bool Quit = false;
  const std::chrono::system_clock::time_point Now =
      std::chrono::system_clock::now();

  // The file under test.
  std::string Path, Root;
  fs::file_status St;
  bool Link = false, Prune = false;
  int Depth = 0;

  /// The commands of -exec ... +, by where they stand.
  struct Batch {
    Strings Command, Files;
    size_t Length = 0;
  };
  std::map<size_t, Batch> Batches;

  bool error(const Twine &M) {
    if (!Bad)
      S.fail("find", M.str());
    Bad = true;
    return false;
  }
  bool eval() {
    I = Start;
    bool V = I >= A.size() || listExpr(true);
    if (Parsing && I < A.size())
      return error("unexpected '" + A[I] + "'");
    return V;
  }
  bool at(StringRef X, StringRef Y) {
    return I < A.size() && (A[I] == X || A[I] == Y);
  }
  /// "a , b" is both, and the value of the last.
  bool listExpr(bool On) {
    bool V = orExpr(On);
    while (at(",", ",") && !Bad) {
      ++I;
      V = orExpr(On);
    }
    return V;
  }
  bool orExpr(bool On) {
    bool V = andExpr(On);
    while (at("-o", "-or") && !Bad) {
      ++I;
      bool R = andExpr(On && !V);
      V = V || R;
    }
    return V;
  }
  bool andExpr(bool On) {
    bool V = notExpr(On);
    while (I < A.size() && !at("-o", "-or") && !at(")", ",") && !Bad) {
      if (at("-a", "-and"))
        ++I;
      bool R = notExpr(On && V);
      V = V && R;
    }
    return V;
  }
  bool notExpr(bool On) {
    if (at("!", "-not")) {
      ++I;
      return !notExpr(On);
    }
    return primary(On);
  }
  std::string arg(StringRef P) {
    if (I < A.size())
      return A[I++];
    error("missing argument to '" + P + "'");
    return "";
  }
  /// +N, -N or N against V.
  bool count(StringRef P, StringRef T, int64_t V) {
    char Sign = T.empty() ? 0 : T[0];
    if (Sign == '+' || Sign == '-')
      T = T.drop_front();
    int64_t N = 0;
    if (T.getAsInteger(10, N))
      return error("invalid argument '" + T + "' to '" + P + "'");
    return Sign == '+' ? V > N : Sign == '-' ? V < N : V == N;
  }
  bool primary(bool On);
  bool execute(bool On, StringRef P);
  void flushBatch(Batch &B);
  void print(StringRef Format);
  void walk(const std::string &P, int D, std::vector<fs::UniqueID> &Above);
};
} // namespace

bool Find::primary(bool On) {
  if (I >= A.size())
    return error("expected an expression");
  On &= !Parsing && !Quit;
  std::string P = A[I++];
  if (P == "(") {
    bool V = listExpr(On);
    if (I >= A.size() || A[I] != ")")
      return error("missing ')'");
    ++I;
    return V;
  }
  StringRef Base = StringRef(Path).rtrim('/');
  Base = Base.empty() ? "/" : Base.substr(Base.rfind('/') + 1);
  if (P == "-name")
    return globMatch(arg(P), Base);
  if (P == "-iname")
    return globMatch(StringRef(arg(P)).lower(), Base.lower());
  if (P == "-path" || P == "-wholename")
    return globMatch(arg(P), Path);
  if (P == "-ipath" || P == "-iwholename")
    return globMatch(StringRef(arg(P)).lower(), StringRef(Path).lower());
  if (P == "-lname" || P == "-ilname") {
    std::string Want = arg(P), Is = On && Link ? linkTarget(S.path(Path)) : "";
    if (P == "-ilname") {
      Want = StringRef(Want).lower();
      Is = StringRef(Is).lower();
    }
    return Link && globMatch(Want, Is);
  }
  if (P == "-type") {
    std::string T = arg(P);
    bool V = false;
    for (StringRef X : llvm::split(T, ',')) {
      if (X.size() != 1 || !StringRef("bcdpfls").contains(X[0]))
        return error("unknown argument to -type: " + X);
      V |= X[0] == typeLetter(St, Link);
    }
    return V;
  }
  if (P == "-newer" || P == "-newermm" || P == "-mnewer") {
    std::string R = arg(P);
    fs::file_status RS;
    if (std::error_code EC = fs::status(S.path(R), RS))
      return error("'" + R + "': " + EC.message());
    return St.getLastModificationTime() > RS.getLastModificationTime();
  }
  if (P == "-empty") {
    if (St.type() == fs::file_type::directory_file && !Link) {
      Strings Kids;
      return On && !listDirectory(S.path(Path), Kids) && Kids.empty();
    }
    return St.type() == fs::file_type::regular_file && St.getSize() == 0;
  }
  if (P == "-size") {
    std::string T = arg(P);
    uint64_t Unit = 512;
    if (!T.empty() && isAlpha(T.back())) {
      Unit = StringSwitch<uint64_t>(StringRef(T).take_back(1))
                 .Case("c", 1)
                 .Case("w", 2)
                 .Case("b", 512)
                 .Case("k", 1024)
                 .Case("M", 1024 * 1024)
                 .Case("G", 1024 * 1024 * 1024)
                 .Default(0);
      T.pop_back();
    }
    if (!Unit)
      return error("invalid argument to -size");
    return count(P, T, (St.getSize() + Unit - 1) / Unit);
  }
  if (P == "-mtime" || P == "-mmin") {
    auto Age = Now - St.getLastModificationTime();
    std::string T = arg(P);
    using namespace std::chrono;
    if (P == "-mtime")
      return count(P, T, duration_cast<seconds>(Age).count() / 86400);
    // A minute that has begun counts, but "-N" is about the age itself.
    return count(P, T,
                 StringRef(T).starts_with("-") ? floor<minutes>(Age).count()
                                               : ceil<minutes>(Age).count());
  }
  if (P == "-perm") {
    std::string T = arg(P);
    char Sign = T.empty() ? 0 : T[0];
    if (Sign == '-' || Sign == '/')
      T.erase(0, 1);
    unsigned Want, Have = St.permissions() & 07777;
    if (!parseMode(T, 0, false, Want, 0))
      return error("invalid mode '" + T + "'");
    return Sign == '-'   ? (Have & Want) == Want
           : Sign == '/' ? !Want || (Have & Want)
                         : Have == Want;
  }
  if (P == "-links")
    return count(P, arg(P), St.getLinkCount());
  if (P == "-maxdepth" || P == "-mindepth") {
    std::string T = arg(P);
    int V = 0;
    if (StringRef(T).getAsInteger(10, V) || V < 0)
      return error("invalid argument '" + T + "' to '" + P + "'");
    (P == "-maxdepth" ? MaxDepth : MinDepth) = V;
    return true;
  }
  if (P == "-depth" || P == "-d")
    return DepthFirst = DepthGiven = true;
  if (P == "-xdev" || P == "-mount")
    return SameDevice = true;
  if (P == "-follow") {
    Follow = Always;
    return true;
  }
  if (P == "-true" || P == "-noleaf")
    return true;
  if (P == "-false")
    return false;
  if (P == "-print" || P == "-print0") {
    HasAction = true;
    if (On) {
      W.put(Path);
      W.put(P == "-print" ? '\n' : '\0');
    }
    return true;
  }
  if (P == "-printf") {
    HasAction = true;
    std::string F = arg(P);
    if (Parsing || On)
      print(F);
    return true;
  }
  if (P == "-prune") {
    Prunes = true;
    Prune |= On;
    return true;
  }
  if (P == "-quit") {
    Quit |= On;
    return true;
  }
  if (P == "-delete") {
    HasAction = DepthFirst = Deletes = true;
    if (!On || Path == ".")
      return true;
    // "link/" is the directory, which cannot go that way; the link stays.
    std::error_code EC = StringRef(Path).ends_with("/") && isLink(S.path(Path))
                             ? std::make_error_code(std::errc::not_a_directory)
                             : removeEntry(S.path(Path));
    if (EC)
      RC = S.fail("find", "cannot delete '" + Path + "': " + EC.message());
    return !EC;
  }
  if (P == "-exec" || P == "-execdir")
    return execute(On, P);
  return error("unsupported predicate '" + P + "'");
}

bool Find::execute(bool On, StringRef P) {
  if (P == "-execdir")
    return error("unsupported predicate '" + P + "'");
  HasAction = true;
  size_t Where = I;
  Strings C;
  while (I < A.size() && A[I] != ";" &&
         !(A[I] == "+" && !C.empty() && C.back() == "{}"))
    C.push_back(A[I++]);
  if (I >= A.size() || C.empty())
    return error("missing argument to '" + P + "'");
  bool Many = A[I++] == "+";
  if (!On)
    return true;
  W.flush();
  if (Many) {
    Batch &B = Batches[Where];
    C.pop_back();
    B.Command = std::move(C);
    B.Files.push_back(Path);
    B.Length += Path.size() + 1;
    if (B.Length > 24000)
      flushBatch(B);
    return true;
  }
  for (std::string &X : C)
    for (size_t J = 0; (J = X.find("{}", J)) != std::string::npos;
         J += Path.size())
      X.replace(J, 2, Path);
  ShellState Sub = S;
  return Sub.runCommand(C) == 0;
}

void Find::flushBatch(Batch &B) {
  if (B.Files.empty())
    return;
  Strings C = B.Command;
  C.insert(C.end(), B.Files.begin(), B.Files.end());
  B.Files.clear();
  B.Length = 0;
  ShellState Sub = S;
  if (Sub.runCommand(C))
    RC = 1;
}

/// Where the last part of a path starts, which keeps one '/' at its end.
static size_t baseStart(StringRef P) {
  StringRef R = P.rtrim('/');
  if (R.empty())
    return P.size() - 1;
  return R.rfind('/') + 1;
}

void Find::print(StringRef F) {
  std::string Out;
  for (size_t J = 0; J < F.size(); ++J) {
    if (F[J] == '\\' && J + 1 < F.size()) {
      size_t N = 2;
      while (N < 4 && J + N < F.size() && isDigit(F[J + 1]) &&
             isDigit(F[J + N]))
        ++N;
      expandEscapes(F.substr(J, N), Out, false);
      J += N - 1;
      continue;
    }
    if (F[J] != '%' || J + 1 >= F.size()) {
      Out += F[J];
      continue;
    }
    switch (F[++J]) {
    case '%':
      Out += '%';
      break;
    case 'p':
      Out += Path;
      break;
    case 'f':
      Out += Path.substr(baseStart(Path));
      break;
    case 'h': {
      if (!StringRef(Path).contains('/'))
        Out += '.';
      else if (size_t B = baseStart(Path))
        Out += Path.substr(0, B - 1);
      else
        Out += Path.substr(0, Path.size() - 1);
      break;
    }
    case 'P':
      Out += StringRef(Path).drop_front(Root.size()).ltrim('/');
      break;
    case 'H':
      Out += Root;
      break;
    case 's':
      Out += std::to_string(St.getSize());
      break;
    case 'd':
      Out += std::to_string(Depth);
      break;
    case 'm':
      raw_string_ostream(Out) << format("%o", St.permissions() & 07777);
      break;
    case 'y':
      Out += typeLetter(St, Link);
      break;
    case 'l':
      Out += Link ? linkTarget(S.path(Path)) : "";
      break;
    case 'T': {
      ZonedTime Z;
      if (J + 1 >= F.size() ||
          !zonedTime(St.getLastModificationTime(), S.get("TZ"), false, Z)) {
        error("unsupported time in the format of -printf");
        return;
      }
      if (F[++J] == '@') {
        raw_string_ostream(Out) << static_cast<long long>(Z.Seconds) << '.'
                                << format("%09u0", Z.Nanoseconds);
      } else if (F[J] == 'S') {
        Out += formatTime("%S.%N0", Z);
      } else {
        Out += formatTime(std::string("%") + F[J], Z);
      }
      break;
    }
    default:
      error("unsupported directive '%" + Twine(F[J]) +
            "' in the format of -printf");
      return;
    }
  }
  if (!Parsing)
    W.put(Out);
}

void Find::walk(const std::string &P, int D, std::vector<fs::UniqueID> &Above) {
  std::string Full = S.path(P);
  // "link/" is the directory.
  bool Through =
      Follow == Always ||
      (D == 0 && (Follow == Operands || StringRef(P).ends_with("/")));
  fs::file_status Mine;
  bool MyLink = isLink(Full);
  if (MyLink && Through && !fs::status(Full, Mine))
    MyLink = false;
  else if (std::error_code EC = fs::status(Full, Mine, false)) {
    RC = S.fail("find", "'" + P + "': " + EC.message());
    return;
  }
  bool Dir = Mine.type() == fs::file_type::directory_file && !MyLink;
  fs::UniqueID Id = Mine.getUniqueID();
  if (Dir && is_contained(Above, Id)) {
    RC = S.fail("find", "File system loop detected; '" + P +
                            "' is part of the same file system loop");
    return;
  }
  auto Test = [&] {
    Prune = false;
    if (D < MinDepth || Quit)
      return;
    Path = P;
    St = Mine;
    Link = MyLink;
    Depth = D;
    if (eval() && !HasAction && !Bad && !Quit) {
      W.put(P);
      W.put('\n');
    }
  };
  if (!DepthFirst)
    Test();
  bool Skip =
      (Prune && !DepthFirst) || (SameDevice && !Above.empty() &&
                                 Id.getDevice() != Above.back().getDevice());
  if (Dir && !Skip && D < MaxDepth && !Quit) {
    Strings Kids;
    if (std::error_code EC = listDirectory(Full, Kids))
      RC = S.fail("find", "'" + P + "': " + EC.message());
    Above.push_back(Id);
    for (const std::string &K : Kids) {
      if (Quit || Bad || !W.ok())
        break;
      // "find ./" keeps its one slash.
      walk(StringRef(P).ends_with("/") ? P + K : P + "/" + K, D + 1, Above);
    }
    Above.pop_back();
  }
  if (DepthFirst)
    Test();
}

int Find::run() {
  Strings Roots;
  size_t J = 1;
  for (; J < A.size(); ++J) {
    if (A[J] == "-L")
      Follow = Always;
    else if (A[J] == "-H")
      Follow = Operands;
    else if (A[J] == "-P")
      Follow = Never;
    else
      break;
  }
  while (J < A.size() && (A[J].empty() || A[J][0] != '-') && A[J] != "(" &&
         A[J] != "!")
    Roots.push_back(A[J++]);
  if (Roots.empty())
    Roots.push_back(".");
  Start = J;
  Path = ".";
  // Options and syntax come first, so that nothing is done before an error.
  eval();
  if (Bad)
    return 1;
  // -delete implies -depth, with which -prune would protect nothing.
  if (Prunes && Deletes && !DepthGiven)
    return S.fail("find", "-delete turns -depth on, so -prune would have no "
                          "effect; give -depth to use both");
  Parsing = false;
  for (const std::string &R : Roots) {
    std::vector<fs::UniqueID> Above;
    Root = R;
    if (!Quit && !Bad && W.ok())
      walk(R, 0, Above);
  }
  for (auto &B : Batches)
    flushBatch(B.second);
  return Bad ? 1 : RC;
}

int doFind(ShellState &S, const Strings &Args) { return Find(S, Args).run(); }

//===----------------------------------------------------------------------===//
// xargs
//===----------------------------------------------------------------------===//

namespace {
/// Makes the command lines of xargs, each one as soon as the input is there.
class XargsInput {
public:
  XargsInput(const Options &O, FileRef In, int Delim)
      : O(O), In(std::move(In)), Delim(Delim), Cmd(O.Rest) {
    if (Cmd.empty())
      Cmd.push_back("echo");
  }
  bool nextCommand(Strings &C);

  size_t MaxArgs = ~size_t(0), MaxLines = 0, MaxChars = 24000;
  bool Insert = false; // -I
  /// Why it ended, if not with the input.
  std::string Error;

private:
  struct Item {
    std::string Text;
    bool EndsLine = true;
  };
  int get();
  bool nextItem(Item &X);
  bool nextWord(Item &X);
  /// -s is about all that is on a line; without it, a long item is taken alone.
  static size_t length(const Strings &L) {
    size_t N = 0;
    for (const std::string &X : L)
      N += X.size() + 1;
    return N;
  }

  const Options &O;
  FileRef In;
  int Delim; // -1: blanks and line ends
  Strings Cmd;
  std::string Buf;
  size_t Pos = 0;
  int Last = '\n'; // the character before the one from get()
  bool Done = false, Any = false;
  std::optional<Item> Kept; // did not fit
};
} // namespace

int XargsInput::get() {
  if (Pos == Buf.size()) {
    char Block[32768];
    long N = Done ? 0 : readFD(In->fd(), Block, sizeof(Block));
    if (N < 0)
      Error = takeReadError().message();
    if (N <= 0) {
      Done = true;
      return -1;
    }
    Buf.assign(Block, N);
    Pos = 0;
  }
  return static_cast<unsigned char>(Buf[Pos++]);
}

/// An item that is one of the words of a line.
bool XargsInput::nextWord(Item &X) {
  bool Have = false;
  for (int C; (C = get()) != -1; Last = C) {
    // With -I an item is a line, without the blanks in front.
    if (C == '\n' || (!Insert && isSpace(C))) {
      // A blank at the end of a line continues it, past empty ones as well.
      X.EndsLine = C == '\n' && Last != ' ' && Last != '\t';
      if (Have) {
        Last = C;
        return true;
      }
      continue;
    }
    if (Insert && !Have && isSpace(C))
      continue;
    if (C == '\\') {
      if ((C = get()) == -1)
        break; // it quotes nothing
      X.Text += char(C);
    } else if (C == '\'' || C == '"') {
      int Q = C;
      while ((C = get()) != Q) {
        if (C == -1 && !Error.empty())
          return false;
        if (C == -1 || C == '\n') {
          Error = std::string("unmatched ") + (Q == '"' ? "double" : "single") +
                  " quote";
          return false;
        }
        X.Text += char(C);
      }
    } else {
      X.Text += char(C);
    }
    Have = true;
  }
  X.EndsLine = true;
  return Have;
}

bool XargsInput::nextItem(Item &X) {
  if (Kept) {
    X = std::move(*Kept);
    Kept.reset();
    return true;
  }
  X = Item();
  if (Delim == -1) {
    // -E: nothing counts from there on.
    if (nextWord(X) &&
        !(O.has('E') && !O.value('E').empty() && X.Text == O.value('E')))
      return true;
    Done = true;
    Pos = Buf.size();
    return false;
  }
  int C;
  while ((C = get()) != -1 && C != Delim)
    X.Text += char(C);
  bool Is = Error.empty() && (C != -1 || !X.Text.empty());
  X.Text.resize(std::min(X.Text.size(), X.Text.find('\0')));
  return Is;
}

bool XargsInput::nextCommand(Strings &C) {
  C = Cmd;
  const char *TooLong = "argument line too long";
  if (!Error.empty())
    return false;
  size_t Len = length(C), NLines = 0;
  if (O.has('s') && Len > MaxChars) {
    Error = TooLong;
    return false;
  }
  Item X;
  if (Insert) {
    StringRef Mark = O.value('I');
    if (!nextItem(X))
      return false;
    for (std::string &Word : C)
      for (size_t J = 0; (J = Word.find(Mark, J)) != std::string::npos;
           J += X.Text.size())
        Word.replace(J, Mark.size(), X.Text);
    if (O.has('s') && length(C) > MaxChars)
      Error = TooLong;
    return Error.empty();
  }
  // Nothing runs with less than was asked for.
  bool All = MaxLines || (O.has('x') && MaxArgs != ~size_t(0));
  for (size_t K = 0; K < MaxArgs && nextItem(X); ++K) {
    if ((O.has('s') || (K && !All)) && Len + X.Text.size() >= MaxChars) {
      if (!K || All)
        Error = TooLong;
      Kept = std::move(X);
      break;
    }
    Len += X.Text.size() + 1;
    C.push_back(X.Text);
    if (X.EndsLine && ++NLines == MaxLines)
      break;
  }
  // What came before an error is still for the command.  Without input the
  // command runs once.
  if (!Error.empty() && (All || O.has('x')))
    return false;
  bool First = !std::exchange(Any, true);
  return C.size() > Cmd.size() || (First && !O.has('r') && Error.empty());
}

int doXargs(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "0rtxn:I:L:P:d:s:a:E:",
               {{"null", '0'},
                {"no-run-if-empty", 'r'},
                {"verbose", 't'},
                {"exit", 'x'},
                {"max-args", 'n'},
                {"replace", 'I'},
                {"max-lines", 'L'},
                {"max-procs", 'P'},
                {"delimiter", 'd'},
                {"max-chars", 's'},
                {"arg-file", 'a'}},
               false))
    return 1;
  int Delim = -1;
  for (const auto &F : O.Found) { // the last one counts
    if (F.first == '0')
      Delim = 0;
    if (F.first != 'd')
      continue;
    std::string D;
    expandEscapes(F.second, D, false);
    if (D.size() != 1)
      return S.fail("xargs", "the delimiter must be a single byte");
    Delim = static_cast<unsigned char>(D[0]);
  }
  if (O.has('I') && O.value('I').empty())
    return S.fail("xargs", "-I needs a string to replace");
  std::string Input = O.has('a') ? O.value('a').str() : "-", Err;
  FileRef In = openInput(S, Input, &Err);
  if (!In)
    return S.fail("xargs", Input + ": " + Err);
  XargsInput Lines(O, std::move(In), Delim);
  size_t Procs = 1;
  for (const auto &F : O.Found) {
    // POSIX: of -I, -L and -n the last one counts.  One item is what -I takes.
    if (F.first == 'L' || (F.first == 'n' && F.second != "1")) {
      Lines.Insert = false;
      Lines.MaxArgs = ~size_t(0);
    } else if (F.first == 'I') {
      Lines.Insert = true;
    }
    if (F.first == 'n')
      Lines.MaxLines = 0;
    size_t *N = F.first == 'n'   ? &Lines.MaxArgs
                : F.first == 'L' ? &Lines.MaxLines
                : F.first == 'P' ? &Procs
                : F.first == 's' ? &Lines.MaxChars
                                 : nullptr;
    if (!N)
      continue;
    if (StringRef(F.second).getAsInteger(10, *N) || (!*N && F.first != 'P'))
      return S.fail("xargs", "invalid number '" + F.second + "' for -" +
                                 std::string(1, F.first));
  }
  if (Procs == 0 || Procs > 256)
    Procs = 256;

  std::atomic<int> RC{0};
  std::atomic<bool> Stop{false};
  std::mutex Lock, InputLock;
  std::vector<llvm::thread> Threads; // InputLock
  std::function<void()> Work = [&] {
    for (Strings C;;) {
      {
        std::lock_guard<std::mutex> G(InputLock);
        if (Stop || !Lines.nextCommand(C))
          return;
        // Another one takes the next line while this one runs.
        if (Threads.size() + 1 < Procs)
          Threads.emplace_back(Work);
      }
      ShellState Sub = S;
      // With -a the commands may read what is there.
      if (!O.has('a'))
        Sub.FDs[0] = openFile("/dev/null", OpenMode::Read, nullptr);
      if (O.has('t')) {
        std::lock_guard<std::mutex> G(Lock);
        Sub.err(llvm::join(C, " ") + "\n");
      }
      int R = Sub.runCommand(C);
      if (!R)
        continue;
      if (R == 255) {
        RC = 124;
        Stop = true;
      } else if (R == 126 || R == 127 || Sub.Signaled) {
        RC = Sub.Signaled ? 125 : R;
        Stop = true;
      } else if (!Stop) {
        RC = 123;
      }
    }
  };
  Work();
  for (size_t I = 0;; ++I) {
    llvm::thread T;
    {
      std::lock_guard<std::mutex> G(InputLock);
      if (I == Threads.size())
        break;
      T = std::move(Threads[I]);
    }
    T.join();
  }
  if (!Stop && !Lines.Error.empty())
    return S.fail("xargs", Lines.Error);
  return RC;
}

//===----------------------------------------------------------------------===//
// ls
//===----------------------------------------------------------------------===//

namespace {
class List {
public:
  List(ShellState &S, Options &O) : S(S), O(O), W(S) {}
  int run();

private:
  ShellState &S;
  Options &O;
  Writer W;
  int RC = 0;
  struct Item {
    std::string Name, Path;
    fs::file_status St;
    bool Link = false;
  };

  bool get(const std::string &Name, const std::string &Path, bool Operand,
           Item &It);
  void show(std::vector<Item> &Items, bool Total);
  void directory(const std::string &D);
  DirectoryChain Above;
  bool First = true, Many = false;
};
} // namespace

bool List::get(const std::string &Name, const std::string &Path, bool Operand,
               Item &It) {
  It.Name = Name;
  It.Path = Path;
  It.Link = isLink(Path);
  // An operand that is a link to a directory stands for the directory.
  bool Through =
      It.Link && (O.has('L') || (Operand && !O.has('l') && !O.has('d') &&
                                 !O.has('F') && fs::is_directory(Path)));
  if (Through) {
    std::error_code EC = fs::status(Path, It.St);
    if (!EC)
      It.Link = false;
    else if (Operand && O.has('L'))
      RC = S.fail("ls", "cannot access '" + Name + "': " + EC.message(), 2);
    if (!EC || RC == 2)
      return !EC;
  }
  if (std::error_code EC = fs::status(Path, It.St, false)) {
    RC = S.fail("ls", "cannot access '" + Name + "': " + EC.message(), 2);
    return false;
  }
  return true;
}

void List::show(std::vector<Item> &Items, bool Total) {
  llvm::sort(Items, [&](const Item &A, const Item &B) {
    if (O.has('S') && A.St.getSize() != B.St.getSize())
      return A.St.getSize() > B.St.getSize();
    auto X = O.has('u') ? A.St.getLastAccessedTime()
                        : A.St.getLastModificationTime();
    auto Y = O.has('u') ? B.St.getLastAccessedTime()
                        : B.St.getLastModificationTime();
    if (O.has('t') && X != Y)
      return X > Y;
    return A.Name < B.Name;
  });
  if (O.has('r'))
    std::reverse(Items.begin(), Items.end());
  bool Sizes = O.has('s'),
       Long = O.has('l') || O.has('n') || O.has('o') || O.has('g');
  std::vector<std::vector<std::string>> Rows;
  uint64_t Blocks = 0;
  auto Now = std::chrono::system_clock::now();
  for (const Item &I : Items) {
    std::vector<std::string> R;
    char Type = typeLetter(I.St, I.Link);
    unsigned M = I.St.permissions();
    if (O.has('i'))
      R.push_back(std::to_string(I.St.getUniqueID().getFile()));
    if (Long || Sizes) {
#ifdef _WIN32
      uint64_t Size = (I.St.getSize() + 1023) / 1024;
#else
      uint64_t Size = 0;
      struct ::stat Raw;
      if (!(I.Link ? ::lstat : ::stat)(I.Path.c_str(), &Raw))
        Size = Raw.st_blocks / 2;
#endif
      Blocks += Size;
      if (Sizes)
        R.push_back(std::to_string(Size));
    }
    if (Long) {
      std::string P(1, Type == 'f' ? '-' : Type);
      for (int B = 8; B >= 0; --B)
        P += (M >> B) & 1 ? "xwr"[B % 3] : '-';
      if (M & 04000)
        P[3] = P[3] == 'x' ? 's' : 'S';
      if (M & 02000)
        P[6] = P[6] == 'x' ? 's' : 'S';
      if (M & 01000)
        P[9] = P[9] == 'x' ? 't' : 'T';
      R.push_back(P);
      R.push_back(std::to_string(I.St.getLinkCount()));
      std::string User = std::to_string(I.St.getUser()),
                  Group = std::to_string(I.St.getGroup());
#ifdef _WIN32
      User = S.get("USERNAME") ? *S.get("USERNAME") : "user";
      Group = "None";
#else
      if (!O.has('n')) {
        if (const passwd *E = ::getpwuid(I.St.getUser()))
          User = E->pw_name;
        if (const group *E = ::getgrgid(I.St.getGroup()))
          Group = E->gr_name;
      }
#endif
      if (!O.has('g'))
        R.push_back(User);
      if (!O.has('o') && !O.has('G'))
        R.push_back(Group);
      R.push_back(std::to_string(I.St.getSize()));
      auto T = O.has('u') ? I.St.getLastAccessedTime()
                          : I.St.getLastModificationTime();
      ZonedTime Z;
      if (!zonedTime(T, S.get("TZ"), false, Z))
        zonedTime(T, nullptr, true, Z);
      // The time of day only for files of the last half year.
      bool Recent = T <= Now && Now - T < std::chrono::hours(24 * 365 / 2);
      R.push_back(formatTime(Recent ? "%b %e %H:%M" : "%b %e  %Y", Z));
    }
    std::string N = I.Name;
    if (Long && I.Link)
      N += " -> " + linkTarget(I.Path);
    else if (O.has('F') && Type == 'l')
      N += '@';
    if ((O.has('F') || O.has('p')) && Type == 'd')
      N += '/';
    else if (O.has('F') && Type == 'f' && (M & 0111))
      N += '*';
    R.push_back(N);
    Rows.push_back(std::move(R));
  }
  if ((Long || Sizes) && Total)
    W.put("total " + std::to_string(Blocks) + "\n");
  // Columns: names of users to the left, numbers to the right.
  std::vector<size_t> Width;
  for (const auto &R : Rows) {
    Width.resize(std::max(Width.size(), R.size()));
    for (size_t C = 0; C + 1 < R.size(); ++C)
      Width[C] = std::max(Width[C], R[C].size());
  }
  for (const auto &R : Rows) {
    for (size_t C = 0; C + 1 < R.size(); ++C) {
      std::string Fill(Width[C] - R[C].size(), ' ');
      W.put(isDigit(R[C][0]) ? Fill + R[C] : R[C] + Fill);
      W.put(' ');
    }
    W.put(R.back());
    W.put('\n');
  }
}

void List::directory(const std::string &D) {
  std::string P = S.path(D);
  if (!Above.enter(P)) {
    RC = S.fail("ls", D + ": not listing already-listed directory", 2);
    return;
  }
  llvm::scope_exit Leave([&] { Above.leave(); });
  if (Many) {
    if (!First)
      W.put('\n');
    W.put(D + ":\n");
  }
  First = false;
  Strings Kids;
  if (std::error_code EC = listDirectory(P, Kids)) {
    RC = S.fail("ls", "cannot open directory '" + D + "': " + EC.message(), 2);
    return;
  }
  std::vector<Item> Items;
  auto Add = [&](const std::string &N) {
    Item It;
    if (get(N, joinPath(P, N), false, It))
      Items.push_back(It);
  };
  if (O.has('a')) {
    Add(".");
    Add("..");
  }
  for (const std::string &K : Kids)
    if (K[0] != '.' || O.has('a') || O.has('A'))
      Add(K);
  show(Items, true);
  if (O.has('R'))
    for (const Item &It : Items)
      if (typeLetter(It.St, It.Link) == 'd' && It.Name != "." &&
          It.Name != "..")
        directory(joinPath(D, It.Name));
}

int List::run() {
  if (O.Rest.empty())
    O.Rest.push_back(".");
  std::vector<Item> Plain;
  Strings Dirs;
  for (const std::string &F : O.Rest) {
    Item It;
    if (!get(F, S.path(F), true, It))
      continue;
    if (typeLetter(It.St, It.Link) == 'd' && !O.has('d'))
      Dirs.push_back(F);
    else
      Plain.push_back(It);
  }
  First = Plain.empty();
  show(Plain, false);
  Many = O.Rest.size() > 1 || O.has('R');
  llvm::sort(Dirs);
  if (O.has('r'))
    std::reverse(Dirs.begin(), Dirs.end());
  for (const std::string &D : Dirs)
    directory(D);
  return RC;
}

int doLs(ShellState &S, const Strings &Args) {
  Strings A = Args;
  for (std::string &X : A)
    if (X == "--color=auto" || X == "--color=never" || X == "--color=no")
      X = "-1";
  Options O;
  // The output has one name to a line, and names as they are.
  if (!O.parse(S, A, "1aAdlLtrRFpisSnoguGNU",
               {{"all", 'a'},
                {"almost-all", 'A'},
                {"directory", 'd'},
                {"recursive", 'R'},
                {"reverse", 'r'},
                {"dereference", 'L'},
                {"classify", 'F'},
                {"inode", 'i'},
                {"size", 's'},
                {"no-group", 'G'},
                {"numeric-uid-gid", 'n'},
                {"literal", 'N'}}))
    return 2;
  return List(S, O).run();
}

} // namespace gmake
