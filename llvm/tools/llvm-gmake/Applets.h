//===- Applets.h - Option parsing for the utilities -------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_GMAKE_APPLETS_H
#define LLVM_TOOLS_LLVM_GMAKE_APPLETS_H

#include "Shell.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringExtras.h"

namespace gmake {

/// Short options as getopt() describes them ("ab:"), with long names for them.
struct Options {
  std::string Name;
  std::vector<std::pair<char, std::string>> Found;
  Strings Rest;

  bool parse(ShellState &S, const Strings &Args, StringRef Short,
             llvm::ArrayRef<std::pair<const char *, char>> Long = {},
             bool Permute = true);
  bool has(char C) const {
    return llvm::any_of(Found, [&](const auto &F) { return F.first == C; });
  }
  StringRef value(char C) const {
    for (const auto &F : llvm::reverse(Found))
      if (F.first == C)
        return F.second;
    return "";
  }
};

} // namespace gmake

#endif
