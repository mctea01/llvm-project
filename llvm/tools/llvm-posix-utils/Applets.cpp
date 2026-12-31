//===- Applets.cpp - File utilities and test ------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Files.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include <ctime>
#include <functional>
#include <thread>

#ifdef _WIN32
#include "llvm/Support/VersionTuple.h"
#include "llvm/Support/Windows/WindowsSupport.h"
#else
#include <grp.h>
#include <sys/utsname.h>
#include <unistd.h>
#endif

using namespace llvm;
namespace fs = llvm::sys::fs;

namespace gmake {

//===----------------------------------------------------------------------===//
// Input and output
//===----------------------------------------------------------------------===//

void Writer::flush() {
  if (Buf.empty())
    return;
  if (S)
    S->out(Buf);
  else if (F && !Error)
    writeFD(F->fd(), Buf, &Error);
  Buf.clear();
}

LineReader::~LineReader() {
  if (F && Pos < Buf.size())
    unreadFD(F->fd(), Buf.size() - Pos);
}

bool LineReader::fill() {
  if (AtEnd || !F)
    return false;
  if (Out)
    Out->flush();
  Buf.erase(0, Pos);
  Pos = 0;
  char Block[32768];
  long N = readFD(F->fd(), Block, sizeof(Block));
  if (N <= 0) {
    if (N < 0)
      Error = lastReadError();
    AtEnd = true;
    return false;
  }
  Buf.append(Block, N);
  Taken += N;
  return true;
}

void LineReader::restart() {
  if (!F)
    return;
  unreadFD(F->fd(), Taken);
  Buf.clear();
  Pos = Taken = 0;
  AtEnd = Unended = false;
}

bool LineReader::more() { return Pos < Buf.size() || fill(); }

bool LineReader::next(StringRef &Line) {
  if (!more())
    return false;
  size_t From = 0;
  for (;;) {
    size_t E = Buf.find(Delim, Pos + From);
    if (E != std::string::npos) {
      Line = StringRef(Buf).slice(Pos, E);
      Pos = E + 1;
      return true;
    }
    From = Buf.size() - Pos;
    if (!fill())
      break;
  }
  Line = StringRef(Buf).substr(Pos);
  Pos = Buf.size();
  Unended = true;
  return true;
}

int eachInput(ShellState &S, StringRef Name, const Strings &Files, int Bad,
              function_ref<bool(StringRef, FileRef)> Fn) {
  int RC = 0;
  Strings L = Files;
  if (L.empty())
    L.push_back("-");
  for (const std::string &F : L) {
    std::string Err;
    FileRef In = openInput(S, F, &Err);
    if (!In) {
      RC = S.fail(Name, F + ": " + Err, Bad);
      continue;
    }
    bool More = Fn(F, In);
    if (std::error_code EC = takeReadError())
      RC = S.fail(Name, F + ": " + EC.message(), Bad);
    if (!More)
      break;
  }
  return RC;
}

size_t textLength(StringRef T, bool Bytes) {
  return Bytes ? T.size() : countChars(T);
}

StringRef textSlice(StringRef T, size_t From, size_t N, bool Bytes) {
  if (Bytes)
    return T.substr(From, N);
  size_t B = 0;
  while (From-- && B < T.size())
    decodeChar(T, B);
  size_t E = B;
  while (N-- && E < T.size())
    decodeChar(T, E);
  return T.slice(B, E);
}

bool byteLocale(const ShellState &S) {
  for (const char *N : {"LC_ALL", "LC_CTYPE"})
    if (const std::string *V = S.get(N); V && !V->empty())
      return *V == "C" || *V == "POSIX";
  return false;
}

//===----------------------------------------------------------------------===//
// Options
//===----------------------------------------------------------------------===//

bool Options::parse(ShellState &S, const Strings &Args, StringRef Short,
                    ArrayRef<std::pair<const char *, char>> Long,
                    bool Permute) {
  Name = Args[0];
  size_t I = 1;
  for (; I < Args.size(); ++I) {
    StringRef A = Args[I];
    if (A == "--") {
      ++I;
      break;
    }
    if (A.size() < 2 || A[0] != '-') {
      if (!Permute)
        break;
      Rest.push_back(A.str());
      continue;
    }
    if (A.starts_with("--")) {
      auto [N, V] = A.drop_front(2).split('=');
      bool Eq = A.contains('=');
      // A unique start of a name will do.
      const std::pair<const char *, char> *Hit = nullptr;
      bool Unique = true;
      for (const auto &L : Long) {
        if (N == L.first) {
          Hit = &L;
          Unique = true;
          break;
        }
        if (StringRef(L.first).starts_with(N)) {
          Unique &= !Hit || Hit->second == L.second;
          Hit = &L;
        }
      }
      if (!Hit || !Unique) {
        S.fail(Name, (Hit ? "ambiguous option '" : "unsupported option '") +
                         A.str() + "'");
        return false;
      }
      size_t P = Short.find(Hit->second);
      StringRef Kind = P == StringRef::npos ? "" : Short.substr(P + 1);
      bool Arg = Kind.starts_with(":"), Optional = Kind.starts_with("::");
      if (Eq && !Arg) {
        S.fail(Name, "option '--" + std::string(Hit->first) +
                         "' does not take a value");
        return false;
      }
      if (Arg && !Eq && !Optional) {
        if (I + 1 >= Args.size()) {
          S.fail(Name, "option '" + A.str() + "' requires an argument");
          return false;
        }
        V = Args[++I];
      }
      Found.push_back({Hit->second, V.str()});
      continue;
    }
    for (size_t J = 1; J < A.size(); ++J) {
      size_t P = Short.find(A[J]);
      if (P == StringRef::npos || A[J] == ':') {
        S.fail(Name, "unsupported option -- '" + std::string(1, A[J]) + "'");
        return false;
      }
      if (!Short.substr(P + 1).starts_with(":")) {
        Found.push_back({A[J], ""});
        continue;
      }
      StringRef V = A.substr(J + 1);
      if (V.empty() && !Short.substr(P + 1).starts_with("::")) {
        if (I + 1 >= Args.size()) {
          S.fail(Name, "option requires an argument -- '" +
                           std::string(1, A[J]) + "'");
          return false;
        }
        V = Args[++I];
      }
      Found.push_back({A[J], V.str()});
      break;
    }
  }
  for (; I < Args.size(); ++I)
    Rest.push_back(Args[I]);
  return true;
}

FileRef openInput(ShellState &S, StringRef Name, std::string *Err) {
  if (Name == "-") {
    if (FileRef F = fdOf(S, 0))
      return F;
    if (Err)
      *Err = "Bad file descriptor";
    return nullptr;
  }
  if (fs::is_directory(S.path(Name))) {
    *Err = "Is a directory";
    return nullptr;
  }
  return S.open(Name, OpenMode::Read, Err);
}

bool slurp(ShellState &S, StringRef Name, std::string &Out, std::string *Err) {
  FileRef F = openInput(S, Name, Err);
  if (!F)
    return false;
  char Buf[65536];
  long N;
  while ((N = readFD(F->fd(), Buf, sizeof(Buf))) > 0)
    Out.append(Buf, N);
  if (N < 0)
    *Err = takeReadError().message();
  return N == 0;
}

//===----------------------------------------------------------------------===//
// Applets
//===----------------------------------------------------------------------===//

static int doCat(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "AbeEnstTuv",
               {{"show-all", 'A'},
                {"number-nonblank", 'b'},
                {"show-ends", 'E'},
                {"number", 'n'},
                {"squeeze-blank", 's'},
                {"show-tabs", 'T'},
                {"show-nonprinting", 'v'}}))
    return 1;
  bool Ends = O.has('E') || O.has('e') || O.has('A'),
       Tabs = O.has('T') || O.has('t') || O.has('A'),
       Visible = O.has('v') || O.has('e') || O.has('t') || O.has('A'),
       Number = O.has('n') || O.has('b');
  bool Plain = !Ends && !Tabs && !Visible && !Number && !O.has('s');
  fs::file_status OutSt;
  bool Own = fdOf(S, 1) && !fs::status(fdOf(S, 1)->fd(), OutSt) &&
             OutSt.type() == fs::file_type::regular_file;
  Writer W(S);
  size_t Line = 0;
  bool AtStart = true, Blank = false;
  int RC = 0;
  int Bad = eachInput(S, "cat", O.Rest, 1, [&](StringRef F, FileRef In) {
    if (!In)
      return true;
    fs::file_status St;
    // It would never end.
    if (Own && !fs::status(In->fd(), St) &&
        St.getUniqueID() == OutSt.getUniqueID() && St.getSize()) {
      RC = S.fail("cat", F.str() + ": input file is output file");
      return true;
    }
    char Buf[65536];
    for (long N; W.ok() && (N = readFD(In->fd(), Buf, sizeof(Buf))) > 0;
         W.flush()) {
      if (Plain) {
        S.out(StringRef(Buf, N));
        continue;
      }
      for (unsigned char C : StringRef(Buf, N)) {
        if (AtStart) {
          if (C == '\n' && O.has('s') && Blank)
            continue;
          Blank = C == '\n';
          if (Number && !(O.has('b') && Blank)) {
            std::string T = std::to_string(++Line);
            W.put(std::string(T.size() < 6 ? 6 - T.size() : 0, ' ') + T + "\t");
          }
        }
        AtStart = C == '\n';
        if (C == '\n') {
          W.put(Ends ? "$\n" : "\n");
        } else if (C == '\t') {
          W.put(Tabs ? "^I" : "\t");
        } else if (Visible) {
          if (C >= 128) {
            W.put("M-");
            C -= 128;
          }
          if (C < 32 || C == 127) {
            W.put('^');
            C ^= 64;
          }
          W.put(static_cast<char>(C));
        } else {
          W.put(static_cast<char>(C));
        }
      }
    }
    return W.ok();
  });
  return Bad ? Bad : RC;
}

