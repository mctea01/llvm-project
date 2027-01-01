//===- Files.cpp - rm, cp, mv, install and the like -----------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Files.h"
#include "llvm/Support/ConvertUTF.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/Signals.h"
#include <atomic>
#include <functional>
#include <set>

#ifdef _WIN32
#include "llvm/Support/Windows/WindowsSupport.h"
#include "llvm/Support/WindowsError.h"
#include <winioctl.h>
#else
#include <fcntl.h>
#include <grp.h>
#include <pwd.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <sys/xattr.h>
#endif

using namespace llvm;
namespace fs = llvm::sys::fs;

namespace gmake {

//===----------------------------------------------------------------------===//
// Helpers
//===----------------------------------------------------------------------===//

std::string baseName(StringRef P) {
#ifdef _WIN32
  P = P.rtrim("/\\");
  size_t I = P.find_last_of("/\\:");
#else
  P = P.rtrim('/');
  size_t I = P.rfind('/');
#endif
  return (I == StringRef::npos ? P : P.substr(I + 1)).str();
}

/// The path without separators at its end, which would follow a link.
static std::string bare(const std::string &P) {
  StringRef R = StringRef(P).rtrim('/');
  if (R.empty() || R.ends_with(":"))
    return P;
  return R.str();
}

bool isLink(const std::string &P) {
#ifdef _WIN32
  SmallVector<wchar_t, 128> W;
  if (sys::windows::widenPath(bare(P), W))
    return false;
  DWORD A = ::GetFileAttributesW(W.data());
  if (A == INVALID_FILE_ATTRIBUTES || !(A & FILE_ATTRIBUTE_REPARSE_POINT))
    return false;
  // Other reparse points, such as files in OneDrive, are no links.
  WIN32_FIND_DATAW D;
  HANDLE H = ::FindFirstFileW(W.data(), &D);
  if (H == INVALID_HANDLE_VALUE)
    return true;
  ::FindClose(H);
  return IsReparseTagNameSurrogate(D.dwReserved0);
#else
  fs::file_status St;
  return !fs::status(bare(P), St, false) &&
         St.type() == fs::file_type::symlink_file;
#endif
}

#ifdef _WIN32
/// What a junction holds.
static std::error_code readJunction(const std::string &P,
                                    SmallVectorImpl<char> &Target) {
  SmallVector<wchar_t, 128> W;
  if (std::error_code EC = sys::windows::widenPath(bare(P), W))
    return EC;
  HANDLE H = ::CreateFileW(
      W.data(), FILE_READ_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
      nullptr);
  if (H == INVALID_HANDLE_VALUE)
    return mapWindowsError(::GetLastError());
  alignas(8) char B[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
  DWORD N = 0;
  bool Ok = ::DeviceIoControl(H, FSCTL_GET_REPARSE_POINT, nullptr, 0, B,
                              sizeof(B), &N, nullptr);
  ::CloseHandle(H);
  // A tag, a length, the places and the lengths of two names, and the names.
  // The second one is for users; a volume without a letter has none.
  size_t At = 16;
  if (Ok && N >= At &&
      support::endian::read32le(B) == IO_REPARSE_TAG_MOUNT_POINT) {
    size_t Len = support::endian::read16le(B + 14);
    At += support::endian::read16le(B + 12);
    if (Len && At + Len <= N)
      return sys::windows::UTF16ToUTF8(reinterpret_cast<wchar_t *>(B + At),
                                       Len / sizeof(wchar_t), Target);
  }
  return std::make_error_code(std::errc::invalid_argument);
}
#endif

std::error_code readLink(const std::string &P, std::string &Target) {
  SmallString<256> L;
  std::error_code EC = fs::readlink(P, L);
#ifdef _WIN32
  if (EC == std::errc::invalid_argument)
    EC = readJunction(P, L);
  llvm::replace(L, '\\', '/');
#endif
  Target = std::string(L);
  return EC;
}

std::error_code makeSymbolicLink(const std::string &Target,
                                 const std::string &P, bool Directory) {
#ifdef _WIN32
  SmallVector<wchar_t, 128> T, W;
  std::string Back = Target;
  llvm::replace(Back, '/', '\\');
  if (std::error_code EC = sys::windows::widenPath(Back, T))
    return EC;
  if (std::error_code EC = sys::windows::widenPath(P, W))
    return EC;
  DWORD Flags = 0;
  if (Directory || StringRef(Target).ends_with("/") ||
      fs::is_directory(joinPath(sys::path::parent_path(P), Target)))
    Flags = SYMBOLIC_LINK_FLAG_DIRECTORY;
  // Developer Mode lets everyone make links, but only with a flag that is an
  // error before Windows 10 1703.
  const DWORD Unprivileged = 2;
  DWORD E = 0;
  if (!::CreateSymbolicLinkW(W.data(), T.data(), Flags | Unprivileged)) {
    E = ::GetLastError();
    if (E == ERROR_INVALID_PARAMETER)
      E = ::CreateSymbolicLinkW(W.data(), T.data(), Flags) ? 0
                                                           : ::GetLastError();
  }
  // Wine reports success and makes nothing.
  if (!E && !isLink(P))
    E = ERROR_NOT_SUPPORTED;
  if (E == ERROR_PRIVILEGE_NOT_HELD || E == ERROR_INVALID_FUNCTION ||
      E == ERROR_NOT_SUPPORTED)
    return std::make_error_code(std::errc::operation_not_permitted);
  return E ? mapWindowsError(E) : std::error_code();
#else
  return fs::create_symlink(Target, P);
#endif
}

bool isLinkRefused(std::error_code EC) {
#ifdef _WIN32
  return EC == std::errc::operation_not_permitted;
#else
  return false;
#endif
}

const char NoLinkHere[] =
    "it does not exist, and without Developer Mode or the rights of an "
    "administrator links are copies here";

bool fileExists(const std::string &P, bool Follow) {
  fs::file_status St;
  return !fs::status(P, St, Follow) || (!Follow && isLink(P));
}

bool pathExists(const std::string &P) {
#ifdef _WIN32
  // Windows looks at the link itself.
  if (isLink(P))
    return fileExists(P, true);
#endif
  return fs::exists(P);
}

bool isRealDirectory(const std::string &P) {
  return fs::is_directory(P) && !isLink(P);
}

bool DirectoryChain::enter(const std::string &P) {
  fs::file_status St;
  bool Known = !fs::status(P, St);
  if (Known && is_contained(Ids, St.getUniqueID()))
    return false;
  Ids.push_back(St.getUniqueID());
  return true;
}

std::error_code listDirectory(const std::string &P, Strings &Names) {
  std::error_code EC;
  for (fs::directory_iterator D(P, EC, false), E; D != E && !EC;
       D.increment(EC))
    Names.push_back(sys::path::filename(D->path()).str());
  llvm::sort(Names);
  return EC;
}

std::error_code removeEntry(const std::string &P) {
#ifdef _WIN32
  SmallVector<wchar_t, 128> W;
  if (std::error_code EC = sys::windows::widenPath(bare(P), W))
    return EC;
  for (int Try = 0;; ++Try) {
    DWORD A = ::GetFileAttributesW(W.data());
    if (A == INVALID_FILE_ATTRIBUTES)
      return mapWindowsError(::GetLastError());
    // For a link to a directory, this removes the link.
    if (A & FILE_ATTRIBUTE_DIRECTORY ? ::RemoveDirectoryW(W.data())
                                     : ::DeleteFileW(W.data()))
      return std::error_code();
    DWORD E = ::GetLastError();
    if (Try || !(A & FILE_ATTRIBUTE_READONLY) || E == ERROR_DIR_NOT_EMPTY)
      return mapWindowsError(E);
    // A read-only file cannot be deleted before it is made writable.
    ::SetFileAttributesW(W.data(), A & ~FILE_ATTRIBUTE_READONLY);
  }
#else
  if (::remove(bare(P).c_str()) == 0)
    return std::error_code();
  return std::error_code(errno, std::generic_category());
#endif
}

std::error_code removeTree(const std::string &P) {
  if (isRealDirectory(P)) {
    Strings Kids;
    if (std::error_code EC = listDirectory(P, Kids))
      return EC;
    for (const std::string &K : Kids)
      if (std::error_code EC = removeTree(joinPath(P, K)))
        return EC;
  }
  return removeEntry(P);
}

std::error_code moveEntry(const std::string &From, const std::string &To) {
#ifdef _WIN32
  SmallVector<wchar_t, 128> A, B;
  if (std::error_code EC = sys::windows::widenPath(bare(From), A))
    return EC;
  if (std::error_code EC = sys::windows::widenPath(bare(To), B))
    return EC;
  // An empty directory gives way to another one.
  if (isRealDirectory(From) && isRealDirectory(To) &&
      !fs::equivalent(From, To) && !::RemoveDirectoryW(B.data()))
    return mapWindowsError(::GetLastError());
  // Nothing replaces a link to a directory, and such a link replaces nothing.
  fs::file_status X, Y;
  if ((isLink(From) || isLink(To)) && !isRealDirectory(To) &&
      !fs::status(bare(From), X, false) && !fs::status(bare(To), Y, false) &&
      X.getUniqueID() != Y.getUniqueID() &&
      (X.type() == fs::file_type::directory_file ||
       Y.type() == fs::file_type::directory_file))
    if (std::error_code EC = removeEntry(To))
      return EC;
  // Virus scanners and the like may have the file open for a moment.
  for (int Try = 0;; ++Try) {
    if (::MoveFileExW(A.data(), B.data(), MOVEFILE_REPLACE_EXISTING))
      return std::error_code();
    DWORD E = ::GetLastError();
    if (E == ERROR_NOT_SAME_DEVICE)
      return std::make_error_code(std::errc::cross_device_link);
    if (Try == 10 || (E != ERROR_SHARING_VIOLATION && E != ERROR_ACCESS_DENIED))
      return mapWindowsError(E);
    DWORD Attr = ::GetFileAttributesW(B.data());
    if (Attr != INVALID_FILE_ATTRIBUTES && (Attr & FILE_ATTRIBUTE_READONLY))
      ::SetFileAttributesW(B.data(), Attr & ~FILE_ATTRIBUTE_READONLY);
    ::Sleep(Try * 5);
  }
#else
  if (::rename(bare(From).c_str(), bare(To).c_str()) == 0)
    return std::error_code();
  return std::error_code(errno, std::generic_category());
#endif
}

std::error_code replaceEntry(const std::string &New, const std::string &To) {
  std::error_code EC = moveEntry(New, To);
  // Nothing moves if both are names of one file already.
  if (EC || fileExists(New))
    removeTree(New);
  sys::DontRemoveFileOnSignal(New);
  return EC;
}

/// Links counts those that led here.
static std::error_code realPath(const std::string &P, MissingParts Missing,
                                std::string &Out, unsigned Links) {
#ifdef _WIN32
  // Windows drops "x/.." without a look at x, which can be a link.
  size_t Dots = (P + "/").find("/../");
  if (Dots != std::string::npos && Dots) {
    std::string Front;
    if (std::error_code EC = realPath(
            P.substr(0, Dots),
            Missing == MissingParts::Any ? Missing : MissingParts::None, Front,
            Links))
      return EC;
    Front = cleanPath(Front + "/..");
    StringRef Rest = StringRef(P).substr(Dots + 3).ltrim('/');
    return realPath(Rest.empty() ? Front : joinPath(Front, Rest), Missing, Out,
                    Links);
  }
#endif
  SmallString<256> R;
  if (!fs::real_path(P, R)) {
    Out = cleanPath(R);
    return std::error_code();
  }
  std::error_code None =
      std::make_error_code(std::errc::no_such_file_or_directory);
  std::string C = bare(P);
  // A link to what does not exist.
  if (std::string L; Missing != MissingParts::None && !readLink(C, L)) {
    if (Links >= 40)
      return std::make_error_code(std::errc::too_many_symbolic_link_levels);
    return realPath(joinPath(sys::path::parent_path(C), L), Missing, Out,
                    Links + 1);
  }
  StringRef Up = sys::path::parent_path(C);
  if (Missing == MissingParts::None || Up.empty() || Up == C)
    return None;
  if (std::error_code EC =
          realPath(Up.str(),
                   Missing == MissingParts::Last ? MissingParts::None : Missing,
                   Out, Links))
    return EC;
  if (Missing == MissingParts::Last && !fs::is_directory(Out))
    return std::make_error_code(std::errc::not_a_directory);
  Out = cleanPath(joinPath(Out, sys::path::filename(C)));
  return std::error_code();
}

std::error_code realPath(const std::string &P, MissingParts Missing,
                         std::string &Out) {
  return realPath(P, Missing, Out, 0);
}

#ifndef _WIN32
static timespec toTimeSpec(sys::TimePoint<> T) {
  using namespace std::chrono;
  auto Sec = floor<seconds>(T);
  timespec S = {};
  S.tv_sec = sys::toTimeT(Sec);
  S.tv_nsec = duration_cast<nanoseconds>(T - Sec).count();
  return S;
}
#endif

std::error_code setFileTimes(const std::string &P, FileTime A, FileTime M,
                             bool Follow) {
#ifdef _WIN32
  SmallVector<wchar_t, 128> W;
  if (std::error_code EC = sys::windows::widenPath(P, W))
    return EC;
  HANDLE H = ::CreateFileW(
      W.data(), FILE_WRITE_ATTRIBUTES,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING,
      FILE_FLAG_BACKUP_SEMANTICS | (Follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT),
      nullptr);
  if (H == INVALID_HANDLE_VALUE)
    return mapWindowsError(::GetLastError());
  // The clock that the file system uses for new files.
  FILETIME Now;
  ::GetSystemTimeAsFileTime(&Now);
  auto Make = [&](const FileTime &T) {
    return T.K == FileTime::Given ? sys::toFILETIME(T.T) : Now;
  };
  FILETIME FA = Make(A), FM = Make(M);
  std::error_code EC;
  if (!::SetFileTime(H, nullptr, A.K == FileTime::Keep ? nullptr : &FA,
                     M.K == FileTime::Keep ? nullptr : &FM))
    EC = mapWindowsError(::GetLastError());
  ::CloseHandle(H);
  return EC;
#else
  // UTIME_NOW is the clock that the file system uses for new files.  The time
  // of day can be ahead of it, and a file made next would then look older.
  auto Make = [](const FileTime &T) {
    timespec S = {};
    if (T.K == FileTime::Given)
      S = toTimeSpec(T.T);
    else
      S.tv_nsec = T.K == FileTime::Now ? UTIME_NOW : UTIME_OMIT;
    return S;
  };
  timespec T[2] = {Make(A), Make(M)};
  if (::utimensat(AT_FDCWD, P.c_str(), T, Follow ? 0 : AT_SYMLINK_NOFOLLOW))
    return std::error_code(errno, std::generic_category());
  return std::error_code();
#endif
}

bool keepOwner(const std::string &P, const fs::file_status &St) {
#ifndef _WIN32
  if (::lchown(P.c_str(), St.getUser(), St.getGroup())) {
    if (::lchown(P.c_str(), -1, St.getGroup()))
      (void)0; // the group of a new file stays
    return false;
  }
#endif
  return true;
}

#ifdef __linux__
static const char AccessList[] = "system.posix_acl_access";
static const char DefaultList[] = "system.posix_acl_default";

/// An extended attribute of the open file FD or else of P, "" if there is none.
/// Without a name, the names of all.
static std::string attribute(const std::string &P, int FD, const char *Name) {
  auto Get = [&](char *Buf, size_t N) {
    if (!Name)
      return FD < 0 ? ::listxattr(P.c_str(), Buf, N) : ::flistxattr(FD, Buf, N);
    return FD < 0 ? ::getxattr(P.c_str(), Name, Buf, N)
                  : ::fgetxattr(FD, Name, Buf, N);
  };
  std::string V(std::max<ssize_t>(Get(nullptr, 0), 0), '\0');
  if (!V.empty())
    V.resize(std::max<ssize_t>(Get(V.data(), V.size()), 0));
  return V;
}
#endif

/// Gives To the extended attributes of From that don't say who may use it.
static std::error_code keepExtended(const std::string &From, int FD,
                                    const std::string &To) {
  std::error_code EC;
#ifdef __linux__
  std::string All = attribute(From, FD, nullptr);
  for (StringRef Names = All; !Names.empty();) {
    StringRef N;
    std::tie(N, Names) = Names.split('\0');
    // These depend on where the file is.
    if (N.starts_with("system.") || N == "security.selinux" ||
        N == "security.evm" || N == "security.ima")
      continue;
    std::string V = attribute(From, FD, N.data());
    if (::setxattr(To.c_str(), N.data(), V.data(), V.size(), 0))
      EC = std::error_code(errno, std::generic_category());
  }
#endif
  return EC;
}

std::error_code keepMode(const std::string &From, int FD, const std::string &To,
                         unsigned Mode) {
  std::error_code Lost;
#ifdef __linux__
  for (const char *Name : {AccessList, DefaultList}) {
    std::string V = attribute(From, FD, Name);
    if (V.empty() || !::setxattr(To.c_str(), Name, V.data(), V.size(), 0))
      continue;
    Lost = std::error_code(errno, std::generic_category());
    // With the list, the permissions of the group are only its limit.  The
    // group keeps what its own entry says.
    for (size_t I = 4; Name == AccessList && I + 8 <= V.size(); I += 8)
      if (support::endian::read16le(&V[I]) == 4)
        Mode &= ~070 | (support::endian::read16le(&V[I + 2]) & 7) << 3;
  }
#endif
  std::error_code EC = fs::setPermissions(To, static_cast<fs::perms>(Mode));
  return EC ? EC : Lost;
}

bool askUser(ShellState &S, StringRef Question) {
  S.err(Question);
  FileRef In = fdOf(S, 0);
  std::string L;
  char C;
  while (In && readFD(In->fd(), &C, 1) == 1 && C != '\n')
    L += C;
  return !L.empty() && (L[0] == 'y' || L[0] == 'Y');
}

static std::string quote(StringRef P) { return "'" + P.str() + "'"; }

static bool hasOperands(ShellState &S, const Options &O) {
  if (O.Rest.empty())
    S.fail(O.Name, "missing operand");
  return !O.Rest.empty();
}

//===----------------------------------------------------------------------===//
// rm, rmdir, mkdir
//===----------------------------------------------------------------------===//

/// "/", a drive, "." and "..": never removed.
static bool isProtected(ShellState &S, StringRef P) {
  StringRef R = P.rtrim('/'), B = R.rsplit('/').second;
  if (R == "." || R == ".." || B == "." || B == "..")
    return true;
  std::string C = cleanPath(S.path(P));
  return C.empty() || C == "/" ||
         (C.size() <= 3 && C.size() > 1 && C[1] == ':');
}

namespace {
struct Remover {
  ShellState &S;
  bool Recursive, Force, Ask, Verbose, EmptyDirs;
  int RC = 0;

  void fail(const std::string &F, const Twine &Why) {
    RC = S.fail("rm", "cannot remove " + quote(F) + ": " + Why.str());
  }
  /// True if F is gone.
  bool remove(const std::string &F) {
    std::string P = S.path(F);
    bool Dir = isRealDirectory(P);
    if (Dir && Recursive) {
      if (Ask && !askUser(S, "rm: descend into directory " + quote(F) + "? "))
        return false;
      Strings Kids;
      if (std::error_code EC = listDirectory(P, Kids)) {
        fail(F, EC.message());
        return false;
      }
      bool All = true;
      for (const std::string &K : Kids)
        All &= remove(joinPath(F, K));
      if (!All)
        return false;
    }
    if (Ask &&
        !askUser(S, std::string("rm: remove ") +
                        (Dir ? "directory " : "file ") + quote(F) + "? "))
      return false;
    if (std::error_code EC = removeEntry(P)) {
      if (Force && EC == std::errc::no_such_file_or_directory)
        return true;
      fail(F, EC.message());
      return false;
    }
    if (Verbose)
      S.out("removed " + std::string(Dir ? "directory " : "") + quote(F) +
            "\n");
    return true;
  }
};
} // namespace

int doRm(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "rRfivdI\1",
               {{"recursive", 'r'},
                {"force", 'f'},
                {"verbose", 'v'},
                {"dir", 'd'},
                {"preserve-root", '\1'}}))
    return 1;
  bool Force = false, Ask = false, Once = false;
  for (const auto &F : O.Found)
    if (StringRef("fiI").contains(F.first)) {
      Force = F.first == 'f';
      Ask = F.first == 'i';
      Once = F.first == 'I';
    }
  if (O.Rest.empty())
    return Force ? 0 : S.fail("rm", "missing operand");
  bool Deep = O.has('r') || O.has('R');
  if (Once && (Deep || O.Rest.size() > 3) &&
      !askUser(S, "rm: remove " + std::to_string(O.Rest.size()) +
                      (O.Rest.size() == 1 ? " argument" : " arguments") +
                      (Deep ? " recursively? " : "? ")))
    return 0;
  Remover R{S, Deep, Force, Ask, O.has('v'), O.has('d')};
  for (const std::string &F : O.Rest) {
    std::string P = S.path(F);
    if (F.empty()) {
      if (!Force)
        R.fail(F, "No such file or directory");
    } else if (isProtected(S, F)) {
      R.RC = S.fail("rm", "refusing to remove " + quote(F));
    } else if (!fileExists(P)) {
      if (!Force)
        R.fail(F, "No such file or directory");
    } else if (F.back() == '/' && !isRealDirectory(P)) {
      // "link/" names what is in the directory, which nobody asked to remove.
      R.fail(F, "Not a directory");
    } else if (isRealDirectory(P) && !R.Recursive && !R.EmptyDirs) {
      R.fail(F, "Is a directory");
    } else {
      R.remove(F);
    }
  }
  return R.RC;
}

