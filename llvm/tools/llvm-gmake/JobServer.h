//===- JobServer.h - GNU make job server ------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_GMAKE_JOBSERVER_H
#define LLVM_TOOLS_LLVM_GMAKE_JOBSERVER_H

#include <string>

namespace gmake {

/// Shares the -j slots with recursive makes, through GNU make 4.4's protocol:
/// a named pipe on POSIX systems and a named semaphore on Windows.  Every make
/// may run one job without a token.
class JobServer {
public:
  /// Joins the server in Auth, or starts one if Jobs is above 1.
  JobServer(unsigned Jobs, const std::string &Auth, bool Pipe);
  ~JobServer();
  JobServer(const JobServer &) = delete;
  JobServer &operator=(const JobServer &) = delete;

  bool active() const { return Active; }
  const std::string &auth() const { return Auth; }
  /// Never blocks.
  bool acquire();
  void release();

private:
  bool Active = false;
  std::string Auth;
#ifdef _WIN32
  void *Handle = nullptr;
#else
  bool Owner = false;
  bool Blocks = false; // reading ReadFD may
  int ReadFD = -1, WriteFD = -1;
  std::string Path;
#endif
};

} // namespace gmake

#endif
