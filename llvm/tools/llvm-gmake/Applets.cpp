//===- Applets.cpp - File utilities and test ------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Applets.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/CRC.h"
#include "llvm/Support/Compression.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include <ctime>
#include <functional>
#include <thread>

#ifdef _WIN32
#include "llvm/Support/VersionTuple.h"
#include "llvm/Support/Windows/WindowsSupport.h"
#else
#include <unistd.h>
#endif

using namespace llvm;
namespace fs = llvm::sys::fs;

namespace gmake {

bool Options::parse(ShellState &S, const Strings &Args, StringRef Short,
                    ArrayRef<std::pair<const char *, char>> Long,
                    bool Permute) {
  Name = Args[0];
  size_t I = 1;
  for (; I < Args.size(); ++I) {
    StringRef A = Args[I];
    if (A == "--") {
      ++I;
      break;
    }
    if (A.size() < 2 || A[0] != '-') {
      if (!Permute)
        break;
      Rest.push_back(A.str());
      continue;
    }
    if (A.starts_with("--")) {
      auto [N, V] = A.drop_front(2).split('=');
      bool Eq = A.contains('=');
      const std::pair<const char *, char> *Hit = nullptr;
      for (const auto &L : Long)
        if (N == L.first)
          Hit = &L;
      if (!Hit) {
        S.fail(Name, "unrecognized option '" + A.str() + "'");
        return false;
      }
      size_t P = Short.find(Hit->second);
      bool Arg = P != StringRef::npos && Short.substr(P + 1).starts_with(":");
      if (Arg && !Eq) {
        if (I + 1 >= Args.size()) {
          S.fail(Name, "option '" + A.str() + "' requires an argument");
          return false;
        }
        V = Args[++I];
      }
      Found.push_back({Hit->second, V.str()});
      continue;
    }
    for (size_t J = 1; J < A.size(); ++J) {
      size_t P = Short.find(A[J]);
      if (P == StringRef::npos || A[J] == ':') {
        S.fail(Name, "invalid option -- '" + std::string(1, A[J]) + "'");
        return false;
      }
      if (!Short.substr(P + 1).starts_with(":")) {
        Found.push_back({A[J], ""});
        continue;
      }
      StringRef V = A.substr(J + 1);
      if (V.empty()) {
        if (I + 1 >= Args.size()) {
          S.fail(Name, "option requires an argument -- '" +
                           std::string(1, A[J]) + "'");
          return false;
        }
        V = Args[++I];
      }
      Found.push_back({A[J], V.str()});
      break;
    }
  }
  for (; I < Args.size(); ++I)
    Rest.push_back(Args[I]);
  return true;
}

bool slurp(ShellState &S, StringRef Name, std::string &Out, std::string *Err) {
  FileRef F;
  if (Name == "-") {
    auto It = S.FDs.find(0);
    if (It != S.FDs.end())
      F = It->second;
    if (!F)
      return true;
  } else {
    if (fs::is_directory(S.path(Name))) {
      *Err = "Is a directory";
      return false;
    }
    F = S.open(Name, OpenMode::Read, Err);
    if (!F)
      return false;
  }
  char Buf[65536];
  long N;
  while ((N = readFD(F->fd(), Buf, sizeof(Buf))) > 0)
    Out.append(Buf, N);
  return true;
}

//===----------------------------------------------------------------------===//
// Helpers
//===----------------------------------------------------------------------===//

static std::string baseName(StringRef P) {
#ifdef _WIN32
  P = P.rtrim("/\\");
  size_t I = P.find_last_of("/\\:");
#else
  P = P.rtrim('/');
  size_t I = P.rfind('/');
#endif
  return (I == StringRef::npos ? P : P.substr(I + 1)).str();
}

/// "/", a drive, "." and "..": never removed.
static bool isProtected(ShellState &S, StringRef P) {
  StringRef B = P.rtrim('/').rsplit('/').second;
  if (P.rtrim('/') == "." || P.rtrim('/') == ".." || B == "." || B == "..")
    return true;
  std::string C = cleanPath(S.path(P));
  return C.empty() || C == "/" ||
         (C.size() <= 3 && C.size() > 1 && C[1] == ':');
}

static bool exists(const std::string &P, bool Follow = false) {
  fs::file_status St;
  return !fs::status(P, St, Follow);
}

static bool isLink(const std::string &P) {
  fs::file_status St;
  return !fs::status(P, St, false) && St.type() == fs::file_type::symlink_file;
}

static bool isDir(const std::string &P) { return fs::is_directory(P); }

static std::error_code removeFile(const std::string &P) {
  std::error_code EC = fs::remove(P, false);
#ifdef _WIN32
  if (EC) {
    // A read-only file cannot be deleted before it is made writable.
    fs::setPermissions(P, fs::all_read | fs::all_write);
    EC = fs::remove(P, false);
  }
#endif
  return EC;
}

static std::error_code removeTree(const std::string &P) {
  if (isDir(P) && !isLink(P)) {
    std::error_code EC;
    Strings Kids;
    for (fs::directory_iterator D(P, EC, false), E; D != E && !EC;
         D.increment(EC))
      Kids.push_back(D->path());
    for (const std::string &K : Kids)
      if (std::error_code E = removeTree(K))
        return E;
  }
  return removeFile(P);
}

bool parseMode(StringRef M, unsigned Old, bool Dir, unsigned &Mode,
               unsigned Umask) {
  if (!M.getAsInteger(8, Mode))
    return true;
  Mode = Old;
  SmallVector<StringRef, 4> Clauses;
  M.split(Clauses, ',');
  for (StringRef C : Clauses) {
    unsigned Who = 0;
    while (!C.empty() && StringRef("ugoa").contains(C[0])) {
      Who |= C[0] == 'u'   ? 0700
             : C[0] == 'g' ? 0070
             : C[0] == 'o' ? 0007
                           : 0777;
      C = C.drop_front();
    }
    if (!Who)
      Who = 0777 & ~Umask;
    if (C.empty())
      return false;
    while (!C.empty()) {
      char Op = C[0];
      if (Op != '+' && Op != '-' && Op != '=')
        return false;
      C = C.drop_front();
      unsigned Bits = 0;
      while (!C.empty() && StringRef("rwxXst").contains(C[0])) {
        Bits |= C[0] == 'r'                            ? 0444
                : C[0] == 'w'                          ? 0222
                : C[0] == 'x'                          ? 0111
                : C[0] == 'X' && (Dir || (Old & 0111)) ? 0111
                                                       : 0;
        C = C.drop_front();
      }
      if (Op == '+')
        Mode |= Bits & Who;
      else if (Op == '-')
        Mode &= ~(Bits & Who);
      else
        Mode = (Mode & ~Who) | (Bits & Who);
    }
  }
  return true;
}

static unsigned modeOf(const std::string &P) {
  auto M = fs::getPermissions(P);
  return M ? unsigned(*M) : 0644;
}

static std::error_code setTimes(const std::string &P, sys::TimePoint<> A,
                                sys::TimePoint<> M) {
  int FD;
  if (std::error_code EC =
          fs::openFileForWrite(P, FD, fs::CD_OpenExisting, fs::OF_Append))
    return EC;
  std::error_code EC = fs::setLastAccessAndModificationTime(FD, A, M);
  sys::Process::SafelyCloseFileDescriptor(FD);
  return EC;
}

struct CopyFlags {
  bool Recursive = false, Preserve = false, Force = false, NoClobber = false,
       Links = false /* copy symbolic links as links */, Verbose = false,
       Update = false;
};

static bool copyOne(ShellState &S, StringRef Name, const std::string &From,
                    const std::string &To, const CopyFlags &F) {
  auto Fail = [&](const Twine &M) {
    S.fail(Name, M.str());
    return false;
  };
  std::string A = S.path(From), B = S.path(To);
  fs::file_status St;
  if (std::error_code EC = fs::status(A, St, !F.Links))
    return Fail("cannot stat '" + From + "': No such file or directory");
#ifndef _WIN32
  if (St.type() == fs::file_type::symlink_file) {
    SmallString<256> L;
    if (std::error_code EC = fs::readlink(A, L))
      return Fail("cannot read symbolic link '" + From + "': " + EC.message());
    if (exists(B) && !isDir(B))
      removeFile(B);
    if (std::error_code EC = fs::create_link(L, B))
      return Fail("cannot create symbolic link '" + To + "': " + EC.message());
    return true;
  }
#endif
  if (St.type() == fs::file_type::directory_file) {
    if (!F.Recursive)
      return Fail("-r not specified; omitting directory '" + From + "'");
    if (std::error_code EC = makeDirectory(B, true, S.Umask))
      return Fail("cannot create directory '" + To + "': " + EC.message());
    std::error_code EC;
    bool Ok = true;
    Strings Kids;
    for (fs::directory_iterator D(A, EC), E; D != E && !EC; D.increment(EC))
      Kids.push_back(sys::path::filename(D->path()).str());
    for (const std::string &K : Kids)
      Ok &= copyOne(S, Name, joinPath(From, K), joinPath(To, K), F);
    return Ok;
  }
  if (F.NoClobber && exists(B))
    return true;
  fs::file_status BSt;
  if (!fs::status(B, BSt)) {
    if (F.Update &&
        BSt.getLastModificationTime() >= St.getLastModificationTime())
      return true;
    if (BSt.getUniqueID() == St.getUniqueID())
      return Fail("'" + From + "' and '" + To + "' are the same file");
    if (F.Force)
      removeFile(B);
  }
#ifndef _WIN32
  // Nobody may read it before it has its permissions.
  if (!exists(B))
    openFile(B, OpenMode::Write, nullptr, 077);
#endif
  if (std::error_code EC = fs::copy_file(A, B))
    return Fail("cannot create regular file '" + To + "': " + EC.message());
#ifndef _WIN32
  unsigned Mode = St.permissions() & 07777;
  if (!F.Preserve)
    Mode &= ~S.Umask;
  fs::setPermissions(B, static_cast<fs::perms>(Mode));
#endif
  if (F.Preserve)
    setTimes(B, St.getLastAccessedTime(), St.getLastModificationTime());
  if (F.Verbose)
    S.out("'" + From + "' -> '" + To + "'\n");
  return true;
}

/// Splits operands into sources and the target; TargetDir is set by -t.
static bool targets(ShellState &S, Options &O, std::string &To, bool &IntoDir) {
  if (O.has('t')) {
    To = O.value('t').str();
    IntoDir = true;
  } else {
    if (O.Rest.size() < 2) {
      S.fail(O.Name, O.Rest.empty()
                         ? "missing file operand"
                         : "missing destination file operand after '" +
                               O.Rest[0] + "'");
      return false;
    }
    To = O.Rest.back();
    O.Rest.pop_back();
    IntoDir = !O.has('T') && isDir(S.path(To));
    if (O.Rest.size() > 1 && !IntoDir) {
      S.fail(O.Name, "target '" + To + "' is not a directory");
      return false;
    }
  }
  return true;
}

//===----------------------------------------------------------------------===//
// Applets
//===----------------------------------------------------------------------===//

static int doMkdir(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "pm:v", {{"parents", 'p'}, {"mode", 'm'}}))
    return 1;
  int RC = 0;
  for (const std::string &D : O.Rest) {
    std::string P = S.path(D);
    std::error_code EC = makeDirectory(P, O.has('p'), S.Umask);
    if (EC) {
      RC = S.fail("mkdir",
                  "cannot create directory '" + D + "': " + EC.message());
      continue;
    }
    unsigned Mode;
    if (O.has('m') && parseMode(O.value('m'), 0777, true, Mode, S.Umask))
      fs::setPermissions(P, static_cast<fs::perms>(Mode));
  }
  return RC;
}

