//===--- GNUstep.cpp - Portable GNUstep sysroot -----------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "GNUstep.h"
#include "clang/Basic/DiagnosticDriver.h"
#include "clang/Basic/ObjCRuntime.h"
#include "clang/Driver/Action.h"
#include "clang/Driver/Driver.h"
#include "clang/Options/Options.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/VirtualFileSystem.h"

using namespace clang;
using namespace clang::driver;
using namespace clang::driver::tools;
using namespace llvm::opt;

namespace {

// The CRT the objects use: /MT unless /MD or -fms-runtime-lib=dll*, as in
// Clang's ProcessVSRuntimeLibrary.
bool usesStaticMSVCRT(const ArgList &Args) {
  bool Static = true;
  if (const Arg *A = Args.getLastArgNoClaim(options::OPT__SLASH_M_Group))
    Static = A->getOption().matches(options::OPT__SLASH_MT) ||
             A->getOption().matches(options::OPT__SLASH_MTd);
  if (const Arg *A = Args.getLastArgNoClaim(options::OPT_fms_runtime_lib_EQ))
    Static = StringRef(A->getValue()).starts_with("static");
  return Static;
}

// Objective-C with the GNUstep runtime: an explicit gnustep runtime, or the
// non-fragile ABI that the sysroot makes the default.
bool usesGNUstepRuntime(const ArgList &Args) {
  if (const Arg *A = Args.getLastArgNoClaim(options::OPT_fnext_runtime,
                                            options::OPT_fgnu_runtime,
                                            options::OPT_fobjc_runtime_EQ)) {
    if (A->getOption().matches(options::OPT_fnext_runtime))
      return false;
    if (A->getOption().matches(options::OPT_fobjc_runtime_EQ)) {
      ObjCRuntime R;
      return !R.tryParse(A->getValue()) && R.getKind() == ObjCRuntime::GNUstep;
    }
  }
  if (const Arg *A = Args.getLastArgNoClaim(options::OPT_fobjc_abi_version_EQ))
    if (StringRef(A->getValue()) == "1")
      return false;
  return Args.hasFlagNoClaim(options::OPT_fobjc_nonfragile_abi,
                             options::OPT_fno_objc_nonfragile_abi, true);
}

std::optional<gnustep::Sysroot>
findFor(const ToolChain &TC, const ArgList &Args, types::ID Ty, bool Diagnose) {
  // Build systems pass the flag to every compile; C sources need not warn.
  Args.ClaimAllArgs(options::OPT_no_gnustep_sysroot);
  if (!types::isObjC(Ty) || !usesGNUstepRuntime(Args))
    return std::nullopt;
  std::optional<gnustep::Sysroot> S = gnustep::find(TC, Args);
  if (S && S->LibDir.empty()) {
    if (Diagnose)
      TC.getDriver().Diag(diag::warn_drv_gnustep_sysroot_no_target)
          << S->Root << TC.getTripleString();
    return std::nullopt;
  }
  return S;
}

bool hasObjCSource(const Action *A) {
  if (const auto *IA = dyn_cast<InputAction>(A))
    return types::isObjC(IA->getType());
  return llvm::any_of(A->getInputs(), hasObjCSource);
}

} // namespace

