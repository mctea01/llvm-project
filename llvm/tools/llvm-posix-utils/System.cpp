//===- System.cpp - Descriptors, processes and paths ----------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Shell.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/ConvertUTF.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Program.h"
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <utility>

#ifdef _WIN32
#include "llvm/Support/Windows/WindowsSupport.h"
#include "llvm/Support/WindowsError.h"
#include <io.h>
#include <process.h>
#else
#include <csignal>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/xattr.h>
#endif
extern char **environ;
#endif

using namespace llvm;

namespace gmake {

std::string SelfArgv0;

static thread_local std::error_code ReadError;

std::error_code lastReadError() { return ReadError; }
std::error_code takeReadError() { return std::exchange(ReadError, {}); }

#ifdef _WIN32

static std::wstring wide(StringRef S) {
  SmallVector<wchar_t, 260> W;
  if (sys::windows::UTF8ToUTF16(S, W))
    return std::wstring();
  return std::wstring(W.begin(), W.end());
}

/// Paths of files the tool opens itself; "\\?\" lifts the MAX_PATH limit.
static std::wstring widePath(StringRef P) {
  SmallVector<wchar_t, 260> W;
  if (sys::windows::widenPath(P, W))
    return wide(P);
  return std::wstring(W.begin(), W.end());
}

File::~File() {
  if (Owned)
    ::_close(FD);
}

FileRef openFile(const std::string &Path, OpenMode M, std::string *Err,
                 unsigned Umask) {
  DWORD Access = GENERIC_READ, Create = OPEN_EXISTING;
  int Flags = _O_BINARY | _O_NOINHERIT;
  switch (M) {
  case OpenMode::Read:
    Flags |= _O_RDONLY;
    break;
  case OpenMode::Write:
    Access = GENERIC_WRITE;
    Create = CREATE_ALWAYS;
    break;
  case OpenMode::New:
    Access = GENERIC_WRITE;
    Create = CREATE_NEW;
    break;
  case OpenMode::Append:
    Access = FILE_APPEND_DATA | SYNCHRONIZE;
    Create = OPEN_ALWAYS;
    Flags |= _O_APPEND;
    break;
  case OpenMode::ReadWrite:
    Access = GENERIC_READ | GENERIC_WRITE;
    Create = OPEN_ALWAYS;
    break;
  }
  std::wstring W =
      Path == "/dev/null" || Path == "//./NUL" ? L"NUL" : widePath(Path);
  HANDLE H = ::CreateFileW(
      W.c_str(), Access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
      nullptr, Create, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (H == INVALID_HANDLE_VALUE) {
    if (Err)
      *Err = mapWindowsError(::GetLastError()).message();
    return nullptr;
  }
  int FD = ::_open_osfhandle(reinterpret_cast<intptr_t>(H), Flags);
  if (FD < 0) {
    ::CloseHandle(H);
    if (Err)
      *Err = "too many open files";
    return nullptr;
  }
  return std::make_shared<File>(FD);
}

bool makePipe(FileRef &Read, FileRef &Write) {
  int P[2];
  if (::_pipe(P, 65536, _O_BINARY | _O_NOINHERIT) != 0)
    return false;
  Read = std::make_shared<File>(P[0]);
  Write = std::make_shared<File>(P[1]);
  return true;
}

long readFD(int FD, char *Buf, size_t N) {
  HANDLE H = reinterpret_cast<HANDLE>(::_get_osfhandle(FD));
  DWORD Got = 0;
  if (::ReadFile(H, Buf, static_cast<DWORD>(std::min<size_t>(N, 1 << 20)), &Got,
                 nullptr))
    return Got;
  DWORD E = ::GetLastError();
  if (E == ERROR_BROKEN_PIPE)
    return 0;
  ReadError = mapWindowsError(E);
  return -1;
}

/// A console shows bytes in its own code page; the text is UTF-8.
static bool writeConsole(HANDLE H, StringRef S) {
  // The start of a character whose rest comes with the next call.
  static std::mutex Mu;
  static std::string Rest;
  std::lock_guard<std::mutex> L(Mu);
  std::string T = Rest + S.str();
  Rest.clear();
  size_t Cut = T.size();
  for (size_t Back = 1; Back < 4 && Back <= T.size(); ++Back) {
    unsigned char C = T[T.size() - Back];
    if (C >= 0xC0) {
      if (getNumBytesForUTF8(C) > Back)
        Cut = T.size() - Back;
      break;
    }
    if (C < 0x80)
      break;
  }
  Rest = T.substr(Cut);
  T.resize(Cut);
  std::wstring W = wide(T);
  if (W.empty() && !T.empty()) {
    DWORD Put;
    return ::WriteFile(H, T.data(), T.size(), &Put, nullptr);
  }
  for (size_t I = 0; I < W.size();) {
    DWORD Put = 0;
    if (!::WriteConsoleW(H, W.data() + I, std::min<size_t>(W.size() - I, 8192),
                         &Put, nullptr) ||
        !Put)
      return false;
    I += Put;
  }
  return true;
}

bool unreadFD(int FD, size_t N) {
  HANDLE H = reinterpret_cast<HANDLE>(::_get_osfhandle(FD));
  LARGE_INTEGER By;
  By.QuadPart = -static_cast<LONGLONG>(N);
  return ::GetFileType(H) == FILE_TYPE_DISK &&
         ::SetFilePointerEx(H, By, nullptr, FILE_CURRENT);
}

bool writeFD(int FD, StringRef S, std::error_code *EC) {
  HANDLE H = reinterpret_cast<HANDLE>(::_get_osfhandle(FD));
  if (H == INVALID_HANDLE_VALUE || H == reinterpret_cast<HANDLE>(-2)) {
    if (EC)
      *EC = std::make_error_code(std::errc::bad_file_descriptor);
    return false;
  }
  DWORD Mode;
  if (::GetFileType(H) == FILE_TYPE_CHAR && ::GetConsoleMode(H, &Mode))
    return writeConsole(H, S);
  while (!S.empty()) {
    DWORD Put = 0;
    if (!::WriteFile(H, S.data(),
                     static_cast<DWORD>(std::min<size_t>(S.size(), 1 << 20)),
                     &Put, nullptr)) {
      DWORD E = ::GetLastError();
      if (EC)
        *EC = E == ERROR_NO_DATA || E == ERROR_BROKEN_PIPE
                  ? std::make_error_code(std::errc::broken_pipe)
                  : mapWindowsError(E);
      return false;
    }
    S = S.drop_front(Put);
  }
  return true;
}

FileRef stdFile(int N) {
  static const FileRef Std[3] = {std::make_shared<File>(0, false),
                                 std::make_shared<File>(1, false),
                                 std::make_shared<File>(2, false)};
  return Std[N];
}

#else // !_WIN32

File::~File() {
  if (Owned)
    ::close(FD);
}

FileRef openFile(const std::string &Path, OpenMode M, std::string *Err,
                 unsigned Umask) {
  int Flags = O_CLOEXEC;
  switch (M) {
  case OpenMode::Read:
    Flags |= O_RDONLY;
    break;
  case OpenMode::Write:
    Flags |= O_WRONLY | O_CREAT | O_TRUNC;
    break;
  case OpenMode::New:
    Flags |= O_WRONLY | O_CREAT | O_EXCL;
    break;
  case OpenMode::Append:
    Flags |= O_WRONLY | O_CREAT | O_APPEND;
    break;
  case OpenMode::ReadWrite:
    Flags |= O_RDWR | O_CREAT;
    break;
  }
  // With a list the kernel does not apply a umask.
  bool List = (Flags & O_CREAT) && M != OpenMode::New && hasListForNew(Path);
  if (List)
    Umask = 0;
  int FD = -1;
  // The kernel applies the umask of the process.  Where that takes more than
  // Umask does, the file gets the rest once it is known to be new.
  if ((Flags & O_CREAT) && !List && (currentUmask() & ~Umask)) {
    FD = ::open(Path.c_str(), Flags | O_EXCL, 0666 & ~Umask);
    if (FD >= 0)
      ::fchmod(FD, 0666 & ~Umask);
  }
  if (FD < 0)
    FD = ::open(Path.c_str(), Flags, 0666 & ~Umask);
  if (FD < 0) {
    if (Err)
      *Err = std::strerror(errno);
    return nullptr;
  }
  return std::make_shared<File>(FD);
}

bool makePipe(FileRef &Read, FileRef &Write) {
  int P[2];
#ifdef __APPLE__
  if (::pipe(P) != 0)
    return false;
  ::fcntl(P[0], F_SETFD, FD_CLOEXEC);
  ::fcntl(P[1], F_SETFD, FD_CLOEXEC);
#else
  if (::pipe2(P, O_CLOEXEC) != 0)
    return false;
#endif
  Read = std::make_shared<File>(P[0]);
  Write = std::make_shared<File>(P[1]);
  return true;
}

long readFD(int FD, char *Buf, size_t N) {
  ssize_t R;
  do
    R = ::read(FD, Buf, N);
  while (R < 0 && errno == EINTR);
  if (R < 0)
    ReadError = std::error_code(errno, std::generic_category());
  return R;
}

bool unreadFD(int FD, size_t N) {
  return ::lseek(FD, -static_cast<off_t>(N), SEEK_CUR) >= 0;
}

bool writeFD(int FD, StringRef S, std::error_code *EC) {
  while (!S.empty()) {
    ssize_t R = ::write(FD, S.data(), S.size());
    if (R < 0) {
      if (errno == EINTR)
        continue;
      if (EC)
        *EC = std::error_code(errno, std::generic_category());
      return false;
    }
    S = S.drop_front(R);
  }
  return true;
}

/// Which of the first three descriptors this process started without.
static unsigned Missing;
static std::vector<int> Inherited;

void noteDescriptors() {
  for (int I = 0; I < 3; ++I)
    if (::fcntl(I, F_GETFD) < 0 && errno == EBADF) {
      Missing |= 1u << I;
      // The next file that is opened must not take its place.
      (void)::open("/dev/null", O_RDWR | O_CLOEXEC);
    }
  for (int I = 3; I < 256; ++I)
    if (int Flags = ::fcntl(I, F_GETFD); Flags >= 0 && !(Flags & FD_CLOEXEC))
      Inherited.push_back(I);
}

ArrayRef<int> inheritedDescriptors() { return Inherited; }

FileRef stdFile(int N) {
  static const FileRef Std[3] = {std::make_shared<File>(0, false),
                                 std::make_shared<File>(1, false),
                                 std::make_shared<File>(2, false)};
  return Missing >> N & 1 ? nullptr : Std[N];
}

#endif

//===----------------------------------------------------------------------===//
// Text
//===----------------------------------------------------------------------===//

unsigned nextChar(StringRef S, size_t &I) {
  const UTF8 *B = reinterpret_cast<const UTF8 *>(S.data()) + I;
  const UTF8 *E = reinterpret_cast<const UTF8 *>(S.data()) + S.size();
  if (*B < 0x80 || !isLegalUTF8Sequence(B, E)) {
    ++I;
    return *B < 0x80 ? *B : 0x110000u + *B;
  }
  UTF32 C = 0;
  UTF32 *To = &C;
  const UTF8 *P = B;
  ConvertUTF8toUTF32(&P, B + getNumBytesForUTF8(*B), &To, &C + 1,
                     strictConversion);
  I += getNumBytesForUTF8(*B);
  return C;
}

std::string decodeText(StringRef T, bool Console) {
#ifdef _WIN32
  std::string U;
  if (T.size() > 1 && hasUTF16ByteOrderMark(ArrayRef(T.data(), T.size())) &&
      convertUTF16ToUTF8String(ArrayRef(T.data(), T.size()), U))
    return U;
  const UTF8 *P = reinterpret_cast<const UTF8 *>(T.data());
  if (isASCII(T) ||
      isLegalUTF8String(&P, reinterpret_cast<const UTF8 *>(T.end())))
    return T.str();
  UINT CP = Console ? ::GetOEMCP() : ::GetACP();
  int N = ::MultiByteToWideChar(CP, MB_ERR_INVALID_CHARS, T.data(), T.size(),
                                nullptr, 0);
  if (N <= 0)
    return T.str();
  std::wstring W(N, 0);
  ::MultiByteToWideChar(CP, 0, T.data(), T.size(), W.data(), N);
  SmallVector<char, 0> Out;
  if (sys::windows::UTF16ToUTF8(W.data(), W.size(), Out))
    return T.str();
  return std::string(Out.begin(), Out.end());
#else
  return T.str();
#endif
}

ErrorOr<std::string> readText(const std::string &Path) {
  auto Buf = MemoryBuffer::getFile(Path, /*IsText=*/false,
                                   /*RequiresNullTerminator=*/false);
  if (!Buf)
    return Buf.getError();
  return decodeText((*Buf)->getBuffer(), /*Console=*/false);
}

//===----------------------------------------------------------------------===//
// Paths
//===----------------------------------------------------------------------===//

#ifdef _WIN32

static bool isSlash(char C) { return C == '/' || C == '\\'; }

/// The drive of "/c/x", "/cygdrive/c/x" or "/mnt/c/x", the forms of MSYS2,
/// Cygwin and WSL.  Rest gets what follows the letter.
static char unixDrive(StringRef P, StringRef &Rest) {
  static const DWORD Drives = ::GetLogicalDrives();
  Rest = P;
  bool Mnt = false;
  if (Rest.starts_with("/cygdrive/"))
    Rest = Rest.drop_front(9);
  else if (Rest.starts_with("/mnt/") && (Mnt = true))
    Rest = Rest.drop_front(4);
  if (Rest.size() < 2 || Rest[0] != '/' || !isAlpha(Rest[1]) ||
      (Rest.size() > 2 && Rest[2] != '/'))
    return 0;
  char D = toUpper(Rest[1]);
  if (!(Drives >> (D - 'A') & 1) || (Mnt && sys::fs::exists(P.take_front(6))))
    return 0;
  Rest = Rest.drop_front(2);
  return D;
}

std::string nativePath(StringRef P) {
  if (!P.starts_with("/"))
    return P.str();
  if (P == "/dev/null")
    return "//./NUL";
  StringRef Rest;
  if (char D = unixDrive(P, Rest))
    return std::string(1, D) + ":" + (Rest.empty() ? "/" : Rest.str());
  Rest = P;
  if (Rest.consume_front("/tmp") && (Rest.empty() || Rest[0] == '/') &&
      !sys::fs::exists("/tmp")) {
    SmallString<128> T;
    sys::path::system_temp_directory(true, T);
    std::replace(T.begin(), T.end(), '\\', '/');
    return (StringRef(T).rtrim('/') + Rest).str();
  }
  return P.str();
}

std::string slashPath(StringRef V) {
  std::string S = V.str();
  if (S.size() > 2 && isAlpha(S[0]) && S[1] == ':' && S[2] == '\\' &&
      !V.contains(';'))
    std::replace(S.begin(), S.end(), '\\', '/');
  return S;
}

std::string pathKey(StringRef P) {
  std::string S = nativePath(P);
  // Files are found in any case; names without a directory or an extension
  // are kept, since "install" and "INSTALL" are often two targets, and so are
  // suffix rules (".c.o", ".C.o").
  if (StringRef(S).find_first_of("./\\", 1) == StringRef::npos ||
      (S[0] == '.' && StringRef(S).find_first_of("/\\") == StringRef::npos))
    return S;
  if (isASCII(S))
    return StringRef(S).upper();
  // The rule of the file system: every script, but no other folding, so that
  // full-width letters differ from the ASCII ones.
  std::wstring W = wide(S);
  std::wstring U(W.size(), 0);
  if (W.empty() ||
      !::LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_UPPERCASE, W.data(),
                       W.size(), U.data(), U.size(), nullptr, nullptr, 0))
    return S;
  SmallVector<char, 260> Out;
  if (sys::windows::UTF16ToUTF8(U.data(), U.size(), Out))
    return S;
  return std::string(Out.begin(), Out.end());
}

SmallVector<StringRef, 0> splitPathList(StringRef V) {
  SmallVector<StringRef, 0> Out;
  size_t From = 0;
  for (size_t I = 0; I <= V.size(); ++I) {
    if (I < V.size()) {
      if (V[I] != ';' && V[I] != ':')
        continue;
      // The colon of "C:/x" is none between two directories.
      if (V[I] == ':' && I == From + 1 && isAlpha(V[From]) &&
          I + 1 < V.size() && isSlash(V[I + 1]))
        continue;
    }
    Out.push_back(V.slice(From, I));
    From = I + 1;
  }
  return Out;
}

std::string unixPathList(StringRef V) {
  Strings L;
  for (StringRef D : splitPathList(V)) {
    if (D.empty())
      continue;
    std::string S = D.str();
    std::replace(S.begin(), S.end(), '\\', '/');
    if (S.size() > 2 && S[1] == ':')
      S = std::string("/") + toLower(S[0]) + S.substr(2);
    L.push_back(std::move(S));
  }
  return llvm::join(L, ":");
}

std::string nativePathList(StringRef V) {
  Strings L;
  for (StringRef D : splitPathList(V)) {
    if (D.empty())
      continue;
    L.push_back(nativePath(D));
    std::replace(L.back().begin(), L.back().end(), '/', '\\');
  }
  return llvm::join(L, ";");
}

/// Whether A, a word for a native program, is a Unix path and not a switch
/// ("/c") or a script ("/c/{print}").
static bool isUnixPath(StringRef A) {
  StringRef Rest;
  if (!unixDrive(A, Rest))
    return A.starts_with("/tmp/") && nativePath(A) != A;
  Rest = Rest.ltrim('/');
  if (Rest.empty())
    return A.ends_with("/");
  size_t E = Rest.find('/');
  StringRef First = Rest.take_front(E);
  if (E == StringRef::npos && First.size() > 1 &&
      llvm::all_of(First, [](char C) {
        return isAlnum(C) || StringRef("._+-").contains(C);
      }))
    return true;
  size_t Skip = A.size() - Rest.size() + First.size();
  return sys::fs::exists(nativePath(A.take_front(Skip)));
}

/// Converts a path or a list of paths; false if V is none.
static bool convertPaths(StringRef V, std::string &Out) {
  if (!V.starts_with("/"))
    return false;
  if (V == "/dev/null") {
    Out = "NUL";
    return true;
  }
  if (!V.contains(':')) {
    if (!isUnixPath(V))
      return false;
    Out = nativePath(V);
    return true;
  }
  Strings L;
  bool Any = false;
  for (StringRef D : splitPathList(V)) {
    bool Unix = isUnixPath(D);
    Any |= Unix;
    if (!Unix && !D.empty() && D != "." && !isAbsolute(D))
      return false;
    if (!D.empty())
      L.push_back(Unix ? nativePath(D) : D.str());
  }
  Out = llvm::join(L, ";");
  return Any;
}

/// What MSYS2 does to the arguments of native programs, for paths that name a
/// drive: "/c/x", "-I/c/x", "--prefix=/c/x", "-Wl,-rpath,/c/x", "@/c/x".
static std::string nativeArg(StringRef A) {
  size_t Slash = A.find('/');
  if (Slash == StringRef::npos)
    return A.str();
  std::string V;
  if (convertPaths(A, V))
    return V;
  // "cmd //c" is how a switch is written for MSYS2.
  if (A.starts_with("//") && A.size() > 2 &&
      llvm::all_of(A.drop_front(2),
                   [](char C) { return isAlnum(C) || C == '?'; }))
    return A.drop_front().str();
  auto At = [&](size_t I) {
    // The value may be a string literal for a macro.
    StringRef Head = A.take_front(I), P = A.drop_front(I), Tail;
    for (StringRef Q : {"\\\"", "\"", "'"})
      if (P.size() > 2 * Q.size() && P.starts_with(Q) && P.ends_with(Q)) {
        Head = A.take_front(I + Q.size());
        P = P.drop_front(Q.size()).drop_back(Q.size());
        Tail = Q;
        break;
      }
    if (!convertPaths(P, V))
      return false;
    V = (Head + V + Tail).str();
    return true;
  };
  if (A[0] == '@' && At(1))
    return V;
  if (A.starts_with("-W") && A.contains(',')) {
    SmallVector<StringRef, 8> Parts;
    A.split(Parts, ',');
    Strings L;
    for (StringRef P : Parts)
      L.push_back(nativeArg(P));
    return llvm::join(L, ",");
  }
  size_t Eq = A.find('=');
  if (Eq != StringRef::npos && At(Eq + 1))
    return V;
  if (A[0] != '-' && A[0] != '/')
    return A.str();
  StringRef O = A.drop_front();
  // link.exe: "-out:/c/x".
  size_t Colon = O.find(':');
  if (Colon != StringRef::npos && llvm::all_of(O.take_front(Colon), isAlpha) &&
      At(Colon + 2))
    return V;
  for (StringRef N :
       {"isystem", "iquote", "idirafter", "isysroot", "include", "imacros",
        "imsvc",   "MF",     "MT",        "MQ",       "Fo",      "Fe",
        "Fd",      "Fa",     "Fi",        "Fp",       "FI",      "I",
        "L",       "F",      "B",         "o",        "T"})
    if (O.starts_with(N) && O.substr(N.size()).starts_with("/") &&
        At(N.size() + 1))
      return V;
  return A.str();
}

#endif // _WIN32

bool isAbsolute(StringRef P) {
#ifdef _WIN32
  if (P.size() >= 2 && isAlpha(P[0]) && P[1] == ':')
    return true;
  return !P.empty() && (P[0] == '/' || P[0] == '\\');
#else
  return P.starts_with("/");
#endif
}

std::string joinPath(StringRef Dir, StringRef P) {
  if (P.empty() || Dir.empty() || isAbsolute(P))
#ifdef _WIN32
    return nativePath(P);
#else
    return P.str();
#endif
  if (P == ".")
    return Dir.str();
  std::string R = Dir.str();
  if (R.back() != '/')
    R += '/';
  return R + P.str();
}

std::string cleanPath(StringRef P) {
  std::string S = P.str();
  std::string Root;
#ifdef _WIN32
  std::replace(S.begin(), S.end(), '\\', '/');
  S = nativePath(S);
  if (S.size() >= 2 && S[1] == ':') {
    Root = S.substr(0, 2);
    S = S.substr(2);
  } else if (StringRef(S).starts_with("//")) {
    Root = "/";
    S = S.substr(1);
  }
#endif
  bool Abs = !S.empty() && S[0] == '/';
  SmallVector<StringRef, 16> In, Out;
  StringRef(S).split(In, '/', -1, false);
  for (StringRef C : In) {
    if (C == ".")
      continue;
    if (C == "..") {
      if (!Out.empty() && Out.back() != "..") {
        Out.pop_back();
        continue;
      }
      if (Abs)
        continue;
    }
    Out.push_back(C);
  }
  std::string R = Root + (Abs ? "/" : "") + llvm::join(Out, "/");
  return R.empty() ? "." : R;
}

std::string envKey(StringRef Name) {
#ifdef _WIN32
  return Name.upper();
#else
  return Name.str();
#endif
}

static bool isProgram(const std::string &P) {
  if (sys::fs::is_directory(P))
    return false;
#ifdef _WIN32
  // The launcher of WSL runs in another system with other paths.
  std::string C = StringRef(P).lower();
  std::replace(C.begin(), C.end(), '\\', '/');
  if (StringRef(C).ends_with("/system32/bash.exe") ||
      StringRef(C).ends_with("/windowsapps/bash.exe"))
    return false;
  return sys::fs::exists(P);
#else
  return ::access(P.c_str(), X_OK) == 0;
#endif
}

#ifdef _WIN32
/// A file that starts with "#!".
static bool startsScript(const std::string &P) {
  if (!isProgram(P))
    return false;
  FileRef F = openFile(P, OpenMode::Read, nullptr);
  char B[2];
  return F && readFD(F->fd(), B, 2) == 2 && B[0] == '#' && B[1] == '!';
}
#endif

std::string findProgram(StringRef Name, StringRef Path, StringRef Cwd) {
  auto Try = [&](const std::string &P) -> std::string {
#ifdef _WIN32
    // npm puts a script "tool" beside its "tool.cmd".
    if (startsScript(P))
      return P;
    // A name with an extension is tried as it is first; scripts without one
    // (mkinstalldirs) come after the programs.
    for (const char *E : {".exe", ".cmd", ".bat", ".com"})
      if (StringRef(P).ends_with_insensitive(E) && isProgram(P))
        return P;
    for (const char *E : {".exe", ".com", ".cmd", ".bat"})
      if (isProgram(P + E))
        return P + E;
#endif
    return isProgram(P) ? P : std::string();
  };
  if (Name.empty())
    return "";
#ifdef _WIN32
  if (Name.find_first_of("/\\") != StringRef::npos ||
      (Name.size() > 1 && Name[1] == ':'))
    return Try(joinPath(Cwd, Name));
#else
  if (Name.contains('/'))
    return Try(joinPath(Cwd, Name));
#endif
  for (StringRef D : splitPathList(Path)) {
    if (D.empty())
      D = ".";
    std::string R = Try(joinPath(joinPath(Cwd, D), Name));
    if (!R.empty())
      return R;
  }
  return "";
}

std::string selfPath() {
  static const std::string P = [] {
    std::string S = sys::fs::getMainExecutable(
        SelfArgv0.c_str(), reinterpret_cast<void *>(&selfPath));
    std::replace(S.begin(), S.end(), '\\', '/');
    return S;
  }();
  return P;
}

bool isCollection(StringRef Name) {
  return Name.starts_with_insensitive("llvm-posix-utils");
}

std::string makeCommand() {
  std::string Self = selfPath();
  if (!isCollection(sys::path::stem(Self)))
    return Self;
  SmallString<256> Alias(sys::path::parent_path(Self));
  sys::path::append(Alias, sys::path::Style::posix,
                    "llvm-gmake" + sys::path::extension(Self));
  bool Same = false;
  if (!sys::fs::equivalent(Self, Alias, Same) && Same)
    return Alias.str().str();
  return Self + " make";
}

unsigned currentUmask() {
#ifdef _WIN32
  return 022;
#else
  // Asking sets it for a moment, so main() asks before there are threads.
  static const unsigned Mask = sys::fs::getUmask();
  return Mask;
#endif
}

bool hasListForNew(const std::string &Path) {
#ifdef __linux__
  std::string Dir = sys::path::parent_path(Path).str();
  return ::getxattr(Dir.empty() ? "." : Dir.c_str(), "system.posix_acl_default",
                    nullptr, 0) > 0;
#else
  return false;
#endif
}

std::error_code makeDirectory(const std::string &Path, bool Parents,
                              unsigned Umask, bool Exact) {
  if (Parents) {
    if (sys::fs::is_directory(Path))
      return std::error_code();
    std::string Up = sys::path::parent_path(Path).str();
    // Those above must let the next one be made.
    if (!Up.empty() && Up != Path)
      if (std::error_code EC = makeDirectory(Up, true, Umask & ~0300, Exact))
        return EC;
  }
  bool List = hasListForNew(Path);
  if (List && !Exact)
    Umask = 0;
  auto Mode = static_cast<sys::fs::perms>(0777 & ~Umask);
  if (std::error_code EC = sys::fs::create_directory(Path, false, Mode)) {
    // Another job may have made it meanwhile.
    if (Parents && sys::fs::is_directory(Path))
      return std::error_code();
    return EC;
  }
  if (!List && (currentUmask() & ~Umask))
    return sys::fs::setPermissions(Path, Mode);
  return std::error_code();
}

//===----------------------------------------------------------------------===//
// Processes
//===----------------------------------------------------------------------===//

namespace {
/// Lets signals reach a program while it runs.
struct RunningChild {
  RunningChild(long long Pid, const std::shared_ptr<ShellProcess> &Shell)
      : Pid(Pid), Shell(Shell) {
    noteChild(Pid, true);
    if (!Shell)
      return;
    Shell->Child = Pid;
    ShellProcess::identify(Shell, Pid);
    // It may have come just before.
    if (int N = Shell->Signal; N && !(N < 32 && Shell->Trapped >> N & 1))
      sendSignal(Pid, N);
  }
  ~RunningChild() {
    if (Shell)
      Shell->Child = 0;
    noteChild(Pid, false);
  }
  long long Pid;
  std::shared_ptr<ShellProcess> Shell;
};
} // namespace

#ifdef _WIN32

/// The programs that take "@file" for their arguments.
static bool readsResponseFiles(StringRef Stem) {
  std::string T = Stem.lower();
  // x86_64-w64-mingw32-gcc-13.2.0
  auto Is = [&](StringRef N) {
    StringRef R = T;
    size_t I = R.rfind(N);
    if (I == StringRef::npos || (I && R[I - 1] != '-'))
      return false;
    R = R.substr(I + N.size());
    return R.empty() || R.find_first_not_of("-.0123456789") == StringRef::npos;
  };
  static const char *const Tools[] = {
      "gcc",       "g++",     "c++",    "cc",       "cpp",       "gfortran",
      "ld",        "ar",      "ranlib", "nm",       "objcopy",   "objdump",
      "strip",     "as",      "clang",  "clang++",  "clang-cl",  "flang",
      "flang-new", "lld",     "ld.lld", "lld-link", "cl",        "link",
      "lib",       "rc",      "ml",     "ml64",     "csc",       "rustc",
      "swiftc",    "dlltool", "gcc-ar", "gcc-nm",   "gcc-ranlib"};
  return StringRef(T).starts_with("llvm-") || any_of(Tools, Is);
}

Strings environment() {
  Strings Out;
  wchar_t *Block = ::GetEnvironmentStringsW();
  for (wchar_t *P = Block; P && *P; P += wcslen(P) + 1) {
    SmallVector<char, 256> U;
    if (!sys::windows::UTF16ToUTF8(P, wcslen(P), U))
      Out.emplace_back(U.begin(), U.end());
  }
  if (Block)
    ::FreeEnvironmentStringsW(Block);
  return Out;
}

/// Adds text to what cmd.exe runs that is to stay as it is.  Between quotes it
/// still looks for variables; "%cd:~,%" is always empty and keeps the "%" in
/// front of it from starting a name.
static void addForBatch(std::string &Line, StringRef A, bool Quote) {
  if (Quote)
    Line += '"';
  size_t Slashes = 0;
  for (char C : A) {
    if (C == '"')
      // One more quote, for cmd.exe as for the programs that get it from there;
      // these count the backslashes in front of it.
      Line.append(Slashes, '\\') += '"';
    else if (C == '%')
      Line += "%%cd:~,";
    Slashes = C == '\\' ? Slashes + 1 : 0;
    Line += C;
  }
  if (Quote)
    Line.append(Slashes, '\\') += '"';
}

int runProcess(const std::string &Program, const Strings &Args,
               const Strings &Env, const std::string &Dir,
               const FileRef (&FDs)[3], std::string *Err, unsigned Umask,
               const std::map<int, FileRef> *More,
               const std::shared_ptr<ShellProcess> &Shell, bool *Signaled,
               unsigned, const ProcessLimits *) {
  // The program is found through its full path; the command line keeps
  // argv[0].  Batch files run in cmd.exe.
  std::string Native = Program;
  std::replace(Native.begin(), Native.end(), '/', '\\');
  Strings Full = Args;
  for (std::string &A : MutableArrayRef(Full).drop_front(Full.empty() ? 0 : 1))
    A = nativeArg(A);
  SmallVector<StringRef, 32> Refs(Full.begin(), Full.end());
  ErrorOr<std::wstring> Cmd = sys::flattenWindowsCommandLine(Refs);
  std::string Response;
  if (!Cmd) {
    *Err = Cmd.getError().message();
    return -1;
  }
  bool Batch = StringRef(Native).ends_with_insensitive(".bat") ||
               StringRef(Native).ends_with_insensitive(".cmd");
  if (!Batch && Cmd->size() > 32000) {
    // Too long for CreateProcess.  Compilers, linkers and archivers read a
    // response file; for others "@file" would be just another argument.
    if (Full.size() < 2 || !readsResponseFiles(sys::path::stem(Program))) {
      *Err = "the command line is too long (" + std::to_string(Cmd->size()) +
             " characters), and this program is not known to read a "
             "response file";
      return -1;
    }
    SmallString<128> P;
    int FD;
    if (std::error_code EC =
            sys::fs::createTemporaryFile("gmake", "rsp", FD, P)) {
      *Err = EC.message();
      return -1;
    }
    std::string Text;
    for (size_t I = 1; I < Full.size(); ++I) {
      Text += '"';
      for (char C : Full[I]) {
        if (C == '"' || C == '\\')
          Text += '\\';
        Text += C;
      }
      Text += "\"\n";
    }
    raw_fd_ostream OS(FD, true);
    if (isASCII(Text)) {
      OS << Text;
    } else {
      // LLVM's tools read UTF-8, Microsoft's UTF-16, the others the ANSI code
      // page.
      std::string Tool = sys::path::stem(Program).lower();
      std::wstring W = wide(Text);
      if (is_contained({"cl", "link", "lib", "rc", "ml", "ml64", "dumpbin"},
                       Tool)) {
        OS << "\xFF\xFE";
        OS.write(reinterpret_cast<const char *>(W.data()), W.size() * 2);
      } else if (StringRef(Tool).contains("clang") ||
                 StringRef(Tool).contains("lld") ||
                 StringRef(Tool).starts_with("llvm-") || W.empty()) {
        OS << Text;
      } else {
        SmallVector<char, 0> A;
        if (sys::windows::UTF16ToCurCP(W.data(), W.size(), A))
          OS << Text;
        else
          OS.write(A.data(), A.size());
      }
    }
    OS.close();
    Response = std::string(P);
    std::string At = "@" + Response;
    StringRef Short[2] = {Args[0], At};
    Cmd = sys::flattenWindowsCommandLine(Short);
  }
  std::wstring Line = *Cmd;
  std::wstring App = wide(Native);
  if (Batch) {
    wchar_t Comspec[MAX_PATH];
    if (!::GetEnvironmentVariableW(L"ComSpec", Comspec, MAX_PATH))
      wcscpy(Comspec, L"C:\\Windows\\System32\\cmd.exe");
    // Its rules are not those of other programs: quotes are doubled.  No line
    // break can get there.
    std::string Text = "\"";
    addForBatch(Text, Native, false);
    Text += '"';
    for (StringRef A : ArrayRef(Refs).drop_front(Refs.empty() ? 0 : 1)) {
      if (A.find_first_of("\r\n") != StringRef::npos) {
        *Err = "an argument of a batch file cannot have a line break";
        return -1;
      }
      Text += ' ';
      addForBatch(Text, A,
                  A.empty() || A.find_first_of("\t \"&'()*<>\\`^|%!,;=") !=
                                   StringRef::npos);
    }
    Line = L"cmd.exe /d /e:on /v:off /s /c \"" + wide(Text) + L"\"";
    App = Comspec;
  } else if (Full.size() == 3 && StringRef(Full[1]).equals_insensitive("/c") &&
             sys::path::stem(Native).equals_insensitive("cmd")) {
    // cmd.exe has its own rules for quotes: it gets the command as it is.
    Line = L"cmd.exe /d /s /c \"" + wide(Full[2]) + L"\"";
  }

  // CreateProcess wants the block sorted by name.
  Strings Sorted = Env;
  // Names have no case here: a variable "path" of a script is not the PATH.
  if (llvm::any_of(Env, [](StringRef E) { return E.starts_with("PATH="); }))
    llvm::erase_if(Sorted, [](StringRef E) {
      return E.starts_with_insensitive("PATH=") && !E.starts_with("PATH=");
    });
  for (std::string &E : Sorted) {
    auto [N, V] = StringRef(E).split('=');
    std::string New;
    if (N.equals_insensitive("PATH"))
      New = nativePathList(V);
    else if (!convertPaths(V, New))
      continue;
    E = (N + "=" + New).str();
  }
  llvm::sort(Sorted, [](const std::string &A, const std::string &B) {
    return StringRef(A).split('=').first.compare_insensitive(
               StringRef(B).split('=').first) < 0;
  });
  std::wstring Block;
  for (const std::string &E : Sorted) {
    Block += wide(E);
    Block += L'\0';
  }
  Block += L'\0';

  HANDLE H[3];
  SmallVector<HANDLE, 3> Inherit;
  for (int I = 0; I < 3; ++I) {
    H[I] = nullptr;
    HANDLE Src = nullptr;
    if (FDs[I])
      Src = reinterpret_cast<HANDLE>(::_get_osfhandle(FDs[I]->fd()));
    if (Src && Src != INVALID_HANDLE_VALUE)
      ::DuplicateHandle(::GetCurrentProcess(), Src, ::GetCurrentProcess(),
                        &H[I], 0, TRUE, DUPLICATE_SAME_ACCESS);
    if (H[I])
      Inherit.push_back(H[I]);
  }
  STARTUPINFOEXW SI = {};
  SI.StartupInfo.cb = sizeof(SI);
  SI.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  SI.StartupInfo.hStdInput = H[0];
  SI.StartupInfo.hStdOutput = H[1];
  SI.StartupInfo.hStdError = H[2];
  // Only these handles go to the child, so that parallel jobs do not hold
  // each other's pipes open.
  SIZE_T Size = 0;
  ::InitializeProcThreadAttributeList(nullptr, 1, 0, &Size);
  std::vector<char> Attr(Size);
  SI.lpAttributeList =
      reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(Attr.data());
  ::InitializeProcThreadAttributeList(SI.lpAttributeList, 1, 0, &Size);
  if (!Inherit.empty())
    ::UpdateProcThreadAttribute(
        SI.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
        Inherit.data(), Inherit.size() * sizeof(HANDLE), nullptr, nullptr);
  std::string NativeDir = Dir;
  std::replace(NativeDir.begin(), NativeDir.end(), '/', '\\');
  std::wstring WDir = wide(NativeDir);
  PROCESS_INFORMATION PI = {};
  std::vector<wchar_t> LineBuf(Line.begin(), Line.end());
  LineBuf.push_back(0);
  BOOL Ok = ::CreateProcessW(
      App.c_str(), LineBuf.data(), nullptr, nullptr, TRUE,
      EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT, Block.data(),
      WDir.empty() ? nullptr : WDir.c_str(), &SI.StartupInfo, &PI);
  DWORD LastError = ::GetLastError();
  ::DeleteProcThreadAttributeList(SI.lpAttributeList);
  for (HANDLE X : Inherit)
    ::CloseHandle(X);
  int RC = -1;
  if (!Ok) {
    *Err = mapWindowsError(LastError).message();
  } else {
    ::CloseHandle(PI.hThread);
    {
      RunningChild Running(PI.dwProcessId, Shell);
      ::WaitForSingleObject(PI.hProcess, INFINITE);
    }
    DWORD Code = 1;
    ::GetExitCodeProcess(PI.hProcess, &Code);
    ::CloseHandle(PI.hProcess);
    // An exception code (0xC0000005) stays a failure when cut to a status.
    RC = Code > 255 ? ((Code & 0xff) ? int(Code & 0xff) : 1) : int(Code);
  }
  if (!Response.empty())
    sys::fs::remove(Response);
  return RC;
}

#else // !_WIN32

Strings environment() {
  Strings Out;
  for (char **E = environ; E && *E; ++E)
    Out.push_back(*E);
  return Out;
}

SmallVector<StringRef, 0> splitPathList(StringRef V) {
  SmallVector<StringRef, 0> Out;
  V.split(Out, ':');
  return Out;
}

int runProcess(const std::string &Program, const Strings &Args,
               const Strings &Env, const std::string &Dir,
               const FileRef (&FDs)[3], std::string *Err, unsigned Umask,
               const std::map<int, FileRef> *More,
               const std::shared_ptr<ShellProcess> &Shell, bool *Signaled,
               unsigned Ignored, const ProcessLimits *Limits) {
  std::vector<char *> Argv, Envp;
  for (const std::string &A : Args)
    Argv.push_back(const_cast<char *>(A.c_str()));
  Argv.push_back(nullptr);
  for (const std::string &E : Env)
    Envp.push_back(const_cast<char *>(E.c_str()));
  Envp.push_back(nullptr);
  // The number each descriptor gets, and the one it has here.
  std::vector<std::array<int, 3>> Map;
  for (int I = 0; I < 3; ++I)
    Map.push_back({I, FDs[I] ? FDs[I]->fd() : -1, -1});
  if (More)
    for (const auto &P : *More)
      if (P.first > 2 && P.second)
        Map.push_back({P.first, P.second->fd(), -1});
  int Above = std::max(10, Map.back()[0] + 1);
  if (More)
    // What the shell closed.
    for (int FD : Inherited)
      if (auto It = More->find(FD); It == More->end() || !It->second)
        Map.push_back({FD, -1, -1});
  FileRef ErrRead, ErrWrite;
  if (!makePipe(ErrRead, ErrWrite)) {
    *Err = std::strerror(errno);
    return -1;
  }
  int ErrFD = ErrWrite->fd();
  pid_t PID = ::fork();
  if (PID == 0) {
    // Only async-signal-safe calls here: other threads were running.
    ::signal(SIGPIPE, SIG_DFL);
    for (int Signal = 1; Signal < 32; ++Signal)
      if (Ignored >> Signal & 1)
        ::signal(Signal, SIG_IGN);
    ::umask(Umask);
    if (Limits)
      for (const auto &L : *Limits) {
        struct rlimit R;
        R.rlim_cur = L.second.first;
        R.rlim_max = L.second.second;
        ::setrlimit(static_cast<decltype(RLIMIT_CPU)>(L.first), &R);
      }
    ErrFD = ::fcntl(ErrFD, F_DUPFD_CLOEXEC, Above);
    for (std::array<int, 3> &M : Map)
      if (M[1] >= 0)
        M[2] = ::fcntl(M[1], F_DUPFD_CLOEXEC, Above);
    for (const std::array<int, 3> &M : Map) {
      if (M[2] < 0)
        ::close(M[0]);
      else
        ::dup2(M[2], M[0]);
    }
    if (Dir.empty() || ::chdir(Dir.c_str()) == 0)
      ::execve(Program.c_str(), Argv.data(), Envp.data());
    int E = errno;
    ssize_t Written = ::write(ErrFD, &E, sizeof(E));
    (void)Written;
    ::_exit(127);
  }
  int ForkError = errno;
  ErrWrite.reset();
  if (PID < 0) {
    *Err = std::strerror(ForkError);
    return -1;
  }
  int E = 0;
  long N = readFD(ErrRead->fd(), reinterpret_cast<char *>(&E), sizeof(E));
  int St = 0;
  {
    RunningChild Running(PID, Shell);
    while (::waitpid(PID, &St, 0) < 0 && errno == EINTR)
      ;
  }
  if (N == sizeof(E)) {
    *Err = std::strerror(E);
    return -1;
  }
  if (WIFSIGNALED(St)) {
    if (Signaled)
      *Signaled = true;
    return 128 + WTERMSIG(St);
  }
  return WEXITSTATUS(St);
}

#endif

int runOnLargeStack(function_ref<int()> Fn) {
  constexpr size_t Size = sizeof(void *) == 8 ? size_t(1) << 30 : 64 << 20;
  struct Call {
    function_ref<int()> Fn;
    int RC = 0;
  } C{Fn};
#ifdef _WIN32
  // Only address space is taken, not memory.
  HANDLE H = reinterpret_cast<HANDLE>(::_beginthreadex(
      nullptr, static_cast<unsigned>(Size),
      [](void *P) -> unsigned {
        auto *X = static_cast<Call *>(P);
        X->RC = X->Fn();
        return 0;
      },
      &C, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
  if (!H)
    return Fn();
  ::WaitForSingleObject(H, INFINITE);
  ::CloseHandle(H);
#else
  pthread_attr_t A;
  pthread_t T;
  ::pthread_attr_init(&A);
  bool Ok = !::pthread_attr_setstacksize(&A, Size) &&
            !::pthread_create(
                &T, &A,
                [](void *P) -> void * {
                  auto *X = static_cast<Call *>(P);
                  X->RC = X->Fn();
                  return nullptr;
                },
                &C);
  ::pthread_attr_destroy(&A);
  if (!Ok)
    return Fn();
  ::pthread_join(T, nullptr);
#endif
  return C.RC;
}

} // namespace gmake
