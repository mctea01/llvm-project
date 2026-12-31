//===- Make.h - GNU make compatible program maintenance ---------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_GMAKE_MAKE_H
#define LLVM_TOOLS_LLVM_GMAKE_MAKE_H

#include "OutputSync.h"
#include "Shell.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/Chrono.h"
#include <condition_variable>
#include <deque>
#include <mutex>
#include <optional>
#include <set>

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
  bool JobsFixed = false;    // by the command line, not MAKEFLAGS
  bool JobsForced = false;   // the same, below a make with a job server
  std::string JobserverAuth; // from the parent make
  bool JobserverPipe = false;
  Strings IncludeDirs;
  Strings Makefiles;
  Strings Goals;
  Strings Assignments; // NAME=value from the command line and MAKEFLAGS
  Strings OldFiles, NewFiles;
  std::string Debug, LongDebug; // as given, for sub-makes
  bool Trace = false;
  bool SymlinkTimes = false; // -L
  double Load = -1;          // -l; below 0: no limit
  std::string Shuffle;       // reverse, or a seed
  enum { SyncNone, SyncLine, SyncTarget, SyncRecurse } Sync = SyncNone;
  bool SyncGiven = false;
  /// If messages of this kind (as in --debug) were asked for.
  bool debug(char Kind) const { return DebugKinds >> (Kind - 'a') & 1; }
  unsigned DebugKinds = 0;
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

struct VarSet : llvm::StringMap<Variable> {
  bool IsCall = false; // only $(0), $(1) ... of $(call)
  size_t Outside = 0;  // for those: the scopes around, without other calls
};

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
  bool Wait = false;    // comes after .WAIT: only once those before it are done
  bool Dropped = false; // it would close a circle
  bool Late = false;    // Name is text for the second expansion
  unsigned Rank = 0;    // with --shuffle
};

/// The prerequisites and recipe of a target; a double-colon target has several.
struct RuleInst {
  std::vector<Dep> Deps;
  RecipeRef Commands;
  std::string Stem;
  bool LateDone = false;
  bool Default = false; // the recipe is that of .DEFAULT
};

struct Target {
  std::string Name;
  std::string Path; // from a vpath search
  std::vector<RuleInst> Rules;
  bool IsTarget = false;
  bool DoubleColon = false;
  bool Phony = false;
  bool Grouped = false; // by "&:": Also has to exist as well
  bool Mentioned = false;
  bool Named = false; // by a pattern rule, so it is not intermediate
  bool Intermediate = false;
  bool Precious = false;      // by the pattern of its rule
  bool Old = false;           // by -o
  bool LowResolution = false; // its time has no parts of a second
  Strings Also;               // made by the same recipe
  std::unique_ptr<VarSet> Vars;
  std::unique_ptr<VarSet> LateVars; // from pattern-specific variables
  Target *Parent = nullptr;         // whose target-specific variables apply
  Target *Outer = nullptr;          // the next one above that has any
  unsigned OuterKnown = 0;

  // Build state.
  enum { New, Active, Waiting, Running, Done } State = New;
  bool Failed = false;
  bool Updated = false;
  bool Remade = false;
  bool SearchedImplicit = false;
  bool Checking = false; // in needIntermediate()
  size_t RuleIndex = 0;
  bool Exists = false, TimeKnown = false;
  llvm::sys::TimePoint<> Time;
  /// Those that wait for this one, and the number of what this one waits for.
  std::vector<Target *> Waiters;
  unsigned Missing = 0;
  unsigned Order = 0; // in which targets were first looked at
  unsigned Goal = 0;  // for which it was first looked at
  bool IsGoal = false;
  /// What needIntermediate() found: of no use for what was made at or after
  /// Fresh, needed for what was made at or before Stale.
  std::optional<llvm::sys::TimePoint<>> Fresh, Stale;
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
  std::shared_ptr<const Strings> Env;
  std::string Shell, Flags;
  Location Loc;
  bool HasToken = false;
  int Status = 0;
  bool Ran = false, Signaled = false;
  bool Question = false;                // -q: there was something to run
  bool PosixFlags = false;              // no -e where errors are ignored
  std::unique_ptr<OutputBuffer> Output; // with -O
  std::string Archive;                  // whose member T is
  /// What .DELETE_ON_ERROR compares with: the time of each file that existed.
  std::map<std::string, llvm::sys::TimePoint<>> Before;
  llvm::thread Thread;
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
  /// Ends the program with an error that has been reported.
  [[noreturn]] void stop();
  /// Messages for the standard output and for standard error.
  void say(const llvm::Twine &M);
  void complain(const llvm::Twine &M);
  void enterDirectory();
  void leaveDirectory();
  /// Where the text of messages, $(info) and $(shell) goes, if it is held
  /// back.
  OutputBuffer *Output = nullptr;
  std::unique_ptr<OutputBuffer> ReadOutput; // while makefiles are read
  std::unique_ptr<OutputBuffer> newOutput();
  void showOutput(OutputBuffer &B);

