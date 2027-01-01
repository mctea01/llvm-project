//===- Files.h - What the file utilities share ------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_GMAKE_FILES_H
#define LLVM_TOOLS_LLVM_GMAKE_FILES_H

#include "Applets.h"
#include "llvm/Support/Chrono.h"
#include "llvm/Support/FileSystem.h"

namespace gmake {

bool fileExists(const std::string &P, bool Follow = false);
/// A symbolic link; on Windows also a junction.  Nothing that removes files or
/// changes them may go through one that it meets below its operands.
bool isLink(const std::string &P);
/// As fs::exists(), but a link that leads nowhere does not exist on any system.
bool pathExists(const std::string &P);
/// What a link holds; on Windows with "/" between the parts.
std::error_code readLink(const std::string &P, std::string &Target);
/// Makes P a symbolic link that holds Target.  Windows has to know if that is a
/// directory: it is one if it exists as such, ends in "/" or Directory says so.
std::error_code makeSymbolicLink(const std::string &Target,
                                 const std::string &P, bool Directory = false);
/// True if makeSymbolicLink() failed as this user or this file system may have
/// no links, which are copies then.  Only on Windows.
bool isLinkRefused(std::error_code EC);
/// Copies what is at From, all of it, to take the place of a link to it.
bool copyForLink(ShellState &S, StringRef Name, const std::string &From,
                 const std::string &To);
/// What to say if there is nothing that could be copied.
extern const char NoLinkHere[];
/// A directory, but no link to one.
bool isRealDirectory(const std::string &P);
/// The names in a directory, sorted.
std::error_code listDirectory(const std::string &P, Strings &Names);
std::string baseName(StringRef P);
/// Removes a file, a link or an empty directory, also one that is read-only.
std::error_code removeEntry(const std::string &P);
/// Removes a directory with all that is in it.
std::error_code removeTree(const std::string &P);
/// rename(): what is at To gives way unless it is a directory with files.
/// std::errc::cross_device_link for another file system.
std::error_code moveEntry(const std::string &From, const std::string &To);
/// A new file beside P, to be moved there once it is complete.  Signals that
/// end the program remove it.
FileRef openTemporary(const std::string &P, std::string &Name, std::string *Err,
                      unsigned Umask);
/// Moves New, which is there only for this, to the place of To.  Nothing is
/// left of it if that fails.
std::error_code replaceEntry(const std::string &New, const std::string &To);
/// The path without links.  Of what does not exist, Missing says how much may
/// be missing: nothing, the last part or any part.
enum class MissingParts { None, Last, Any };
std::error_code realPath(const std::string &P, MissingParts Missing,
                         std::string &Out);

/// The way from the directory Dir to To; both are clean absolute paths.
std::string relativePath(StringRef To, StringRef Dir);

/// The directories from where a walk starts to where it is.
class DirectoryChain {
public:
  /// False if P is one of them, which a link makes possible: it has no end
  /// then.
  bool enter(const std::string &P);
  void leave() { Ids.pop_back(); }

private:
  std::vector<llvm::sys::fs::UniqueID> Ids;
};

/// Time for one of the two times of a file.
struct FileTime {
  enum Kind { Now, Keep, Given } K = Now;
  llvm::sys::TimePoint<> T = {};
  FileTime() = default;
  FileTime(Kind K) : K(K) {}
  FileTime(llvm::sys::TimePoint<> T) : K(Given), T(T) {}
};
/// Gives P the owner and the group of another file; false if it has not got
/// both. Only root may give a file away.
bool keepOwner(const std::string &P, const llvm::sys::fs::file_status &St);
/// Gives To the permissions Mode and the lists that say who else may use From
/// (Linux).  FD is From if it is open, or -1.
std::error_code keepMode(const std::string &From, int FD, const std::string &To,
                         unsigned Mode);
std::error_code setFileTimes(const std::string &P, FileTime Access,
                             FileTime Modified, bool Follow = true);

/// Prompts on descriptor 2 and reads the answer from descriptor 0.
bool askUser(ShellState &S, StringRef Question);

/// A date as "date -d" takes it.  Zone is the value of TZ, or null.
bool parseDate(StringRef Text, const std::string *Zone,
               llvm::sys::TimePoint<> &T, std::string *Err);
/// The time of day in a time zone; false if the zone can't be had.
struct ZonedTime {
  std::tm TM = {};
  long Offset = 0; // seconds east of UTC
  std::string Zone;
  uint32_t Nanoseconds = 0;
  std::time_t Seconds = 0;
};
bool zonedTime(llvm::sys::TimePoint<> T, const std::string *Zone, bool UTC,
               ZonedTime &Out);
bool timeOf(const std::tm &TM, const std::string *Zone, std::time_t &Out);
std::string formatTime(StringRef Format, const ZonedTime &T);

std::string gzipCompress(StringRef In, int Level);
/// Takes all members of a gzip file; false with *Err if it is damaged.
bool gzipExpand(StringRef In, std::string &Out, std::string *Err);

int doRm(ShellState &S, const Strings &Args);
int doRmdir(ShellState &S, const Strings &Args);
int doMkdir(ShellState &S, const Strings &Args);
int doCp(ShellState &S, const Strings &Args);
int doMv(ShellState &S, const Strings &Args);
int doLn(ShellState &S, const Strings &Args);
int doInstall(ShellState &S, const Strings &Args);
int doTouch(ShellState &S, const Strings &Args);
int doChmod(ShellState &S, const Strings &Args);
int doChown(ShellState &S, const Strings &Args);
int doDate(ShellState &S, const Strings &Args);
int doFind(ShellState &S, const Strings &Args);
int doXargs(ShellState &S, const Strings &Args);
int doLs(ShellState &S, const Strings &Args);
int doTar(ShellState &S, const Strings &Args);
int doGzip(ShellState &S, const Strings &Args);

} // namespace gmake

#endif
