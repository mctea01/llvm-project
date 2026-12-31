//===- JobServer.cpp - GNU make job server --------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "JobServer.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"

#ifdef _WIN32
#include "llvm/Support/Windows/WindowsSupport.h"
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

using namespace llvm;

namespace gmake {

#ifdef _WIN32

JobServer::JobServer(unsigned Jobs, const std::string &A, bool Pipe) {
  if (!A.empty()) {
    Handle = ::OpenSemaphoreA(SEMAPHORE_ALL_ACCESS, FALSE, A.c_str());
    if (Handle) {
      Active = true;
      Auth = A;
    }
    return;
  }
  if (Jobs < 2)
    return;
  Auth = "gmake_semaphore_" + std::to_string(::GetCurrentProcessId());
  Handle = ::CreateSemaphoreA(nullptr, Jobs - 1, Jobs - 1, Auth.c_str());
  Active = Handle != nullptr;
}

JobServer::~JobServer() {
  if (Handle)
    ::CloseHandle(Handle);
}

bool JobServer::acquire() {
  return ::WaitForSingleObject(Handle, 0) == WAIT_OBJECT_0;
}

void JobServer::release() { ::ReleaseSemaphore(Handle, 1, nullptr); }

#else

JobServer::JobServer(unsigned Jobs, const std::string &A, bool Pipe) {
  if (!A.empty()) {
    StringRef S = A;
    if (S.consume_front("fifo:")) {
      ReadFD = WriteFD =
          ::open(S.str().c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
      Active = ReadFD >= 0;
    } else {
      // "R,W": descriptors that GNU make before 4.4 leaves open for us.  They
      // are shared with other processes, so they stay blocking; open them
      // again to read without blocking.
      auto [R, W] = S.split(',');
      int RF, WF;
      if (!R.getAsInteger(10, RF) && !W.getAsInteger(10, WF) &&
          ::fcntl(RF, F_GETFD) >= 0 && ::fcntl(WF, F_GETFD) >= 0) {
        std::string P = "/proc/self/fd/" + std::to_string(RF);
        ReadFD = ::open(P.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        WriteFD = WF;
        if (ReadFD < 0) { // no such names here
          ReadFD = ::fcntl(RF, F_DUPFD_CLOEXEC, 3);
          Blocks = true;
        }
        Active = ReadFD >= 0;
      }
    }
    if (Active)
      Auth = A;
    return;
  }
  if (Jobs < 2)
    return;
  if (Pipe) { // for programs that do not know the named one
    int P[2];
    if (::pipe(P))
      return;
    ReadFD = P[0];
    WriteFD = P[1];
    Blocks = Active = true;
    Auth = std::to_string(ReadFD) + "," + std::to_string(WriteFD);
    for (unsigned I = 1; I < Jobs; ++I)
      release();
    return;
  }
  SmallString<128> Dir;
  sys::path::system_temp_directory(true, Dir);
  Path = (Dir + "/GMfifo" + Twine(sys::Process::getProcessId())).str();
  ::unlink(Path.c_str());
  if (::mkfifo(Path.c_str(), 0600) != 0)
    return;
  ReadFD = WriteFD = ::open(Path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
  if (ReadFD < 0) {
    ::unlink(Path.c_str());
    return;
  }
  Owner = Active = true;
  Auth = "fifo:" + Path;
  for (unsigned I = 1; I < Jobs; ++I)
    release();
}

JobServer::~JobServer() {
  if (ReadFD >= 0)
    ::close(ReadFD);
  if (Owner)
    ::unlink(Path.c_str());
}

bool JobServer::acquire() {
  char C;
  ssize_t N;
  if (pollfd P = {ReadFD, POLLIN, 0}; Blocks && ::poll(&P, 1, 0) <= 0)
    return false;
  do
    N = ::read(ReadFD, &C, 1);
  while (N < 0 && errno == EINTR);
  return N == 1;
}

void JobServer::release() {
  char C = '+';
  ssize_t N;
  do
    N = ::write(WriteFD, &C, 1);
  while (N < 0 && errno == EINTR);
}

#endif

} // namespace gmake
