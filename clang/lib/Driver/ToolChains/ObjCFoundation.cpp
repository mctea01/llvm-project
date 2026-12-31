//===--- ObjCFoundation.cpp - Objective-C class libraries -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ObjCFoundation.h"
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

using objcfoundation::Kind;
using objcfoundation::LinkStyle;
using objcfoundation::Sysroot;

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

bool hasObjCSource(const Action *A) {
  if (const auto *IA = dyn_cast<InputAction>(A))
    return types::isObjC(IA->getType());
  return llvm::any_of(A->getInputs(), hasObjCSource);
}

// -fobjc-foundation=, or GNUstep when there is no such option. nullopt for
// "none" and for a value that does not exist.
std::optional<Kind> selectedKind(const ArgList &Args) {
  const Arg *A = Args.getLastArg(options::OPT_fobjc_foundation_EQ);
  if (!A || StringRef(A->getValue()) == "gnustep")
    return Kind::GNUstep;
  if (StringRef(A->getValue()) == "swift")
    return Kind::Swift;
  return std::nullopt;
}

StringRef sysrootName(Kind K) {
  return K == Kind::GNUstep ? "gnustep" : "objc-swift";
}

// The class library: lib<name>.so, <name>.lib, and so on.
StringRef libraryName(Kind K) {
  return K == Kind::GNUstep ? "gnustep-base" : "ObjCFoundation";
}

std::string sysrootPath(const ToolChain &TC, Kind K) {
  SmallString<128> Root(TC.getDriver().Dir);
  llvm::sys::path::append(Root, "..", "sysroot", sysrootName(K));
  llvm::sys::path::remove_dots(Root, /*remove_dot_dot=*/true);
  return std::string(Root);
}

// The selected sysroot, if it is there. LibDir is empty when it has no
// libobjc for this target (and CRT on MSVC).
std::optional<Sysroot> find(const ToolChain &TC, const ArgList &Args) {
  const llvm::Triple &T = TC.getTriple();
  std::optional<Kind> K = selectedKind(Args);
  if (!K || T.isOSDarwin())
    return std::nullopt;

  Sysroot S;
  S.K = *K;
  S.Root = sysrootPath(TC, *K);
  SmallString<128> Probe(S.Root);
  llvm::sys::path::append(Probe, "include", "objc", "runtime.h");
  if (!TC.getVFS().exists(Probe))
    return std::nullopt;

  SmallString<128> Inc(S.Root), L(S.Root);
  // The triple as clang spells it, like lib/<triple> of the runtimes.
  llvm::sys::path::append(Inc, "include", T.str());
  llvm::sys::path::append(L, "lib", T.str());
  if (!TC.getVFS().exists(Inc))
    return S;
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

// The sysroot for compiling an input of type Ty.
std::optional<Sysroot> findFor(const ToolChain &TC, const ArgList &Args,
                               types::ID Ty) {
  if (!types::isObjC(Ty) || !usesGNUstepRuntime(Args))
    return std::nullopt;
  std::optional<Sysroot> S = find(TC, Args);
  if (S && S->LibDir.empty())
    return std::nullopt;
  return S;
}

// Without the option a missing sysroot is normal, and one without this target
// is worth a warning. A class library that was asked for has to be there.
void diagnose(const ToolChain &TC, const ArgList &Args) {
  const Driver &D = TC.getDriver();
  std::optional<Kind> K = selectedKind(Args);
  const Arg *A = Args.getLastArg(options::OPT_fobjc_foundation_EQ);
  if (!K) {
    if (StringRef(A->getValue()) != "none")
      D.Diag(diag::err_drv_invalid_value)
          << A->getAsString(Args) << A->getValue();
    return;
  }
  if (A && TC.getTriple().isOSDarwin()) {
    D.Diag(diag::err_drv_unsupported_opt_for_target)
        << A->getAsString(Args) << TC.getTripleString();
    return;
  }
  std::optional<Sysroot> S = find(TC, Args);
  if (S && !S->LibDir.empty())
    return;
  if (A)
    D.Diag(diag::err_drv_objc_foundation_not_found)
        << A->getAsString(Args) << TC.getTripleString() << sysrootPath(TC, *K);
  else if (S)
    D.Diag(diag::warn_drv_gnustep_sysroot_no_target)
        << S->Root << TC.getTripleString();
}

} // namespace

