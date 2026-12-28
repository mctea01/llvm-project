//===- Make.h - GNU make compatible program maintenance ---------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_GMAKE_MAKE_H
#define LLVM_TOOLS_LLVM_GMAKE_MAKE_H

#include "Shell.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/Chrono.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

namespace gmake {

struct MakeOptions {
  bool AlwaysMake = false;   // -B
  bool EnvOverrides = false; // -e
  bool IgnoreErrors = false; // -i
  bool KeepGoing = false;    // -k
  bool DryRun = false;       // -n
  bool Question = false;     // -q
  bool NoRules = false;      // -r
  bool NoVars = false;       // -R
  bool Silent = false;       // -s
  bool Touch = false;        // -t
  bool PrintData = false;    // -p
  int PrintDir = -1;         // -w, --no-print-directory
  bool WarnUndefined = false;
  unsigned Restarts = 0;
  Strings Evals;     // --eval
  unsigned Jobs = 1; // 0: no limit
  bool JobsGiven = false;
  std::string JobserverAuth; // from the parent make
  Strings IncludeDirs;
  Strings Makefiles;
  Strings Goals;
  Strings Assignments; // NAME=value from the command line and MAKEFLAGS
  Strings OldFiles, NewFiles;
  std::string Debug, Sync, Load; // kept for sub-makes only
};

enum class Origin {
  Default,
  Environment,
  File,
  EnvOverride,
  CommandLine,
  Override,
  Automatic
};

struct Variable {
  std::string Value;
  Origin From = Origin::File;
  bool Recursive = true;
  bool Append = false; // target-specific +=
  bool Private = false;
  int Export = -1; // -1: by the default rule
};

using VarSet = llvm::StringMap<Variable>;

struct Location {
  std::string File;
  unsigned Line = 0;
};

struct Recipe {
  Strings Lines;
  std::vector<unsigned> Numbers; // the line of each
  Location Loc;
};
using RecipeRef = std::shared_ptr<Recipe>;

struct Dep {
  std::string Name;
  bool OrderOnly = false;
  std::string Path;     // where it was found, when not at Name
  bool Changed = false; // newer than the target
  bool Extra = false;   // from .EXTRA_PREREQS: not in automatic variables
};

/// The prerequisites and recipe of a target; a double-colon target has several.
struct RuleInst {
  std::vector<Dep> Deps;
  RecipeRef Commands;
  std::string Stem;
  Strings Late; // prerequisites for the second expansion
  bool LateDone = false;
};

struct Target {
  std::string Name;
  std::string Path; // from a vpath search
  std::vector<RuleInst> Rules;
  bool IsTarget = false;
  bool DoubleColon = false;
  bool Phony = false;
  bool Mentioned = false;
  bool Intermediate = false;
  Strings Also; // made by the same recipe
  std::unique_ptr<VarSet> Vars;
  std::unique_ptr<VarSet> LateVars; // from pattern-specific variables
  bool Circular = false;
  Target *Parent = nullptr; // whose target-specific variables apply

  // Build state.
  enum { New, Active, Running, Done } State = New;
  bool Failed = false;
  bool Updated = false;
  bool Remade = false;
  bool SearchedImplicit = false;
  size_t RuleIndex = 0;
  bool Exists = false, TimeKnown = false;
  llvm::sys::TimePoint<> Time;
  unsigned Pass = 0;
};

struct PatternRule {
  Strings Targets;
  Strings Deps, OrderOnly;
  RecipeRef Commands;
  bool Terminal = false; // double colon
  bool Late = false;     // Deps are for the second expansion
  bool InUse = false;
};

struct PatternVar {
  std::string Pattern;
  std::string Name;
  Variable Var;
};

class JobServer;

struct CommandLine {
  std::string Text;
  unsigned Line = 0;
  bool Silent = false, Ignore = false, Always = false;
};

struct Job {
  Target *T;
  std::vector<CommandLine> Lines;
  Strings Env;
  std::string Shell, Flags;
  Location Loc;
  bool HasToken = false;
  int Status = 0;
  bool Ran = false;
};

class Make {
public:
  explicit Make(MakeOptions &O);
  ~Make();
  /// Reads the makefiles; false after an error that was reported.
  bool read();
  /// Brings included makefiles up to date.  True if one changed.
  bool remakeMakefiles();
  std::string whyNoRule(Target &T, std::set<std::string> &Seen);
  int build();

private:
  friend class Expander;
  MakeOptions &Opts;
  std::string Program;
  Strings ProcessEnv;
  std::string Cwd;

  //===--- Diagnostics ---===//
  Location Loc;
  std::string where() const;
  [[noreturn]] void fatal(const llvm::Twine &M, const Location *L = nullptr);
  void warn(const llvm::Twine &M);

