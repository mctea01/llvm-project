//===- llvm-nmake.cpp - NMAKE-compatible program maintenance utility ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A reimplementation of Microsoft NMAKE: reads NMAKE description files and
// builds targets with the same command line, macros, inference rules,
// batch-mode rules, inline files and preprocessing directives. /J N builds
// up to N targets at the same time.
//
//===----------------------------------------------------------------------===//

#include "NMake.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/Support/ConvertUTF.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/Threading.h"
#include "llvm/Support/raw_ostream.h"
#include <cstdio>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
extern char **environ;
#endif

using namespace llvm;

namespace nmake {

bool QuietWarnings = false;
static bool KeepGoingMode = false;

static std::string prefix(const std::string &Where) {
  return Where.empty() ? std::string("NMAKE") : Where;
}

void warning(const std::string &Where, unsigned Code, const std::string &Msg) {
  if (QuietWarnings)
    return;
  outs().flush();
  errs() << prefix(Where) << " : warning U" << Code << ": " << Msg << "\n";
  errs().flush();
}

void error(const std::string &Where, unsigned Code, const std::string &Msg) {
  outs().flush();
  errs() << prefix(Where) << " : " << (KeepGoingMode ? "error" : "fatal error")
         << " U" << Code << ": " << Msg << "\n";
  errs().flush();
}

void fatal(const std::string &Where, unsigned Code, const std::string &Msg,
           int ExitCode) {
  outs().flush();
  errs() << prefix(Where) << " : fatal error U" << Code << ": " << Msg << "\n";
  errs() << "Stop.\n";
  errs().flush();
  std::exit(ExitCode);
}

std::string Options::makeFlags() const {
  std::string S;
  if (BuildAll)
    S += 'A';
  if (BuildIfEqual)
    S += 'B';
  if (Quiet)
    S += 'C';
  if (ShowTimes)
    S += 'D';
  if (EnvOverrides)
    S += 'E';
  if (IgnoreErrors)
    S += 'I';
  if (KeepGoing)
    S += 'K';
  if (NoLogo)
    S += 'L';
  if (DryRun)
    S += 'N';
  if (PrintDatabase)
    S += 'P';
  if (Question)
    S += 'Q';
  if (NoPredefined)
    S += 'R';
  if (Silent)
    S += 'S';
  if (Touch)
    S += 'T';
  if (DumpInline)
    S += 'U';
  if (NoBatch)
    S += 'Y';
  return S;
}

std::string unquote(StringRef S) {
  S = S.trim(" \t");
  if (S.size() >= 2 && S.front() == '"' && S.back() == '"')
    return S.drop_front().drop_back().str();
  return S.str();
}

std::string targetKey(StringRef Name) {
  std::string K = unquote(Name);
#ifdef _WIN32
  for (char &C : K)
    C = C == '/' ? '\\' : toLower(C);
#endif
  return K;
}

std::vector<std::string> splitWords(StringRef S) {
  std::vector<std::string> Out;
  std::string Cur;
  bool InQuote = false, Have = false;
  for (char C : S) {
    if (C == '"') {
      InQuote = !InQuote;
      Cur += C;
      Have = true;
      continue;
    }
    if (!InQuote && (C == ' ' || C == '\t' || C == '\n' || C == '\r')) {
      if (Have)
        Out.push_back(Cur);
      Cur.clear();
      Have = false;
      continue;
    }
    Cur += C;
    Have = true;
  }
  if (Have)
    Out.push_back(Cur);
  return Out;
}

std::optional<TimePoint> fileTime(StringRef Path) {
  std::string P = unquote(Path);
  if (P.empty())
    return std::nullopt;
  sys::fs::file_status St;
  if (sys::fs::status(P, St) || !sys::fs::exists(St))
    return std::nullopt;
  return St.getLastModificationTime();
}

bool fileExists(StringRef Path) { return fileTime(Path).has_value(); }

std::string fileModifier(StringRef Name, char Mod) {
  bool Quoted = Name.size() >= 2 && Name.front() == '"' && Name.back() == '"';
  std::string N = unquote(Name);
  std::string R;
  switch (Mod) {
  case 'D':
    R = sys::path::parent_path(N).str();
    if (R.empty())
      R = ".";
    break;
  case 'F':
    R = sys::path::filename(N).str();
    break;
  case 'B':
    R = sys::path::stem(N).str();
    break;
  default: {
    SmallString<256> P(N);
    sys::path::replace_extension(P, "");
    R = std::string(P);
    break;
  }
  }
  return Quoted ? "\"" + R + "\"" : R;
}

size_t inlineNameEnd(StringRef S, size_t Start) {
  if (Start < S.size() && S[Start] == '"') {
    size_t Q = S.find('"', Start + 1);
    return Q == StringRef::npos ? S.size() : Q + 1;
  }
  size_t E = Start;
  while (E < S.size() && S[E] != ' ' && S[E] != '\t' && S[E] != '"' &&
         S[E] != '<' && S[E] != '>' && S[E] != '|' && S[E] != '&' &&
         S[E] != ')')
    ++E;
  return E;
}

std::string extensionOf(StringRef Name) {
  return sys::path::extension(unquote(Name)).str();
}

static std::string normPath(StringRef P) {
  std::string S = unquote(P);
#ifdef _WIN32
  for (char &C : S)
    C = C == '/' ? '\\' : toLower(C);
  while (S.size() > 1 && S.back() == '\\' && S[S.size() - 2] != ':')
    S.pop_back();
  while (StringRef(S).starts_with(".\\"))
    S = S.substr(2);
#else
  while (S.size() > 1 && S.back() == '/')
    S.pop_back();
  while (StringRef(S).starts_with("./"))
    S = S.substr(2);
#endif
  if (S == ".")
    S.clear();
  return S;
}

bool equalsPath(StringRef A, StringRef B) { return normPath(A) == normPath(B); }

std::string tempFile(StringRef Prefix, StringRef Suffix) {
  SmallString<256> Path;
  if (sys::fs::createTemporaryFile(Prefix, Suffix, Path))
    fatal("", 1007, "cannot create temporary file", 4);
  return std::string(Path);
}

#ifdef _WIN32
static std::wstring widen(StringRef S) {
  std::wstring W;
  ConvertUTF8toWide(S, W);
  return W;
}

std::vector<std::string> environmentStrings() {
  std::vector<std::string> Out;
  wchar_t *Block = GetEnvironmentStringsW();
  if (!Block)
    return Out;
  for (wchar_t *P = Block; *P; P += wcslen(P) + 1) {
    std::string U;
    convertWideToUTF8(std::wstring(P), U);
    Out.push_back(U);
  }
  FreeEnvironmentStringsW(Block);
  return Out;
}

int runShell(const std::string &Cmd, const std::string &Dir,
             const std::vector<std::string> &Env, const std::string &OutFile) {
  std::string Shell = "cmd.exe";
  if (std::optional<std::string> C = sys::Process::GetEnv("ComSpec"))
    Shell = *C;
  std::wstring Line = L"\"" + widen(Shell) + L"\" /d /s /c \"" + widen(Cmd) +
                      L"\"";
  std::vector<wchar_t> LineBuf(Line.begin(), Line.end());
  LineBuf.push_back(0);

  std::vector<wchar_t> EnvBlock;
  if (!Env.empty()) {
    for (const std::string &E : Env) {
      std::wstring W = widen(E);
      EnvBlock.insert(EnvBlock.end(), W.begin(), W.end());
      EnvBlock.push_back(0);
    }
    EnvBlock.push_back(0);
  }
  std::wstring WDir = widen(Dir);

  STARTUPINFOEXW SI;
  ZeroMemory(&SI, sizeof(SI));
  SI.StartupInfo.cb = sizeof(SI);
  PROCESS_INFORMATION PI;
  ZeroMemory(&PI, sizeof(PI));
  DWORD Flags = CREATE_UNICODE_ENVIRONMENT;
  HANDLE Out = INVALID_HANDLE_VALUE, In = INVALID_HANDLE_VALUE;
  std::vector<char> AttrBuf;
  BOOL Inherit = TRUE;
  if (!OutFile.empty()) {
    SECURITY_ATTRIBUTES SA = {sizeof(SA), nullptr, TRUE};
    Out = CreateFileW(widen(OutFile).c_str(), GENERIC_WRITE,
                      FILE_SHARE_READ | FILE_SHARE_WRITE, &SA, CREATE_ALWAYS,
                      FILE_ATTRIBUTE_NORMAL, nullptr);
    In = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                     &SA, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (Out == INVALID_HANDLE_VALUE || In == INVALID_HANDLE_VALUE)
      return -1;
    SI.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    SI.StartupInfo.hStdInput = In;
    SI.StartupInfo.hStdOutput = Out;
    SI.StartupInfo.hStdError = Out;
    // Only these two handles may leak into the child, so parallel jobs do
    // not keep each other's output files open.
    SIZE_T Size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &Size);
    AttrBuf.resize(Size);
    SI.lpAttributeList =
        reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(AttrBuf.data());
    InitializeProcThreadAttributeList(SI.lpAttributeList, 1, 0, &Size);
    static thread_local HANDLE List[2];
    List[0] = In;
    List[1] = Out;
    UpdateProcThreadAttribute(SI.lpAttributeList, 0,
                              PROC_THREAD_ATTRIBUTE_HANDLE_LIST, List,
                              sizeof(List), nullptr, nullptr);
    Flags |= EXTENDED_STARTUPINFO_PRESENT;
  }
  BOOL Ok = CreateProcessW(nullptr, LineBuf.data(), nullptr, nullptr, Inherit,
                           Flags, EnvBlock.empty() ? nullptr : EnvBlock.data(),
                           Dir.empty() ? nullptr : WDir.c_str(),
                           &SI.StartupInfo, &PI);
  if (SI.lpAttributeList)
    DeleteProcThreadAttributeList(SI.lpAttributeList);
  if (Out != INVALID_HANDLE_VALUE)
    CloseHandle(Out);
  if (In != INVALID_HANDLE_VALUE)
    CloseHandle(In);
  if (!Ok)
    return -1;
  WaitForSingleObject(PI.hProcess, INFINITE);
  DWORD Code = 1;
  GetExitCodeProcess(PI.hProcess, &Code);
  CloseHandle(PI.hProcess);
  CloseHandle(PI.hThread);
  // Keep exception codes such as 0xC0000005 positive.
  return (int)(Code & 0x7FFFFFFF);
}
#else
std::vector<std::string> environmentStrings() {
  std::vector<std::string> Out;
  for (char **E = environ; E && *E; ++E)
    Out.push_back(*E);
  return Out;
}

