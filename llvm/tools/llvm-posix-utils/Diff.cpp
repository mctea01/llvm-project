//===- Diff.cpp - diff and cmp --------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Applets.h"
#include "Files.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/Support/Chrono.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/Path.h"
#include <cmath>
#include <set>

using namespace llvm;

namespace gmake {

namespace {
/// Lines [A, AEnd) of the first file became [B, BEnd) of the second one.
struct Change {
  size_t A, AEnd, B, BEnd;
};

class Diff {
public:
  Diff(ShellState &S, Options &O, const Strings &Args) : S(S), O(O), W(S) {
    size_t Next = 0;
    for (const std::string &A : ArrayRef(Args).drop_front()) {
      if (Next < O.Rest.size() && A == O.Rest[Next])
        ++Next;
      else
        Given += " " + A;
    }
  }
  int run();

private:
  ShellState &S;
  Options &O;
  Writer W;
  size_t Context = 0;
  bool Unified = false;
  Strings Labels, Skip;
  std::string Given; // the options, for the line that -r prints

  int fail(const Twine &M) { return S.fail("diff", M.str(), 2); }
  std::string normalize(StringRef L) const;
  std::vector<Change> compare(ArrayRef<StringRef> A, ArrayRef<StringRef> B);
  int files(const std::string &A, const std::string &B, bool Inside);
  DirectoryChain Above[2];
  int directories(const std::string &A, const std::string &B);
  void header(StringRef Mark, const std::string &F, size_t N);
};
} // namespace

/// The line as -b, -w and -i see it.
std::string Diff::normalize(StringRef L) const {
  std::string R;
  if (O.has('w')) {
    for (char C : L)
      if (!isSpace(C))
        R += C;
  } else if (O.has('b') || O.has('Z')) {
    L = L.rtrim();
    if (!O.has('b'))
      R = L.str();
    else
      for (size_t I = 0; I < L.size(); ++I) {
        if (!isSpace(L[I]))
          R += L[I];
        else if (R.empty() || R.back() != ' ')
          R += ' ';
      }
  } else {
    // A newline is there for a last line without one; see below.
    bool Open = L.consume_back("\n");
    if (O.has('\5'))
      L.consume_back("\r");
    R = L.str();
    if (Open)
      R += '\n';
  }
  return O.has('i') ? StringRef(R).lower() : R;
}

/// Myers' algorithm in linear space.
std::vector<Change> Diff::compare(ArrayRef<StringRef> A,
                                  ArrayRef<StringRef> B) {
  // Equal lines have equal numbers.
  StringMap<unsigned> Ids;
  auto Number = [&](ArrayRef<StringRef> L) {
    std::vector<unsigned> R;
    for (StringRef X : L)
      R.push_back(
          Ids.try_emplace(normalize(X), static_cast<unsigned>(Ids.size()))
              .first->second);
    return R;
  };
  const std::vector<unsigned> AllX = Number(A), AllY = Number(B);
  std::vector<bool> Gone(AllX.size()), New(AllY.size());
  // Lines that the other file does not have are out of question.
  std::vector<unsigned> X, Y;
  std::vector<size_t> AtX, AtY;
  auto Keep = [&](const std::vector<unsigned> &L,
                  const std::vector<unsigned> &Other, std::vector<bool> &Out,
                  std::vector<unsigned> &R, std::vector<size_t> &At) {
    std::vector<bool> Has(Ids.size());
    for (unsigned N : Other)
      Has[N] = true;
    for (size_t I = 0; I < L.size(); ++I) {
      if (Has[L[I]]) {
        R.push_back(L[I]);
        At.push_back(I);
      } else {
        Out[I] = true;
      }
    }
  };
  Keep(AllX, AllY, Gone, X, AtX);
  Keep(AllY, AllX, New, Y, AtY);
  // More effort than this is not worth the shortest result.
  const int64_t Limit =
      std::max<int64_t>(1024, std::sqrt(double(X.size() + Y.size())));
  std::vector<int64_t> Fwd(X.size() + Y.size() + 3), Back(Fwd.size());

  struct Box {
    int64_t A, AEnd, B, BEnd;
  };
  std::vector<Box> Work{
      {0, static_cast<int64_t>(X.size()), 0, static_cast<int64_t>(Y.size())}};
  while (!Work.empty()) {
    Box Q = Work.back();
    Work.pop_back();
    while (Q.A < Q.AEnd && Q.B < Q.BEnd && X[Q.A] == Y[Q.B])
      ++Q.A, ++Q.B;
    while (Q.A < Q.AEnd && Q.B < Q.BEnd && X[Q.AEnd - 1] == Y[Q.BEnd - 1])
      --Q.AEnd, --Q.BEnd;
    auto Differ = [&] {
      for (int64_t I = Q.A; I < Q.AEnd; ++I)
        Gone[AtX[I]] = true;
      for (int64_t I = Q.B; I < Q.BEnd; ++I)
        New[AtY[I]] = true;
    };
    if (Q.A == Q.AEnd || Q.B == Q.BEnd) {
      Differ();
      continue;
    }
    int64_t N = Q.AEnd - Q.A, M = Q.BEnd - Q.B, Delta = N - M;
    int64_t Size = N + M + 2, Mid = (N + M + 1) / 2;
    auto At = [&](std::vector<int64_t> &V, int64_t K) -> int64_t & {
      return V[(K % Size + Size) % Size];
    };
    At(Fwd, 1) = 0;
    At(Back, 1) = 0;
    int64_t MX = 0, MY = 0;
    bool Found = false;
    for (int64_t D = 0; D <= Mid && !Found; ++D) {
      for (int64_t K = -D + 2 * std::max<int64_t>(0, D - M);
           K <= D - 2 * std::max<int64_t>(0, D - N) && !Found; K += 2) {
        int64_t I = K == -D || (K != D && At(Fwd, K - 1) < At(Fwd, K + 1))
                        ? At(Fwd, K + 1)
                        : At(Fwd, K - 1) + 1;
        int64_t J = I - K;
        while (I < N && J < M && X[Q.A + I] == Y[Q.B + J])
          ++I, ++J;
        At(Fwd, K) = I;
        int64_t Z = Delta - K;
        if (Delta % 2 && Z >= -(D - 1) && Z <= D - 1 && I + At(Back, Z) >= N) {
          MX = I, MY = J;
          Found = true;
        }
      }
      for (int64_t K = -D + 2 * std::max<int64_t>(0, D - M);
           K <= D - 2 * std::max<int64_t>(0, D - N) && !Found; K += 2) {
        int64_t I = K == -D || (K != D && At(Back, K - 1) < At(Back, K + 1))
                        ? At(Back, K + 1)
                        : At(Back, K - 1) + 1;
        int64_t J = I - K;
        while (I < N && J < M && X[Q.AEnd - 1 - I] == Y[Q.BEnd - 1 - J])
          ++I, ++J;
        At(Back, K) = I;
        int64_t Z = Delta - K;
        if (Delta % 2 == 0 && Z >= -D && Z <= D && I + At(Fwd, Z) >= N) {
          MX = N - I, MY = M - J;
          Found = true;
        }
      }
      if (!Found && D == Limit) {
        // Go on from where most is done.
        for (int64_t K = -D + 2 * std::max<int64_t>(0, D - M);
             K <= D - 2 * std::max<int64_t>(0, D - N); K += 2) {
          int64_t I = std::min(At(Fwd, K), N), J = I - K;
          if (J >= 0 && J <= M && I + J > MX + MY)
            MX = I, MY = J;
        }
        Found = true;
      }
    }
    if ((MX == 0 && MY == 0) || (MX == N && MY == M)) {
      // Nothing in common.
      Differ();
      continue;
    }
    Work.push_back({Q.A + MX, Q.AEnd, Q.B + MY, Q.BEnd});
    Work.push_back({Q.A, Q.A + MX, Q.B, Q.B + MY});
  }

  // Move each change down as far as it goes, which joins those that touch.
  auto Slide = [](std::vector<bool> &V, const std::vector<unsigned> &L) {
    for (size_t I = 0; I < V.size();) {
      if (!V[I]) {
        ++I;
        continue;
      }
      size_t B = I, E = I;
      while (E < V.size() && V[E])
        ++E;
      while (E < V.size() && L[B] == L[E]) {
        V[B++] = false;
        V[E++] = true;
        while (E < V.size() && V[E])
          ++E;
      }
      I = E;
    }
  };
  Slide(Gone, AllX);
  Slide(New, AllY);

  std::vector<Change> R;
  for (size_t I = 0, J = 0; I < Gone.size() || J < New.size();) {
    if ((I < Gone.size() && Gone[I]) || (J < New.size() && New[J])) {
      Change C{I, I, J, J};
      while (I < Gone.size() && Gone[I])
        ++I;
      while (J < New.size() && New[J])
        ++J;
      C.AEnd = I;
      C.BEnd = J;
      // -B: only blank lines.
      auto Blank = [](StringRef L) { return L.trim("\r").empty(); };
      if (!O.has('B') || !all_of(A.slice(C.A, C.AEnd - C.A), Blank) ||
          !all_of(B.slice(C.B, C.BEnd - C.B), Blank))
        R.push_back(C);
    } else {
      ++I;
      ++J;
    }
  }
  return R;
}

void Diff::header(StringRef Mark, const std::string &F, size_t N) {
  W.put(Mark);
  if (N < Labels.size()) {
    W.put(" " + Labels[N] + "\n");
    return;
  }
  sys::fs::file_status St;
  sys::TimePoint<> T;
  if (F == "-")
    T = std::chrono::time_point_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now());
  else if (!sys::fs::status(S.path(F), St))
    T = St.getLastModificationTime();
  std::string Time;
  raw_string_ostream OS(Time);
  OS << formatv("{0:%Y-%m-%d %H:%M:%S.%N %z}", T);
  W.put(" " + F + "\t" + Time + "\n");
}

