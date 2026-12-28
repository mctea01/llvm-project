//===- llvm-gmake.cpp - GNU make compatible program maintenance utility ---===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Runs GNUmakefiles without GNU make, a shell or Unix utilities.  Recipes and
// $(shell ...) go to a POSIX shell interpreter in this process (Shell.h) with
// the common utilities built in.
//
// Under another name the program is that tool: "sh" or, for example, "sed".
// "llvm-gmake --applet NAME ARGS..." does the same.
//
//===----------------------------------------------------------------------===//

#include "Make.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#ifndef _WIN32
#include <csignal>
#endif

using namespace llvm;

namespace gmake {

static const char Usage[] =
    "OVERVIEW: GNU make compatible program maintenance utility with a "
    "built-in POSIX shell\n\n"
    "USAGE: llvm-gmake [options] [target...] [NAME=value...]\n\n"
    "OPTIONS:\n"
    "  -f FILE, --file=FILE       read FILE as a makefile\n"
    "  -C DIR, --directory=DIR    change to DIR first\n"
    "  -j [N], --jobs[=N]         run N recipes at once\n"
    "  -k, --keep-going           go on after an error\n"
    "  -n, --dry-run              print the recipes without running them\n"
    "  -s, --silent               do not print the recipes\n"
    "  -B, --always-make          take every target as out of date\n"
    "  -e, --environment-overrides\n"
    "  -i, --ignore-errors\n"
    "  -I DIR, --include-dir=DIR\n"
    "  -o FILE, --old-file=FILE\n"
    "  -p, --print-data-base\n"
    "  -q, --question\n"
    "  -r, --no-builtin-rules\n"
    "  -R, --no-builtin-variables\n"
    "  -t, --touch\n"
    "  -w, --print-directory, --no-print-directory\n"
    "  -W FILE, --what-if=FILE\n"
    "  --warn-undefined-variables\n"
    "  --applet NAME [ARGS...]    run a built-in utility or sh\n"
    "  --list-applets\n"
    "  -v, --version\n";

/// Takes over Args; FromEnv is set for MAKEFLAGS.
static bool parseArgs(const Strings &Args, MakeOptions &O, Strings &Dirs,
                      bool FromEnv) {
  static const std::pair<const char *, const char *> Long[] = {
      {"file", "f:"},
      {"makefile", "f:"},
      {"directory", "C:"},
      {"jobs", "j?"},
      {"keep-going", "k"},
      {"no-keep-going", "S"},
      {"stop", "S"},
      {"dry-run", "n"},
      {"just-print", "n"},
      {"recon", "n"},
      {"silent", "s"},
      {"quiet", "s"},
      {"no-silent", "\1"},
      {"always-make", "B"},
      {"environment-overrides", "e"},
      {"ignore-errors", "i"},
      {"include-dir", "I:"},
      {"old-file", "o:"},
      {"assume-old", "o:"},
      {"what-if", "W:"},
      {"assume-new", "W:"},
      {"new-file", "W:"},
      {"print-data-base", "p"},
      {"question", "q"},
      {"no-builtin-rules", "r"},
      {"no-builtin-variables", "R"},
      {"touch", "t"},
      {"print-directory", "w"},
      {"no-print-directory", "\2"},
      {"warn-undefined-variables", "\3"},
      {"jobserver-auth", "\4:"},
      {"jobserver-fds", "\4:"},
      {"output-sync", "O?"},
      {"load-average", "l?"},
      {"max-load", "l?"},
      {"debug", "D?"},
      {"trace", "\5"},
      {"eval", "\6:"},
      {"shuffle", "b"},
      {"help", "h"},
      {"version", "v"},
  };
  auto Apply = [&](char C, StringRef V) {
    switch (C) {
    case 'f':
      O.Makefiles.push_back(V.str());
      break;
    case 'C':
      Dirs.push_back(V.str());
      break;
    case 'j':
      O.JobsGiven = true;
      O.Jobs = 0;
      if (!V.empty() && (V.getAsInteger(10, O.Jobs) || O.Jobs == 0)) {
        errs() << "llvm-gmake: the '-j' option requires a positive integer "
                  "argument\n";
        return false;
      }
      if (!FromEnv)
        O.JobserverAuth.clear();
      break;
    case 'k':
      O.KeepGoing = true;
      break;
    case 'S':
      O.KeepGoing = false;
      break;
    case 'n':
      O.DryRun = true;
      break;
    case 's':
      O.Silent = true;
      break;
    case 1:
      O.Silent = false;
      break;
    case 'B':
      O.AlwaysMake = true;
      break;
    case 'e':
      O.EnvOverrides = true;
      break;
    case 'i':
      O.IgnoreErrors = true;
      break;
    case 'I':
      if (!is_contained(O.IncludeDirs, V))
        O.IncludeDirs.push_back(V.str());
      break;
    case 'o':
      O.OldFiles.push_back(V.str());
      break;
    case 'W':
      O.NewFiles.push_back(V.str());
      break;
    case 'p':
      O.PrintData = true;
      break;
    case 'q':
      O.Question = true;
      break;
    case 'r':
      O.NoRules = true;
      break;
    case 'R':
      O.NoRules = O.NoVars = true;
      break;
    case 't':
      O.Touch = true;
      break;
    case 'w':
      O.PrintDir = 1;
      break;
    case 2:
      O.PrintDir = 0;
      break;
    case 3:
      O.WarnUndefined = true;
      break;
    case 4:
      O.JobserverAuth = V.str();
      break;
    case 6:
      if (!is_contained(O.Evals, V))
        O.Evals.push_back(V.str());
      break;
    case 'E':
      O.Evals.push_back(V.str());
      break;
    case 'd':
      if (V.empty() && !StringRef(O.Debug).contains('d'))
        O.Debug = "d";
      break;
    case 'D':
      O.Sync = (" --debug=" + V).str();
      break;
    case 'O':
      O.Sync = (" -O" + V).str();
      break;
    case 'l':
      O.Load = V.empty() ? "" : (" -l" + V).str();
      break;
    case 'h':
      outs() << Usage;
      outs().flush();
      std::_Exit(0);
    case 'v':
      outs() << "GNU Make 4.4.1 compatible: llvm-gmake (LLVM)\n";
      outs().flush();
      std::_Exit(0);
    }
    return true;
  };
  for (size_t I = 0; I < Args.size(); ++I) {
    StringRef A = Args[I];
    if (A == "--")
      continue;
    if (A.consume_front("--")) {
      auto [N, V] = A.split('=');
      bool Eq = A.contains('='), Hit = false;
      for (const auto &L : Long) {
        if (N != L.first)
          continue;
        Hit = true;
        char C = L.second[0], Kind = L.second[1];
        if (Kind == ':' && !Eq) {
          if (I + 1 >= Args.size()) {
            errs() << "llvm-gmake: option '--" << N
                   << "' requires an argument\n";
            return false;
          }
          V = Args[++I];
        }
        if (!Apply(C, V))
          return false;
        break;
      }
      if (!Hit) {
        errs() << "llvm-gmake: unrecognized option '--" << A << "'\n";
        return false;
      }
      continue;
    }
    if (A.size() > 1 && A[0] == '-') {
      for (size_t J = 1; J < A.size(); ++J) {
        char C = A[J];
        StringRef V;
        if (StringRef("fCIoWE").contains(C)) {
          V = A.substr(J + 1);
          if (V.empty()) {
            if (I + 1 >= Args.size()) {
              errs() << "llvm-gmake: option requires an argument -- '" << C
                     << "'\n";
              return false;
            }
            V = Args[++I];
          }
          J = A.size();
        } else if (C == 'j' || C == 'l' || C == 'O') {
          StringRef Rest = A.substr(J + 1);
          V = C == 'O' ? Rest : Rest.take_while([](char X) {
            return isDigit(X) || X == '.';
          });
          J += V.size();
          if (V.empty() && Rest.empty() && C != 'O' && I + 1 < Args.size() &&
              !Args[I + 1].empty() && llvm::all_of(Args[I + 1], isDigit))
            V = Args[++I];
        } else if (!StringRef("kSnsBeipqrRtwhvdmb").contains(C)) {
          errs() << "llvm-gmake: invalid option -- '" << C << "'\n";
          return false;
        }
        if (!Apply(C, V))
          return false;
      }
      continue;
    }
    size_t Eq = A.find('=');
    if (Eq != StringRef::npos && Eq > 0) {
      // The last definition of a name counts.
      StringRef N = A.take_front(Eq).rtrim(":+?!");
      if (A[Eq - 1] != '+')
        llvm::erase_if(O.Assignments, [&](const std::string &X) {
          return StringRef(X).split('=').first.rtrim(":+?!") == N;
        });
      O.Assignments.push_back(A.str());
    } else if (!A.empty() && !FromEnv) {
      O.Goals.push_back(A.str());
    }
  }
  return true;
}

/// Splits MAKEFLAGS: a first word without a dash holds single letters.
static Strings splitFlags(StringRef V) {
  Strings W;
  std::string Cur;
  bool Have = false;
  for (size_t I = 0; I < V.size(); ++I) {
    if (V[I] == '\\' && I + 1 < V.size()) {
      Cur += V[++I];
      Have = true;
    } else if (V[I] == '$' && I + 1 < V.size() && V[I + 1] == '$') {
      Cur += V[++I];
      Have = true;
    } else if (isSpace(V[I])) {
      if (Have)
        W.push_back(Cur);
      Cur.clear();
      Have = false;
    } else {
      Cur += V[I];
      Have = true;
    }
  }
  if (Have)
    W.push_back(Cur);
  if (!W.empty() && !isSpace(V[0]) && W[0][0] != '-' &&
      W[0].find('=') == std::string::npos)
    W[0] = "-" + W[0];
  return W;
}

void Make::applyMakeFlags() {
  Strings Dirs;
  parseArgs(splitFlags(Globals["MAKEFLAGS"].Value), Opts, Dirs, true);
}

} // namespace gmake