static int doTee(ShellState &S, const Strings &Args) {
  Options O;
  // Nothing here ends on an interrupt that -i would have to ignore.
  if (!O.parse(S, Args, "ai", {{"append", 'a'}, {"ignore-interrupts", 'i'}}))
    return 1;
  std::vector<std::pair<std::string, FileRef>> Outs;
  int RC = 0;
  for (const std::string &F : O.Rest) {
    std::string Err;
    if (FileRef Fl =
            S.open(F, O.has('a') ? OpenMode::Append : OpenMode::Write, &Err))
      Outs.push_back({F, Fl});
    else
      RC = S.fail("tee", F + ": " + Err);
  }
  std::string Err;
  FileRef In = openInput(S, "-", &Err);
  if (!In)
    RC = S.fail("tee", "-: " + Err);
  char Buf[65536];
  for (long N; In && (N = readFD(In->fd(), Buf, sizeof(Buf))) > 0;) {
    if (!S.Broken && !S.WriteError)
      S.out(StringRef(Buf, N));
    for (auto &F : Outs) {
      std::error_code EC;
      if (F.second && !writeFD(F.second->fd(), StringRef(Buf, N), &EC)) {
        RC = S.fail("tee", F.first + ": " + EC.message());
        F.second.reset();
      }
    }
    // Without files, there is nobody left to write for.
    if (S.Broken && Outs.empty())
      break;
  }
  return RC;
}