static int doRmdir(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "p", {{"ignore-fail-on-non-empty", 'i'}}))
    return 1;
  int RC = 0;
  for (const std::string &D : O.Rest) {
    if (!isDir(S.path(D)))
      RC = S.fail("rmdir", "failed to remove '" + D + "': Not a directory");
    else if (std::error_code EC = fs::remove(S.path(D), false)) {
      if (!O.has('i'))
        RC = S.fail("rmdir", "failed to remove '" + D + "': " + EC.message());
    }
  }
  return RC;
}

static int doRm(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "rRfiv",
               {{"recursive", 'r'}, {"force", 'f'}, {"verbose", 'v'}}))
    return 1;
  bool Rec = O.has('r') || O.has('R'), Force = O.has('f');
  if (O.Rest.empty() && !Force)
    return S.fail("rm", "missing operand");
  int RC = 0;
  for (const std::string &F : O.Rest) {
    if (F.empty())
      continue;
    std::string P = S.path(F);
    if (isProtected(S, F)) {
      RC = S.fail("rm", "refusing to remove '" + F + "'");
      continue;
    }
    if (!exists(P)) {
      if (!Force)
        RC = S.fail("rm",
                    "cannot remove '" + F + "': No such file or directory");
      continue;
    }
    if (isDir(P) && !isLink(P) && !Rec) {
      RC = S.fail("rm", "cannot remove '" + F + "': Is a directory");
      continue;
    }
    if (std::error_code EC = Rec ? removeTree(P) : removeFile(P))
      RC = S.fail("rm", "cannot remove '" + F + "': " + EC.message());
  }
  return RC;
}

static int doCp(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "rRpfadLHPvuniTt:",
               {{"recursive", 'r'},
                {"force", 'f'},
                {"archive", 'a'},
                {"preserve", 'p'},
                {"verbose", 'v'},
                {"update", 'u'},
                {"no-clobber", 'n'},
                {"dereference", 'L'},
                {"no-target-directory", 'T'},
                {"target-directory", 't'}}))
    return 1;
  std::string To;
  bool Into;
  if (!targets(S, O, To, Into))
    return 1;
  CopyFlags F;
  F.Recursive = O.has('r') || O.has('R') || O.has('a');
  F.Preserve = O.has('p') || O.has('a');
  F.Force = O.has('f');
  F.NoClobber = O.has('n');
  F.Links =
      !O.has('L') && (O.has('d') || O.has('P') || O.has('a') || F.Recursive);
  F.Verbose = O.has('v');
  F.Update = O.has('u');
  bool Ok = true;
  for (const std::string &A : O.Rest)
    Ok &= copyOne(S, "cp", A, Into ? joinPath(To, baseName(A)) : To, F);
  return !Ok;
}

static int doMv(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "finvTt:", {{"force", 'f'}, {"no-clobber", 'n'}}))
    return 1;
  std::string To;
  bool Into;
  if (!targets(S, O, To, Into))
    return 1;
#ifdef _WIN32
  // "mv Dir dir" changes the case where names have none.
  if (Into && !O.has('t') && O.Rest.size() == 1 &&
      fs::equivalent(S.path(O.Rest[0]), S.path(To)))
    Into = false;
#endif
  int RC = 0;
  for (const std::string &A : O.Rest) {
    std::string T = Into ? joinPath(To, baseName(A)) : To;
    std::string PA = S.path(A), PT = S.path(T);
    if (!exists(PA)) {
      RC = S.fail("mv", "cannot stat '" + A + "': No such file or directory");
      continue;
    }
    if (O.has('n') && exists(PT))
      continue;
#ifdef _WIN32
    // Only the case of the name changes: go through another name.
    if (PA != PT && fs::equivalent(PA, PT)) {
      SmallString<128> Tmp;
      fs::createUniquePath(PT + ".%%%%%%", Tmp, false);
      std::error_code EC = fs::rename(PA, Tmp);
      if (!EC)
        EC = fs::rename(Tmp, PT);
      if (EC)
        RC = S.fail("mv",
                    "cannot move '" + A + "' to '" + T + "': " + EC.message());
      continue;
    }
#endif
    std::error_code EC = fs::rename(PA, PT);
    if (EC) {
      // Another file system, or a directory on Windows.
      CopyFlags F;
      F.Recursive = F.Preserve = F.Links = true;
      if (!copyOne(S, "mv", A, T, F) || removeTree(PA))
        RC = S.fail("mv",
                    "cannot move '" + A + "' to '" + T + "': " + EC.message());
    }
  }
  return RC;
}

static int doLn(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "sfnvTrt:",
               {{"symbolic", 's'},
                {"force", 'f'},
                {"no-dereference", 'n'},
                {"no-target-directory", 'T'}}))
    return 1;
  if (O.Rest.size() == 1)
    O.Rest.push_back(".");
  std::string To;
  bool Into;
  if (!targets(S, O, To, Into))
    return 1;
  if (O.has('n') && !O.has('t') && isLink(S.path(To)))
    Into = false;
  int RC = 0;
  for (const std::string &A : O.Rest) {
    std::string T = Into ? joinPath(To, baseName(A)) : To;
    std::string PT = S.path(T);
    std::string Old = O.has('s') && !isAbsolute(A)
                          ? S.path(joinPath(sys::path::parent_path(T), A))
                          : S.path(A);
    if (fs::equivalent(Old, PT) && !isLink(PT)) {
      RC = S.fail("ln", "'" + A + "' and '" + T + "' are the same file");
      continue;
    }
    if (O.has('f') && exists(PT) && (!isDir(PT) || isLink(PT)))
      removeFile(PT);
    std::error_code EC;
    if (exists(PT))
      EC = std::make_error_code(std::errc::file_exists);
    else if (O.has('s'))
#ifdef _WIN32
    {
      // Symbolic links need a privilege on Windows: copy, as MSYS2 does.
      CopyFlags F;
      F.Recursive = F.Preserve = true;
      std::string Src =
          isAbsolute(A) ? A : joinPath(sys::path::parent_path(PT), A);
      // A link to what does not exist (yet) is no error for ln.
      if (!exists(S.path(Src)))
        S.fail("ln", "'" + A + "' does not exist; '" + T + "' not created");
      else if (!copyOne(S, "ln", Src, T, F))
        RC = 1;
      continue;
    }
#else
      EC = fs::create_link(A, PT);
#endif
    else
      EC = fs::create_hard_link(S.path(A), PT);
    if (EC)
      RC = S.fail("ln", "failed to create link '" + T + "': " + EC.message());
  }
  return RC;
}