int runShell(const std::string &Cmd, const std::string &Dir,
             const std::vector<std::string> &Env, const std::string &OutFile) {
  std::string Line = Cmd;
  if (!Dir.empty()) {
    std::string Q = "'";
    for (char C : Dir)
      Q += C == '\'' ? std::string("'\\''") : std::string(1, C);
    Q += "'";
    Line = "cd " + Q + " && " + Cmd;
  }
  SmallVector<StringRef, 3> Args = {"sh", "-c", Line};
  std::optional<ArrayRef<StringRef>> EnvRef;
  SmallVector<StringRef, 0> EnvVec;
  if (!Env.empty()) {
    for (const std::string &E : Env)
      EnvVec.push_back(E);
    EnvRef = ArrayRef<StringRef>(EnvVec);
  }
  std::optional<StringRef> Redirects[3];
  if (!OutFile.empty()) {
    Redirects[0] = StringRef("/dev/null");
    Redirects[1] = StringRef(OutFile);
    Redirects[2] = StringRef(OutFile);
  }
  std::string ErrMsg;
  int RC = sys::ExecuteAndWait("/bin/sh", Args, EnvRef, Redirects, 0, 0,
                               &ErrMsg);
  if (RC == -1)
    return -1;
  if (RC < 0)
    return 255;
  return RC;
}
#endif

} // namespace nmake

