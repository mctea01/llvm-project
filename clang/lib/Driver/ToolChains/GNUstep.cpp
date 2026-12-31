//===--- GNUstep.cpp - GNUstep sysroot ------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "GNUstep.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/VirtualFileSystem.h"

using namespace clang;
using namespace clang::driver;
using namespace clang::driver::tools;
using namespace llvm::opt;
using objcfoundation::LinkStyle;
using objcfoundation::Sysroot;

void gnustep::addPreprocessorArgs(const ToolChain &TC, const Sysroot &S,
                                  ArgStringList &CC1Args) {
  // What gnustep-config --objc-flags defines.
  for (const char *M :
       {"-DGNUSTEP", "-DGNUSTEP_BASE_LIBRARY=1", "-DGNUSTEP_RUNTIME=1",
        "-D_NONFRAGILE_ABI=1", "-D_NATIVE_OBJC_EXCEPTIONS"})
    CC1Args.push_back(M);
  if (!TC.getTriple().isOSWindows())
    return;
  // dllimport for the DLLs, nothing for the static libraries.  libdispatch
  // has its own macro, which a libdispatch from elsewhere must not get.
  if (!S.Static) {
    CC1Args.push_back("-DGNUSTEP_WITH_DLL");
    return;
  }
  SmallString<128> Dispatch(S.ArchInclude);
  llvm::sys::path::append(Dispatch, "dispatch", "dispatch.h");
  if (TC.getVFS().exists(Dispatch))
    CC1Args.push_back("-Ddispatch_STATIC");
}

// The other GNUstep libraries of the sysroot, in the order a static link
// needs them. gnustep-gui loads gnustep-back as a bundle when they are
// shared; statically the program links it.
static constexpr llvm::StringLiteral ExtraLibs[] = {
    "gnustep-back", "gnustep-gui", "gnustep-corebase"};

// The index in CmdArgs of the program's -l<Name> (MSVC: <Name>.lib), or -1.
static int findLibArg(const ArgStringList &CmdArgs, size_t Begin,
                      StringRef Name, LinkStyle Style) {
  for (size_t I = Begin, E = CmdArgs.size(); I != E; ++I) {
    StringRef A(CmdArgs[I]);
    if (A.consume_front("-l") && A == Name)
      return I;
    if (Style == LinkStyle::MSVC && A.size() == Name.size() + 4 &&
        A.starts_with_insensitive(Name) && A.ends_with_insensitive(".lib"))
      return I;
  }
  return -1;
}

// A static link with the program's -lgnustep-corebase, -lgnustep-gui and
// -lgnustep-back: every member of their archives, as for gnustep-base, in
// place of the -l (which could find a shared library next to the archive).
// The program's -ldispatch becomes the static libdispatch, which a static
// gnustep-base built with it already names. Returns the GNUstep libraries,
// so that their .deps files can be read.
SmallVector<StringRef, 3>
gnustep::replaceStaticExtraLibs(const ToolChain &TC, const Sysroot &S,
                                const ArgList &Args, ArgStringList &CmdArgs,
                                size_t Begin, size_t *End, LinkStyle Style) {
  size_t SizeBefore = CmdArgs.size();
  bool MSVC = Style == LinkStyle::MSVC;
  auto Archive = [&](StringRef Name) {
    SmallString<128> P(S.LibDir);
    llvm::sys::path::append(P, "lib" + Name + (MSVC ? ".lib" : ".a"));
    return P;
  };
  SmallVector<StringRef, 3> Found;
  int Gui = findLibArg(CmdArgs, Begin, "gnustep-gui", Style);
  if (Gui >= 0 && findLibArg(CmdArgs, Begin, "gnustep-back", Style) < 0 &&
      TC.getVFS().exists(Archive("gnustep-back"))) {
    bool GNUForm = StringRef(CmdArgs[Gui]).starts_with("-l");
    CmdArgs.insert(CmdArgs.begin() + Gui + 1,
                   GNUForm ? "-lgnustep-back" : "gnustep-back.lib");
  }
  for (StringRef Name : ExtraLibs) {
    int I = findLibArg(CmdArgs, Begin, Name, Style);
    if (I < 0)
      continue;
    SmallString<128> P = Archive(Name);
    if (!TC.getVFS().exists(P))
      continue;
    Found.push_back(Name);
    // One archive is enough, and a -l that stays could find the shared one.
    for (int J; (J = findLibArg(CmdArgs, I + 1, Name, Style)) >= 0;)
      CmdArgs.erase(CmdArgs.begin() + J);
    // An MSVC target linked by ld.lld with GNU options (-fuse-ld=lld with
    // -Wl options) has the -l form, which stays a GNU option.
    if (MSVC && !StringRef(CmdArgs[I]).starts_with("-l")) {
      CmdArgs[I] = Args.MakeArgString(Twine("-wholearchive:") + P);
      continue;
    }
    CmdArgs[I] = "--whole-archive";
    CmdArgs.insert(CmdArgs.begin() + I + 1,
                   {Args.MakeArgString(P), "--no-whole-archive"});
  }
  if (TC.getVFS().exists(Archive("dispatch")))
    for (int I; (I = findLibArg(CmdArgs, Begin, "dispatch", Style)) >= 0;)
      CmdArgs[I] = Args.MakeArgString(Archive("dispatch"));
  if (End)
    *End += CmdArgs.size() - SizeBefore;
  return Found;
}

void gnustep::addStaticSystemLibs(const ToolChain &TC, const Sysroot &S,
                                  const ArgList &Args, ArgStringList &CmdArgs,
                                  ArrayRef<StringRef> Extra) {
  SmallString<128> Ffi(S.LibDir);
  llvm::sys::path::append(Ffi, "libgnustep-ffi.a");
  CmdArgs.push_back(Args.MakeArgString(Ffi));
  if (TC.getTriple().isOSWindows()) {
    // The Windows libraries that gnustep-base and gnustep-gui call.
    for (const char *L :
         {"-lws2_32", "-ladvapi32", "-lcomctl32", "-luser32", "-lcomdlg32",
          "-lmpr", "-lnetapi32", "-lshell32", "-lntdll"})
      CmdArgs.push_back(L);
    return;
  }
  // Windows archives name their system libraries with dependent-library
  // directives; elsewhere the build lists them in a file. Older sysroots
  // without the file for gnustep-base get the usual list.
  for (StringRef Name : Extra)
    objcfoundation::addStaticDeps(TC, S, Args, CmdArgs, Name);
  if (!objcfoundation::addStaticDeps(TC, S, Args, CmdArgs, "gnustep-base"))
    for (const char *L : {"-lm", "-ldl", "-lrt", "-lpthread"})
      CmdArgs.push_back(L);
}