int doRmdir(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "pv\1",
               {{"ignore-fail-on-non-empty", '\1'},
                {"parents", 'p'},
                {"verbose", 'v'}}))
    return 1;
  if (!hasOperands(S, O))
    return 1;
  int RC = 0;
  for (std::string D : O.Rest) {
    while (true) {
      std::string P = S.path(D);
      if (O.has('v'))
        S.out("rmdir: removing directory, " + quote(D) + "\n");
      std::error_code EC =
          !fileExists(P)
              ? std::make_error_code(std::errc::no_such_file_or_directory)
          : !isRealDirectory(P)
              ? std::make_error_code(std::errc::not_a_directory)
              : removeEntry(P);
      if (EC) {
        Strings Kids;
        if (!O.has('\1') || listDirectory(P, Kids) || Kids.empty())
          RC = S.fail("rmdir",
                      "failed to remove " + quote(D) + ": " + EC.message());
        break;
      }
      D = sys::path::parent_path(StringRef(D).rtrim('/')).str();
      if (!O.has('p') || D.empty() || D == "/" || D == ".")
        break;
    }
  }
  return RC;
}

int doMkdir(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "pm:v",
               {{"parents", 'p'}, {"mode", 'm'}, {"verbose", 'v'}}))
    return 1;
  if (!hasOperands(S, O))
    return 1;
  unsigned Mode = 0;
  if (O.has('m') && !parseMode(O.value('m'), 0777, true, Mode, S.Umask))
    return S.fail("mkdir", "invalid mode " + quote(O.value('m')));
  int RC = 0;
  for (const std::string &D : O.Rest) {
    std::string P = S.path(D);
    bool Old = fs::is_directory(P);
    Strings New;
    if (O.has('v') && O.has('p'))
      for (StringRef U = D; !U.empty() && !fs::exists(S.path(U));
           U = sys::path::parent_path(U))
        New.push_back(U.str());
    if (std::error_code EC = makeDirectory(P, O.has('p'), S.Umask)) {
      RC = S.fail("mkdir",
                  "cannot create directory " + quote(D) + ": " + EC.message());
      continue;
    }
    if (O.has('m') && !Old)
      if (std::error_code EC =
              fs::setPermissions(P, static_cast<fs::perms>(Mode)))
        RC = S.fail("mkdir", "cannot change permissions of " + quote(D) + ": " +
                                 EC.message());
    if (O.has('v') && !Old && New.empty())
      New.push_back(D);
    for (const std::string &U : llvm::reverse(New))
      S.out("mkdir: created directory " + quote(U) + "\n");
  }
  return RC;
}

