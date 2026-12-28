//===- Builder.cpp - Bringing targets up to date --------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "JobServer.h"
#include "Make.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#include <functional>

using namespace llvm;
namespace fs = llvm::sys::fs;

namespace gmake {

Make::~Make() {
  for (std::thread &T : Threads)
    T.join();
}

//===----------------------------------------------------------------------===//
// Files
//===----------------------------------------------------------------------===//

std::string Make::vpath(StringRef Name) {
  if (isAbsolute(Name))
    return "";
  for (const auto &V : VPaths)
    if (patternMatch(V.first, Name, nullptr))
      for (const std::string &D : V.second)
        if (fs::exists(joinPath(Cwd, joinPath(D, Name))))
          return joinPath(D, Name);
  if (Globals.count("VPATH")) {
    std::string P = lookup("VPATH");
    for (const std::string &W : splitWords(P)) {
      for (StringRef D : splitPathList(W))
        if (!D.empty() && fs::exists(joinPath(Cwd, joinPath(D, Name))))
          return joinPath(D, Name);
    }
  }
  return "";
}

bool Make::precious(StringRef Name) {
  return PreciousSet.count(Name) ||
         llvm::any_of(PreciousPatterns, [&](const std::string &P) {
           return patternMatch(P, Name, nullptr);
         });
}

/// A prerequisite -lNAME is a library, by the patterns in .LIBPATTERNS.
void Make::findLibrary(Target &T) {
  Strings Dirs = {""};
#ifndef _WIN32
  Dirs.push_back("/lib");
  Dirs.push_back("/usr/lib");
#endif
  for (const std::string &P : splitWords(lookup(".LIBPATTERNS"))) {
    std::string N = replacePercent(P, StringRef(T.Name).drop_front(2));
    std::string V = vpath(N);
    for (const std::string &D : Dirs) {
      std::string F = D.empty() ? N : D + "/" + N;
      fs::file_status St;
      if (D.empty() && !V.empty() && !fs::exists(joinPath(Cwd, N)))
        F = V;
      if (fs::status(joinPath(Cwd, F), St))
        continue;
      T.Path = F;
      T.Exists = true;
      T.Time = St.getLastModificationTime();
      return;
    }
  }
}

static StringRef plainName(StringRef S) {
  while (S.consume_front("./"))
    S = S.ltrim('/');
  return S;
}

void Make::stat(Target &T) {
  if (T.TimeKnown)
    return;
  T.TimeKnown = true;
  if (T.Phony) {
    T.Exists = false;
    return;
  }
  fs::file_status St;
  T.Exists = !fs::status(joinPath(Cwd, T.Name), St);
  if (!T.Exists && (!VPaths.empty() || Globals.count("VPATH"))) {
    std::string P = vpath(T.Name);
    if (!P.empty() && !fs::status(joinPath(Cwd, P), St)) {
      T.Path = P;
      T.Exists = true;
    }
  }
  if (!T.Exists && !T.IsTarget && StringRef(T.Name).starts_with("-l"))
    findLibrary(T);
  else if (T.Exists)
    T.Time = St.getLastModificationTime();
  auto Named = [&](const Strings &L) {
    return llvm::any_of(L, [&](const std::string &N) {
      return plainName(N) == T.Name || plainName(N) == plainName(T.Path);
    });
  };
  if (Named(Opts.OldFiles)) {
    T.Exists = true;
    T.Time = sys::TimePoint<>();
  } else if (Named(Opts.NewFiles) && !(RemakingMakefiles && Opts.Restarts)) {
    T.Exists = true;
    T.Time = sys::TimePoint<>::max();
  }
}

//===----------------------------------------------------------------------===//
// Implicit rules
//===----------------------------------------------------------------------===//

bool Make::canMake(StringRef Name, unsigned Depth) {
  Target *T = findTarget(Name);
  if (T && (T->IsTarget || T->Phony))
    return true;
  if (fs::exists(joinPath(Cwd, Name)) || !vpath(Name).empty())
    return true;
  if (Depth >= 5)
    return false;
  Target &N = target(Name);
  return implicitRule(N, Depth + 1);
}

void Make::searchImplicit(Target &T) {
  if (T.SearchedImplicit)
    return;
  T.SearchedImplicit = true;
  if (!T.Phony && !T.DoubleColon &&
      llvm::none_of(T.Rules,
                    [](const RuleInst &R) { return bool(R.Commands); }))
    implicitRule(T, 0);
}

bool Make::implicitRule(Target &T, unsigned Depth) {
  struct Candidate {
    PatternRule *P;
    std::string Stem, Dir;
    size_t Len;
  };
  std::vector<Candidate> C;
  StringRef Name = T.Name;
  size_t Slash = Name.rfind('/');
  StringRef Dir = Slash == StringRef::npos ? "" : Name.take_front(Slash + 1);
  StringRef Base = Name.drop_front(Dir.size());
  bool Specific = false;
  for (PatternRule &P : Patterns) {
    if (P.InUse)
      continue;
    for (const std::string &Tg : P.Targets) {
      std::string Stem;
      bool WithDir = StringRef(Tg).contains('/');
      if (!patternMatch(Tg, WithDir ? Name : Base, &Stem) || Stem.empty())
        continue;
      C.push_back({&P, Stem, WithDir ? "" : Dir.str(), Stem.size()});
      Specific |= Tg != "%";
      break;
    }
  }
  if (C.empty())
    return false;
  // A match-anything rule does not apply where a specific pattern does, nor
  // to chains, unless it is terminal.
  llvm::erase_if(C, [&](const Candidate &X) {
    return is_contained(X.P->Targets, "%") && !X.P->Terminal &&
           (Specific || Depth > 0);
  });
  std::stable_sort(
      C.begin(), C.end(),
      [](const Candidate &A, const Candidate &B) { return A.Len < B.Len; });
  auto DepsOf = [&](const Candidate &X, const Strings &L) {
    Strings R;
    for (const std::string &D : L) {
      size_t P = D.find('%');
      if (P == std::string::npos) {
        R.push_back(D);
        continue;
      }
      R.push_back(X.Dir + D.substr(0, P) + X.Stem + D.substr(P + 1));
    }
    return R;
  };
  for (int Chain = 0; Chain < 2; ++Chain) {
    for (const Candidate &X : C) {
      if (Chain && X.P->Terminal)
        continue;
      std::string FullStem = X.Dir + X.Stem;
      bool Late = X.P->Late;
      Strings Deps, Order = DepsOf(X, X.P->OrderOnly);
      if (Late) {
        VarSet A;
        RuleInst Tmp;
        if (!T.Rules.empty())
          Tmp.Deps = T.Rules[0].Deps;
        Tmp.Stem = FullStem;
        setAutomatic(T, Tmp, A);
        pushTarget(&T);
        Scopes.push_back(&A);
        bool Bar = false;
        for (const std::string &D : X.P->Deps) {
          bool Percent = D.find('%') != std::string::npos;
          std::string Text = Expand(replacePercent(D, X.Stem));
          for (StringRef Rest = Text;;) {
            auto [Here, After] = Rest.split('|');
            for (std::string &N : splitNames(Here, true))
              (Bar ? Order : Deps)
                  .push_back(Percent ? X.Dir + N : std::move(N));
            if (Here.size() == Rest.size())
              break;
            Bar = true;
            Rest = After;
          }
        }
        Scopes = std::move(SavedScopes);
      } else {
        Deps = DepsOf(X, X.P->Deps);
      }
      bool Ok = true, Inter = false;
      X.P->InUse = true;
      Strings InterNames;
      for (const std::string &D : Deps) {
        Target *DT = findTarget(D);
        bool There = (DT && (DT->Mentioned || DT->IsTarget)) ||
                     fs::exists(joinPath(Cwd, D)) || !vpath(D).empty();
        if (There)
          continue;
        if (!Chain || !canMake(D, Depth)) {
          Ok = false;
          break;
        }
        Inter = true;
        InterNames.push_back(D);
      }
      X.P->InUse = false;
      if (!Ok)
        continue;
      (void)Inter;
      for (const std::string &D : InterNames) {
        Target &I = target(D);
        if (!I.Mentioned)
          I.Intermediate = true;
      }
      if (T.Rules.empty())
        T.Rules.emplace_back();
      RuleInst &R = T.Rules[0];
      std::vector<Dep> NewDeps;
      for (const std::string &D : Deps)
        NewDeps.push_back({D, false, D, false});
      for (const std::string &D : Order)
        NewDeps.push_back({D, true, D, false});
      NewDeps.insert(NewDeps.end(), R.Deps.begin(), R.Deps.end());
      R.Deps = std::move(NewDeps);
      R.Commands = X.P->Commands;
      R.Stem = FullStem;
      T.IsTarget = true;
      // The other targets of the rule are made with this one.
      if (X.P->Targets.size() > 1)
        for (const std::string &Tg : X.P->Targets) {
          std::string N = DepsOf(X, {Tg})[0];
          if (N == T.Name)
            continue;
          T.Also.push_back(N);
          Target &A = target(N);
          A.Intermediate &= T.Intermediate;
          // What they need themselves comes first as well.
          for (const RuleInst &AR : A.Rules)
            for (Dep D : AR.Deps) {
              D.Extra = true;
              T.Rules[0].Deps.push_back(D);
            }
        }
      return true;
    }
  }
  return false;
}

//===----------------------------------------------------------------------===//
// Variables of a target
//===----------------------------------------------------------------------===//

void Make::pushTarget(Target *T) {
  SavedScopes = Scopes;
  Scopes.clear();
  std::vector<VarSet *> L; // innermost first
  for (Target *X = T; X; X = X->Parent) {
    if (!X->Vars)
      X->Vars = std::make_unique<VarSet>();
    if (!X->LateVars) {
      X->LateVars = std::make_unique<VarSet>();
      // Shorter stems are more specific and win.
      std::vector<std::pair<size_t, PatternVar *>> M;
      for (PatternVar &P : PatternVars) {
        std::string Stem;
        if (patternMatch(P.Pattern, X->Name, &Stem))
          M.push_back({Stem.size(), &P});
      }
      std::stable_sort(M.begin(), M.end(),
                       [](auto &A, auto &B) { return A.first > B.first; });
      for (auto &P : M) {
        Variable V = P.second->Var;
        auto It = X->LateVars->find(P.second->Name);
        if (It != X->LateVars->end() && It->second.From == Origin::Override &&
            V.From != Origin::Override)
          continue;
        if (V.Append && It != X->LateVars->end()) {
          V.From = std::max(V.From, It->second.From);
          V.Value = It->second.Value + " " + V.Value;
          V.Append = It->second.Append;
        }
        (*X->LateVars)[P.second->Name] = V;
      }
    }
    if (X == T) {
      L.push_back(X->Vars.get());
      L.push_back(X->LateVars.get());
      continue;
    }
    // Private variables stay with their target.
    auto Shared = [&](VarSet &S) {
      if (llvm::none_of(S, [](auto &E) { return E.second.Private; })) {
        L.push_back(&S);
        return;
      }
      auto Copy = std::make_unique<VarSet>();
      for (auto &E : S)
        if (!E.second.Private)
          (*Copy)[E.first()] = E.second;
      L.push_back(Copy.get());
      PublicSets.push_back(std::move(Copy));
    };
    Shared(*X->Vars);
    Shared(*X->LateVars);
  }
  Scopes.assign(L.rbegin(), L.rend());
}

void Make::setAutomatic(Target &T, RuleInst &R, VarSet &V) {
  auto Set = [&](StringRef N, const std::string &Value) {
    Variable X;
    X.Value = Value;
    X.Recursive = false;
    X.From = Origin::Automatic;
    V[N] = X;
    std::string D, F;
    for (const std::string &W : splitWords(Value)) {
      size_t S = W.rfind('/');
      if (!F.empty()) {
        D += ' ';
        F += ' ';
      }
      D += S == std::string::npos ? "." : S == 0 ? "/" : W.substr(0, S);
      F += S == std::string::npos ? W : W.substr(S + 1);
    }
    X.Value = D;
    V[(N + "D").str()] = X;
    X.Value = F;
    V[(N + "F").str()] = X;
  };
  std::string All, Unique, Newer, Order, First;
  StringSet<> Seen;
  for (const Dep &D : R.Deps) {
    if (D.Extra)
      continue;
    std::string P = D.Path;
    if (Target *DT = findTarget(D.Name))
      P = DT->Path;
    if (D.OrderOnly) {
      if (llvm::none_of(R.Deps,
                        [&](const Dep &E) {
                          return !E.OrderOnly && !E.Extra && E.Name == D.Name;
                        }) &&
          Seen.insert("|" + P).second)
        Order += (Order.empty() ? "" : " ") + P;
      continue;
    }
    if (First.empty())
      First = P;
    All += (All.empty() ? "" : " ") + P;
#ifdef _WIN32
    if (Seen.insert(pathKey(P)).second) {
#else
    if (Seen.insert(P).second) {
#endif
      Unique += (Unique.empty() ? "" : " ") + P;
      if (D.Changed)
        Newer += (Newer.empty() ? "" : " ") + P;
    }
  }
  std::string Stem = R.Stem;
  if (Stem.empty())
    for (const std::string &S : Suffixes)
      if (StringRef(T.Name).ends_with(S) && T.Name.size() > S.size()) {
        Stem = StringRef(T.Name).drop_back(S.size()).str();
        break;
      }
  Set("@", T.Path);
  Set("<", First);
  Set("^", Unique);
  Set("+", All);
  Set("?", Newer);
  Set("|", Order);
  Set("*", Stem);
  Set("%", "");
}

void Make::lateExpand(Target &T, RuleInst &R) {
  if (R.LateDone)
    return;
  R.LateDone = true;
  if (ExtraPrereqs && T.IsTarget) {
    pushTarget(&T);
    Strings Extra = splitNames(lookup(".EXTRA_PREREQS"), true);
    Scopes = std::move(SavedScopes);
    // They do not depend on themselves or on each other.
    if (!is_contained(Extra, T.Name))
      for (const std::string &N : Extra)
        R.Deps.push_back({N, false, N, false, true});
  }
  if (R.Late.empty())
    return;
  VarSet A;
  setAutomatic(T, R, A);
  pushTarget(&T);
  Scopes.push_back(&A);
  bool Order = false;
  for (const std::string &L : R.Late)
    for (const std::string &W : splitNames(Expand(L), true)) {
      SmallVector<StringRef, 2> Parts;
      StringRef(W).split(Parts, '|');
      for (size_t I = 0; I < Parts.size(); ++I) {
        Order |= I > 0;
        if (!Parts[I].empty())
          R.Deps.push_back({Parts[I].str(), Order, Parts[I].str(), false});
      }
    }
  Scopes = std::move(SavedScopes);
}

std::string Make::makeFlags() const {
  std::string L = Opts.Debug;
  auto Flag = [&](bool On, char C) {
    if (On)
      L += C;
  };
  Flag(Opts.AlwaysMake, 'B');
  Flag(Opts.EnvOverrides, 'e');
  Flag(Opts.IgnoreErrors, 'i');
  Flag(Opts.KeepGoing, 'k');
  Flag(Opts.DryRun, 'n');
  Flag(Opts.Question, 'q');
  Flag(Opts.NoRules, 'r');
  Flag(Opts.NoVars, 'R');
  Flag(Opts.Silent, 's');
  Flag(Opts.Touch, 't');
  Flag(Opts.PrintDir == 1, 'w');
  for (const std::string &D : Opts.IncludeDirs)
    L += " -I" + D;
  if (Server && Server->active())
    L += " -j" + (Opts.Jobs ? std::to_string(Opts.Jobs) : "") +
         " --jobserver-auth=" + Server->auth();
  else if (Opts.JobsGiven && Opts.Jobs != 1)
    L += " -j" + (Opts.Jobs ? std::to_string(Opts.Jobs) : "");
  L += Opts.Load + Opts.Sync;
  if (Opts.PrintDir == 0)
    L += " --no-print-directory";
  for (const std::string &E : Opts.Evals) {
    L += " --eval=";
    for (char C : E) {
      if (C == ' ' || C == '\t' || C == '\\')
        L += '\\';
      L += C;
      if (C == '$')
        L += '$';
    }
  }
  if (Opts.WarnUndefined)
    L += " --warn-undefined-variables";
  if (!Opts.Assignments.empty()) {
    L += " --";
    for (const std::string &A : Opts.Assignments) {
      L += ' ';
      for (char C : A) {
        if (C == ' ' || C == '\t' || C == '\\')
          L += '\\';
        L += C;
        if (C == '$')
          L += '$';
      }
    }
  }
  return L;
}

Strings Make::exportedEnv(Target *T) {
  auto Exported = [&](StringRef N, const Variable &V) {
    if (V.Export == 0 || V.From == Origin::Automatic)
      return false;
    if (V.Export == 1)
      return true;
    if (V.From == Origin::CommandLine || V.From == Origin::Environment ||
        V.From == Origin::EnvOverride)
      return true;
    return ExportAll && V.From != Origin::Default && isName(N);
  };
  auto Collect = [&](std::map<std::string, std::string> &M) {
    for (const auto &G : Globals)
      if (G.first() != "MAKEOVERRIDES" && G.first() != "MAKELEVEL" &&
          Exported(G.first(), G.second))
        M[G.first().str()] = "";
    for (auto &E : M) {
      if (!InShellEnv || !Expanding.count(E.first)) {
        E.second = lookup(E.first);
#ifdef _WIN32
        // Programs get what came from outside with its backslashes.
        auto G = Globals.find(E.first);
        if (G != Globals.end() && (G->second.From == Origin::Environment ||
                                   G->second.From == Origin::EnvOverride))
          for (const std::string &P : ProcessEnv) {
            auto [N, V] = StringRef(P).split('=');
            if (envKey(N) == envKey(E.first) && slashPath(V) == E.second)
              E.second = V.str();
          }
#endif
        continue;
      }
      // $(shell) in the value of an exported variable sees the value that
      // came from outside.
      for (const std::string &P : ProcessEnv)
        if (StringRef(P).starts_with(E.first + "="))
          E.second = P.substr(E.first.size() + 1);
    }
  };
  bool Special = false;
  for (VarSet *S : Scopes)
    for (const auto &E : *S)
      if (E.second.From != Origin::Automatic) {
        auto G = Globals.find(E.first());
        Special |= E.second.Export == 1 ||
                   (G != Globals.end() && Exported(E.first(), G->second));
      }
  if (BaseEnvValid && !Special)
    return BaseEnv;
  std::map<std::string, std::string> M;
  if (Special) {
    for (VarSet *S : Scopes)
      for (const auto &E : *S)
        if (E.second.Export == 1)
          M[E.first().str()] = "";
  }
  Collect(M);
  unsigned Level = 0;
  StringRef(Globals["MAKELEVEL"].Value).getAsInteger(10, Level);
  M["MAKELEVEL"] = std::to_string(Level + 1);
  M["MAKEFLAGS"] = makeFlags();
  if (!M.count("SHELL"))
    for (const std::string &E : ProcessEnv)
      if (StringRef(E).starts_with("SHELL="))
        M["SHELL"] = E.substr(6);
  Strings Out;
  for (auto &E : M)
    Out.push_back(E.first + "=" + E.second);
  if (!Special) {
    BaseEnv = Out;
    BaseEnvValid = true;
  }
  return Out;
}

//===----------------------------------------------------------------------===//
// Update
//===----------------------------------------------------------------------===//

void Make::finishTarget(Target &T, bool Ok, bool Remade) {
  T.State = Target::Done;
  T.Failed |= !Ok;
  T.Remade |= Remade;
  if (Remade) {
    T.TimeKnown = false;
    T.Path = T.Name;
    stat(T);
  } else {
    stat(T);
  }
  if (!Ok)
    AnyFailed = true;
  for (const std::string &N : T.Also) {
    Target &A = target(N);
    if (A.State == Target::Done)
      continue;
    A.State = Target::Done;
    A.Failed = T.Failed;
    A.Remade = T.Remade;
    A.Updated = T.Updated;
    A.TimeKnown = false;
    stat(A);
  }
}

bool Make::update(Target &T, Target *Parent) {
  if (T.State == Target::Done)
    return true;
  if (T.State == Target::Running)
    return false;
  if (T.State == Target::Active) {
    outs().flush();
    errs() << Program << ": Circular " << (Parent ? Parent->Name : "?")
           << " <- " << T.Name << " dependency dropped.\n";
    T.Circular = true;
    return true;
  }
  if (T.Pass == Pass)
    return false;
  T.Pass = Pass;
  if (!T.Parent && Parent)
    T.Parent = Parent;
  for (const std::string &N : T.Also)
    if (Target *A = findTarget(N); A && A->State == Target::Running)
      return false;
  T.State = Target::Active;
  if (!T.SearchedImplicit) {
    searchImplicit(T);
    bool HasRecipe = llvm::any_of(
        T.Rules, [](const RuleInst &R) { return bool(R.Commands); });
    if (T.Rules.empty() || (!HasRecipe && !T.Rules[0].Commands)) {
      stat(T);
      if (!T.Exists && !T.Phony && DefaultRecipe && !T.IsTarget) {
        if (T.Rules.empty())
          T.Rules.emplace_back();
        T.Rules[0].Commands = DefaultRecipe;
      }
    }
  }
  if (T.Rules.empty()) {
    stat(T);
    if (T.Exists || T.Phony || T.IsTarget) {
      finishTarget(T, true, false);
      return true;
    }
    std::string M = "No rule to make target '" + T.Name + "'";
    if (Parent)
      M += ", needed by '" + Parent->Name + "'";
    if (RemakingMakefiles) { // reported if the makefile is required
      NoRule[T.Name] = M;
      finishTarget(T, false, false);
      return true;
    }
    outs().flush();
    errs() << Program << ": *** " << M << "."
           << (Opts.KeepGoing ? "" : "  Stop.") << "\n";
    finishTarget(T, false, false);
    if (!Opts.KeepGoing)
      StopStarting = true;
    return true;
  }
  while (T.RuleIndex < T.Rules.size()) {
    if (!updateRule(T, T.Rules[T.RuleIndex])) {
      if (T.State == Target::Active)
        T.State = Target::New;
      return false;
    }
    if (T.Failed)
      break;
    ++T.RuleIndex;
  }
  finishTarget(T, !T.Failed, T.Updated);
  return true;
}

/// True when T.Rules[RuleIndex] needs nothing more.
bool Make::updateRule(Target &T, RuleInst &R) {
  lateExpand(T, R);
  bool Pending = false, DepFailed = false;
  stat(T);
  for (Dep &D : R.Deps) {
    Target &DT = target(D.Name);
    if (&DT == &T)
      continue;
    // A missing intermediate file is made only if what it comes from is
    // newer than this target.
    if ((DT.Intermediate || (AllSecondary && !DT.Phony)) &&
        DT.State == Target::New && T.Exists && !Opts.AlwaysMake) {
      stat(DT);
      if (!DT.Exists) {
        bool Need = false;
        std::function<void(Target &, unsigned)> Look = [&](Target &X,
                                                           unsigned N) {
          searchImplicit(X);
          for (const RuleInst &Q : X.Rules)
            for (const Dep &E : Q.Deps) {
              Target &ET = target(E.Name);
              stat(ET);
              if (E.OrderOnly)
                continue;
              if (ET.Exists)
                Need |= ET.Time > T.Time;
              else if ((ET.Intermediate || AllSecondary) && !ET.Phony &&
                       !ET.Rules.empty() && N < 6)
                Look(ET, N + 1);
              else
                Need = true;
            }
        };
        Look(DT, 0);
        if (!Need)
          continue;
      }
    }
    unsigned Before = Ended;
    bool Done = update(DT, &T);
    // With one job, its recipe has already run: go on with DT and not with
    // the next prerequisite.
    while (!Done && Ended != Before && oneJob()) {
      Before = Ended;
      ++Pass;
      Done = update(DT, &T);
    }
    if (!Done) {
      Pending = true;
      if (NotParallel || NotParallelSet.count(T.Name))
        break;
    } else if (DT.Failed) {
      DepFailed = true;
      if (!Opts.KeepGoing)
        break;
    }
    if (StopStarting)
      break;
  }
  if (Pending)
    return false;
  if (DepFailed || (StopStarting && !Opts.KeepGoing)) {
    T.Failed = true;
    if (DepFailed && Opts.KeepGoing && !T.Parent && !RemakingMakefiles) {
      outs().flush();
      errs() << Program << ": Target '" << T.Name
             << "' not remade because of errors.\n";
    }
    return true;
  }

  bool Always = Opts.AlwaysMake && !(RemakingMakefiles && Opts.Restarts);
  bool Must =
      T.Phony || !T.Exists || Always || (T.DoubleColon && R.Deps.empty());
  for (Dep &D : R.Deps) {
    Target &DT = target(D.Name);
    if (DT.State != Target::Done || DT.Circular) {
      if (!DT.Exists && DT.State != Target::Done)
        continue; // an intermediate file that is not needed
    }
    stat(DT);
    D.Changed = !D.OrderOnly && (Always || DT.Phony || !DT.Exists ||
                                 !T.Exists || DT.Time > T.Time);
    if (D.OrderOnly)
      continue;
    Must |= D.Changed;
  }
  if (!Must)
    return true;
  if (T.Path != T.Name) {
    // A file from another directory is made here, unless GPATH names it.
    StringRef Dir = sys::path::parent_path(T.Path);
    if (!is_contained(splitWords(lookup("GPATH")), Dir.str()))
      T.Path = T.Name;
  }
  if (!R.Commands) {
    T.Updated = true;
    return true;
  }
  return startJob(T, R);
}

/// Turns continuation lines inside variable references into spaces: functions
/// must not see the backslash as text.  Outside they stay for the echo.
static std::string joinInReferences(StringRef S) {
  std::string R;
  unsigned Depth = 0;
  char Open = 0, Close = 0;
  for (size_t I = 0; I < S.size(); ++I) {
    char C = S[I];
    if (!Depth) {
      R += C;
      if (C != '$' || I + 1 >= S.size())
        continue;
      char N = S[++I];
      R += N;
      if (N == '(' || N == '{') {
        Depth = 1;
        Open = N;
        Close = N == '(' ? ')' : '}';
      }
      continue;
    }
    if (C == '\\' && I + 1 < S.size() && S[I + 1] == '\n') {
      while (!R.empty() && (R.back() == ' ' || R.back() == '\t'))
        R.pop_back();
      I += 1;
      while (I + 1 < S.size() && (S[I + 1] == ' ' || S[I + 1] == '\t'))
        ++I;
      R += ' ';
      continue;
    }
    if (C == Open)
      ++Depth;
    else if (C == Close)
      --Depth;
    R += C;
  }
  return R;
}

/// Runs the recipe.  True if there was nothing to run.
bool Make::startJob(Target &T, RuleInst &R) {
  if (Running &&
      (NotParallel || (!Server->active() && Opts.Jobs && Running >= Opts.Jobs)))
    return false;
  bool Token = false;
  if (Running && Server->active()) {
    if (!Server->acquire()) {
      WaitingForToken = true;
      return false;
    }
    Token = true;
  }

  auto J = std::make_unique<Job>();
  J->T = &T;
  J->Loc = R.Commands->Loc;
  J->HasToken = Token;
  VarSet A;
  setAutomatic(T, R, A);
  pushTarget(&T);
  Scopes.push_back(&A);
  Location Save = Loc;
  Loc = R.Commands->Loc;
  bool Silent = Opts.Silent || SilentAll || SilentSet.count(T.Name);
  bool Ignore = Opts.IgnoreErrors || IgnoreAll || IgnoreSet.count(T.Name);
  bool HasText = false;
  auto Prefixes = [](StringRef &S, CommandLine &C) {
    size_t I = 0;
    for (; I < S.size(); ++I) {
      if (S[I] == '@')
        C.Silent = true;
      else if (S[I] == '-')
        C.Ignore = true;
      else if (S[I] == '+')
        C.Always = true;
      else if (S[I] != ' ' && S[I] != '\t')
        break;
    }
    S = S.drop_front(I);
  };
  for (size_t I = 0; I < R.Commands->Lines.size(); ++I) {
    std::string Raw = joinInReferences(R.Commands->Lines[I]);
    CommandLine Base;
    Loc.Line = Base.Line = R.Commands->Numbers[I];
    Base.Silent = Silent;
    Base.Ignore = Ignore;
    Base.Always = StringRef(Raw).contains("$(MAKE)") ||
                  StringRef(Raw).contains("${MAKE}");
    StringRef S = Raw;
    Prefixes(S, Base);
    std::string X = Expand(S);
    // A canned recipe expands to several lines.
    StringRef Rest = X;
    while (!Rest.empty()) {
      size_t E = 0;
      while (E < Rest.size() && Rest[E] != '\n')
        E += Rest[E] == '\\' && E + 1 < Rest.size() ? 2 : 1;
      CommandLine C = Base;
      StringRef L = Rest.take_front(E);
      Rest = E < Rest.size() ? Rest.substr(E + 1) : StringRef();
      Prefixes(L, C);
      if (L.trim().empty())
        continue;
      C.Text = L.str();
      HasText = true;
      J->Lines.push_back(std::move(C));
    }
  }
  if (HasText) {
    J->Env = exportedEnv(&T);
    J->Shell = lookup("SHELL");
    J->Flags = lookup(".SHELLFLAGS");
  }
  Scopes = std::move(SavedScopes);
  Loc = Save;
  if (OneShell && J->Lines.size() > 1) {
    CommandLine C = J->Lines[0];
    for (size_t I = 1; I < J->Lines.size(); ++I)
      C.Text += "\n" + J->Lines[I].Text;
    J->Lines = {C};
  }
  T.Updated = true;
  if (HasText && Opts.Question && !RemakingMakefiles) {
    NeedsUpdate = true;
    if (Token)
      Server->release();
    return true;
  }
  if (!HasText || Opts.Touch) {
    if (Token)
      Server->release();
    if (HasText && !T.Phony) {
      outs() << "touch " << T.Name << "\n";
      AnyCommands = true;
      std::string Err;
      FileRef F = openFile(joinPath(Cwd, T.Name), OpenMode::Append, &Err);
      if (F) {
        auto Now = std::chrono::time_point_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now());
        fs::setLastAccessAndModificationTime(F->fd(), Now, Now);
      }
    }
    return true;
  }
  AnyCommands = true;
  outs().flush();
  T.State = Target::Running;
  for (const std::string &N : T.Also)
    target(N).State = Target::Running;
  ++Running;
  Job *P = J.release();
  if (!P->Lines.empty())
    echo(P->Lines[0]);
  Threads.emplace_back([this, P] {
    runJob(*P);
    std::lock_guard<std::mutex> L(Mu);
    Finished.emplace_back(P);
    CV.notify_all();
  });
  // With one job, make does not look any further until it has ended.
  if (oneJob())
    while (T.State == Target::Running)
      reap(true);
  return false;
}

/// Words of a command line, with quotes removed.
static Strings splitQuoted(StringRef S) {
  Strings W;
  char Q = 0;
  bool Have = false;
  for (size_t I = 0; I < S.size(); ++I) {
    char C = S[I];
    if (!Q && isSpace(C)) {
      Have = false;
      continue;
    }
    if (!Have) {
      W.emplace_back();
      Have = true;
    }
    if (Q ? C == Q : C == '\'' || C == '"')
      Q = Q ? 0 : C;
    else
      W.back() += C;
  }
  return W;
}

int runRecipeLine(StringRef Text, const std::string &Shell,
                  const std::string &Flags, const std::string &Cwd,
                  const Strings &Env, const FileRef (&FDs)[3]) {
  // SHELL may hold arguments of its own.
  Strings FlagList = splitQuoted(Flags);
  StringRef Base = StringRef(Shell).trim();
  size_t S = Base.find_last_of("/\\");
  if (S != StringRef::npos)
    Base = Base.substr(S + 1);
  if (Base.ends_with_insensitive(".exe"))
    Base = Base.drop_back(4);
  if (Base == "sh" || Base == "bash" || Base == "dash" || Base == "ksh" ||
      Base == "zsh") {
    std::string Letters;
    bool Plain = true;
    for (const std::string &F : FlagList) {
      Plain &= F.size() > 1 && F[0] == '-' &&
               StringRef(F).drop_front().find_first_not_of("ceux") ==
                   StringRef::npos;
      Letters += F;
    }
    if (Plain && StringRef(Letters).contains('c'))
      return runShellScript(Text, Cwd, Env, FDs, {}, Letters);
  }
  std::string Path;
  for (const std::string &E : Env)
    if (StringRef(E).take_front(5).equals_insensitive("PATH="))
      Path = E.substr(5);
  Strings Args = {Shell};
  std::string P = findProgram(Shell, Path, Cwd);
  if (P.empty()) {
    Args = splitQuoted(Shell);
    P = Args.empty() ? "" : findProgram(Args[0], Path, Cwd);
  }
  std::string Err = "not found";
  if (Base.equals_insensitive("cmd"))
    FlagList = {"/c"};
  Args.insert(Args.end(), FlagList.begin(), FlagList.end());
  Args.push_back(Text.str());
  int RC = P.empty() ? -1 : runProcess(P, Args, Env, Cwd, FDs, &Err);
  if (RC < 0) {
    if (FDs[2])
      writeFD(FDs[2]->fd(), Shell + ": " + Err + "\n");
    return 127;
  }
  return RC;
}

bool Make::oneJob() const {
  return NotParallel || (Opts.Jobs == 1 && !Server->active());
}

void Make::echo(const CommandLine &C) {
  if (Opts.DryRun || !C.Silent)
    writeFD(1, C.Text + "\n");
}

void Make::runJob(Job &J) {
  FileRef FDs[3] = {stdFile(0), stdFile(1), stdFile(2)};
  for (const CommandLine &C : J.Lines) {
    if (&C != &J.Lines[0])
      echo(C);
    if (Opts.DryRun && !C.Always)
      continue;
    J.Ran = true;
    int RC = runRecipeLine(C.Text, J.Shell, J.Flags, Cwd, J.Env, FDs);
    if (!RC)
      continue;
    std::string M = Program + ": " + (C.Ignore ? "" : "*** ") + "[" +
                    J.Loc.File + ":" + std::to_string(C.Line) + ": " +
                    J.T->Name + "] Error " + std::to_string(RC) +
                    (C.Ignore ? " (ignored)" : "") + "\n";
    writeFD(2, M);
    if (!C.Ignore) {
      J.Status = RC;
      return;
    }
  }
}

void Make::reap(bool Wait) {
  std::vector<std::unique_ptr<Job>> Done;
  {
    std::unique_lock<std::mutex> L(Mu);
    if (Finished.empty() && Wait) {
      if (WaitingForToken)
        CV.wait_for(L, std::chrono::milliseconds(5));
      else
        CV.wait(L, [&] { return !Finished.empty(); });
    }
    Done.swap(Finished);
  }
  for (auto &J : Done) {
    --Running;
    ++Ended;
    if (J->HasToken)
      Server->release();
    Target &T = *J->T;
    T.State = Target::New;
    // All rules of a double-colon target compare with the time it had before.
    if (!T.DoubleColon)
      T.TimeKnown = false;
    if (Opts.DryRun) {
      // Taken as made just now.
      T.TimeKnown = true;
      T.Exists = !T.Phony;
      T.Time = std::chrono::time_point_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now());
    }
    if (J->Status) {
      T.Failed = true;
      if (DeleteOnError && !T.Phony && !precious(T.Name)) {
        fs::file_status St;
        std::string P = joinPath(Cwd, T.Name);
        if (!fs::status(P, St) && St.type() == fs::file_type::regular_file) {
          errs() << Program << ": *** Deleting file '" << T.Name << "'\n";
          fs::remove(P);
        }
      }
      if (!Opts.KeepGoing)
        StopStarting = true;
    }
    ++T.RuleIndex;
    for (const std::string &N : T.Also)
      if (target(N).State == Target::Running)
        target(N).State = Target::New;
    if (T.Failed || T.RuleIndex >= T.Rules.size()) {
      bool Dry = Opts.DryRun;
      finishTarget(T, !T.Failed, !Dry);
      if (T.Intermediate && !T.Failed && !Dry && !Opts.DryRun)
        Intermediates.push_back(T.Name);
    }
  }
  // Threads that are done are joined at the end of the program; keep their
  // number small.
  if (Threads.size() > 256 && Running == 0) {
    for (std::thread &T : Threads)
      T.join();
    Threads.clear();
  }
}