bool objcfoundation::usedFor(const ToolChain &TC, const ArgList &Args,
                             types::ID Ty) {
  return findFor(TC, Args, Ty).has_value();
}

void objcfoundation::addPreprocessorArgs(const ToolChain &TC,
                                         const ArgList &Args,
                                         ArgStringList &CC1Args, types::ID Ty) {
  if (types::isObjC(Ty) && usesGNUstepRuntime(Args))
    diagnose(TC, Args);
  std::optional<Sysroot> S = findFor(TC, Args, Ty);
  if (!S)
    return;
  // libobjc2's headers use dllimport unless this is defined.
  if (S->Static && TC.getTriple().isOSWindows())
    CC1Args.push_back("-DOBJC_STATIC");
  if (S->K == Kind::GNUstep)
    gnustep::addPreprocessorArgs(TC, *S, CC1Args);
}

void objcfoundation::addIncludeArgs(const ToolChain &TC, const ArgList &Args,
                                    ArgStringList &CC1Args, types::ID Ty) {
  if (Args.hasArg(options::OPT_nostdinc, options::OPT_nostdlibinc))
    return;
  std::optional<Sysroot> S = findFor(TC, Args, Ty);
  if (!S)
    return;
  SmallString<128> Inc(S->Root);
  llvm::sys::path::append(Inc, "include");
  CC1Args.push_back("-internal-isystem");
  CC1Args.push_back(Args.MakeArgString(S->ArchInclude));
  CC1Args.push_back("-internal-isystem");
  CC1Args.push_back(Args.MakeArgString(Inc));
}

void objcfoundation::addCodeGenArgs(const ToolChain &TC, const ArgList &Args,
                                    ArgStringList &CC1Args, types::ID Ty) {
  std::optional<Sysroot> S = findFor(TC, Args, Ty);
  // COFF marks the Blocks runtime dllimport unless it is linked statically.
  if (S && S->Static && TC.getTriple().isOSBinFormatCOFF() &&
      !Args.hasArgNoClaim(options::OPT_static_libclosure))
    CC1Args.push_back("-static-libclosure");
}

static std::optional<Sysroot> findForLink(const ToolChain &TC,
                                          const ArgList &Args) {
  if (Args.hasArg(options::OPT_nostdlib) || !usesGNUstepRuntime(Args))
    return std::nullopt;
  std::optional<Sysroot> S = find(TC, Args);
  if (!S || S->LibDir.empty())
    return std::nullopt;
  return S;
}

// What a static lib<Name>.a needs: the build writes one -l<name> per line to
// lib<Name>.deps next to the archive (the optional libraries it was built
// with, ICU, the system libraries), after a -L<dir> for any library outside
// the linker's default directories. Returns false when there is no file.
bool objcfoundation::addStaticDeps(const ToolChain &TC, const Sysroot &S,
                                   const ArgList &Args, ArgStringList &CmdArgs,
                                   StringRef Name) {
  SmallString<128> P(S.LibDir);
  llvm::sys::path::append(P, "lib" + Name + ".deps");
  auto Buf = TC.getVFS().getBufferForFile(P);
  if (!Buf)
    return false;
  SmallVector<StringRef, 0> Lines;
  (*Buf)->getBuffer().split(Lines, '\n');
  for (StringRef L : Lines) {
    L = L.trim();
    if (L.size() > 2 && (L.starts_with("-l") || L.starts_with("-L")))
      CmdArgs.push_back(Args.MakeArgString(L));
  }
  return true;
}

// Every link gets the directory, for -lobjc and the class library. Libraries
// in it that programs may also have from elsewhere have a "gnustep-" prefix
// (libgnustep-z.a), so that -lz of any program still finds the system's.
void objcfoundation::addLibraryPathArgs(const ToolChain &TC,
                                        const ArgList &Args,
                                        ArgStringList &CmdArgs,
                                        LinkStyle Style) {
  std::optional<Sysroot> S = findForLink(TC, Args);
  if (!S)
    return;
  StringRef Opt = Style == LinkStyle::MSVC ? "-libpath:" : "-L";
  CmdArgs.push_back(Args.MakeArgString(Opt + S->LibDir));
}