//===----------------------------------------------------------------------===//
// Copying
//===----------------------------------------------------------------------===//

namespace {
struct Copier {
  ShellState &S;
  StringRef Name;
  bool Recursive = false;
  bool KeepMode = false, KeepTimes = false, KeepOwner = false,
       KeepLinks = false; // hard links
  enum { No, Try, Must } KeepExtended = No;
  bool NoMode = false; // new files as if they came from nowhere
  bool Force = false, NoClobber = false, Update = false, Verbose = false,
       Ask = false;
  bool Replace = false; // a new file takes the place of the old one
  bool Lost = false;    // attributes could not be kept
  enum { Always, Operands, Never } Follow = Always;
  enum { Data, HardLinks, SymLinks } How = Data;
  int Mode = -1; // what install -m says

  // Where a file with more than one name went.
  std::map<fs::UniqueID, std::string> Links = {};
  // The directories above the one that is copied.
  std::vector<fs::UniqueID> Above = {};

  bool fail(const Twine &M) {
    S.fail(Name, M.str());
    return false;
  }
  bool copy(const std::string &From, const std::string &To, bool Operand);
  bool copyDirectory(const std::string &From, const std::string &To,
                     const fs::file_status &St);
  bool copyFile(const std::string &From, const std::string &To,
                const fs::file_status &St);
  /// What the permissions of a new file at P lack.
  unsigned mask(const std::string &P) const {
    return !KeepOwner && !NoMode && hasListForNew(P) ? 0 : S.Umask;
  }
  /// Gives P, which is or becomes To, what is to be kept of From; In is From if
  /// it is open.  Old is what To was if it stays, and keeps its permissions
  /// unless they are to be those of From.
  void attributes(const std::string &From, const FileRef &In,
                  const fs::file_status &St, const std::string &To,
                  const std::string &P, const fs::file_status *Old,
                  unsigned Default = 0);
  void report(StringRef From, StringRef To) {
    if (Verbose)
      S.out(quote(From) + " -> " + quote(To) + "\n");
  }
};
} // namespace

/// True if P is the directory Dir or something below it.
static bool isInside(const std::string &P, fs::UniqueID Dir) {
  std::string R;
  if (realPath(P, MissingParts::Any, R))
    return false;
  for (StringRef Q = R; !Q.empty(); Q = sys::path::parent_path(Q)) {
    fs::file_status St;
    if (!fs::status(Q, St) && St.getUniqueID() == Dir)
      return true;
  }
  return false;
}

