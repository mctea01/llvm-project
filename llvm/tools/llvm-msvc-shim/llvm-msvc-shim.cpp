//===- llvm-msvc-shim.cpp - Dispatch MSVC tool names ----------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Installed under the MSVC tool names (cl.exe, link.exe, lib.exe, ml.exe,
// ml64.exe, rc.exe, cvtres.exe, mt.exe, undname.exe, nmake.exe, dumpbin.exe,
// editbin.exe, armasm64.exe). Inside a Visual Studio developer environment
// (vcvars sets VCToolsInstallDir) the real Microsoft tool of the same name is
// run; otherwise the LLVM tool next to this program is run. The arguments, the
// standard handles and the exit code pass through unchanged.
//
// LLVM_MSVC_TOOLS selects the behavior:
//   auto (default)  Microsoft tool in a developer environment, else LLVM
//   llvm            always the LLVM tool
//   msvc            always the Microsoft tool (error if none is found)
// LLVM_MSVC_SHIM_VERBOSE=1 prints the chosen program to stderr.
//
//===----------------------------------------------------------------------===//

#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/ConvertUTF.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/raw_ostream.h"
#include <optional>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

using namespace llvm;

struct ToolEntry {
  const char *Msvc;
  const char *Llvm;
};

static const ToolEntry Tools[] = {
    {"cl", "clang-cl"},        {"link", "lld-link"},
    {"lib", "llvm-lib"},       {"ml", "llvm-ml"},
    {"ml64", "llvm-ml64"},     {"rc", "llvm-rc"},
    {"cvtres", "llvm-cvtres"}, {"mt", "llvm-mt"},
    {"undname", "llvm-undname"}, {"nmake", "llvm-nmake"},
    {"dumpbin", "llvm-dumpbin"}, {"editbin", "llvm-editbin"},
    {"armasm64", "llvm-armasm64"},
};

static std::string exe(StringRef Name) {
#ifdef _WIN32
  return (Name + ".exe").str();
#else
  return Name.str();
#endif
}

static bool sameFile(StringRef A, StringRef B) {
  bool Same = false;
  return !sys::fs::equivalent(A, B, Same) && Same;
}

static std::string env(const char *Name) {
  return sys::Process::GetEnv(Name).value_or("");
}

static std::string hostArch() {
#if defined(_M_ARM64) || defined(__aarch64__)
  return "arm64";
#elif defined(_M_IX86) || defined(__i386__)
  return "x86";
#else
  return "x64";
#endif
}

// The Microsoft tool in the developer environment, or in PATH for "msvc"
// mode. Never returns this program itself.
static std::string findMsvcTool(StringRef Name, StringRef Self, bool UsePath) {
  std::string VCTools = env("VCToolsInstallDir");
  if (!VCTools.empty()) {
    std::string Host = env("VSCMD_ARG_HOST_ARCH");
    std::string Tgt = env("VSCMD_ARG_TGT_ARCH");
    if (Host.empty())
      Host = hostArch();
    if (Tgt.empty())
      Tgt = Host;
    // armasm64 only targets ARM64 and ships in the arm64 target directory
    // of every host (Hostx64\arm64\armasm64.exe and so on).
    if (Name == "armasm64")
      Tgt = "arm64";
    std::string HostDir = "Host" + Host;
    SmallString<256> P(VCTools);
    sys::path::append(P, "bin", HostDir, Tgt, exe(Name));
    if (sys::fs::is_regular_file(P) && !sameFile(P, Self))
      return std::string(P);
    // rc, mt and cvtres-like SDK tools live in the Windows SDK bin directory
    // for the host architecture, which vcvars exports as well.
    std::string SdkBin = env("WindowsSdkVerBinPath");
    if (!SdkBin.empty()) {
      SmallString<256> S(SdkBin);
      sys::path::append(S, Host, exe(Name));
      if (sys::fs::is_regular_file(S) && !sameFile(S, Self))
        return std::string(S);
    }
  }
  if (!UsePath)
    return "";
  // Search PATH, skipping the directory that holds this program.
  std::string SelfDir = sys::path::parent_path(Self).str();
  SmallVector<StringRef, 16> Dirs;
  std::string Path = env("PATH");
#ifdef _WIN32
  StringRef(Path).split(Dirs, ';', -1, false);
#else
  StringRef(Path).split(Dirs, ':', -1, false);
#endif
  for (StringRef D : Dirs) {
    if (sys::fs::equivalent(D, SelfDir))
      continue;
    SmallString<256> P(D);
    sys::path::append(P, exe(Name));
    if (sys::fs::is_regular_file(P) && !sameFile(P, Self))
      return std::string(P);
  }
  return "";
}