std::optional<gnustep::Sysroot> gnustep::find(const ToolChain &TC,
                                              const ArgList &Args) {
  const llvm::Triple &T = TC.getTriple();
  if (T.isOSDarwin() || Args.hasArg(options::OPT_no_gnustep_sysroot))
    return std::nullopt;

  SmallString<128> Root(TC.getDriver().Dir);
  llvm::sys::path::append(Root, "..", "sysroot", "gnustep");
  llvm::sys::path::remove_dots(Root, /*remove_dot_dot=*/true);
  SmallString<128> Probe(Root);
  llvm::sys::path::append(Probe, "include", "objc", "runtime.h");
  if (!TC.getVFS().exists(Probe))
    return std::nullopt;

  Sysroot S;
  S.Root = std::string(Root);
  SmallString<128> Inc(Root), Lib(Root);
  llvm::sys::path::append(Inc, "include");
  llvm::sys::path::append(Lib, "lib");
  // The triple as clang spells it, like lib/<triple> of the runtimes.
  llvm::sys::path::append(Inc, T.str());
  llvm::sys::path::append(Lib, T.str());
  if (!TC.getVFS().exists(Inc))
    return S;

  SmallString<128> L(Lib);
  if (T.isWindowsMSVCEnvironment() && usesStaticMSVCRT(Args))
    llvm::sys::path::append(L, "mt");
  // The directory counts when it has libobjc, shared or static.
  StringRef SharedName, StaticName;
  if (T.isWindowsMSVCEnvironment()) {
    SharedName = "objc.lib";
    StaticName = "libobjc.lib";
  } else if (T.isOSWindows()) {
    SharedName = "libobjc.dll.a";
    StaticName = "libobjc.a";
  } else {
    SharedName = "libobjc.so";
    StaticName = "libobjc.a";
  }
  auto Has = [&](StringRef N) {
    SmallString<128> P(L);
    llvm::sys::path::append(P, N);
    return TC.getVFS().exists(P);
  };
  bool HasShared = Has(SharedName);
  if (!HasShared && !Has(StaticName))
    return S;
  S.ArchInclude = std::string(Inc);
  S.LibDir = std::string(L);
  // A sysroot built with only the static libraries is used statically.
  S.Static = Args.hasArg(options::OPT_static_libobjc) ||
             (!T.isWindowsMSVCEnvironment() &&
              Args.hasArgNoClaim(options::OPT_static)) ||
             !HasShared;
  return S;
}

bool gnustep::usedFor(const ToolChain &TC, const ArgList &Args, types::ID Ty) {
  return findFor(TC, Args, Ty, /*Diagnose=*/false).has_value();
}

void gnustep::addPreprocessorArgs(const ToolChain &TC, const ArgList &Args,
                                  ArgStringList &CC1Args, types::ID Ty) {
  std::optional<Sysroot> S = findFor(TC, Args, Ty, /*Diagnose=*/false);
  if (!S)
    return;
  // What gnustep-config --objc-flags defines.
  for (const char *M :
       {"-DGNUSTEP", "-DGNUSTEP_BASE_LIBRARY=1", "-DGNUSTEP_RUNTIME=1",
        "-D_NONFRAGILE_ABI=1", "-D_NATIVE_OBJC_EXCEPTIONS"})
    CC1Args.push_back(M);
  if (TC.getTriple().isOSWindows()) {
    // dllimport for the DLLs, nothing for the static libraries.
    CC1Args.push_back(S->Static ? "-DOBJC_STATIC" : "-DGNUSTEP_WITH_DLL");
  }
}

void gnustep::addIncludeArgs(const ToolChain &TC, const ArgList &Args,
                             ArgStringList &CC1Args, types::ID Ty) {
  if (Args.hasArg(options::OPT_nostdinc, options::OPT_nostdlibinc))
    return;
  std::optional<Sysroot> S = findFor(TC, Args, Ty, /*Diagnose=*/true);
  if (!S)
    return;
  SmallString<128> Inc(S->Root);
  llvm::sys::path::append(Inc, "include");
  CC1Args.push_back("-internal-isystem");
  CC1Args.push_back(Args.MakeArgString(S->ArchInclude));
  CC1Args.push_back("-internal-isystem");
  CC1Args.push_back(Args.MakeArgString(Inc));
}

void gnustep::addCodeGenArgs(const ToolChain &TC, const ArgList &Args,
                             ArgStringList &CC1Args, types::ID Ty) {
  std::optional<Sysroot> S = findFor(TC, Args, Ty, /*Diagnose=*/false);
  // COFF marks the Blocks runtime dllimport unless it is linked statically.
  if (S && S->Static && TC.getTriple().isOSBinFormatCOFF() &&
      !Args.hasArgNoClaim(options::OPT_static_libclosure))
    CC1Args.push_back("-static-libclosure");
}

static std::optional<gnustep::Sysroot> findForLink(const ToolChain &TC,
                                                   const ArgList &Args) {
  Args.ClaimAllArgs(options::OPT_no_gnustep_sysroot);
  if (Args.hasArg(options::OPT_nostdlib) || !usesGNUstepRuntime(Args))
    return std::nullopt;
  std::optional<gnustep::Sysroot> S = gnustep::find(TC, Args);
  if (!S || S->LibDir.empty())
    return std::nullopt;
  return S;
}