void Copier::attributes(const std::string &From, const FileRef &In,
                        const fs::file_status &St, const std::string &To,
                        const std::string &P, const fs::file_status *Old,
                        unsigned Default) {
  // The program must not run as the one who copies it instead (POSIX).
  unsigned Kept = !KeepOwner || keepOwner(P, St) ? 07777 : 0777;
  std::string A = S.path(From);
  int FD = In ? In->fd() : -1;
  if (KeepExtended != No)
    if (std::error_code EC = keepExtended(A, FD, P); EC && KeepExtended == Must)
      Lost = !fail("setting attributes for " + quote(To) + ": " + EC.message());
#ifdef __linux__
  // The list was made for the files of another owner, or of this directory.
  if (Mode >= 0 || (!Old && NoMode) ||
      (Old && KeepOwner && KeepMode &&
       (Old->getUser() != St.getUser() || Old->getGroup() != St.getGroup())))
    ::removexattr(P.c_str(), AccessList);
#endif
  if (KeepTimes)
    if (std::error_code EC = setFileTimes(P, St.getLastAccessedTime(),
                                          St.getLastModificationTime()))
      Lost = !fail("preserving times for " + quote(To) + ": " + EC.message());
  std::error_code EC;
  if (Mode >= 0)
    EC = fs::setPermissions(P, static_cast<fs::perms>(Mode));
  else if (KeepMode)
    EC = keepMode(A, FD, P, St.permissions() & Kept);
  else if (!Old)
    EC = fs::setPermissions(P, static_cast<fs::perms>(Default));
  if (EC)
    Lost = !fail("setting permissions for " + quote(To) + ": " + EC.message());
}

/// Copies what is in a file.
static std::error_code transfer(const FileRef &In, const FileRef &Out) {
  std::vector<char> Buf(1 << 17);
  long N;
  while ((N = readFD(In->fd(), Buf.data(), Buf.size())) > 0) {
    std::error_code EC;
    if (!writeFD(Out->fd(), StringRef(Buf.data(), N), &EC))
      return EC;
  }
  return N < 0 ? takeReadError() : std::error_code();
}

/// A name for what is to take the place of P.
static std::string temporaryName(const std::string &P) {
  static std::atomic<unsigned> Number;
  std::string Dir = sys::path::parent_path(P).str();
  return joinPath(Dir, ".gmake-" +
                           std::to_string(sys::Process::getProcessId()) + "-" +
                           std::to_string(++Number));
}

/// True if both are one entry of a directory, by whatever way, and not two
/// names of a file.
static bool sameEntry(const std::string &P, const std::string &Q) {
  std::string X, Y;
  return !realPath(P, MissingParts::None, X) &&
         !realPath(Q, MissingParts::None, Y) && X == Y;
}

/// The same, where a link that is the last part stands for itself.
static bool sameName(const std::string &P, const std::string &Q) {
  return baseName(P) == baseName(Q) &&
         sameEntry(sys::path::parent_path(P).str(),
                   sys::path::parent_path(Q).str());
}

FileRef openTemporary(const std::string &P, std::string &Name, std::string *Err,
                      unsigned Umask) {
  // Whoever may write to the directory can guess the name: what is there
  // already, as a link to another place, is left alone.
  FileRef F;
  for (unsigned I = 0; !F && I < 1000; ++I) {
    Name = temporaryName(P);
    F = openFile(Name, OpenMode::New, Err, Umask);
    if (!F && !fileExists(Name))
      break;
  }
  if (F)
    sys::RemoveFileOnSignal(Name);
  return F;
}

bool Copier::copyFile(const std::string &From, const std::string &To,
                      const fs::file_status &St) {
  std::string B = S.path(To), Err;
  // The source first: without it the target must stay as it is.
  FileRef In = S.open(From, OpenMode::Read, &Err);
  if (!In)
    return fail("cannot open " + quote(From) + " for reading: " + Err);
  fs::file_status Old;
  // With Replace a link goes, and not what it leads to.
  bool Exists = !(Replace && isLink(B)) && !fs::status(B, Old);
  bool Plain = St.type() == fs::file_type::regular_file;
  unsigned New =
      (NoMode || !Plain ? 0666 : unsigned(St.permissions()) & 0777) & ~mask(B);
  auto Failed = [&](std::error_code EC) {
    return fail("error writing " + quote(To) + ": " + EC.message());
  };
  bool Device = Exists && Old.type() != fs::file_type::regular_file;
  // What keeps links apart must not write to the other names of the file, not
  // even through a symbolic link.
  bool Anew =
      Replace || (KeepLinks && Exists && !Device && Old.getLinkCount() > 1);
  if (Device || (Exists && !Anew)) {
    // The file that is there keeps its permissions.
    if (FileRef Out = S.open(To, OpenMode::Write, &Err)) {
      if (std::error_code EC = transfer(In, Out))
        return Failed(EC);
      Out.reset();
      if (!Device)
        attributes(From, In, St, To, B, &Old);
      return true;
    }
    if (!Force || Device)
      return fail("cannot create regular file " + quote(To) + ": " + Err);
  }
  if (!Exists && isLink(B) && !Replace)
    return fail("not writing through dangling symlink " + quote(To));
  // Another name, until all is there.
  std::string Tmp;
  FileRef Out = openTemporary(B, Tmp, &Err, 077);
  if (!Out)
    return fail("cannot create regular file " + quote(To) + ": " + Err);
  std::error_code EC = transfer(In, Out);
  Out.reset();
  if (EC) {
    removeEntry(Tmp);
    sys::DontRemoveFileOnSignal(Tmp);
    return Failed(EC);
  }
  attributes(From, In, St, To, Tmp, nullptr, New);
  In.reset(); // To may be another name of it, which Windows then keeps
  EC = replaceEntry(Tmp, B);
  return EC ? Failed(EC) : true;
}

bool Copier::copyDirectory(const std::string &From, const std::string &To,
                           const fs::file_status &St) {
  std::string A = S.path(From), B = S.path(To);
  if (!Recursive)
    return fail("-r not specified; omitting directory " + quote(From));
  if (is_contained(Above, St.getUniqueID()))
    return fail("cannot copy cyclic symbolic link " + quote(From));
  if (Above.empty() && isInside(B, St.getUniqueID()))
    return fail("cannot copy a directory, " + quote(From) + ", into itself, " +
                quote(To));
  bool Exists = fileExists(B, true);
  fs::file_status Old;
  // A link there is no directory, unless a "/" says that its target is meant.
  if (Exists &&
      ((isLink(B) && !StringRef(To).ends_with("/")) || !fs::is_directory(B)))
    return fail("cannot overwrite non-directory " + quote(To) +
                " with directory " + quote(From));
  if (!Exists) {
    // Until all is copied, only the owner can use it.
    if (std::error_code EC = makeDirectory(B, false, 077, true))
      return fail("cannot create directory " + quote(To) + ": " + EC.message());
    report(From, To);
  }
  Strings Kids;
  if (std::error_code EC = listDirectory(A, Kids))
    return fail("cannot access " + quote(From) + ": " + EC.message());
  bool Ok = true;
  Above.push_back(St.getUniqueID());
  for (const std::string &K : Kids)
    Ok &= copy(joinPath(From, K), joinPath(To, K), false);
  Above.pop_back();
  Exists = Exists && !fs::status(B, Old);
  attributes(From, nullptr, St, To, B, Exists ? &Old : nullptr,
             (NoMode ? 0777 : unsigned(St.permissions()) & 01777) & ~mask(B));
  return Ok;
}

bool Copier::copy(const std::string &From, const std::string &To,
                  bool Operand) {
  std::string A = S.path(From), B = S.path(To);
  // "link/" is the directory.
  bool Through =
      Follow == Always ||
      (Operand && (Follow == Operands || StringRef(From).ends_with("/")));
  bool Link = !Through && isLink(A);
  fs::file_status St;
  if (std::error_code EC = From == "/dev/stdin" && fdOf(S, 0)
                               ? fs::status(fdOf(S, 0)->fd(), St)
                               : fs::status(A, St, !Link))
    return fail("cannot stat " + quote(From) + ": " + EC.message());
  if (St.type() == fs::file_type::directory_file && !Link)
    return copyDirectory(From, To, St);

  // The link would count it from where it is, and lead somewhere else.
  StringRef Where = sys::path::parent_path(To);
  if (How == SymLinks && !isAbsolute(From) && !Where.empty() &&
      !fs::equivalent(S.path(Where), S.path(".")))
    return fail("cannot create link " + quote(To) +
                ": a relative source needs a target in this directory");

  // A hard link to what a link leads to.
  std::string Source = A;
  if (How == HardLinks && !Link && isLink(A))
    if (std::error_code EC = realPath(A, MissingParts::None, Source))
      return fail("cannot stat " + quote(From) + ": " + EC.message());

  fs::file_status Old;
  if (fileExists(B)) {
    if (isRealDirectory(B) || (fs::is_directory(B) && !Link && !Replace))
      return fail("cannot overwrite directory " + quote(To) +
                  " with non-directory " + quote(From));
    bool OldLink = isLink(B);
    bool Known = !fs::status(B, Old, !(Link && OldLink));
    if (NoClobber && !(How == Data && !Link && OldLink && !Known))
      return true;
    bool Same = Known && Old.getUniqueID() == St.getUniqueID();
    if (Same && How == HardLinks && (Link || !OldLink))
      return true; // that is what was asked for
    // A symbolic link that led to the file already can become another one.
    bool Other = How != Data && OldLink && (How == HardLinks || !isLink(A));
    if (Same && !Other && !(Replace && !Link && (OldLink || !sameEntry(A, B))))
      return fail(quote(From) + " and " + quote(To) + " are the same file");
    // A link must not replace the file it leads to.
    fs::file_status Behind;
    if (Link && !OldLink && Known && !fs::status(A, Behind) &&
        Behind.getUniqueID() == Old.getUniqueID())
      return fail(quote(From) + " and " + quote(To) + " are the same file");
    if (Update && Known &&
        Old.getLastModificationTime() >= St.getLastModificationTime())
      return true;
    if (Ask && !askUser(S, Name.str() + ": overwrite " + quote(To) + "? "))
      return true;
    if (Link || How != Data) {
      if (How != Data && !Force)
        return fail("cannot create link " + quote(To) + ": File exists");
      if (std::error_code EC = removeEntry(B))
        return fail("cannot remove " + quote(To) + ": " + EC.message());
    }
  }

  std::error_code EC;
  if (How == HardLinks) {
    EC = fs::create_hard_link(Source, B);
  } else if (How == SymLinks) {
    EC = makeSymbolicLink(isAbsolute(From) ? A : From, B);
    if (isLinkRefused(EC)) {
      if (!copyFile(From, To, St))
        return false;
      EC = std::error_code();
    }
  } else if (Link) {
    std::string L;
    EC = readLink(A, L);
    if (!EC)
      EC = makeSymbolicLink(L, B, St.type() == fs::file_type::directory_file);
    if (!EC && KeepOwner)
      keepOwner(B, St);
    if (!EC && KeepTimes)
      setFileTimes(B, St.getLastAccessedTime(), St.getLastModificationTime(),
                   false);
    if (isLinkRefused(EC)) {
      if (fs::status(A, St))
        return fail("cannot copy what " + quote(From) +
                    " leads to: " + NoLinkHere);
      if (!(St.type() == fs::file_type::directory_file
                ? copyDirectory(From, To, St)
                : copyFile(From, To, St)))
        return false;
      EC = std::error_code();
    }
  } else {
    if (!Through && St.type() != fs::file_type::regular_file)
      return fail("cannot copy special file " + quote(From));
    // The last name has no other left when mv has removed those.
    if (KeepLinks && (St.getLinkCount() > 1 || Links.count(St.getUniqueID()))) {
      std::string First = std::exchange(Links[St.getUniqueID()], B);
      if (St.getLinkCount() < 2)
        Links.erase(St.getUniqueID());
      if (!First.empty()) {
        if (fileExists(B))
          removeEntry(B);
        if (!fs::create_hard_link(First, B)) {
          report(From, To);
          return true;
        }
      }
    }
    if (!copyFile(From, To, St))
      return false;
  }
  if (EC)
    return fail("cannot create link " + quote(To) + ": " + EC.message());
  report(From, To);
  return true;
}