static int doTouch(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "acmr:t:d:",
               {{"no-create", 'c'}, {"reference", 'r'}, {"date", 'd'}}))
    return 1;
  auto T = std::chrono::time_point_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now());
  if (O.has('r')) {
    fs::file_status St;
    if (fs::status(S.path(O.value('r')), St))
      return S.fail("touch",
                    "failed to get attributes of '" + O.value('r').str() + "'");
    T = St.getLastModificationTime();
  }
  if (O.has('t')) {
    // [[CC]YY]MMDDhhmm[.SS]
    auto [D, Sec] = O.value('t').split('.');
    std::string V = D.str();
    if (V.size() == 8) {
      std::time_t Now = std::time(nullptr);
      std::tm L;
#ifdef _WIN32
      ::localtime_s(&L, &Now);
#else
      ::localtime_r(&Now, &L);
#endif
      V = std::to_string(L.tm_year + 1900) + V;
    }
    if (V.size() == 10)
      V = "20" + V;
    std::tm TM = {};
    auto N = [&](size_t P, size_t L) {
      int X = 0;
      StringRef(V).substr(P, L).getAsInteger(10, X);
      return X;
    };
    TM.tm_year = N(0, 4) - 1900;
    TM.tm_mon = N(4, 2) - 1;
    TM.tm_mday = N(6, 2);
    TM.tm_hour = N(8, 2);
    TM.tm_min = N(10, 2);
    Sec.getAsInteger(10, TM.tm_sec);
    TM.tm_isdst = -1;
    T = std::chrono::time_point_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::from_time_t(std::mktime(&TM)));
  }
  int RC = 0;
  for (const std::string &F : O.Rest) {
    std::string P = S.path(F);
    if (!exists(P, true)) {
      if (O.has('c'))
        continue;
      std::string Err;
      if (!openFile(P, OpenMode::Append, &Err, S.Umask)) {
        RC = S.fail("touch", "cannot touch '" + F + "': " + Err);
        continue;
      }
      if (!O.has('t') && !O.has('r'))
        continue;
    }
    if (isDir(P))
      continue;
    if (std::error_code EC = setTimes(P, T, T))
      RC = S.fail("touch", "cannot touch '" + F + "': " + EC.message());
  }
  return RC;
}

static int doChmod(ShellState &S, const Strings &Args) {
  // Modes such as -w look like options, so only -R and -f are taken here.
  bool Rec = false;
  size_t I = 1;
  while (I < Args.size() && (Args[I] == "-R" || Args[I] == "-f" ||
                             Args[I] == "-v" || Args[I] == "--")) {
    Rec |= Args[I] == "-R";
    ++I;
  }
  if (I + 1 >= Args.size())
    return S.fail("chmod", "missing operand");
  StringRef M = Args[I++];
  int RC = 0;
  std::function<void(const std::string &)> Do = [&](const std::string &F) {
    std::string P = S.path(F);
    if (!exists(P, true)) {
      RC = S.fail("chmod",
                  "cannot access '" + F + "': No such file or directory");
      return;
    }
    unsigned Mode;
    if (!parseMode(M, modeOf(P), isDir(P), Mode, S.Umask)) {
      RC = S.fail("chmod", "invalid mode: '" + M.str() + "'");
      return;
    }
    if (std::error_code EC =
            fs::setPermissions(P, static_cast<fs::perms>(Mode)))
      RC = S.fail("chmod", F + ": " + EC.message());
    if (Rec && isDir(P)) {
      std::error_code EC;
      for (fs::directory_iterator D(P, EC), E; D != E && !EC; D.increment(EC))
        Do(joinPath(F, sys::path::filename(D->path())));
    }
  };
  for (; I < Args.size(); ++I)
    Do(Args[I]);
  return RC;
}

static int doChown(ShellState &S, const Strings &Args) {
#ifdef _WIN32
  return 0; // no POSIX owners
#else
  const std::string *Path = S.get("PATH");
  std::string P = findProgram(Args[0], Path ? *Path : "", S.Cwd);
  if (P.empty())
    return S.fail(Args[0], "not found", 127);
  FileRef FDs[3] = {S.FDs[0], S.FDs[1], S.FDs[2]};
  std::string Err;
  return runProcess(P, Args, S.envStrings(), S.Cwd, FDs, &Err, S.Umask);
#endif
}

static int doInstall(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "cbdDpsvCTm:o:g:t:",
               {{"directory", 'd'},
                {"mode", 'm'},
                {"owner", 'o'},
                {"group", 'g'},
                {"strip", 's'},
                {"preserve-timestamps", 'p'},
                {"target-directory", 't'},
                {"no-target-directory", 'T'}}))
    return 1;
  unsigned Mode = 0755;
  if (O.has('m') && !parseMode(O.value('m'), 0, false, Mode, S.Umask))
    return S.fail("install", "invalid mode '" + O.value('m').str() + "'");
  int RC = 0;
  if (O.has('d')) {
    for (const std::string &D : O.Rest) {
      if (std::error_code EC = makeDirectory(S.path(D), true, S.Umask))
        RC = S.fail("install",
                    "cannot create directory '" + D + "': " + EC.message());
      else
        fs::setPermissions(S.path(D), static_cast<fs::perms>(Mode));
    }
    return RC;
  }
  if (O.has('D') && !O.Rest.empty()) {
    std::string T = O.has('t') ? O.value('t').str()
                               : sys::path::parent_path(O.Rest.back()).str();
    if (!T.empty())
      makeDirectory(S.path(T), true, S.Umask);
  }
  std::string To;
  bool Into;
  if (!targets(S, O, To, Into))
    return 1;
  for (const std::string &A : O.Rest) {
    std::string T = Into ? joinPath(To, baseName(A)) : To;
    CopyFlags F;
    F.Preserve = O.has('p');
    F.Force = true;
#ifdef _WIN32
    // "tool" stands for "tool.exe", as it does for MSYS2's install.
    std::string From = A;
    if (!exists(S.path(A), true) && exists(S.path(A) + ".exe", true)) {
      From += ".exe";
      if (!StringRef(T).ends_with(".exe"))
        T += ".exe";
    }
#else
    const std::string &From = A;
#endif
    if (!copyOne(S, "install", From, T, F)) {
      RC = 1;
      continue;
    }
    if (O.has('s')) {
      const std::string *Strip = S.get("STRIPPROG");
      if (int R = S.runCommand({Strip ? *Strip : "strip", T}))
        RC = R;
    }
#ifndef _WIN32
    fs::setPermissions(S.path(T), static_cast<fs::perms>(Mode));
#endif
  }
  return RC;
}

static int doCat(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "un"))
    return 1;
  if (O.Rest.empty())
    O.Rest.push_back("-");
  int RC = 0;
  for (const std::string &F : O.Rest) {
    std::string Err;
    FileRef In = F == "-" ? S.FDs[0] : S.open(F, OpenMode::Read, &Err);
    if (F != "-" && In && isDir(S.path(F))) {
      Err = "Is a directory";
      In = nullptr;
    }
    if (!In) {
      if (F != "-")
        RC = S.fail("cat", F + ": " + Err);
      continue;
    }
    FileRef Out = S.FDs[1];
    char Buf[65536];
    long N;
    while ((N = readFD(In->fd(), Buf, sizeof(Buf))) > 0)
      if (!Out || !writeFD(Out->fd(), StringRef(Buf, N)))
        return 1;
  }
  return RC;
}

static int doTee(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "ai", {{"append", 'a'}}))
    return 1;
  std::vector<FileRef> Outs = {S.FDs[1]};
  int RC = 0;
  for (const std::string &F : O.Rest) {
    std::string Err;
    if (FileRef Fl =
            S.open(F, O.has('a') ? OpenMode::Append : OpenMode::Write, &Err))
      Outs.push_back(Fl);
    else
      RC = S.fail("tee", F + ": " + Err);
  }
  char Buf[65536];
  long N;
  while (S.FDs[0] && (N = readFD(S.FDs[0]->fd(), Buf, sizeof(Buf))) > 0)
    for (FileRef &F : Outs)
      if (F)
        writeFD(F->fd(), StringRef(Buf, N));
  return RC;
}

static int doBasename(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "as:", {}, false))
    return 1;
  if (O.Rest.empty())
    return S.fail("basename", "missing operand");
  bool All = O.has('a') || O.has('s');
  std::string Suffix = O.has('s') ? O.value('s').str() : "";
  if (!All && O.Rest.size() > 1) {
    Suffix = O.Rest[1];
    O.Rest.resize(1);
  }
  for (const std::string &F : O.Rest) {
    std::string B = baseName(F);
    if (B.empty())
      B = "/";
    if (!Suffix.empty() && B != Suffix && StringRef(B).ends_with(Suffix))
      B.resize(B.size() - Suffix.size());
    S.out(B + "\n");
  }
  return 0;
}

static int doDirname(ShellState &S, const Strings &Args) {
  if (Args.size() < 2)
    return S.fail("dirname", "missing operand");
  for (size_t I = 1; I < Args.size(); ++I) {
    StringRef P = Args[I];
#ifdef _WIN32
    const char *Seps = "/\\";
#else
    const char *Seps = "/";
#endif
    StringRef T = P.rtrim(Seps);
    size_t J = T.find_last_of(Seps);
    StringRef D;
    if (T.empty() && !P.empty())
      D = "/";
    else if (J == StringRef::npos)
      D = ".";
    else {
      D = T.take_front(J).rtrim(Seps);
      if (D.empty())
        D = "/";
    }
    S.out(D.str() + "\n");
  }
  return 0;
}

static int doEnv(ShellState &S, const Strings &Args) {
  ShellState Sub = S;
  size_t I = 1;
  for (; I < Args.size(); ++I) {
    StringRef A = Args[I];
    if (A == "-i" || A == "-") {
      for (auto &V : Sub.Vars)
        V.second.Exported = false;
    } else if (A == "-u" && I + 1 < Args.size()) {
      Sub.Vars.erase(Args[++I]);
    } else if (A == "--") {
      ++I;
      break;
    } else if (A.contains('=')) {
      auto [N, V] = A.split('=');
      Sub.set(N, V, 1);
    } else {
      break;
    }
  }
  if (I >= Args.size()) {
    for (const std::string &E : Sub.envStrings())
      S.out(E + "\n");
    return 0;
  }
  Sub.Functions.clear();
  return Sub.runCommand(Strings(Args.begin() + I, Args.end()));
}

