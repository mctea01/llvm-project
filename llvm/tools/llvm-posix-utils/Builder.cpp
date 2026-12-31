//===- Builder.cpp - Bringing targets up to date --------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Archive.h"
#include "Files.h"
#include "JobServer.h"
#include "Make.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SaveAndRestore.h"
#include "llvm/Support/raw_ostream.h"
#include <cstring>
#include <functional>
#include <stdlib.h>

using namespace llvm;
namespace fs = llvm::sys::fs;

namespace gmake {

Make::~Make() = default;

//===----------------------------------------------------------------------===//
// Files
//===----------------------------------------------------------------------===//

std::string Make::vpath(StringRef Name, size_t *Rank) {
  size_t Dummy;
  size_t &N = Rank ? *Rank : Dummy;
  N = 0;
  if (isAbsolute(Name))
    return "";
  for (const auto &V : VPaths) {
    bool Match = patternMatch(V.first, Name, nullptr);
    for (const std::string &D : V.second) {
      ++N;
      if (Match && fs::exists(joinPath(Cwd, joinPath(D, Name))))
        return joinPath(D, Name);
    }
  }
  if (Globals.count("VPATH")) {
    std::string P = lookup("VPATH");
    for (const std::string &W : splitWords(P)) {
      for (StringRef D : splitPathList(W)) {
        ++N;
        if (!D.empty() && fs::exists(joinPath(Cwd, joinPath(D, Name))))
          return joinPath(D, Name);
      }
    }
  }
  return "";
}

static bool listed(const StringSet<> &Names, const Strings &Patterns,
                   StringRef Name) {
  return Names.count(Name) ||
         llvm::any_of(Patterns, [&](const std::string &P) {
           return patternMatch(P, Name, nullptr);
         });
}

bool Make::precious(StringRef Name) {
  if (PreciousSet.count(Name))
    return true;
  Target *T = findTarget(Name);
  return T && T->Precious;
}

bool Make::secondary(StringRef Name) {
  return AllSecondary || listed(SecondarySet, SecondaryPatterns, Name);
}

/// A prerequisite -lNAME is a library, by the patterns in .LIBPATTERNS: in this
/// directory, else where the vpath search finds one of them first.
void Make::findLibrary(Target &T) {
  Strings Names;
  for (const std::string &P : splitWords(lookup(".LIBPATTERNS")))
    Names.push_back(replacePercent(P, StringRef(T.Name).drop_front(2)));
  auto Take = [&](const std::string &F) {
    fs::file_status St;
    if (F.empty() || fs::status(joinPath(Cwd, F), St))
      return false;
    T.Path = F;
    T.Exists = true;
    T.Time = St.getLastModificationTime();
    return true;
  };
  if (llvm::any_of(Names, Take))
    return;
  std::string Best;
  size_t BestRank = 0;
  for (const std::string &N : Names) {
    size_t Rank;
    std::string F = vpath(N, &Rank);
    if (!F.empty() && (Best.empty() || Rank < BestRank)) {
      Best = F;
      BestRank = Rank;
    }
  }
  if (Take(Best))
    return;
#ifndef _WIN32
  for (const char *D : {"/lib/", "/usr/lib/"})
    for (const std::string &N : Names)
      if (Take(D + N))
        return;
#endif
}

static StringRef plainName(StringRef S) {
  while (S.consume_front("./"))
    S = S.ltrim('/');
  return S;
}

bool Make::exists(StringRef Name) {
  StringRef Lib, Member;
  if (fs::exists(joinPath(Cwd, Name)) || !vpath(Name).empty())
    return true;
  if (!splitMember(Name, Lib, Member))
    return false;
  Target T;
  T.Name = Name.str();
  statMember(T, Lib, Member);
  return T.Exists;
}

void Make::statMember(Target &T, StringRef Lib, StringRef Member) {
  std::string L = Lib.str();
  if (!fs::exists(joinPath(Cwd, L)))
    if (std::string P = vpath(L); !P.empty()) {
      L = P;
      T.Path = P + "(" + Member.str() + ")";
    }
  std::vector<ArchiveMember> All = archiveMembers(joinPath(Cwd, L));
  const ArchiveMember *M = findMember(All, Member);
  // Without a date (the default of many ar programs) nothing shows that the
  // member is up to date, so it is made again, as GNU make does.
  T.Exists = M && M->Time != sys::TimePoint<>();
  T.LowResolution = true;
  if (T.Exists)
    T.Time = M->Time;
}

/// When a target was made, at the latest.
static sys::TimePoint<> madeAt(const Target &T) {
  if (!T.LowResolution || T.Time == sys::TimePoint<>::max())
    return T.Time;
  return std::chrono::time_point_cast<std::chrono::seconds>(T.Time) +
         std::chrono::nanoseconds(999999999);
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
  StringRef Lib, Member;
  T.Exists = !fs::status(joinPath(Cwd, T.Name), St);
  bool InArchive = !T.Exists && splitMember(T.Name, Lib, Member);
  if (InArchive)
    statMember(T, Lib, Member);
  else if (!T.Exists && (!VPaths.empty() || Globals.count("VPATH"))) {
    std::string P = vpath(T.Name);
    if (!P.empty() && !fs::status(joinPath(Cwd, P), St)) {
      T.Path = P;
      T.Exists = true;
    }
  }
  // With -L, a link counts by itself as well.
  auto Links = [&](StringRef Name) {
    std::string P = joinPath(Cwd, Name);
    fs::file_status L;
    SmallString<256> To;
    for (unsigned N = 0;
         N < 40 && !fs::status(P, L, false) &&
         L.type() == fs::file_type::symlink_file && !fs::readlink(P, To);
         ++N) {
      T.Time = std::max(T.Time, L.getLastModificationTime());
      P = joinPath(sys::path::parent_path(P), To);
    }
  };
  if (!T.Exists && !InArchive && Opts.SymlinkTimes)
    T.Exists = !fs::status(joinPath(Cwd, T.Name), St, false); // leads nowhere
  if (!T.Exists && !T.IsTarget && StringRef(T.Name).starts_with("-l"))
    findLibrary(T);
  else if (T.Exists && !InArchive)
    T.Time = St.getLastModificationTime();
  if (Opts.SymlinkTimes && T.Exists && !InArchive)
    Links(T.Path);
  auto Named = [&](const Strings &L) {
    return llvm::any_of(L, [&](const std::string &N) {
      return plainName(N) == T.Name || plainName(N) == plainName(T.Path);
    });
  };
  if (Named(Opts.OldFiles)) {
    T.Exists = T.Old = true;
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
  if (exists(Name))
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
                    [](const RuleInst &R) { return bool(R.Commands); })) {
    debug('i', "Looking for an implicit rule for '" + T.Name + "'.");
    debug('i', (implicitRule(T, 0) ? "Found an implicit rule for '"
                                   : "No implicit rule found for '") +
                   T.Name + "'.");
  }
}

bool Make::implicitRule(Target &T, unsigned Depth) {
  if (patternRule(T, Depth, T.Name))
    return true;
  // LIB(MEMBER) is looked up as (MEMBER) as well.
  StringRef Lib, Member;
  return splitMember(T.Name, Lib, Member) &&
         patternRule(T, Depth, StringRef(T.Name).substr(Lib.size()));
}