#ifdef _WIN32
// Run Program with this process's own command line tail, so quoting reaches
// the child exactly as typed.
static int forward(const std::string &Program, int, char **) {
  const wchar_t *Cmd = GetCommandLineW();
  const wchar_t *P = Cmd;
  if (*P == L'"') {
    ++P;
    while (*P && *P != L'"')
      ++P;
    if (*P)
      ++P;
  } else {
    while (*P && *P != L' ' && *P != L'\t')
      ++P;
  }
  std::wstring WProg;
  ConvertUTF8toWide(Program, WProg);
  std::wstring Line = L"\"" + WProg + L"\"" + std::wstring(P);
  std::vector<wchar_t> Buf(Line.begin(), Line.end());
  Buf.push_back(0);
  STARTUPINFOW SI;
  ZeroMemory(&SI, sizeof(SI));
  SI.cb = sizeof(SI);
  PROCESS_INFORMATION PI;
  if (!CreateProcessW(WProg.c_str(), Buf.data(), nullptr, nullptr, TRUE, 0,
                      nullptr, nullptr, &SI, &PI)) {
    errs() << "llvm-msvc-shim: cannot run '" << Program << "'\n";
    return 1;
  }
  WaitForSingleObject(PI.hProcess, INFINITE);
  DWORD Code = 1;
  GetExitCodeProcess(PI.hProcess, &Code);
  CloseHandle(PI.hProcess);
  CloseHandle(PI.hThread);
  return (int)Code;
}
#else
static int forward(const std::string &Program, int Argc, char **Argv) {
  SmallVector<StringRef, 16> Args;
  Args.push_back(Program);
  for (int I = 1; I < Argc; ++I)
    Args.push_back(Argv[I]);
  std::string Err;
  int RC = sys::ExecuteAndWait(Program, Args, std::nullopt, {}, 0, 0, &Err);
  if (RC == -1) {
    errs() << "llvm-msvc-shim: cannot run '" << Program << "': " << Err
           << "\n";
    return 1;
  }
  return RC < 0 ? 1 : RC;
}
#endif

int main(int Argc, char **Argv) {
  InitLLVM X(Argc, Argv);
  static int Anchor;
  std::string Self = sys::fs::getMainExecutable(Argv[0], (void *)&Anchor);
  std::string Name = sys::path::stem(Self).lower();

  const ToolEntry *Entry = nullptr;
  for (const ToolEntry &T : Tools)
    if (Name == T.Msvc)
      Entry = &T;
  if (!Entry) {
    errs() << "llvm-msvc-shim: install this program as one of:";
    for (const ToolEntry &T : Tools)
      errs() << " " << exe(T.Msvc);
    errs() << "\n";
    return 1;
  }

  std::string Mode = StringRef(env("LLVM_MSVC_TOOLS")).trim().lower();
  if (Mode.empty())
    Mode = "auto";
  if (Mode != "auto" && Mode != "llvm" && Mode != "msvc") {
    errs() << "llvm-msvc-shim: LLVM_MSVC_TOOLS must be auto, llvm or msvc\n";
    return 1;
  }

  std::string Program;
  if (Mode != "llvm")
    Program = findMsvcTool(Entry->Msvc, Self, Mode == "msvc");
  if (Program.empty() && Mode == "msvc") {
    errs() << "llvm-msvc-shim: Microsoft " << exe(Entry->Msvc)
           << " not found (LLVM_MSVC_TOOLS=msvc)\n";
    return 1;
  }
  if (Program.empty()) {
    SmallString<256> P(sys::path::parent_path(Self));
    sys::path::append(P, exe(Entry->Llvm));
    // ml64 needs the llvm-ml64 name: llvm-ml picks 64-bit from its program
    // name, so falling back to llvm-ml would silently produce 32-bit code.
    if (!sys::fs::exists(P)) {
      errs() << "llvm-msvc-shim: " << P << " not found\n";
      return 1;
    }
    Program = std::string(P);
  }
  if (env("LLVM_MSVC_SHIM_VERBOSE") == "1")
    errs() << "llvm-msvc-shim: " << exe(Entry->Msvc) << " -> " << Program
           << "\n";
  return forward(Program, Argc, Argv);
}