static int doBasename(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "as:z",
               {{"multiple", 'a'}, {"suffix", 's'}, {"zero", 'z'}}, false))
    return 1;
  if (O.Rest.empty())
    return S.fail("basename", "missing operand");
  bool All = O.has('a') || O.has('s');
  std::string Suffix = O.value('s').str();
  if (!All && O.Rest.size() > 2)
    return S.fail("basename", "extra operand '" + O.Rest[2] + "'");
  if (!All && O.Rest.size() > 1) {
    Suffix = O.Rest[1];
    O.Rest.resize(1);
  }
  for (const std::string &F : O.Rest) {
    std::string B = baseName(F);
    if (B.empty() && !F.empty())
      B = "/";
    if (!Suffix.empty() && B != Suffix && StringRef(B).ends_with(Suffix))
      B.resize(B.size() - Suffix.size());
    S.out(B + (O.has('z') ? '\0' : '\n'));
  }
  return 0;
}

static int doDirname(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "z", {{"zero", 'z'}}))
    return 1;
  if (O.Rest.empty())
    return S.fail("dirname", "missing operand");
  for (StringRef P : O.Rest) {
#ifdef _WIN32
    const char *Seps = "/\\";
#else
    const char *Seps = "/";
#endif
    StringRef T = P.rtrim(Seps);
    size_t J = T.find_last_of(Seps);
    StringRef D;
    if (T.empty() && !P.empty())
      D = "/";
    else if (J == StringRef::npos)
      D = ".";
    else {
      D = T.take_front(J).rtrim(Seps);
      if (D.empty())
        D = "/";
    }
    S.out(D.str() + (O.has('z') ? '\0' : '\n'));
  }
  return 0;
}

static int doEnv(ShellState &S, const Strings &Args) {
  Options O;
  Strings A = Args;
  // "-" alone is -i.
  for (size_t I = 1; I < A.size() && A[I][0] == '-'; ++I)
    if (A[I] == "-")
      A[I] = "-i";
  if (!O.parse(S, A, "i0u:C:",
               {{"ignore-environment", 'i'},
                {"null", '0'},
                {"unset", 'u'},
                {"chdir", 'C'}},
               false))
    return 125;
  ShellState Sub = S;
  for (auto &V : Sub.Vars) {
    V.second.ReadOnly = false; // that is only of the shell
    if (O.has('i'))
      V.second.Exported = false;
  }
  for (const auto &F : O.Found)
    if (F.first == 'u')
      Sub.Vars.erase(F.second);
  if (O.has('C')) {
    Sub.Cwd = cleanPath(S.path(O.value('C')));
    if (!fs::is_directory(Sub.Cwd))
      return S.fail("env",
                    "cannot change directory to '" + O.value('C').str() + "'",
                    125);
  }
  size_t I = 0;
  for (; I < O.Rest.size() && StringRef(O.Rest[I]).contains('='); ++I) {
    auto [N, V] = StringRef(O.Rest[I]).split('=');
    Sub.set(N, V, 1);
  }
  if (I >= O.Rest.size()) {
    for (const std::string &E : Sub.envStrings())
      S.out(E + (O.has('0') ? '\0' : '\n'));
    return 0;
  }
  if (O.has('0'))
    return S.fail("env", "cannot specify --null (-0) with command", 125);
  Sub.Functions.clear();
  return Sub.runCommand(Strings(O.Rest.begin() + I, O.Rest.end()));
}