  //===--- Variables ---===//
  VarSet Globals;
  std::vector<VarSet *> Scopes; // innermost last
  llvm::StringSet<> Expanding;
  Strings CallArgs;
  std::string Expand(StringRef S);
  std::string lookup(StringRef Name);
  Variable *find(StringRef Name);
  std::string valueOf(StringRef Name, Variable &V, size_t Scope);
  std::string reference(StringRef Body);
  std::string function(StringRef Name, StringRef Args);
  std::string shell(StringRef Cmd);
  void define(VarSet &S, StringRef Name, StringRef Op, StringRef Value,
              Origin O, bool Target = false);
  void setGlobal(StringRef Name, StringRef Value, Origin O,
                 bool Recursive = false);
  std::string makeFlags() const;
  void applyMakeFlags();
  Strings exportedEnv(Target *T);
  Strings BaseEnv;
  bool BaseEnvValid = false;
  std::string ShellStatus;
  bool InShellEnv = false;
  void pushTarget(Target *T);
  std::vector<VarSet *> SavedScopes;

  //===--- Makefiles ---===//
  Strings MakefileList;
  Strings Included;               // to be remade
  std::set<std::string> Required; // those of Included not from "-include"
  std::vector<std::pair<std::string, Location>> MissingIncludes;
  struct ReadState;
  bool readFile(const std::string &Path, bool Optional);
  void eval(StringRef Text, const std::string &File, unsigned Line);
  bool conditional(StringRef Line, ReadState &R);
  bool condValue(StringRef Kind, StringRef Rest);
  bool assignment(StringRef Line, ReadState &R);
  void include(StringRef Names, bool Optional);
  void rule(StringRef Line, ReadState &R);
  void finishRule(ReadState &R);
  void addRule(const Strings &Names, bool Double, bool Grouped,
               const Strings &Deps, const Strings &OrderOnly,
               RecipeRef Commands, StringRef DepText, StringRef StaticStem);
  void specialTarget(StringRef Name, const Strings &Deps);
  Strings splitNames(StringRef S, bool Glob);
  void builtins();

  llvm::StringMap<std::unique_ptr<Target>> Targets;
  std::vector<PatternRule> Patterns;
  std::vector<PatternVar> PatternVars;
  Strings Suffixes;
  bool SuffixRulesDone = false;
  std::map<std::string, RecipeRef> BuiltinSuffixRules;
  void addSuffixRules();
  std::string DefaultGoal;
  std::vector<std::pair<std::string, Strings>> VPaths;
  bool NoDefaultGoal = false;
  bool ExtraPrereqs = false, AllSecondary = false, Posix = false;
  bool ExportAll = false, NotParallel = false, OneShell = false,
       DeleteOnError = false, SecondExpansion = false, SilentAll = false,
       IgnoreAll = false;
  llvm::StringSet<> SilentSet, IgnoreSet, PreciousSet, NotParallelSet;
  Strings PreciousPatterns;
  RecipeRef DefaultRecipe;

  Target &target(StringRef Name);
  Target *findTarget(StringRef Name);
  std::string vpath(StringRef Name);

  //===--- Building ---===//
  /// Advances T as far as possible.  False while something it needs runs.
  bool update(Target &T, Target *Parent);
  bool updateRule(Target &T, RuleInst &R);
  bool implicitRule(Target &T, unsigned Depth);
  void searchImplicit(Target &T);
  void findLibrary(Target &T);
  bool canMake(StringRef Name, unsigned Depth);
  void stat(Target &T);
  bool precious(StringRef Name);
  void lateExpand(Target &T, RuleInst &R);
  bool startJob(Target &T, RuleInst &R);
  void finishTarget(Target &T, bool Ok, bool Remade);
  void echo(const CommandLine &C);
  /// Without -j, the order of everything is fixed.
  bool oneJob() const;
  /// Runs on a thread; the first line has been echoed by the caller, so that
  /// messages of make come after it.
  void runJob(Job &J);
  void reap(bool Wait);
  int runGoals(const Strings &Goals, bool Quiet);
  void setAutomatic(Target &T, RuleInst &R, VarSet &V);
  unsigned Pass = 0;
  unsigned Running = 0;
  unsigned Ended = 0; // recipes that have run
  bool AnyFailed = false, StopStarting = false, AnyCommands = false,
       NeedsUpdate = false, WaitingForToken = false, RemakingMakefiles = false,
       MakefileFailed = false;
  std::map<std::string, std::string> NoRule; // of files makefiles need
  std::map<std::string, bool> GoalStarted;
  std::vector<std::unique_ptr<VarSet>> PublicSets;
  std::unique_ptr<JobServer> Server;
  std::mutex Mu;
  std::condition_variable CV;
  std::vector<std::unique_ptr<Job>> Finished;
  std::vector<std::thread> Threads;
  Strings Intermediates;
};

Strings splitWords(StringRef S);
Strings lateWords(StringRef S);
std::string replacePercent(StringRef P, StringRef Stem);
/// Runs one recipe line: in this process if Shell is a POSIX shell, and with
/// "Shell Flags" otherwise.
int runRecipeLine(StringRef Text, const std::string &Shell,
                  const std::string &Flags, const std::string &Cwd,
                  const Strings &Env, const FileRef (&FDs)[3]);
/// '%' matching: the stem in *Stem.
bool patternMatch(StringRef Pattern, StringRef Name, std::string *Stem);

} // namespace gmake

#endif