static int doPrintenv(ShellState &S, const Strings &Args) {
  if (Args.size() == 1) {
    for (const std::string &E : S.envStrings())
      S.out(E + "\n");
    return 0;
  }
  const std::string *V = S.get(Args[1]);
  if (!V)
    return 1;
  S.out(*V + "\n");
  return 0;
}

static int doSleep(ShellState &S, const Strings &Args) {
  double Sec = 0;
  if (Args.size() > 1)
    StringRef(Args[1]).rtrim("s").getAsDouble(Sec);
  std::this_thread::sleep_for(std::chrono::duration<double>(Sec));
  return 0;
}

static int doUname(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "asnrvmpio",
               {{"all", 'a'}, {"machine", 'm'}, {"operating-system", 'o'}}))
    return 1;
#if defined(__aarch64__) || defined(_M_ARM64)
  const std::string M = "aarch64";
#elif defined(__x86_64__) || defined(_M_X64)
  const std::string M = "x86_64";
#elif defined(__i386__) || defined(_M_IX86)
  const std::string M = "i686";
#else
  const std::string M = "unknown";
#endif
#if defined(_WIN32)
  // What MSYS2 says; config.guess and many makefiles look for it.
  VersionTuple Ver = GetWindowsOSVersion();
  const std::string Sys = "MINGW" +
                          std::string(sizeof(void *) == 8 ? "64" : "32") +
                          "_NT-" + std::to_string(Ver.getMajor()) + "." +
                          std::to_string(Ver.getMinor().value_or(0)) + "-" +
                          std::to_string(Ver.getBuild().value_or(0)),
                    OS = "Msys";
#elif defined(__APPLE__)
  const std::string Sys = "Darwin", OS = "Darwin";
#elif defined(__linux__)
  const std::string Sys = "Linux", OS = "GNU/Linux";
#else
  const std::string Sys = "Unix", OS = "Unix";
#endif
  Strings Out;
  bool All = O.has('a');
  if (All || O.has('s') || O.Found.empty())
    Out.push_back(Sys);
  if (All || O.has('n')) {
    const std::string *H = S.get("COMPUTERNAME");
    if (!H)
      H = S.get("HOSTNAME");
    Out.push_back(H ? *H : "localhost");
  }
  if (All || O.has('r'))
    Out.push_back("0");
  if (All || O.has('v'))
    Out.push_back("llvm-gmake");
  if (All || O.has('m'))
    Out.push_back(M);
  if (O.has('p') || O.has('i'))
    Out.push_back(M);
  if (O.has('o'))
    Out.push_back(OS);
  S.out(llvm::join(Out, " ") + "\n");
  return 0;
}

#ifdef _WIN32
/// Converts between "/c/x" and "C:\\x", as Cygwin's and MSYS2's tool.
static int doCygpath(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "uwmaplisd",
               {{"unix", 'u'},
                {"windows", 'w'},
                {"mixed", 'm'},
                {"absolute", 'a'},
                {"path", 'p'}}))
    return 1;
  if (O.Rest.empty())
    return S.fail("cygpath", "missing operand");
  for (const std::string &A : O.Rest) {
    std::string V;
    if (O.has('p')) {
      V = O.has('w') || O.has('m') ? nativePathList(A) : unixPathList(A);
    } else {
      V = O.has('a') ? cleanPath(S.path(A)) : nativePath(A);
      if (!O.has('w') && !O.has('m'))
        V = V.size() > 2 && V[1] == ':' ? unixPathList(V) : V;
    }
    if (O.has('m') || !O.has('w'))
      std::replace(V.begin(), V.end(), '\\', '/');
    else
      std::replace(V.begin(), V.end(), '/', '\\');
    S.out(V + "\n");
  }
  return 0;
}
#endif

static int doWhoami(ShellState &S, const Strings &Args) {
#ifndef _WIN32
  if (::getuid() == 0) {
    S.out("root\n");
    return 0;
  }
#endif
  for (const char *N : {"USERNAME", "USER", "LOGNAME"})
    if (const std::string *V = S.get(N)) {
      S.out(*V + "\n");
      return 0;
    }
  S.out("user\n");
  return 0;
}

static int doId(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "ugnrG"))
    return 1;
  if (O.has('n'))
    return doWhoami(S, Args);
#ifdef _WIN32
  unsigned U = 1000, G = 1000;
#else
  unsigned U = ::getuid(), G = ::getgid();
#endif
  if (O.has('u'))
    S.out(std::to_string(U) + "\n");
  else if (O.has('g') || O.has('G'))
    S.out(std::to_string(G) + "\n");
  else
    S.out("uid=" + std::to_string(U) + " gid=" + std::to_string(G) + "\n");
  return 0;
}

static int doHostname(ShellState &S, const Strings &Args) {
  return doUname(S, {"hostname", "-n"});
}

static int doWhich(ShellState &S, const Strings &Args) {
  int RC = 0;
  for (size_t I = 1; I < Args.size(); ++I) {
    if (Args[I][0] == '-')
      continue;
    const std::string *Path = S.get("PATH");
    std::string P = findProgram(Args[I], Path ? *Path : "", S.Cwd);
    if (P.empty() && findApplet(Args[I]))
      P = Args[I];
    if (P.empty())
      RC = 1;
    else
      S.out(P + "\n");
  }
  return RC;
}

static int doDate(ShellState &S, const Strings &Args) {
  bool UTC = false;
  std::string Fmt = "%a %b %e %H:%M:%S %Z %Y";
  std::time_t T = std::time(nullptr);
  for (size_t I = 1; I < Args.size(); ++I) {
    StringRef A = Args[I];
    if (A == "-u" || A == "--utc")
      UTC = true;
    else if (A == "-r" && I + 1 < Args.size()) {
      fs::file_status St;
      if (fs::status(S.path(Args[++I]), St))
        return S.fail("date", Args[I] + ": No such file or directory");
      T = sys::toTimeT(St.getLastModificationTime());
    } else if (A == "-d" && I + 1 < Args.size() &&
               StringRef(Args[I + 1]).starts_with("@")) {
      long long V;
      if (!StringRef(Args[++I]).drop_front().getAsInteger(10, V))
        T = V;
    } else if (A.starts_with("+")) {
      Fmt = A.drop_front().str();
    }
  }
  std::string F;
  for (size_t I = 0; I < Fmt.size(); ++I) {
    if (Fmt[I] == '%' && I + 1 < Fmt.size() && Fmt[I + 1] == 's') {
      F += std::to_string((long long)T);
      ++I;
    } else if (Fmt[I] == '%' && I + 1 < Fmt.size()) {
      F += Fmt[I++];
      F += Fmt[I];
    } else {
      F += Fmt[I];
    }
  }
  std::tm TM;
#ifdef _WIN32
  UTC ? ::gmtime_s(&TM, &T) : ::localtime_s(&TM, &T);
#else
  UTC ? ::gmtime_r(&T, &TM) : ::localtime_r(&T, &TM);
#endif
  char Buf[1024];
  size_t N = std::strftime(Buf, sizeof(Buf), F.c_str(), &TM);
  S.out(StringRef(Buf, N).str() + "\n");
  return 0;
}

static int doMktemp(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "dqtup:"))
    return 1;
  std::string Dir;
  SmallString<128> Tmp;
  sys::path::system_temp_directory(true, Tmp);
  Dir = O.has('p') ? O.value('p').str() : std::string(Tmp);
  std::string T = O.Rest.empty()             ? joinPath(Dir, "tmp.XXXXXXXXXX")
                  : O.has('t') || O.has('p') ? joinPath(Dir, O.Rest[0])
                                             : O.Rest[0];
  size_t E = T.size(), B = E;
  while (B && T[B - 1] == 'X')
    --B;
  if (E - B < 3)
    return S.fail("mktemp", "too few X's in template '" + T + "'");
  std::string Model = T.substr(0, B) + std::string(E - B, '%');
  SmallString<128> R;
  if (O.has('d')) {
    for (int Try = 0; Try < 100; ++Try) {
      fs::createUniquePath(S.path(Model), R, false);
      if (!fs::create_directory(R, false, fs::owner_all)) {
        S.out((R + "\n").str());
        return 0;
      }
    }
    return S.fail("mktemp", "cannot create a directory");
  }
  int FD;
  if (std::error_code EC = fs::createUniqueFile(
          S.path(Model), FD, R, fs::OF_None, fs::owner_read | fs::owner_write))
    return S.fail("mktemp", EC.message());
  sys::Process::SafelyCloseFileDescriptor(FD);
  std::string Out(R);
  std::replace(Out.begin(), Out.end(), '\\', '/');
  S.out(Out + "\n");
  return 0;
}

static int doReadlink(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "fenmsqz"))
    return 1;
  bool Real = O.Name == "realpath" || O.has('f') || O.has('e');
  int RC = 0;
  for (const std::string &F : O.Rest) {
    SmallString<256> R;
    std::string P = S.path(F);
    if (Real) {
      if (fs::real_path(P, R))
        R = cleanPath(P);
      S.out(cleanPath(R) + "\n");
      continue;
    }
#ifdef _WIN32
    RC = 1;
#else
    if (fs::readlink(P, R))
      RC = 1;
    else
      S.out((R + "\n").str());
#endif
  }
  return RC;
}

