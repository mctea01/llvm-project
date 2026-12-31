//===--- ObjCFoundation.h - Objective-C class libraries ---------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Off Darwin, Objective-C with libobjc2 and a class library from a sysroot
// next to the compiler. -fobjc-foundation= selects it:
//
//   gnustep  <driver dir>/../sysroot/gnustep, gnustep-base. The default, used
//            when it is there.
//   swift    <driver dir>/../sysroot/objc-swift, ObjCFoundation, built on
//            Swift's Foundation.
//   none     Nothing is added (also spelled -no-gnustep-sysroot).
//
// All have the same layout:
//
//   include/             objc/, Foundation/, Block.h
//   include/<triple>/    headers of that target; must exist for gnustep
//   lib/<triple>/        shared and static libraries (MSVC: /MD)
//   lib/<triple>/mt/     MSVC /MT libraries
//
// The libraries are objc and the class library: lib<name>.so and lib<name>.a,
// on MinGW lib<name>.dll.a and lib<name>.a, on MSVC <name>.lib for the DLL and
// lib<name>.lib. The class library must define NSLog. Shared ones of swift come
// with BlocksRuntime, the Blocks runtime of Swift; libobjc of gnustep has its
// own.
//
// <triple> is the target as clang spells it, or with the usual vendor (pc for
// MSVC, w64 for MinGW, otherwise unknown) and without a version of MSVC.
//
// Supported are the targets with the linker jobs of Gnu.cpp (such as Linux),
// MinGW.cpp and MSVC.cpp.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_DRIVER_TOOLCHAINS_OBJCFOUNDATION_H
#define LLVM_CLANG_LIB_DRIVER_TOOLCHAINS_OBJCFOUNDATION_H

#include "clang/Driver/InputInfo.h"
#include "clang/Driver/Tool.h"
#include "clang/Driver/ToolChain.h"
#include "clang/Driver/Types.h"
#include "llvm/Option/ArgList.h"
#include <string>

namespace clang {
namespace driver {
namespace tools {
namespace objcfoundation {

enum class Kind { GNUstep, Swift };

struct Sysroot {
  Kind K = Kind::GNUstep;
  std::string Root;        ///< <prefix>/sysroot/<name>
  std::string ArchInclude; ///< include/<triple>, or empty
  std::string LibDir;      ///< lib/<triple>, or lib/<triple>/mt for MSVC /MT
  /// -static-libobjc, -static and -static-pie off MSVC, or no shared libobjc.
  bool Static = false;
};

/// Reports a value of -fobjc-foundation= that does not exist, for any input,
/// and an unsupported target when -fobjc-link-runtime is given.
void checkOption(const ToolChain &TC, const llvm::opt::ArgList &Args);

/// True when an input of type \p Ty uses a sysroot: Objective-C with the
/// GNUstep runtime (the default off Darwin, or -fobjc-runtime=gnustep-*).
bool usedFor(const ToolChain &TC, const llvm::opt::ArgList &Args, types::ID Ty);

/// Macros, before the user's -D/-U so that those win. Diagnoses a sysroot
/// that is missing or has nothing for the target.
void addPreprocessorArgs(const ToolChain &TC, const llvm::opt::ArgList &Args,
                         llvm::opt::ArgStringList &CC1Args, types::ID Ty);

/// Header directories, ahead of the toolchain's system directories.
void addIncludeArgs(const ToolChain &TC, const llvm::opt::ArgList &Args,
                    llvm::opt::ArgStringList &CC1Args, types::ID Ty);

/// Code generation flags (static Blocks runtime on COFF).
void addCodeGenArgs(const ToolChain &TC, const llvm::opt::ArgList &Args,
                    llvm::opt::ArgStringList &CC1Args, types::ID Ty);

enum class LinkStyle { GNU, MSVC };

/// The library directory, ahead of the toolchain's own (a GCC installation
/// can have a libobjc of its own), so that -lobjc finds the sysroot's.
void addLibraryPathArgs(const ToolChain &TC, const llvm::opt::ArgList &Args,
                        llvm::opt::ArgStringList &CmdArgs, LinkStyle Style);

/// The class library and libobjc when an Objective-C source is linked or
/// -fobjc-link-runtime is given. \p InputsBegin is where the linker inputs
/// start; a static GNUstep link rewrites its libraries among them. Returns
/// true when the caller must also link the C++ standard library: static
/// libobjc with a GNU linker, and MinGW, where @catch uses the C++ runtime.
bool addLinkArgs(const ToolChain &TC, const llvm::opt::ArgList &Args,
                 const InputInfoList &Inputs, llvm::opt::ArgStringList &CmdArgs,
                 LinkStyle Style, size_t InputsBegin = 0,
                 size_t *InputsEnd = nullptr);

/// The -l and -L lines of lib<Name>.deps, if there is such a file.
bool addStaticDeps(const ToolChain &TC, const Sysroot &S,
                   const llvm::opt::ArgList &Args,
                   llvm::opt::ArgStringList &CmdArgs, StringRef Name);

} // namespace objcfoundation
} // namespace tools
} // namespace driver
} // namespace clang

#endif // LLVM_CLANG_LIB_DRIVER_TOOLCHAINS_OBJCFOUNDATION_H