static int doPrintenv(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "0", {{"null", '0'}}))
    return 2;
  char End = O.has('0') ? '\0' : '\n';
  if (O.Rest.empty()) {
    for (const std::string &E : S.envStrings())
      S.out(E + End);
    return 0;
  }
  int RC = 0;
  for (const std::string &N : O.Rest) {
    auto It = S.Vars.find(N);
    if (It == S.Vars.end() || !It->second.Exported || !It->second.Set)
      RC = 1;
    else
      S.out(It->second.Value + End);
  }
  return RC;
}

static int doSleep(ShellState &S, const Strings &Args) {
  if (Args.size() < 2)
    return S.fail("sleep", "missing operand");
  double Sec = 0;
  for (size_t I = 1; I < Args.size(); ++I) {
    StringRef T = Args[I];
    double Unit = 1, V = 0;
    if (!T.empty() && isAlpha(T.back())) {
      Unit = StringSwitch<double>(T.take_back(1))
                 .Case("s", 1)
                 .Case("m", 60)
                 .Case("h", 3600)
                 .Case("d", 86400)
                 .Default(-1);
      T = T.drop_back();
    }
    if (T.empty() || T.getAsDouble(V) || !(V >= 0) || Unit < 0)
      return S.fail("sleep", "invalid time interval '" + Args[I] + "'");
    Sec += V * Unit;
  }
  return S.sleep(Sec);
}

static int doUname(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "asnrvmpio",
               {{"all", 'a'}, {"machine", 'm'}, {"operating-system", 'o'}}))
    return 1;
#ifdef _WIN32
#if defined(_M_ARM64) || defined(__aarch64__)
  const std::string M = "aarch64";
#elif defined(_M_X64) || defined(__x86_64__)
  const std::string M = "x86_64";
#else
  const std::string M = "i686";
#endif
  // What MSYS2 says; config.guess and many makefiles look for it.
  VersionTuple Ver = GetWindowsOSVersion();
  const std::string Sys = "MINGW" +
                          std::string(sizeof(void *) == 8 ? "64" : "32") +
                          "_NT-" + std::to_string(Ver.getMajor()) + "." +
                          std::to_string(Ver.getMinor().value_or(0)) + "-" +
                          std::to_string(Ver.getBuild().value_or(0)),
                    OS = "Msys", Release = "0", Version = "llvm-posix-utils",
                    &P = M;
  const std::string *H = S.get("COMPUTERNAME");
  if (!H)
    H = S.get("HOSTNAME");
  const std::string Node = H ? *H : "localhost";
#else
  // The names are those of the system: ARM64 is "arm64" on macOS and
  // "aarch64" on Linux.
  utsname U;
  if (::uname(&U) < 0)
    return S.fail("uname", "cannot get system name");
  const std::string Sys = U.sysname, Node = U.nodename, Release = U.release,
                    Version = U.version, M = U.machine;
#ifdef __linux__
  const std::string OS = "GNU/" + Sys;
#else
  const std::string OS = Sys;
#endif
#ifdef __APPLE__
  const std::string P = StringRef(M).starts_with("arm") ? "arm" : "i386";
#else
  const std::string &P = M;
#endif
#endif
  Strings Out;
  bool All = O.has('a');
  if (All || O.has('s') || O.Found.empty())
    Out.push_back(Sys);
  if (All || O.has('n'))
    Out.push_back(Node);
  if (All || O.has('r'))
    Out.push_back(Release);
  if (All || O.has('v'))
    Out.push_back(Version);
  if (All || O.has('m'))
    Out.push_back(M);
  if (O.has('p') || O.has('i'))
    Out.push_back(P);
  if (O.has('o') || (All && StringRef(OS).starts_with("GNU/")))
    Out.push_back(OS);
  S.out(llvm::join(Out, " ") + "\n");
  return 0;
}

#ifdef _WIN32
/// Converts between "/c/x" and "C:\\x", as Cygwin's and MSYS2's tool.
static int doCygpath(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "uwmapl",
               {{"unix", 'u'},
                {"windows", 'w'},
                {"mixed", 'm'},
                {"absolute", 'a'},
                {"long-name", 'l'},
                {"path", 'p'}}))
    return 1;
  if (O.Rest.empty())
    return S.fail("cygpath", "missing operand");
  for (const std::string &A : O.Rest) {
    std::string V;
    if (O.has('p')) {
      V = O.has('w') || O.has('m') ? nativePathList(A) : unixPathList(A);
    } else {
      V = O.has('a') ? cleanPath(S.path(A)) : nativePath(A);
      if (!O.has('w') && !O.has('m'))
        V = V.size() > 2 && V[1] == ':' ? unixPathList(V) : V;
    }
    if (O.has('m') || !O.has('w'))
      std::replace(V.begin(), V.end(), '\\', '/');
    else
      std::replace(V.begin(), V.end(), '/', '\\');
    S.out(V + "\n");
  }
  return 0;
}
#endif

