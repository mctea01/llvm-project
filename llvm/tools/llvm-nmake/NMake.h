//===- NMake.h - NMAKE-compatible program maintenance utility ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_NMAKE_NMAKE_H
#define LLVM_TOOLS_LLVM_NMAKE_NMAKE_H

#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Chrono.h"
#include <condition_variable>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace nmake {

using TimePoint = llvm::sys::TimePoint<>;

struct Options {
  bool BuildAll = false;      // /A
  bool BuildIfEqual = false;  // /B
  bool Quiet = false;         // /C
  bool ShowTimes = false;     // /D
  bool EnvOverrides = false;  // /E
  bool ShowIncludes = false;  // /G
  bool IgnoreErrors = false;  // /I
  bool KeepGoing = false;     // /K
  bool NoLogo = false;        // /NOLOGO
  bool DryRun = false;        // /N
  bool PrintDatabase = false; // /P
  bool Question = false;      // /Q
  bool NoPredefined = false;  // /R
  bool Silent = false;        // /S
  bool Touch = false;         // /T
  bool DumpInline = false;    // /U
  bool NoBatch = false;       // /Y
  unsigned Jobs = 1;          // /J
  std::vector<std::string> Makefiles;
  std::vector<std::string> Targets;
  std::vector<std::pair<std::string, std::string>> CmdMacros;
  std::string ProgramPath;

  std::string makeFlags() const;
};

// Diagnostics. fatal() prints the message and exits the process.
void warning(const std::string &Where, unsigned Code, const std::string &Msg);
[[noreturn]] void fatal(const std::string &Where, unsigned Code,
                        const std::string &Msg, int ExitCode = 2);
void error(const std::string &Where, unsigned Code, const std::string &Msg);
extern bool QuietWarnings;

// Definition precedence, lowest first. With /E the environment ranks above
// the makefile.
enum MacroLevel {
  LevelPredefined = 0,
  LevelToolsIni = 1,
  LevelEnvironment = 2,
  LevelMakefile = 3,
  LevelEnvOverride = 4,
  LevelCommand = 5
};

struct Macro {
  std::string Value;
  int Level;
};

// Per-target file macros: $@ $* $** $? $<.
struct FileMacros {
  std::string Target;
  std::vector<std::string> All;
  std::vector<std::string> Newer;
  std::vector<std::string> Inferred;
};

struct InlineFile {
  std::string Name;
  std::vector<std::string> Lines;
  bool Keep = false;
};

struct Command {
  std::string Text;
  std::vector<InlineFile> Inlines;
};

struct Block {
  std::vector<std::string> Deps;
  std::vector<Command> Commands;
  std::string Where;
};

struct Target {
  std::string Name;
  std::vector<Block> Blocks;
  bool DoubleColon = false;
};

struct InferenceRule {
  std::string FromPath, FromExt, ToPath, ToExt;
  bool Batch = false;
  std::vector<Command> Commands;
};

class Makefile {
public:
  explicit Makefile(Options &O) : Opts(O) {}

  void definePredefined();
  void importEnvironment();
  void defineCommandLine();
  void readToolsIni();
  void readFile(const std::string &Path);
  void readText(llvm::StringRef Text, const std::string &Name);

  void setMacro(const std::string &Name, const std::string &Value, int Level);
  void undefMacro(const std::string &Name);
  const Macro *getMacro(llvm::StringRef Name) const;
  std::string expand(llvm::StringRef S, const FileMacros *FM = nullptr,
                     unsigned Depth = 0) const;
  std::string lookup(llvm::StringRef Name, const FileMacros *FM,
                     unsigned Depth) const;

  Target *findTarget(llvm::StringRef Name) const;
  Target &getTarget(llvm::StringRef Name);
  const InferenceRule *findRule(llvm::StringRef Target, std::string *Source,
                                int MaxRank = 1 << 30) const;
  int suffixRank(llvm::StringRef Ext) const;
  void dump() const;

  Options &Opts;
  llvm::StringMap<Macro> Macros;
  std::map<std::string, std::unique_ptr<Target>> Targets;
  std::vector<InferenceRule> Rules;
  std::vector<std::string> Suffixes;
  std::set<std::string> Precious;
  bool IgnoreAll = false;
  bool SilentAll = false;
  std::string FirstTarget;
  std::set<std::string> EnvNames;

private:
  struct CondState {
    bool Active;
    bool Taken;
    bool ParentOn;
  };
  std::vector<CondState> Conds;
  std::vector<std::string> FileStack;
  std::vector<std::pair<Target *, size_t>> CurBlocks;
  int CurRule = -1;
  int DefLevel = LevelMakefile;