// What a static libgnustep-base needs from the system: the build writes one
// -l<name> per line to libgnustep-base.deps next to the archive (ICU when it
// was built with it), after a -L<dir> for any library outside the linker's
// default directories. Older sysroots without the file get the usual list.
static void addStaticBaseDeps(const ToolChain &TC, const gnustep::Sysroot &S,
                              const ArgList &Args, ArgStringList &CmdArgs) {
  SmallString<128> P(S.LibDir);
  llvm::sys::path::append(P, "libgnustep-base.deps");
  if (auto Buf = TC.getVFS().getBufferForFile(P)) {
    SmallVector<StringRef, 0> Lines;
    (*Buf)->getBuffer().split(Lines, '\n');
    for (StringRef L : Lines) {
      L = L.trim();
      if (L.size() > 2 && (L.starts_with("-l") || L.starts_with("-L")))
        CmdArgs.push_back(Args.MakeArgString(L));
    }
    return;
  }
  for (const char *L : {"-lm", "-ldl", "-lrt", "-lpthread"})
    CmdArgs.push_back(L);
}

void gnustep::addLibraryPathArgs(const ToolChain &TC, const ArgList &Args,
                                 ArgStringList &CmdArgs, LinkStyle Style) {
  std::optional<Sysroot> S = findForLink(TC, Args);
  if (!S)
    return;
  if (Style == LinkStyle::MSVC)
    CmdArgs.push_back(Args.MakeArgString("-libpath:" + S->LibDir));
  else
    CmdArgs.push_back(Args.MakeArgString("-L" + S->LibDir));
}

bool gnustep::addLinkArgs(const ToolChain &TC, const ArgList &Args,
                          const InputInfoList &Inputs, ArgStringList &CmdArgs,
                          LinkStyle Style) {
  std::optional<Sysroot> S = findForLink(TC, Args);
  if (!S)
    return false;

  bool LinkRuntime = Args.hasArg(options::OPT_fobjc_link_runtime) ||
                     llvm::any_of(Inputs, [](const InputInfo &I) {
                       return I.getAction() && hasObjCSource(I.getAction());
                     });
  // A relocatable link leaves runtime references unresolved.
  if (!LinkRuntime || Args.hasArg(options::OPT_nodefaultlibs, options::OPT_r))
    return false;

  auto LibFile = [&](StringRef Name) {
    SmallString<128> P(S->LibDir);
    llvm::sys::path::append(P, Name);
    return Args.MakeArgString(P);
  };

  const llvm::Triple &T = TC.getTriple();
  if (Style == LinkStyle::MSVC) {
    if (!S->Static) {
      CmdArgs.push_back(LibFile("gnustep-base.lib"));
      CmdArgs.push_back(LibFile("objc.lib"));
      return false;
    }
    // Classes and categories are only looked up at run time, so the linker
    // must keep every member. The archives name their system libraries
    // with /DEFAULTLIB.
    CmdArgs.push_back(Args.MakeArgString(Twine("-wholearchive:") +
                                         LibFile("libgnustep-base.lib")));
    CmdArgs.push_back(
        Args.MakeArgString(Twine("-wholearchive:") + LibFile("libobjc.lib")));
    CmdArgs.push_back(LibFile("libffi.lib"));
    return false;
  }

  if (!S->Static) {
    CmdArgs.push_back("-lgnustep-base");
    CmdArgs.push_back("-lobjc");
    // On MinGW @catch uses the C++ personality and __cxa_* routines.
    return T.isOSWindows();
  }
  CmdArgs.push_back("--whole-archive");
  CmdArgs.push_back(LibFile("libgnustep-base.a"));
  CmdArgs.push_back(LibFile("libobjc.a"));
  CmdArgs.push_back("--no-whole-archive");
  CmdArgs.push_back(LibFile("libffi.a"));
  if (T.isOSWindows()) {
    // gnustep-make's TARGET_SYSTEM_LIBS for mingw32.
    for (const char *L :
         {"-lws2_32", "-ladvapi32", "-lcomctl32", "-luser32", "-lcomdlg32",
          "-lmpr", "-lnetapi32", "-lshell32", "-lntdll"})
      CmdArgs.push_back(L);
  } else {
    // Windows archives name their system libraries with dependent-library
    // directives; elsewhere the build lists them in a file.
    addStaticBaseDeps(TC, *S, Args, CmdArgs);
  }
  // libobjc has C++ parts (Objective-C++ exception interoperation).
  return true;
}