using namespace gmake;

int main(int Argc, char **Argv) {
  InitLLVM X(Argc, Argv);
#ifndef _WIN32
  // A closed pipe is an ordinary write error for the built-in utilities.
  std::signal(SIGPIPE, SIG_IGN);
  currentUmask();
#endif
  SelfArgv0 = Argv[0];
  Strings Args(Argv + 1, Argv + Argc);
  std::string Name = sys::path::stem(SelfArgv0).str();
  if (!Args.empty() && Args[0] == "--list-applets") {
    outs() << llvm::join(appletNames(), "\n") << "\n";
    return 0;
  }
  if (!Args.empty() && Args[0] == "--applet") {
    Args.erase(Args.begin());
    if (Args.empty()) {
      errs() << "llvm-gmake: --applet requires a name\n";
      return 2;
    }
    Name = Args[0];
    Args.erase(Args.begin());
  }
#ifdef _WIN32
  Name = StringRef(Name).lower();
#endif
  if (Name == "bash" || Name == "dash")
    Name = "sh";
  if (Applet A = findApplet(Name)) {
    Args.insert(Args.begin(), Name);
    if (Name == "sh")
      return shellMain(Args);
    ShellState S;
    SmallString<256> P;
    sys::fs::current_path(P);
    S.Cwd = cleanPath(P);
    S.importEnvironment(environment());
    return A(S, Args);
  }

  MakeOptions O;
  Strings Dirs;
  unsigned Level = 0;
  for (const std::string &E : environment()) {
    StringRef V = E;
    if (V.consume_front("GNUMAKEFLAGS=") || V.consume_front("MAKEFLAGS=")) {
      if (!parseArgs(splitFlags(V), O, Dirs, true))
        return 2;
    } else if (V.consume_front("MAKELEVEL=")) {
      V.getAsInteger(10, Level);
    }
  }
  if (!parseArgs(Args, O, Dirs, false))
    return 2;
  for (const std::string &D : Dirs)
    if (std::error_code EC = sys::fs::set_current_path(cleanPath(D))) {
      errs() << "llvm-gmake: *** " << D << ": " << EC.message() << ".  Stop.\n";
      return 2;
    }
  if (O.PrintDir < 0)
    O.PrintDir = (!Dirs.empty() || Level) && !O.Silent ? 1 : -1;
  for (int Restarts = 0;; ++Restarts) {
    MakeOptions Now = O;
    Now.Restarts = Restarts;
    int RC;
    {
      Make M(Now);
      if (!M.read())
        return 2;
      if (M.remakeMakefiles() && Restarts < 100)
        continue;
      RC = M.build();
    }
    return RC;
  }
}