using namespace nmake;

static void printHelp() {
  outs() << "Usage: NMAKE @commandfile\n"
            "       NMAKE [options] [/f makefile] [/x stderrfile] "
            "[macrodefs] [targets]\n\n"
            "Options:\n\n"
            "/A Build all evaluated targets\n"
            "/B Build if time stamps are equal\n"
            "/C Suppress output messages\n"
            "/D Display build information\n"
            "/E Override env-var macros\n"
            "/ERRORREPORT:{NONE|PROMPT|QUEUE|SEND} (ignored)\n"
            "/G Display !include filenames\n"
            "/HELP Display brief usage message\n"
            "/I Ignore exit codes from commands\n"
            "/J [N] Build up to N targets in parallel (default: CPU count)\n"
            "/K Build unrelated targets on error\n"
            "/N Display commands but do not execute\n"
            "/NOLOGO Suppress copyright message\n"
            "/P Display NMAKE information\n"
            "/Q Check time stamps but do not build\n"
            "/R Ignore predefined rules/macros\n"
            "/S Suppress executed-commands display\n"
            "/T Change time stamps but do not build\n"
            "/U Dump inline files\n"
            "/Y Disable batch-mode\n"
            "/? Display brief usage message\n";
}

static bool applyLetter(Options &O, char C) {
  switch (toUpper(C)) {
  case 'A': O.BuildAll = true; break;
  case 'B': O.BuildIfEqual = true; break;
  case 'C': O.Quiet = true; break;
  case 'D': O.ShowTimes = true; break;
  case 'E': O.EnvOverrides = true; break;
  case 'G': O.ShowIncludes = true; break;
  case 'I': O.IgnoreErrors = true; break;
  case 'K': O.KeepGoing = true; break;
  case 'L': O.NoLogo = true; break;
  case 'N': O.DryRun = true; break;
  case 'P': O.PrintDatabase = true; break;
  case 'Q': O.Question = true; break;
  case 'R': O.NoPredefined = true; break;
  case 'S': O.Silent = true; break;
  case 'T': O.Touch = true; break;
  case 'U': O.DumpInline = true; break;
  case 'Y': O.NoBatch = true; break;
  default: return false;
  }
  return true;
}