static SmallVector<StringRef, 0> lines(StringRef T, bool &Open) {
  SmallVector<StringRef, 0> L;
  Open = !T.empty() && T.back() != '\n';
  if (T.empty())
    return L;
  T.split(L, '\n');
  if (!Open)
    L.pop_back();
  return L;
}

int Diff::files(const std::string &A, const std::string &B, bool Inside) {
  std::string T[2], Err;
  const std::string *F[2] = {&A, &B};
  for (int I = 0; I < 2; ++I) {
    if (O.has('N') && *F[I] != "-" && !pathExists(S.path(*F[I])))
      continue;
    if (!slurp(S, *F[I], T[I], &Err))
      return fail(*F[I] + ": " + Err);
  }
  auto Same = [&] {
    if (O.has('s'))
      W.put("Files " + A + " and " + B + " are identical\n");
    return 0;
  };
  if (T[0] == T[1])
    return Same();
  bool Binary =
      !O.has('a') && (StringRef(T[0]).take_front(8192).contains('\0') ||
                      StringRef(T[1]).take_front(8192).contains('\0'));
  bool Loose = O.has('b') || O.has('w') || O.has('i') || O.has('B') ||
               O.has('Z') || O.has('\5');
  if (Binary || (O.has('q') && !Loose)) {
    W.put((Binary && !O.has('q') ? "Binary files " : "Files ") + A + " and " +
          B + " differ\n");
    return 1;
  }
  bool Open[2];
  SmallVector<StringRef, 0> X = lines(T[0], Open[0]), Y = lines(T[1], Open[1]);
  // A missing newline at the end is a difference of the last line, unless white
  // space doesn't count.
  std::string Last[2];
  if (!O.has('b') && !O.has('w') && !O.has('Z'))
    for (int I = 0; I < 2; ++I)
      if (Open[I]) {
        auto &L = I ? Y : X;
        Last[I] = L.back().str() + "\n";
        L.back() = Last[I];
      }
  std::vector<Change> C = compare(X, Y);
  if (C.empty())
    return Same();
  if (O.has('q')) {
    W.put("Files " + A + " and " + B + " differ\n");
    return 1;
  }
  if (Inside)
    W.put("diff" + Given + " " + A + " " + B + "\n");
  auto Put = [&](StringRef Mark, int I, size_t N) {
    auto &L = I ? Y : X;
    W.put(Mark);
    StringRef Text = L[N];
    if (Open[I] && N + 1 == L.size()) {
      Text.consume_back("\n");
      W.put(Text);
      W.put("\n\\ No newline at end of file\n");
    } else {
      W.put(Text);
      W.put("\n");
    }
  };
  if (!Unified) {
    auto Range = [](size_t From, size_t To) {
      std::string R = std::to_string(From == To ? From : From + 1);
      return To > From + 1 ? R + "," + std::to_string(To) : R;
    };
    for (const Change &H : C) {
      char K = H.A == H.AEnd ? 'a' : H.B == H.BEnd ? 'd' : 'c';
      W.put(Range(H.A, H.AEnd) + K + Range(H.B, H.BEnd) + "\n");
      for (size_t I = H.A; I < H.AEnd; ++I)
        Put("< ", 0, I);
      if (K == 'c')
        W.put("---\n");
      for (size_t I = H.B; I < H.BEnd; ++I)
        Put("> ", 1, I);
    }
    return 1;
  }
  header("---", A, 0);
  header("+++", B, 1);
  for (size_t I = 0; I < C.size();) {
    size_t J = I + 1;
    while (J < C.size() && C[J].A - C[J - 1].AEnd <= 2 * Context)
      ++J;
    size_t Lead = std::min(Context, C[I].A);
    size_t From = C[I].A - Lead, FromB = C[I].B - Lead;
    size_t To = std::min(C[J - 1].AEnd + Context, X.size());
    size_t ToB = C[J - 1].BEnd + (To - C[J - 1].AEnd);
    auto Range = [](size_t B, size_t E) {
      std::string R = std::to_string(B == E ? B : B + 1);
      return E - B == 1 ? R : R + "," + std::to_string(E - B);
    };
    W.put("@@ -" + Range(From, To) + " +" + Range(FromB, ToB) + " @@\n");
    size_t P = From;
    for (; I < J; ++I) {
      for (; P < C[I].A; ++P)
        Put(" ", 0, P);
      for (; P < C[I].AEnd; ++P)
        Put("-", 0, P);
      for (size_t K = C[I].B; K < C[I].BEnd; ++K)
        Put("+", 1, K);
    }
    for (; P < To; ++P)
      Put(" ", 0, P);
  }
  return 1;
}