static int doLs(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "1aAdlLtrRFCphisSnG"))
    return 1;
  if (O.Rest.empty())
    O.Rest.push_back(".");
  int RC = 0;
  struct Item {
    std::string Name;
    fs::file_status St;
  };
  auto Show = [&](std::vector<Item> &Items) {
    llvm::sort(Items, [&](const Item &A, const Item &B) {
      if (O.has('t') &&
          A.St.getLastModificationTime() != B.St.getLastModificationTime())
        return A.St.getLastModificationTime() > B.St.getLastModificationTime();
      return A.Name < B.Name;
    });
    if (O.has('r'))
      std::reverse(Items.begin(), Items.end());
    for (const Item &I : Items) {
      std::string L;
      if (O.has('l')) {
        unsigned M = I.St.permissions();
        L = I.St.type() == fs::file_type::directory_file ? "d"
            : I.St.type() == fs::file_type::symlink_file ? "l"
                                                         : "-";
        for (int B = 8; B >= 0; --B)
          L += (M >> B) & 1 ? "xwr"[B % 3] : '-';
        std::time_t T = sys::toTimeT(I.St.getLastModificationTime());
        std::tm TM;
#ifdef _WIN32
        ::localtime_s(&TM, &T);
#else
        ::localtime_r(&T, &TM);
#endif
        char Buf[64];
        std::strftime(Buf, sizeof(Buf), "%b %e  %Y", &TM);
        raw_string_ostream OS(L);
        OS << " 1 " << I.St.getUser() << ' ' << I.St.getGroup() << ' '
           << format("%8llu", (unsigned long long)I.St.getSize()) << ' ' << Buf
           << ' ';
      }
      L += I.Name;
      if ((O.has('F') || O.has('p')) &&
          I.St.type() == fs::file_type::directory_file)
        L += '/';
      S.out(L + "\n");
    }
  };
  std::vector<Item> Files;
  Strings Dirs;
  for (const std::string &F : O.Rest) {
    fs::file_status St;
    if (fs::status(S.path(F), St, !O.has('l') || !O.has('d'))) {
      RC = S.fail("ls", "cannot access '" + F + "': No such file or directory",
                  2);
      continue;
    }
    if (St.type() == fs::file_type::directory_file && !O.has('d'))
      Dirs.push_back(F);
    else
      Files.push_back({F, St});
  }
  Show(Files);
  bool Many = O.Rest.size() > 1 || O.has('R'), First = Files.empty();
  std::function<void(const std::string &)> List = [&](const std::string &D) {
    if (Many)
      S.out((First ? "" : "\n") + D + ":\n");
    First = false;
    std::vector<Item> Items;
    std::error_code EC;
    for (fs::directory_iterator I(S.path(D), EC, false), E; I != E && !EC;
         I.increment(EC)) {
      Item It;
      It.Name = sys::path::filename(I->path()).str();
      if (It.Name[0] == '.' && !O.has('a') && !O.has('A'))
        continue;
      fs::status(I->path(), It.St, false);
      Items.push_back(It);
    }
    if (O.has('a'))
      for (const char *N : {".", ".."}) {
        Item It;
        It.Name = N;
        fs::status(S.path(joinPath(D, N)), It.St);
        Items.push_back(It);
      }
    Show(Items);
    if (O.has('R'))
      for (const Item &It : Items)
        if (It.St.type() == fs::file_type::directory_file && It.Name != "." &&
            It.Name != "..")
          List(joinPath(D, It.Name));
  };
  for (const std::string &D : Dirs)
    List(D);
  return RC;
}

//===--- find -------------------------------------------------------------===//

namespace {
struct Find {
  ShellState &S;
  const Strings &A;
  size_t I = 0;
  bool Bad = false, HasAction = false, DepthFirst = false;
  int MaxDepth = 1 << 30, MinDepth = 0;

  // The file under test.
  std::string Path = {};
  fs::file_status St = {};
  bool Prune = false;
  int Depth = 0;

  bool eval(bool On) {
    I = Start;
    return orExpr(On);
  }
  size_t Start = 0;

  bool orExpr(bool On) {
    bool V = andExpr(On);
    while (I < A.size() && (A[I] == "-o" || A[I] == "-or")) {
      ++I;
      bool R = andExpr(On && !V);
      V = V || R;
    }
    return V;
  }
  bool andExpr(bool On) {
    bool V = notExpr(On);
    while (I < A.size() && A[I] != "-o" && A[I] != "-or" && A[I] != ")") {
      if (A[I] == "-a" || A[I] == "-and")
        ++I;
      bool R = notExpr(On && V);
      V = V && R;
    }
    return V;
  }
  bool notExpr(bool On) {
    if (I < A.size() && (A[I] == "!" || A[I] == "-not")) {
      ++I;
      return !notExpr(On);
    }
    return primary(On);
  }
  std::string arg() {
    if (I >= A.size()) {
      Bad = true;
      return "";
    }
    return A[I++];
  }
  bool primary(bool On) {
    if (I >= A.size())
      return true;
    std::string P = A[I++];
    if (P == "(") {
      bool V = orExpr(On);
      if (I < A.size() && A[I] == ")")
        ++I;
      else
        Bad = true;
      return V;
    }
    StringRef Base = StringRef(Path).rsplit('/').second;
    if (Base.empty())
      Base = Path;
    if (P == "-name" || P == "-iname") {
      std::string G = arg();
      return P == "-name" ? globMatch(G, Base)
                          : globMatch(StringRef(G).lower(), Base.lower());
    }
    if (P == "-path" || P == "-wholename") {
      std::string G = arg();
      return globMatch(G, Path);
    }
    if (P == "-type") {
      std::string T = arg();
      return T == "d"   ? St.type() == fs::file_type::directory_file
             : T == "f" ? St.type() == fs::file_type::regular_file
             : T == "l" ? St.type() == fs::file_type::symlink_file
                        : false;
    }
    if (P == "-newer") {
      std::string R = arg();
      fs::file_status RS;
      if (fs::status(S.path(R), RS))
        return false;
      return St.getLastModificationTime() > RS.getLastModificationTime();
    }
    if (P == "-empty")
      return St.type() == fs::file_type::regular_file && St.getSize() == 0;
    if (P == "-maxdepth" || P == "-mindepth") {
      int V = 0;
      StringRef(arg()).getAsInteger(10, V);
      (P == "-maxdepth" ? MaxDepth : MinDepth) = V;
      return true;
    }
    if (P == "-depth") {
      DepthFirst = true;
      return true;
    }
    if (P == "-true" || P == "-follow" || P == "-xdev")
      return true;
    if (P == "-print" || P == "-print0") {
      HasAction = true;
      if (On)
        S.out(Path + (P == "-print" ? "\n" : std::string(1, '\0')));
      return true;
    }
    if (P == "-prune") {
      if (On)
        Prune = true;
      return true;
    }
    if (P == "-delete") {
      HasAction = DepthFirst = true;
      return On ? !fs::remove(S.path(Path)) : true;
    }
    if (P == "-exec") {
      HasAction = true;
      Strings C;
      while (I < A.size() && A[I] != ";" && A[I] != "+")
        C.push_back(A[I++]);
      ++I;
      if (!On)
        return true;
      for (std::string &W : C)
        for (size_t J = 0; (J = W.find("{}", J)) != std::string::npos;
             J += Path.size())
          W.replace(J, 2, Path);
      ShellState Sub = S;
      return !C.empty() && Sub.runCommand(C) == 0;
    }
    S.fail("find", "unknown predicate '" + P + "'");
    Bad = true;
    return false;
  }

  void walk(const std::string &P, int D) {
    fs::file_status Mine;
    if (fs::status(S.path(P), Mine, false)) {
      S.fail("find", "'" + P + "': No such file or directory");
      return;
    }
    auto Test = [&] {
      if (D < MinDepth)
        return;
      Path = P;
      St = Mine;
      Depth = D;
      Prune = false;
      if (eval(true) && !HasAction)
        S.out(P + "\n");
    };
    if (!DepthFirst)
      Test();
    bool Skip = Prune && !DepthFirst;
    Prune = false;
    if (Mine.type() == fs::file_type::directory_file && !Skip && D < MaxDepth) {
      std::error_code EC;
      Strings Kids;
      for (fs::directory_iterator It(S.path(P), EC, false), E; It != E && !EC;
           It.increment(EC))
        Kids.push_back(sys::path::filename(It->path()).str());
      llvm::sort(Kids);
      for (const std::string &K : Kids)
        walk(joinPath(P, K), D + 1);
    }
    if (DepthFirst)
      Test();
  }
};
} // namespace

static int doFind(ShellState &S, const Strings &Args) {
  Strings Roots;
  size_t I = 1;
  while (I < Args.size() && (Args[I] == "-L" || Args[I] == "-H"))
    ++I;
  while (I < Args.size() && Args[I][0] != '-' && Args[I] != "(" &&
         Args[I] != "!")
    Roots.push_back(Args[I++]);
  if (Roots.empty())
    Roots.push_back(".");
  Find F{S, Args};
  F.Start = I;
  F.Path = ".";
  F.eval(false); // options and syntax
  if (F.Bad)
    return 1;
  for (const std::string &R : Roots)
    F.walk(R, 0);
  return 0;
}