/// Splits operands into sources and the target, a directory if -t says so.
static bool targets(ShellState &S, Options &O, std::string &To, bool &IntoDir) {
  if (O.has('t')) {
    To = O.value('t').str();
    IntoDir = true;
    if (O.has('T')) {
      S.fail(O.Name, "cannot combine --target-directory and "
                     "--no-target-directory");
      return false;
    }
    if (O.Rest.empty()) {
      S.fail(O.Name, "missing file operand");
      return false;
    }
    if (!fs::is_directory(S.path(To))) {
      S.fail(O.Name, "target directory " + quote(To) + ": Not a directory");
      return false;
    }
    return true;
  }
  if (O.Rest.size() < 2) {
    S.fail(O.Name, O.Rest.empty() ? "missing file operand"
                                  : "missing destination file operand after " +
                                        quote(O.Rest[0]));
    return false;
  }
  To = O.Rest.back();
  O.Rest.pop_back();
  IntoDir = !O.has('T') && fs::is_directory(S.path(To));
  if (O.Rest.size() > 1 && !IntoDir) {
    S.fail(O.Name, O.has('T') ? "extra operand " + quote(To)
                              : "target " + quote(To) + ": Not a directory");
    return false;
  }
  if (!IntoDir && StringRef(To).ends_with("/") &&
      !fs::is_directory(S.path(O.Rest[0]))) {
    S.fail(O.Name,
           "cannot create regular file " + quote(To) + ": Not a directory");
    return false;
  }
  return true;
}

/// Sets what --preserve or --no-preserve lists.
static bool keepAttributes(Copier &C, StringRef List, bool On) {
  SmallVector<StringRef, 4> L;
  List.split(L, ',');
  for (StringRef X : L) {
    bool All = X == "all";
    if (!All && X != "mode" && X != "timestamps" && X != "ownership" &&
        X != "links" && X != "xattr") {
      C.fail("unsupported attribute '" + X + "'");
      return false;
    }
    if (All || X == "mode") {
      C.KeepMode = On;
      C.NoMode = !On;
    }
    if (All || X == "timestamps")
      C.KeepTimes = On;
    if (All || X == "ownership")
      C.KeepOwner = On;
    if (All || X == "links")
      C.KeepLinks = On;
    if (All || X == "xattr")
      C.KeepExtended = !On ? Copier::No : All ? Copier::Try : Copier::Must;
  }
  return true;
}

int doCp(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "rRpfadLHPvuniTt:ls\1:\2:\3\4\5\6:\7:",
               {{"recursive", 'r'},
                {"force", 'f'},
                {"archive", 'a'},
                {"verbose", 'v'},
                {"update", 'u'},
                {"no-clobber", 'n'},
                {"interactive", 'i'},
                {"dereference", 'L'},
                {"no-dereference", 'P'},
                {"no-target-directory", 'T'},
                {"target-directory", 't'},
                {"link", 'l'},
                {"symbolic-link", 's'},
                {"preserve", '\1'},
                {"no-preserve", '\2'},
                {"parents", '\3'},
                {"remove-destination", '\4'},
                {"strip-trailing-slashes", '\5'},
                {"reflink", '\6'},
                {"sparse", '\7'}}))
    return 1;
  Copier C{S, "cp"};
  C.Recursive = O.has('r') || O.has('R') || O.has('a');
  C.Follow = C.Recursive ? Copier::Never : Copier::Always;
  C.Replace = O.has('\4');
  C.Verbose = O.has('v');
  C.Update = O.has('u');
  C.How = O.has('l')   ? Copier::HardLinks
          : O.has('s') ? Copier::SymLinks
                       : Copier::Data;
  for (const auto &F : O.Found) {
    switch (F.first) {
    case 'a':
      C.KeepLinks = true;
      [[fallthrough]];
    case 'p':
      C.KeepMode = C.KeepTimes = C.KeepOwner = true;
      if (F.first == 'a') {
        C.Follow = Copier::Never;
        C.KeepExtended = Copier::Try;
      }
      break;
    case 'd':
      C.KeepLinks = true;
      [[fallthrough]];
    case 'P':
      C.Follow = Copier::Never;
      break;
    case 'L':
      C.Follow = Copier::Always;
      break;
    case 'H':
      C.Follow = Copier::Operands;
      break;
    case 'f':
      C.Force = true;
      break;
    case 'n':
    case 'i':
      C.NoClobber = F.first == 'n';
      C.Ask = F.first == 'i';
      break;
    case '\1':
    case '\2':
      if (!keepAttributes(C, F.second, F.first == '\1'))
        return 1;
      break;
    case '\6':
    case '\7':
      // They only save space.
      if (F.second != "auto" && F.second != "never")
        return S.fail("cp", "unsupported value '" + F.second + "'");
      break;
    }
  }
  std::string To;
  bool Into;
  if (!targets(S, O, To, Into))
    return 1;
  if (O.has('\3') && !Into)
    return S.fail("cp", "with --parents, the destination must be a directory");
  bool Ok = true;
  // For each target the source, and the directory that it was named in.
  std::map<std::string, std::pair<fs::UniqueID, fs::UniqueID>> Made;
  for (std::string A : O.Rest) {
    if (O.has('\5'))
      A = bare(A);
    std::string T = To;
    if (O.has('\3')) {
      T = joinPath(To, StringRef(cleanPath(A)).ltrim('/'));
      if (std::error_code EC =
              makeDirectory(S.path(sys::path::parent_path(T)), true, S.Umask)) {
        Ok = C.fail("cannot create directory for " + quote(T) + ": " +
                    EC.message());
        continue;
      }
    } else if (Into) {
      std::string B = baseName(A);
      // "dir/." is what dir holds.
      if (B != "." && B != ".." && !B.empty())
        T = joinPath(To, B);
      else if (!StringRef(To).ends_with("/"))
        T += '/';
      // Two sources of the same name: the second would hide the first, unless
      // it is that one again.
      fs::file_status St;
      if (!fs::status(S.path(A), St) &&
          St.type() != fs::file_type::directory_file) {
        // By another way, as through a link, it counts as another one.
        fs::file_status Dir;
        StringRef Parent = sys::path::parent_path(A);
        fs::status(S.path(Parent.empty() ? "." : Parent), Dir, false);
        std::pair Source(St.getUniqueID(), Dir.getUniqueID());
        auto [It, New] = Made.insert({T, Source});
        if (!New && It->second.first == Source.first &&
            C.How == Copier::HardLinks)
          continue;
        if (!New && It->second == Source) {
          S.err("cp: warning: " + quote(A) + " is named more than once\n");
          continue;
        }
        if (!New && !C.NoClobber) {
          Ok = C.fail("will not overwrite just-created " + quote(T) + " with " +
                      quote(A));
          continue;
        }
      }
    }
    Ok &= C.copy(A, T, true);
  }
  return !Ok || C.Lost;
}

