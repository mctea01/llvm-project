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
// diagnostics and DWARF line tables point at the original source. With
// CodeView, .cv_loc directives give each instruction the line of the source
// statement, or of the outermost macro call that wrote it.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_ARMASM64_ARMASMTRANSLATOR_H
#define LLVM_TOOLS_LLVM_ARMASM64_ARMASMTRANSLATOR_H

#include "llvm/ADT/StringRef.h"
#include <functional>
#include <map>
#include <memory>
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
  // -g: write CodeView line information (.cv_* directives) and a .debug$S
  // section with S_OBJNAME and S_COMPILE3 records.
  bool CodeView = false;
  // Without -g: still write S_OBJNAME and an S_COMPILE3 record that says
  // the object has no debug information, as armasm64 does.
  bool CodeViewObjInfo = false;
  // -gh:SHA1 picks SHA-1 source checksums; SHA-256 is the default.
  bool ChecksumSHA1 = false;
  // The object file path for S_OBJNAME, and the CPU for S_COMPILE3.
  std::string ObjectName;
  bool Arm64EC = false;
  // -list: mark the bytes of every source line with a pair of temporary
  // labels, .Larmasm_lstN before and .Larmasm_lsteN after them.
  bool Listing = false;
  // -sourcelink with -g: the Source Link JSON text, written as an
  // LF_STRING_ID type that an S_SOURCELINK record points to.
  std::string SourceLink;
};

// One source line in processing order, for the listing file.
struct ListingLine {
  std::string File;
  unsigned Line = 0;
  // 0 for a line of a source file, N for a line of a macro expanded N deep.
  unsigned MacroDepth = 0;
  // The line is in a conditional branch that was not assembled.
  bool Skipped = false;
  // The number in the line's .Larmasm_lstN/.Larmasm_lsteN labels, or -1
  // when the line wrote no bytes.
  int Label = -1;
  // For a line of a macro expansion, its text after substitution, without
  // the comment; empty otherwise.
  std::string Text;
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

  // Symbols declared with IMPORT sym, WEAK alias. References to them must
  // stay on them instead of being folded into the alias.
  const std::vector<std::string> &weakAliasSymbols() const;

  // True if the name was declared with IMPORT or EXTERN.
  bool isImported(StringRef Name) const;

  // Where a name was first used as a symbol, for diagnostics about it.
  // Returns false if the name was never seen in an operand or expression.
  bool getFirstUse(StringRef Name, std::string &File, unsigned &Line) const;

  // True if the symbol has the function type in the object only so that MC
  // keeps branches to it as relocations; armasm64 writes type 0 for it.
  bool dropsFunctionType(StringRef Name) const;

  // The lines processed by run(), when TranslatorOptions::Listing is set.
  std::vector<ListingLine> getListing() const;

  Translator(const Translator &) = delete;
  Translator &operator=(const Translator &) = delete;

private:
  struct Impl;
  std::unique_ptr<Impl> P;
};

} // namespace armasm
} // namespace llvm

#endif