static int doXargs(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "0rtn:I:L:P:", {{"no-run-if-empty", 'r'}}, false))
    return 1;
  std::string In, Err;
  slurp(S, "-", In, &Err);
  Strings Items;
  if (O.has('0')) {
    SmallVector<StringRef, 32> P;
    StringRef(In).split(P, '\0', -1, false);
    for (StringRef X : P)
      Items.push_back(X.str());
  } else if (O.has('I')) {
    SmallVector<StringRef, 32> P;
    StringRef(In).split(P, '\n', -1, false);
    for (StringRef X : P)
      Items.push_back(X.trim().str());
  } else {
    std::string Cur;
    bool Have = false;
    for (size_t I = 0; I < In.size(); ++I) {
      char C = In[I];
      if (isSpace(C)) {
        if (Have)
          Items.push_back(Cur);
        Cur.clear();
        Have = false;
        continue;
      }
      Have = true;
      if (C == '\\' && I + 1 < In.size())
        Cur += In[++I];
      else if (C == '\'' || C == '"') {
        size_t E = std::min(In.find(C, I + 1), In.size());
        Cur += In.substr(I + 1, E - I - 1);
        I = E;
      } else
        Cur += C;
    }
    if (Have)
      Items.push_back(Cur);
  }
  Strings Cmd = O.Rest;
  if (Cmd.empty())
    Cmd.push_back("echo");
  int RC = 0;
  auto Run = [&](const Strings &C) {
    ShellState Sub = S;
    Sub.FDs[0] = openFile("/dev/null", OpenMode::Read, nullptr);
    if (Sub.runCommand(C))
      RC = 123;
  };
  if (O.has('I')) {
    for (const std::string &X : Items) {
      Strings C = Cmd;
      for (std::string &W : C)
        for (size_t J = 0;
             (J = W.find(O.value('I').str(), J)) != std::string::npos;
             J += X.size())
          W.replace(J, O.value('I').size(), X);
      Run(C);
    }
    return RC;
  }
  size_t Max = 5000;
  O.value('n').getAsInteger(10, Max);
  if (Items.empty() && !O.has('r'))
    Run(Cmd);
  for (size_t I = 0; I < Items.size();) {
    Strings C = Cmd;
    size_t Len = 0;
    for (size_t K = 0; K < Max && I < Items.size() && Len < 24000; ++K) {
      Len += Items[I].size() + 3;
      C.push_back(Items[I++]);
    }
    Run(C);
  }
  return RC;
}

//===--- tar --------------------------------------------------------------===//

namespace {
struct Tar {
  ShellState &S;
  FileRef F;
  bool Bad = false;
  Strings Exclude = {};
  bool Follow = false, Verbose = false, Absolute = false;

  bool excluded(StringRef Name) {
    StringRef Base = Name.rtrim('/').rsplit('/').second;
    if (Base.empty())
      Base = Name.rtrim('/');
    for (const std::string &P : Exclude)
      if (globMatch(P, Base) || globMatch(P, Name.rtrim('/')))
        return true;
    return false;
  }

  static void octal(char *P, size_t N, uint64_t V) {
    for (size_t I = N - 1; I-- > 0; V >>= 3)
      P[I] = '0' + (V & 7);
    P[N - 1] = 0;
  }
  void header(StringRef Name, char Type, unsigned Mode, uint64_t Size,
              int64_t Time, StringRef Link) {
    if (Name.size() > 100) {
      // GNU long name record.
      std::string Body = Name.str() + std::string(1, '\0');
      header("././@LongLink", 'L', 0644, Body.size(), 0, "");
      data(Body);
    }
    char H[512] = {};
    memcpy(H, Name.data(), std::min<size_t>(Name.size(), 100));
    octal(H + 100, 8, Mode);
    octal(H + 108, 8, 0);
    octal(H + 116, 8, 0);
    octal(H + 124, 12, Size);
    octal(H + 136, 12, Time < 0 ? 0 : Time);
    memset(H + 148, ' ', 8);
    H[156] = Type;
    memcpy(H + 157, Link.data(), std::min<size_t>(Link.size(), 99));
    memcpy(H + 257, "ustar\00000", 8);
    unsigned Sum = 0;
    for (unsigned char C : H)
      Sum += C;
    octal(H + 148, 7, Sum);
    H[155] = ' ';
    put(StringRef(H, 512));
  }
  void put(StringRef D) {
    if (!Bad && !writeFD(F->fd(), D))
      Bad = true;
  }
  void data(StringRef D) {
    put(D);
    if (size_t R = D.size() % 512)
      put(std::string(512 - R, '\0'));
  }
  void addFile(const std::string &Dir, const std::string &Name) {
    if (excluded(Name))
      return;
    std::string P = joinPath(Dir, Name);
    fs::file_status St;
    if (std::error_code EC = fs::status(P, St, Follow)) {
      S.fail("tar", Name + ": Cannot stat: " + EC.message());
      Failed = true;
      return;
    }
    StringRef Member = Name;
    if (!Absolute)
      Member = Member.ltrim('/');
    if (Verbose)
      S.err(Name + "\n");
    int64_t T = sys::toTimeT(St.getLastModificationTime());
    unsigned Mode = St.permissions() & 07777;
    if (St.type() == fs::file_type::directory_file) {
      header((Member.rtrim('/') + "/").str(), '5', Mode, 0, T, "");
      std::error_code EC;
      Strings Kids;
      for (fs::directory_iterator D(P, EC, false), E; D != E && !EC;
           D.increment(EC))
        Kids.push_back(sys::path::filename(D->path()).str());
      llvm::sort(Kids);
      for (const std::string &K : Kids)
        addFile(Dir, joinPath(Name, K));
      return;
    }
#ifndef _WIN32
    if (St.type() == fs::file_type::symlink_file) {
      SmallString<256> L;
      if (!fs::readlink(P, L))
        header(Member, '2', 0777, 0, T, L);
      return;
    }
#endif
    auto Buf = MemoryBuffer::getFile(P, false, false);
    if (!Buf) {
      S.fail("tar", Name + ": Cannot open: " + Buf.getError().message());
      Failed = true;
      return;
    }
    header(Member, '0', Mode, (*Buf)->getBufferSize(), T, "");
    data((*Buf)->getBuffer());
  }
  bool Failed = false;

  bool get(char *P, size_t N) {
    size_t Got = 0;
    while (Got < N) {
      long R = readFD(F->fd(), P + Got, N - Got);
      if (R <= 0)
        return false;
      Got += R;
    }
    return true;
  }

  struct PendingLink {
    std::string Path, To;
    bool Hard;
  };
  int makeLink(const PendingLink &L) {
    std::error_code EC;
    if (L.Hard)
      EC = fs::create_hard_link(L.To, L.Path);
#ifndef _WIN32
    else
      EC = fs::create_link(L.To, L.Path);
#endif
    if (!EC)
      return 0;
    return S.fail("tar",
                  L.Path + ": Cannot link to " + L.To + ": " + EC.message(), 2);
  }
  int extract(const std::string &Dir, const Strings &Only, bool List) {
    char H[512];
    // Links that may lead out of the directory are made when all else is done,
    // so that no member goes through them.
    SmallVector<PendingLink, 0> Links;
    std::string LongName;
    int RC = 0;
    while (get(H, 512)) {
      if (llvm::all_of(H, [](char C) { return C == 0; }))
        break;
      std::string Name(H, strnlen(H, 100));
      if (memcmp(H + 257, "ustar\0", 6) == 0 && H[345])
        Name = std::string(H + 345, strnlen(H + 345, 155)) + "/" + Name;
      if (!LongName.empty())
        Name = std::exchange(LongName, "");
      auto Oct = [&](size_t O, size_t N) {
        uint64_t V = 0;
        for (size_t I = O; I < O + N; ++I)
          if (H[I] >= '0' && H[I] <= '7')
            V = V * 8 + (H[I] - '0');
          else if (H[I] == 0)
            break;
        return V;
      };
      uint64_t Size = Oct(124, 12);
      char Type = H[156];
      std::string Link(H + 157, strnlen(H + 157, 100));
      if (Type == '5' || Type == '2' || Type == '1')
        Size = 0;
      if (Type == 'L') {
        std::string B((Size + 511) / 512 * 512, 0);
        if (!get(B.data(), B.size()))
          return S.fail("tar", "Unexpected EOF in archive", 2);
        LongName = B.c_str();
        continue;
      }
      bool Want = Only.empty();
      for (const std::string &O : Only)
        Want |= Name == O || StringRef(Name).starts_with(
                                 StringRef(O).rtrim('/').str() + "/");
      Want &= !excluded(Name);
      if (Want && (List || Verbose))
        S.out(Name + "\n");
      FileRef Out;
      std::string P;
      if (Want && !List && Type != 'x' && Type != 'g') {
        // Members stay below the directory.
        StringRef Rel = Absolute ? StringRef(Name) : StringRef(Name).ltrim('/');
        std::string C = cleanPath(Rel);
        if (!Absolute &&
            (C == ".." || StringRef(C).starts_with("../") || isAbsolute(C))) {
          RC = S.fail("tar", Name + ": Member name leaves the directory", 2);
          Want = false;
        } else {
          P = joinPath(Dir, C);
          bool Through = false;
          llvm::erase_if(Links, [&](const PendingLink &L) {
            Through |= StringRef(P).starts_with(L.Path + "/");
            return L.Path == P; // replaced by this member
          });
          std::string To = cleanPath(StringRef(Link).ltrim('/'));
          bool Leaves = To == ".." || StringRef(To).starts_with("../");
          if (Through) {
            RC = S.fail("tar", Name + ": Cannot open: Not a directory", 2);
          } else if (Type == '5') {
            if (std::error_code EC = makeDirectory(P, true, S.Umask))
              RC = S.fail("tar", Name + ": Cannot mkdir: " + EC.message(), 2);
          } else if (Type == '1' && !Absolute && Leaves) {
            RC = S.fail("tar", Name + ": Link leaves the directory", 2);
          } else {
            makeDirectory(sys::path::parent_path(P).str(), true, S.Umask);
            if (exists(P))
              removeFile(P);
            if (Type == '2') {
              bool Safe =
                  Absolute || !(isAbsolute(Link) ||
                                is_contained(llvm::split(Link, '/'), ".."));
              Links.push_back({P, Link, false});
              if (Safe)
                RC = std::max(RC, makeLink(Links.pop_back_val()));
            } else if (Type == '1') {
              Links.push_back({P, joinPath(Dir, Absolute ? Link : To), true});
              bool Later = llvm::any_of(Links, [&](const PendingLink &L) {
                return L.Path == Links.back().To;
              });
              if (!Later)
                RC = std::max(RC, makeLink(Links.pop_back_val()));
            } else {
              std::string Err;
              Out = openFile(P, OpenMode::Write, &Err, S.Umask);
              if (!Out)
                RC = S.fail("tar", Name + ": Cannot open: " + Err, 2);
            }
          }
        }
      }
      uint64_t Left = (Size + 511) / 512 * 512, Data = Size;
      std::vector<char> Buf(65536);
      while (Left) {
        size_t N = std::min<uint64_t>(Left, Buf.size());
        if (!get(Buf.data(), N))
          return S.fail("tar", "Unexpected EOF in archive", 2);
        size_t D = std::min<uint64_t>(N, Data);
        if (Out)
          writeFD(Out->fd(), StringRef(Buf.data(), D));
        Data -= D;
        Left -= N;
      }
      if (Out) {
        Out.reset();
        fs::setPermissions(
            P, static_cast<fs::perms>(Oct(100, 8) & 0777 & ~S.Umask));
        auto T = sys::toTimePoint(std::time_t(Oct(136, 12)));
        setTimes(P, T, T);
      }
    }
    for (const PendingLink &L : Links)
      RC = std::max(RC, makeLink(L));
    // Take the padding, so that the writer does not see a closed pipe.
    while (readFD(F->fd(), H, sizeof(H)) > 0)
      ;
    return RC;
  }
};
} // namespace