static int doWhoami(ShellState &S, const Strings &Args) {
#ifndef _WIN32
  if (::getuid() == 0) {
    S.out("root\n");
    return 0;
  }
#endif
  for (const char *N : {"USERNAME", "USER", "LOGNAME"})
    if (const std::string *V = S.get(N)) {
      S.out(*V + "\n");
      return 0;
    }
  S.out("user\n");
  return 0;
}

static int doId(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "ugnrG",
               {{"user", 'u'}, {"group", 'g'}, {"name", 'n'}, {"real", 'r'}}))
    return 1;
  if (!O.Rest.empty())
    return S.fail("id", "unsupported operand '" + O.Rest[0] + "'");
  if (O.has('n') && !O.has('u') && !O.has('g') && !O.has('G'))
    return S.fail("id", "cannot print only names in default format");
#ifdef _WIN32
  unsigned U = 1000, G = 1000;
  std::vector<unsigned> All = {G};
  auto Name = [](unsigned) -> std::string { return "None"; };
#else
  unsigned U = ::getuid(), G = ::getgid();
  std::vector<gid_t> List(256);
  int N = ::getgroups(static_cast<int>(List.size()), List.data());
  std::vector<unsigned> All = {G};
  for (int I = 0; I < N; ++I)
    if (List[I] != G)
      All.push_back(List[I]);
  auto Name = [](unsigned Id) -> std::string {
    const group *E = ::getgrgid(Id);
    return E ? E->gr_name : std::to_string(Id);
  };
#endif
  if (O.has('u'))
    return O.has('n') ? doWhoami(S, {"whoami"})
                      : (S.out(std::to_string(U) + "\n"), 0);
  if (O.has('g') || O.has('G')) {
    if (O.has('g'))
      All.resize(1);
    std::string T;
    for (unsigned Id : All)
      T +=
          (T.empty() ? "" : " ") + (O.has('n') ? Name(Id) : std::to_string(Id));
    S.out(T + "\n");
    return 0;
  }
  S.out("uid=" + std::to_string(U) + " gid=" + std::to_string(G) + "\n");
  return 0;
}

static int doHostname(ShellState &S, const Strings &Args) {
  if (Args.size() > 1)
    return S.fail("hostname", "unsupported operand '" + Args[1] + "'");
  return doUname(S, {"hostname", "-n"});
}

static int doWhich(ShellState &S, const Strings &Args) {
  Options O;
  if (!O.parse(S, Args, "as"))
    return 2;
  if (O.has('a'))
    return S.fail("which", "unsupported option -- 'a'", 2);
  int RC = O.Rest.empty();
  for (const std::string &N : O.Rest) {
    const std::string *Path = S.get("PATH");
    std::string P = findProgram(N, Path ? *Path : "", S.Cwd);
    if (P.empty() && findApplet(N))
      P = N;
    if (P.empty())
      RC = 1;
    else if (!O.has('s'))
      S.out(P + "\n");
  }
  return RC;
}