int Make::runGoals(const Strings &Goals, bool Quiet) {
  std::vector<Target *> L;
  for (const std::string &G : Goals)
    L.push_back(&target(plainName(G).empty() ? StringRef(G) : plainName(G)));
  std::vector<bool> Reported(L.size());
  for (;;) {
    ++Pass;
    WaitingForToken = false;
    bool All = true;
    for (size_t I = 0; I < L.size(); ++I) {
      bool Before = AnyCommands;
      AnyCommands = false;
      bool Done = update(*L[I], nullptr);
      bool Started = AnyCommands;
      AnyCommands |= Before;
      GoalStarted[L[I]->Name] |= Started;
      if (!Done) {
        All = false;
        if (oneJob())
          break;
      } else if (!Reported[I]) {
        Reported[I] = true;
        Target &T = *L[I];
        if (!Quiet && !T.Failed && !GoalStarted[T.Name] && !Opts.Silent &&
            !Opts.Question) {
          bool NoRecipe =
              T.Phony || llvm::none_of(T.Rules, [](const RuleInst &R) {
                return bool(R.Commands);
              });
          if (NoRecipe)
            outs() << Program << ": Nothing to be done for '" << T.Name
                   << "'.\n";
          else
            outs() << Program << ": '" << T.Name << "' is up to date.\n";
        }
      }
      if (StopStarting)
        break;
    }
    if (StopStarting) {
      if (Running && !Quiet) {
        outs().flush();
        errs() << Program << ": *** Waiting for unfinished jobs....\n";
      }
      WaitingForToken = false;
      while (Running)
        reap(true);
      return 2;
    }
    if (All)
      break;
    if (Running || WaitingForToken)
      reap(true);
  }
  while (Running)
    reap(true);
  return AnyFailed ? 2 : 0;
}