static int doTar(ShellState &S, const Strings &Args) {
  Tar T{S, nullptr};
  std::string File = "-", Dir = S.Cwd;
  char Mode = 0;
  Strings Names;
  bool Compressed = false;
  size_t I = 1;
  // The first word may lack its dash (tar cfX file list): then the values
  // follow in the order of the letters.
  auto Take = [&](StringRef Flags, bool Old) {
    for (size_t J = 0; J < Flags.size(); ++J) {
      char C = Flags[J];
      auto Value = [&]() -> std::string {
        if (!Old && J + 1 < Flags.size()) {
          std::string V = Flags.substr(J + 1).str();
          J = Flags.size();
          return V;
        }
        return I < Args.size() ? Args[I++] : "";
      };
      switch (C) {
      case 'c':
      case 'x':
      case 't':
        Mode = C;
        break;
      case 'f':
        File = Value();
        break;
      case 'v':
        T.Verbose = true;
        break;
      case 'h':
        T.Follow = true;
        break;
      case 'P':
        T.Absolute = true;
        break;
      case 'X': {
        std::string L, Err;
        if (!slurp(S, Value(), L, &Err))
          return S.fail("tar", Err, 2);
        SmallVector<StringRef, 16> Lines;
        StringRef(L).split(Lines, '\n', -1, false);
        for (StringRef X : Lines)
          T.Exclude.push_back(X.trim().str());
        break;
      }
      case 'C':
        Dir = joinPath(Dir, Value());
        break;
      case 'z':
      case 'j':
      case 'J':
        Compressed = true;
        break;
      case 'p':
      case 'o':
      case 'm':
      case 'k':
        break;
      default:
        return S.fail("tar", "invalid option -- '" + std::string(1, C) + "'",
                      2);
      }
    }
    return 0;
  };
  if (I < Args.size() && Args[I][0] != '-') {
    std::string A = Args[I++];
    if (int RC = Take(A, true))
      return RC;
  }
  while (I < Args.size()) {
    StringRef A = Args[I++];
    if (A.consume_front("--")) {
      if (A.consume_front("exclude="))
        T.Exclude.push_back(A.str());
      else if (A == "create" || A == "extract" || A == "list")
        Mode = A == "create" ? 'c' : A == "extract" ? 'x' : 't';
      else if (A.consume_front("file="))
        File = A.str();
      else if (A.consume_front("directory="))
        Dir = joinPath(Dir, A);
      else if (A == "gzip")
        Compressed = true;
      // Owners, formats and the like have no effect here.
      continue;
    }
    if (A.size() > 1 && A[0] == '-') {
      if (int RC = Take(A.drop_front(), false))
        return RC;
      continue;
    }
    if (Mode == 'c') {
      if (!T.F) {
        std::string Err;
        T.F = Compressed ? nullptr
              : File == "-"
                  ? S.FDs[1]
                  : openFile(S.path(File), OpenMode::Write, &Err, S.Umask);
      }
      if (T.F)
        T.addFile(Dir, A.str());
    }
    Names.push_back(A.str());
  }
  if (Compressed) {
    // Compression needs a separate program; Windows 10 and later have tar.exe.
    const std::string *Path = S.get("PATH");
    std::string P = findProgram("tar", Path ? *Path : "", S.Cwd);
    if (P.empty())
      return S.fail("tar", "compressed archives need tar on the PATH", 2);
    FileRef FDs[3] = {S.FDs[0], S.FDs[1], S.FDs[2]};
    std::string Err;
    return runProcess(P, Args, S.envStrings(), S.Cwd, FDs, &Err, S.Umask);
  }
  if (!Mode)
    return S.fail("tar", "You must specify one of the -c, -x or -t options", 2);
  if (Mode == 'c') {
    if (!T.F)
      return S.fail("tar", "cannot write the archive", 2);
    T.put(std::string(1024, '\0'));
    return T.Failed || T.Bad ? 2 : 0;
  }
  std::string Err;
  T.F = File == "-" ? S.FDs[0] : openFile(S.path(File), OpenMode::Read, &Err);
  if (!T.F)
    return S.fail("tar", File + ": Cannot open: " + Err, 2);
  return T.extract(Dir, Names, Mode == 't');
}

//===--- test -------------------------------------------------------------===//

namespace {
struct Test {
  ShellState &S;
  const Strings &A;
  std::string Name;
  size_t I = 0;
  bool Bad = false;

  static bool isBinary(StringRef O) {
    return StringSwitch<bool>(O)
        .Cases({"=", "==", "!=", "-eq", "-ne", "-lt", "-le", "-gt", "-ge",
                "-nt", "-ot", "-ef", "<", ">"},
               true)
        .Default(false);
  }
  static bool isUnary(StringRef O) {
    return O.size() == 2 && O[0] == '-' &&
           StringRef("bcdefghknoprstuwxzLOGS").contains(O[1]);
  }
  long long number(StringRef V) {
    long long N = 0;
    if (V.trim().getAsInteger(10, N)) {
      if (!Bad)
        S.fail(Name, V.str() + ": bad number");
      Bad = true;
    }
    return N;
  }
  bool unary(char O, const std::string &V) {
    std::string P = S.path(V);
    fs::file_status St;
    switch (O) {
    case 'n':
      return !V.empty();
    case 'z':
      return V.empty();
    case 'L':
    case 'h':
      return isLink(P);
    case 't': {
      int N = 0;
      StringRef(V).getAsInteger(10, N);
      auto It = S.FDs.find(N);
      return It != S.FDs.end() && It->second &&
             sys::Process::FileDescriptorIsDisplayed(It->second->fd());
    }
    case 'o':
      return false;
    }
    if (V.empty())
      return false;
    if (fs::status(P, St)) {
#ifdef _WIN32
      // "test -f conftest" is true for conftest.exe, as in MSYS2.
      P += ".exe";
      if (fs::status(P, St) || St.type() != fs::file_type::regular_file)
        return false;
#else
      return false;
#endif
    }
    switch (O) {
    case 'd':
      return St.type() == fs::file_type::directory_file;
    case 'f':
      return St.type() == fs::file_type::regular_file;
    case 's':
      return St.getSize() > 0;
    case 'r':
      return true;
    case 'w':
      return fs::can_write(P);
    case 'x':
#ifdef _WIN32
      return true;
#else
      return ::access(P.c_str(), X_OK) == 0;
#endif
    case 'p':
      return St.type() == fs::file_type::fifo_file;
    case 'S':
      return St.type() == fs::file_type::socket_file;
    case 'b':
      return St.type() == fs::file_type::block_file;
    case 'c':
      return St.type() == fs::file_type::character_file;
    }
    return true; // -e and the owner tests
  }
  bool binary(StringRef L, StringRef O, StringRef R) {
    if (O == "=" || O == "==")
      return L == R;
    if (O == "!=")
      return L != R;
    if (O == "<")
      return L < R;
    if (O == ">")
      return L > R;
    if (O == "-nt" || O == "-ot" || O == "-ef") {
      fs::file_status X, Y;
      bool HX = !fs::status(S.path(L), X), HY = !fs::status(S.path(R), Y);
      if (O == "-ef")
        return HX && HY && X.getUniqueID() == Y.getUniqueID();
      if (O == "-ot") {
        std::swap(HX, HY);
        std::swap(X, Y);
      }
      return HX &&
             (!HY || X.getLastModificationTime() > Y.getLastModificationTime());
    }
    long long X = number(L), Y = number(R);
    return O == "-eq"   ? X == Y
           : O == "-ne" ? X != Y
           : O == "-lt" ? X < Y
           : O == "-le" ? X <= Y
           : O == "-gt" ? X > Y
                        : X >= Y;
  }
  bool orExpr() {
    bool V = andExpr();
    while (I < A.size() && A[I] == "-o") {
      ++I;
      bool R = andExpr();
      V = V || R;
    }
    return V;
  }
  bool andExpr() {
    bool V = notExpr();
    while (I < A.size() && A[I] == "-a") {
      ++I;
      bool R = notExpr();
      V = V && R;
    }
    return V;
  }
  bool notExpr() {
    if (I < A.size() && A[I] == "!" &&
        !(I + 2 < A.size() && isBinary(A[I + 1]) && A.size() - I == 3)) {
      ++I;
      return !notExpr();
    }
    return primary();
  }
  bool primary() {
    if (I >= A.size()) {
      Bad = true;
      return false;
    }
    if (I + 2 < A.size() && isBinary(A[I + 1])) {
      I += 3;
      return binary(A[I - 3], A[I - 2], A[I - 1]);
    }
    if (A[I] == "(" && I + 1 < A.size()) {
      ++I;
      bool V = orExpr();
      if (I < A.size() && A[I] == ")")
        ++I;
      else
        Bad = true;
      return V;
    }
    if (isUnary(A[I]) && I + 1 < A.size()) {
      I += 2;
      return unary(A[I - 2][1], A[I - 1]);
    }
    return !A[I++].empty();
  }
};
} // namespace