static int doMktemp(ShellState &S, const Strings &Given) {
  // --tmpdir may come without its value: the usual directory.
  Strings Args;
  for (const std::string &A : Given) {
    if (A == "--tmpdir")
      Args.push_back("-t");
    else if (StringRef(A).starts_with("--tmpdir="))
      Args.insert(Args.end(), {"-p", A.substr(9)});
    else
      Args.push_back(A);
  }
  Options O;
  if (!O.parse(S, Args, "dqtup:\1:",
               {{"directory", 'd'},
                {"quiet", 'q'},
                {"dry-run", 'u'},
                {"suffix", '\1'}}))
    return 1;
  if (O.Rest.size() > 1)
    return S.fail("mktemp", "too many templates");
  auto Fail = [&](const Twine &M) {
    return O.has('q') ? 1 : S.fail("mktemp", M.str());
  };
  std::string Dir = O.value('p').str();
  for (const char *N : {"TMPDIR", "TMP", "TEMP"})
    if (const std::string *V = S.get(N); V && !V->empty() && Dir.empty())
      Dir = *V;
  if (Dir.empty()) {
    SmallString<128> Tmp;
    sys::path::system_temp_directory(true, Tmp);
    Dir = std::string(Tmp);
  }
  std::string T = O.Rest.empty()             ? joinPath(Dir, "tmp.XXXXXXXXXX")
                  : O.has('t') || O.has('p') ? joinPath(Dir, O.Rest[0])
                                             : O.Rest[0];
  std::string Suffix = O.value('\1').str();
  if (!Suffix.empty() && !StringRef(T).ends_with("X"))
    return Fail("with --suffix, template '" + T + "' must end in X");
  // The last run of X; what follows it is a suffix.
  size_t E = StringRef(T).rfind('X');
  E = E == StringRef::npos ? 0 : E + 1;
  Suffix = T.substr(E) + Suffix;
  size_t B = E;
  while (B && T[B - 1] == 'X')
    --B;
  if (E - B < 3 || StringRef(Suffix).contains('/'))
    return Fail("too few X's in template '" + T + "'");
  std::string Kind = O.has('d') ? "directory" : "file";
  for (int Try = 0; Try < 1000; ++Try) {
    static const char Letters[] = "abcdefghijklmnopqrstuvwxyz"
                                  "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    std::string Name = T.substr(0, B);
    for (size_t I = B; I < E; ++I)
      Name += Letters[sys::Process::GetRandomNumber() % 62u];
    Name += Suffix;
    std::string P = S.path(Name);
    std::error_code EC;
    if (O.has('u')) {
      if (fileExists(P))
        continue;
    } else if (O.has('d')) {
      EC = fs::create_directory(P, false, fs::owner_all);
    } else {
      int FD;
      EC = fs::openFile(P, FD, fs::CD_CreateNew, fs::FA_Write, fs::OF_None,
                        fs::owner_read | fs::owner_write);
      if (!EC)
        sys::Process::SafelyCloseFileDescriptor(FD);
    }
    if (EC == std::errc::file_exists)
      continue;
    if (EC)
      return Fail("failed to create " + Kind + " via template '" + T +
                  "': " + EC.message());
    S.out(Name + "\n");
    return 0;
  }
  return Fail("failed to create " + Kind + " via template '" + T +
              "': File exists");
}

static int doReadlink(ShellState &S, const Strings &Args) {
  bool Real = Args[0] == "realpath";
  Options O;
  if (!O.parse(S, Args, Real ? "emsqzLP\1:\2:" : "fenmsqvz",
               {{"canonicalize", 'f'},
                {"canonicalize-existing", 'e'},
                {"canonicalize-missing", 'm'},
                {"no-newline", 'n'},
                {"no-symlinks", 's'},
                {"strip", 's'},
                {"quiet", 'q'},
                {"silent", 's'},
                {"zero", 'z'},
                {"relative-to", '\1'},
                {"relative-base", '\2'}}))
    return 1;
  if (O.Rest.empty())
    return S.fail(O.Name, "missing operand");
  if (O.has('L') || O.has('\2'))
    return S.fail(O.Name, "unsupported option");
  int RC = 0;
  bool Quiet = O.has('q') || (!Real && !O.has('v'));
  MissingParts Missing = O.has('e')   ? MissingParts::None
                         : O.has('m') ? MissingParts::Any
                                      : MissingParts::Last;
  auto Resolve = [&](const std::string &F, std::string &R) {
    if (Real && O.has('s')) {
      R = cleanPath(S.path(F));
      return std::error_code();
    }
    return realPath(S.path(F), Missing, R);
  };
  std::string Base;
  if (O.has('\1'))
    if (std::error_code EC = Resolve(O.value('\1').str(), Base))
      return S.fail(O.Name, O.value('\1').str() + ": " + EC.message());
  for (const std::string &F : O.Rest) {
    std::string R;
    std::error_code EC;
    if (F.empty()) {
      EC = std::make_error_code(std::errc::no_such_file_or_directory);
    } else if (Real || O.has('f') || O.has('e') || O.has('m')) {
      EC = Resolve(F, R);
    } else {
#ifdef _WIN32
      EC = std::make_error_code(std::errc::invalid_argument);
#else
      SmallString<256> L;
      EC = fs::readlink(S.path(F), L);
      R = std::string(L);
#endif
    }
    if (EC) {
      RC = Quiet ? 1 : S.fail(O.Name, F + ": " + EC.message());
      continue;
    }
    if (O.has('\1'))
      R = relativePath(R, Base);
    S.out(R);
    if (!O.has('n') || O.Rest.size() > 1)
      S.out(O.has('z') ? std::string(1, '\0') : "\n");
  }
  return RC;
}

//===--- test -------------------------------------------------------------===//

namespace {
struct Test {
  ShellState &S;
  const Strings &A;
  std::string Name;
  size_t I = 0;
  bool Bad = false;

