//===- ArmasmTranslator.h - armasm64 source to MC assembly ------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Translates Microsoft armasm64 source into the GNU-style assembly that the
// AArch64 MC parser reads. Conditional assembly, variables, macros and
// includes are evaluated here; every output line is preceded by a
// '# line "file"' marker whenever it does not follow the previous one, so MC
// diagnostics and DWARF line tables point at the original source.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_ARMASM64_ARMASMTRANSLATOR_H
#define LLVM_TOOLS_LLVM_ARMASM64_ARMASMTRANSLATOR_H

#include "llvm/ADT/StringRef.h"
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace llvm {
namespace armasm {

struct TranslatorOptions {
  std::vector<std::string> IncludeDirs;
  // "NAME SETA expr", "NAME SETL expr" or "NAME SETS expr".
  std::vector<std::string> Predefines;
  // -noesc: backslashes in strings are literal characters.
  bool NoEscapes = false;
};

struct Diagnostic {
  enum Kind { Error, Warning, Note } K;
  std::string File; // empty for command-line problems
  unsigned Line = 0;
  std::string Message;
};

class Translator {
public:
  using DiagFn = std::function<void(const Diagnostic &)>;

  Translator(TranslatorOptions Opts, DiagFn Report);
  ~Translator();

  // Translates the main file. Returns false if an error was reported.
  bool run(StringRef FileName, StringRef Contents, std::string &Out);

  // The original text of a source line, for diagnostics; null if unknown.
  const std::string *getSourceLine(StringRef File, unsigned Line) const;

  // True if the name was declared with IMPORT or EXTERN.
  bool isImported(StringRef Name) const;

  // Where a name was first used as a symbol, for diagnostics about it.
  // Returns false if the name was never seen in an operand or expression.
  bool getFirstUse(StringRef Name, std::string &File, unsigned &Line) const;

private:
  struct Impl;
  Impl *P;
};

} // namespace armasm
} // namespace llvm

#endif
