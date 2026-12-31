//===- OutputSync.h - Output of parallel jobs in one piece ------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_GMAKE_OUTPUTSYNC_H
#define LLVM_TOOLS_LLVM_GMAKE_OUTPUTSYNC_H

#include "Shell.h"

namespace gmake {

/// Holds in temporary files what a recipe writes, until it can be shown in one
/// piece.
class OutputBuffer {
public:
  /// Null if a temporary file cannot be made.
  static std::unique_ptr<OutputBuffer> create();

  const FileRef &out() const { return Out; }
  const FileRef &err() const { return Err; }
  /// Shows the text and forgets it.  If there is any, it comes between Before
  /// and After, and no other make of the same build writes meanwhile.
  void show(StringRef Before, StringRef After);

private:
  FileRef Out, Err; // the same if both go to the same place
};

/// The name of the lock that recursive makes share, for MAKEFLAGS.  Empty
/// where they find it without one.
std::string syncMutex();
void setSyncMutex(StringRef Name);

} // namespace gmake

#endif