  //===--- Variables ---===//
  VarSet Globals;
  std::vector<VarSet *> Scopes; // innermost last
  llvm::StringSet<> Expanding;
  Strings CallArgs;
  std::string Expand(StringRef S);
  std::string lookup(StringRef Name);
  Variable *scoped(llvm::StringRef Name, size_t &I);
  Variable *find(StringRef Name);
  std::string valueOf(StringRef Name, Variable &V, size_t Scope);
  std::string reference(StringRef Body);
  std::string function(StringRef Name, StringRef Args);
  std::string shell(StringRef Cmd, bool AllNewlines = true);
  /// The global variable of this name, if the current target may see it.
  Variable *global(StringRef Name);
  VarSet OfTarget; // the outermost scope while a target is expanded
  void define(VarSet &S, StringRef Name, StringRef Op, StringRef Value,
              Origin O, bool Target = false);
  void setGlobal(StringRef Name, StringRef Value, Origin O,
                 bool Recursive = false);
  std::string makeFlags();
  void applyMakeFlags();
  using EnvRef = std::shared_ptr<const Strings>;
  EnvRef exportedEnv(Target *T);
  EnvRef BaseEnv;
  bool BaseEnvValid = false;
  std::string ShellStatus;
  bool InShellEnv = false;
  void pushTarget(Target *T);
  void patternVars(Target *T);
  Target *outerTarget(Target *T);
  unsigned VarEpoch = 1; // changes with target-specific variables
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
  Strings BuiltinVars;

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
  bool NoneIntermediate = false; // .NOTINTERMEDIATE for all
  Strings NotIntermediate;
  bool ExtraPrereqs = false, AllSecondary = false, Posix = false;
  bool ExportAll = false, NotParallel = false, OneShell = false,
       DeleteOnError = false, SecondExpansion = false, SilentAll = false,
       IgnoreAll = false;
  llvm::StringSet<> SilentSet, IgnoreSet, PreciousSet, NotParallelSet;
  /// .SECONDARY: kept, but unlike .PRECIOUS not when their recipe fails.
  llvm::StringSet<> SecondarySet;
  Strings SecondaryPatterns;
  RecipeRef DefaultRecipe;

  Target &target(StringRef Name);
  Target *findTarget(StringRef Name);
  /// Rank: which of the directories it was, or how many there are.
  std::string vpath(StringRef Name, size_t *Rank = nullptr);
  /// True if there is such a file or member of an archive.
  bool exists(StringRef Name);
  void statMember(Target &T, StringRef Lib, StringRef Member);

