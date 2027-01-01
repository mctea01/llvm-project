//===- Applets.h - Option parsing for the utilities -------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_GMAKE_APPLETS_H
#define LLVM_TOOLS_LLVM_GMAKE_APPLETS_H

#include "PosixRegex.h"
#include "Shell.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringExtras.h"

namespace gmake {

/// Short options as getopt() describes them ("ab:c::"), with long names for
/// them.  What is not listed is an error: an option that has no effect must not
/// pass for one that has.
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

inline FileRef fdOf(const ShellState &S, int N) {
  auto It = S.FDs.find(N);
  return It == S.FDs.end() ? nullptr : It->second;
}

/// Writes through a buffer.  What goes to descriptor 1 reports its errors
/// through the shell; for other files, see Error.
class Writer {
public:
  explicit Writer(ShellState &S) : S(&S) {}
  explicit Writer(FileRef F) : F(std::move(F)) {}
  ~Writer() { flush(); }
  Writer(const Writer &) = delete;
  Writer &operator=(const Writer &) = delete;
  void put(StringRef T) {
    Buf += T;
    if (Buf.size() > 32768)
      flush();
  }
  void put(char C) { put(StringRef(&C, 1)); }
  void flush();
  /// False once nobody takes the output any more.
  bool ok() const { return S ? !S->Broken && !S->WriteError : !Error; }
  std::error_code Error;

private:
  ShellState *S = nullptr;
  FileRef F;
  std::string Buf;
};

/// What a unit after a number stands for, as in 2kB or 1M; 0 if it is none.
uint64_t unitOf(StringRef Suffix);

/// Reads lines as they come, so that a program that writes to a pipe need not
/// end first.  What was read too much goes back to a file.
class LineReader {
public:
  /// Out is flushed before anything that may wait.
  explicit LineReader(FileRef F, Writer *Out = nullptr, char Delim = '\n')
      : F(std::move(F)), Out(Out), Delim(Delim) {}
  ~LineReader();
  LineReader(const LineReader &) = delete;
  LineReader &operator=(const LineReader &) = delete;
  /// The next line without its end, valid until the next call.
  bool next(StringRef &Line);
  /// True if there is another line.
  bool more();
  /// Goes back to where it started, except in what is no file.
  void restart();
  /// The last line had no newline at its end.
  bool Unended = false;
  /// Why reading stopped, if that was not the end of the file.
  std::error_code Error;

private:
  bool fill();
  FileRef F;
  Writer *Out;
  char Delim;
  std::string Buf;
  size_t Pos = 0;
  size_t Taken = 0; // what came from F so far
  bool AtEnd = false;
};

/// Calls Fn with a reader for each operand (or descriptor 0); returns RC, or
/// Bad if one could not be opened.
int eachInput(ShellState &S, StringRef Name, const Strings &Files, int Bad,
              llvm::function_ref<bool(StringRef, FileRef)> Fn);
/// The length of T and a part of it, in bytes or in characters.
size_t textLength(StringRef T, bool Bytes);
StringRef textSlice(StringRef T, size_t From, size_t N, bool Bytes);
/// True if the user asks for bytes and not for UTF-8: LC_ALL=C.
bool byteLocale(const ShellState &S);
/// Expands backslash escapes; returns false at \\c.
bool expandEscapes(StringRef S, std::string &Out, bool Octal0);

int doSed(ShellState &S, const Strings &Args);
int doGrep(ShellState &S, const Strings &Args);
int doExpr(ShellState &S, const Strings &Args);
int doDiff(ShellState &S, const Strings &Args);
int doCmp(ShellState &S, const Strings &Args);

} // namespace gmake

#endif