bool objcfoundation::addLinkArgs(const ToolChain &TC, const ArgList &Args,
                                 const InputInfoList &Inputs,
                                 ArgStringList &CmdArgs, LinkStyle Style,
                                 size_t InputsBegin, size_t *InputsEnd) {
  bool HasObjCSource = llvm::any_of(Inputs, [](const InputInfo &I) {
    return I.getAction() && hasObjCSource(I.getAction());
  });
  // A relocatable link leaves runtime references unresolved.
  if ((!HasObjCSource && !Args.hasArg(options::OPT_fobjc_link_runtime)) ||
      Args.hasArg(options::OPT_nostdlib, options::OPT_nodefaultlibs,
                  options::OPT_r) ||
      !usesGNUstepRuntime(Args))
    return false;
  // Compiling a source has already diagnosed it.
  if (!HasObjCSource && !TC.getTriple().isOSDarwin())
    diagnose(TC, Args);
  std::optional<Sysroot> S = findForLink(TC, Args);
  if (!S)
    return false;

  auto LibFile = [&](const Twine &Name) {
    SmallString<128> P(S->LibDir);
    llvm::sys::path::append(P, Name);
    return Args.MakeArgString(P);
  };
  StringRef Library = libraryName(S->K);
  bool IsGNUstep = S->K == Kind::GNUstep;

  const llvm::Triple &T = TC.getTriple();
  // Windows programs load only the DLLs they import something from.  One that
  // just sends messages to short string literals (tagged pointers) imports
  // nothing from the DLL that has their class, so import a function.
  const char *Import = T.getArch() == llvm::Triple::x86 ? "_NSLog" : "NSLog";
  if (!S->Static) {
    if (Style == LinkStyle::MSVC) {
      CmdArgs.push_back(Args.MakeArgString(Twine("-include:") + Import));
      CmdArgs.push_back(LibFile(Library + ".lib"));
      CmdArgs.push_back(LibFile("objc.lib"));
      return false;
    }
    if (T.isOSWindows()) {
      CmdArgs.push_back("-u");
      CmdArgs.push_back(Import);
    }
    // The same goes for ELF programs that are linked with --as-needed.
    bool Keep = T.isOSBinFormatELF() && !T.isOSSolaris();
    if (Keep) {
      CmdArgs.push_back("--push-state");
      CmdArgs.push_back("--no-as-needed");
    }
    CmdArgs.push_back(Args.MakeArgString("-l" + Library));
    if (Keep)
      CmdArgs.push_back("--pop-state");
    CmdArgs.push_back("-lobjc");
    // On MinGW @catch uses the C++ personality and __cxa_* routines.
    return T.isOSWindows();
  }

  // Classes and categories are only looked up at run time, so the linker must
  // keep every member of the archives.
  SmallVector<StringRef, 3> Extra;
  if (IsGNUstep)
    Extra = gnustep::replaceStaticExtraLibs(TC, *S, Args, CmdArgs, InputsBegin,
                                            InputsEnd, Style);
  if (Style == LinkStyle::MSVC) {
    // The archives name their system libraries with /DEFAULTLIB.
    CmdArgs.push_back(Args.MakeArgString(Twine("-wholearchive:") +
                                         LibFile("lib" + Library + ".lib")));
    CmdArgs.push_back(
        Args.MakeArgString(Twine("-wholearchive:") + LibFile("libobjc.lib")));
    if (IsGNUstep)
      CmdArgs.push_back(LibFile("libgnustep-ffi.lib"));
    return false;
  }
  CmdArgs.push_back("--whole-archive");
  CmdArgs.push_back(LibFile("lib" + Library + ".a"));
  CmdArgs.push_back(LibFile("libobjc.a"));
  CmdArgs.push_back("--no-whole-archive");
  if (IsGNUstep)
    gnustep::addStaticSystemLibs(TC, *S, Args, CmdArgs, Extra);
  else
    addStaticDeps(TC, *S, Args, CmdArgs, Library);
  // libobjc has C++ parts (Objective-C++ exception interoperation).
  return true;
}
