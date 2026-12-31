//===--- GNUstep.h - GNUstep sysroot ----------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// What -fobjc-foundation=gnustep has beyond ObjCFoundation.h: the macros of
// gnustep-config, and the static links of gnustep-gui, gnustep-back and
// gnustep-corebase.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_DRIVER_TOOLCHAINS_GNUSTEP_H
#define LLVM_CLANG_LIB_DRIVER_TOOLCHAINS_GNUSTEP_H

#include "ObjCFoundation.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"

namespace clang {
namespace driver {
namespace tools {
namespace gnustep {

void addPreprocessorArgs(const ToolChain &TC, const objcfoundation::Sysroot &S,
                         llvm::opt::ArgStringList &CC1Args);

/// In a static link, the program's -lgnustep-corebase, -lgnustep-gui and
/// -lgnustep-back become their whole archives, with gnustep-back added for
/// gnustep-gui. Returns the ones that were there.
SmallVector<StringRef, 3>
replaceStaticExtraLibs(const ToolChain &TC, const objcfoundation::Sysroot &S,
                       const llvm::opt::ArgList &Args,
                       llvm::opt::ArgStringList &CmdArgs, size_t Begin,
                       size_t *End, objcfoundation::LinkStyle Style);

/// What the static gnustep-base and the libraries in \p Extra need, with GNU
/// linkers.
void addStaticSystemLibs(const ToolChain &TC, const objcfoundation::Sysroot &S,
                         const llvm::opt::ArgList &Args,
                         llvm::opt::ArgStringList &CmdArgs,
                         ArrayRef<StringRef> Extra);

} // namespace gnustep
} // namespace tools
} // namespace driver
} // namespace clang

#endif // LLVM_CLANG_LIB_DRIVER_TOOLCHAINS_GNUSTEP_H