int doMv(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "finuvTt:",
               {{"force", 'f'},
                {"interactive", 'i'},
                {"no-clobber", 'n'},
                {"update", 'u'},
                {"verbose", 'v'},
                {"no-target-directory", 'T'},
                {"target-directory", 't'}}))
    return 1;
  char Last = 0;
  for (const auto &F : O.Found)
    if (StringRef("fin").contains(F.first))
      Last = F.first;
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
  // For another file system; names of one file stay so across the operands.
  Copier C{S, "mv"};
  C.Recursive = C.KeepMode = C.KeepTimes = C.KeepOwner = C.KeepLinks = true;
  C.KeepExtended = Copier::Try;
  C.Follow = Copier::Never;
  int RC = 0;
  std::set<std::string> Made;
  for (const std::string &A : O.Rest) {
    std::string T = Into ? joinPath(To, baseName(A)) : To;
    std::string PA = S.path(A), PT = S.path(T);
    auto Fail = [&](const Twine &M) { RC = S.fail("mv", M.str()); };
    auto CannotMove = [&](const Twine &Why) {
      Fail("cannot move " + quote(A) + " to " + quote(T) + ": " + Why);
    };
    fs::file_status St, Old;
    if (fs::status(PA, St, !isLink(PA))) {
      Fail("cannot stat " + quote(A) + ": No such file or directory");
      continue;
    }
    std::string B = baseName(A);
    if (B == "." || B == "..") {
      CannotMove("Device or resource busy");
      continue;
    }
    bool Dir = isRealDirectory(PA), Exists = fileExists(PT);
    if (!Dir && StringRef(A).ends_with("/")) {
      CannotMove("Not a directory");
      continue;
    }
    if (Exists) {
      bool Same = !fs::status(PT, Old, !isLink(PT)) &&
                  Old.getUniqueID() == St.getUniqueID();
#ifdef _WIN32
      // Only the case of the name changes: go through another name.
      if (std::string X = cleanPath(PA), Y = cleanPath(PT);
          Same && X != Y && pathKey(X) == pathKey(Y)) {
        std::string Tmp = temporaryName(PT);
        std::error_code EC = moveEntry(PA, Tmp);
        if (!EC) {
          EC = moveEntry(Tmp, PT);
          if (EC)
            moveEntry(Tmp, PA);
        }
        if (EC)
          CannotMove(EC.message());
        continue;
      }
#endif
      // A link must not replace the file it leads to, unless that has another
      // name.
      fs::file_status Behind;
      Same = Same || (isLink(PA) && !fs::status(PA, Behind) &&
                      Behind.getUniqueID() == Old.getUniqueID() &&
                      (Old.getLinkCount() < 2 || sameEntry(PA, PT)));
      if (Same) {
        Fail(quote(A) + " and " + quote(T) + " are the same file");
        continue;
      }
      if (Into && !Made.insert(T).second) {
        Fail("will not overwrite just-created " + quote(T) + " with " +
             quote(A));
        continue;
      }
      if (Last == 'n')
        continue;
      bool OldDir = isRealDirectory(PT);
      if (Dir && !OldDir) {
        Fail("cannot overwrite non-directory " + quote(T) + " with directory " +
             quote(A));
        continue;
      }
      if (!Dir && OldDir) {
        Fail("cannot overwrite directory " + quote(T) + " with non-directory " +
             quote(A));
        continue;
      }
      if (O.has('u') &&
          Old.getLastModificationTime() >= St.getLastModificationTime())
        continue;
      if (Last == 'i' && !askUser(S, "mv: overwrite " + quote(T) + "? "))
        continue;
    } else if (Into) {
      Made.insert(T);
    }
    if (Dir && isInside(PT, St.getUniqueID())) {
      Fail("cannot move " + quote(A) + " to a subdirectory of itself, " +
           quote(T));
      continue;
    }
    std::error_code EC = moveEntry(PA, PT);
    if (EC == std::errc::cross_device_link) {
      // Only then copy, and never into a directory that has files.
      if (Exists)
        EC = removeEntry(PT);
      else
        EC = std::error_code();
      if (!EC) {
        if (!C.copy(A, T, true)) {
          RC = 1; // the source stays
          continue;
        }
        EC = removeTree(PA);
        if (EC) {
          Fail("cannot remove " + quote(A) + ": " + EC.message());
          continue;
        }
      }
    }
    if (EC)
      CannotMove(EC.message());
    else if (O.has('v'))
      S.out("renamed " + quote(A) + " -> " + quote(T) + "\n");
  }
  return RC;
}

std::string relativePath(StringRef To, StringRef Dir) {
  SmallVector<StringRef, 16> X, Y;
  Dir.split(X, '/', -1, false);
  To.split(Y, '/', -1, false);
  size_t N = 0;
  while (N < X.size() && N < Y.size() && X[N] == Y[N])
    ++N;
  std::string R;
  for (size_t I = N; I < X.size(); ++I)
    R += R.empty() ? ".." : "/..";
  for (size_t I = N; I < Y.size(); ++I)
    R += (R.empty() ? "" : "/") + Y[I].str();
  return R.empty() ? "." : R;
}

/// What a link at T must hold to lead to A.
static std::string relativeTo(ShellState &S, const std::string &A,
                              const std::string &T) {
  std::string From, To;
  std::string Dir = sys::path::parent_path(S.path(T)).str();
  if (realPath(Dir, MissingParts::Any, From) ||
      realPath(S.path(A), MissingParts::Any, To))
    return isAbsolute(A) ? S.path(A) : A;
#ifdef _WIN32
  // There is no way from one drive to another.
  if (StringRef(To).split('/').first != StringRef(From).split('/').first)
    return To;
#endif
  return relativePath(To, From);
}

bool copyForLink(ShellState &S, StringRef Name, const std::string &From,
                 const std::string &To) {
  Copier C{S, Name};
  C.Recursive = C.KeepMode = C.KeepTimes = true;
  return C.copy(From, To, true);
}

int doLn(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "sfnhivTrt:LP",
               {{"symbolic", 's'},
                {"force", 'f'},
                {"interactive", 'i'},
                {"verbose", 'v'},
                {"no-dereference", 'n'},
                {"relative", 'r'},
                {"logical", 'L'},
                {"physical", 'P'},
                {"target-directory", 't'},
                {"no-target-directory", 'T'}}))
    return 1;
  if (O.has('r') && !O.has('s'))
    return S.fail("ln", "cannot do --relative without --symbolic");
  if (O.Rest.size() == 1 && !O.has('t'))
    O.Rest.push_back(".");
  std::string To;
  bool Into;
  if (!O.has('t') && O.Rest.size() == 2 && (O.has('n') || O.has('h')) &&
      isLink(S.path(O.Rest[1]))) {
    To = O.Rest[1];
    O.Rest.pop_back();
    Into = false;
  } else if (!targets(S, O, To, Into)) {
    return 1;
  }
  int RC = 0;
  std::set<std::string> Made;
  // The names of one file.  A hard link is made to a symbolic link itself.
  auto SameFile = [&](const std::string &P, const std::string &Q) {
    fs::file_status X, Y;
    return !fs::status(P, X, O.has('L')) && !fs::status(Q, Y, false) &&
           X.getUniqueID() == Y.getUniqueID();
  };
  for (const std::string &A : O.Rest) {
    std::string T = Into ? joinPath(To, baseName(A)) : To;
    std::string PT = S.path(T);
    auto Fail = [&](const Twine &M) { RC = S.fail("ln", M.str()); };
    if (std::string B = baseName(A);
        Into && (B.empty() || B == "." || B == "..")) {
      Fail(To + "/" + B + ": cannot overwrite directory");
      continue;
    }
    if (Into && !Made.insert(T).second && !O.has('s')) {
      Fail("will not overwrite just-created " + quote(T) + " with " + quote(A));
      continue;
    }
    std::string Old = O.has('s') && !isAbsolute(A) && !O.has('r')
                          ? S.path(joinPath(sys::path::parent_path(T), A))
                          : S.path(A);
    if (!O.has('s') && !fileExists(Old, O.has('L'))) {
      Fail("failed to access " + quote(A) + ": No such file or directory");
      continue;
    }
    if (!O.has('s') &&
        (O.has('L') ? fs::is_directory(Old) : isRealDirectory(Old))) {
      Fail(A + ": hard link not allowed for directory");
      continue;
    }
    // The new one gets its own name first, so that the old one goes only when
    // there is something to take its place.
    std::string New = PT;
    if (fileExists(PT)) {
      // A symbolic link in place of what it leads to would lead to itself.  Its
      // source counts from where it is, but may be meant from here.
      bool Itself = isLink(PT) ? !O.has('s') && !O.has('L') && sameName(Old, PT)
                               : sameEntry(Old, PT) || sameEntry(S.path(A), PT);
      if (Itself || (!O.has('s') && SameFile(Old, PT))) {
        // Two names of one file are what was asked for.
        if (Itself || !O.has('f'))
          Fail(quote(A) + " and " + quote(T) + " are the same file");
        continue;
      }
      if (isRealDirectory(PT)) {
        Fail(T + ": cannot overwrite directory");
        continue;
      }
      bool Yes = O.has('f');
      if (!Yes && O.has('i')) {
        if (!askUser(S, "ln: replace " + quote(T) + "? "))
          continue;
        Yes = true;
      }
      if (!Yes) {
        Fail(StringRef("failed to create ") +
             (O.has('s') ? "symbolic" : "hard") + " link " + quote(T) +
             ": File exists");
        continue;
      }
      New = temporaryName(PT);
      sys::RemoveFileOnSignal(New);
    }
    std::error_code EC;
    if (O.has('s')) {
      EC = makeSymbolicLink(O.has('r')      ? relativeTo(S, A, T)
                            : isAbsolute(A) ? S.path(A)
                                            : A,
                            New);
      // A copy instead, as MSYS2 makes it.
      if (isLinkRefused(EC)) {
        if (!fileExists(Old, true)) {
          Fail("failed to create symbolic link " + quote(T) + " to " +
               quote(A) + ": " + NoLinkHere);
          continue;
        }
        if (!copyForLink(S, "ln", Old, New)) {
          if (New != PT)
            removeTree(New);
          RC = 1;
          continue;
        }
        EC = std::error_code();
      }
    } else {
      std::string From = Old;
      if (O.has('L'))
        if (std::string R; !realPath(Old, MissingParts::None, R))
          From = R;
      EC = fs::create_hard_link(From, New);
    }
    if (!EC && New != PT) {
      // Windows lets no directory replace anything.
      if (fs::is_directory(New) || fs::is_directory(PT))
        EC = removeEntry(PT);
      if (EC)
        removeTree(New);
      else
        EC = replaceEntry(New, PT);
    }
    if (EC)
      Fail(StringRef("failed to create ") + (O.has('s') ? "symbolic" : "hard") +
           " link " + quote(T) + ": " + EC.message());
    else if (O.has('v'))
      S.out(quote(T) + (O.has('s') ? " -> " : " => ") + quote(A) + "\n");
  }
  return RC;
}