/// The missing file for which T failed, if that was the reason.
std::string Make::whyNoRule(Target &T, std::set<std::string> &Seen) {
  if (!T.Failed || !Seen.insert(T.Name).second)
    return "";
  auto It = NoRule.find(T.Name);
  if (It != NoRule.end())
    return It->second;
  for (const RuleInst &R : T.Rules)
    for (const Dep &D : R.Deps)
      if (Target *DT = findTarget(D.Name)) {
        std::string W = whyNoRule(*DT, Seen);
        if (!W.empty())
          return W;
      }
  return "";
}

bool Make::remakeMakefiles() {
  Server = std::make_unique<JobServer>(Opts.Jobs, Opts.JobserverAuth);
  if (Opts.PrintDir == 1) {
    outs() << Program << ": Entering directory '" << Cwd << "'\n";
    outs().flush();
  }
  RemakingMakefiles = true;
  Strings Goals;
  std::map<std::string, std::pair<bool, sys::TimePoint<>>> Old;
  std::set<std::string> Needed;
  auto Consider = [&](const std::string &F) {
    Strings N = splitNames(F, false);
    if (N.empty())
      return;
    Target &T = target(N[0]);
    if (Required.count(F))
      Needed.insert(T.Name);
    if (T.Phony || Old.count(T.Name))
      return;
    // Double-colon rules without prerequisites would loop.
    if (T.DoubleColon &&
        llvm::any_of(T.Rules, [](const RuleInst &R) { return R.Deps.empty(); }))
      return;
    T.Mentioned = true;
    if (!T.IsTarget && !implicitRule(T, 0))
      return;
    T.SearchedImplicit = true;
    if (llvm::none_of(T.Rules,
                      [](const RuleInst &R) { return bool(R.Commands); }))
      return;
    stat(T);
    Old[T.Name] = {T.Exists, T.Time};
    Goals.push_back(T.Name);
  };
  for (const std::string &F : Included)
    Consider(F);
  bool Changed = false;
  if (!Goals.empty()) {
    bool Dry = Opts.DryRun, Q = Opts.Question, Tch = Opts.Touch;
    Opts.DryRun = Opts.Question = Opts.Touch = false;
    BaseEnvValid = false;
    bool KG = Opts.KeepGoing;
    Opts.KeepGoing = true;
    runGoals(Goals, true);
    Opts.KeepGoing = KG;
    Opts.DryRun = Dry;
    Opts.Question = Q;
    Opts.Touch = Tch;
    BaseEnvValid = false;
    for (const std::string &G : Goals) {
      Target &T = target(G);
      T.TimeKnown = false;
      stat(T);
      // Going on would use what may be out of date.  MissingIncludes has the
      // makefiles that do not exist.
      if (T.Failed && T.Exists && Needed.count(G)) {
        MakefileFailed = true;
        outs().flush();
        std::set<std::string> Seen;
        std::string Why = whyNoRule(T, Seen);
        if (!Why.empty())
          errs() << Program << ": *** " << Why << (KG ? "." : ".  Stop.")
                 << "\n";
        if (!KG) {
          errs().flush();
          std::_Exit(2);
        }
        errs() << Program << ": Failed to remake makefile '" << G << "'.\n";
        continue;
      }
      auto &O = Old[G];
      Changed |= T.Exists != O.first || (T.Exists && T.Time != O.second);
    }
    AnyFailed = StopStarting = AnyCommands = false;
  }
  RemakingMakefiles = false;
  if (Changed)
    return true;
  for (auto &M : MissingIncludes) {
    if (fs::exists(joinPath(Cwd, M.first)))
      continue;
    // A rule that has nothing to run is taken as made.
    if (Target *T = findTarget(plainName(M.first)); T && T->IsTarget)
      if (!T->Failed)
        continue;
    if (!M.second.File.empty())
      errs() << M.second.File << ":" << M.second.Line << ": " << M.first
             << ": No such file or directory\n";
    errs() << Program << ": *** No rule to make target '" << M.first
           << "'.  Stop.\n";
    errs().flush();
    std::_Exit(2);
  }
  return false;
}