static void expandResponseFiles(std::vector<std::string> &Args) {
  std::vector<std::string> Out;
  for (const std::string &A : Args) {
    if (A.size() > 1 && A[0] == '@') {
      auto Buf = MemoryBuffer::getFile(A.substr(1), /*IsText=*/true);
      if (!Buf)
        fatal("", 1052, "file '" + A.substr(1) + "' not found");
      for (const std::string &W : splitWords((*Buf)->getBuffer()))
        Out.push_back(unquote(W));
      continue;
    }
    Out.push_back(A);
  }
  Args = std::move(Out);
}

static int parseArgs(Options &O, std::vector<std::string> Args,
                     std::string &ErrorFile, bool &Help) {
  expandResponseFiles(Args);
  for (size_t I = 0; I < Args.size(); ++I) {
    const std::string &A = Args[I];
    // A lone '-' is an empty option list (CMake's NMake generator passes it).
    if (A == "-")
      continue;
    // On POSIX hosts an absolute path also starts with '/'.
    bool IsPath = A[0] == '/' && StringRef(A).drop_front().contains('/');
    if (!IsPath && A.size() > 1 && (A[0] == '/' || A[0] == '-')) {
      std::string Body = A.substr(1);
      std::string Up = StringRef(Body).upper();
      auto Value = [&](const std::string &Opt) -> std::string {
        if (Body.size() > 1)
          return Body.substr(1);
        if (I + 1 >= Args.size())
          fatal("", 1023, "option '" + Opt + "' requires an argument");
        return Args[++I];
      };
      if (Up == "NOLOGO") {
        O.NoLogo = true;
      } else if (Up == "HELP" || Up == "?") {
        Help = true;
      } else if (StringRef(Up).starts_with("ERRORREPORT")) {
      } else if (Up[0] == 'F') {
        O.Makefiles.push_back(Value("/F"));
      } else if (Up[0] == 'X') {
        ErrorFile = Value("/X");
      } else if (Up[0] == 'J') {
        std::string N = Body.substr(1);
        if (N.empty() && I + 1 < Args.size() && !Args[I + 1].empty() &&
            isDigit(Args[I + 1][0]))
          N = Args[++I];
        unsigned J = 0;
        if (N.empty())
          J = std::max(1u, std::thread::hardware_concurrency());
        else if (!to_integer(N, J) || J == 0)
          fatal("", 1065, "invalid option '" + A + "'");
        O.Jobs = J;
      } else {
        for (char C : Body)
          if (!applyLetter(O, C))
            fatal("", 1065, "invalid option '" + std::string(1, C) + "'");
      }
      continue;
    }
    size_t Eq = A.find('=');
    if (Eq != std::string::npos && Eq > 0) {
      O.CmdMacros.push_back({StringRef(A).substr(0, Eq).trim().str(),
                             StringRef(A).substr(Eq + 1).trim().str()});
      continue;
    }
    O.Targets.push_back(A);
  }
  return 0;
}

