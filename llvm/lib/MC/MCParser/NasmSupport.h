//===- NasmSupport.h - Helpers shared by the NASM lexer and parser -*- C++ -*-//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Lexical helpers for the NASM dialect: identifier classes, numeric constants
// and quoted strings. They are shared by the NASM mode of AsmLexer, the NASM
// preprocessor and the NASM parser so that all three agree on the syntax.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_MC_MCPARSER_NASMSUPPORT_H
#define LLVM_LIB_MC_MCPARSER_NASMSUPPORT_H

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/StringRef.h"
#include <string>

namespace llvm {
namespace nasm {

/// First character of an identifier: letters, '_', '.', '?' and '@'.
inline bool isIdentStart(char C) {
  return (C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z') || C == '_' ||
         C == '.' || C == '?' || C == '@';
}

/// Other characters of an identifier.
inline bool isIdentChar(char C) {
  return isIdentStart(C) || (C >= '0' && C <= '9') || C == '$' || C == '#' ||
         C == '@' || C == '~';
}

/// Scan a numeric constant that starts at \p P (a digit, or '$' followed by a
/// digit). Returns the end of the token and sets \p IsFloat when the token is
/// a floating-point constant.
const char *scanNumber(const char *P, bool &IsFloat);

/// Parse a NASM integer constant (0x/0h/$ prefixes, h/x/d/t/q/o/b/y suffixes,
/// underscores). Returns true on error.
bool parseInteger(StringRef Text, APInt &Value);

/// Decode a quoted string ('...', "..." or `...` with C escapes). Returns true
/// on error and sets \p Err.
bool unquoteString(StringRef Quoted, std::string &Out, std::string &Err);

/// Value of a character constant: the string bytes in little-endian order.
uint64_t charConstantValue(StringRef Bytes);

/// Map a NASM floating-point token to text APFloat understands (underscores
/// removed). Returns false when the token is not a floating-point constant.
bool normalizeFloat(StringRef Text, std::string &Out);

} // namespace nasm
} // namespace llvm

#endif // LLVM_LIB_MC_MCPARSER_NASMSUPPORT_H
