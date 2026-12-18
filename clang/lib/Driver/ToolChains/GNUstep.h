//===--- GNUstep.h - Portable GNUstep sysroot -------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Portable toolchain: Objective-C with GNUstep (libobjc2 + gnustep-base) from
// <driver dir>/../sysroot/gnustep, without gnustep-make or gnustep-config.
//
//   include/                       objc/, Foundation/, GNUstepBase/, Block.h
//   include/<triple>/GNUstepBase/  GSConfig.h of that target
//   lib/<triple>/                  shared and static libraries (MSVC: /MD)
//   lib/<triple>/mt/               MSVC /MT libraries
//   bin/<triple>[/mt]/             Windows DLLs and GNUstep.conf
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_DRIVER_TOOLCHAINS_GNUSTEP_H
#define LLVM_CLANG_LIB_DRIVER_TOOLCHAINS_GNUSTEP_H

#include "clang/Driver/Driver.h"
#include "clang/Driver/InputInfo.h"
#include "clang/Driver/ToolChain.h"
#include "clang/Driver/Types.h"
#include "llvm/Option/ArgList.h"
#include <optional>
#include <string>

namespace clang {
namespace driver {
namespace tools {
namespace gnustep {

struct Sysroot {
  std::string Root;        ///< <prefix>/sysroot/gnustep
  std::string ArchInclude; ///< include/<triple>
  std::string LibDir;      ///< lib/<triple>, or lib/<triple>/mt for MSVC /MT
  bool Static = false; ///< -static-libobjc, -static off MSVC, or no shared lib
};

/// The GNUstep sysroot, if there is one and -no-gnustep-sysroot is not given.
/// LibDir is empty when it has no libobjc for this target (and CRT on MSVC).
std::optional<Sysroot> find(const ToolChain &TC,
                            const llvm::opt::ArgList &Args);

/// True when an input of type \p Ty uses the sysroot: Objective-C with the
/// GNUstep runtime (the default off Darwin, or -fobjc-runtime=gnustep-*).
bool usedFor(const ToolChain &TC, const llvm::opt::ArgList &Args, types::ID Ty);

/// Macros, before the user's -D/-U so that those win.
void addPreprocessorArgs(const ToolChain &TC, const llvm::opt::ArgList &Args,
                         llvm::opt::ArgStringList &CC1Args, types::ID Ty);

/// Header directories, ahead of the toolchain's system directories.
/// Diagnoses a sysroot that has nothing for the target.
void addIncludeArgs(const ToolChain &TC, const llvm::opt::ArgList &Args,
                    llvm::opt::ArgStringList &CC1Args, types::ID Ty);

/// Code generation flags (static Blocks runtime on COFF).
void addCodeGenArgs(const ToolChain &TC, const llvm::opt::ArgList &Args,
                    llvm::opt::ArgStringList &CC1Args, types::ID Ty);

enum class LinkStyle { GNU, MSVC };

/// The library directory, ahead of the toolchain's own (a GCC installation
/// can have a libobjc of its own), so that -lobjc and -lgnustep-base find the
/// sysroot's libraries.
void addLibraryPathArgs(const ToolChain &TC, const llvm::opt::ArgList &Args,
                        llvm::opt::ArgStringList &CmdArgs, LinkStyle Style);

/// gnustep-base and libobjc when an Objective-C source is linked or
/// -fobjc-link-runtime is given. In a static link, the program's
/// -lgnustep-corebase, -lgnustep-gui and -lgnustep-back from \p InputsBegin
/// on (the linker inputs) become their whole archives, with gnustep-back
/// added for gnustep-gui. Returns true when the caller
/// must also link the C++ standard library: static libobjc with a GNU linker,
/// and MinGW, where @catch uses the C++ runtime.
bool addLinkArgs(const ToolChain &TC, const llvm::opt::ArgList &Args,
                 const InputInfoList &Inputs, llvm::opt::ArgStringList &CmdArgs,
                 LinkStyle Style, size_t InputsBegin = 0,
                 size_t *InputsEnd = nullptr);

} // namespace gnustep
} // namespace tools
} // namespace driver
} // namespace clang

#endif // LLVM_CLANG_LIB_DRIVER_TOOLCHAINS_GNUSTEP_H
