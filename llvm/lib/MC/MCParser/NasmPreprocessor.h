//===- NasmPreprocessor.h - NASM preprocessor -------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A line-oriented preprocessor for the NASM dialect. It expands single-line
// macros, evaluates conditional assembly, includes files and repeats blocks,
// producing a flat text buffer for NasmParser. Every output line remembers the
// source line it came from so diagnostics point at the original input.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_MC_MCPARSER_NASMPREPROCESSOR_H
#define LLVM_LIB_MC_MCPARSER_NASMPREPROCESSOR_H

#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/SMLoc.h"
#include <memory>
#include <string>
#include <vector>

namespace llvm {
class SourceMgr;

class NasmPreprocessor {
public:
  enum TokKind { TK_Ident, TK_Number, TK_String, TK_Space, TK_Op, TK_Percent };
  struct Token {
    TokKind Kind;
    std::string Text;
  };

  explicit NasmPreprocessor(SourceMgr &SM);
  ~NasmPreprocessor();

  /// Define a macro from the command line: "NAME" or "NAME=VALUE".
  void defineFromCommandLine(StringRef Def);
  /// Undefine a macro from the command line.
  void undefineFromCommandLine(StringRef Name);
  /// Define a single-line macro whose body is \p Value.
  void define(StringRef Name, StringRef Value);

  /// Preprocess the buffer \p MainBuffer. Each line of \p Out has an entry in
  /// \p LineMap giving the start of the source line it came from. Returns true
  /// if an error was reported.
  bool run(unsigned MainBuffer, std::string &Out, std::vector<SMLoc> &LineMap);

  /// Files read by %include, in the order they were first included.
  const std::vector<std::string> &getIncludedFiles() const {
    return IncludedFiles;
  }

private:
  /// Single-line macro parameter modifiers (NASM 2.15).
  enum ParamFlag : unsigned {
    PF_Eval = 1,     // "=x": evaluate as a numeric expression.
    PF_Str = 2,      // "&x": turn into a quoted string.
    PF_StrCond = 4,  // "&&x": quote unless already a quoted string.
    PF_NoStrip = 8,  // "!x": keep whitespace and braces.
    PF_Unsigned = 16 // "=x/u": format the value as unsigned.
  };
  struct SLMacro {
    int NParams = -1; // -1 for an object-like macro.
    bool CaseInsensitive = false;
    bool Greedy = false; // The last parameter takes the remaining arguments.
    std::vector<std::string> Params;
    std::vector<unsigned> PFlags; // ParamFlag bits for each parameter.
    std::vector<char> PRadix;     // Radix letter of an "=" parameter, or 0.
    std::vector<Token> Body;
  };
  struct Line {
    std::string Text;
    SMLoc Loc;
  };
  struct Source {
    std::vector<Line> Lines;
    size_t Pos = 0;
    int64_t RepLeft = 0;  // Remaining iterations of a %rep block, 0 for files.
    size_t CondDepth = 0; // Conditional nesting depth at the %rep.
    bool IsRep = false;
    std::string FileName;
  };
  struct CondState {
    bool Active; // The current branch is being assembled.
    bool Done;   // Some branch of this %if has been taken.
    bool SeenElse;
    bool ParentActive;
  };

  SourceMgr &SM;
  StringMap<std::vector<SLMacro>> Macros;  // Keyed by exact name.
  StringMap<std::vector<SLMacro>> IMacros; // Keyed by lower-case name.
  std::vector<std::unique_ptr<Source>> Sources;
  std::vector<CondState> Conds;
  // Constants defined with EQU so far. NASM evaluates %if in its final pass,
  // where EQU values from earlier passes are known; this covers the common
  // case of a constant defined before its use.
  StringMap<int64_t> EquValues;
  void recordEqu(const std::vector<Token> &Toks);
  std::vector<std::string> IncludedFiles;
  // %defalias aliases: alias name to target, exact and lower-case keyed.
  StringMap<std::string> Aliases, IAliases;
  bool AliasesEnabled = true;
  // Assembler state mirrored for __?DEFAULT?__ and the "$" hex warning.
  std::string DefRel = "abs", DefFS = "abs", DefGS = "abs", DefBnd = "nobnd";
  // __FLOAT_DAZ__ and __FLOAT_ROUND__, kept up to date with FLOAT.
  std::string FloatDaz = "nodaz", FloatRound = "near";
  bool DollarHex = true;
  SMLoc CurLoc;
  bool HadError = false;
  unsigned ExpansionDepth = 0;

  bool isActive() const { return Conds.empty() || Conds.back().Active; }
  void error(const Twine &Msg);
  void warning(const Twine &Msg);
  void note(const Twine &Msg);

  static std::vector<Token> tokenize(StringRef Text);
  static std::string join(const std::vector<Token> &Toks, size_t Begin = 0,
                          size_t End = ~size_t(0));
  static std::vector<Token> trim(std::vector<Token> Toks);

  bool loadFile(unsigned BufferID, StringRef Name);
  bool includeFile(StringRef Name, bool Angle);
  bool nextLine(Line &L);

  const SLMacro *findMacro(StringRef Name, int NArgs,
                           const std::vector<const SLMacro *> &Active) const;
  std::string resolveAlias(StringRef Name) const;
  bool isAlias(StringRef Name) const;
  std::string findIncludeFile(StringRef Name, bool Angle) const;
  unsigned currentBits() const;
  bool isFunction(StringRef Name) const;
  bool expandFunction(StringRef Name, const std::vector<Token> &Inner,
                      std::vector<Token> &Out,
                      std::vector<const SLMacro *> &Active);
  bool substituteArgs(const SLMacro &M, std::vector<std::vector<Token>> &Args,
                      std::vector<const SLMacro *> &Active);
  bool isDirective(StringRef Name) const;
  bool isDefined(StringRef Name) const;
  void addMacro(StringRef Name, SLMacro M);
  void removeMacro(StringRef Name);
  bool expand(const std::vector<Token> &In, std::vector<Token> &Out,
              std::vector<const SLMacro *> &Active);
  bool paste(std::vector<Token> &Toks);
  bool expandLine(std::vector<Token> &Toks);

  bool evaluate(const std::vector<Token> &Toks, int64_t &Value);
  bool evaluateCondition(StringRef Kind, std::vector<Token> Args, bool &Res);

  bool handleDirective(const std::vector<Token> &Toks, std::string &Out,
                       std::vector<SMLoc> &LineMap);
  bool parseDefine(std::vector<Token> Args, bool CaseInsensitive,
                   bool ExpandNow);
  void trackStandardMacros(const std::vector<Token> &Toks);
  void trackDefault(const std::vector<Token> &Toks);
  void trackFloat(const std::vector<Token> &Toks);
};

} // namespace llvm

#endif // LLVM_LIB_MC_MCPARSER_NASMPREPROCESSOR_H