  bool active() const { return Conds.empty() || Conds.back().Active; }
  void directive(llvm::StringRef Line, const std::string &Where);
  void macroDefinition(llvm::StringRef Line, size_t Eq,
                       const std::string &Where);
  void dependencyLine(llvm::StringRef Line, size_t Sep,
                      const std::string &Where);
  bool inferenceRuleLine(llvm::StringRef Left, bool Batch,
                         llvm::StringRef Cmd, const std::string &Where);
  void endBlock();
  void addCommand(llvm::StringRef Text, std::vector<InlineFile> Inlines,
                  const std::string &Where);
  long long evalCondition(llvm::StringRef Expr, const std::string &Where);
  std::string findInclude(llvm::StringRef Name, bool Angle) const;
  void specialTarget(llvm::StringRef Name,
                     const std::vector<std::string> &Deps,
                     const std::string &Where);
  std::string resolveDependent(llvm::StringRef Tok) const;
};

// A command ready to run: macros expanded, inline files written.
struct JobCommand {
  std::string Text;
  bool Echo = true;
  bool IgnoreError = false;
  int MaxOk = -1; // -n: exit codes up to n are ignored
  // Inline files, written just before the command runs so commands that
  // reuse a file name each see their own contents. A relative Path is
  // resolved against the job's current directory at that point.
  struct InlineOut {
    std::string Path;
    std::string Content;
    bool Temp = false; // deleted when the job ends (no KEEP)
  };
  std::vector<InlineOut> Inlines;
};

struct Job {
  std::vector<int> Nodes;
  std::vector<JobCommand> Commands;
  // Environment the job starts with; set changes it, and in a serial build
  // the change carries over to later targets.
  std::vector<std::string> Env;
  bool EnvChanged = false;
  std::vector<std::string> TempFiles;
  bool Ok = true;
  std::string Output;
};

class Builder {
public:
  Builder(Makefile &M, Options &O) : MF(M), Opts(O) {}
  int run();

private:
  struct Node {
    std::string Name;
    Target *T = nullptr;
    std::vector<int> Deps;
    std::vector<int> Parents;
    int Pending = 0;
    enum State { New, Visiting, Waiting, Pooled, Running, Done, Failed } St =
        New;
    const InferenceRule *Rule = nullptr;
    std::string Inferred;
    bool Top = false;
    bool Rebuilt = false;
    bool Exists = false;
    TimePoint Time;
  };

  int resolve(const std::string &Name, const std::string &From);
  void evaluate(int N);
  void finish(int N, bool Ok, bool Rebuilt);
  bool deferForBatches(int N);
  bool outOfDate(Node &Nd, const std::vector<int> &Deps,
                 std::vector<std::string> &Newer);
  void addCommands(Job &J, const std::vector<Command> &Cmds, FileMacros &FM);
  void startJob(std::unique_ptr<Job> J);
  void flushBatches();
  void runJob(Job &J);
  void worker();
  void complete(Job &J);
  bool touch(const std::string &Name);
  std::vector<std::string> buildEnvironment() const;

  Makefile &MF;
  Options &Opts;
  std::vector<Node> Nodes;
  std::map<std::string, int> NodeIndex;
  std::deque<int> Ready;
  std::map<const InferenceRule *, std::vector<int>> Pools;
  std::vector<std::string> Env;
  std::vector<std::string> SessionTemps;
  std::string Cwd;

  std::mutex Mu;
  std::condition_variable WorkCV, DoneCV;
  std::deque<std::unique_ptr<Job>> Queue;
  std::deque<std::unique_ptr<Job>> Finished;
  unsigned Running = 0;
  bool Stopping = false;
  bool Shutdown = false;
  bool AnyFailed = false;
  bool AnyOutOfDate = false;
};

// Helpers shared by the parser and the builder.
std::string targetKey(llvm::StringRef Name);
std::vector<std::string> splitWords(llvm::StringRef S);
std::string unquote(llvm::StringRef S);
std::optional<TimePoint> fileTime(llvm::StringRef Path);
bool fileExists(llvm::StringRef Path);
std::string fileModifier(llvm::StringRef Name, char Mod);
std::string extensionOf(llvm::StringRef Name);
// End of the inline-file name that starts at Start (just after "<<"). A
// quoted name runs to its closing quote.
size_t inlineNameEnd(llvm::StringRef S, size_t Start);
bool equalsPath(llvm::StringRef A, llvm::StringRef B);
std::vector<std::string> environmentStrings();
// Run a command line through the system shell (cmd.exe on Windows, /bin/sh
// elsewhere) in directory Dir with environment Env (empty: inherit). Output
// goes to OutFile when it is not empty. Returns the exit code, or -1 when the
// shell could not be started.
int runShell(const std::string &Cmd, const std::string &Dir,
             const std::vector<std::string> &Env, const std::string &OutFile);
std::string tempFile(llvm::StringRef Prefix, llvm::StringRef Suffix);

} // namespace nmake

#endif
