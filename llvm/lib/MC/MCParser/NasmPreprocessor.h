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

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/SMLoc.h"
#include "llvm/Support/SourceMgr.h"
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
  /// Source text read before the main file, like a %use package (standard
  /// macros of an output format).
  void addPrelude(StringRef Text) { Prelude += Text; }

  /// Preprocess the buffer \p MainBuffer. Each line of \p Out has an entry in
  /// \p LineMap giving the start of the source line it came from. Returns true
  /// if an error was reported.
  bool run(unsigned MainBuffer, std::string &Out, std::vector<SMLoc> &LineMap);

  /// Files read by %include, in the order they were first included.
  const std::vector<std::string> &getIncludedFiles() const {
    return IncludedFiles;
  }

  /// A multi-line macro call that a line came from.
  struct MacroFrame {
    std::string Name;
    SMLoc CallLoc; // The start of the line of the call.
    bool Hidden;   // Defined with .nolist, or by a package: not listed.
    bool operator==(const MacroFrame &O) const {
      return Name == O.Name && CallLoc == O.CallLoc && Hidden == O.Hidden;
    }
  };
  /// The macro calls, outermost first, that line \p Line (counted from 0)
  /// of the output of run() came from.
  ArrayRef<MacroFrame> getMacroFrames(unsigned Line) const {
    return Line < LineTrail.size() ? ArrayRef(Trails[LineTrail[Line]])
                                   : ArrayRef<MacroFrame>();
  }
  /// The diagnostic \p Msg at \p Loc, in a line that came from the macro
  /// calls \p Frames, as NASM gives it: at the line of the outermost call,
  /// then for each macro a note "... from macro `NAME' defined here" at the
  /// line of its body being expanded. A note itself gets no such notes.
  static void macroDiagnostics(const SourceMgr &SM, SMLoc Loc,
                               SourceMgr::DiagKind Kind, const Twine &Msg,
                               ArrayRef<MacroFrame> Frames,
                               SmallVectorImpl<SMDiagnostic> &Out);
  /// YASM reports a diagnostic in a macro at the line of its body, with a
  /// note at each call.
  void setYasm(bool Y) { Yasm = Y; }

private:
  std::string Prelude;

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
  /// A multi-line macro defined with %macro or %imacro.
  struct MLMacro {
    std::string Name;
    bool CaseInsensitive = false;
    bool Greedy = false;    // "+": the last parameter takes the rest.
    bool UsesLabel = false; // The body refers to %00.
    int MinParams = 0;
    int MaxParams = 0; // -1 for "*".
    std::vector<std::vector<Token>> Defaults;
    std::vector<Line> Body;
    bool NoList = false;  // ".nolist": left out of NASM's macro notes.
    bool Builtin = false; // Defined by a package or the standard macros.
  };
  struct Source {
    std::vector<Line> Lines;
    size_t Pos = 0;
    int64_t RepLeft = 0;  // Remaining iterations of a %rep block, 0 for files.
    size_t CondDepth = 0; // Conditional nesting depth at the %rep or call.
    bool IsRep = false;
    bool Builtin = false; // A package or the standard macros.
    std::string FileName;
    // Multi-line macro expansion state.
    std::shared_ptr<MLMacro> Macro;
    std::vector<std::vector<Token>> Params;
    size_t Rotate = 0;
    uint64_t Unique = 0;
    std::string Label;       // %00
    std::string InvokedName; // %?
    SMLoc CallLoc;
  };
  struct Context {
    std::string Name;
    uint64_t Id;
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
  size_t LineSource = 0; // Index in Sources of the last line read.
  std::vector<std::shared_ptr<MLMacro>> MLMacros;
  std::vector<Context> Contexts;
  std::vector<std::string> UsedPackages; // %use, lower-case names.
  uint64_t UniqueCounter = 0;
  // %stacksize, %arg and %local state.
  std::string StackBase = "ebp";
  int64_t StackSlot = 4, ArgStart = 8, ArgOffset = 8, LocalOffset = 0;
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
  bool Yasm = false;
  // The macro calls of each output line: an index into Trails, whose first
  // entry is empty.
  std::vector<std::vector<MacroFrame>> Trails{{}};
  std::vector<unsigned> LineTrail;
  std::vector<MacroFrame> currentFrames() const;
  void addLine(std::vector<SMLoc> &LineMap, SMLoc Loc);
  void report(SourceMgr::DiagKind Kind, const Twine &Msg);
  unsigned ExpansionDepth = 0;
  // The largest %rep count, as NASM's "--limit-rep" and "%pragma limit rep".
  uint64_t RepLimit = 1000000;
  // The tokens one line's single-line macro expansion may go through, as
  // NASM's "--limit-macro-tokens", and the count so far.
  uint64_t MacroTokenLimit = 10000000;
  uint64_t MacroTokens = 0;

  bool isActive() const { return Conds.empty() || Conds.back().Active; }
  void error(const Twine &Msg);
  void warning(const Twine &Msg);
  void note(const Twine &Msg);
  void macroNotes();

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

  bool collectBody(std::vector<Line> &Body, StringRef What);
  bool parseMacroSpec(StringRef Dir, std::vector<Token> Args, MLMacro &M,
                      bool ForDefinition);
  bool matchesName(const MLMacro &M, StringRef Name) const;
  bool isExpanding(const MLMacro &M) const;
  Source *currentMacro();
  bool substituteParams(std::vector<Token> &Toks, Source &S);
  bool invokeMacro(std::vector<Token> &Toks, std::string &Out,
                   std::vector<SMLoc> &LineMap);
  bool mangleContext(StringRef Name, std::string &Out);
  std::string localName(StringRef Name) const;
  bool stackDirective(StringRef Dir, const std::vector<Token> &Args);
  bool usePackage(const std::vector<Token> &Args);
  void rewriteMasmPtr(std::vector<Token> &Toks);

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
