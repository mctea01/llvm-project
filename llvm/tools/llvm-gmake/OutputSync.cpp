//===- OutputSync.cpp - Output of parallel jobs in one piece --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "OutputSync.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include <mutex>

#ifdef _WIN32
#include "llvm/Support/Windows/WindowsSupport.h"
#include <fcntl.h>
#include <io.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace llvm;

namespace gmake {

#ifdef _WIN32

static std::string MutexName;

std::string syncMutex() {
  if (MutexName.empty())
    MutexName = "gmake_output_" + std::to_string(::GetCurrentProcessId());
  return MutexName;
}

void setSyncMutex(StringRef Name) {
  // GNU make hands down the number of a handle.
  if (Name.starts_with("gmake_output_"))
    MutexName = Name.str();
}

namespace {
struct ProcessLock {
  HANDLE H = ::CreateMutexA(nullptr, FALSE, syncMutex().c_str());
  ProcessLock() {
    if (H)
      ::WaitForSingleObject(H, INFINITE);
  }
  ~ProcessLock() {
    if (H) {
      ::ReleaseMutex(H);
      ::CloseHandle(H);
    }
  }
};
} // namespace

static FileRef temporaryFile() {
  wchar_t Dir[MAX_PATH + 1], Path[MAX_PATH + 1];
  if (!::GetTempPathW(MAX_PATH + 1, Dir) ||
      !::GetTempFileNameW(Dir, L"gmk", 0, Path))
    return nullptr;
  HANDLE H = ::CreateFileW(
      Path, GENERIC_READ | GENERIC_WRITE,
      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
      OPEN_EXISTING, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE,
      nullptr);
  if (H == INVALID_HANDLE_VALUE) {
    ::DeleteFileW(Path);
    return nullptr;
  }
  int FD = ::_open_osfhandle(reinterpret_cast<intptr_t>(H),
                             _O_BINARY | _O_NOINHERIT | _O_RDWR);
  if (FD < 0) {
    ::CloseHandle(H);
    return nullptr;
  }
  return std::make_shared<File>(FD);
}

static bool sameOutput() {
  HANDLE A = ::GetStdHandle(STD_OUTPUT_HANDLE);
  HANDLE B = ::GetStdHandle(STD_ERROR_HANDLE);
  if (A == B)
    return true;
  DWORD Type = ::GetFileType(A), Mode;
  if (Type != ::GetFileType(B))
    return false;
  if (Type == FILE_TYPE_CHAR)
    return ::GetConsoleMode(A, &Mode) && ::GetConsoleMode(B, &Mode);
  if (Type == FILE_TYPE_DISK) {
    BY_HANDLE_FILE_INFORMATION X, Y;
    return ::GetFileInformationByHandle(A, &X) &&
           ::GetFileInformationByHandle(B, &Y) &&
           X.dwVolumeSerialNumber == Y.dwVolumeSerialNumber &&
           X.nFileIndexHigh == Y.nFileIndexHigh &&
           X.nFileIndexLow == Y.nFileIndexLow;
  }
  // Two handles of one pipe; Windows 10 can tell.
  using Compare = BOOL(WINAPI *)(HANDLE, HANDLE);
  HMODULE M = ::GetModuleHandleW(L"kernelbase.dll");
  auto Fn = M ? reinterpret_cast<Compare>(reinterpret_cast<void *>(
                    ::GetProcAddress(M, "CompareObjectHandles")))
              : nullptr;
  return Fn && Fn(A, B);
}

static void rewind(const FileRef &F, bool Empty) {
  HANDLE H = reinterpret_cast<HANDLE>(::_get_osfhandle(F->fd()));
  ::SetFilePointer(H, 0, nullptr, FILE_BEGIN);
  if (Empty)
    ::SetEndOfFile(H);
}

#else

std::string syncMutex() { return ""; }
void setSyncMutex(StringRef) {}

namespace {
/// All makes of a build write to the same standard output, so a lock on it
/// needs no name.  Where it takes none, the output is only whole, not alone.
struct ProcessLock {
  ProcessLock() { lock(F_WRLCK); }
  ~ProcessLock() { lock(F_UNLCK); }
  static void lock(short Type) {
    struct flock L = {};
    L.l_type = Type;
    L.l_whence = SEEK_SET;
    while (::fcntl(1, F_SETLKW, &L) < 0 && errno == EINTR)
      ;
  }
};
} // namespace

static FileRef temporaryFile() {
  int FD;
  SmallString<128> Path;
  if (sys::fs::createTemporaryFile("gmake", "out", FD, Path))
    return nullptr;
  ::unlink(Path.c_str());
  // A child may open /dev/stdout anew.
  ::fcntl(FD, F_SETFL, O_APPEND);
  return std::make_shared<File>(FD);
}

static bool sameOutput() {
  struct stat A, B;
  return ::fstat(1, &A) == 0 && ::fstat(2, &B) == 0 && A.st_dev == B.st_dev &&
         A.st_ino == B.st_ino;
}

static void rewind(const FileRef &F, bool Empty) {
  ::lseek(F->fd(), 0, SEEK_SET);
  if (Empty && ::ftruncate(F->fd(), 0) != 0)
    return;
}

#endif

std::unique_ptr<OutputBuffer> OutputBuffer::create() {
  static const bool Same = sameOutput();
  auto B = std::make_unique<OutputBuffer>();
  B->Out = temporaryFile();
  B->Err = Same ? B->Out : temporaryFile();
  return B->Out && B->Err ? std::move(B) : nullptr;
}

void OutputBuffer::show(StringRef Before, StringRef After) {
  // The threads of this process share a ProcessLock.
  static std::mutex Mu;
  std::lock_guard<std::mutex> L(Mu);
  std::optional<ProcessLock> P;
  auto Copy = [&](const FileRef &F, int To) {
    char Buf[65536];
    long N;
    rewind(F, false);
    while ((N = readFD(F->fd(), Buf, sizeof(Buf))) > 0) {
      if (!P) {
        P.emplace();
        writeOutput(Before);
      }
      if (To == 1)
        writeOutput(StringRef(Buf, N));
      else
        writeFD(To, StringRef(Buf, N));
    }
    rewind(F, true);
  };
  Copy(Out, 1);
  if (Err != Out)
    Copy(Err, 2);
  if (P)
    writeOutput(After);
}

static std::mutex LostMutex;
static std::error_code Lost;

void writeOutput(StringRef S) {
  std::error_code EC;
  // A make started without a standard output has nothing to lose.
  if (writeFD(1, S, &EC) || EC == std::errc::bad_file_descriptor)
    return;
  std::lock_guard<std::mutex> L(LostMutex);
  Lost = EC;
}

std::error_code lostOutput() {
  outs().flush();
  std::lock_guard<std::mutex> L(LostMutex);
  if (outs().has_error() && outs().error() != std::errc::bad_file_descriptor)
    Lost = outs().error();
  outs().clear_error();
  return std::exchange(Lost, {});
}

} // namespace gmake
