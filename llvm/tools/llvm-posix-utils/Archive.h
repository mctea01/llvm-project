//===- Archive.h - Members of static libraries as targets -------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_GMAKE_ARCHIVE_H
#define LLVM_TOOLS_LLVM_GMAKE_ARCHIVE_H

#include "Shell.h"
#include "llvm/Support/Chrono.h"

namespace gmake {

/// "LIB(MEMBER)" in its two parts; false for any other name.
bool splitMember(StringRef Name, StringRef &Lib, StringRef &Member);

struct ArchiveMember {
  std::string Name;
  llvm::sys::TimePoint<> Time;
  uint64_t DateAt = 0; // where the header has it
};
/// The members of the archive at Path; none if it is no archive.
std::vector<ArchiveMember> archiveMembers(const std::string &Path);
/// Members are found by their file name, whatever directory they came from.
const ArchiveMember *findMember(const std::vector<ArchiveMember> &L,
                                StringRef Name);
/// Sets the date of a member to the present.
bool touchMember(const std::string &Path, StringRef Name);

} // namespace gmake

#endif