int evalTest(ShellState &S, const Strings &Args, StringRef Name) {
  if (Args.empty())
    return 1;
  // POSIX fixes the meaning by the number of operands, up to four.
  if (Args.size() == 1)
    return Args[0].empty();
  if (Args.size() == 2 && Args[0] == "!")
    return !Args[1].empty();
  if (Args.size() == 3 && Test::isBinary(Args[1])) {
    Test T{S, Args, Name.str()};
    bool V = T.binary(Args[0], Args[1], Args[2]);
    return T.Bad ? 2 : !V;
  }
  Test T{S, Args, Name.str()};
  bool V = T.orExpr();
  if (T.Bad || T.I != Args.size()) {
    if (!T.Bad)
      S.fail(Name, Args[T.I] + ": unexpected operator");
    return 2;
  }
  return !V;
}

//===----------------------------------------------------------------------===//

static int doShell(ShellState &S, const Strings &Args) {
  // A new shell: only the environment is inherited.
  ShellState Sub;
  Sub.FDs = S.FDs;
  Sub.Cwd = S.Cwd;
  Sub.importEnvironment(S.envStrings());
  Sub.set("PWD", S.Cwd);
  Sub.Arg0 = Args[0];
  size_t I = 1;
  bool C = false, Stdin = false;
  for (; I < Args.size(); ++I) {
    StringRef A = Args[I];
    if (A == "--") {
      ++I;
      break;
    }
    if (A.starts_with("--")) // --login, --norc, --posix
      continue;
    if (A.size() < 2 || (A[0] != '-' && A[0] != '+'))
      break;
    bool On = A[0] == '-';
    for (char O : A.drop_front())
      switch (O) {
      case 'c':
        C = true;
        break;
      case 's':
        Stdin = true;
        break;
      case 'e':
        Sub.ErrExit = On;
        break;
      case 'u':
        Sub.NoUnset = On;
        break;
      case 'x':
        Sub.XTrace = On;
        break;
      case 'f':
        Sub.NoGlob = On;
        break;
      case 'n':
        Sub.NoExec = On;
        break;
      }
  }
  std::string Text, Err;
  if (C) {
    if (I >= Args.size())
      return S.fail(Args[0], "-c requires an argument", 2);
    Text = Args[I++];
    if (I < Args.size())
      Sub.Arg0 = Args[I++];
  } else if (I < Args.size() && !Stdin) {
    Sub.Arg0 = Args[I];
    ErrorOr<std::string> Buf = readText(S.path(Args[I++]));
    if (!Buf)
      return S.fail(Args[0], Sub.Arg0 + ": " + Buf.getError().message(), 127);
    Text = std::move(*Buf);
  } else {
    slurp(S, "-", Text, &Err);
  }
  Sub.Positional.assign(Args.begin() + std::min(I, Args.size()), Args.end());
  if (Sub.NoExec) {
    if (parseShell(Text, &Err))
      return 0;
    return S.fail(Sub.Arg0, Err, 2);
  }
  return Sub.run(Text);
}

int shellMain(const Strings &Args) {
  ShellState S;
  SmallString<256> Cwd;
  fs::current_path(Cwd);
  S.Cwd = cleanPath(Cwd);
  S.importEnvironment(environment());
  return doShell(S, Args);
}

/// Compresses with the deflate data of LLVM's zlib support, or stores the data
/// when LLVM is built without it.  The header has no name and no time, so the
/// same input always gives the same file.
static int doGzip(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "cfknqv123456789",
               {{"stdout", 'c'},
                {"to-stdout", 'c'},
                {"force", 'f'},
                {"keep", 'k'},
                {"no-name", 'n'},
                {"quiet", 'q'},
                {"best", '9'},
                {"fast", '1'}}))
    return 1;
  int Level = 6;
  for (const auto &F : O.Found)
    if (isDigit(F.first))
      Level = F.first - '0';
  Strings Files = O.Rest;
  if (Files.empty())
    Files.push_back("-");
  int RC = 0;
  for (const std::string &F : Files) {
    std::string In;
    std::string Err;
    if (!slurp(S, F, In, &Err)) {
      RC = S.fail("gzip", F + ": " + Err);
      continue;
    }
    auto LE = [](uint32_t V, unsigned N) {
      std::string R;
      for (unsigned I = 0; I < N; ++I)
        R += static_cast<char>(V >> (8 * I));
      return R;
    };
    std::string Out("\x1f\x8b\x08\0\0\0\0\0\0\xff", 10);
    if (compression::zlib::isAvailable()) {
      SmallVector<uint8_t, 0> Z;
      compression::zlib::compress(arrayRefFromStringRef(In), Z, Level);
      // The zlib header has 2 bytes, its checksum 4.
      Out.append(Z.begin() + 2, Z.end() - 4);
    } else {
      size_t I = 0;
      do {
        size_t N = std::min<size_t>(In.size() - I, 0xffff);
        Out += static_cast<char>(I + N == In.size());
        Out += LE(N, 2) + LE(~N, 2) + In.substr(I, N);
        I += N;
      } while (I < In.size());
    }
    Out += LE(llvm::crc32(arrayRefFromStringRef(In)), 4) + LE(In.size(), 4);
    if (F == "-" || O.has('c')) {
      S.out(Out);
      continue;
    }
    std::string To = S.path(F + ".gz");
    if (exists(To) && !O.has('f')) {
      RC = S.fail("gzip", F + ".gz already exists");
      continue;
    }
    FileRef W = openFile(To, OpenMode::Write, &Err, S.Umask);
    if (!W || !writeFD(W->fd(), Out)) {
      RC = S.fail("gzip", F + ".gz: " + Err);
      continue;
    }
    if (!O.has('k'))
      removeFile(S.path(F));
  }
  return RC;
}

void registerFileApplets(StringMap<Applet> &M) {
  M["mkdir"] = doMkdir;
  M["rmdir"] = doRmdir;
  M["rm"] = doRm;
  M["cp"] = doCp;
  M["mv"] = doMv;
  M["ln"] = doLn;
  M["touch"] = doTouch;
  M["chmod"] = doChmod;
  M["chown"] = M["chgrp"] = doChown;
  M["install"] = doInstall;
  M["cat"] = doCat;
  M["tee"] = doTee;
  M["basename"] = doBasename;
  M["dirname"] = doDirname;
  M["env"] = doEnv;
  M["printenv"] = doPrintenv;
  M["sleep"] = doSleep;
  M["uname"] = doUname;
#ifdef _WIN32
  M["cygpath"] = doCygpath;
#endif
  M["whoami"] = doWhoami;
  M["id"] = doId;
  M["hostname"] = doHostname;
  M["which"] = doWhich;
  M["date"] = doDate;
  M["mktemp"] = doMktemp;
  M["readlink"] = M["realpath"] = doReadlink;
  M["ls"] = doLs;
  M["find"] = doFind;
  M["xargs"] = doXargs;
  M["tar"] = doTar;
  M["gzip"] = doGzip;
  M["sh"] = doShell;
}

Applet findApplet(StringRef Name) {
  static const StringMap<Applet> M = [] {
    StringMap<Applet> R;
    registerFileApplets(R);
    registerTextApplets(R);
    return R;
  }();
  auto It = M.find(Name);
  return It == M.end() ? nullptr : It->second;
}

Strings appletNames() {
  StringMap<Applet> R;
  registerFileApplets(R);
  registerTextApplets(R);
  Strings N;
  for (const auto &E : R)
    N.push_back(E.first().str());
  llvm::sort(N);
  return N;
}

} // namespace gmake