int main(int argc, char **argv) {
  InitLLVM X(argc, argv);
  Options O;
  static int Anchor;
  O.ProgramPath = sys::fs::getMainExecutable(argv[0], (void *)&Anchor);
  if (O.ProgramPath.empty())
    O.ProgramPath = argv[0];

  {
    if (std::optional<std::string> MF = sys::Process::GetEnv("MAKEFLAGS"))
      for (char C : *MF)
        applyLetter(O, C);
    std::string ErrorFile;
    bool Help = false;
    parseArgs(O, std::vector<std::string>(argv + 1, argv + argc), ErrorFile,
              Help);
    KeepGoingMode = O.KeepGoing;
    QuietWarnings = O.Quiet;
    if (!ErrorFile.empty() && !std::freopen(ErrorFile.c_str(), "w", stderr))
      fatal("", 1052, "cannot open '" + ErrorFile + "'");

    if (!O.NoLogo && !O.Quiet)
      outs() << "LLVM NMAKE-compatible Program Maintenance Utility, version "
             << LLVM_VERSION_STRING << "\n\n";
    if (Help) {
      printHelp();
      return 0;
    }

    Makefile MF(O);
    MF.definePredefined();
    MF.readToolsIni();
    MF.importEnvironment();
    MF.defineCommandLine();

    if (O.Makefiles.empty()) {
      for (const char *N : {"MAKEFILE", "Makefile", "makefile"})
        if (sys::fs::is_regular_file(N)) {
          O.Makefiles.push_back(N);
          break;
        }
      if (O.Makefiles.empty() && O.Targets.empty())
        fatal("", 1064, "MAKEFILE not found and no target specified");
    }
    for (const std::string &F : O.Makefiles) {
      if (F == "-") {
        auto Buf = MemoryBuffer::getSTDIN();
        if (!Buf)
          fatal("", 1052, "cannot read standard input");
        MF.readText((*Buf)->getBuffer(), "<stdin>");
      } else {
        MF.readFile(F);
      }
    }
    if (O.PrintDatabase)
      MF.dump();
    Builder B(MF, O);
    return B.run();
  }
}
