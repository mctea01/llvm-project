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
#include "llvm/Support/thread.h"
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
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

/// New fails if the name exists, also as a link.
enum class OpenMode { Read, Write, New, Append, ReadWrite };
/// umask of this process.
unsigned currentUmask();
/// A new file gets the permissions that Umask leaves, which may be the one of a
/// shell and not that of the process.
FileRef openFile(const std::string &Path, OpenMode M, std::string *Err,
                 unsigned Umask = currentUmask());
/// True if the directory of Path has a list of who may use new files, which
/// counts instead of the umask (Linux).
bool hasListForNew(const std::string &Path);
/// Makes a directory; with Parents also those above it, and it may exist.  With
/// Exact, Umask counts everywhere.
std::error_code makeDirectory(const std::string &Path, bool Parents,
                              unsigned Umask, bool Exact = false);
bool makePipe(FileRef &Read, FileRef &Write);
/// Returns the bytes read, 0 at the end and -1 on an error.
long readFD(int FD, char *Buf, size_t N);
/// Why readFD() failed last in this thread, unless that has been asked before.
/// Whoever takes such a failure for the end of the input leaves it to
/// runCommand() to report it.
std::error_code takeReadError();
std::error_code lastReadError(); // which leaves it there
/// A pipe that nobody reads any more gives std::errc::broken_pipe.
bool writeFD(int FD, StringRef S, std::error_code *EC = nullptr);
/// Writes to the standard output of make.  What fails is not reported at once,
/// but by lostOutput(), once.
void writeOutput(StringRef S);
std::error_code lostOutput();
/// Gives back the last N bytes read; false if FD is no file.
bool unreadFD(int FD, size_t N);
/// Null if this process has no such descriptor.
FileRef stdFile(int N);
#ifndef _WIN32
/// main() calls this before anything is opened.
void noteDescriptors();
/// Those above 2 that this process got, as for "<(...)" of bash.
llvm::ArrayRef<int> inheritedDescriptors();
#endif

/// What a process of a shell is: the shell itself, or a job in the background.
/// All of them run on threads of this process, so they have numbers of their
/// own, and what "kill" sends to one of those comes here.
struct ShellProcess {
  std::atomic<long long> Pid{0};
  std::atomic<int> Signal{0};
  std::atomic<unsigned> Trapped{0}; // one bit for each signal
  std::atomic<long long> Child{0};  // a native program it waits for
  std::atomic<bool> Native{false};  // Pid is the one of that program
  std::atomic<bool> Done{false};
  int Status = 0;

  /// Gives it a number, unless it has one.
  static void identify(const std::shared_ptr<ShellProcess> &P,
                       long long Native = 0);
};
/// The first shell of this process has its number, unless that is reserved.
void reserveProcessNumber();

/// The number of a signal, by name or number; -1 for an unknown one.
int signalNumber(StringRef Name);
StringRef signalName(int N);
/// kill(): also for the numbers of shells.
std::error_code sendSignal(long long Pid, int Signal);

/// From now on SIGINT, SIGTERM and SIGHUP end this process no more; Wake is
/// called on another thread when one of them came.
void watchInterruptions(std::function<void()> Wake);
/// The signal that came, or 0.
int interruption();
/// Ends this process the way the signal would have.
[[noreturn]] void dieOf(int Signal);
/// Programs that are running.
size_t childCount();
void signalChildren(int Signal);
/// Waits for the time or until Stop; false for the latter.  Every signal has
/// it look again.
bool waitUntil(std::chrono::steady_clock::time_point T,
               llvm::function_ref<bool()> Stop);
/// Has waitUntil() look again.
void wakeWaiters();
/// Jobs that this process has to wait for before it ends.
/// Runs Fn on a thread that can go very deep.
int runOnLargeStack(llvm::function_ref<int()> Fn);
/// If this process is no more than a shell with a trap for it, that is all that
/// an interruption does.
bool takeInterruption();
void noteBackground(const std::shared_ptr<ShellProcess> &P);
void finishBackground();
/// Keeps the list for signalChildren().
void noteChild(long long Pid, bool Running);

/// What "ulimit" set: the soft and the hard limit of each resource.
using ProcessLimits = std::map<int, std::pair<uint64_t, uint64_t>>;

/// Runs a native program and waits for it.  FDs are its descriptors 0, 1 and
/// 2 (null: closed); More has those a shell opened besides them, which only
/// POSIX systems pass on.  Returns the exit status, 128+signal (and then sets
/// *Signaled), or -1 with *Err when it cannot be started.  Ignored: the signals
/// that it does not get, a bit for each; also only on POSIX systems.
int runProcess(const std::string &Program, const Strings &Args,
               const Strings &Env, const std::string &Dir,
               const FileRef (&FDs)[3], std::string *Err,
               unsigned Umask = currentUmask(),
               const std::map<int, FileRef> *More = nullptr,
               const std::shared_ptr<ShellProcess> &Shell = nullptr,
               bool *Signaled = nullptr, unsigned Ignored = 0,
               const ProcessLimits *Limits = nullptr);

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
/// True for the name of this program with all its tools, which is none of them.
bool isCollection(StringRef Name);
/// What runs this program as make.
std::string makeCommand();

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
  std::string Body;     // HereDoc
  bool Expand = true;   // HereDoc without a quoted delimiter
  bool Clobber = false; // ">|"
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

