//===- PosixRegex.h - Regular expressions over UTF-8 ------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// POSIX basic and extended regular expressions, with the extensions that
// scripts use (\+ \? \| \w \s \b \< and so on).  Unlike llvm::Regex, a match
// can start anywhere in a text while '^' and \< still see what comes before,
// and '.' is a character and not a byte.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_GMAKE_POSIXREGEX_H
#define LLVM_TOOLS_LLVM_GMAKE_POSIXREGEX_H

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include <memory>
#include <string>

namespace gmake {

class PosixRegex {
public:
  enum Flags : unsigned {
    Basic = 0,
    Extended = 1,
    IgnoreCase = 2,
    Multiline = 4,     // '^' and '$' also at a newline, '.' and [^x] not on it
    Literal = 8,       // no special characters at all
    Words = 16,        // grep -w
    WholeLine = 32,    // grep -x
    Escapes = 64,      // \n, \t, \xHH ...: sed and awk
    AwkBrackets = 128, // a backslash quotes in a bracket expression
    Bytes = 256,       // a character is a byte: LC_ALL=C
    Strict = 512,      // what POSIX leaves undefined is an error: sed
    NulLines = 1024,   // for Multiline, a line ends with a null character
  };

  /// Null with *Err for a syntax error.
  static std::shared_ptr<PosixRegex> compile(llvm::StringRef Pattern,
                                             unsigned Flags, std::string *Err);
  ~PosixRegex();
  PosixRegex(const PosixRegex &) = delete;
  PosixRegex &operator=(const PosixRegex &) = delete;

  /// Finds the leftmost longest match that starts at From or later.  The first
  /// of Groups is the match; a group that took no part has null data.
  bool match(llvm::StringRef Text, size_t From = 0,
             llvm::SmallVectorImpl<llvm::StringRef> *Groups = nullptr);
  unsigned groups() const;

private:
  PosixRegex();
  struct Impl;
  std::unique_ptr<Impl> I;
};

/// The character at I, which moves behind it.  A byte that is no UTF-8 is a
/// character above the range of Unicode.
unsigned decodeChar(llvm::StringRef S, size_t &I);
void encodeChar(unsigned C, std::string &Out);
/// The number of characters.
size_t countChars(llvm::StringRef S);
unsigned upperChar(unsigned C);
unsigned lowerChar(unsigned C);
bool isAlphaChar(unsigned C);
/// [:NAME:]; false in *Known for a name that does not exist.
bool inClass(llvm::StringRef Name, unsigned C, bool *Known = nullptr);

} // namespace gmake

#endif
