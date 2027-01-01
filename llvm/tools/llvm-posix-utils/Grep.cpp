//===- Grep.cpp - grep and expr -------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Applets.h"
#include "Files.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/Path.h"
#include <deque>
#include <functional>
#include <utility>

using namespace llvm;

namespace gmake {

//===----------------------------------------------------------------------===//
// grep
//===----------------------------------------------------------------------===//

namespace {
class Grep {
public:
  Grep(ShellState &S, Options &O) : S(S), O(O), W(S) {}
  int run();

private:
  ShellState &S;
  Options &O;
  Writer W;
  std::vector<std::shared_ptr<PosixRegex>> Ps;
  Strings Files;
  DirectoryChain Above;
  Strings Include, Exclude, ExcludeDir;
  size_t Max = ~size_t(0), Before = 0, After = 0;
  bool Names = false, AnyMatch = false, Printed = false;
  char List = 0; // l or L
  int RC = 0;

  bool number(StringRef V, size_t &N) {
    if (!V.getAsInteger(10, N))
      return true;
    S.fail("grep", V.str() + ": invalid context length argument", 2);
    return false;
  }
  bool patterns();
  void collect(const std::string &F, bool Top);
  bool matches(StringRef L) {
    return any_of(Ps, [&](auto &P) { return P->match(L); });
  }
  void prefix(StringRef F, size_t N, uint64_t At, char Sep);
  void parts(StringRef F, StringRef L, size_t N, uint64_t At, char Sep);
  /// False once nothing more is wanted.
  bool file(const std::string &F, FileRef In);
};
} // namespace

bool Grep::patterns() {
  Strings L;
  bool Given = false;
  auto Add = [&](StringRef T) {
    SmallVector<StringRef, 4> X;
    T.split(X, '\n');
    for (StringRef P : X)
      L.push_back(P.str());
    Given = true;
  };
  for (const auto &F : O.Found) {
    if (F.first == 'e') {
      Add(F.second);
    } else if (F.first == 'f') {
      std::string T, Err;
      if (!slurp(S, F.second, T, &Err)) {
        S.fail("grep", F.second + ": " + Err, 2);
        return false;
      }
      Given = true;
      StringRef R = T;
      R.consume_back("\n");
      if (!T.empty())
        Add(R);
    }
  }
  if (!Given) {
    if (O.Rest.empty()) {
      S.fail("grep", "usage: grep [options] pattern [file...]", 2);
      return false;
    }
    Add(O.Rest[0]);
    O.Rest.erase(O.Rest.begin());
  }
  char Kind = O.Name == "fgrep" ? 'F' : O.Name == "egrep" ? 'E' : 'G';
  for (const auto &F : O.Found)
    if (F.first == 'E' || F.first == 'F' || F.first == 'G')
      Kind = F.first;
  unsigned Flags = Kind == 'F'   ? PosixRegex::Literal
                   : Kind == 'E' ? PosixRegex::Extended
                                 : PosixRegex::Basic;
  if (O.has('i'))
    Flags |= PosixRegex::IgnoreCase;
  if (O.has('x'))
    Flags |= PosixRegex::WholeLine;
  else if (O.has('w'))
    Flags |= PosixRegex::Words;
  if (byteLocale(S))
    Flags |= PosixRegex::Bytes;
  llvm::sort(L);
  L.erase(std::unique(L.begin(), L.end()), L.end());
  for (const std::string &P : L) {
    std::string Err;
    auto R = PosixRegex::compile(P, Flags, &Err);
    if (!R) {
      S.fail("grep", Err, 2);
      return false;
    }
    Ps.push_back(std::move(R));
  }
  return true;
}

static bool anyGlob(const Strings &L, StringRef Name) {
  return any_of(L, [&](const std::string &P) { return globMatch(P, Name); });
}

void Grep::collect(const std::string &F, bool Top) {
  std::string P = S.path(F);
  StringRef Base = StringRef(F).rtrim('/').rsplit('/').second;
  if (Base.empty())
    Base = F;
  if (F != "-" && sys::fs::is_directory(P)) {
    if (!Top && (anyGlob(ExcludeDir, Base) ||
                 (!O.has('R') && sys::fs::is_symlink_file(P))))
      return;
    if (!Above.enter(P)) {
      if (!O.has('s'))
        S.err("grep: " + F + ": warning: recursive directory loop\n");
      return;
    }
    std::error_code EC;
    Strings Kids;
    for (sys::fs::directory_iterator I(P, EC), E; I != E && !EC;
         I.increment(EC))
      Kids.push_back(sys::path::filename(I->path()).str());
    if (EC) {
      if (!O.has('s'))
        S.fail("grep", F + ": " + EC.message());
      RC = 2;
    }
    llvm::sort(Kids);
    for (const std::string &K : Kids)
      collect(F == "." && O.Rest.empty() ? K : joinPath(F, K), false);
    Above.leave();
    return;
  }
  if (!Top && !O.has('R') && sys::fs::is_symlink_file(P))
    return;
  if (F != "-" &&
      (anyGlob(Exclude, Base) || (!Include.empty() && !anyGlob(Include, Base))))
    return;
  Files.push_back(F);
}

void Grep::prefix(StringRef F, size_t N, uint64_t At, char Sep) {
  if (Names) {
    W.put(F);
    W.put(O.has('Z') ? '\0' : Sep);
  }
  if (O.has('n'))
    W.put(std::to_string(N) + Sep);
  if (O.has('b'))
    W.put(std::to_string(At) + Sep);
}

/// -o: what matched, one part to a line.
void Grep::parts(StringRef F, StringRef L, size_t N, uint64_t At, char Sep) {
  size_t Pos = 0;
  while (Pos <= L.size()) {
    StringRef Best;
    for (auto &P : Ps) {
      SmallVector<StringRef, 4> G;
      size_t From = Pos;
      // An empty match prints nothing, but a longer one may follow.
      while (From <= L.size() && P->match(L, From, &G) && G[0].empty()) {
        From = G[0].data() - L.data();
        if (From >= L.size()) {
          From = L.size() + 1;
          break;
        }
        decodeChar(L, From);
      }
      if (From > L.size() || G.empty() || G[0].empty())
        continue;
      if (Best.empty() || G[0].data() < Best.data() ||
          (G[0].data() == Best.data() && G[0].size() > Best.size()))
        Best = G[0];
    }
    if (Best.empty())
      return;
    prefix(F, N, At + (Best.data() - L.data()), Sep);
    W.put(Best);
    W.put(O.has('z') ? '\0' : '\n');
    Pos = Best.end() - L.begin();
  }
}

bool Grep::file(const std::string &F, FileRef In) {
  char Delim = O.has('z') ? '\0' : '\n';
  std::string Name = F == "-" ? "(standard input)" : F;
  LineReader R(std::move(In), &W, Delim);
  bool Lines = !O.has('q') && !List && !O.has('c');
  struct Line {
    size_t N;
    uint64_t At;
    std::string Text;
  };
  std::deque<Line> Past;
  size_t N = 0, Count = 0, Rest = 0, Last = 0;
  uint64_t At = 0, Next = 0; // where the line starts, and the one after it
  bool Binary = false;
  StringRef L;
  auto Show = [&](size_t Num, uint64_t At, StringRef T, char Sep) {
    if ((Before || After || O.has('A') || O.has('B') || O.has('C')) &&
        Printed && (!Last || Num != Last + 1))
      W.put("--\n");
    if (O.has('o')) {
      // Around the lines that count only -v has something to show.
      if (Sep == ':' || O.has('v'))
        parts(Name, T, Num, At, Sep);
    } else {
      prefix(Name, Num, At, Sep);
      W.put(T);
      W.put(Delim);
    }
    Printed = true;
    Last = Num;
  };
  if (Max == 0)
    return true;
  while (W.ok() && R.next(L)) {
    ++N;
    At = std::exchange(Next, Next + L.size() + 1);
    if (Delim == '\n' && !O.has('a') && L.contains('\0')) {
      if (O.has('I')) {
        Count = 0;
        break;
      }
      Binary = true;
    }
    bool M = Count < Max && matches(L) != O.has('v');
    if (!M) {
      if (Count >= Max && !Rest)
        break;
      if (Lines && Rest) {
        --Rest;
        Show(N, At, L, '-');
      } else if (Lines && Before) {
        Past.push_back({N, At, L.str()});
        if (Past.size() > Before)
          Past.pop_front();
      }
      continue;
    }
    ++Count;
    AnyMatch = true;
    if (O.has('q'))
      return false;
    if (List)
      break;
    if (!Lines) {
      if (Count >= Max)
        break;
      continue;
    }
    if (Binary) {
      W.flush();
      S.err("grep: " + Name + ": binary file matches\n");
      break;
    }
    for (auto &P : Past)
      Show(P.N, P.At, P.Text, '-');
    Past.clear();
    Show(N, At, L, ':');
    Rest = After;
    if (Count >= Max && !Rest)
      break;
  }
  if (List) {
    if (!O.has('q') && (List == 'l') == (Count > 0)) {
      W.put(Name);
      W.put(O.has('Z') ? '\0' : '\n');
    }
  } else if (O.has('c') && !O.has('q')) {
    if (Names)
      W.put(Name + (O.has('Z') ? std::string(1, '\0') : ":"));
    W.put(std::to_string(Count) + "\n");
  }
  return W.ok();
}

int Grep::run() {
  size_t Around = 0;
  for (const auto &F : O.Found) {
    switch (F.first) {
    case 'l':
    case 'L':
      List = F.first;
      break;
    case 'm':
      if (!number(F.second, Max))
        return 2;
      break;
    case 'A':
      if (!number(F.second, After))
        return 2;
      break;
    case 'B':
      if (!number(F.second, Before))
        return 2;
      break;
    case 'C':
      if (!number(F.second, Around))
        return 2;
      break;
    case '\1':
      Include.push_back(F.second);
      break;
    case '\2':
      Exclude.push_back(F.second);
      break;
    case '\3':
      ExcludeDir.push_back(StringRef(F.second).rtrim('/').str());
      break;
    case '\4':
      if (F.second == "always")
        return S.fail("grep", "unsupported option '--color=always'", 2);
      break;
    }
  }
  // -A and -B count more than -C, wherever they stand.
  if (!O.has('A'))
    After = Around;
  if (!O.has('B'))
    Before = Around;
  if (!patterns())
    return 2;
  bool Deep = O.has('r') || O.has('R');
  if (O.Rest.empty())
    collect(Deep ? "." : "-", true);
  for (const std::string &F : O.Rest) {
    if (!Deep && F != "-" && sys::fs::is_directory(S.path(F))) {
      if (!O.has('s'))
        S.fail("grep", F + ": Is a directory");
      RC = 2;
      continue;
    }
    if (Deep)
      collect(F, true);
    else
      Files.push_back(F);
  }
  for (const auto &F : O.Found)
    if (F.first == 'H' || F.first == 'h')
      Names = F.first == 'H';
  if (!O.has('H') && !O.has('h'))
    Names = Deep ? O.Rest.empty() || O.Rest.size() > 1 ||
                       sys::fs::is_directory(S.path(O.Rest[0]))
                 : O.Rest.size() > 1;
  // What goes into a file that is read as well would be found again, and so on.
  sys::fs::file_status Target;
  bool Whole = Max > 1 && !List && !O.has('q') && !O.has('c') && fdOf(S, 1) &&
               !sys::fs::status(fdOf(S, 1)->fd(), Target) &&
               Target.type() == sys::fs::file_type::regular_file;
  for (const std::string &F : Files) {
    std::string Err;
    FileRef In = openInput(S, F, &Err);
    if (!In) {
      if (!O.has('s'))
        S.fail("grep", F + ": " + Err);
      RC = 2;
      continue;
    }
    sys::fs::file_status St;
    if (Whole && !sys::fs::status(In->fd(), St) &&
        St.getUniqueID() == Target.getUniqueID()) {
      if (!O.has('s'))
        S.fail("grep", (F == "-" ? "(standard input)" : F) +
                           ": input file is also the output");
      RC = 2;
      continue;
    }
    bool More = file(F, In);
    if (std::error_code EC = takeReadError()) {
      if (!O.has('s'))
        S.fail("grep", F + ": " + EC.message());
      RC = 2;
    }
    if (!More) {
      if (O.has('q'))
        return 0;
      break;
    }
  }
  return RC ? RC : !AnyMatch;
}

int doGrep(ShellState &S, const Strings &Args) {
  Strings A = Args;
  // grep -2
  for (size_t I = 1; I < A.size() && A[I] != "--"; ++I)
    if (A[I].size() > 1 && A[I][0] == '-' && all_of(A[I].substr(1), isDigit) &&
        (I == 1 || (A[I - 1] != "-e" && A[I - 1] != "-f")))
      A[I] = "-C" + A[I].substr(1);
  for (std::string &X : A)
    if (X == "--color" || X == "--colour")
      X = "--color=auto";
  Options O;
  if (!O.parse(S, A, "EFGivnbclLqshHwxoarRe:f:m:A:B:C:zZIyU\1:\2:\3:\4:\5",
               {{"extended-regexp", 'E'},
                {"fixed-strings", 'F'},
                {"basic-regexp", 'G'},
                {"ignore-case", 'i'},
                {"invert-match", 'v'},
                {"line-number", 'n'},
                {"byte-offset", 'b'},
                {"count", 'c'},
                {"files-with-matches", 'l'},
                {"files-without-match", 'L'},
                {"quiet", 'q'},
                {"silent", 'q'},
                {"no-messages", 's'},
                {"no-filename", 'h'},
                {"with-filename", 'H'},
                {"word-regexp", 'w'},
                {"line-regexp", 'x'},
                {"only-matching", 'o'},
                {"text", 'a'},
                {"binary", 'U'},
                {"regexp", 'e'},
                {"file", 'f'},
                {"max-count", 'm'},
                {"after-context", 'A'},
                {"before-context", 'B'},
                {"context", 'C'},
                {"null-data", 'z'},
                {"null", 'Z'},
                {"recursive", 'r'},
                {"dereference-recursive", 'R'},
                {"include", '\1'},
                {"exclude", '\2'},
                {"exclude-dir", '\3'},
                {"color", '\4'},
                {"colour", '\4'},
                {"line-buffered", '\5'}}))
    return 2;
  for (auto &F : O.Found)
    if (F.first == 'y')
      F.first = 'i';
  Grep G(S, O);
  return G.run();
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
  unsigned Skip = 0; // the value of an operand that does not count
  bool Bytes = byteLocale(S);

  void fail(StringRef M) {
    if (!Bad)
      S.fail("expr", M, 2);
    Bad = true;
  }
  static bool isInt(StringRef V, long long &N) {
    return !V.empty() && !V.getAsInteger(10, N);
  }
  long long number(StringRef V) {
    long long N = 0;
    if (!isInt(V, N) && !Skip)
      fail("non-integer argument");
    return N;
  }
  size_t length(StringRef V) { return textLength(V, Bytes); }
  static bool isNull(StringRef V) {
    long long N;
    return V.empty() || (isInt(V, N) && N == 0);
  }
  bool at(StringRef O) { return I < A.size() && A[I] == O; }

  std::string orExpr() {
    std::string L = andExpr();
    while (at("|")) {
      ++I;
      bool Known = !isNull(L);
      Skip += Known;
      std::string R = andExpr();
      Skip -= Known;
      L = !isNull(L) ? L : !isNull(R) ? R : "0";
    }
    return L;
  }
  std::string andExpr() {
    std::string L = compare();
    while (at("&")) {
      ++I;
      bool Known = isNull(L);
      Skip += Known;
      std::string R = compare();
      Skip -= Known;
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
      long long X = number(L), Y = number(R), Z;
      if (Skip)
        continue;
      if (Plus ? AddOverflow(X, Y, Z) : SubOverflow(X, Y, Z))
        fail("integer result too large");
      L = std::to_string(Z);
    }
    return L;
  }
  std::string product() {
    std::string L = matchExpr();
    while (at("*") || at("/") || at("%")) {
      char O = A[I++][0];
      std::string R = matchExpr();
      long long X = number(L), Y = number(R), Z = 0;
      if (Skip)
        continue;
      if (O != '*' && Y == 0) {
        fail("division by zero");
        return "0";
      }
      if (O == '*' ? MulOverflow(X, Y, Z)
                   : X == std::numeric_limits<long long>::min() && Y == -1) {
        if (O != '%')
          fail("integer result too large");
      } else if (O != '*') {
        Z = O == '/' ? X / Y : X % Y;
      }
      L = std::to_string(Z);
    }
    return L;
  }
  std::string match(const std::string &V, const std::string &P) {
    if (Skip)
      return "";
    std::string Err;
    auto Q =
        PosixRegex::compile(P, Bytes ? unsigned(PosixRegex::Bytes) : 0u, &Err);
    if (!Q) {
      fail(Err);
      return "";
    }
    // The leftmost match is at the start if there is one.
    SmallVector<StringRef, 4> M;
    if (!Q->match(V, 0, &M) || M[0].data() != StringRef(V).data())
      return Q->groups() ? "" : "0";
    if (Q->groups())
      return M[1].str();
    return std::to_string(length(M[0]));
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
      fail("syntax error: missing argument");
      return "";
    }
    std::string W = A[I++];
    if (W == "(") {
      std::string V = orExpr();
      if (at(")"))
        ++I;
      else
        fail("syntax error: expecting ')'");
      return V;
    }
    if (W == ")") {
      fail("syntax error: unexpected ')'");
      return "";
    }
    size_t Left = A.size() - I;
    if (W == "+" && Left >= 1)
      return A[I++];
    if (W == "length" && Left >= 1)
      return std::to_string(length(primary()));
    if (W == "match" && Left >= 2) {
      std::string V = primary();
      return match(V, primary());
    }
    if (W == "substr" && Left >= 3) {
      std::string V = primary();
      long long P = 0, N = 0;
      bool Ok = isInt(primary(), P);
      Ok &= isInt(primary(), N);
      return !Ok || P < 1 || N < 1 ? "" : textSlice(V, P - 1, N, Bytes).str();
    }
    if (W == "index" && Left >= 2) {
      std::string V = primary(), Set = primary();
      size_t N = 0;
      for (size_t K = 0; K < V.size();) {
        size_t B = K;
        if (Bytes)
          ++K;
        else
          decodeChar(V, K);
        ++N;
        if (StringRef(Set).contains(StringRef(V).slice(B, K)))
          return std::to_string(N);
      }
      return "0";
    }
    return W;
  }
};
} // namespace

int doExpr(ShellState &S, const Strings &Args) {
  Expr E{S, Args};
  if (Args.size() > 1 && Args[1] == "--")
    E.I = 2;
  std::string V = E.orExpr();
  if (!E.Bad && E.I != Args.size())
    E.fail("syntax error: unexpected argument '" + Args[E.I] + "'");
  if (E.Bad)
    return 2;
  S.out(V + "\n");
  return Expr::isNull(V);
}

} // namespace gmake