//===----------------------------------------------------------------------===//
// install
//===----------------------------------------------------------------------===//

/// Gives P to the owner and the group that -o and -g name.
static bool setOwner(ShellState &S, const Options &O, const std::string &P) {
#ifndef _WIN32
  uid_t U = -1;
  gid_t G = -1;
  if (O.has('o')) {
    std::string N = O.value('o').str();
    if (const passwd *E = ::getpwnam(N.c_str()))
      U = E->pw_uid;
    else if (StringRef(N).getAsInteger(10, U)) {
      S.fail(O.Name, "invalid user '" + N + "'");
      return false;
    }
  }
  if (O.has('g')) {
    std::string N = O.value('g').str();
    if (const group *E = ::getgrnam(N.c_str()))
      G = E->gr_gid;
    else if (StringRef(N).getAsInteger(10, G)) {
      S.fail(O.Name, "invalid group '" + N + "'");
      return false;
    }
  }
  if ((O.has('o') || O.has('g')) && ::chown(P.c_str(), U, G)) {
    S.fail(O.Name,
           "cannot change ownership of " + quote(P) + ": " +
               std::error_code(errno, std::generic_category()).message());
    return false;
  }
#endif
  // Windows has no owners of this kind.
  return true;
}

static bool sameContents(const std::string &A, const std::string &B) {
  auto X = MemoryBuffer::getFile(A, false, false),
       Y = MemoryBuffer::getFile(B, false, false);
  return X && Y && (*X)->getBuffer() == (*Y)->getBuffer();
}

int doInstall(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "cdDpsvCTm:o:g:t:\1:",
               {{"directory", 'd'},
                {"mode", 'm'},
                {"owner", 'o'},
                {"group", 'g'},
                {"strip", 's'},
                {"strip-program", '\1'},
                {"compare", 'C'},
                {"verbose", 'v'},
                {"preserve-timestamps", 'p'},
                {"target-directory", 't'},
                {"no-target-directory", 'T'}}))
    return 1;
  unsigned Mode = 0755;
  if (O.has('m') && !parseMode(O.value('m'), 0, O.has('d'), Mode, 0))
    return S.fail("install", "invalid mode " + quote(O.value('m')));
  int RC = 0;
  if (O.has('d')) {
    if (!hasOperands(S, O))
      return 1;
    for (const std::string &D : O.Rest) {
      std::string P = S.path(D);
      bool Old = fs::is_directory(P);
      // Everyone can reach what is installed, whatever the umask.
      std::error_code EC = makeDirectory(P, true, 022, true);
      if (!EC && !setOwner(S, O, P)) {
        RC = 1;
        continue;
      }
      if (!EC)
        EC = fs::setPermissions(P, static_cast<fs::perms>(Mode));
      if (EC)
        RC = S.fail("install", "cannot create directory " + quote(D) + ": " +
                                   EC.message());
      else if (O.has('v') && !Old)
        S.out("install: creating directory " + quote(D) + "\n");
    }
    return RC;
  }
  if (O.has('D') && !O.Rest.empty()) {
    std::string T = O.has('t') ? O.value('t').str()
                               : sys::path::parent_path(O.Rest.back()).str();
    if (!T.empty())
      if (std::error_code EC = makeDirectory(S.path(T), true, 022, true))
        return S.fail("install", "cannot create directory " + quote(T) + ": " +
                                     EC.message());
  }
  std::string To;
  bool Into;
  if (!targets(S, O, To, Into))
    return 1;
  std::set<std::string> Made;
  for (const std::string &A : O.Rest) {
    std::string T = Into ? joinPath(To, baseName(A)) : To;
    std::string From = A;
#ifdef _WIN32
    // "tool" stands for "tool.exe", as it does for MSYS2's install.
    if (!fileExists(S.path(A), true) && fileExists(S.path(A) + ".exe", true)) {
      From += ".exe";
      if (!StringRef(T).ends_with(".exe"))
        T += ".exe";
    }
#endif
    std::string PA = S.path(From), PT = S.path(T);
    if (fs::is_directory(PA)) {
      RC = S.fail("install", "omitting directory " + quote(A));
      continue;
    }
    if (Into && !Made.insert(T).second) {
      RC = S.fail("install", "will not overwrite just-created " + quote(T) +
                                 " with " + quote(A));
      continue;
    }
    fs::file_status Old;
    if (O.has('C') && !O.has('s') && !isLink(PT) && !fs::status(PT, Old) &&
        (unsigned(Old.permissions()) & 07777) == Mode && sameContents(PA, PT))
      continue;
    Copier C{S, "install"};
    C.KeepTimes = O.has('p');
    C.Replace = C.Force = true;
    C.Verbose = O.has('v');
    // A new owner takes setuid away, and a wrong one must not get it.
    bool Late = O.has('s') || O.has('o') || O.has('g');
    C.Mode = Late ? 0600 : Mode;
    if (!C.copy(From, T, true)) {
      RC = 1;
      continue;
    }
    if (O.has('s')) {
      const std::string *Env = S.get("STRIPPROG");
      std::string Strip = O.has('\1') ? O.value('\1').str()
                          : Env       ? *Env
                                      : "strip";
      ShellState Sub = S;
      if (int R = Sub.runCommand({Strip, T})) {
        removeEntry(PT);
        RC = S.fail("install", "strip failed for " + quote(T), R);
        continue;
      }
      fs::file_status St;
      if (O.has('p') && !fs::status(PA, St))
        setFileTimes(PT, St.getLastAccessedTime(),
                     St.getLastModificationTime());
    }
    if (!setOwner(S, O, PT)) {
      RC = 1;
      continue;
    }
    if (Late)
      if (std::error_code EC =
              fs::setPermissions(PT, static_cast<fs::perms>(Mode)))
        RC = S.fail("install", "cannot change permissions of " + quote(T) +
                                   ": " + EC.message());
  }
  return RC;
}

//===----------------------------------------------------------------------===//
// touch, chmod, chown
//===----------------------------------------------------------------------===//

/// [[CC]YY]MMDDhhmm[.SS]
static bool parseStamp(ShellState &S, StringRef V, sys::TimePoint<> &T) {
  auto [D, Sec] = V.split('.');
  if (V.count('.') > 1 || (V.contains('.') && Sec.size() != 2) ||
      !all_of(D, isDigit) || !all_of(Sec, isDigit) ||
      (D.size() != 8 && D.size() != 10 && D.size() != 12))
    return false;
  const std::string *Zone = S.get("TZ");
  ZonedTime Now;
  if (!zonedTime(std::chrono::time_point_cast<std::chrono::nanoseconds>(
                     std::chrono::system_clock::now()),
                 Zone, false, Now))
    return false;
  StringRef Rest = D;
  auto Two = [&] {
    int X = 0;
    Rest.take_front(2).getAsInteger(10, X);
    Rest = Rest.drop_front(2);
    return X;
  };
  std::tm TM = {};
  TM.tm_year = Now.TM.tm_year;
  if (Rest.size() == 12) {
    int C = Two();
    TM.tm_year = C * 100 + Two() - 1900;
  } else if (Rest.size() == 10) {
    int Y = Two();
    TM.tm_year = Y < 69 ? Y + 100 : Y;
  }
  TM.tm_mon = Two() - 1;
  TM.tm_mday = Two();
  TM.tm_hour = Two();
  TM.tm_min = Two();
  Sec.getAsInteger(10, TM.tm_sec);
  if (TM.tm_mon < 0 || TM.tm_mon > 11 || TM.tm_mday < 1 || TM.tm_mday > 31 ||
      TM.tm_hour > 23 || TM.tm_min > 59 || TM.tm_sec > 60)
    return false;
  TM.tm_isdst = -1;
  std::time_t R;
  if (!timeOf(TM, Zone, R))
    return false;
  // The 31st of a short month.
  if (!zonedTime(sys::toTimePoint(R), Zone, false, Now) ||
      Now.TM.tm_mday != TM.tm_mday)
    return false;
  T = sys::toTimePoint(R);
  return true;
}