bool Make::patternRule(Target &T, unsigned Depth, StringRef Name) {
  struct Candidate {
    PatternRule *P;
    std::string Stem, Dir;
    size_t Len;
  };
  std::vector<Candidate> C;
  bool InArchive = Name.starts_with("(") || Name.ends_with(")");
  size_t Slash = InArchive ? StringRef::npos : Name.rfind('/');
  StringRef Dir = Slash == StringRef::npos ? "" : Name.take_front(Slash + 1);
  StringRef Base = Name.drop_front(Dir.size());
  bool Specific = false;
  for (PatternRule &P : Patterns) {
    if (P.InUse)
      continue;
    for (const std::string &Tg : P.Targets) {
      std::string Stem;
      bool WithDir = StringRef(Tg).contains('/');
      if (Name.starts_with("(") != StringRef(Tg).starts_with("("))
        continue;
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
      std::string N = X.Dir + D.substr(0, P) + X.Stem + D.substr(P + 1);
      Strings G;
      if (hasGlob(D))
        G = globPaths(N, Cwd);
      if (G.empty())
        G.push_back(std::move(N));
      R.insert(R.end(), G.begin(), G.end());
    }
    return R;
  };
  struct Expanded {
    Strings Deps, Order;
  };
  std::vector<std::optional<Expanded>> Known(C.size());
  auto Expansion = [&](size_t I) -> const Expanded & {
    if (Known[I])
      return *Known[I];
    const Candidate &X = C[I];
    Known[I].emplace();
    Strings &Deps = Known[I]->Deps, &Order = Known[I]->Order;
    Order = DepsOf(X, X.P->OrderOnly);
    if (!X.P->Late) {
      Deps = DepsOf(X, X.P->Deps);
      return *Known[I];
    }
    VarSet A;
    RuleInst Tmp;
    if (!T.Rules.empty())
      Tmp.Deps = T.Rules[0].Deps;
    Tmp.Stem = X.Dir + X.Stem;
    setAutomatic(T, Tmp, A);
    pushTarget(&T);
    Scopes.push_back(&A);
    bool Bar = false;
    for (const std::string &D : X.P->Deps) {
      bool Percent = D.find('%') != std::string::npos;
      std::string Text = Expand(replacePercent(D, X.Stem));
      for (StringRef Rest = Text;;) {
        auto [Here, After] = Rest.split('|');
        for (std::string &N : splitNames(Here, true)) {
          if (Percent)
            N = X.Dir + N;
          else if (N != ".WAIT")
            target(N).Named = true;
          (Bar ? Order : Deps).push_back(std::move(N));
        }
        if (Here.size() == Rest.size())
          break;
        Bar = true;
        Rest = After;
      }
    }
    Scopes = std::move(SavedScopes);
    return *Known[I];
  };
  // A prerequisite that the target has anyway is no reason against a rule.
  auto Own = [&](StringRef D) {
    return !T.Rules.empty() && llvm::any_of(T.Rules[0].Deps, [&](const Dep &E) {
      return E.Name == D;
    });
  };
  // What exists comes first, then what other rules can make, and last what is
  // only mentioned somewhere.
  for (int Try = 0; Try < 3; ++Try) {
    for (size_t K = 0; K < C.size(); ++K) {
      const Candidate &X = C[K];
      bool Chain = Try > 0 && !X.P->Terminal;
      if (Try == 1 && !Chain)
        continue;
      std::string FullStem = X.Dir + X.Stem;
      const auto [Deps, Order] = Expansion(K);
      bool Ok = true;
      X.P->InUse = true;
      Strings InterNames;
      for (const std::string &D :
           llvm::concat<const std::string>(Deps, Order)) {
        if (D == ".WAIT")
          continue;
        Target *DT = findTarget(D);
        bool There = (DT && (DT->IsTarget || (Try == 2 && DT->Mentioned))) ||
                     Own(D) || exists(D);
        if (There)
          continue;
        if (!Chain || !canMake(D, Depth)) {
          Ok = false;
          break;
        }
        InterNames.push_back(D);
      }
      X.P->InUse = false;
      if (!Ok)
        continue;
      for (const std::string &D : InterNames) {
        Target &I = target(D);
        if (!I.Mentioned && !I.Named && !NoneIntermediate &&
            llvm::none_of(NotIntermediate, [&](const std::string &P) {
              return patternMatch(P, D, nullptr);
            }))
          I.Intermediate = true;
      }
      if (T.Rules.empty())
        T.Rules.emplace_back();
      RuleInst &R = T.Rules[0];
      std::vector<Dep> NewDeps;
      addDeps(NewDeps, Deps, false);
      addDeps(NewDeps, Order, true);
      NewDeps.insert(NewDeps.end(), R.Deps.begin(), R.Deps.end());
      R.Deps = std::move(NewDeps);
      R.Commands = X.P->Commands;
      R.Stem = FullStem;
      T.Precious |= any_of(X.P->Targets, [&](const std::string &P) {
        return PreciousSet.count(P) && DepsOf(X, {P})[0] == T.Name;
      });
      T.IsTarget = true;
      // The other targets of the rule are made with this one.
      if (X.P->Targets.size() > 1)
        for (const std::string &Tg : X.P->Targets) {
          std::string N = DepsOf(X, {Tg})[0];
          if (N == T.Name)
            continue;
          T.Also.push_back(N);
          Target &A = target(N);
          A.Precious |= PreciousSet.count(Tg) != 0;
          A.Intermediate &= T.Intermediate;
          // What they need themselves comes first as well.
          for (const RuleInst &AR : A.Rules)
            for (Dep D : AR.Deps) {
              if (D.Late)
                continue;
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

/// Finds what pattern-specific variables give to T.
void Make::patternVars(Target *X) {
  if (!X->Vars)
    X->Vars = std::make_unique<VarSet>();
  if (X->LateVars)
    return;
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

/// The next target above T that has variables of its own.
Target *Make::outerTarget(Target *T) {
  std::vector<Target *> Path;
  Target *X = T;
  for (;;) {
    if (X->OuterKnown == VarEpoch) {
      X = X->Outer;
      break;
    }
    Path.push_back(X);
    X = X->Parent;
    if (!X)
      break;
    patternVars(X);
    if (!X->Vars->empty() || !X->LateVars->empty())
      break;
  }
  for (Target *P : Path) {
    P->Outer = X;
    P->OuterKnown = VarEpoch;
  }
  return X;
}

void Make::pushTarget(Target *T) {
  SavedScopes = Scopes;
  Scopes.clear();
  std::vector<VarSet *> L; // innermost first
  patternVars(T);
  for (Target *X = T; X; X = X->Parent ? outerTarget(X) : nullptr) {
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
  Scopes.assign(1, &OfTarget);
  Scopes.insert(Scopes.end(), L.rbegin(), L.rend());
}

void Make::setAutomatic(Target &T, RuleInst &R, VarSet &V) {
  StringRef Lib, Member;
  bool InArchive = splitMember(T.Path, Lib, Member);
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
    if (D.Extra || D.Late)
      continue;
    std::string P = D.Path;
    if (Target *DT = findTarget(D.Name))
      P = DT->Path;
    if (First.empty() && !D.OrderOnly)
      First = P;
    // In the lists a member stands without its library.
    if (StringRef L, M; splitMember(P, L, M))
      P = M.str();
    if (D.OrderOnly) {
      if (llvm::none_of(R.Deps,
                        [&](const Dep &E) {
                          return !E.OrderOnly && !E.Extra && E.Name == D.Name;
                        }) &&
          Seen.insert("|" + P).second)
        Order += (Order.empty() ? "" : " ") + P;
      continue;
    }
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
  StringRef Own = InArchive ? Member : StringRef(T.Name);
  if (Stem.empty())
    for (const std::string &S : Suffixes)
      if (Own.ends_with(S) && Own.size() > S.size()) {
        Stem = Own.drop_back(S.size()).str();
        break;
      }
  Set("@", InArchive ? Lib.str() : T.Path);
  Set("<", R.Default ? T.Path : First);
  Set("^", Unique);
  Set("+", All);
  Set("?", Newer);
  Set("|", Order);
  Set("*", Stem);
  Set("%", InArchive ? Member.str() : "");
}

void Make::lateExpand(Target &T, RuleInst &R) {
  if (R.LateDone)
    return;
  R.LateDone = true;
  if (ExtraPrereqs && T.IsTarget) {
    // Those of the target or of all targets, not of what it is made for.
    Target *Parent = std::exchange(T.Parent, nullptr);
    pushTarget(&T);
    std::string Text = lookup(".EXTRA_PREREQS");
    if (SecondExpansion && StringRef(Text).contains('$')) {
      VarSet A;
      setAutomatic(T, R, A);
      Scopes.push_back(&A);
      Text = Expand(Text);
      Scopes.pop_back();
    }
    Strings Extra = splitNames(Text, true);
    Scopes = std::move(SavedScopes);
    T.Parent = Parent;
    // They do not depend on themselves or on each other.
    if (!is_contained(Extra, T.Name))
      for (const std::string &N : Extra)
        R.Deps.push_back({N, false, N, false, true});
  }
  if (llvm::any_of(R.Deps, [](const Dep &D) { return D.Late; })) {
    VarSet A;
    setAutomatic(T, R, A);
    pushTarget(&T);
    Scopes.push_back(&A);
    std::vector<Dep> New;
    for (Dep &D : R.Deps) {
      if (!D.Late) {
        New.push_back(std::move(D));
        continue;
      }
      bool Order = false, Wait = false;
      for (const std::string &W : splitNames(Expand(D.Name), true)) {
        SmallVector<StringRef, 2> Parts;
        StringRef(W).split(Parts, '|');
        for (size_t I = 0; I < Parts.size(); ++I) {
          Order |= I > 0;
          if (Parts[I].empty())
            continue;
          if (Parts[I] == ".WAIT") {
            Wait = true;
            continue;
          }
          New.push_back(
              {Parts[I].str(), Order, Parts[I].str(), false, false, Wait});
          Wait = false;
        }
      }
    }
    R.Deps = std::move(New);
    Scopes = std::move(SavedScopes);
  }
  shuffle(R.Deps);
}

/// With --shuffle, gives each of Deps its place in the order.
void Make::shuffle(std::vector<Dep> &Deps) {
  if (Opts.Shuffle.empty() || NotParallel ||
      llvm::any_of(Deps, [](const Dep &D) { return D.Wait; }))
    return;
  unsigned N = Deps.size();
  for (unsigned I = 0; I < N; ++I)
    Deps[I].Rank = Opts.Shuffle == "reverse" ? N - I : I;
  if (Opts.Shuffle == "reverse")
    return;
  uint32_t Seed = 0;
  StringRef(Opts.Shuffle).getAsInteger(10, Seed);
  for (unsigned I = N; I > 1; --I) {
    ShuffleState = (ShuffleState + Seed) * 1664525u + 1013904223u;
    std::swap(Deps[I - 1].Rank, Deps[(ShuffleState >> 8) % I].Rank);
  }
}

/// What the command line gives to variables, as MAKEFLAGS has it.  A makefile
/// may have changed it through MAKEOVERRIDES.
std::string Make::overrides() {
  std::string R;
  for (char C : lookup("MAKEOVERRIDES")) {
    R += C;
    if (C == '$')
      R += '$';
  }
  return R;
}

/// A word of MAKEFLAGS.
static std::string flagWord(StringRef W) {
  std::string R;
  for (char C : W) {
    if (isSpace(C) || C == '\\')
      R += '\\';
    R += C;
    if (C == '$')
      R += '$';
  }
  return R;
}

std::string Make::makeFlags() {
  std::string L;
  auto Flag = [&](bool On, char C) {
    if (On)
      L += C;
  };
  Flag(Opts.AlwaysMake, 'B');
  L += Opts.Debug;
  Flag(Opts.EnvOverrides, 'e');
  Flag(Opts.IgnoreErrors, 'i');
  Flag(Opts.KeepGoing, 'k');
  Flag(Opts.SymlinkTimes, 'L');
  Flag(Opts.DryRun, 'n');
  Flag(Opts.Question, 'q');
  Flag(Opts.NoRules, 'r');
  Flag(Opts.NoVars, 'R');
  Flag(Opts.Silent, 's');
  Flag(Opts.Touch, 't');
  Flag(Opts.PrintDir == 1, 'w');
  for (const std::string &D : Opts.IncludeDirs)
    L += " -I" + flagWord(D);
  if (Server && Server->active())
    L += " -j" + (Opts.Jobs ? std::to_string(Opts.Jobs) : "") +
         " --jobserver-auth=" + flagWord(Server->auth());
  else if (Opts.JobsGiven && Opts.Jobs != 1)
    L += " -j" + (Opts.Jobs ? std::to_string(Opts.Jobs) : "");
  if (Opts.Load >= 0) {
    std::string N;
    raw_string_ostream(N) << format("%g", Opts.Load);
    L += " -l" + N;
  }
  L += Opts.LongDebug;
  if (Opts.Trace)
    L += " --trace";
  if (!Opts.Shuffle.empty())
    L += " --shuffle=" + Opts.Shuffle;
  if (Opts.SyncGiven)
    L += Opts.Sync == MakeOptions::SyncNone     ? " -Onone"
         : Opts.Sync == MakeOptions::SyncLine   ? " -Oline"
         : Opts.Sync == MakeOptions::SyncTarget ? " -Otarget"
                                                : " -Orecurse";
  if (Opts.Sync != MakeOptions::SyncNone)
    if (std::string M = syncMutex(); !M.empty())
      L += " --sync-mutex=" + flagWord(M);
  if (Opts.PrintDir == 0)
    L += " --no-print-directory";
  for (const std::string &E : Opts.Evals)
    L += " --eval=" + flagWord(E);
  if (Opts.WarnUndefined)
    L += " --warn-undefined-variables";
  if (std::string O = overrides(); !O.empty())
    L += " -- " + O;
  return L;
}

Make::EnvRef Make::exportedEnv(Target *T) {
  auto Exported = [&](StringRef N, const Variable &V) {
    if (V.Export == 0 || V.From == Origin::Automatic ||
        (V.Private && T && Globals.count(N) && &Globals[N] == &V))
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
        // What came from outside goes on as it is, without any expansion.
        Variable *V = find(E.first);
        if (V &&
            (V->From == Origin::Environment ||
             V->From == Origin::EnvOverride) &&
            !V->Append)
          E.second = V->Value;
        else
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
  bool Special = false, Fixed = true;
  for (VarSet *S : Scopes)
    for (const auto &E : *S)
      if (E.second.From != Origin::Automatic) {
        auto G = Globals.find(E.first());
        Special |= E.second.Export == 1 ||
                   (G != Globals.end() && Exported(E.first(), G->second));
      }
  if (BaseEnvValid && !Special)
    return BaseEnv;
  // A value with references in it can differ from target to target.
  for (const auto &G : Globals)
    Fixed &= !G.second.Recursive || G.second.From == Origin::Environment ||
             G.second.From == Origin::EnvOverride ||
             G.second.Value.find('$') == std::string::npos ||
             !Exported(G.first(), G.second);
  std::map<std::string, std::string> M;
  if (Special) {
    for (VarSet *S : Scopes)
      for (const auto &E : *S)
        if (E.second.Export == 1)
          M[E.first().str()] = "";
  }
  Collect(M);
  for (VarSet *S : Scopes) // the innermost one counts
    for (const auto &E : *S)
      if (E.second.Export == 0)
        M.erase(E.first().str());
      else if (E.second.Export == 1 && !M.count(E.first().str()))
        M[E.first().str()] = lookup(E.first());
  unsigned Level = 0;
  StringRef(Globals["MAKELEVEL"].Value).getAsInteger(10, Level);
  M["MAKELEVEL"] = std::to_string(Level + 1);
  M["MAKEFLAGS"] = makeFlags();
  if (!M.count("SHELL"))
    for (const std::string &E : ProcessEnv)
      if (StringRef(E).starts_with("SHELL="))
        M["SHELL"] = E.substr(6);
  auto Out = std::make_shared<Strings>();
  for (auto &E : M)
    Out->push_back(E.first + "=" + E.second);
  if (!Special && Fixed && !InShellEnv) {
    BaseEnv = Out;
    BaseEnvValid = true;
  }
  return Out;
}

//===----------------------------------------------------------------------===//
// Update
//===----------------------------------------------------------------------===//

void Make::wake(Target &T) {
  GoalDone |= T.IsGoal;
  for (Target *W : std::exchange(T.Waiters, {}))
    if (!--W->Missing) {
      W->State = Target::New;
      Ready.insert({W->Order, W});
    }
}

void Make::finishTarget(Target &T, bool Ok, bool Remade) {
  llvm::scope_exit Wake([&] {
    wake(T);
    for (const std::string &N : T.Also)
      if (Target &A = target(N);
          A.State != Target::Running && A.State != Target::Waiting)
        wake(A);
  });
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
    if (A.State == Target::Done) {
      A.TimeKnown &= !T.Remade;
      continue;
    }
    // Its own turn comes when something needs it.
    if (!T.Remade && !T.Failed) {
      stat(A);
      if (!A.Exists)
        continue;
    }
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
  if (T.State != Target::New)
    return false;
  if (!T.Parent && Parent)
    T.Parent = Parent;
  if (!T.Order) {
    T.Order = ++NextOrder;
    T.Goal = CurGoal;
  }
  SaveAndRestore<unsigned> Level(Chain, Chain + 1);
  if (Chain > MaxChain)
    fatal("the chain of prerequisites is longer than " + Twine(MaxChain));
  if (interruption())
    endInterrupted();
  T.State = Target::Active;
  debug('v', "Considering target file '" + T.Name + "'.");
  if (Parent)
    Ready.erase({T.Order, &T});
  // What makes one of its companions makes this one as well.
  for (const std::string &N : T.Also)
    if (Target *A = findTarget(N); A && A->State == Target::Running) {
      A->Waiters.push_back(&T);
      ++T.Missing;
      T.State = Target::Waiting;
      return false;
    }
  if (!Opts.OldFiles.empty()) {
    stat(T);
    if (T.Old) { // whatever it depends on
      finishTarget(T, true, false);
      return true;
    }
  }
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
        T.Rules[0].Default = true;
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
    complain(Program + ": *** " + M + "." + (Opts.KeepGoing ? "" : "  Stop.") +
             "\n");
    finishTarget(T, false, false);
    if (!Opts.KeepGoing)
      StopStarting = true;
    return true;
  }
  while (T.RuleIndex < T.Rules.size()) {
    switch (updateRule(T, T.Rules[T.RuleIndex])) {
    case Step::Wait:
      T.State = T.Missing ? Target::Waiting : Target::New;
      return false;
    case Step::Started:
      if (T.State == Target::Running)
        return false;
      if (T.State == Target::Done)
        return true;
      // Its recipe is through, but there are more rules.
      Ready.erase({T.Order, &T});
      T.State = Target::Active;
      continue;
    case Step::Done:
      break;
    }
    if (T.Failed)
      break;
    ++T.RuleIndex;
  }
  finishTarget(T, !T.Failed, T.Updated);
  return true;
}

bool Make::updateDep(Target &DT, Target &Parent, Target &T) {
  if (update(DT, &Parent))
    return true;
  if (DT.State != Target::New) { // New: nothing more is started
    DT.Waiters.push_back(&T);
    ++T.Missing;
  }
  return false;
}

bool Make::needIntermediate(Target &T, sys::TimePoint<> Made, Target &For) {
  if (T.Checking)
    return true; // update() reports the circle
  if (T.Fresh && Made >= *T.Fresh)
    return false;
  if (T.Stale && Made <= *T.Stale)
    return true;
  SaveAndRestore<bool> Checking(T.Checking, true);
  SaveAndRestore<unsigned> Level(Chain, Chain + 1);
  if (Chain > MaxChain)
    fatal("the chain of prerequisites is longer than " + Twine(MaxChain));
  if (!T.Order) {
    T.Order = ++NextOrder;
    T.Goal = CurGoal;
  }
  searchImplicit(T);
  unsigned Before = For.Missing;
  bool Need = false;
  for (RuleInst &R : T.Rules) {
    lateExpand(T, R);
    for (const Dep &D : R.Deps) {
      if (D.Wait && For.Missing != Before)
        break;
      Target &DT = target(D.Name);
      stat(DT);
      if ((DT.Intermediate || AllSecondary) && !DT.Phony && !DT.Exists &&
          DT.State == Target::New && !DT.Rules.empty()) {
        if (!DT.Parent)
          DT.Parent = &T;
        bool Below = needIntermediate(DT, Made, For);
        Need |= Below && !D.OrderOnly;
        continue;
      }
      if (DT.State == Target::Active)
        continue;
      if (!updateDep(DT, T, For)) {
        if (NotParallel || StopStarting)
          return Need;
        continue;
      }
      Need |= DT.Failed;
      if (!D.OrderOnly)
        Need |= !DT.Exists || DT.Time > Made;
    }
  }
  if (For.Missing == Before)
    (Need ? T.Stale : T.Fresh) = Made;
  return Need;
}

/// Done when T.Rules[RuleIndex] needs nothing more.
Make::Step Make::updateRule(Target &T, RuleInst &R) {
  lateExpand(T, R);
  bool DepFailed = false;
  stat(T);
  sys::TimePoint<> Made = madeAt(T);
  if (T.Grouped) // as old as the oldest of them
    for (const std::string &N : T.Also) {
      Target &A = target(N);
      stat(A);
      if (A.Exists)
        Made = std::min(Made, madeAt(A));
    }
  if (!T.Exists && !T.Phony)
    debug('b', "File '" + T.Name + "' does not exist.");
  bool Serial = NotParallel || NotParallelSet.count(T.Name);
  std::vector<Target *> Skipped; // missing intermediate files
  SmallVector<Dep *, 16> Turn;
  for (Dep &D : R.Deps)
    Turn.push_back(&D);
  if (!Opts.Shuffle.empty())
    llvm::stable_sort(Turn, [](Dep *A, Dep *B) { return A->Rank < B->Rank; });
  for (Dep *DP : Turn) {
    Dep &D = *DP;
    if (D.Wait && T.Missing)
      break;
    Target &DT = target(D.Name);
    if (DT.State == Target::Active) {
      if (&DT != &T || !RemakingMakefiles)
        complain(Program + ": Circular " + T.Name + " <- " + DT.Name +
                 " dependency dropped.\n");
      D.Dropped = true;
      continue;
    }
    // A missing intermediate file is made only if what it comes from is
    // newer than this target.
    if ((DT.Intermediate || (AllSecondary && !DT.Phony)) &&
        DT.State == Target::New && T.Exists && !Opts.AlwaysMake) {
      stat(DT);
      if (!DT.Exists) {
        if (!DT.Parent)
          DT.Parent = &T;
        unsigned Before = T.Missing;
        bool Need = needIntermediate(DT, Made, T);
        if (T.Missing != Before || StopStarting) {
          if (Serial || StopStarting)
            break;
          continue;
        }
        if (!Need) {
          Skipped.push_back(&DT);
          continue;
        }
      }
    }
    if (!updateDep(DT, T, T)) {
      if (Serial)
        break;
    } else if (DT.Failed) {
      DepFailed = true;
      if (!Opts.KeepGoing)
        break;
    }
    if (StopStarting)
      break;
  }
  llvm::erase_if(R.Deps, [](const Dep &D) { return D.Dropped; });
  if (T.Missing)
    return Step::Wait;
  if (DepFailed || (StopStarting && !Opts.KeepGoing)) {
    T.Failed = true;
    if (DepFailed && Opts.KeepGoing && !T.Parent && !RemakingMakefiles &&
        !NeedsUpdate) {
      complain(Program + ": Target '" + T.Name +
               "' not remade because of errors.\n");
    }
    return Step::Done;
  }

  bool Always = Opts.AlwaysMake && !(RemakingMakefiles && Opts.Restarts);
  bool Must =
      T.Phony || !T.Exists || Always || (T.DoubleColon && R.Deps.empty());
  for (Dep &D : R.Deps) {
    Target &DT = target(D.Name);
    if (DT.State != Target::Done && !DT.Exists)
      continue; // an intermediate file that is not needed
    stat(DT);
    D.Changed = !D.OrderOnly && (Always || DT.Phony || !DT.Exists ||
                                 !T.Exists || DT.Time > Made);
    // A new member has the time of its file, which may be older than the
    // library.
    if (StringRef L, M; DT.Remade && !D.OrderOnly && splitMember(D.Name, L, M))
      D.Changed |= L == T.Name;
    if (D.OrderOnly)
      continue;
    if (T.Exists && D.Changed)
      debug('b', "Prerequisite '" + D.Name + "' is newer than target '" +
                     T.Name + "'.");
    else if (T.Exists)
      debug('v', "Prerequisite '" + D.Name + "' is older than target '" +
                     T.Name + "'.");
    Must |= D.Changed;
  }
  if (T.Grouped)
    for (const std::string &N : T.Also) {
      const Target &A = target(N);
      Must |= !A.Exists && !A.Phony;
    }
  if (!Must) {
    debug('v', "No need to remake target '" + T.Name + "'.");
    return Step::Done;
  }
  // The recipe runs for another reason, so it needs these after all.
  if (!Skipped.empty()) {
    for (Target *DT : Skipped)
      if (!updateDep(*DT, T, T) && (NotParallel || StopStarting))
        break;
    return T.Missing || StopStarting ? Step::Wait : updateRule(T, R);
  }
  if (StringRef L, M; T.Path != T.Name && !splitMember(T.Name, L, M)) {
    // A file from another directory is made here, unless GPATH names it.
    StringRef Dir = sys::path::parent_path(T.Path);
    if (llvm::none_of(splitWords(lookup("GPATH")), [&](StringRef G) {
          return llvm::is_contained(splitPathList(G.rtrim('/')), Dir) ||
                 G.rtrim('/') == Dir;
        }))
      T.Path = T.Name;
  }
  debug('b', "Must remake target '" + T.Name + "'.");
  if (!R.Commands) {
    T.Updated = true;
    return Step::Done;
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

/// True if -l keeps more recipes from starting.
bool Make::overloaded() {
  if (Opts.Load < 0)
    return false;
#ifdef _WIN32
  if (!std::exchange(LoadWarned, true))
    complain(Program + ": cannot enforce load limits on this operating "
                       "system\n");
  return false;
#else
  double L = 0;
  if (::getloadavg(&L, 1) != 1)
    return false;
  // It takes the system some time to notice what was started.
  auto Now = std::chrono::steady_clock::now();
  if (Now - LoadTime > std::chrono::seconds(1)) {
    LoadTime = Now;
    StartedNow = 0;
  }
  return L + StartedNow >= Opts.Load;
#endif
}

void Make::debug(char Kind, const Twine &M) {
  if (Opts.debug(Kind))
    say(std::string(Chain, ' ') + M + "\n");
}

/// Runs the recipe: Started, or Done if there was nothing to run.  Waits for a
/// free slot.
Make::Step Make::startJob(Target &T, RuleInst &R) {
  std::string Archive;
  if (StringRef L, M; splitMember(T.Path, L, M))
    Archive = L.str();
  bool Token = false;
  while (Running && !StopStarting) {
    // ar cannot replace two members of one library at the same time.
    if (NotParallel || BusyArchives.count(Archive)) {
      reap(true);
    } else if (Server->active()) {
      if (overloaded()) {
        PollTime = 200;
        reap(true);
        PollTime = 0;
        continue;
      }
      if ((Token = Server->acquire()))
        break;
      PollTime = 5;
      reap(true);
      PollTime = 0;
    } else if (Opts.Jobs && Running >= Opts.Jobs) {
      reap(true);
    } else if (overloaded()) {
      PollTime = 200;
      reap(true);
      PollTime = 0;
    } else {
      break;
    }
  }
  if (StopStarting && !Opts.KeepGoing) {
    if (Token)
      Server->release();
    return Step::Wait;
  }

  auto J = std::make_unique<Job>();
  J->T = &T;
  J->Loc = R.Commands->Loc;
  J->HasToken = Token;
  J->Output = newOutput();
  J->Archive = Archive;
  Output = J->Output.get();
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
  // Another interpreter gets the lines after the first as they are.
  bool Raw1 = false;
  bool Recursive = false; // one of the lines calls $(MAKE)
  if (OneShell) {
    std::string Sh = StringRef(lookup("SHELL")).rtrim().str();
    StringRef B = StringRef(Sh).substr(StringRef(Sh).find_last_of("/\\") + 1);
    B.consume_back_insensitive(".exe");
    Raw1 =
        !is_contained({"sh", "bash", "dash", "ksh", "rksh", "zsh", "ash"}, B);
  }
  for (size_t I = 0; I < R.Commands->Lines.size(); ++I) {
    std::string Raw = joinInReferences(R.Commands->Lines[I]);
    CommandLine Base;
    Loc.Line = Base.Line = R.Commands->Numbers[I];
    Base.Silent = Silent;
    Base.Ignore = Ignore;
    Base.Always = StringRef(Raw).contains("$(MAKE)") ||
                  StringRef(Raw).contains("${MAKE}");
    Recursive |= Base.Always;
    StringRef S = Raw;
    if (Raw1 && I) {
      CommandLine C = Base;
      C.Text = Expand(S);
      J->Lines.push_back(std::move(C));
      continue;
    }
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
    const Variable *V = find(".SHELLFLAGS");
    J->PosixFlags = Posix && V && V->From == Origin::Default;
  }
  Scopes = std::move(SavedScopes);
  Loc = Save;
  if (OneShell && J->Lines.size() > 1) {
    CommandLine C = J->Lines[0];
    for (size_t I = 1; I < J->Lines.size(); ++I)
      C.Text += "\n" + J->Lines[I].Text;
    C.Always |= Recursive;
    J->Lines = {C};
  }
  Output = nullptr;
  if (!HasText && J->Output)
    showOutput(*J->Output);
  T.Updated = true;
  // Lines that call make again run even so.
  bool Recurses = llvm::any_of(J->Lines, [](auto &C) { return C.Always; });
  if (HasText && Opts.Question && !Recurses) {
    if (Token)
      Server->release();
    NeedsUpdate = T.Failed = true;
    StopStarting |= !Opts.KeepGoing;
    return Step::Done;
  }
  if (!HasText || (Opts.Touch && !Recurses)) {
    if (Token)
      Server->release();
    if (HasText)
      touch(T);
    return Step::Done;
  }
  if (Opts.debug('w')) {
    std::string At =
        R.Commands->Loc.File == "<builtin>"
            ? "<builtin>"
            : R.Commands->Loc.File + ":" + std::to_string(R.Commands->Loc.Line);
    std::string Newer = A["?"].Value;
    say(At + (Newer.empty() ? ": target '" : ": update target '") + T.Name +
        (Newer.empty() ? "' does not exist" : "' due to: " + Newer) + "\n");
  }
  ++StartedNow;
  AnyCommands = true;
  Strings Files = T.Also;
  Files.push_back(T.Name);
  for (const std::string &N : Files)
    if (fs::file_status St; !fs::status(joinPath(Cwd, N), St))
      J->Before[N] = St.getLastModificationTime();
  enterDirectory();
  outs().flush();
  T.State = Target::Running;
  for (const std::string &N : T.Also)
    target(N).State = Target::Running;
  ++Running;
  if (!Archive.empty())
    BusyArchives.insert(Archive);
  GoalStarted[T.Goal] = true;
  Job *P = J.release();
  if (P->Output && !synced(*P, P->Lines[0]))
    showOutput(*P->Output);
  echo(*P, P->Lines[0]);
  if (P->Lines.size() == 1 && StringRef(P->Lines[0].Text).trim() == ":") {
    // Stands for "no recipe" in many makefiles; it needs no shell.
    std::lock_guard<std::mutex> Lock(Mu);
    Finished.emplace_back(P);
  } else {
    // Not before P has its thread may it be taken as finished.
    std::lock_guard<std::mutex> Lock(Mu);
    P->Thread = llvm::thread([this, P] {
      runJob(*P);
      std::lock_guard<std::mutex> L(Mu);
      Finished.emplace_back(P);
      CV.notify_all();
    });
  }
  // With one job, make does not look any further until it has ended.
  if (oneJob())
    while (T.State == Target::Running)
      reap(true);
  return Step::Started;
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
                  const Strings &Env, const FileRef (&FDs)[3], bool &Signaled) {
  // SHELL may hold arguments of its own.
  Strings FlagList = splitQuoted(Flags);
  StringRef Base = StringRef(Shell).trim();
  size_t S = Base.find_last_of("/\\");
  if (S != StringRef::npos)
    Base = Base.substr(S + 1);
  if (Base.ends_with_insensitive(".exe"))
    Base = Base.drop_back(4);
  std::string Path;
  for (const std::string &E : Env)
    if (StringRef(E).take_front(5).equals_insensitive("PATH="))
      Path = E.substr(5);
  std::string P = findProgram(Shell, Path, Cwd);
  // A makefile that asks for one of these may need what POSIX does not have,
  // so the built-in shell only stands in for a missing one.
  bool More = Base == "bash" || Base == "ksh" || Base == "zsh";
  if (More && P.empty())
    P = findProgram(Base, Path, Cwd);
  if (Base == "sh" || Base == "dash" || (More && P.empty())) {
    // Without -c, the script would be the name of a file.
    if (any_of(FlagList, [](StringRef F) {
          return F.size() > 1 && F[0] == '-' && F[1] != '-' && F.contains('c');
        }))
      return runShellScript(Text, Cwd, Env, FDs, {}, FlagList, Base == "bash",
                            &Signaled);
  }
  Strings Args = {Shell};
  if (P.empty()) {
    Args = splitQuoted(Shell);
    P = Args.empty() ? "" : findProgram(Args[0], Path, Cwd);
  }
  std::string Err = "not found";
  if (Base.equals_insensitive("cmd"))
    FlagList = {"/c"};
  Args.insert(Args.end(), FlagList.begin(), FlagList.end());
  Args.push_back(Text.str());
  int RC = P.empty() ? -1
                     : runProcess(P, Args, Env, Cwd, FDs, &Err, currentUmask(),
                                  nullptr, nullptr, &Signaled);
  if (RC < 0) {
    if (FDs[2])
      if (FDs[2])
        writeFD(FDs[2]->fd(), Shell + ": " + Err + "\n");
    return 127;
  }
  return RC;
}

/// What -t does instead of a recipe; false where it fails.
bool Make::touch(Target &T) {
  if (T.Phony)
    return true;
  say("touch " + T.Name + "\n");
  AnyCommands = true;
  if (Opts.DryRun)
    return true;
  std::string Err, P = joinPath(Cwd, T.Name);
  bool Ok;
  if (StringRef L, M; splitMember(T.Path, L, M)) {
    Ok = touchMember(joinPath(Cwd, L), M);
  } else if ((Ok = openFile(P, OpenMode::Append, &Err) != nullptr)) {
    if (std::error_code EC = setFileTimes(P, FileTime(), FileTime())) {
      Err = EC.message();
      Ok = false;
    }
  }
  if (!Ok) {
    complain(Program + ": cannot touch '" + T.Name + "'" +
             (Err.empty() ? "" : ": " + Err) + "\n");
    T.Failed = true;
    StopStarting |= !Opts.KeepGoing;
  }
  return Ok;
}

bool Make::oneJob() const {
  return NotParallel || (Opts.Jobs == 1 && !Server->active());
}

bool Make::synced(const Job &J, const CommandLine &C) const {
  // A recursive make holds back the output of its own recipes.
  return J.Output && (Opts.Sync == MakeOptions::SyncRecurse || !C.Always);
}

void Make::echo(const Job &J, const CommandLine &C) {
  if ((Opts.Touch || Opts.Question) && !C.Always)
    return;
  if (Opts.DryRun || !C.Silent || Opts.debug('p')) {
    if (synced(J, C))
      writeFD(J.Output->out()->fd(), C.Text + "\n");
    else
      writeOutput(C.Text + "\n");
  }
}

static std::string signalText(int N) {
#ifndef _WIN32
  if (const char *T = ::strsignal(N))
    return T;
#endif
  return "Signal " + std::to_string(N);
}

void Make::runJob(Job &J) {
  llvm::scope_exit Show([&] {
    if (J.Output)
      showOutput(*J.Output);
  });
  for (const CommandLine &C : J.Lines) {
    bool Sync = synced(J, C);
    if (&C != &J.Lines[0]) {
      if (J.Output && (!Sync || Opts.Sync == MakeOptions::SyncLine))
        showOutput(*J.Output);
      echo(J, C);
    }
    FileRef FDs[3] = {stdFile(0), Sync ? J.Output->out() : stdFile(1),
                      Sync ? J.Output->err() : stdFile(2)};
    if (Opts.Question && !C.Always) {
      J.Status = 1;
      J.Question = true;
      return;
    }
    if ((Opts.DryRun || Opts.Touch) && !C.Always)
      continue;
    if (int N = interruption()) {
      J.Status = 128 + N;
      J.Signaled = true;
      return;
    }
    J.Ran = true;
    bool Signaled = false;
    int RC = runRecipeLine(C.Text, J.Shell,
                           C.Ignore && J.PosixFlags ? "-c" : J.Flags, Cwd,
                           *J.Env, FDs, Signaled);
    if (!RC)
      continue;
    if (Opts.Question && RC == 1) {
      J.Status = 1;
      J.Question = true;
      return;
    }
    // An interruption is no error of the command, which -i would let pass.
    const bool Ignore = C.Ignore && !interruption();
    std::string Why = "Error " + std::to_string(RC);
    if (Signaled && RC > 128) {
      Why = signalText(RC - 128);
      J.Signaled |= !Ignore;
    }
    std::string M = Program + ": " + (Ignore ? "" : "*** ") + "[" + J.Loc.File +
                    (C.Line ? ":" + std::to_string(C.Line) : "") + ": " +
                    J.T->Name + "] " + Why + (Ignore ? " (ignored)" : "") +
                    (Opts.Shuffle.empty() ? "" : " shuffle=" + Opts.Shuffle) +
                    "\n";
    if (!Quiet && FDs[2])
      writeFD(FDs[2]->fd(), M);
    if (!Ignore) {
      J.Status = RC;
      return;
    }
  }
}

/// Removes what a failed recipe has left half done, but not what it did not
/// touch.
void Make::deleteOnError(const Job &J) {
  Strings Files = {J.T->Name};
  Files.insert(Files.end(), J.T->Also.begin(), J.T->Also.end());
  for (const std::string &N : Files) {
    std::string P = joinPath(Cwd, N);
    fs::file_status St;
    if (target(N).Phony || precious(N) || fs::status(P, St) ||
        St.type() != fs::file_type::regular_file)
      continue;
    auto It = J.Before.find(N);
    if (It != J.Before.end() && It->second == St.getLastModificationTime())
      continue;
    complain(Program + ": *** Deleting file '" + N + "'\n");
    fs::remove(P);
  }
}

void Make::reap(bool Wait) {
  std::vector<std::unique_ptr<Job>> Done;
  {
    std::unique_lock<std::mutex> L(Mu);
    if (Finished.empty() && Wait) {
      if (PollTime)
        CV.wait_for(L, std::chrono::milliseconds(PollTime));
      else
        CV.wait(L, [&] { return !Finished.empty(); });
    }
    Done.swap(Finished);
  }
  for (auto &J : Done) {
    if (J->Thread.joinable())
      J->Thread.join();
    --Running;
    if (J->HasToken)
      Server->release();
    BusyArchives.erase(J->Archive);
    Target &T = *J->T;
    T.State = Target::New;
    // All rules of a double-colon target compare with the time it had before.
    if (!T.DoubleColon)
      T.TimeKnown = false;
    if (Opts.Touch && !J->Status &&
        !llvm::all_of(J->Lines, [](auto &C) { return C.Always; }))
      touch(T);
    if (Opts.DryRun && (!T.DoubleColon || T.RuleIndex + 1 >= T.Rules.size())) {
      // Taken as made just now.
      T.TimeKnown = true;
      T.Exists = !T.Phony;
      T.Time = std::chrono::time_point_cast<std::chrono::nanoseconds>(
          std::chrono::system_clock::now());
    }
    if (J->Status) {
      T.Failed = true;
      NeedsUpdate |= J->Question;
      if (DeleteOnError || J->Signaled || interruption())
        deleteOnError(*J);
      if (!Opts.KeepGoing)
        StopStarting = true;
    }
    ++T.RuleIndex;
    for (const std::string &N : T.Also)
      if (target(N).State == Target::Running)
        target(N).State = Target::New;
    if (!T.Failed)
      debug('b', "Successfully remade target file '" + T.Name + "'.");
    debug('j', (J->Status ? "Reaping losing child for '"
                          : "Reaping winning child for '") +
                   T.Name + "'.");
    if (T.Failed || T.RuleIndex >= T.Rules.size()) {
      bool Dry = Opts.DryRun;
      finishTarget(T, !T.Failed, !Dry);
      // What was there before stays.
      if (T.Intermediate && !T.Failed && !Dry && !J->Before.count(T.Name))
        Intermediates.push_back(T.Name);
    } else {
      Ready.insert({T.Order, &T});
    }
  }
}

void Make::waitForJobs() {
  PollTime = 0;
  while (Running)
    reap(true);
}

void Make::endInterrupted() {
  // An interruption has reached the programs as well, or was passed on; they
  // may have something to put in order.  The recipes that did not get to
  // their end have their targets removed.
  int Signal = interruption();
  waitForJobs();
  removeIntermediates({});
  Server.reset();
  outs().flush();
  finishBackground();
  dieOf(Signal);
}

void Make::reportGoals(const std::vector<Target *> &Goals, size_t N) {
  if (!GoalDone)
    return;
  GoalDone = false;
  for (size_t I = 0; I < N; ++I) {
    if (!Goals[I] || GoalTold[I] || Goals[I]->State != Target::Done)
      continue;
    Target &T = *Goals[I];
    GoalTold[I] = true;
    if (!Report || T.Failed || GoalStarted[GoalBase + I] || Opts.Silent ||
        Opts.Question)
      continue;
    bool NoRecipe = T.Phony || llvm::none_of(T.Rules, [](const RuleInst &R) {
                      return bool(R.Commands);
                    });
    if (NoRecipe)
      say(Program + ": Nothing to be done for '" + T.Name + "'.\n");
    else
      say(Program + ": '" + (T.Remade ? T.Name : T.Path) +
          "' is up to date.\n");
  }
}

bool Make::finishGoals(const std::vector<Target *> &Goals, size_t N) {
  size_t First = 0;
  for (;;) {
    reap(false);
    reportGoals(Goals, N);
    if (interruption())
      endInterrupted();
    if (StopStarting)
      return false;
    while (First < N && (!Goals[First] || Goals[First]->State == Target::Done))
      ++First;
    if (First == N)
      return true;
    if (!Ready.empty()) {
      Target *T = Ready.begin()->second;
      Ready.erase(Ready.begin());
      CurGoal = T->Goal;
      update(*T, nullptr);
    } else if (Running) {
      reap(true);
    } else {
      fatal("internal error: '" + Goals[First]->Name +
            "' waits for something that does not run");
    }
  }
}

int Make::runGoals(const Strings &Names, bool Tell) {
  SaveAndRestore<bool> SaveReport(Report, Tell);
  Strings Goals = Names;
  if (!Opts.Shuffle.empty() && !NotParallel && !is_contained(Goals, ".WAIT")) {
    std::vector<Dep> D;
    addDeps(D, Goals, false);
    shuffle(D);
    llvm::stable_sort(D, [](auto &A, auto &B) { return A.Rank < B.Rank; });
    for (size_t I = 0; I < D.size(); ++I)
      Goals[I] = D[I].Name;
  }
  std::vector<Target *> L;
  for (const std::string &G : Goals)
    L.push_back(G == ".WAIT" ? nullptr
                             : &target(plainName(G).empty() ? StringRef(G)
                                                            : plainName(G)));
  GoalBase = GoalStarted.size();
  GoalStarted.resize(GoalBase + L.size());
  GoalTold.assign(L.size(), false);
  for (Target *T : L)
    if (T)
      T->IsGoal = true;
  bool Ok = true;
  for (size_t I = 0; I < L.size() && Ok; ++I) {
    if (!L[I]) { // .WAIT
      Ok = finishGoals(L, I);
      continue;
    }
    CurGoal = GoalBase + I;
    bool Before = std::exchange(AnyCommands, false);
    update(*L[I], nullptr);
    if (AnyCommands)
      GoalStarted[CurGoal] = true;
    AnyCommands |= Before;
    GoalDone = true;
    reportGoals(L, I + 1);
    Ok = !StopStarting;
  }
  if (Ok && finishGoals(L, L.size())) {
    waitForJobs();
    return AnyFailed ? 2 : 0;
  }
  if (interruption())
    endInterrupted();
  reap(false);
  if (Running && Report && !Opts.Question)
    complain(Program + ": *** Waiting for unfinished jobs....\n");
  waitForJobs();
  if (interruption())
    endInterrupted();
  return 2;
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
  Server = std::make_unique<JobServer>(Opts.Jobs, Opts.JobserverAuth,
                                       Opts.JobserverPipe);
  enterDirectory();
  if (Opts.JobsForced && Opts.Jobs != 1 && !Opts.Restarts)
    complain(Program + ": warning: -j" + Twine(Opts.Jobs) +
             " forced in submake: resetting jobserver mode\n");
  if (!Opts.JobserverAuth.empty() && !Server->active()) {
    Opts.Jobs = 1;
    complain(Program + ": warning: jobserver unavailable: using -j1 (add '+' "
                       "to parent make rule)\n");
  }
  outs().flush();
  RemakingMakefiles = true;
  debug('b', "Updating makefiles....");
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
    // A rule without a recipe matters if it says what a missing file needs.
    if (llvm::none_of(T.Rules, [&](const RuleInst &R) {
          return R.Commands || (!R.Deps.empty() && Needed.count(T.Name) &&
                                !fs::exists(joinPath(Cwd, T.Name)));
        }))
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
    // What "-include" cannot get is no error.
    Strings Optional;
    for (const std::string &G : Goals)
      if (!Needed.count(G))
        Optional.push_back(G);
    llvm::erase_if(Goals,
                   [&](const std::string &G) { return !Needed.count(G); });
    if (!Goals.empty())
      runGoals(Goals, false);
    Quiet = true;
    if (!Optional.empty())
      runGoals(Optional, false);
    Quiet = false;
    Goals.insert(Goals.end(), Optional.begin(), Optional.end());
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
        std::set<std::string> Seen;
        std::string Why = whyNoRule(T, Seen);
        if (!Why.empty())
          complain(Program + ": *** " + Why + (KG ? "." : ".  Stop.") + "\n");
        if (!KG)
          stop();
        complain(Program + ": Failed to remake makefile '" + G + "'.\n");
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
    std::string Why = "No rule to make target '" + M.first + "'";
    if (Target *T = findTarget(plainName(M.first)); T && T->IsTarget) {
      if (!T->Failed && !T->DoubleColon)
        continue;
      std::set<std::string> Seen;
      if (T->Failed)
        Why = whyNoRule(*T, Seen); // empty: a recipe failed, as reported
    }
    if (!M.second.File.empty())
      complain(M.second.File + ":" + Twine(M.second.Line) + ": " + M.first +
               ": No such file or directory\n");
    if (!Why.empty())
      complain(Program + ": *** " + Why + ".  Stop.\n");
    stop();
  }
  return false;
}

/// -p: what has been read, in the form of a makefile.
void Make::printData() {
  std::string O = "# Make data base\n\n# Variables\n\n";
  std::map<std::string, const Variable *> Sorted;
  for (const auto &G : Globals)
    Sorted[G.first().str()] = &G.second;
  for (const auto &[N, V] : Sorted) {
    static const char *const From[] = {"default",      "environment",
                                       "makefile",     "environment under -e",
                                       "command line", "'override' directive",
                                       "automatic"};
    O += std::string("# ") + From[static_cast<int>(V->From)] + "\n";
    if (StringRef(V->Value).contains('\n'))
      O += "define " + N + (V->Recursive ? "" : " :=") + "\n" + V->Value +
           "\nendef\n";
    else
      O += N + (V->Recursive ? " = " : " := ") + V->Value + "\n";
  }
  auto Recipes = [&](const RecipeRef &R) {
    if (!R)
      return;
    O += "#  recipe to execute (" +
         (R->Loc.File == "<builtin>" ? std::string("built-in")
                                     : "from '" + R->Loc.File + "', line " +
                                           std::to_string(R->Loc.Line)) +
         "):\n";
    for (const std::string &L : R->Lines)
      O += "\t" + L + "\n";
  };
  O += "\n# Implicit Rules\n";
  for (const PatternRule &P : Patterns) {
    O += "\n" + llvm::join(P.Targets, " ") + (P.Terminal ? "::" : ":");
    for (const std::string &D : P.Deps)
      O += " " + D;
    if (!P.OrderOnly.empty())
      O += " | " + llvm::join(P.OrderOnly, " ");
    O += "\n";
    Recipes(P.Commands);
  }
  O += "\n# Files\n";
  std::map<std::string, const Target *> Files;
  for (const auto &T : Targets)
    Files[T.first().str()] = T.second.get();
  for (const auto &[N, T] : Files) {
    if (!T->IsTarget)
      O += "\n# Not a target:";
    if (T->Rules.empty())
      O += "\n" + N + ":\n";
    for (const RuleInst &R : T->Rules) {
      O += "\n" + N + (T->DoubleColon ? "::" : ":");
      bool Bar = false;
      for (const Dep &D : R.Deps) {
        if (D.OrderOnly && !std::exchange(Bar, true))
          O += " |";
        O += " " + D.Name;
      }
      O += "\n";
      if (T->Phony)
        O += "#  Phony target (prerequisite of .PHONY).\n";
      Recipes(R.Commands);
    }
  }
  say(O + "\n# Finished Make data base\n");
}

int Make::build() {
  Strings Goals = Opts.Goals;
  if (llvm::all_of(Goals, [](const std::string &G) { return G == ".WAIT"; })) {
    std::string G = DefaultGoal;
    if (G.empty()) {
      if (Opts.PrintData)
        printData();
      complain(Program + (MakefileList.empty()
                              ? ": *** No targets specified and no makefile "
                                "found.  Stop.\n"
                              : ": *** No targets.  Stop.\n"));
      leaveDirectory();
      outs().flush();
      return 2;
    }
    Goals.push_back(G);
  }
  debug('b', "Updating goal targets....");
  int RC = runGoals(Goals, true);
  if (MakefileFailed)
    RC = 2;
  if (NeedsUpdate && !MakefileFailed)
    RC = 1;
  removeIntermediates(Goals);
  if (Opts.PrintData)
    printData();
  leaveDirectory();
  outs().flush();
  return RC;
}

void Make::removeIntermediates(const Strings &Goals) {
  std::string Removed;
  for (const std::string &N : Intermediates) {
    if (precious(N) || secondary(N) || is_contained(Goals, N))
      continue;
    if (!fs::remove(joinPath(Cwd, N), false))
      Removed += " " + N;
  }
  if (!Removed.empty() && !Opts.Silent)
    say("rm" + Removed + "\n");
  Intermediates.clear();
}

} // namespace gmake