/// Parses a script line by line, as a shell reads it: what comes after "exit"
/// need be no script, and an alias counts for the lines after it.
class ShellParser {
public:
  /// Bash: the script is for bash, so what would mean something else here is
  /// an error.
  ShellParser(StringRef Text, bool Bash,
              const std::map<std::string, std::string> *Aliases = nullptr);
  /// The same with a text that More gives line by line, each with its end;
  /// only what the next commands need is asked for.
  ShellParser(std::function<bool(std::string &)> More, bool Bash,
              const std::map<std::string, std::string> *Aliases = nullptr);
  ~ShellParser();
  /// The commands of the next line; null at the end, or with *Err set after a
  /// syntax error.
  NodeRef next(std::string *Err);

private:
  class Impl;
  std::unique_ptr<Impl> I;
};
/// The end of the character, quoted string or expansion that starts at I.
size_t skipQuoted(StringRef S, size_t I);
/// The end of the $(...), ${...}, $((...)) or `...` that starts at I.
size_t skipExpansion(StringRef S, size_t I);
/// The same within double quotes.
size_t skipQuotedExpansion(StringRef S, size_t I);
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
  /// A new shell, with the descriptors of this process.
  ShellState();

  /// Runs a script and returns its exit status.
  int run(StringRef Script);
  /// Runs what descriptor 0 holds.  As POSIX has it, a line is taken only when
  /// its turn comes: the commands read on from there.
  int runInput();
  /// Runs a command with this state's variables, directory and descriptors.
  int runCommand(const Strings &Args);

  const std::string *get(StringRef Name) const;
  /// Does not change a variable that is read only; see Refused.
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
  /// Sleeps; 128 plus the signal that ended it, or 0.
  int sleep(double Seconds);
  /// The signal that ends this shell, or 0.
  int deadly() const;
  /// Sets an option by its letter or its name; false if there is none.
  bool option(StringRef Name, bool On);
  /// Takes the options of sh from I on.
  bool parseOptions(const Strings &Args, size_t &I, bool &Command, bool &Stdin);
  /// Has signals come to traps, also when this process is only a shell.
  void needSignals();

  std::string Cwd;
  std::map<std::string, ShellVar> Vars;
  std::map<std::string, NodeRef> Functions;
  std::map<int, FileRef> FDs;
  Strings Positional;
  std::string Arg0 = "sh";
  int Status = 0;
  /// The running command wrote to a pipe that nobody reads any more, or could
  /// not write for another reason.
  bool Broken = false;
  std::error_code WriteError;
  /// Of this shell only: others run in the same process.
  unsigned Umask = currentUmask();
  ProcessLimits Limits;
  /// What "local" replaced, for each function that is running.
  std::vector<std::map<std::string, std::optional<ShellVar>>> Locals;
  bool ErrExit = false, NoUnset = false, XTrace = false, NoGlob = false,
       NoExec = false, PipeFail = false, AllExport = false, NoClobber = false;
  /// The script is for bash, which is not there.
  bool Bash = false;
  std::map<std::string, std::string> Aliases;
  /// "$$": also in subshells the one of the shell itself.
  long long Pid = 0;
  /// "$!"
  long long LastJob = 0;
  std::shared_ptr<ShellProcess> Process;
  /// The last command was ended by a signal.
  bool Signaled = false;
  bool Refused = false;     // set() met a variable that is read only
  bool Interrupted = false; // its trap for an interruption of make has run
  unsigned Ignored = 0;     // the signals with an empty trap
  unsigned Depth = 0;       // of commands in each other

private:
  friend class Interp;
};

/// Runs Script (as sh -c would) with the given directory, environment and
/// descriptors 0 to 2, and returns its exit status.
int runShellScript(StringRef Script, const std::string &Cwd, const Strings &Env,
                   const FileRef (&FDs)[3], const Strings &Args = {},
                   const Strings &Options = {}, bool Bash = false,
                   bool *Signaled = nullptr);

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
/// Opens a file for reading ("-": descriptor 0, null if that is closed).
FileRef openInput(ShellState &S, StringRef Name, std::string *Err);
/// Reads a whole file ("-": descriptor 0).
bool slurp(ShellState &S, StringRef Name, std::string &Out, std::string *Err);
int doAwk(ShellState &S, const Strings &Args);
int shellMain(const Strings &Args);

} // namespace gmake

#endif