int Diff::directories(const std::string &A, const std::string &B) {
  if (sys::fs::equivalent(S.path(A), S.path(B)))
    return 0;
  auto Loop = [&](const std::string &D) {
    return fail(D + ": recursive directory loop");
  };
  if (!Above[0].enter(S.path(A)))
    return Loop(A);
  llvm::scope_exit LeaveA([&] { Above[0].leave(); });
  if (!Above[1].enter(S.path(B)))
    return Loop(B);
  llvm::scope_exit LeaveB([&] { Above[1].leave(); });
  std::set<std::string> Names[2];
  for (int I = 0; I < 2; ++I) {
    const std::string &D = I ? B : A;
    std::error_code EC;
    if (O.has('N') && !pathExists(S.path(D)))
      continue;
    for (sys::fs::directory_iterator It(S.path(D), EC), E; It != E && !EC;
         It.increment(EC)) {
      std::string N = sys::path::filename(It->path()).str();
      if (none_of(Skip, [&](auto &P) { return globMatch(P, N); }))
        Names[I].insert(N);
    }
    if (EC)
      return fail(D + ": " + EC.message());
  }
  std::set<std::string> All = Names[0];
  All.insert(Names[1].begin(), Names[1].end());
  int RC = 0;
  for (const std::string &N : All) {
    bool InA = Names[0].count(N), InB = Names[1].count(N);
    std::string X = joinPath(A, N), Y = joinPath(B, N);
    bool DirA = sys::fs::is_directory(S.path(X)),
         DirB = sys::fs::is_directory(S.path(Y));
    if ((InA && InB) || O.has('N')) {
      if ((DirA || !InA) && (DirB || !InB)) {
        if (O.has('r'))
          RC = std::max(RC, directories(X, Y));
        else if (InA && InB)
          W.put("Common subdirectories: " + X + " and " + Y + "\n");
      } else if (DirA != DirB) {
        W.put("File " + X + " is a " +
              (DirA ? "directory while file " : "regular file while file ") +
              Y + " is a " + (DirB ? "directory\n" : "regular file\n"));
        RC = std::max(RC, 1);
      } else {
        RC = std::max(RC, files(X, Y, true));
      }
      continue;
    }
    W.put("Only in " + (InA ? A : B) + ": " + N + "\n");
    RC = std::max(RC, 1);
  }
  return RC;
}