  static bool isBinary(StringRef O) {
    return StringSwitch<bool>(O)
        .Cases({"=", "==", "!=", "-eq", "-ne", "-lt", "-le", "-gt", "-ge",
                "-nt", "-ot", "-ef", "<", ">"},
               true)
        .Default(false);
  }
  static bool isUnary(StringRef O) {
    return O.size() == 2 && O[0] == '-' &&
           StringRef("bcdefghknoprstuwxzLOGS").contains(O[1]);
  }
  long long number(StringRef V) {
    long long N = 0;
    if (V.trim().getAsInteger(10, N)) {
      if (!Bad)
        S.fail(Name, V.str() + ": bad number");
      Bad = true;
    }
    return N;
  }
  bool unary(char O, const std::string &V) {
    std::string P = S.path(V);
    fs::file_status St;
    switch (O) {
    case 'n':
      return !V.empty();
    case 'z':
      return V.empty();
    case 'L':
    case 'h':
      return isLink(P);
    case 't': {
      int N = 0;
      StringRef(V).getAsInteger(10, N);
      auto It = S.FDs.find(N);
      return It != S.FDs.end() && It->second &&
             sys::Process::FileDescriptorIsDisplayed(It->second->fd());
    }
    case 'o':
      return false;
    }
    if (V.empty())
      return false;
    if (fs::status(P, St)) {
#ifdef _WIN32
      // "test -f conftest" is true for conftest.exe, as in MSYS2.
      P += ".exe";
      if (fs::status(P, St) || St.type() != fs::file_type::regular_file)
        return false;
#else
      return false;
#endif
    }
    switch (O) {
    case 'd':
      return St.type() == fs::file_type::directory_file;
    case 'f':
      return St.type() == fs::file_type::regular_file;
    case 's':
      return St.getSize() > 0;
    case 'r':
#ifdef _WIN32
      return true;
#else
      return ::access(P.c_str(), R_OK) == 0;
#endif
    case 'u':
      return St.permissions() & fs::set_uid_on_exe;
    case 'g':
      return St.permissions() & fs::set_gid_on_exe;
    case 'k':
      return St.permissions() & fs::sticky_bit;
#ifndef _WIN32
    case 'O':
      return St.getUser() == ::geteuid();
    case 'G':
      return St.getGroup() == ::getegid();
#endif
    case 'w':
      return fs::can_write(P);
    case 'x':
#ifdef _WIN32
      return true;
#else
      return ::access(P.c_str(), X_OK) == 0;
#endif
    case 'p':
      return St.type() == fs::file_type::fifo_file;
    case 'S':
      return St.type() == fs::file_type::socket_file;
    case 'b':
      return St.type() == fs::file_type::block_file;
    case 'c':
      return St.type() == fs::file_type::character_file;
    }
    return true; // -e; on Windows also -O and -G
  }
  bool binary(StringRef L, StringRef O, StringRef R) {
    if (O == "=" || O == "==")
      return L == R;
    if (O == "!=")
      return L != R;
    if (O == "<")
      return L < R;
    if (O == ">")
      return L > R;
    if (O == "-nt" || O == "-ot" || O == "-ef") {
      fs::file_status X, Y;
      bool HX = !fs::status(S.path(L), X), HY = !fs::status(S.path(R), Y);
      if (O == "-ef")
        return HX && HY && X.getUniqueID() == Y.getUniqueID();
      if (O == "-ot") {
        std::swap(HX, HY);
        std::swap(X, Y);
      }
      return HX &&
             (!HY || X.getLastModificationTime() > Y.getLastModificationTime());
    }
    long long X = number(L), Y = number(R);
    return O == "-eq"   ? X == Y
           : O == "-ne" ? X != Y
           : O == "-lt" ? X < Y
           : O == "-le" ? X <= Y
           : O == "-gt" ? X > Y
                        : X >= Y;
  }
  bool orExpr() {
    bool V = andExpr();
    while (I < A.size() && A[I] == "-o") {
      ++I;
      bool R = andExpr();
      V = V || R;
    }
    return V;
  }
  bool andExpr() {
    bool V = notExpr();
    while (I < A.size() && A[I] == "-a") {
      ++I;
      bool R = notExpr();
      V = V && R;
    }
    return V;
  }
  bool notExpr() {
    if (I < A.size() && A[I] == "!" &&
        !(I + 2 < A.size() && isBinary(A[I + 1]) && A.size() - I == 3)) {
      ++I;
      return !notExpr();
    }
    return primary();
  }
  bool primary() {
    if (I >= A.size()) {
      Bad = true;
      return false;
    }
    if (I + 2 < A.size() && isBinary(A[I + 1])) {
      I += 3;
      return binary(A[I - 3], A[I - 2], A[I - 1]);
    }
    if (A[I] == "(" && I + 1 < A.size()) {
      ++I;
      bool V = orExpr();
      if (I < A.size() && A[I] == ")")
        ++I;
      else
        Bad = true;
      return V;
    }
    if (isUnary(A[I]) && I + 1 < A.size()) {
      I += 2;
      return unary(A[I - 2][1], A[I - 1]);
    }
    return !A[I++].empty();
  }
};
} // namespace