int doTouch(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "acmfhr:t:d:",
               {{"no-create", 'c'},
                {"reference", 'r'},
                {"no-dereference", 'h'},
                {"date", 'd'}}))
    return 1;
  if (O.Rest.empty())
    return S.fail("touch", "missing file operand");
  if (int(O.has('t')) + O.has('r') + O.has('d') > 1)
    return S.fail("touch", "cannot specify times from more than one source");
  FileTime A, M;
  if (O.has('r')) {
    fs::file_status St;
    if (std::error_code EC = fs::status(S.path(O.value('r')), St, !O.has('h')))
      return S.fail("touch", "failed to get attributes of " +
                                 quote(O.value('r')) + ": " + EC.message());
    A = St.getLastAccessedTime();
    M = St.getLastModificationTime();
  }
  sys::TimePoint<> T;
  if (O.has('t')) {
    if (!parseStamp(S, O.value('t'), T))
      return S.fail("touch", "invalid date format " + quote(O.value('t')));
    A = M = T;
  }
  if (O.has('d')) {
    std::string Err;
    if (!parseDate(O.value('d'), S.get("TZ"), T, &Err))
      return S.fail("touch", Err);
    A = M = T;
  }
  if (O.has('a') && !O.has('m'))
    M = FileTime::Keep;
  if (O.has('m') && !O.has('a'))
    A = FileTime::Keep;
  int RC = 0;
  for (const std::string &F : O.Rest) {
    std::string P = S.path(F);
    auto Fail = [&](const Twine &Why) {
      RC = S.fail("touch", "cannot touch " + quote(F) + ": " + Why.str());
    };
    if (F.empty()) {
      Fail("No such file or directory");
      continue;
    }
    if (!fileExists(P, !O.has('h'))) {
      if (O.has('c'))
        continue;
      if (O.has('h')) {
        Fail("No such file or directory");
        continue;
      }
      std::string Err;
      if (!openFile(P, OpenMode::Append, &Err, S.Umask)) {
        Fail(Err);
        continue;
      }
    }
    if (std::error_code EC = setFileTimes(P, A, M, !O.has('h')))
      Fail(EC.message());
  }
  return RC;
}

bool parseMode(StringRef M, unsigned Old, bool Dir, unsigned &Mode,
               unsigned Umask) {
  if (!M.empty() && M.find_first_not_of("01234567") == StringRef::npos) {
    if (M.getAsInteger(8, Mode) || Mode > 07777)
      return false;
    // The set-ID bits of a directory go only when they are named.
    if (Dir && M.size() < 5)
      Mode |= Old & 06000;
    return true;
  }
  Mode = Old & 07777;
  SmallVector<StringRef, 4> Clauses;
  M.split(Clauses, ',');
  for (StringRef C : Clauses) {
    unsigned Who = 0;
    while (!C.empty() && StringRef("ugoa").contains(C[0])) {
      Who |= C[0] == 'u'   ? 04700
             : C[0] == 'g' ? 02070
             : C[0] == 'o' ? 01007
                           : 07777;
      C = C.drop_front();
    }
    unsigned Mask = Who ? Who : 07777 & ~Umask;
    if (C.empty())
      return false;
    while (!C.empty()) {
      char Op = C[0];
      if (Op != '+' && Op != '-' && Op != '=')
        return false;
      C = C.drop_front();
      unsigned Bits = 0;
      if (!C.empty() && StringRef("ugo").contains(C[0])) {
        // The permissions of another class.
        unsigned B = Mode >> (C[0] == 'u' ? 6 : C[0] == 'g' ? 3 : 0) & 7;
        Bits = B * 0111;
        C = C.drop_front();
      } else if (!C.empty() && isDigit(C[0])) {
        return false;
      }
      while (!C.empty() && StringRef("rwxXst").contains(C[0])) {
        Bits |= C[0] == 'r'                             ? 0444
                : C[0] == 'w'                           ? 0222
                : C[0] == 'x'                           ? 0111
                : C[0] == 's'                           ? 06000
                : C[0] == 't'                           ? 01000
                : C[0] == 'X' && (Dir || (Mode & 0111)) ? 0111
                                                        : 0;
        C = C.drop_front();
      }
      Bits &= Mask;
      if (Op == '+') {
        Mode |= Bits;
      } else if (Op == '-') {
        Mode &= ~Bits;
      } else {
        unsigned Clear = Who ? Who : 07777;
        // "=" leaves the set-ID bits of a directory alone.
        if (Dir)
          Clear &= ~06000u;
        Mode = (Mode & ~Clear) | Bits;
      }
    }
  }
  return true;
}

int doChmod(ShellState &S, const Strings &Args) {
  bool Rec = false, Quiet = false, Verbose = false, Changes = false;
  std::string M;
  bool Have = false, Done = false;
  Strings Files;
  for (size_t I = 1; I < Args.size(); ++I) {
    StringRef A = Args[I];
    if (Done || A.size() < 2 || A[0] != '-') {
      if (!Have) {
        M = A.str();
        Have = true;
      } else {
        Files.push_back(A.str());
      }
      continue;
    }
    if (A == "--") {
      Done = true;
    } else if (A == "-R" || A == "--recursive") {
      Rec = true;
    } else if (A == "-f" || A == "--silent" || A == "--quiet") {
      Quiet = true;
    } else if (A == "-v" || A == "--verbose") {
      Verbose = true;
    } else if (A == "-c" || A == "--changes") {
      Changes = true;
    } else if (A.consume_front("--reference=")) {
      fs::file_status St;
      if (std::error_code EC = fs::status(S.path(A), St))
        return S.fail("chmod", "failed to get attributes of " + quote(A) +
                                   ": " + EC.message());
      M.clear();
      for (unsigned V = St.permissions() & 07777, K = 0; K < 5; ++K, V >>= 3)
        M.insert(M.begin(), char('0' + (V & 7)));
      Have = true;
    } else if (!Have &&
               A.find_first_not_of("rwxXstugoa,=+-") == StringRef::npos) {
      M = A.str(); // a mode such as -w
      Have = true;
    } else if (A.size() > 2 && A[1] != '-' &&
               A.find_first_not_of("Rfvc", 1) == StringRef::npos) {
      Rec |= A.contains('R');
      Quiet |= A.contains('f');
      Verbose |= A.contains('v');
      Changes |= A.contains('c');
    } else {
      return S.fail("chmod", "unsupported option " + quote(A));
    }
  }
  if (Files.empty())
    return S.fail("chmod", "missing operand");
  unsigned Mode;
  if (!parseMode(M, 0, false, Mode, 0))
    return S.fail("chmod", "invalid mode: " + quote(M));
  int RC = 0;
  std::function<void(const std::string &, bool)> Do = [&](const std::string &F,
                                                          bool Operand) {
    std::string P = S.path(F);
    // A link that -R meets may lead out of the directory.
    if (!Operand && isLink(P))
      return;
    fs::file_status St;
    if (std::error_code EC = fs::status(P, St)) {
      RC = 1;
      if (!Quiet)
        S.fail("chmod", "cannot access " + quote(F) + ": " + EC.message());
      return;
    }
    bool Dir = St.type() == fs::file_type::directory_file;
    unsigned Old = St.permissions() & 07777;
    parseMode(M, Old, Dir, Mode, S.Umask);
    if (std::error_code EC =
            fs::setPermissions(P, static_cast<fs::perms>(Mode))) {
      RC = 1;
      if (!Quiet)
        S.fail("chmod",
               "changing permissions of " + quote(F) + ": " + EC.message());
    } else if (Verbose || (Changes && Mode != Old)) {
      std::string T;
      raw_string_ostream OS(T);
      OS << "mode of " << quote(F)
         << (Mode == Old ? " retained as " : " changed from ")
         << format("%04o", Old);
      if (Mode != Old)
        OS << " to " << format("%04o", Mode);
      S.out(T + "\n");
    }
    if (!Rec || !Dir)
      return;
    Strings Kids;
    if (std::error_code EC = listDirectory(P, Kids)) {
      RC = 1;
      if (!Quiet)
        S.fail("chmod",
               "cannot read directory " + quote(F) + ": " + EC.message());
    }
    for (const std::string &K : Kids)
      Do(joinPath(F, K), false);
  };
  for (const std::string &F : Files)
    Do(F, true);
  return RC;
}

int doChown(ShellState &S, const Strings &Args) {
#ifdef _WIN32
  return 0; // no POSIX owners
#else
  const std::string *Path = S.get("PATH");
  std::string P = findProgram(Args[0], Path ? *Path : "", S.Cwd);
  if (P.empty())
    return S.fail(Args[0], "not found", 127);
  FileRef FDs[3] = {fdOf(S, 0), fdOf(S, 1), fdOf(S, 2)};
  std::string Err;
  return runProcess(P, Args, S.envStrings(), S.Cwd, FDs, &Err, S.Umask, &S.FDs);
#endif
}

} // namespace gmake
