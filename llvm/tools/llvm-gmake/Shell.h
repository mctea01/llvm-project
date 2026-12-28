//===- Shell.h - In-process POSIX shell and utilities -----------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A POSIX shell interpreter that runs inside the calling process.  Every shell
// (and every subshell, pipeline stage and command substitution) is a ShellState
// with its own working directory, variables and descriptors, so several of
// them can run on different threads at once and no fork() is needed.  The
// usual utilities (cp, sed, install, tar, ...) are applets that work on such a
// state; anything else is started as a native process.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_GMAKE_SHELL_H
#define LLVM_TOOLS_LLVM_GMAKE_SHELL_H

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/ErrorOr.h"
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace gmake {

using llvm::StringRef;
using Strings = std::vector<std::string>;

//===----------------------------------------------------------------------===//
// System.cpp: descriptors, processes, paths.
//===----------------------------------------------------------------------===//

/// An open descriptor, closed with its last user.
class File {
public:
  explicit File(int FD, bool Owned = true) : FD(FD), Owned(Owned) {}
  ~File();
  File(const File &) = delete;
  File &operator=(const File &) = delete;
  int fd() const { return FD; }

private:
  int FD;
  bool Owned;
};
using FileRef = std::shared_ptr<File>;

enum class OpenMode { Read, Write, Append, ReadWrite };
/// umask of this process.
unsigned currentUmask();
/// A new file gets the permissions that Umask leaves, which may be the one of a
/// shell and not that of the process.
FileRef openFile(const std::string &Path, OpenMode M, std::string *Err,
                 unsigned Umask = currentUmask());
/// Makes a directory; with Parents also those above it, and it may exist.
std::error_code makeDirectory(const std::string &Path, bool Parents,
                              unsigned Umask);
bool makePipe(FileRef &Read, FileRef &Write);
/// Returns the bytes read, 0 at the end and -1 on an error.
long readFD(int FD, char *Buf, size_t N);
bool writeFD(int FD, StringRef S);
FileRef stdFile(int N);

/// Runs a native program and waits for it.  FDs are its descriptors 0, 1 and
/// 2 (null: closed).  Returns the exit status, 128+signal, or -1 with *Err
/// when it cannot be started.
int runProcess(const std::string &Program, const Strings &Args,
               const Strings &Env, const std::string &Dir,
               const FileRef (&FDs)[3], std::string *Err,
               unsigned Umask = currentUmask());

/// The character at I of a UTF-8 string; I moves behind it.  A byte that is
/// no UTF-8 is a character of its own.
unsigned nextChar(StringRef S, size_t &I);
/// Text as UTF-8.  On Windows it may come in UTF-16 (PowerShell) or in a code
/// page like Big5, in which a character can end in a backslash.
std::string decodeText(StringRef T, bool Console);
llvm::ErrorOr<std::string> readText(const std::string &Path);

bool isAbsolute(StringRef P);
std::string joinPath(StringRef Dir, StringRef P);
/// Removes "." and ".." lexically and uses '/' as the separator.
std::string cleanPath(StringRef P);
/// The directories in a list like PATH.  On Windows both ';' and ':' separate
/// them, as such a list may come from cmd.exe, from MSYS2 or from a script.
llvm::SmallVector<StringRef, 0> splitPathList(StringRef V);
#ifdef _WIN32
/// "/c/x" (also "/cygdrive/c/x", "/mnt/c/x") as "C:/x", and "/tmp".
std::string nativePath(StringRef P);
/// "C:\\x" as "C:/x", so that a recipe can use it without quotes; anything else
/// as it is.
std::string slashPath(StringRef V);
/// The name under which make looks for a target: one for "/c/x", "c:/x" and
/// "C:/x", and one for every case of a file name.
std::string pathKey(StringRef P);
/// "C:\\a;C:\\b" as "/c/a:/c/b", which is what shell scripts expect, and back.
std::string unixPathList(StringRef V);
std::string nativePathList(StringRef V);
#endif
/// Finds a command: Path is the value of PATH.  Empty if there is none.
std::string findProgram(StringRef Name, StringRef Path, StringRef Cwd);
Strings environment();
/// The name of an environment variable, as it is compared on this system.
std::string envKey(StringRef Name);
std::string selfPath();
extern std::string SelfArgv0;

//===----------------------------------------------------------------------===//
// ShellParser.cpp
//===----------------------------------------------------------------------===//

struct Word {
  std::string Raw; // as written, with its quotes
};

struct Redirect {
  int FD = -1;
  enum Kind { In, Out, Append, InOut, DupIn, DupOut, HereDoc } K = In;
  Word Target;
  std::string Body;   // HereDoc
  bool Expand = true; // HereDoc without a quoted delimiter
};

struct Node;
using NodeRef = std::shared_ptr<Node>;

struct CaseItem {
  std::vector<Word> Patterns;
  NodeRef Body;
  bool FallThrough = false;
};

struct Node {
  enum Kind {
    Simple,
    Pipeline, // Kids; Negate
    And,      // Kids[0] && Kids[1]
    Or,
    List,     // Kids in sequence; Background[i]
    Group,    // { Kids[0]; }
    Subshell, // ( Kids[0] )
    If,       // Kids: cond, then, [cond, then]..., [else]
    While,    // Kids: cond, body
    Until,
    For,      // Name, Words, HasIn, Kids[0]
    Case,     // Words[0], Items
    Function, // Name, Kids[0]
  } K;
  explicit Node(Kind K) : K(K) {}
  std::vector<NodeRef> Kids;
  std::vector<bool> Background;
  std::vector<Word> Words;
  std::vector<std::pair<std::string, Word>> Assigns;
  std::vector<Redirect> Redirs;
  std::vector<CaseItem> Items;
  std::string Name;
  bool HasIn = false;
  bool HasElse = false;
  bool Negate = false;
  unsigned Line = 0;
};

/// Parses a script.  Returns null and sets *Err on a syntax error.
NodeRef parseShell(StringRef Text, std::string *Err);
/// The end of the $(...), ${...}, $((...)) or `...` that starts at I.
size_t skipExpansion(StringRef S, size_t I);
bool isName(StringRef S);

//===----------------------------------------------------------------------===//
// Shell.cpp
//===----------------------------------------------------------------------===//

struct ShellVar {
  std::string Value;
  bool Exported = false;
  bool ReadOnly = false;
  bool Set = true;
};

class ShellState {
public:
  ShellState();

  /// Runs a script and returns its exit status.
  int run(StringRef Script);
  /// Runs a command with this state's variables, directory and descriptors.
  int runCommand(const Strings &Args);

  const std::string *get(StringRef Name) const;
  void set(StringRef Name, StringRef Value, int Export = -1);
  std::string path(StringRef P) const { return joinPath(Cwd, P); }
  /// Opens a file; /dev/stdin, /dev/stdout, /dev/stderr and /dev/fd/N are the
  /// descriptors of this shell, not those of the process.
  FileRef open(StringRef P, OpenMode M, std::string *Err) const;
  Strings envStrings() const;
  void importEnvironment(const Strings &Env);

  void out(StringRef S);
  void err(StringRef S);
  /// Reports "name: message" on descriptor 2 and returns 1.
  int fail(StringRef Name, StringRef Message, int RC = 1);

  std::string Cwd;
  std::map<std::string, ShellVar> Vars;
  std::map<std::string, NodeRef> Functions;
  std::map<int, FileRef> FDs;
  Strings Positional;
  std::string Arg0 = "sh";
  int Status = 0;
  /// Of this shell only: others run in the same process.
  unsigned Umask = currentUmask();
  /// What "local" replaced, for each function that is running.
  std::vector<std::map<std::string, std::optional<ShellVar>>> Locals;
  bool ErrExit = false, NoUnset = false, XTrace = false, NoGlob = false,
       NoExec = false;

private:
  friend class Interp;
};

/// Runs Script (as sh -c would) with the given directory, environment and
/// descriptors 0 to 2, and returns its exit status.
int runShellScript(StringRef Script, const std::string &Cwd, const Strings &Env,
                   const FileRef (&FDs)[3], const Strings &Args = {},
                   StringRef Flags = "");

/// fnmatch(): '*' and '?' match '/' unless PathName is set.  A backslash
/// quotes the next character.
bool globMatch(StringRef Pattern, StringRef S);
/// Pathname expansion, sorted; empty if nothing matches.
Strings globPaths(StringRef Pattern, const std::string &Cwd);
bool hasGlob(StringRef S);

//===----------------------------------------------------------------------===//
// Applets
//===----------------------------------------------------------------------===//

using Applet = int (*)(ShellState &S, const Strings &Args);
/// Null if there is no such applet.
Applet findApplet(StringRef Name);
Strings appletNames();
void registerFileApplets(llvm::StringMap<Applet> &M);
void registerTextApplets(llvm::StringMap<Applet> &M);
/// Applies a mode as chmod takes it; Umask is for clauses that name nobody.
bool parseMode(StringRef M, unsigned Old, bool Dir, unsigned &Mode,
               unsigned Umask);
int evalTest(ShellState &S, const Strings &Args, StringRef Name);
/// Reads a whole file ("-": descriptor 0).
bool slurp(ShellState &S, StringRef Name, std::string &Out, std::string *Err);
int doAwk(ShellState &S, const Strings &Args);
int shellMain(const Strings &Args);

} // namespace gmake

#endif