  //===--- Building ---===//
  /// Brings T up to date, or as far as possible: false if that has to wait for
  /// a recipe.  With one job, it never has to.
  bool update(Target &T, Target *Parent);
  enum class Step { Done, Wait, Started };
  Step updateRule(Target &T, RuleInst &R);
  /// update() of DT for T.  If it is not done, T will wait for it.
  bool updateDep(Target &DT, Target &Parent, Target &T);
  /// True if the missing intermediate file T has to be made for For, which was
  /// made at Made.  What T comes from is brought up to date first.
  bool needIntermediate(Target &T, llvm::sys::TimePoint<> Made, Target &For);
  /// Gives those that wait for T another turn.
  void wake(Target &T);
  /// Goes on until the goals up to N are done.
  bool finishGoals(const std::vector<Target *> &Goals, size_t N);
  /// Messages of --debug, moved in as far as T is from the goal.
  void debug(char Kind, const llvm::Twine &M);
  void shuffle(std::vector<Dep> &Deps);
  bool overloaded();
  void printData();
  std::string overrides();
  void reportGoals(const std::vector<Target *> &Goals, size_t N);
  /// Waits for all recipes that run.
  void waitForJobs();
  /// Ends the program after an interruption.
  [[noreturn]] void endInterrupted();
  bool touch(Target &T);
  void removeIntermediates(const Strings &Goals);
  bool implicitRule(Target &T, unsigned Depth);
  bool patternRule(Target &T, unsigned Depth, StringRef Name);
  void searchImplicit(Target &T);
  void findLibrary(Target &T);
  bool canMake(StringRef Name, unsigned Depth);
  void stat(Target &T);
  bool precious(StringRef Name);
  bool secondary(StringRef Name);
  void lateExpand(Target &T, RuleInst &R);
  Step startJob(Target &T, RuleInst &R);
  void finishTarget(Target &T, bool Ok, bool Remade);
  void echo(const Job &J, const CommandLine &C);
  /// True if the output of a line is held back.
  bool synced(const Job &J, const CommandLine &C) const;
  void deleteOnError(const Job &J);
  /// Without -j, the order of everything is fixed.
  bool oneJob() const;
  /// Runs on a thread; the first line has been echoed by the caller, so that
  /// messages of make come after it.
  void runJob(Job &J);
  void reap(bool Wait);
  int runGoals(const Strings &Goals, bool Report);
  unsigned Chain = 0, IncludeDepth = 0, ExpandDepth = 0;
  void setAutomatic(Target &T, RuleInst &R, VarSet &V);
  std::set<std::pair<unsigned, Target *>> Ready; // for another turn
  unsigned NextOrder = 0, CurGoal = 0, GoalBase = 0;
  unsigned Running = 0;
  bool AnyFailed = false, StopStarting = false, AnyCommands = false,
       NeedsUpdate = false, RemakingMakefiles = false, MakefileFailed = false,
       Quiet = false;      // "-include" does not mind
  unsigned PollTime = 0;   // in ms: what is waited for sends no signal
  unsigned StartedNow = 0; // jobs, since LoadTime
  std::chrono::steady_clock::time_point LoadTime;
  std::map<std::string, std::string> NoRule; // of files makefiles need
  uint32_t ShuffleState = 0;
  bool LoadWarned = false;
  std::vector<bool> GoalStarted;
  std::vector<bool> GoalTold;
  bool GoalDone = false;              // some goal, since the last report
  bool Report = false;                // says what is up to date
  std::set<std::string> BusyArchives; // a member of it is being replaced
  std::vector<std::unique_ptr<VarSet>> PublicSets;
  std::unique_ptr<JobServer> Server;
  std::mutex Mu;
  std::condition_variable CV;
  std::vector<std::unique_ptr<Job>> Finished;
  Strings Intermediates;
};

/// What the big stack is for: chains of prerequisites.
constexpr unsigned MaxChain = sizeof(void *) == 8 ? 200000 : 20000;

Strings splitWords(StringRef S);
Strings lateWords(StringRef S);
std::string replacePercent(StringRef P, StringRef Stem);
/// Appends prerequisites; ".WAIT" marks the one after it.
void addDeps(std::vector<Dep> &To, const Strings &L, bool OrderOnly);
/// Runs one recipe line: in this process if Shell is a POSIX shell, and with
/// "Shell Flags" otherwise.
int runRecipeLine(StringRef Text, const std::string &Shell,
                  const std::string &Flags, const std::string &Cwd,
                  const Strings &Env, const FileRef (&FDs)[3], bool &Signaled);
/// '%' matching: the stem in *Stem.
bool patternMatch(StringRef Pattern, StringRef Name, std::string *Stem);

} // namespace gmake

#endif