int Make::build() {
  Strings Goals = Opts.Goals;
  if (Goals.empty()) {
    std::string G = DefaultGoal;
    if (G.empty()) {
      outs().flush();
      errs() << Program
             << (MakefileList.empty()
                     ? ": *** No targets specified and no makefile found.  "
                       "Stop.\n"
                     : ": *** No targets.  Stop.\n");
      return 2;
    }
    Goals.push_back(G);
  }
  if (Opts.PrintData)
    for (const auto &G : Globals)
      outs() << G.first() << (G.second.Recursive ? " = " : " := ")
             << G.second.Value << "\n";
  int RC = runGoals(Goals, false);
  if (MakefileFailed)
    RC = 2;
  if (!RC && NeedsUpdate)
    RC = 1;
  // Intermediate files go away again.
  std::string Removed;
  for (const std::string &N : Intermediates) {
    if (precious(N) || is_contained(Goals, N))
      continue;
    if (!fs::remove(joinPath(Cwd, N), false))
      Removed += " " + N;
  }
  if (!Removed.empty() && !Opts.Silent)
    outs() << "rm" << Removed << "\n";
  outs().flush();
  if (Opts.PrintDir == 1)
    outs() << Program << ": Leaving directory '" << Cwd << "'\n";
  outs().flush();
  return RC;
}

} // namespace gmake