int Diff::run() {
  for (const auto &F : O.Found) {
    switch (F.first) {
    case 'u':
      Unified = true;
      Context = std::max<size_t>(Context, 3);
      break;
    case 'U': {
      // The widest of them counts.
      size_t N;
      if (StringRef(F.second).getAsInteger(10, N))
        return fail("invalid context length '" + F.second + "'");
      Unified = true;
      Context = std::max(Context, N);
      break;
    }
    case 'L':
      Labels.push_back(F.second);
      break;
    case 'x':
      Skip.push_back(F.second);
      break;
    }
  }
  if (O.Rest.size() != 2)
    return fail(O.Rest.size() < 2 ? "missing operand"
                                  : "extra operand '" + O.Rest[2] + "'");
  std::string A = O.Rest[0], B = O.Rest[1];
  bool DirA = A != "-" && sys::fs::is_directory(S.path(A)),
       DirB = B != "-" && sys::fs::is_directory(S.path(B));
  if (DirA && DirB)
    return directories(A, B);
  // A file and a directory: the file of that name in it.
  if (DirA)
    A = joinPath(A, sys::path::filename(B));
  else if (DirB)
    B = joinPath(B, sys::path::filename(A));
  return files(A, B, false);
}

int doDiff(ShellState &S, const Strings &Args) {
  Strings A;
  for (const std::string &X : Args) {
    StringRef V = X;
    if (V == "--unified")
      A.push_back("-u");
    else if (V.consume_front("--unified="))
      A.push_back("-U" + V.str());
    else if (V != "--normal")
      A.push_back(X);
  }
  Options O;
  if (!O.parse(S, A, "uU:qrNabBwisL:x:Z\5",
               {{"brief", 'q'},
                {"recursive", 'r'},
                {"new-file", 'N'},
                {"text", 'a'},
                {"ignore-space-change", 'b'},
                {"ignore-all-space", 'w'},
                {"ignore-blank-lines", 'B'},
                {"ignore-case", 'i'},
                {"ignore-trailing-space", 'Z'},
                {"strip-trailing-cr", '\5'},
                {"report-identical-files", 's'},
                {"label", 'L'},
                {"exclude", 'x'}}))
    return 2;
  Diff D(S, O, Args);
  return D.run();
}