int evalTest(ShellState &S, const Strings &Args, StringRef Name) {
  if (Args.empty())
    return 1;
  // POSIX fixes the meaning by the number of operands, up to four.
  if (Args.size() == 1)
    return Args[0].empty();
  if (Args.size() == 2 && Args[0] == "!")
    return !Args[1].empty();
  if (Args.size() == 3 && Test::isBinary(Args[1])) {
    Test T{S, Args, Name.str()};
    bool V = T.binary(Args[0], Args[1], Args[2]);
    return T.Bad ? 2 : !V;
  }
  Test T{S, Args, Name.str()};
  bool V = T.orExpr();
  if (T.Bad || T.I != Args.size()) {
    if (!T.Bad)
      S.fail(Name, Args[T.I] + ": unexpected operator");
    return 2;
  }
  return !V;
}

//===----------------------------------------------------------------------===//

static int runShell(ShellState &S, const Strings &Args, bool Alone) {
  // A new shell: only the environment is inherited.
  ShellState Sub;
  Sub.FDs = S.FDs;
  Sub.Cwd = S.Cwd;
  Sub.importEnvironment(S.envStrings());
  Sub.set("PWD", S.Cwd);
  Sub.Arg0 = Args[0];
  Sub.Umask = S.Umask;
  Sub.Limits = S.Limits;
  Sub.Ignored = S.Ignored;
  Sub.Depth = S.Depth + 20; // this takes more of the stack
  Sub.Bash = Args[0] == "bash";
  if (Alone) {
    Sub.Process = S.Process;
    Sub.Pid = S.Pid;
  }
  size_t I = 1;
  bool C = false, Stdin = false;
  if (!Sub.parseOptions(Args, I, C, Stdin))
    return 2;
  std::string Text, Err;
  if (C) {
    if (I >= Args.size())
      return S.fail(Args[0], "-c requires an argument", 2);
    Text = Args[I++];
    if (I < Args.size())
      Sub.Arg0 = Args[I++];
  } else if (I < Args.size() && !Stdin) {
    Sub.Arg0 = Args[I];
    ErrorOr<std::string> Buf = readText(S.path(Args[I++]));
    if (!Buf)
      return S.fail(Args[0], Sub.Arg0 + ": " + Buf.getError().message(), 127);
    Text = std::move(*Buf);
  } else {
    if (!slurp(S, "-", Text, &Err))
      return S.fail(Args[0], "standard input: " + Err, 2);
  }
  Sub.Positional.assign(Args.begin() + std::min(I, Args.size()), Args.end());
  int RC = Sub.run(Text);
  S.Signaled = Sub.Signaled;
  return RC;
}

static int doShell(ShellState &S, const Strings &Args) {
  return runShell(S, Args, false);
}

int shellMain(const Strings &Args) {
  ShellState S;
  SmallString<256> Cwd;
  fs::current_path(Cwd);
  S.Cwd = cleanPath(Cwd);
  S.importEnvironment(environment());
  return runShell(S, Args, true);
}

void registerFileApplets(StringMap<Applet> &M) {
  M["mkdir"] = doMkdir;
  M["rmdir"] = doRmdir;
  M["rm"] = doRm;
  M["cp"] = doCp;
  M["mv"] = doMv;
  M["ln"] = doLn;
  M["touch"] = doTouch;
  M["chmod"] = doChmod;
  M["chown"] = M["chgrp"] = doChown;
  M["install"] = doInstall;
  M["cat"] = doCat;
  M["tee"] = doTee;
  M["basename"] = doBasename;
  M["dirname"] = doDirname;
  M["env"] = doEnv;
  M["printenv"] = doPrintenv;
  M["sleep"] = doSleep;
  M["uname"] = doUname;
#ifdef _WIN32
  M["cygpath"] = doCygpath;
#endif
  M["whoami"] = doWhoami;
  M["id"] = doId;
  M["hostname"] = doHostname;
  M["which"] = doWhich;
  M["date"] = doDate;
  M["mktemp"] = doMktemp;
  M["readlink"] = M["realpath"] = doReadlink;
  M["ls"] = doLs;
  M["find"] = doFind;
  M["xargs"] = doXargs;
  M["tar"] = doTar;
  M["gzip"] = M["gunzip"] = M["zcat"] = doGzip;
  M["sh"] = M["dash"] = M["bash"] = doShell;
}

Applet findApplet(StringRef Name) {
  static const StringMap<Applet> M = [] {
    StringMap<Applet> R;
    registerFileApplets(R);
    registerTextApplets(R);
    return R;
  }();
  auto It = M.find(Name);
  return It == M.end() ? nullptr : It->second;
}

Strings appletNames() {
  StringMap<Applet> R;
  registerFileApplets(R);
  registerTextApplets(R);
  Strings N;
  for (const auto &E : R)
    N.push_back(E.first().str());
  llvm::sort(N);
  return N;
}

} // namespace gmake