//===----------------------------------------------------------------------===//
// cmp
//===----------------------------------------------------------------------===//

int doCmp(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "slbn:i:",
               {{"print-bytes", 'b'},
                {"silent", 's'},
                {"quiet", 's'},
                {"verbose", 'l'},
                {"bytes", 'n'},
                {"ignore-initial", 'i'}}))
    return 2;
  if (O.Rest.empty() || O.Rest.size() > 4)
    return S.fail("cmp",
                  O.Rest.empty() ? "missing operand"
                                 : "extra operand '" + O.Rest[4] + "'",
                  2);
  if (O.Rest.size() == 1)
    O.Rest.push_back("-");
  if (O.has('s') && O.has('l'))
    return S.fail("cmp", "options -l and -s are incompatible", 2);
  uint64_t Skip[2] = {0, 0}, Max = UINT64_MAX;
  auto Number = [&](StringRef V, uint64_t &N, StringRef Option) {
    StringRef Unit = V;
    N = 0;
    // A unit alone is one of it.
    bool Bad = Unit.empty() ||
               (isDigit(Unit[0]) ? Unit.consumeInteger(0, N) : (N = 1, false));
    uint64_t By = Unit == "b" ? 0 : unitOf(Unit);
    if (!Bad && By && N <= UINT64_MAX / By) {
      N *= By;
      return true;
    }
    S.fail("cmp", ("invalid " + Option + " value '" + V + "'").str(), 2);
    return false;
  };
  if (O.has('i')) {
    auto [A, B] = O.value('i').split(':');
    if (!Number(A, Skip[0], "--ignore-initial") ||
        !Number(B.empty() ? A : B, Skip[1], "--ignore-initial"))
      return 2;
  }
  for (size_t I = 2; I < O.Rest.size(); ++I)
    if (!Number(O.Rest[I], Skip[I - 2], "--ignore-initial"))
      return 2;
  if (O.has('n') && !Number(O.value('n'), Max, "--bytes"))
    return 2;
  // What is compared comes as it is there: an input may stay open after the
  // last byte that counts.
  struct Input {
    FileRef F;
    std::vector<char> Buf = std::vector<char>(65536);
    StringRef Have;
    bool AtEnd = false;
  } In[2];
  std::string Err;
  auto Fail = [&](int I) {
    if (!O.has('s') || In[I].F || Err == "Is a directory")
      S.fail("cmp", O.Rest[I] + ": " + Err);
    return 2;
  };
  for (int I = 0; I < 2; ++I)
    if (!(In[I].F = openInput(S, O.Rest[I], &Err)))
      return Fail(I);
  if (O.Rest[0] == "-" && O.Rest[1] == "-" && Skip[0] == Skip[1])
    return 0;
  // -l aligns the numbers for the smaller of the two, if that is known.
  uint64_t Size = std::min<uint64_t>(Max, INT64_MAX);
  for (int I = 0; I < 2 && O.has('l'); ++I) {
    sys::fs::file_status St;
    if (!sys::fs::status(In[I].F->fd(), St) &&
        St.type() == sys::fs::file_type::regular_file)
      Size = std::min(Size, St.getSize() - std::min(St.getSize(), Skip[I]));
  }
  int Width = static_cast<int>(std::to_string(Size).size());
  // Gets more of input I, at most N bytes; false after an error.
  auto Fill = [&](int I, uint64_t N) {
    Input &X = In[I];
    if (!X.Have.empty() || X.AtEnd || !N)
      return true;
    long Got =
        readFD(X.F->fd(), X.Buf.data(), std::min<uint64_t>(N, X.Buf.size()));
    if (Got < 0) {
      Err = takeReadError().message();
      return false;
    }
    X.AtEnd = !Got;
    X.Have = StringRef(X.Buf.data(), Got);
    return true;
  };
  for (int I = 0; I < 2; ++I)
    while (Skip[I] && !In[I].AtEnd) {
      if (!Fill(I, Skip[I]))
        return Fail(I);
      Skip[I] -= In[I].Have.size();
      In[I].Have = "";
    }
  // -b: a byte as "cat -v" shows it.
  auto Visible = [](unsigned char C) {
    std::string R;
    if (C >= 128)
      R = "M-";
    C &= 127;
    if (C < 32 || C == 127)
      return R + '^' + char(C ^ 64);
    return R + char(C);
  };
  Writer W(S);
  uint64_t Done = 0, Lines = 0;
  bool Differ = false, Whole = false;
  while (Done < Max && W.ok()) {
    for (int I = 0; I < 2; ++I)
      if (!Fill(I, Max - Done))
        return Fail(I);
    StringRef &A = In[0].Have, &B = In[1].Have;
    if (A.empty() || B.empty())
      break;
    size_t Common = std::min(A.size(), B.size());
    for (size_t P = 0;; ++P) {
      P = std::mismatch(A.begin() + P, A.begin() + Common, B.begin() + P)
              .first -
          A.begin();
      if (P == Common)
        break;
      if (O.has('s'))
        return 1;
      Differ = true;
      unsigned char X = A[P], Y = B[P];
      char Buf[64];
      if (O.has('l')) {
        if (O.has('b'))
          snprintf(Buf, sizeof(Buf), "%*llu %3o %-4s %3o %s\n", Width,
                   static_cast<unsigned long long>(Done + P + 1), X,
                   Visible(X).c_str(), Y, Visible(Y).c_str());
        else
          snprintf(Buf, sizeof(Buf), "%*llu %3o %3o\n", Width,
                   static_cast<unsigned long long>(Done + P + 1), X, Y);
        W.put(Buf);
        continue;
      }
      Buf[0] = 0;
      if (O.has('b'))
        snprintf(Buf, sizeof(Buf), " is %3o %s %3o %s", X, Visible(X).c_str(),
                 Y, Visible(Y).c_str());
      W.put(O.Rest[0] + " " + O.Rest[1] +
            " differ: " + (O.has('b') ? "byte " : "char ") +
            std::to_string(Done + P + 1) + ", line " +
            std::to_string(Lines + A.take_front(P).count('\n') + 1) + Buf +
            "\n");
      return 1;
    }
    Lines += A.take_front(Common).count('\n');
    Whole = A[Common - 1] == '\n';
    Done += Common;
    A = A.drop_front(Common);
    B = B.drop_front(Common);
  }
  if (Done == Max || (In[0].Have.empty() && In[1].Have.empty()))
    return Differ;
  if (!O.has('s')) {
    W.flush();
    std::string M = "EOF on " + O.Rest[In[0].Have.empty() ? 0 : 1];
    if (!Done)
      M += " which is empty";
    else {
      M += " after byte " + std::to_string(Done);
      if (!O.has('l'))
        M += Whole ? ", line " + std::to_string(Lines)
                   : ", in line " + std::to_string(Lines + 1);
    }
    S.fail("cmp", M);
  }
  return 1;
}

} // namespace gmake
