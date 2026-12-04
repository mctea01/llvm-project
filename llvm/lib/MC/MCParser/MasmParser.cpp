//===- AsmParser.cpp - Parser for Assembly Files --------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This class implements the parser for assembly files.
//
//===----------------------------------------------------------------------===//

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/ADT/Twine.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/DebugInfo/CodeView/CodeView.h"
#include "llvm/DebugInfo/CodeView/TypeIndex.h"
#include "llvm/MC/MCAsmInfo.h"
#include "llvm/MC/MCCodeView.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCDirectives.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCInstPrinter.h"
#include "llvm/MC/MCInstrDesc.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCObjectFileInfo.h"
#include "llvm/MC/MCParser/AsmCond.h"
#include "llvm/MC/MCParser/AsmLexer.h"
#include "llvm/MC/MCParser/MCAsmParser.h"
#include "llvm/MC/MCParser/MCAsmParserExtension.h"
#include "llvm/MC/MCParser/MCParsedAsmOperand.h"
#include "llvm/MC/MCParser/MCTargetAsmParser.h"
#include "llvm/MC/MCSection.h"
#include "llvm/MC/MCSectionCOFF.h"
#include "llvm/MC/MCStreamer.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCSymbolCOFF.h"
#include "llvm/MC/MCTargetOptions.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/MD5.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/SMLoc.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/StringSaver.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <cassert>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <deque>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace llvm;

namespace {

/// Helper types for tracking macro definitions.
typedef std::vector<AsmToken> MCAsmMacroArgument;
typedef std::vector<MCAsmMacroArgument> MCAsmMacroArguments;

/// Helper class for storing information about an active macro instantiation.
struct MacroInstantiation {
  /// The location of the instantiation.
  SMLoc InstantiationLoc;

  /// The buffer where parsing should resume upon instantiation completion.
  unsigned ExitBuffer;

  /// The location where parsing should resume upon instantiation completion.
  SMLoc ExitLoc;

  /// The depth of TheCondStack at the start of the instantiation.
  size_t CondStackDepth;
};

struct ParseStatementInfo {
  /// The parsed operands from the last parsed statement.
  SmallVector<std::unique_ptr<MCParsedAsmOperand>, 8> ParsedOperands;

  /// The opcode from the last parsed instruction.
  unsigned Opcode = ~0U;

  /// Was there an error parsing the inline assembly?
  bool ParseError = false;

  /// The value associated with a macro exit.
  std::optional<std::string> ExitValue;

  SmallVectorImpl<AsmRewrite> *AsmRewrites = nullptr;

  ParseStatementInfo() = delete;
  ParseStatementInfo(SmallVectorImpl<AsmRewrite> *rewrites)
      : AsmRewrites(rewrites) {}
};

enum FieldType {
  FT_INTEGRAL, // Initializer: integer expression, stored as an MCExpr.
  FT_REAL,     // Initializer: real number, stored as an APInt.
  FT_STRUCT    // Initializer: struct initializer, stored recursively.
};

struct FieldInfo;
struct StructInfo {
  StringRef Name;
  bool IsUnion = false;
  bool Initializable = true;
  unsigned Alignment = 0;
  unsigned AlignmentSize = 0;
  unsigned NextOffset = 0;
  unsigned Size = 0;
  std::vector<FieldInfo> Fields;
  StringMap<size_t> FieldsByName;

  // "name LABEL type" inside the structure: a typed alias at an offset that
  // takes no storage and no initializer.
  struct LabelAlias {
    unsigned Offset = 0;
    std::string TypeName; // structure name, or "" for a scalar type
    unsigned Size = 0;
  };
  StringMap<LabelAlias> Labels;

  FieldInfo &addField(StringRef FieldName, FieldType FT,
                      unsigned FieldAlignmentSize);

  StructInfo() = default;
  StructInfo(StringRef StructName, bool Union, unsigned AlignmentValue);
};

// FIXME: This should probably use a class hierarchy, raw pointers between the
// objects, and dynamic type resolution instead of a union. On the other hand,
// ownership then becomes much more complicated; the obvious thing would be to
// use BumpPtrAllocator, but the lack of a destructor makes that messy.

struct StructInitializer;
struct IntFieldInfo {
  SmallVector<const MCExpr *, 1> Values;

  IntFieldInfo() = default;
  IntFieldInfo(const SmallVector<const MCExpr *, 1> &V) { Values = V; }
  IntFieldInfo(SmallVector<const MCExpr *, 1> &&V) { Values = std::move(V); }
};
struct RealFieldInfo {
  SmallVector<APInt, 1> AsIntValues;

  RealFieldInfo() = default;
  RealFieldInfo(const SmallVector<APInt, 1> &V) { AsIntValues = V; }
  RealFieldInfo(SmallVector<APInt, 1> &&V) { AsIntValues = std::move(V); }
};
struct StructFieldInfo {
  std::vector<StructInitializer> Initializers;
  StructInfo Structure;

  StructFieldInfo() = default;
  StructFieldInfo(std::vector<StructInitializer> V, StructInfo S);
};

class FieldInitializer {
public:
  FieldType FT;
  union {
    IntFieldInfo IntInfo;
    RealFieldInfo RealInfo;
    StructFieldInfo StructInfo;
  };

  ~FieldInitializer();
  FieldInitializer(FieldType FT);

  FieldInitializer(SmallVector<const MCExpr *, 1> &&Values);
  FieldInitializer(SmallVector<APInt, 1> &&AsIntValues);
  FieldInitializer(std::vector<StructInitializer> &&Initializers,
                   struct StructInfo Structure);

  FieldInitializer(const FieldInitializer &Initializer);
  FieldInitializer(FieldInitializer &&Initializer);

  FieldInitializer &operator=(const FieldInitializer &Initializer);
  FieldInitializer &operator=(FieldInitializer &&Initializer);
};

struct StructInitializer {
  std::vector<FieldInitializer> FieldInitializers;
};

struct FieldInfo {
  // Offset of the field within the containing STRUCT.
  unsigned Offset = 0;

  // Total size of the field (= LengthOf * Type).
  unsigned SizeOf = 0;

  // Number of elements in the field (1 if scalar, >1 if an array).
  unsigned LengthOf = 0;

  // Size of a single entry in this field, in bytes ("type" in MASM standards).
  unsigned Type = 0;

  // Declared type name of an integral field (e.g. "sdword"), if any.
  std::string TypeName;

  FieldInitializer Contents;

  FieldInfo(FieldType FT) : Contents(FT) {}
};

StructFieldInfo::StructFieldInfo(std::vector<StructInitializer> V,
                                 StructInfo S) {
  Initializers = std::move(V);
  Structure = std::move(S);
}

StructInfo::StructInfo(StringRef StructName, bool Union,
                       unsigned AlignmentValue)
    : Name(StructName), IsUnion(Union), Alignment(AlignmentValue) {}

FieldInfo &StructInfo::addField(StringRef FieldName, FieldType FT,
                                unsigned FieldAlignmentSize) {
  if (!FieldName.empty())
    FieldsByName[FieldName.lower()] = Fields.size();
  Fields.emplace_back(FT);
  FieldInfo &Field = Fields.back();
  Field.Offset =
      llvm::alignTo(NextOffset, std::min(Alignment, FieldAlignmentSize));
  if (!IsUnion) {
    NextOffset = std::max(NextOffset, Field.Offset);
  }
  AlignmentSize = std::max(AlignmentSize, FieldAlignmentSize);
  return Field;
}

FieldInitializer::~FieldInitializer() {
  switch (FT) {
  case FT_INTEGRAL:
    IntInfo.~IntFieldInfo();
    break;
  case FT_REAL:
    RealInfo.~RealFieldInfo();
    break;
  case FT_STRUCT:
    StructInfo.~StructFieldInfo();
    break;
  }
}

FieldInitializer::FieldInitializer(FieldType FT) : FT(FT) {
  switch (FT) {
  case FT_INTEGRAL:
    new (&IntInfo) IntFieldInfo();
    break;
  case FT_REAL:
    new (&RealInfo) RealFieldInfo();
    break;
  case FT_STRUCT:
    new (&StructInfo) StructFieldInfo();
    break;
  }
}

FieldInitializer::FieldInitializer(SmallVector<const MCExpr *, 1> &&Values)
    : FT(FT_INTEGRAL) {
  new (&IntInfo) IntFieldInfo(std::move(Values));
}

FieldInitializer::FieldInitializer(SmallVector<APInt, 1> &&AsIntValues)
    : FT(FT_REAL) {
  new (&RealInfo) RealFieldInfo(std::move(AsIntValues));
}

FieldInitializer::FieldInitializer(
    std::vector<StructInitializer> &&Initializers, struct StructInfo Structure)
    : FT(FT_STRUCT) {
  new (&StructInfo) StructFieldInfo(std::move(Initializers), Structure);
}

FieldInitializer::FieldInitializer(const FieldInitializer &Initializer)
    : FT(Initializer.FT) {
  switch (FT) {
  case FT_INTEGRAL:
    new (&IntInfo) IntFieldInfo(Initializer.IntInfo);
    break;
  case FT_REAL:
    new (&RealInfo) RealFieldInfo(Initializer.RealInfo);
    break;
  case FT_STRUCT:
    new (&StructInfo) StructFieldInfo(Initializer.StructInfo);
    break;
  }
}

FieldInitializer::FieldInitializer(FieldInitializer &&Initializer)
    : FT(Initializer.FT) {
  switch (FT) {
  case FT_INTEGRAL:
    new (&IntInfo) IntFieldInfo(Initializer.IntInfo);
    break;
  case FT_REAL:
    new (&RealInfo) RealFieldInfo(Initializer.RealInfo);
    break;
  case FT_STRUCT:
    new (&StructInfo) StructFieldInfo(Initializer.StructInfo);
    break;
  }
}

FieldInitializer &
FieldInitializer::operator=(const FieldInitializer &Initializer) {
  if (FT != Initializer.FT) {
    switch (FT) {
    case FT_INTEGRAL:
      IntInfo.~IntFieldInfo();
      break;
    case FT_REAL:
      RealInfo.~RealFieldInfo();
      break;
    case FT_STRUCT:
      StructInfo.~StructFieldInfo();
      break;
    }
  }
  FT = Initializer.FT;
  switch (FT) {
  case FT_INTEGRAL:
    IntInfo = Initializer.IntInfo;
    break;
  case FT_REAL:
    RealInfo = Initializer.RealInfo;
    break;
  case FT_STRUCT:
    StructInfo = Initializer.StructInfo;
    break;
  }
  return *this;
}

FieldInitializer &FieldInitializer::operator=(FieldInitializer &&Initializer) {
  if (FT != Initializer.FT) {
    switch (FT) {
    case FT_INTEGRAL:
      IntInfo.~IntFieldInfo();
      break;
    case FT_REAL:
      RealInfo.~RealFieldInfo();
      break;
    case FT_STRUCT:
      StructInfo.~StructFieldInfo();
      break;
    }
  }
  FT = Initializer.FT;
  switch (FT) {
  case FT_INTEGRAL:
    IntInfo = Initializer.IntInfo;
    break;
  case FT_REAL:
    RealInfo = Initializer.RealInfo;
    break;
  case FT_STRUCT:
    StructInfo = Initializer.StructInfo;
    break;
  }
  return *this;
}

/// The concrete assembly parser instance.
// Note that this is a full MCAsmParser, not an MCAsmParserExtension!
// It's a peer of AsmParser, not of COFFAsmParser, WasmAsmParser, etc.
class MasmParser : public MCAsmParser {
private:
  SourceMgr::DiagHandlerTy SavedDiagHandler;
  void *SavedDiagContext;
  std::unique_ptr<MCAsmParserExtension> PlatformParser;

  /// This is the current buffer index we're lexing from as managed by the
  /// SourceMgr object.
  unsigned CurBuffer;

  /// time of assembly
  struct tm TM;

  BitVector EndStatementAtEOFStack;

  AsmCond TheCondState;
  std::vector<AsmCond> TheCondStack;

  /// maps directive names to handler methods in parser
  /// extensions. Extensions register themselves in this map by calling
  /// addDirectiveHandler.
  StringMap<ExtensionDirectiveHandler> ExtensionDirectiveMap;

  /// maps assembly-time variable names to variables.
  struct Variable {
    enum RedefinableKind { NOT_REDEFINABLE, WARN_ON_REDEFINITION, REDEFINABLE };

    StringRef Name;
    RedefinableKind Redefinable = REDEFINABLE;
    bool IsText = false;
    std::string TextValue;
  };
  StringMap<Variable> Variables;

  /// Stack of active struct definitions.
  SmallVector<StructInfo, 1> StructInProgress;

  /// Maps struct tags to struct definitions.
  StringMap<StructInfo> Structs;

  /// Maps data location names to types.
  StringMap<AsmTypeInfo> KnownType;

  /// Stack of active macro instantiations.
  std::vector<MacroInstantiation*> ActiveMacros;

  /// List of bodies of anonymous macros.
  std::deque<MCAsmMacro> MacroLikeBodies;

  /// Keeps track of how many .macro's have been instantiated.
  unsigned NumOfMacroInstantiations;

  /// The values from the last parsed cpp hash file line comment if any.
  struct CppHashInfoTy {
    StringRef Filename;
    int64_t LineNumber;
    SMLoc Loc;
    unsigned Buf;
    CppHashInfoTy() : LineNumber(0), Buf(0) {}
  };
  CppHashInfoTy CppHashInfo;

  /// The filename from the first cpp hash file line comment, if any.
  StringRef FirstCppHashFilename;

  /// List of forward directional labels for diagnosis at the end.
  SmallVector<std::tuple<SMLoc, CppHashInfoTy, MCSymbol *>, 4> DirLabels;

  /// AssemblerDialect. ~OU means unset value and use value provided by MAI.
  /// Defaults to 1U, meaning Intel.
  unsigned AssemblerDialect = 1U;

  /// Are we parsing ms-style inline assembly?
  bool ParsingMSInlineAsm = false;

  // Current <...> expression depth.
  unsigned AngleBracketDepth = 0U;

  // Number of locals defined.
  uint16_t LocalCounter = 0;

public:
  MasmParser(SourceMgr &SM, MCContext &Ctx, MCStreamer &Out,
             const MCAsmInfo &MAI, struct tm TM, unsigned CB = 0);
  MasmParser(const MasmParser &) = delete;
  MasmParser &operator=(const MasmParser &) = delete;
  ~MasmParser() override;

  bool Run(bool NoInitialTextSection, bool NoFinalize = false) override;

  void addDirectiveHandler(StringRef Directive,
                           ExtensionDirectiveHandler Handler) override {
    ExtensionDirectiveMap[Directive] = std::move(Handler);
    DirectiveKindMap.try_emplace(Directive, DK_HANDLER_DIRECTIVE);
  }

  void addAliasForDirective(StringRef Directive, StringRef Alias) override {
    DirectiveKindMap[Directive] = DirectiveKindMap[Alias];
  }

  /// @name MCAsmParser Interface
  /// {

  unsigned getAssemblerDialect() override {
    if (AssemblerDialect == ~0U)
      return MAI.getAssemblerDialect();
    else
      return AssemblerDialect;
  }
  void setAssemblerDialect(unsigned i) override {
    AssemblerDialect = i;
  }

  void Note(SMLoc L, const Twine &Msg, SMRange Range = {}) override;
  bool Warning(SMLoc L, const Twine &Msg, SMRange Range = {}) override;
  bool printError(SMLoc L, const Twine &Msg, SMRange Range = {}) override;

  enum ExpandKind { ExpandMacros, DoNotExpandMacros };
  const AsmToken &Lex(ExpandKind ExpandNextToken);
  const AsmToken &Lex() override { return Lex(ExpandMacros); }

  void setParsingMSInlineAsm(bool V) override {
    ParsingMSInlineAsm = V;
    // When parsing MS inline asm, we must lex 0b1101 and 0ABCH as binary and
    // hex integer literals.
    Lexer.setLexMasmIntegers(V);
  }
  bool isParsingMSInlineAsm() override { return ParsingMSInlineAsm; }

  bool isParsingMasm() const override { return true; }

  bool defineMacro(StringRef Name, StringRef Value) override;
  bool addCommandLineOption(StringRef Option) override;

  bool lookUpField(StringRef Name, AsmFieldInfo &Info) const override;
  bool lookUpField(StringRef Base, StringRef Member,
                   AsmFieldInfo &Info) const override;

  bool lookUpType(StringRef Name, AsmTypeInfo &Info) const override;

  bool parseMSInlineAsm(std::string &AsmString, unsigned &NumOutputs,
                        unsigned &NumInputs,
                        SmallVectorImpl<std::pair<void *, bool>> &OpDecls,
                        SmallVectorImpl<std::string> &Constraints,
                        SmallVectorImpl<std::string> &Clobbers,
                        const MCInstrInfo *MII, MCInstPrinter *IP,
                        MCAsmParserSemaCallback &SI) override;

  bool parseExpression(const MCExpr *&Res);
  bool parseExpression(const MCExpr *&Res, SMLoc &EndLoc) override;
  bool parsePrimaryExpr(const MCExpr *&Res, SMLoc &EndLoc,
                        AsmTypeInfo *TypeInfo) override;
  bool parseParenExpression(const MCExpr *&Res, SMLoc &EndLoc) override;
  bool parseAbsoluteExpression(int64_t &Res) override;

  /// Parse a floating point expression using the float \p Semantics
  /// and set \p Res to the value.
  bool parseRealValue(const fltSemantics &Semantics, APInt &Res);

  /// Parse an identifier or string (as a quoted identifier)
  /// and set \p Res to the identifier contents.
  enum IdentifierPositionKind { StandardPosition, StartOfStatement };
  bool parseIdentifier(StringRef &Res, IdentifierPositionKind Position);
  bool parseIdentifier(StringRef &Res) override {
    return parseIdentifier(Res, StandardPosition);
  }
  void eatToEndOfStatement() override;

  bool checkForValidSection() override;

  /// }

private:
  bool expandMacros();
  const AsmToken peekTok(bool ShouldSkipSpace = true);

  bool parseStatement(ParseStatementInfo &Info,
                      MCAsmParserSemaCallback *SI);
  bool parseCurlyBlockScope(SmallVectorImpl<AsmRewrite>& AsmStrRewrites);
  bool parseCppHashLineFilenameComment(SMLoc L);

  bool expandMacro(raw_svector_ostream &OS, StringRef Body,
                   ArrayRef<MCAsmMacroParameter> Parameters,
                   ArrayRef<MCAsmMacroArgument> A,
                   const std::vector<std::string> &Locals, SMLoc L);

  /// Are we inside a macro instantiation?
  bool isInsideMacroInstantiation() {return !ActiveMacros.empty();}

  /// Handle entry to macro instantiation.
  ///
  /// \param M The macro.
  /// \param NameLoc Instantiation location.
  bool handleMacroEntry(
      const MCAsmMacro *M, SMLoc NameLoc,
      AsmToken::TokenKind ArgumentEndTok = AsmToken::EndOfStatement);

  /// Handle invocation of macro function.
  ///
  /// \param M The macro.
  /// \param NameLoc Invocation location.
  bool handleMacroInvocation(const MCAsmMacro *M, SMLoc NameLoc);

  /// Handle exit from macro instantiation.
  void handleMacroExit();

  /// Extract AsmTokens for a macro argument.
  bool
  parseMacroArgument(const MCAsmMacroParameter *MP, MCAsmMacroArgument &MA,
                     AsmToken::TokenKind EndTok = AsmToken::EndOfStatement);

  /// Parse all macro arguments for a given macro.
  bool
  parseMacroArguments(const MCAsmMacro *M, MCAsmMacroArguments &A,
                      AsmToken::TokenKind EndTok = AsmToken::EndOfStatement);

  void printMacroInstantiations();

  bool expandStatement(SMLoc Loc);

  void printMessage(SMLoc Loc, SourceMgr::DiagKind Kind, const Twine &Msg,
                    SMRange Range = {}) const {
    ArrayRef<SMRange> Ranges(Range);
    SrcMgr.PrintMessage(Loc, Kind, Msg, Ranges);
  }
  static void DiagHandler(const SMDiagnostic &Diag, void *Context);

  bool lookUpField(const StructInfo &Structure, StringRef Member,
                   AsmFieldInfo &Info) const;

  /// Enter the specified file. This returns true on failure.
  bool enterIncludeFile(const std::string &Filename);

  /// Point the lexer at the start of CurBuffer, skipping a UTF-8 BOM.
  void setBufferSkippingBOM();

  /// Reset the current lexer position to that given by \p Loc. The
  /// current token is not set; clients should ensure Lex() is called
  /// subsequently.
  ///
  /// \param InBuffer If not 0, should be the known buffer id that contains the
  /// location.
  void jumpToLoc(SMLoc Loc, unsigned InBuffer = 0,
                 bool EndStatementAtEOF = true);

  /// Parse up to a token of kind \p EndTok and return the contents from the
  /// current token up to (but not including) this token; the current token on
  /// exit will be either this kind or EOF. Reads through instantiated macro
  /// functions and text macros.
  SmallVector<StringRef, 1> parseStringRefsTo(AsmToken::TokenKind EndTok);
  std::string parseStringTo(AsmToken::TokenKind EndTok);

  /// Parse up to the end of statement and return the contents from the current
  /// token until the end of the statement; the current token on exit will be
  /// either the EndOfStatement or EOF.
  StringRef parseStringToEndOfStatement() override;

  /// Collect the rest of the statement as text, following text macro
  /// expansions into their buffers (which parseStringToEndOfStatement stops
  /// at). Tokens are joined with single spaces where the source had any.
  std::string parseExpandedText();

  /// Evaluate Text as a constant if it only uses integer literals, numeric
  /// EQU constants and arithmetic operators. Never creates symbols or
  /// reports errors; returns false when Text is not such a constant.
  bool tryEvaluateConstant(StringRef Text, int64_t &Value);

  bool parseTextItem(std::string &Data);

  unsigned getBinOpPrecedence(AsmToken::TokenKind K,
                              MCBinaryExpr::Opcode &Kind);

  bool parseBinOpRHS(unsigned Precedence, const MCExpr *&Res, SMLoc &EndLoc);
  bool parseParenExpr(const MCExpr *&Res, SMLoc &EndLoc);
  bool parseBracketExpr(const MCExpr *&Res, SMLoc &EndLoc);

  // Generic (target and platform independent) directive parsing.
  enum DirectiveKind {
    DK_NO_DIRECTIVE, // Placeholder
    DK_HANDLER_DIRECTIVE,
    DK_ASSIGN,
    DK_EQU,
    DK_TEXTEQU,
    DK_CATSTR,
    DK_SUBSTR,
    DK_INSTR,
    DK_SIZESTR,
    DK_HLL_IF,
    DK_HLL_ELSEIF,
    DK_HLL_ELSE,
    DK_HLL_ENDIF,
    DK_HLL_WHILE,
    DK_HLL_ENDW,
    DK_HLL_REPEAT,
    DK_HLL_UNTIL,
    DK_HLL_UNTILCXZ,
    DK_HLL_BREAK,
    DK_HLL_CONTINUE,
    DK_ASSUME,
    DK_ASCII,
    DK_ASCIZ,
    DK_STRING,
    DK_BYTE,
    DK_SBYTE,
    DK_WORD,
    DK_SWORD,
    DK_DWORD,
    DK_SDWORD,
    DK_FWORD,
    DK_QWORD,
    DK_SQWORD,
    DK_DB,
    DK_DD,
    DK_DF,
    DK_DQ,
    DK_DW,
    DK_REAL4,
    DK_REAL8,
    DK_REAL10,
    DK_ALIGN,
    DK_EVEN,
    DK_ORG,
    DK_ENDR,
    DK_EXTERN,
    DK_PUBLIC,
    DK_COMM,
    DK_COMMENT,
    DK_INCLUDE,
    DK_REPEAT,
    DK_WHILE,
    DK_FOR,
    DK_FORC,
    DK_IF,
    DK_IFE,
    DK_IFB,
    DK_IFNB,
    DK_IFDEF,
    DK_IFNDEF,
    DK_IFDIF,
    DK_IFDIFI,
    DK_IFIDN,
    DK_IFIDNI,
    DK_ELSEIF,
    DK_ELSEIFE,
    DK_ELSEIFB,
    DK_ELSEIFNB,
    DK_ELSEIFDEF,
    DK_ELSEIFNDEF,
    DK_ELSEIFDIF,
    DK_ELSEIFDIFI,
    DK_ELSEIFIDN,
    DK_ELSEIFIDNI,
    DK_ELSE,
    DK_ENDIF,

    DK_MACRO,
    DK_EXITM,
    DK_ENDM,
    DK_PURGE,
    DK_ERR,
    DK_ERRB,
    DK_ERRNB,
    DK_ERRDEF,
    DK_ERRNDEF,
    DK_ERRDIF,
    DK_ERRDIFI,
    DK_ERRIDN,
    DK_ERRIDNI,
    DK_ERRE,
    DK_ERRNZ,
    DK_ECHO,
    DK_STRUCT,
    DK_UNION,
    DK_ENDS,
    DK_END,
    DK_PUSHFRAME,
    DK_PUSHREG,
    DK_PUSH2REGS,
    DK_SAVEREG,
    DK_SAVEXMM128,
    DK_SETFRAME,
    DK_RADIX,
    DK_TBYTE,
    DK_MMWORD,
    DK_OWORD,
    DK_YMMWORD,
    DK_ZMMWORD,
    DK_TYPEDEF,
    DK_RECORD,
    DK_LABEL,
    DK_EXTERNDEF,
    DK_MASM_COMM,
    DK_PROTO,
    DK_PROC,
    DK_ENDP,
    DK_LOCAL,
    DK_INVOKE,
    DK_OPTION,
    DK_MODEL,
    DK_GOTO,
    DK_PUSHCONTEXT,
    DK_POPCONTEXT,
    DK_IF1,
    DK_IF2,
    DK_ELSEIF1,
    DK_ELSEIF2,
    DK_ERR1,
    DK_ERR2,
    DK_SAFESEH,
    DK_INCLUDELIB,
    DK_CONST,
    DK_FARDATA,
    DK_FARDATA_UN,
    DK_STACK,
    DK_STARTUP,
    DK_EXIT,
    DK_GROUP,
  };

  /// Maps directive name --> DirectiveKind enum, for directives parsed by this
  /// class.
  StringMap<DirectiveKind> DirectiveKindMap;

  bool isMacroLikeDirective();

  // Generic (target and platform independent) directive parsing.
  enum BuiltinSymbol {
    BI_NO_SYMBOL, // Placeholder
    BI_DATE,
    BI_TIME,
    BI_VERSION,
    BI_FILECUR,
    BI_FILENAME,
    BI_LINE,
    BI_CURSEG,
    BI_CPU,
    BI_INTERFACE,
    BI_CODE,
    BI_DATA,
    BI_FARDATA,
    BI_WORDSIZE,
    BI_CODESIZE,
    BI_DATASIZE,
    BI_MODEL,
    BI_STACK,
    BI_UNWINDVERSION,
  };

  /// Maps builtin name --> BuiltinSymbol enum, for builtins handled by this
  /// class.
  StringMap<BuiltinSymbol> BuiltinSymbolMap;

  const MCExpr *evaluateBuiltinValue(BuiltinSymbol Symbol, SMLoc StartLoc);

  std::optional<std::string> evaluateBuiltinTextMacro(BuiltinSymbol Symbol,
                                                      SMLoc StartLoc);

  // Generic (target and platform independent) directive parsing.
  enum BuiltinFunction {
    BI_NO_FUNCTION, // Placeholder
    BI_CATSTR,
    BI_SUBSTR,
    BI_INSTR,
    BI_SIZESTR,
  };

  /// Maps builtin name --> BuiltinFunction enum, for builtins handled by this
  /// class.
  StringMap<BuiltinFunction> BuiltinFunctionMap;

  bool evaluateBuiltinMacroFunction(BuiltinFunction Function, StringRef Name,
                                    std::string &Res);

  // Consume a ',' between text items without expanding the next token.
  bool parseTextListComma() {
    if (getTok().isNot(AsmToken::Comma))
      return false;
    Lex(DoNotExpandMacros);
    return true;
  }
  // SUBSTR, INSTR and SIZESTR arguments (directive or @function form).
  bool parseStringFunctionArgs(BuiltinFunction Function, StringRef Name,
                               std::string &Res);
  // "name catstr|substr|instr|sizestr ..."
  bool parseDirectiveStringFunction(StringRef IDVal, StringRef Name,
                                    DirectiveKind DirKind, SMLoc NameLoc);

  // High level language directives (.if, .while, .repeat, ...), expanded to
  // compares, conditional jumps and generated @C labels.
  struct HLLBlock {
    DirectiveKind Kind;
    SMLoc Loc;
    std::string Next;     // .if: label of the next .elseif/.else/.endif test
    std::string Exit;     // label after the block (.break target)
    std::string Continue; // loops: label of the condition test
    std::string Top;      // loops: label of the first body statement
    std::string Cond;     // .while: lowered condition test, emitted at .endw
    unsigned Radix = 10;  // .while: radix in effect at the directive
  };
  SmallVector<HLLBlock, 4> HLLStack;
  unsigned HLLLabelCounter = 0;
  std::string newHLLLabel();
  bool emitHLLCondJump(StringRef Cond, bool JumpIfTrue, StringRef Target,
                       SMLoc Loc, raw_ostream &OS);
  bool emitHLLText(SMLoc DirectiveLoc, StringRef Text);
  bool parseDirectiveHLL(DirectiveKind DirKind, StringRef IDVal,
                         SMLoc DirectiveLoc);

  // Language types (calling and naming conventions).
  enum MasmLanguage {
    LANG_NONE,
    LANG_C,
    LANG_SYSCALL,
    LANG_STDCALL,
    LANG_PASCAL,
    LANG_FORTRAN,
    LANG_BASIC,
    LANG_FASTCALL,
    LANG_VECTORCALL,
  };
  MasmLanguage DefaultLanguage = LANG_NONE;
  static std::optional<MasmLanguage> parseLanguageName(StringRef Name);
  bool parseOptionalLanguage(MasmLanguage &Lang, bool BeforeColon = false);
  std::string decorateName(StringRef Name, MasmLanguage Lang, bool IsProc,
                           unsigned ParamBytes) const;
  bool is64Bit() const;
  unsigned pointerSize() const { return is64Bit() ? 8 : 4; }

  // Stable storage for names referenced by AsmTypeInfo.
  BumpPtrAllocator NameAllocator;
  StringSaver NameSaver{NameAllocator};

  // A resolved MASM type: builtin scalar, STRUCT/UNION, RECORD, pointer or
  // prototype (through TYPEDEF).
  struct MasmType {
    std::string Name;  // canonical base name (e.g. "sdword", struct name)
    unsigned Size = 0; // size in bytes
    bool Signed = false;
    bool Real = false;
    bool IsPtr = false;
    bool IsStruct = false;
    bool IsRecord = false;
    std::string Record; // RECORD name (lowercase) when IsRecord
    std::string Proto; // prototype name for PROTO typedefs
  };
  StringMap<MasmType> Typedefs;
  bool resolveType(StringRef Name, MasmType &Type) const;
  bool parseTypeSpec(MasmType &Type, StringRef &Spelled);

  // RECORD definitions.
  struct RecordField {
    std::string Name;
    unsigned Shift = 0;
    unsigned Width = 0;
    int64_t Default = 0;
  };
  struct RecordInfo {
    std::string Name;
    unsigned Width = 0;
    unsigned Size = 0;
    std::vector<RecordField> Fields;
  };
  StringMap<RecordInfo> Records;
  StringMap<std::pair<std::string, unsigned>> RecordFieldOwner;
  bool parseDirectiveRecord(StringRef Name, SMLoc NameLoc);
  bool parseRecordInitializer(const RecordInfo &Record, int64_t &Value);
  bool parseRecordInstList(const RecordInfo &Record,
                           SmallVectorImpl<const MCExpr *> &Values,
                           AsmToken::TokenKind EndToken);
  bool parseDirectiveRecordValue(const RecordInfo &Record, StringRef Name,
                                 SMLoc NameLoc);
  bool lookUpRecordMaskWidth(StringRef Name, bool Mask, int64_t &Res) const;
  void defineConstant(StringRef Name, int64_t Value);

  bool parseDirectiveTypedef(StringRef Name, SMLoc NameLoc);
  bool parseDirectiveTypedValue(const MasmType &Type, StringRef TypeName,
                                StringRef Name, SMLoc NameLoc);
  bool parseDirectiveLabel(StringRef Name, SMLoc NameLoc);
  bool parseDirectiveExternDef(bool IsExternDef);
  bool parseDirectiveMasmComm();
  bool parseDirectivePublic();
  bool parseDirectiveOption(SMLoc Loc);
  bool parseDirectiveModel(SMLoc Loc);
  bool parseDirectiveGoto(SMLoc Loc);
  bool parseDirectiveContext(bool Push, SMLoc Loc);
  bool parseDirectiveIfPass(SMLoc Loc, DirectiveKind DirKind);
  bool parseDirectiveSafeSEH(SMLoc Loc);
  bool parseDirectiveIncludelib(SMLoc Loc);
  bool parseDirectiveSimplifiedSegment(DirectiveKind DirKind, SMLoc Loc);
  bool parseDirectiveExit(SMLoc Loc);
  void emitLinkerDirective(StringRef Text);
  std::string PendingLinkerDirectives;

  // MASM operators in directive expressions (SIZEOF, HIGH, OPATTR, ...).
  bool parseMasmOperator(StringRef Op, SMLoc OpLoc, const MCExpr *&Res,
                         SMLoc &EndLoc, bool &Handled);
  bool parseTypeOperand(AsmTypeInfo &Info, bool &IsRegister, unsigned &RegSize);
  int64_t evaluateOpAttr(StringRef Operand);

  // OPTION state.
  enum CaseMapKind { CASEMAP_NONE, CASEMAP_NOTPUBLIC, CASEMAP_ALL };
  CaseMapKind CaseMap = CASEMAP_NONE;
  StringMap<std::string> CaseMapSpellings; // lower-case name -> spelling
  void setCaseMap(CaseMapKind K);
  unsigned OptionFieldAlign = 1;
  unsigned OptionProcAlign = 0;
  bool AllPublic = false;
  std::vector<std::string> CommandLineOptions;

  // /Zd (line numbers) and /Zi (line numbers and symbols) in CodeView.
  unsigned CVLevel = 0;
  struct CVFunction {
    unsigned Id;
    MCSymbol *Begin;
    MCSymbol *End = nullptr;
    MCSection *Section;
    std::string ProcName; // empty for code outside procedures
  };
  std::vector<CVFunction> CVFunctions;
  int CVImplicit = -1; // open function for code outside procedures
  MCSymbol *CVLastEnd = nullptr;
  DenseMap<unsigned, unsigned> CVFileOfBuffer;
  void cvBeforeInstruction(SMLoc Loc);
  void cvAfterInstruction();
  void cvCloseImplicit();
  void cvEndProc(int Func);
  void cvFinish();
  bool OptionScoped = true;
  bool OptionProcPrivate = false;
  bool OptionProcExport = false;
  std::string OptionPrologue; // "" = default, "none", or a macro name
  std::string OptionEpilogue;
  struct SavedContext {
    unsigned Radix;
    bool Scoped;
    MasmLanguage Language;
    bool Assumes;
  };
  SmallVector<SavedContext, 2> ContextStack;

  // Symbols declared with EXTERN/EXTERNDEF, resolved at the end of assembly.
  struct DeferredExtern {
    MCSymbol *Sym;
    bool IsExternDef;
  };
  std::vector<DeferredExtern> DeferredExterns;
  // PUBLIC names that may need decorated aliases (32-bit, language set).
  struct PublicRequest {
    std::string Name;
    MasmLanguage Lang;
  };
  std::vector<PublicRequest> PublicRequests;
  StringMap<std::string> DecoratedNames; // source name -> decorated name
  void finalizeMasmSymbols();

  // Procedures, prototypes and INVOKE.
  struct ProcParam {
    std::string Name;
    MasmType Type;
    bool Vararg = false;
  };
  struct ProtoInfo {
    std::string Name;
    MasmLanguage Lang = LANG_NONE;
    std::vector<ProcParam> Params;
    bool Vararg = false;
    bool Far = false;
  };
  StringMap<ProtoInfo> Protos;
  struct ProcSymbol {
    std::string Replacement; // e.g. "dword ptr [ebp+8]"
    unsigned Size = 0;
    unsigned Length = 1;
    unsigned ElementSize = 0;
    int Offset = 0; // frame offset
  };
  struct ProcInfo {
    std::string Name;
    SMLoc Loc;
    unsigned Id = 0;
    MasmLanguage Lang = LANG_NONE;
    bool Framed = false;
    std::vector<std::string> Uses;
    std::vector<ProcParam> Params;
    StringMap<ProcSymbol> Symbols;
    unsigned ParamBytes = 0;
    unsigned StackParamBytes = 0; // bytes the callee pops (32-bit)
    unsigned LocalBytes = 0;
    bool Vararg = false;
    bool Far = false;
    // FASTCALL / VECTORCALL parameters passed in registers, spilled to
    // hidden locals by the prologue: (register, parameter name).
    std::vector<std::pair<std::string, std::string>> RegParams;
    bool PrologueDone = false;
    int CVFunc = -1;
    bool HasFrame = false;
    std::string PrologueArg;
    StringMap<MCSymbol *> Labels;
    StringMap<bool> ForwardLabels;
  };
  std::vector<ProcInfo> ProcStack;
  unsigned ProcCounter = 0;
  unsigned RawRetCount = 0;
  DenseMap<MCSymbol *, unsigned> ScopedLabelOwner;

  bool parseDirectiveProc(StringRef Name, SMLoc NameLoc, StringRef Directive);
  bool parseDirectiveEndp(StringRef Name, SMLoc NameLoc, StringRef Directive,
                          SMLoc DirectiveLoc);
  bool parseDirectiveLocal(SMLoc Loc);
  bool parseDirectiveProto(StringRef Name, SMLoc NameLoc);
  bool parseDirectiveInvoke(SMLoc Loc);
  bool parseProcParams(std::vector<ProcParam> &Params, bool &Vararg,
                       bool NamesRequired);
  bool emitPrologue(ProcInfo &P, SMLoc Loc, SMLoc ExitLoc);
  std::string epilogueText(const ProcInfo &P) const;
  bool procNeedsFrame(const ProcInfo &P) const;
  unsigned pushWidth(StringRef Reg) const;
  unsigned usesBytes(const ProcInfo &P) const;
  bool maybeEmitPrologue(SMLoc Loc);
  bool maybeRewriteProcSymbols();
  bool rewriteProcSymbols(StringRef Line, std::string &Out) const;
  bool handleProcRet(StringRef IDVal, SMLoc IDLoc);
  MCSymbol *lookUpScopedSymbol(StringRef Name);
  MCSymbol *defineScopedLabel(StringRef Name, SMLoc Loc);
  const ProcSymbol *lookUpProcSymbol(StringRef Name) const;
  bool ParsingTypedefProto = false;
  DenseSet<unsigned> RewrittenBuffers;

  // ".ascii", ".asciz", ".string"
  bool parseDirectiveAscii(StringRef IDVal, bool ZeroTerminated);

  // "byte", "word", ...
  bool emitIntValue(const MCExpr *Value, unsigned Size);
  bool parseScalarInitializer(unsigned Size,
                              SmallVectorImpl<const MCExpr *> &Values,
                              unsigned StringPadLength = 0);
  bool parseScalarInstList(
      unsigned Size, SmallVectorImpl<const MCExpr *> &Values,
      const AsmToken::TokenKind EndToken = AsmToken::EndOfStatement);
  bool emitIntegralValues(unsigned Size, unsigned *Count = nullptr);
  bool addIntegralField(StringRef Name, unsigned Size, StringRef TypeName = "");
  bool parseDirectiveValue(StringRef IDVal, unsigned Size);
  bool parseDirectiveNamedValue(StringRef TypeName, unsigned Size,
                                StringRef Name, SMLoc NameLoc);

  // "real4", "real8", "real10"
  bool emitRealValues(const fltSemantics &Semantics, unsigned *Count = nullptr);
  bool addRealField(StringRef Name, const fltSemantics &Semantics, size_t Size);
  bool parseDirectiveRealValue(StringRef IDVal, const fltSemantics &Semantics,
                               size_t Size);
  bool parseRealInstList(
      const fltSemantics &Semantics, SmallVectorImpl<APInt> &Values,
      const AsmToken::TokenKind EndToken = AsmToken::EndOfStatement);
  bool parseDirectiveNamedRealValue(StringRef TypeName,
                                    const fltSemantics &Semantics,
                                    unsigned Size, StringRef Name,
                                    SMLoc NameLoc);

  bool parseOptionalAngleBracketOpen();
  bool parseAngleBracketClose(const Twine &Msg = "expected '>'");

  bool parseFieldInitializer(const FieldInfo &Field,
                             FieldInitializer &Initializer);
  bool parseFieldInitializer(const FieldInfo &Field,
                             const IntFieldInfo &Contents,
                             FieldInitializer &Initializer);
  bool parseFieldInitializer(const FieldInfo &Field,
                             const RealFieldInfo &Contents,
                             FieldInitializer &Initializer);
  bool parseFieldInitializer(const FieldInfo &Field,
                             const StructFieldInfo &Contents,
                             FieldInitializer &Initializer);

  bool parseStructInitializer(const StructInfo &Structure,
                              StructInitializer &Initializer);
  bool parseStructInstList(
      const StructInfo &Structure, std::vector<StructInitializer> &Initializers,
      const AsmToken::TokenKind EndToken = AsmToken::EndOfStatement);

  bool emitFieldValue(const FieldInfo &Field);
  bool emitFieldValue(const FieldInfo &Field, const IntFieldInfo &Contents);
  bool emitFieldValue(const FieldInfo &Field, const RealFieldInfo &Contents);
  bool emitFieldValue(const FieldInfo &Field, const StructFieldInfo &Contents);

  bool emitFieldInitializer(const FieldInfo &Field,
                            const FieldInitializer &Initializer);
  bool emitFieldInitializer(const FieldInfo &Field,
                            const IntFieldInfo &Contents,
                            const IntFieldInfo &Initializer);
  bool emitFieldInitializer(const FieldInfo &Field,
                            const RealFieldInfo &Contents,
                            const RealFieldInfo &Initializer);
  bool emitFieldInitializer(const FieldInfo &Field,
                            const StructFieldInfo &Contents,
                            const StructFieldInfo &Initializer);

  bool emitStructInitializer(const StructInfo &Structure,
                             const StructInitializer &Initializer);

  // User-defined types (structs, unions):
  bool emitStructValues(const StructInfo &Structure, unsigned *Count = nullptr);
  bool addStructField(StringRef Name, const StructInfo &Structure);
  bool parseDirectiveStructValue(const StructInfo &Structure,
                                 StringRef Directive, SMLoc DirLoc);
  bool parseDirectiveNamedStructValue(const StructInfo &Structure,
                                      StringRef Directive, SMLoc DirLoc,
                                      StringRef Name);

  // "=", "equ", "textequ"
  bool parseDirectiveEquate(StringRef IDVal, StringRef Name,
                            DirectiveKind DirKind, SMLoc NameLoc);

  bool parseDirectiveOrg(); // "org"

  bool emitAlignTo(int64_t Alignment);
  bool parseDirectiveAlign();  // "align"
  bool parseDirectiveEven();   // "even"

  // macro directives
  bool parseDirectivePurgeMacro(SMLoc DirectiveLoc);
  bool parseDirectiveExitMacro(SMLoc DirectiveLoc, StringRef Directive,
                               std::string &Value);
  bool parseDirectiveEndMacro(StringRef Directive);
  bool parseDirectiveMacro(StringRef Name, SMLoc NameLoc);

  bool parseDirectiveStruct(StringRef Directive, DirectiveKind DirKind,
                            StringRef Name, SMLoc NameLoc);
  bool parseDirectiveNestedStruct(StringRef Directive, DirectiveKind DirKind);
  bool parseDirectiveEnds(StringRef Name, SMLoc NameLoc);
  bool parseDirectiveNestedEnds();

  /// Parse a directive like ".globl" which accepts a single symbol (which
  /// should be a label or an external).
  bool parseDirectiveSymbolAttribute(MCSymbolAttr Attr);

  bool parseDirectiveComm(bool IsLocal); // ".comm" and ".lcomm"

  bool parseDirectiveComment(SMLoc DirectiveLoc); // "comment"

  bool parseDirectiveInclude(); // "include"

  // "if" or "ife"
  bool parseDirectiveIf(SMLoc DirectiveLoc, DirectiveKind DirKind);
  // "ifb" or "ifnb", depending on ExpectBlank.
  bool parseDirectiveIfb(SMLoc DirectiveLoc, bool ExpectBlank);
  // "ifidn", "ifdif", "ifidni", or "ifdifi", depending on ExpectEqual and
  // CaseInsensitive.
  bool parseDirectiveIfidn(SMLoc DirectiveLoc, bool ExpectEqual,
                           bool CaseInsensitive);
  // "ifdef" or "ifndef", depending on expect_defined
  bool parseDirectiveIfdef(SMLoc DirectiveLoc, bool expect_defined);
  // "elseif" or "elseife"
  bool parseDirectiveElseIf(SMLoc DirectiveLoc, DirectiveKind DirKind);
  // "elseifb" or "elseifnb", depending on ExpectBlank.
  bool parseDirectiveElseIfb(SMLoc DirectiveLoc, bool ExpectBlank);
  // ".elseifdef" or ".elseifndef", depending on expect_defined
  bool parseDirectiveElseIfdef(SMLoc DirectiveLoc, bool expect_defined);
  // "elseifidn", "elseifdif", "elseifidni", or "elseifdifi", depending on
  // ExpectEqual and CaseInsensitive.
  bool parseDirectiveElseIfidn(SMLoc DirectiveLoc, bool ExpectEqual,
                               bool CaseInsensitive);
  bool parseDirectiveElse(SMLoc DirectiveLoc);   // "else"
  bool parseDirectiveEndIf(SMLoc DirectiveLoc);  // "endif"
  bool parseEscapedString(std::string &Data) override;
  bool parseAngleBracketString(std::string &Data) override;

  // Macro-like directives
  MCAsmMacro *parseMacroLikeBody(SMLoc DirectiveLoc);
  void instantiateMacroLikeBody(MCAsmMacro *M, SMLoc DirectiveLoc,
                                raw_svector_ostream &OS);
  void instantiateMacroLikeBody(MCAsmMacro *M, SMLoc DirectiveLoc,
                                SMLoc ExitLoc, raw_svector_ostream &OS);
  bool parseDirectiveRepeat(SMLoc DirectiveLoc, StringRef Directive);
  bool parseDirectiveFor(SMLoc DirectiveLoc, StringRef Directive);
  bool parseDirectiveForc(SMLoc DirectiveLoc, StringRef Directive);
  bool parseDirectiveWhile(SMLoc DirectiveLoc);

  // "_emit" or "__emit"
  bool parseDirectiveMSEmit(SMLoc DirectiveLoc, ParseStatementInfo &Info,
                            size_t Len);

  // "align"
  bool parseDirectiveMSAlign(SMLoc DirectiveLoc, ParseStatementInfo &Info);

  // "end"
  bool parseDirectiveEnd(SMLoc DirectiveLoc);

  // ".err"
  bool parseDirectiveError(SMLoc DirectiveLoc);
  // ".errb" or ".errnb", depending on ExpectBlank.
  bool parseDirectiveErrorIfb(SMLoc DirectiveLoc, bool ExpectBlank);
  // ".errdef" or ".errndef", depending on ExpectBlank.
  bool parseDirectiveErrorIfdef(SMLoc DirectiveLoc, bool ExpectDefined);
  // ".erridn", ".errdif", ".erridni", or ".errdifi", depending on ExpectEqual
  // and CaseInsensitive.
  bool parseDirectiveErrorIfidn(SMLoc DirectiveLoc, bool ExpectEqual,
                                bool CaseInsensitive);
  // ".erre" or ".errnz", depending on ExpectZero.
  bool parseDirectiveErrorIfe(SMLoc DirectiveLoc, bool ExpectZero);

  // ".radix"
  bool parseDirectiveRadix(SMLoc DirectiveLoc);

  // "echo"
  bool parseDirectiveEcho(SMLoc DirectiveLoc);

  void initializeDirectiveKindMap();
  void initializeBuiltinSymbolMaps();
};

} // end anonymous namespace

namespace llvm {

extern cl::opt<unsigned> AsmMacroMaxNestingDepth;

} // end namespace llvm

enum { DEFAULT_ADDRSPACE = 0 };

MasmParser::MasmParser(SourceMgr &SM, MCContext &Ctx, MCStreamer &Out,
                       const MCAsmInfo &MAI, struct tm TM, unsigned CB)
    : MCAsmParser(Ctx, Out, SM, MAI), CurBuffer(CB ? CB : SM.getMainFileID()),
      TM(TM) {
  HadError = false;
  // Save the old handler.
  SavedDiagHandler = SrcMgr.getDiagHandler();
  SavedDiagContext = SrcMgr.getDiagContext();
  // Set our own handler which calls the saved handler.
  SrcMgr.setDiagHandler(DiagHandler, this);
  setBufferSkippingBOM();
  EndStatementAtEOFStack.push_back(true);

  // Initialize the platform / file format parser.
  switch (Ctx.getObjectFileType()) {
  case MCContext::IsCOFF:
    PlatformParser.reset(createCOFFMasmParser());
    break;
  default:
    report_fatal_error("llvm-ml currently supports only COFF output.");
    break;
  }

  initializeDirectiveKindMap();
  PlatformParser->Initialize(*this);
  initializeBuiltinSymbolMaps();

  NumOfMacroInstantiations = 0;
}

MasmParser::~MasmParser() {
  assert((HadError || ActiveMacros.empty()) &&
         "Unexpected active macro instantiation!");
  // The name mapper refers to this parser.
  if (CaseMap != CASEMAP_NONE)
    getContext().setSymbolNameMapper(nullptr);

  // Restore the saved diagnostics handler and context for use during
  // finalization.
  SrcMgr.setDiagHandler(SavedDiagHandler, SavedDiagContext);
}

void MasmParser::setCaseMap(CaseMapKind K) {
  CaseMap = K;
  if (K == CASEMAP_NONE) {
    getContext().setSymbolNameMapper(nullptr);
    return;
  }
  getContext().setSymbolNameMapper([this](StringRef Name) -> std::string {
    // Internal and predefined names keep their spelling.
    if (Name.empty() || Name[0] == '.' || Name[0] == '@' || Name[0] == '$' ||
        Name.starts_with(MAI.getInternalSymbolPrefix()))
      return Name.str();
    if (CaseMap == CASEMAP_ALL)
      return Name.upper();
    // NOTPUBLIC: names are case-insensitive; the first spelling is kept,
    // which is how public and external names are declared.
    return CaseMapSpellings.try_emplace(Name.lower(), Name.str()).first->second;
  });
}

bool MasmParser::addCommandLineOption(StringRef Option) {
  if (Option.equals_insensitive("allpublic")) {
    AllPublic = true;
    return false;
  }
  if (Option.equals_insensitive("codeview-lines") ||
      Option.equals_insensitive("codeview")) {
    CVLevel = std::max(CVLevel,
                       Option.equals_insensitive("codeview-lines") ? 1u : 2u);
    return false;
  }
  CommandLineOptions.push_back(Option.str());
  return false;
}

void MasmParser::printMacroInstantiations() {
  // Print the active macro instantiation stack.
  for (std::vector<MacroInstantiation *>::const_reverse_iterator
           it = ActiveMacros.rbegin(),
           ie = ActiveMacros.rend();
       it != ie; ++it)
    printMessage((*it)->InstantiationLoc, SourceMgr::DK_Note,
                 "while in macro instantiation");
}

void MasmParser::Note(SMLoc L, const Twine &Msg, SMRange Range) {
  printPendingErrors();
  printMessage(L, SourceMgr::DK_Note, Msg, Range);
  printMacroInstantiations();
}

bool MasmParser::Warning(SMLoc L, const Twine &Msg, SMRange Range) {
  if (getTargetParser().getTargetOptions().MCNoWarn)
    return false;
  if (getTargetParser().getTargetOptions().MCFatalWarnings)
    return Error(L, Msg, Range);
  printMessage(L, SourceMgr::DK_Warning, Msg, Range);
  printMacroInstantiations();
  return false;
}

bool MasmParser::printError(SMLoc L, const Twine &Msg, SMRange Range) {
  HadError = true;
  printMessage(L, SourceMgr::DK_Error, Msg, Range);
  printMacroInstantiations();
  return true;
}

void MasmParser::setBufferSkippingBOM() {
  StringRef Buf = SrcMgr.getMemoryBuffer(CurBuffer)->getBuffer();
  Lexer.setBuffer(Buf,
                  Buf.starts_with("\xEF\xBB\xBF") ? Buf.data() + 3 : nullptr);
}

bool MasmParser::enterIncludeFile(const std::string &RawFilename) {
  // Normalize the spelling: surrounding quotes, whitespace and either
  // slash style are accepted.
  StringRef Spelled = StringRef(RawFilename).trim();
  if (Spelled.size() >= 2 &&
      ((Spelled.front() == '"' && Spelled.back() == '"') ||
       (Spelled.front() == '\'' && Spelled.back() == '\'')))
    Spelled = Spelled.drop_front().drop_back().trim();
  std::string Filename = Spelled.str();
  if (sys::path::is_style_posix(sys::path::Style::native))
    llvm::replace(Filename, '\\', '/');

  // Search the current directory, /I and INCLUDE first; then fall back to
  // the directory of the including file and of the main source file.
  std::string IncludedFile;
  unsigned NewBuf =
      SrcMgr.AddIncludeFile(Filename, Lexer.getLoc(), IncludedFile);
  if (!NewBuf && !sys::path::is_absolute(Filename)) {
    SmallVector<std::string, 2> Dirs;
    for (unsigned Buf : {CurBuffer, SrcMgr.getMainFileID()}) {
      if (!Buf)
        continue;
      StringRef Id = SrcMgr.getMemoryBuffer(Buf)->getBufferIdentifier();
      StringRef Dir = sys::path::parent_path(Id);
      if (!Dir.empty() && !is_contained(Dirs, Dir.str()))
        Dirs.push_back(Dir.str());
    }
    for (const std::string &Dir : Dirs) {
      SmallString<256> Path(Dir);
      sys::path::append(Path, Filename);
      auto BufOrErr = MemoryBuffer::getFile(Path, /*IsText=*/false);
      if (BufOrErr) {
        NewBuf =
            SrcMgr.AddNewSourceBuffer(std::move(*BufOrErr), Lexer.getLoc());
        break;
      }
    }
  }
  if (!NewBuf)
    return true;

  CurBuffer = NewBuf;
  setBufferSkippingBOM();
  EndStatementAtEOFStack.push_back(true);
  return false;
}

void MasmParser::jumpToLoc(SMLoc Loc, unsigned InBuffer,
                           bool EndStatementAtEOF) {
  CurBuffer = InBuffer ? InBuffer : SrcMgr.FindBufferContainingLoc(Loc);
  Lexer.setBuffer(SrcMgr.getMemoryBuffer(CurBuffer)->getBuffer(),
                  Loc.getPointer(), EndStatementAtEOF);
}

bool MasmParser::expandMacros() {
  const AsmToken &Tok = getTok();
  const std::string IDLower = Tok.getIdentifier().lower();

  const llvm::MCAsmMacro *M = getContext().lookupMacro(IDLower);
  if (M && M->IsFunction && peekTok().is(AsmToken::LParen)) {
    // This is a macro function invocation; expand it in place.
    const SMLoc MacroLoc = Tok.getLoc();
    const StringRef MacroId = Tok.getIdentifier();
    Lexer.Lex();
    if (handleMacroInvocation(M, MacroLoc)) {
      Lexer.UnLex(AsmToken(AsmToken::Error, MacroId));
      Lexer.Lex();
    }
    return false;
  }

  std::optional<std::string> ExpandedValue;
  // Where lexing resumes after the expansion.
  SMLoc ResumeLoc = Tok.getEndLoc();

  if (auto BuiltinIt = BuiltinSymbolMap.find(IDLower);
      BuiltinIt != BuiltinSymbolMap.end()) {
    ExpandedValue =
        evaluateBuiltinTextMacro(BuiltinIt->getValue(), Tok.getLoc());
  } else if (auto BuiltinFuncIt = BuiltinFunctionMap.find(IDLower);
             BuiltinFuncIt != BuiltinFunctionMap.end()) {
    StringRef Name;
    if (parseIdentifier(Name)) {
      return true;
    }
    std::string Res;
    if (evaluateBuiltinMacroFunction(BuiltinFuncIt->getValue(), Name, Res)) {
      return true;
    }
    ExpandedValue = Res;
    // The arguments were consumed; resume at the token after ')'.
    ResumeLoc = getTok().getLoc();
  } else if (auto VarIt = Variables.find(IDLower);
             VarIt != Variables.end() && VarIt->getValue().IsText) {
    ExpandedValue = VarIt->getValue().TextValue;
  }

  if (!ExpandedValue)
    return true;
  std::unique_ptr<MemoryBuffer> Instantiation =
      MemoryBuffer::getMemBufferCopy(*ExpandedValue, "<instantiation>");

  // Jump to the macro instantiation and prime the lexer.
  CurBuffer = SrcMgr.AddNewSourceBuffer(std::move(Instantiation), ResumeLoc);
  Lexer.setBuffer(SrcMgr.getMemoryBuffer(CurBuffer)->getBuffer(), nullptr,
                  /*EndStatementAtEOF=*/false);
  EndStatementAtEOFStack.push_back(false);
  Lexer.Lex();
  return false;
}

const AsmToken &MasmParser::Lex(ExpandKind ExpandNextToken) {
  if (Lexer.getTok().is(AsmToken::Error))
    Error(Lexer.getErrLoc(), Lexer.getErr());
  bool StartOfStatement = false;

  // if it's a end of statement with a comment in it
  if (getTok().is(AsmToken::EndOfStatement)) {
    // if this is a line comment output it.
    if (!getTok().getString().empty() && getTok().getString().front() != '\n' &&
        getTok().getString().front() != '\r' && MAI.preserveAsmComments())
      Out.addExplicitComment(Twine(getTok().getString()));
    StartOfStatement = true;
  }

  const AsmToken *tok = &Lexer.Lex();

  while (ExpandNextToken == ExpandMacros && tok->is(AsmToken::Identifier)) {
    if (StartOfStatement) {
      AsmToken NextTok;
      MutableArrayRef<AsmToken> Buf(NextTok);
      size_t ReadCount = Lexer.peekTokens(Buf);
      if (ReadCount && NextTok.is(AsmToken::Identifier) &&
          (NextTok.getString().equals_insensitive("equ") ||
           NextTok.getString().equals_insensitive("textequ") ||
           NextTok.getString().equals_insensitive("catstr") ||
           NextTok.getString().equals_insensitive("substr") ||
           NextTok.getString().equals_insensitive("instr") ||
           NextTok.getString().equals_insensitive("sizestr"))) {
        // This looks like an EQU or TEXTEQU directive; don't expand the
        // identifier, allowing for redefinitions.
        break;
      }
    }
    if (expandMacros())
      break;
  }

  // Parse comments here to be deferred until end of next statement.
  while (tok->is(AsmToken::Comment)) {
    if (MAI.preserveAsmComments())
      Out.addExplicitComment(Twine(tok->getString()));
    tok = &Lexer.Lex();
  }

  // Recognize and bypass line continuations.
  while (tok->is(AsmToken::BackSlash) &&
         peekTok().is(AsmToken::EndOfStatement)) {
    // Eat both the backslash and the end of statement.
    Lexer.Lex();
    tok = &Lexer.Lex();
  }

  if (tok->is(AsmToken::Eof)) {
    // If this is the end of an included file, pop the parent file off the
    // include stack.
    SMLoc ParentIncludeLoc = SrcMgr.getParentIncludeLoc(CurBuffer);
    if (ParentIncludeLoc != SMLoc()) {
      EndStatementAtEOFStack.pop_back();
      jumpToLoc(ParentIncludeLoc, 0, EndStatementAtEOFStack.back());
      return Lex();
    }
    EndStatementAtEOFStack.pop_back();
    assert(EndStatementAtEOFStack.empty());
  }

  return *tok;
}

const AsmToken MasmParser::peekTok(bool ShouldSkipSpace) {
  AsmToken Tok;

  MutableArrayRef<AsmToken> Buf(Tok);
  size_t ReadCount = Lexer.peekTokens(Buf, ShouldSkipSpace);

  if (ReadCount == 0) {
    // If this is the end of an included file, pop the parent file off the
    // include stack.
    SMLoc ParentIncludeLoc = SrcMgr.getParentIncludeLoc(CurBuffer);
    if (ParentIncludeLoc != SMLoc()) {
      EndStatementAtEOFStack.pop_back();
      jumpToLoc(ParentIncludeLoc, 0, EndStatementAtEOFStack.back());
      return peekTok(ShouldSkipSpace);
    }
    EndStatementAtEOFStack.pop_back();
    assert(EndStatementAtEOFStack.empty());
  }

  assert(ReadCount == 1);
  return Tok;
}

bool MasmParser::Run(bool NoInitialTextSection, bool NoFinalize) {
  // Create the initial section, if requested.
  if (!NoInitialTextSection)
    Out.initSections(getTargetParser().getSTI());

  // Prime the lexer.
  Lex();

  // Options from the command line act like OPTION directives at the top of
  // the source.
  if (!CommandLineOptions.empty()) {
    std::string Text;
    for (const std::string &O : CommandLineOptions)
      Text += "option " + O + "\n";
    emitHLLText(getTok().getLoc(), Text);
  }

  HadError = false;
  AsmCond StartingCondState = TheCondState;
  SmallVector<AsmRewrite, 4> AsmStrRewrites;

  // While we have input, parse each statement.
  while (Lexer.isNot(AsmToken::Eof) ||
         SrcMgr.getParentIncludeLoc(CurBuffer) != SMLoc()) {
    // Skip through the EOF at the end of an inclusion.
    if (Lexer.is(AsmToken::Eof))
      Lex();

    ParseStatementInfo Info(&AsmStrRewrites);
    bool HasError = parseStatement(Info, nullptr);

    // If we have a Lexer Error we are on an Error Token. Load in Lexer Error
    // for printing ErrMsg via Lex() only if no (presumably better) parser error
    // exists.
    if (HasError && !hasPendingError() && Lexer.getTok().is(AsmToken::Error))
      Lex();

    // parseStatement returned true so may need to emit an error.
    printPendingErrors();

    // Skipping to the next line if needed.
    if (HasError && !getLexer().justConsumedEOL())
      eatToEndOfStatement();
  }

  printPendingErrors();

  // All errors should have been emitted.
  assert(!hasPendingError() && "unexpected error from parseStatement");

  if (TheCondState.TheCond != StartingCondState.TheCond ||
      TheCondState.Ignore != StartingCondState.Ignore)
    printError(getTok().getLoc(), "unmatched .ifs or .elses");
  for (const HLLBlock &B : HLLStack)
    printError(B.Loc, B.Kind == DK_HLL_IF ? "unterminated '.if' block"
                      : B.Kind == DK_HLL_WHILE
                          ? "unterminated '.while' block"
                          : "unterminated '.repeat' block");

  if (!NoFinalize)
    finalizeMasmSymbols();

  // Check to see that all assembler local symbols were actually defined.
  // Targets that don't do subsections via symbols may not want this, though,
  // so conservatively exclude them. Only do this if we're finalizing, though,
  // as otherwise we won't necessarily have seen everything yet.
  if (!NoFinalize) {
    // Temporary symbols like the ones for directional jumps don't go in the
    // symbol table. They also need to be diagnosed in all (final) cases.
    for (std::tuple<SMLoc, CppHashInfoTy, MCSymbol *> &LocSym : DirLabels) {
      if (std::get<2>(LocSym)->isUndefined()) {
        // Reset the state of any "# line file" directives we've seen to the
        // context as it was at the diagnostic site.
        CppHashInfo = std::get<1>(LocSym);
        printError(std::get<0>(LocSym), "directional label undefined");
      }
    }
  }

  // Finalize the output stream if there are no errors and if the client wants
  // us to.
  if (!HadError && !NoFinalize)
    Out.finish(Lexer.getLoc());

  return HadError || getContext().hadError();
}

bool MasmParser::checkForValidSection() {
  if (!ParsingMSInlineAsm && !(getStreamer().getCurrentFragment() &&
                               getStreamer().getCurrentSectionOnly())) {
    Out.initSections(getTargetParser().getSTI());
    return Error(getTok().getLoc(),
                 "expected section directive before assembly directive");
  }
  return false;
}

/// Throw away the rest of the line for testing purposes.
void MasmParser::eatToEndOfStatement() {
  while (Lexer.isNot(AsmToken::EndOfStatement)) {
    if (Lexer.is(AsmToken::Eof)) {
      SMLoc ParentIncludeLoc = SrcMgr.getParentIncludeLoc(CurBuffer);
      if (ParentIncludeLoc == SMLoc()) {
        break;
      }

      EndStatementAtEOFStack.pop_back();
      jumpToLoc(ParentIncludeLoc, 0, EndStatementAtEOFStack.back());
    }

    Lexer.Lex();
  }

  // Eat EOL.
  if (Lexer.is(AsmToken::EndOfStatement))
    Lexer.Lex();
}

SmallVector<StringRef, 1>
MasmParser::parseStringRefsTo(AsmToken::TokenKind EndTok) {
  SmallVector<StringRef, 1> Refs;
  const char *Start = getTok().getLoc().getPointer();
  while (Lexer.isNot(EndTok)) {
    if (Lexer.is(AsmToken::Eof)) {
      SMLoc ParentIncludeLoc = SrcMgr.getParentIncludeLoc(CurBuffer);
      if (ParentIncludeLoc == SMLoc()) {
        break;
      }
      Refs.emplace_back(Start, getTok().getLoc().getPointer() - Start);

      EndStatementAtEOFStack.pop_back();
      jumpToLoc(ParentIncludeLoc, 0, EndStatementAtEOFStack.back());
      Lexer.Lex();
      Start = getTok().getLoc().getPointer();
    } else {
      Lexer.Lex();
    }
  }
  Refs.emplace_back(Start, getTok().getLoc().getPointer() - Start);
  return Refs;
}

std::string MasmParser::parseStringTo(AsmToken::TokenKind EndTok) {
  SmallVector<StringRef, 1> Refs = parseStringRefsTo(EndTok);
  std::string Str;
  for (StringRef S : Refs) {
    Str.append(S.str());
  }
  return Str;
}

bool MasmParser::tryEvaluateConstant(StringRef Text, int64_t &Value) {
  AsmLexer L(MAI);
  L.setLexMasmIntegers(true);
  L.useMasmDefaultRadix(true);
  L.setMasmDefaultRadix(getLexer().getMasmDefaultRadix());
  L.setLexMasmHexFloats(true);
  L.setLexMasmStrings(true);
  L.setBuffer(Text);
  SmallVector<AsmToken, 16> Toks;
  for (L.Lex(); L.isNot(AsmToken::EndOfStatement) && L.isNot(AsmToken::Eof);
       L.Lex()) {
    if (L.is(AsmToken::Error))
      return false;
    Toks.push_back(L.getTok());
  }
  if (Toks.empty())
    return false;

  size_t Pos = 0;
  auto Peek = [&]() -> const AsmToken * {
    return Pos < Toks.size() ? &Toks[Pos] : nullptr;
  };
  auto IsWord = [&](StringRef W) {
    const AsmToken *T = Peek();
    return T && T->is(AsmToken::Identifier) &&
           T->getString().equals_insensitive(W);
  };
  // Precedence climbing over MASM operators (lowest first).
  std::function<bool(unsigned, int64_t &)> Parse;
  std::function<bool(int64_t &)> Primary = [&](int64_t &V) -> bool {
    const AsmToken *T = Peek();
    if (!T)
      return false;
    if (T->is(AsmToken::Integer)) {
      V = T->getIntVal();
      ++Pos;
      return true;
    }
    if (T->is(AsmToken::LParen)) {
      ++Pos;
      if (!Parse(0, V) || !Peek() || Peek()->isNot(AsmToken::RParen))
        return false;
      ++Pos;
      return true;
    }
    if (T->is(AsmToken::Minus) || T->is(AsmToken::Plus) ||
        T->is(AsmToken::Tilde) || IsWord("not")) {
      bool Neg = T->is(AsmToken::Minus);
      bool Not = T->is(AsmToken::Tilde) || T->is(AsmToken::Identifier);
      ++Pos;
      if (!Primary(V))
        return false;
      V = Neg ? -V : Not ? ~V : V;
      return true;
    }
    if (T->is(AsmToken::Identifier)) {
      // Variables are case-insensitive; use the canonical spelling.
      StringRef SymName = T->getString();
      auto VIt = Variables.find(SymName.lower());
      if (VIt != Variables.end()) {
        if (VIt->second.IsText)
          return false;
        SymName = VIt->second.Name;
      }
      MCSymbol *Sym = getContext().lookupSymbol(SymName);
      if (!Sym || !Sym->isVariable())
        return false;
      if (!Sym->getVariableValue()->evaluateAsAbsolute(V))
        return false;
      ++Pos;
      return true;
    }
    return false;
  };
  // Levels: 0 or/xor, 1 and, 2 shl/shr, 3 +/-, 4 * / mod.
  Parse = [&](unsigned Level, int64_t &V) -> bool {
    if (Level > 4)
      return Primary(V);
    if (!Parse(Level + 1, V))
      return false;
    while (const AsmToken *T = Peek()) {
      int Op = 0;
      if (Level == 0 && (IsWord("or") || T->is(AsmToken::Pipe)))
        Op = '|';
      else if (Level == 0 && (IsWord("xor") || T->is(AsmToken::Caret)))
        Op = '^';
      else if (Level == 1 && (IsWord("and") || T->is(AsmToken::Amp)))
        Op = '&';
      else if (Level == 2 && IsWord("shl"))
        Op = '<';
      else if (Level == 2 && IsWord("shr"))
        Op = '>';
      else if (Level == 3 && T->is(AsmToken::Plus))
        Op = '+';
      else if (Level == 3 && T->is(AsmToken::Minus))
        Op = '-';
      else if (Level == 4 && T->is(AsmToken::Star))
        Op = '*';
      else if (Level == 4 && T->is(AsmToken::Slash))
        Op = '/';
      else if (Level == 4 && IsWord("mod"))
        Op = '%';
      if (!Op)
        break;
      ++Pos;
      int64_t R;
      if (!Parse(Level + 1, R))
        return false;
      switch (Op) {
      case '|':
        V |= R;
        break;
      case '^':
        V ^= R;
        break;
      case '&':
        V &= R;
        break;
      case '<':
        V = R >= 64 ? 0 : int64_t(uint64_t(V) << R);
        break;
      case '>':
        V = R >= 64 ? 0 : int64_t(uint64_t(V) >> R);
        break;
      case '+':
        V += R;
        break;
      case '-':
        V -= R;
        break;
      case '*':
        V *= R;
        break;
      case '/':
      case '%':
        if (R == 0)
          return false;
        V = Op == '/' ? V / R : V % R;
        break;
      }
    }
    return true;
  };
  int64_t V;
  if (!Parse(0, V) || Pos != Toks.size())
    return false;
  Value = V;
  return true;
}

std::string MasmParser::parseExpandedText() {
  std::string Text;
  const char *PrevEnd = nullptr;
  while (getTok().isNot(AsmToken::EndOfStatement) &&
         getTok().isNot(AsmToken::Eof)) {
    const AsmToken &Tok = getTok();
    StringRef Str = Tok.getString();
    if (!Text.empty() && Tok.getLoc().getPointer() != PrevEnd)
      Text += ' ';
    Text += Str;
    PrevEnd = Str.data() + Str.size();
    Lex();
  }
  return Text;
}

StringRef MasmParser::parseStringToEndOfStatement() {
  const char *Start = getTok().getLoc().getPointer();

  while (Lexer.isNot(AsmToken::EndOfStatement) && Lexer.isNot(AsmToken::Eof))
    Lexer.Lex();

  const char *End = getTok().getLoc().getPointer();
  return StringRef(Start, End - Start);
}

/// Parse a paren expression and return it.
/// NOTE: This assumes the leading '(' has already been consumed.
///
/// parenexpr ::= expr)
///
bool MasmParser::parseParenExpr(const MCExpr *&Res, SMLoc &EndLoc) {
  if (parseExpression(Res))
    return true;
  EndLoc = Lexer.getTok().getEndLoc();
  return parseRParen();
}

/// Parse a bracket expression and return it.
/// NOTE: This assumes the leading '[' has already been consumed.
///
/// bracketexpr ::= expr]
///
bool MasmParser::parseBracketExpr(const MCExpr *&Res, SMLoc &EndLoc) {
  if (parseExpression(Res))
    return true;
  EndLoc = getTok().getEndLoc();
  if (parseToken(AsmToken::RBrac, "expected ']' in brackets expression"))
    return true;
  return false;
}

/// Parse a primary expression and return it.
///  primaryexpr ::= (parenexpr
///  primaryexpr ::= symbol
///  primaryexpr ::= number
///  primaryexpr ::= '.'
///  primaryexpr ::= ~,+,-,'not' primaryexpr
///  primaryexpr ::= string
///          (a string is interpreted as a 64-bit number in big-endian base-256)
bool MasmParser::parsePrimaryExpr(const MCExpr *&Res, SMLoc &EndLoc,
                                  AsmTypeInfo *TypeInfo) {
  SMLoc FirstTokenLoc = getLexer().getLoc();
  AsmToken::TokenKind FirstTokenKind = Lexer.getKind();
  switch (FirstTokenKind) {
  default:
    return TokError("unknown token in expression");
  // If we have an error assume that we've already handled it.
  case AsmToken::Error:
    return true;
  case AsmToken::Exclaim:
    Lex(); // Eat the operator.
    if (parsePrimaryExpr(Res, EndLoc, nullptr))
      return true;
    Res = MCUnaryExpr::createLNot(Res, getContext(), FirstTokenLoc);
    return false;
  case AsmToken::Dollar:
  case AsmToken::At:
  case AsmToken::Identifier: {
    StringRef Identifier;
    if (parseIdentifier(Identifier)) {
      // We may have failed but $ may be a valid token.
      if (getTok().is(AsmToken::Dollar)) {
        if (Lexer.getMAI().getDollarIsPC()) {
          Lex();
          // This is a '$' reference, which references the current PC.  Emit a
          // temporary label to the streamer and refer to it.
          MCSymbol *Sym = Ctx.createTempSymbol();
          Out.emitLabel(Sym);
          Res = MCSymbolRefExpr::create(Sym, getContext());
          EndLoc = FirstTokenLoc;
          return false;
        }
        return Error(FirstTokenLoc, "invalid token in expression");
      }
    }
    // Parse named bitwise negation.
    if (Identifier.equals_insensitive("not")) {
      if (parsePrimaryExpr(Res, EndLoc, nullptr))
        return true;
      Res = MCUnaryExpr::createNot(Res, getContext(), FirstTokenLoc);
      return false;
    }
    // MASM operators (SIZEOF, HIGH, OPATTR, ...) and type names as values.
    if (!Identifier.empty() && !ParsingMSInlineAsm) {
      bool Handled = false;
      if (parseMasmOperator(Identifier, FirstTokenLoc, Res, EndLoc, Handled))
        return true;
      if (Handled)
        return false;
    }

    // Parse directional local label references.
    if (Identifier.equals_insensitive("@b") ||
        Identifier.equals_insensitive("@f")) {
      bool Before = Identifier.equals_insensitive("@b");
      MCSymbol *Sym = getContext().getDirectionalLocalSymbol(0, Before);
      if (Before && Sym->isUndefined())
        return Error(FirstTokenLoc, "Expected @@ label before @B reference");
      Res = MCSymbolRefExpr::create(Sym, getContext());
      return false;
    }

    EndLoc = SMLoc::getFromPointer(Identifier.end());

    // This is a symbol reference.
    StringRef SymbolName = Identifier;
    if (SymbolName.empty())
      return Error(getLexer().getLoc(), "expected a symbol reference");

    // Find the field offset if used.
    AsmFieldInfo Info;
    auto Split = SymbolName.split('.');
    if (Split.second.empty()) {
    } else {
      SymbolName = Split.first;
      if (lookUpField(SymbolName, Split.second, Info)) {
        std::pair<StringRef, StringRef> BaseMember = Split.second.split('.');
        StringRef Base = BaseMember.first, Member = BaseMember.second;
        lookUpField(Base, Member, Info);
      } else if (Structs.count(SymbolName.lower())) {
        // This is actually a reference to a field offset.
        Res = MCConstantExpr::create(Info.Offset, getContext());
        return false;
      }
    }

    MCSymbol *Sym = getContext().getInlineAsmLabel(SymbolName);
    if (!Sym) {
      // If this is a built-in numeric value, treat it as a constant.
      auto BuiltinIt = BuiltinSymbolMap.find(SymbolName.lower());
      const BuiltinSymbol Symbol = (BuiltinIt == BuiltinSymbolMap.end())
                                       ? BI_NO_SYMBOL
                                       : BuiltinIt->getValue();
      if (Symbol != BI_NO_SYMBOL) {
        const MCExpr *Value = evaluateBuiltinValue(Symbol, FirstTokenLoc);
        if (Value) {
          Res = Value;
          return false;
        }
      }

      // Variables use case-insensitive symbol names; if this is a variable, we
      // find the symbol using its canonical name.
      auto VarIt = Variables.find(SymbolName.lower());
      if (VarIt != Variables.end())
        SymbolName = VarIt->second.Name;
      else if (!ParsingMSInlineAsm)
        Sym = lookUpScopedSymbol(SymbolName);
      if (!Sym)
        Sym = getContext().parseSymbol(SymbolName);
    }

    // If this is an absolute variable reference, substitute it now to preserve
    // semantics in the face of reassignment.
    if (Sym->isVariable()) {
      auto V = Sym->getVariableValue();
      bool DoInline = isa<MCConstantExpr>(V);
      if (auto TV = dyn_cast<MCTargetExpr>(V))
        DoInline = TV->inlineAssignedExpr();
      if (DoInline) {
        Res = Sym->getVariableValue();
        return false;
      }
    }

    // Otherwise create a symbol ref.
    const MCExpr *SymRef =
        MCSymbolRefExpr::create(Sym, getContext(), FirstTokenLoc);
    if (Info.Offset) {
      Res = MCBinaryExpr::create(
          MCBinaryExpr::Add, SymRef,
          MCConstantExpr::create(Info.Offset, getContext()), getContext());
    } else {
      Res = SymRef;
    }
    if (TypeInfo) {
      if (Info.Type.Name.empty()) {
        auto TypeIt = KnownType.find(Identifier.lower());
        if (TypeIt != KnownType.end()) {
          Info.Type = TypeIt->second;
        }
      }

      *TypeInfo = Info.Type;
    }
    return false;
  }
  case AsmToken::BigNum:
    return TokError("literal value out of range for directive");
  case AsmToken::Integer: {
    int64_t IntVal = getTok().getIntVal();
    Res = MCConstantExpr::create(IntVal, getContext());
    EndLoc = Lexer.getTok().getEndLoc();
    Lex(); // Eat token.
    return false;
  }
  case AsmToken::String: {
    // MASM strings (used as constants) are interpreted as big-endian base-256.
    SMLoc ValueLoc = getTok().getLoc();
    std::string Value;
    if (parseEscapedString(Value))
      return true;
    if (Value.size() > 8)
      return Error(ValueLoc, "literal value out of range");
    uint64_t IntValue = 0;
    for (const unsigned char CharVal : Value)
      IntValue = (IntValue << 8) | CharVal;
    Res = MCConstantExpr::create(IntValue, getContext());
    return false;
  }
  case AsmToken::Real: {
    APFloat RealVal(APFloat::IEEEdouble(), getTok().getString());
    uint64_t IntVal = RealVal.bitcastToAPInt().getZExtValue();
    Res = MCConstantExpr::create(IntVal, getContext());
    EndLoc = Lexer.getTok().getEndLoc();
    Lex(); // Eat token.
    return false;
  }
  case AsmToken::Dot: {
    // This is a '.' reference, which references the current PC.  Emit a
    // temporary label to the streamer and refer to it.
    MCSymbol *Sym = Ctx.createTempSymbol();
    Out.emitLabel(Sym);
    Res = MCSymbolRefExpr::create(Sym, getContext());
    EndLoc = Lexer.getTok().getEndLoc();
    Lex(); // Eat identifier.
    return false;
  }
  case AsmToken::LParen:
    Lex(); // Eat the '('.
    return parseParenExpr(Res, EndLoc);
  case AsmToken::LBrac:
    if (!PlatformParser->HasBracketExpressions())
      return TokError("brackets expression not supported on this target");
    Lex(); // Eat the '['.
    return parseBracketExpr(Res, EndLoc);
  case AsmToken::Minus:
    Lex(); // Eat the operator.
    if (parsePrimaryExpr(Res, EndLoc, nullptr))
      return true;
    Res = MCUnaryExpr::createMinus(Res, getContext(), FirstTokenLoc);
    return false;
  case AsmToken::Plus:
    Lex(); // Eat the operator.
    if (parsePrimaryExpr(Res, EndLoc, nullptr))
      return true;
    Res = MCUnaryExpr::createPlus(Res, getContext(), FirstTokenLoc);
    return false;
  case AsmToken::Tilde:
    Lex(); // Eat the operator.
    if (parsePrimaryExpr(Res, EndLoc, nullptr))
      return true;
    Res = MCUnaryExpr::createNot(Res, getContext(), FirstTokenLoc);
    return false;
  }
}

bool MasmParser::parseExpression(const MCExpr *&Res) {
  SMLoc EndLoc;
  return parseExpression(Res, EndLoc);
}

/// This function checks if the next token is <string> type or arithmetic.
/// string that begin with character '<' must end with character '>'.
/// otherwise it is arithmetics.
/// If the function returns a 'true' value,
/// the End argument will be filled with the last location pointed to the '>'
/// character.
static bool isAngleBracketString(SMLoc &StrLoc, SMLoc &EndLoc) {
  assert((StrLoc.getPointer() != nullptr) &&
         "Argument to the function cannot be a NULL value");
  const char *CharPtr = StrLoc.getPointer();
  while ((*CharPtr != '>') && (*CharPtr != '\n') && (*CharPtr != '\r') &&
         (*CharPtr != '\0')) {
    if (*CharPtr == '!')
      CharPtr++;
    CharPtr++;
  }
  if (*CharPtr == '>') {
    EndLoc = StrLoc.getFromPointer(CharPtr + 1);
    return true;
  }
  return false;
}

/// creating a string without the escape characters '!'.
static std::string angleBracketString(StringRef BracketContents) {
  std::string Res;
  for (size_t Pos = 0; Pos < BracketContents.size(); Pos++) {
    if (BracketContents[Pos] == '!')
      Pos++;
    Res += BracketContents[Pos];
  }
  return Res;
}

/// Parse an expression and return it.
///
///  expr ::= expr &&,|| expr               -> lowest.
///  expr ::= expr |,^,&,! expr
///  expr ::= expr ==,!=,<>,<,<=,>,>= expr
///  expr ::= expr <<,>> expr
///  expr ::= expr +,- expr
///  expr ::= expr *,/,% expr               -> highest.
///  expr ::= primaryexpr
///
bool MasmParser::parseExpression(const MCExpr *&Res, SMLoc &EndLoc) {
  // Parse the expression.
  Res = nullptr;
  if (getTargetParser().parsePrimaryExpr(Res, EndLoc) ||
      parseBinOpRHS(1, Res, EndLoc))
    return true;

  // Try to constant fold it up front, if possible. Do not exploit
  // assembler here.
  int64_t Value;
  if (Res->evaluateAsAbsolute(Value))
    Res = MCConstantExpr::create(Value, getContext());

  return false;
}

bool MasmParser::parseParenExpression(const MCExpr *&Res, SMLoc &EndLoc) {
  Res = nullptr;
  return parseParenExpr(Res, EndLoc) || parseBinOpRHS(1, Res, EndLoc);
}

bool MasmParser::parseAbsoluteExpression(int64_t &Res) {
  const MCExpr *Expr;

  SMLoc StartLoc = Lexer.getLoc();
  if (parseExpression(Expr))
    return true;

  if (!Expr->evaluateAsAbsolute(Res, getStreamer().getAssemblerPtr()))
    return Error(StartLoc, "expected absolute expression");

  return false;
}

static unsigned getGNUBinOpPrecedence(AsmToken::TokenKind K,
                                      MCBinaryExpr::Opcode &Kind,
                                      bool ShouldUseLogicalShr,
                                      bool EndExpressionAtGreater) {
  switch (K) {
  default:
    return 0; // not a binop.

  // Lowest Precedence: &&, ||
  case AsmToken::AmpAmp:
    Kind = MCBinaryExpr::LAnd;
    return 2;
  case AsmToken::PipePipe:
    Kind = MCBinaryExpr::LOr;
    return 1;

  // Low Precedence: ==, !=, <>, <, <=, >, >=
  case AsmToken::EqualEqual:
    Kind = MCBinaryExpr::EQ;
    return 3;
  case AsmToken::ExclaimEqual:
  case AsmToken::LessGreater:
    Kind = MCBinaryExpr::NE;
    return 3;
  case AsmToken::Less:
    Kind = MCBinaryExpr::LT;
    return 3;
  case AsmToken::LessEqual:
    Kind = MCBinaryExpr::LTE;
    return 3;
  case AsmToken::Greater:
    if (EndExpressionAtGreater)
      return 0;
    Kind = MCBinaryExpr::GT;
    return 3;
  case AsmToken::GreaterEqual:
    Kind = MCBinaryExpr::GTE;
    return 3;

  // Low Intermediate Precedence: +, -
  case AsmToken::Plus:
    Kind = MCBinaryExpr::Add;
    return 4;
  case AsmToken::Minus:
    Kind = MCBinaryExpr::Sub;
    return 4;

  // High Intermediate Precedence: |, &, ^
  case AsmToken::Pipe:
    Kind = MCBinaryExpr::Or;
    return 5;
  case AsmToken::Caret:
    Kind = MCBinaryExpr::Xor;
    return 5;
  case AsmToken::Amp:
    Kind = MCBinaryExpr::And;
    return 5;

  // Highest Precedence: *, /, %, <<, >>
  case AsmToken::Star:
    Kind = MCBinaryExpr::Mul;
    return 6;
  case AsmToken::Slash:
    Kind = MCBinaryExpr::Div;
    return 6;
  case AsmToken::Percent:
    Kind = MCBinaryExpr::Mod;
    return 6;
  case AsmToken::LessLess:
    Kind = MCBinaryExpr::Shl;
    return 6;
  case AsmToken::GreaterGreater:
    if (EndExpressionAtGreater)
      return 0;
    Kind = ShouldUseLogicalShr ? MCBinaryExpr::LShr : MCBinaryExpr::AShr;
    return 6;
  }
}

unsigned MasmParser::getBinOpPrecedence(AsmToken::TokenKind K,
                                        MCBinaryExpr::Opcode &Kind) {
  bool ShouldUseLogicalShr = MAI.shouldUseLogicalShr();
  return getGNUBinOpPrecedence(K, Kind, ShouldUseLogicalShr,
                               AngleBracketDepth > 0);
}

/// Parse all binary operators with precedence >= 'Precedence'.
/// Res contains the LHS of the expression on input.
bool MasmParser::parseBinOpRHS(unsigned Precedence, const MCExpr *&Res,
                               SMLoc &EndLoc) {
  SMLoc StartLoc = Lexer.getLoc();
  while (true) {
    AsmToken::TokenKind TokKind = Lexer.getKind();
    if (Lexer.getKind() == AsmToken::Identifier) {
      TokKind = StringSwitch<AsmToken::TokenKind>(Lexer.getTok().getString())
                    .CaseLower("and", AsmToken::Amp)
                    .CaseLower("mod", AsmToken::Percent)
                    .CaseLower("not", AsmToken::Exclaim)
                    .CaseLower("or", AsmToken::Pipe)
                    .CaseLower("xor", AsmToken::Caret)
                    .CaseLower("shl", AsmToken::LessLess)
                    .CaseLower("shr", AsmToken::GreaterGreater)
                    .CaseLower("eq", AsmToken::EqualEqual)
                    .CaseLower("ne", AsmToken::ExclaimEqual)
                    .CaseLower("lt", AsmToken::Less)
                    .CaseLower("le", AsmToken::LessEqual)
                    .CaseLower("gt", AsmToken::Greater)
                    .CaseLower("ge", AsmToken::GreaterEqual)
                    .Default(TokKind);
    }
    MCBinaryExpr::Opcode Kind = MCBinaryExpr::Add;
    unsigned TokPrec = getBinOpPrecedence(TokKind, Kind);

    // If the next token is lower precedence than we are allowed to eat, return
    // successfully with what we ate already.
    if (TokPrec < Precedence)
      return false;

    Lex();

    // Eat the next primary expression.
    const MCExpr *RHS;
    if (getTargetParser().parsePrimaryExpr(RHS, EndLoc))
      return true;

    // If BinOp binds less tightly with RHS than the operator after RHS, let
    // the pending operator take RHS as its LHS.
    MCBinaryExpr::Opcode Dummy;
    unsigned NextTokPrec = getBinOpPrecedence(Lexer.getKind(), Dummy);
    if (TokPrec < NextTokPrec && parseBinOpRHS(TokPrec + 1, RHS, EndLoc))
      return true;

    // Merge LHS and RHS according to operator.
    Res = MCBinaryExpr::create(Kind, Res, RHS, getContext(), StartLoc);
  }
}

/// ParseStatement:
///   ::= % statement
///   ::= EndOfStatement
///   ::= Label* Directive ...Operands... EndOfStatement
///   ::= Label* Identifier OperandList* EndOfStatement
bool MasmParser::parseStatement(ParseStatementInfo &Info,
                                MCAsmParserSemaCallback *SI) {
  assert(!hasPendingError() && "parseStatement started with pending error");
  // Eat initial spaces and comments.
  while (Lexer.is(AsmToken::Space))
    Lex();
  if (Lexer.is(AsmToken::EndOfStatement)) {
    // If this is a line comment we can drop it safely.
    if (getTok().getString().empty() || getTok().getString().front() == '\r' ||
        getTok().getString().front() == '\n')
      Out.addBlankLine();
    Lex();
    return false;
  }

  // GOTO targets (":label") only mark a position inside a macro.
  if (Lexer.is(AsmToken::Colon) && peekTok().is(AsmToken::Identifier)) {
    eatToEndOfStatement();
    return false;
  }

  // Inside a procedure, emit the prologue before the first statement that
  // follows PROC and LOCAL, and replace parameters and locals with their
  // frame references.
  if (!ProcStack.empty() && !TheCondState.Ignore) {
    if (maybeEmitPrologue(getTok().getLoc()))
      return false;
    if (maybeRewriteProcSymbols())
      return false;
  }

  // If preceded by an expansion operator, first expand all text macros and
  // macro functions.
  if (getTok().is(AsmToken::Percent)) {
    SMLoc ExpansionLoc = getTok().getLoc();
    if (parseToken(AsmToken::Percent) || expandStatement(ExpansionLoc))
      return true;
  }

  // Statements always start with an identifier, unless we're dealing with a
  // processor directive (.386, .686, etc.) that lexes as a real.
  AsmToken ID = getTok();
  SMLoc IDLoc = ID.getLoc();
  StringRef IDVal;
  if (Lexer.is(AsmToken::HashDirective))
    return parseCppHashLineFilenameComment(IDLoc);
  if (Lexer.is(AsmToken::Dot)) {
    // Treat '.' as a valid identifier in this context.
    Lex();
    IDVal = ".";
  } else if (Lexer.is(AsmToken::Real)) {
    // Treat ".<number>" as a valid identifier in this context.
    IDVal = getTok().getString();
    Lex(); // always eat a token
    if (!IDVal.starts_with("."))
      return Error(IDLoc, "unexpected token at start of statement");
  } else if (parseIdentifier(IDVal, StartOfStatement)) {
    if (!TheCondState.Ignore) {
      Lex(); // always eat a token
      return Error(IDLoc, "unexpected token at start of statement");
    }
    IDVal = "";
  }

  // Handle conditional assembly here before checking for skipping.  We
  // have to do this so that .endif isn't skipped in a ".if 0" block for
  // example.
  StringMap<DirectiveKind>::const_iterator DirKindIt =
      DirectiveKindMap.find(IDVal.lower());
  DirectiveKind DirKind = (DirKindIt == DirectiveKindMap.end())
                              ? DK_NO_DIRECTIVE
                              : DirKindIt->getValue();
  switch (DirKind) {
  default:
    break;
  case DK_IF:
  case DK_IFE:
    return parseDirectiveIf(IDLoc, DirKind);
  case DK_IFB:
    return parseDirectiveIfb(IDLoc, true);
  case DK_IFNB:
    return parseDirectiveIfb(IDLoc, false);
  case DK_IFDEF:
    return parseDirectiveIfdef(IDLoc, true);
  case DK_IFNDEF:
    return parseDirectiveIfdef(IDLoc, false);
  case DK_IFDIF:
    return parseDirectiveIfidn(IDLoc, /*ExpectEqual=*/false,
                               /*CaseInsensitive=*/false);
  case DK_IFDIFI:
    return parseDirectiveIfidn(IDLoc, /*ExpectEqual=*/false,
                               /*CaseInsensitive=*/true);
  case DK_IFIDN:
    return parseDirectiveIfidn(IDLoc, /*ExpectEqual=*/true,
                               /*CaseInsensitive=*/false);
  case DK_IFIDNI:
    return parseDirectiveIfidn(IDLoc, /*ExpectEqual=*/true,
                               /*CaseInsensitive=*/true);
  case DK_ELSEIF:
  case DK_ELSEIFE:
    return parseDirectiveElseIf(IDLoc, DirKind);
  case DK_ELSEIFB:
    return parseDirectiveElseIfb(IDLoc, true);
  case DK_ELSEIFNB:
    return parseDirectiveElseIfb(IDLoc, false);
  case DK_ELSEIFDEF:
    return parseDirectiveElseIfdef(IDLoc, true);
  case DK_ELSEIFNDEF:
    return parseDirectiveElseIfdef(IDLoc, false);
  case DK_ELSEIFDIF:
    return parseDirectiveElseIfidn(IDLoc, /*ExpectEqual=*/false,
                                   /*CaseInsensitive=*/false);
  case DK_ELSEIFDIFI:
    return parseDirectiveElseIfidn(IDLoc, /*ExpectEqual=*/false,
                                   /*CaseInsensitive=*/true);
  case DK_ELSEIFIDN:
    return parseDirectiveElseIfidn(IDLoc, /*ExpectEqual=*/true,
                                   /*CaseInsensitive=*/false);
  case DK_ELSEIFIDNI:
    return parseDirectiveElseIfidn(IDLoc, /*ExpectEqual=*/true,
                                   /*CaseInsensitive=*/true);
  case DK_ELSE:
    return parseDirectiveElse(IDLoc);
  case DK_ENDIF:
    return parseDirectiveEndIf(IDLoc);
  case DK_IF1:
  case DK_IF2:
  case DK_ELSEIF1:
  case DK_ELSEIF2:
    return parseDirectiveIfPass(IDLoc, DirKind);
  }

  // Ignore the statement if in the middle of inactive conditional
  // (e.g. ".if 0").
  if (TheCondState.Ignore) {
    eatToEndOfStatement();
    return false;
  }

  // FIXME: Recurse on local labels?

  // Check for a label.
  //   ::= identifier ':'
  //   ::= number ':'
  if (Lexer.is(AsmToken::Colon) && getTargetParser().isLabel(ID)) {
    if (checkForValidSection())
      return true;

    // identifier ':'   -> Label.
    Lex();
    // identifier '::' -> label visible outside of the current procedure.
    bool GlobalLabel = false;
    if (Lexer.is(AsmToken::Colon)) {
      Lex();
      GlobalLabel = true;
    }

    // Diagnose attempt to use '.' as a label.
    if (IDVal == ".")
      return Error(IDLoc, "invalid use of pseudo-symbol '.' as a label");

    // Diagnose attempt to use a variable as a label.
    //
    // FIXME: Diagnostics. Note the location of the definition as a label.
    // FIXME: This doesn't diagnose assignment to a symbol which has been
    // implicitly marked as external.
    MCSymbol *Sym;
    if (ParsingMSInlineAsm && SI) {
      StringRef RewrittenLabel =
          SI->LookupInlineAsmLabel(IDVal, getSourceManager(), IDLoc, true);
      assert(!RewrittenLabel.empty() &&
             "We should have an internal name here.");
      Info.AsmRewrites->emplace_back(AOK_Label, IDLoc, IDVal.size(),
                                     RewrittenLabel);
      IDVal = RewrittenLabel;
    }
    // Handle directional local labels
    if (IDVal == "@@") {
      Sym = Ctx.createDirectionalLocalSymbol(0);
    } else if (!GlobalLabel && !ProcStack.empty() && OptionScoped &&
               !ParsingMSInlineAsm) {
      Sym = defineScopedLabel(IDVal, IDLoc);
    } else {
      Sym = getContext().parseSymbol(IDVal);
    }

    // End of Labels should be treated as end of line for lexing
    // purposes but that information is not available to the Lexer who
    // does not understand Labels. This may cause us to see a Hash
    // here instead of a preprocessor line comment.
    if (getTok().is(AsmToken::Hash)) {
      std::string CommentStr = parseStringTo(AsmToken::EndOfStatement);
      Lexer.Lex();
      Lexer.UnLex(AsmToken(AsmToken::EndOfStatement, CommentStr));
    }

    // Consume any end of statement token, if present, to avoid spurious
    // addBlankLine calls().
    if (getTok().is(AsmToken::EndOfStatement)) {
      Lex();
    }

    // Emit the label.
    if (!getTargetParser().isParsingMSInlineAsm())
      Out.emitLabel(Sym, IDLoc);
    return false;
  }

  // If macros are enabled, check to see if this is a macro instantiation.
  if (const MCAsmMacro *M = getContext().lookupMacro(IDVal.lower())) {
    AsmToken::TokenKind ArgumentEndTok = parseOptionalToken(AsmToken::LParen)
                                             ? AsmToken::RParen
                                             : AsmToken::EndOfStatement;
    return handleMacroEntry(M, IDLoc, ArgumentEndTok);
  }

  // Otherwise, we have a normal instruction or directive.

  if (DirKind != DK_NO_DIRECTIVE) {
    // There are several entities interested in parsing directives:
    //
    // 1. Asm parser extensions. For example, platform-specific parsers
    //    (like the ELF parser) register themselves as extensions.
    // 2. The target-specific assembly parser. Some directives are target
    //    specific or may potentially behave differently on certain targets.
    // 3. The generic directive parser implemented by this class. These are
    //    all the directives that behave in a target and platform independent
    //    manner, or at least have a default behavior that's shared between
    //    all targets and platforms.

    // Special-case handling of structure-end directives at higher priority,
    // since ENDS is overloaded as a segment-end directive.
    if (IDVal.equals_insensitive("ends") && StructInProgress.size() > 1 &&
        getTok().is(AsmToken::EndOfStatement)) {
      return parseDirectiveNestedEnds();
    }

    // First, check the extension directive map to see if any extension has
    // registered itself to parse this directive.
    std::pair<MCAsmParserExtension *, DirectiveHandler> Handler =
        ExtensionDirectiveMap.lookup(IDVal.lower());
    if (Handler.first)
      return (*Handler.second)(Handler.first, IDVal, IDLoc);

    // Next, let the target-specific assembly parser try.
    if (ID.isNot(AsmToken::Identifier))
      return false;

    ParseStatus TPDirectiveReturn = getTargetParser().parseDirective(ID);
    assert(TPDirectiveReturn.isFailure() == hasPendingError() &&
           "Should only return Failure iff there was an error");
    if (TPDirectiveReturn.isFailure())
      return true;
    if (TPDirectiveReturn.isSuccess())
      return false;

    // Finally, if no one else is interested in this directive, it must be
    // generic and familiar to this class.
    switch (DirKind) {
    default:
      break;
    case DK_ASCII:
      return parseDirectiveAscii(IDVal, false);
    case DK_ASCIZ:
    case DK_STRING:
      return parseDirectiveAscii(IDVal, true);
    case DK_BYTE:
    case DK_SBYTE:
    case DK_DB:
      return parseDirectiveValue(IDVal, 1);
    case DK_WORD:
    case DK_SWORD:
    case DK_DW:
      return parseDirectiveValue(IDVal, 2);
    case DK_DWORD:
    case DK_SDWORD:
    case DK_DD:
      return parseDirectiveValue(IDVal, 4);
    case DK_FWORD:
    case DK_DF:
      return parseDirectiveValue(IDVal, 6);
    case DK_QWORD:
    case DK_SQWORD:
    case DK_DQ:
      return parseDirectiveValue(IDVal, 8);
    case DK_REAL4:
      return parseDirectiveRealValue(IDVal, APFloat::IEEEsingle(), 4);
    case DK_REAL8:
      return parseDirectiveRealValue(IDVal, APFloat::IEEEdouble(), 8);
    case DK_REAL10:
      return parseDirectiveRealValue(IDVal, APFloat::x87DoubleExtended(), 10);
    case DK_STRUCT:
    case DK_UNION:
      return parseDirectiveNestedStruct(IDVal, DirKind);
    case DK_ENDS:
      return parseDirectiveNestedEnds();
    case DK_ALIGN:
      return parseDirectiveAlign();
    case DK_EVEN:
      return parseDirectiveEven();
    case DK_ORG:
      return parseDirectiveOrg();
    case DK_EXTERN:
      return parseDirectiveExternDef(/*IsExternDef=*/false);
    case DK_EXTERNDEF:
      return parseDirectiveExternDef(/*IsExternDef=*/true);
    case DK_PUBLIC:
      return parseDirectivePublic();
    case DK_MASM_COMM:
      return parseDirectiveMasmComm();
    case DK_TBYTE:
      return parseDirectiveValue(IDVal, 10);
    case DK_MMWORD:
      return parseDirectiveValue(IDVal, 8);
    case DK_OWORD:
      return parseDirectiveValue(IDVal, 16);
    case DK_YMMWORD:
      return parseDirectiveValue(IDVal, 32);
    case DK_ZMMWORD:
      return parseDirectiveValue(IDVal, 64);
    case DK_OPTION:
      return parseDirectiveOption(IDLoc);
    case DK_MODEL:
      return parseDirectiveModel(IDLoc);
    case DK_GOTO:
      return parseDirectiveGoto(IDLoc);
    case DK_PUSHCONTEXT:
      return parseDirectiveContext(/*Push=*/true, IDLoc);
    case DK_POPCONTEXT:
      return parseDirectiveContext(/*Push=*/false, IDLoc);
    case DK_ERR1:
      return parseDirectiveError(IDLoc);
    case DK_ERR2:
      eatToEndOfStatement();
      return false;
    case DK_SAFESEH:
      return parseDirectiveSafeSEH(IDLoc);
    case DK_INCLUDELIB:
      return parseDirectiveIncludelib(IDLoc);
    case DK_CONST:
    case DK_FARDATA:
    case DK_FARDATA_UN:
    case DK_STACK:
    case DK_STARTUP:
      return parseDirectiveSimplifiedSegment(DirKind, IDLoc);
    case DK_EXIT:
      return parseDirectiveExit(IDLoc);
    case DK_LOCAL:
      return parseDirectiveLocal(IDLoc);
    case DK_INVOKE:
      return parseDirectiveInvoke(IDLoc);
    case DK_COMM:
      return parseDirectiveComm(/*IsLocal=*/false);
    case DK_COMMENT:
      return parseDirectiveComment(IDLoc);
    case DK_INCLUDE:
      return parseDirectiveInclude();
    case DK_REPEAT:
      return parseDirectiveRepeat(IDLoc, IDVal);
    case DK_WHILE:
      return parseDirectiveWhile(IDLoc);
    case DK_FOR:
      return parseDirectiveFor(IDLoc, IDVal);
    case DK_FORC:
      return parseDirectiveForc(IDLoc, IDVal);
    case DK_EXITM:
      Info.ExitValue = "";
      return parseDirectiveExitMacro(IDLoc, IDVal, *Info.ExitValue);
    case DK_ENDM:
      Info.ExitValue = "";
      return parseDirectiveEndMacro(IDVal);
    case DK_PURGE:
      return parseDirectivePurgeMacro(IDLoc);
    case DK_END:
      return parseDirectiveEnd(IDLoc);
    case DK_ERR:
      return parseDirectiveError(IDLoc);
    case DK_ERRB:
      return parseDirectiveErrorIfb(IDLoc, true);
    case DK_ERRNB:
      return parseDirectiveErrorIfb(IDLoc, false);
    case DK_ERRDEF:
      return parseDirectiveErrorIfdef(IDLoc, true);
    case DK_ERRNDEF:
      return parseDirectiveErrorIfdef(IDLoc, false);
    case DK_ERRDIF:
      return parseDirectiveErrorIfidn(IDLoc, /*ExpectEqual=*/false,
                                      /*CaseInsensitive=*/false);
    case DK_ERRDIFI:
      return parseDirectiveErrorIfidn(IDLoc, /*ExpectEqual=*/false,
                                      /*CaseInsensitive=*/true);
    case DK_ERRIDN:
      return parseDirectiveErrorIfidn(IDLoc, /*ExpectEqual=*/true,
                                      /*CaseInsensitive=*/false);
    case DK_ERRIDNI:
      return parseDirectiveErrorIfidn(IDLoc, /*ExpectEqual=*/true,
                                      /*CaseInsensitive=*/true);
    case DK_ERRE:
      return parseDirectiveErrorIfe(IDLoc, true);
    case DK_ERRNZ:
      return parseDirectiveErrorIfe(IDLoc, false);
    case DK_RADIX:
      return parseDirectiveRadix(IDLoc);
    case DK_ECHO:
      return parseDirectiveEcho(IDLoc);
    case DK_HLL_IF:
    case DK_HLL_ELSEIF:
    case DK_HLL_ELSE:
    case DK_HLL_ENDIF:
    case DK_HLL_WHILE:
    case DK_HLL_ENDW:
    case DK_HLL_REPEAT:
    case DK_HLL_UNTIL:
    case DK_HLL_UNTILCXZ:
    case DK_HLL_BREAK:
    case DK_HLL_CONTINUE:
      return parseDirectiveHLL(DirKind, IDVal, IDLoc);
    }

    return Error(IDLoc, "unknown directive");
  }

  // We also check if this is allocating memory with user-defined type.
  auto IDIt = Structs.find(IDVal.lower());
  if (IDIt != Structs.end())
    return parseDirectiveStructValue(/*Structure=*/IDIt->getValue(), IDVal,
                                     IDLoc);
  if (auto RIt = Records.find(IDVal.lower()); RIt != Records.end())
    return parseDirectiveRecordValue(RIt->second, "", IDLoc);
  if (auto TIt = Typedefs.find(IDVal.lower());
      TIt != Typedefs.end() && TIt->second.Proto.empty()) {
    MasmType Type = TIt->second;
    return parseDirectiveTypedValue(Type, IDVal, "", IDLoc);
  }

  // Non-conditional Microsoft directives sometimes follow their first argument.
  const AsmToken nextTok = getTok();
  const StringRef nextVal = nextTok.getString();
  const SMLoc nextLoc = nextTok.getLoc();

  const AsmToken afterNextTok = peekTok();

  // There are several entities interested in parsing infix directives:
  //
  // 1. Asm parser extensions. For example, platform-specific parsers
  //    (like the ELF parser) register themselves as extensions.
  // 2. The generic directive parser implemented by this class. These are
  //    all the directives that behave in a target and platform independent
  //    manner, or at least have a default behavior that's shared between
  //    all targets and platforms.

  getTargetParser().flushPendingInstructions(getStreamer());

  // Special-case handling of structure-end directives at higher priority, since
  // ENDS is overloaded as a segment-end directive.
  if (nextVal.equals_insensitive("ends") && StructInProgress.size() == 1) {
    Lex();
    return parseDirectiveEnds(IDVal, IDLoc);
  }

  // First, check the extension directive map to see if any extension has
  // registered itself to parse this directive.
  std::pair<MCAsmParserExtension *, DirectiveHandler> Handler =
      ExtensionDirectiveMap.lookup(nextVal.lower());
  if (Handler.first) {
    Lex();
    Lexer.UnLex(ID);
    return (*Handler.second)(Handler.first, nextVal, nextLoc);
  }

  // If no one else is interested in this directive, it must be
  // generic and familiar to this class.
  DirKindIt = DirectiveKindMap.find(nextVal.lower());
  DirKind = (DirKindIt == DirectiveKindMap.end())
                ? DK_NO_DIRECTIVE
                : DirKindIt->getValue();
  // "mnemonic type PTR operand" is an instruction, not a data definition.
  const bool NextIsTypePtr = afterNextTok.is(AsmToken::Identifier) &&
                             afterNextTok.getString().equals_insensitive("ptr");
  if (NextIsTypePtr && DirKind != DK_TYPEDEF && DirKind != DK_LABEL &&
      DirKind != DK_EQU && DirKind != DK_ASSIGN && DirKind != DK_TEXTEQU)
    DirKind = DK_NO_DIRECTIVE;
  switch (DirKind) {
  default:
    break;
  case DK_ASSIGN:
  case DK_EQU:
    Lex();
    return parseDirectiveEquate(nextVal, IDVal, DirKind, IDLoc);
  case DK_TEXTEQU:
    // Text items expand text macros themselves; lexical expansion would
    // turn a macro function or text macro into plain tokens.
    Lex(DoNotExpandMacros);
    return parseDirectiveEquate(nextVal, IDVal, DirKind, IDLoc);
  case DK_CATSTR:
  case DK_SUBSTR:
  case DK_INSTR:
  case DK_SIZESTR:
    Lex(DoNotExpandMacros);
    return parseDirectiveStringFunction(nextVal, IDVal, DirKind, IDLoc);
  case DK_BYTE:
    if (afterNextTok.is(AsmToken::Identifier) &&
        afterNextTok.getString().equals_insensitive("ptr")) {
      // Size directive; part of an instruction.
      break;
    }
    [[fallthrough]];
  case DK_SBYTE:
  case DK_DB:
    Lex();
    return parseDirectiveNamedValue(nextVal, 1, IDVal, IDLoc);
  case DK_WORD:
    if (afterNextTok.is(AsmToken::Identifier) &&
        afterNextTok.getString().equals_insensitive("ptr")) {
      // Size directive; part of an instruction.
      break;
    }
    [[fallthrough]];
  case DK_SWORD:
  case DK_DW:
    Lex();
    return parseDirectiveNamedValue(nextVal, 2, IDVal, IDLoc);
  case DK_DWORD:
    if (afterNextTok.is(AsmToken::Identifier) &&
        afterNextTok.getString().equals_insensitive("ptr")) {
      // Size directive; part of an instruction.
      break;
    }
    [[fallthrough]];
  case DK_SDWORD:
  case DK_DD:
    Lex();
    return parseDirectiveNamedValue(nextVal, 4, IDVal, IDLoc);
  case DK_FWORD:
    if (afterNextTok.is(AsmToken::Identifier) &&
        afterNextTok.getString().equals_insensitive("ptr")) {
      // Size directive; part of an instruction.
      break;
    }
    [[fallthrough]];
  case DK_DF:
    Lex();
    return parseDirectiveNamedValue(nextVal, 6, IDVal, IDLoc);
  case DK_QWORD:
    if (afterNextTok.is(AsmToken::Identifier) &&
        afterNextTok.getString().equals_insensitive("ptr")) {
      // Size directive; part of an instruction.
      break;
    }
    [[fallthrough]];
  case DK_SQWORD:
  case DK_DQ:
    Lex();
    return parseDirectiveNamedValue(nextVal, 8, IDVal, IDLoc);
  case DK_REAL4:
    Lex();
    return parseDirectiveNamedRealValue(nextVal, APFloat::IEEEsingle(), 4,
                                        IDVal, IDLoc);
  case DK_REAL8:
    Lex();
    return parseDirectiveNamedRealValue(nextVal, APFloat::IEEEdouble(), 8,
                                        IDVal, IDLoc);
  case DK_REAL10:
    Lex();
    return parseDirectiveNamedRealValue(nextVal, APFloat::x87DoubleExtended(),
                                        10, IDVal, IDLoc);
  case DK_STRUCT:
  case DK_UNION:
    Lex();
    return parseDirectiveStruct(nextVal, DirKind, IDVal, IDLoc);
  case DK_ENDS:
    Lex();
    return parseDirectiveEnds(IDVal, IDLoc);
  case DK_MACRO:
    Lex();
    return parseDirectiveMacro(IDVal, IDLoc);
  case DK_TBYTE:
  case DK_MMWORD:
  case DK_OWORD:
  case DK_YMMWORD:
  case DK_ZMMWORD: {
    if (afterNextTok.is(AsmToken::Identifier) &&
        afterNextTok.getString().equals_insensitive("ptr"))
      break;
    unsigned Size = DirKind == DK_TBYTE     ? 10
                    : DirKind == DK_MMWORD  ? 8
                    : DirKind == DK_OWORD   ? 16
                    : DirKind == DK_YMMWORD ? 32
                                            : 64;
    Lex();
    return parseDirectiveNamedValue(nextVal, Size, IDVal, IDLoc);
  }
  case DK_TYPEDEF:
    Lex();
    return parseDirectiveTypedef(IDVal, IDLoc);
  case DK_RECORD:
    Lex();
    return parseDirectiveRecord(IDVal, IDLoc);
  case DK_LABEL:
    Lex();
    return parseDirectiveLabel(IDVal, IDLoc);
  case DK_PROC:
    Lex();
    return parseDirectiveProc(IDVal, IDLoc, nextVal);
  case DK_ENDP: {
    SMLoc DirLoc = getTok().getLoc();
    Lex();
    return parseDirectiveEndp(IDVal, IDLoc, nextVal, DirLoc);
  }
  case DK_PROTO:
    Lex();
    return parseDirectiveProto(IDVal, IDLoc);
  case DK_GROUP:
    // Segment groups have no meaning in flat COFF output.
    eatToEndOfStatement();
    return false;
  }

  // Data allocation with a TYPEDEF or RECORD type.
  if (auto RIt = Records.find(nextVal.lower());
      RIt != Records.end() && !NextIsTypePtr) {
    Lex();
    return parseDirectiveRecordValue(RIt->second, IDVal, IDLoc);
  }
  if (auto TIt = Typedefs.find(nextVal.lower());
      TIt != Typedefs.end() && TIt->second.Proto.empty() && !NextIsTypePtr) {
    MasmType Type = TIt->second;
    Lex();
    return parseDirectiveTypedValue(Type, nextVal, IDVal, IDLoc);
  }

  // Finally, we check if this is allocating a variable with user-defined type.
  auto NextIt = Structs.find(nextVal.lower());
  if (NextIt != Structs.end() && !NextIsTypePtr) {
    Lex();
    return parseDirectiveNamedStructValue(/*Structure=*/NextIt->getValue(),
                                          nextVal, nextLoc, IDVal);
  }

  // __asm _emit or __asm __emit
  if (ParsingMSInlineAsm && (IDVal == "_emit" || IDVal == "__emit" ||
                             IDVal == "_EMIT" || IDVal == "__EMIT"))
    return parseDirectiveMSEmit(IDLoc, Info, IDVal.size());

  // __asm align
  if (ParsingMSInlineAsm && (IDVal == "align" || IDVal == "ALIGN"))
    return parseDirectiveMSAlign(IDLoc, Info);

  if (ParsingMSInlineAsm && (IDVal == "even" || IDVal == "EVEN"))
    Info.AsmRewrites->emplace_back(AOK_EVEN, IDLoc, 4);
  if (checkForValidSection())
    return true;

  // RET inside a procedure with a generated prologue runs the epilogue.
  if (!ParsingMSInlineAsm && handleProcRet(IDVal, IDLoc))
    return false;

  // Canonicalize the opcode to lower case.
  std::string OpcodeStr = IDVal.lower();
  ParseInstructionInfo IInfo(Info.AsmRewrites);
  bool ParseHadError = getTargetParser().parseInstruction(IInfo, OpcodeStr, ID,
                                                          Info.ParsedOperands);
  Info.ParseError = ParseHadError;

  // Dump the parsed representation, if requested.
  if (getShowParsedOperands()) {
    SmallString<256> Str;
    raw_svector_ostream OS(Str);
    OS << "parsed instruction: [";
    for (unsigned i = 0; i != Info.ParsedOperands.size(); ++i) {
      if (i != 0)
        OS << ", ";
      Info.ParsedOperands[i]->print(OS, MAI);
    }
    OS << "]";

    printMessage(IDLoc, SourceMgr::DK_Note, OS.str());
  }

  // Fail even if ParseInstruction erroneously returns false.
  if (hasPendingError() || ParseHadError)
    return true;

  // If parsing succeeded, match the instruction.
  if (!ParseHadError) {
    if (CVLevel && !ParsingMSInlineAsm)
      cvBeforeInstruction(IDLoc);
    uint64_t ErrorInfo;
    if (getTargetParser().matchAndEmitInstruction(
            IDLoc, Info.Opcode, Info.ParsedOperands, Out, ErrorInfo,
            getTargetParser().isParsingMSInlineAsm()))
      return true;
    if (CVLevel && !ParsingMSInlineAsm)
      cvAfterInstruction();
  }
  return false;
}

// Parse and erase curly braces marking block start/end.
bool MasmParser::parseCurlyBlockScope(
    SmallVectorImpl<AsmRewrite> &AsmStrRewrites) {
  // Identify curly brace marking block start/end.
  if (Lexer.isNot(AsmToken::LCurly) && Lexer.isNot(AsmToken::RCurly))
    return false;

  SMLoc StartLoc = Lexer.getLoc();
  Lex(); // Eat the brace.
  if (Lexer.is(AsmToken::EndOfStatement))
    Lex(); // Eat EndOfStatement following the brace.

  // Erase the block start/end brace from the output asm string.
  AsmStrRewrites.emplace_back(AOK_Skip, StartLoc, Lexer.getLoc().getPointer() -
                                                  StartLoc.getPointer());
  return true;
}

/// parseCppHashLineFilenameComment as this:
///   ::= # number "filename"
bool MasmParser::parseCppHashLineFilenameComment(SMLoc L) {
  Lex(); // Eat the hash token.
  // Lexer only ever emits HashDirective if it fully formed if it's
  // done the checking already so this is an internal error.
  assert(getTok().is(AsmToken::Integer) &&
         "Lexing Cpp line comment: Expected Integer");
  int64_t LineNumber = getTok().getIntVal();
  Lex();
  assert(getTok().is(AsmToken::String) &&
         "Lexing Cpp line comment: Expected String");
  StringRef Filename = getTok().getString();
  Lex();

  // Get rid of the enclosing quotes.
  Filename = Filename.substr(1, Filename.size() - 2);

  // Save the SMLoc, Filename and LineNumber for later use by diagnostics
  // and possibly DWARF file info.
  CppHashInfo.Loc = L;
  CppHashInfo.Filename = Filename;
  CppHashInfo.LineNumber = LineNumber;
  CppHashInfo.Buf = CurBuffer;
  if (FirstCppHashFilename.empty())
    FirstCppHashFilename = Filename;
  return false;
}

/// will use the last parsed cpp hash line filename comment
/// for the Filename and LineNo if any in the diagnostic.
void MasmParser::DiagHandler(const SMDiagnostic &Diag, void *Context) {
  const MasmParser *Parser = static_cast<const MasmParser *>(Context);
  raw_ostream &OS = errs();

  const SourceMgr &DiagSrcMgr = *Diag.getSourceMgr();
  SMLoc DiagLoc = Diag.getLoc();
  unsigned DiagBuf = DiagSrcMgr.FindBufferContainingLoc(DiagLoc);
  unsigned CppHashBuf =
      Parser->SrcMgr.FindBufferContainingLoc(Parser->CppHashInfo.Loc);

  // Like SourceMgr::printMessage() we need to print the include stack if any
  // before printing the message.
  unsigned DiagCurBuffer = DiagSrcMgr.FindBufferContainingLoc(DiagLoc);
  if (!Parser->SavedDiagHandler && DiagCurBuffer &&
      DiagCurBuffer != DiagSrcMgr.getMainFileID()) {
    SMLoc ParentIncludeLoc = DiagSrcMgr.getParentIncludeLoc(DiagCurBuffer);
    DiagSrcMgr.PrintIncludeStack(ParentIncludeLoc, OS);
  }

  // If we have not parsed a cpp hash line filename comment or the source
  // manager changed or buffer changed (like in a nested include) then just
  // print the normal diagnostic using its Filename and LineNo.
  if (!Parser->CppHashInfo.LineNumber || &DiagSrcMgr != &Parser->SrcMgr ||
      DiagBuf != CppHashBuf) {
    if (Parser->SavedDiagHandler)
      Parser->SavedDiagHandler(Diag, Parser->SavedDiagContext);
    else
      Diag.print(nullptr, OS);
    return;
  }

  // Use the CppHashFilename and calculate a line number based on the
  // CppHashInfo.Loc and CppHashInfo.LineNumber relative to this Diag's SMLoc
  // for the diagnostic.
  const std::string &Filename = std::string(Parser->CppHashInfo.Filename);

  int DiagLocLineNo = DiagSrcMgr.FindLineNumber(DiagLoc, DiagBuf);
  int CppHashLocLineNo =
      Parser->SrcMgr.FindLineNumber(Parser->CppHashInfo.Loc, CppHashBuf);
  int LineNo =
      Parser->CppHashInfo.LineNumber - 1 + (DiagLocLineNo - CppHashLocLineNo);

  SMDiagnostic NewDiag(*Diag.getSourceMgr(), Diag.getLoc(), Filename, LineNo,
                       Diag.getColumnNo(), Diag.getKind(), Diag.getMessage(),
                       Diag.getLineContents(), Diag.getRanges());

  if (Parser->SavedDiagHandler)
    Parser->SavedDiagHandler(NewDiag, Parser->SavedDiagContext);
  else
    NewDiag.print(nullptr, OS);
}

// This is similar to the IsIdentifierChar function in AsmLexer.cpp, but does
// not accept '.'.
static bool isMacroParameterChar(char C) {
  return isAlnum(C) || C == '_' || C == '$' || C == '@' || C == '?';
}

bool MasmParser::expandMacro(raw_svector_ostream &OS, StringRef Body,
                             ArrayRef<MCAsmMacroParameter> Parameters,
                             ArrayRef<MCAsmMacroArgument> A,
                             const std::vector<std::string> &Locals, SMLoc L) {
  unsigned NParameters = Parameters.size();
  if (NParameters != A.size())
    return Error(L, "Wrong number of arguments");
  StringMap<std::string> LocalSymbols;
  std::string Name;
  Name.reserve(6);
  for (StringRef Local : Locals) {
    raw_string_ostream LocalName(Name);
    LocalName << "??"
              << format_hex_no_prefix(LocalCounter++, 4, /*Upper=*/true);
    LocalSymbols.insert({Local, Name});
    Name.clear();
  }

  std::optional<char> CurrentQuote;
  while (!Body.empty()) {
    // Scan for the next substitution.
    std::size_t End = Body.size(), Pos = 0;
    std::size_t IdentifierPos = End;
    for (; Pos != End; ++Pos) {
      // Find the next possible macro parameter, including preceding a '&'
      // inside quotes.
      if (Body[Pos] == '&')
        break;
      if (isMacroParameterChar(Body[Pos])) {
        if (!CurrentQuote)
          break;
        if (IdentifierPos == End)
          IdentifierPos = Pos;
      } else {
        IdentifierPos = End;
      }

      // Track quotation status
      if (!CurrentQuote) {
        if (Body[Pos] == '\'' || Body[Pos] == '"')
          CurrentQuote = Body[Pos];
      } else if (Body[Pos] == CurrentQuote) {
        if (Pos + 1 != End && Body[Pos + 1] == CurrentQuote) {
          // Escaped quote, and quotes aren't identifier chars; skip
          ++Pos;
          continue;
        } else {
          CurrentQuote.reset();
        }
      }
    }
    if (IdentifierPos != End) {
      // We've recognized an identifier before an apostrophe inside quotes;
      // check once to see if we can expand it.
      Pos = IdentifierPos;
      IdentifierPos = End;
    }

    // Add the prefix.
    OS << Body.slice(0, Pos);

    // Check if we reached the end.
    if (Pos == End)
      break;

    unsigned I = Pos;
    bool InitialAmpersand = (Body[I] == '&');
    if (InitialAmpersand) {
      ++I;
      ++Pos;
    }
    while (I < End && isMacroParameterChar(Body[I]))
      ++I;

    const char *Begin = Body.data() + Pos;
    StringRef Argument(Begin, I - Pos);
    const std::string ArgumentLower = Argument.lower();
    unsigned Index = 0;

    for (; Index < NParameters; ++Index)
      if (Parameters[Index].Name.equals_insensitive(ArgumentLower))
        break;

    if (Index == NParameters) {
      if (InitialAmpersand)
        OS << '&';
      auto it = LocalSymbols.find(ArgumentLower);
      if (it != LocalSymbols.end())
        OS << it->second;
      else
        OS << Argument;
      Pos = I;
    } else {
      for (const AsmToken &Token : A[Index]) {
        // In MASM, you can write '%expr'.
        // The prefix '%' evaluates the expression 'expr'
        // and uses the result as a string (e.g. replace %(1+2) with the
        // string "3").
        // Here, we identify the integer token which is the result of the
        // absolute expression evaluation and replace it with its string
        // representation.
        if (Token.getString().front() == '%' && Token.is(AsmToken::Integer))
          // Emit an integer value to the buffer.
          OS << Token.getIntVal();
        else
          OS << Token.getString();
      }

      Pos += Argument.size();
      if (Pos < End && Body[Pos] == '&') {
        ++Pos;
      }
    }
    // Update the scan point.
    Body = Body.substr(Pos);
  }

  return false;
}

bool MasmParser::parseMacroArgument(const MCAsmMacroParameter *MP,
                                    MCAsmMacroArgument &MA,
                                    AsmToken::TokenKind EndTok) {
  if (MP && MP->Vararg) {
    if (Lexer.isNot(EndTok)) {
      SmallVector<StringRef, 1> Str = parseStringRefsTo(EndTok);
      for (StringRef S : Str) {
        MA.emplace_back(AsmToken::String, S);
      }
    }
    return false;
  }

  SMLoc StrLoc = Lexer.getLoc(), EndLoc;
  if (Lexer.is(AsmToken::Less) && isAngleBracketString(StrLoc, EndLoc)) {
    const char *StrChar = StrLoc.getPointer() + 1;
    const char *EndChar = EndLoc.getPointer() - 1;
    jumpToLoc(EndLoc, CurBuffer, EndStatementAtEOFStack.back());
    /// Eat from '<' to '>'.
    Lex();
    MA.emplace_back(AsmToken::String, StringRef(StrChar, EndChar - StrChar));
    return false;
  }

  unsigned ParenLevel = 0;

  while (true) {
    if (Lexer.is(AsmToken::Eof) || Lexer.is(AsmToken::Equal))
      return TokError("unexpected token");

    if (ParenLevel == 0 && Lexer.is(AsmToken::Comma))
      break;

    // handleMacroEntry relies on not advancing the lexer here
    // to be able to fill in the remaining default parameter values
    if (Lexer.is(EndTok) && (EndTok != AsmToken::RParen || ParenLevel == 0))
      break;

    // Adjust the current parentheses level.
    if (Lexer.is(AsmToken::LParen))
      ++ParenLevel;
    else if (Lexer.is(AsmToken::RParen) && ParenLevel)
      --ParenLevel;

    // Append the token to the current argument list.
    MA.push_back(getTok());
    Lex();
  }

  if (ParenLevel != 0)
    return TokError("unbalanced parentheses in argument");

  if (MA.empty() && MP) {
    if (MP->Required) {
      return TokError("missing value for required parameter '" + MP->Name +
                      "'");
    } else {
      MA = MP->Value;
    }
  }
  return false;
}

// Parse the macro instantiation arguments.
bool MasmParser::parseMacroArguments(const MCAsmMacro *M,
                                     MCAsmMacroArguments &A,
                                     AsmToken::TokenKind EndTok) {
  const unsigned NParameters = M ? M->Parameters.size() : 0;
  bool NamedParametersFound = false;
  SmallVector<SMLoc, 4> FALocs;

  A.resize(NParameters);
  FALocs.resize(NParameters);

  // Parse two kinds of macro invocations:
  // - macros defined without any parameters accept an arbitrary number of them
  // - macros defined with parameters accept at most that many of them
  for (unsigned Parameter = 0; !NParameters || Parameter < NParameters;
       ++Parameter) {
    SMLoc IDLoc = Lexer.getLoc();
    MCAsmMacroParameter FA;

    if (Lexer.is(AsmToken::Identifier) && peekTok().is(AsmToken::Equal)) {
      if (parseIdentifier(FA.Name))
        return Error(IDLoc, "invalid argument identifier for formal argument");

      if (Lexer.isNot(AsmToken::Equal))
        return TokError("expected '=' after formal parameter identifier");

      Lex();

      NamedParametersFound = true;
    }

    if (NamedParametersFound && FA.Name.empty())
      return Error(IDLoc, "cannot mix positional and keyword arguments");

    unsigned PI = Parameter;
    if (!FA.Name.empty()) {
      assert(M && "expected macro to be defined");
      unsigned FAI = 0;
      for (FAI = 0; FAI < NParameters; ++FAI)
        if (M->Parameters[FAI].Name == FA.Name)
          break;

      if (FAI >= NParameters) {
        return Error(IDLoc, "parameter named '" + FA.Name +
                                "' does not exist for macro '" + M->Name + "'");
      }
      PI = FAI;
    }
    const MCAsmMacroParameter *MP = nullptr;
    if (M && PI < NParameters)
      MP = &M->Parameters[PI];

    SMLoc StrLoc = Lexer.getLoc();
    SMLoc EndLoc;
    if (Lexer.is(AsmToken::Percent)) {
      const MCExpr *AbsoluteExp;
      int64_t Value;
      /// Eat '%'.
      Lex();
      if (parseExpression(AbsoluteExp, EndLoc))
        return false;
      if (!AbsoluteExp->evaluateAsAbsolute(Value,
                                           getStreamer().getAssemblerPtr()))
        return Error(StrLoc, "expected absolute expression");
      const char *StrChar = StrLoc.getPointer();
      const char *EndChar = EndLoc.getPointer();
      AsmToken newToken(AsmToken::Integer,
                        StringRef(StrChar, EndChar - StrChar), Value);
      FA.Value.push_back(newToken);
    } else if (parseMacroArgument(MP, FA.Value, EndTok)) {
      if (M)
        return addErrorSuffix(" in '" + M->Name + "' macro");
      else
        return true;
    }

    if (!FA.Value.empty()) {
      if (A.size() <= PI)
        A.resize(PI + 1);
      A[PI] = FA.Value;

      if (FALocs.size() <= PI)
        FALocs.resize(PI + 1);

      FALocs[PI] = Lexer.getLoc();
    }

    // At the end of the statement, fill in remaining arguments that have
    // default values. If there aren't any, then the next argument is
    // required but missing
    if (Lexer.is(EndTok)) {
      bool Failure = false;
      for (unsigned FAI = 0; FAI < NParameters; ++FAI) {
        if (A[FAI].empty()) {
          if (M->Parameters[FAI].Required) {
            Error(FALocs[FAI].isValid() ? FALocs[FAI] : Lexer.getLoc(),
                  "missing value for required parameter "
                  "'" +
                      M->Parameters[FAI].Name + "' in macro '" + M->Name + "'");
            Failure = true;
          }

          if (!M->Parameters[FAI].Value.empty())
            A[FAI] = M->Parameters[FAI].Value;
        }
      }
      return Failure;
    }

    if (Lexer.is(AsmToken::Comma))
      Lex();
  }

  return TokError("too many positional arguments");
}

bool MasmParser::handleMacroEntry(const MCAsmMacro *M, SMLoc NameLoc,
                                  AsmToken::TokenKind ArgumentEndTok) {
  // Arbitrarily limit macro nesting depth (default matches 'as'). We can
  // eliminate this, although we should protect against infinite loops.
  unsigned MaxNestingDepth = AsmMacroMaxNestingDepth;
  if (ActiveMacros.size() == MaxNestingDepth) {
    std::ostringstream MaxNestingDepthError;
    MaxNestingDepthError << "macros cannot be nested more than "
                         << MaxNestingDepth << " levels deep."
                         << " Use -asm-macro-max-nesting-depth to increase "
                            "this limit.";
    return TokError(MaxNestingDepthError.str());
  }

  MCAsmMacroArguments A;
  if (parseMacroArguments(M, A, ArgumentEndTok) || parseToken(ArgumentEndTok))
    return true;

  // Macro instantiation is lexical, unfortunately. We construct a new buffer
  // to hold the macro body with substitutions.
  SmallString<256> Buf;
  StringRef Body = M->Body;
  raw_svector_ostream OS(Buf);

  if (expandMacro(OS, Body, M->Parameters, A, M->Locals, getTok().getLoc()))
    return true;

  // We include the endm in the buffer as our cue to exit the macro
  // instantiation.
  OS << "endm\n";

  std::unique_ptr<MemoryBuffer> Instantiation =
      MemoryBuffer::getMemBufferCopy(OS.str(), "<instantiation>");

  // Create the macro instantiation object and add to the current macro
  // instantiation stack.
  MacroInstantiation *MI = new MacroInstantiation{
      NameLoc, CurBuffer, getTok().getLoc(), TheCondStack.size()};
  ActiveMacros.push_back(MI);

  ++NumOfMacroInstantiations;

  // Jump to the macro instantiation and prime the lexer.
  CurBuffer = SrcMgr.AddNewSourceBuffer(std::move(Instantiation), SMLoc());
  Lexer.setBuffer(SrcMgr.getMemoryBuffer(CurBuffer)->getBuffer());
  EndStatementAtEOFStack.push_back(true);
  Lex();

  return false;
}

void MasmParser::handleMacroExit() {
  // Jump to the token we should return to, and consume it.
  EndStatementAtEOFStack.pop_back();
  jumpToLoc(ActiveMacros.back()->ExitLoc, ActiveMacros.back()->ExitBuffer,
            EndStatementAtEOFStack.back());
  Lex();

  // Pop the instantiation entry.
  delete ActiveMacros.back();
  ActiveMacros.pop_back();
}

bool MasmParser::handleMacroInvocation(const MCAsmMacro *M, SMLoc NameLoc) {
  if (!M->IsFunction)
    return Error(NameLoc, "cannot invoke macro procedure as function");

  if (parseToken(AsmToken::LParen, "invoking macro function '" + M->Name +
                                       "' requires arguments in parentheses") ||
      handleMacroEntry(M, NameLoc, AsmToken::RParen))
    return true;

  // Parse all statements in the macro, retrieving the exit value when it ends.
  std::string ExitValue;
  SmallVector<AsmRewrite, 4> AsmStrRewrites;
  while (Lexer.isNot(AsmToken::Eof)) {
    ParseStatementInfo Info(&AsmStrRewrites);
    bool HasError = parseStatement(Info, nullptr);

    if (!HasError && Info.ExitValue) {
      ExitValue = std::move(*Info.ExitValue);
      break;
    }

    // If we have a Lexer Error we are on an Error Token. Load in Lexer Error
    // for printing ErrMsg via Lex() only if no (presumably better) parser error
    // exists.
    if (HasError && !hasPendingError() && Lexer.getTok().is(AsmToken::Error))
      Lex();

    // parseStatement returned true so may need to emit an error.
    printPendingErrors();

    // Skipping to the next line if needed.
    if (HasError && !getLexer().justConsumedEOL())
      eatToEndOfStatement();
  }

  // Exit values may require lexing, unfortunately. We construct a new buffer to
  // hold the exit value.
  std::unique_ptr<MemoryBuffer> MacroValue =
      MemoryBuffer::getMemBufferCopy(ExitValue, "<macro-value>");

  // Jump from this location to the instantiated exit value, and prime the
  // lexer.
  CurBuffer = SrcMgr.AddNewSourceBuffer(std::move(MacroValue), Lexer.getLoc());
  Lexer.setBuffer(SrcMgr.getMemoryBuffer(CurBuffer)->getBuffer(), nullptr,
                  /*EndStatementAtEOF=*/false);
  EndStatementAtEOFStack.push_back(false);
  Lex();

  return false;
}

/// parseIdentifier:
///   ::= identifier
///   ::= string
bool MasmParser::parseIdentifier(StringRef &Res,
                                 IdentifierPositionKind Position) {
  // The assembler has relaxed rules for accepting identifiers, in particular we
  // allow things like '.globl $foo' and '.def @feat.00', which would normally
  // be separate tokens. At this level, we have already lexed so we cannot
  // (currently) handle this as a context dependent token, instead we detect
  // adjacent tokens and return the combined identifier.
  if (Lexer.is(AsmToken::Dollar) || Lexer.is(AsmToken::At)) {
    SMLoc PrefixLoc = getLexer().getLoc();

    // Consume the prefix character, and check for a following identifier.

    AsmToken nextTok = peekTok(false);

    if (nextTok.isNot(AsmToken::Identifier))
      return true;

    // We have a '$' or '@' followed by an identifier, make sure they are adjacent.
    if (PrefixLoc.getPointer() + 1 != nextTok.getLoc().getPointer())
      return true;

    // eat $ or @
    Lexer.Lex(); // Lexer's Lex guarantees consecutive token.
    // Construct the joined identifier and consume the token.
    Res =
        StringRef(PrefixLoc.getPointer(), getTok().getIdentifier().size() + 1);
    Lex(); // Parser Lex to maintain invariants.
    return false;
  }

  if (Lexer.isNot(AsmToken::Identifier) && Lexer.isNot(AsmToken::String))
    return true;

  Res = getTok().getIdentifier();

  // Consume the identifier token - but if parsing certain directives, avoid
  // lexical expansion of the next token.
  ExpandKind ExpandNextToken = ExpandMacros;
  if (Position == StartOfStatement &&
      StringSwitch<bool>(Res)
          .CaseLower("echo", true)
          .CasesLower({"ifdef", "ifndef", "elseifdef", "elseifndef"}, true)
          .Default(false)) {
    ExpandNextToken = DoNotExpandMacros;
  }
  Lex(ExpandNextToken);

  return false;
}

/// parseDirectiveEquate:
///  ::= name "=" expression
///    | name "equ" expression    (not redefinable)
///    | name "equ" text-list
///    | name "textequ" text-list (redefinability unspecified)
bool MasmParser::parseDirectiveEquate(StringRef IDVal, StringRef Name,
                                      DirectiveKind DirKind, SMLoc NameLoc) {
  auto BuiltinIt = BuiltinSymbolMap.find(Name.lower());
  if (BuiltinIt != BuiltinSymbolMap.end())
    return Error(NameLoc, "cannot redefine a built-in symbol");

  Variable &Var = Variables[Name.lower()];
  if (Var.Name.empty()) {
    Var.Name = Name;
  }

  SMLoc StartLoc = Lexer.getLoc();
  // "name EQU THIS type" defines a label of that type at the current
  // location.
  if ((DirKind == DK_EQU || DirKind == DK_ASSIGN) &&
      getTok().is(AsmToken::Identifier) &&
      getTok().getString().equals_insensitive("this")) {
    Lex();
    MasmType Type;
    StringRef Spelled;
    if (checkForValidSection() || parseTypeSpec(Type, Spelled) || parseEOL())
      return addErrorSuffix(" in '" + Twine(IDVal) + "' directive");
    Variables.erase(Name.lower());
    MCSymbol *Sym = getContext().parseSymbol(Name);
    getStreamer().emitLabel(Sym, NameLoc);
    AsmTypeInfo Info;
    Info.Name = NameSaver.save(Type.Name);
    Info.Size = Info.ElementSize = Type.Size;
    Info.Length = 1;
    KnownType[Name.lower()] = Info;
    return false;
  }
  if (DirKind == DK_EQU || DirKind == DK_TEXTEQU) {
    // "equ" and "textequ" both allow text expressions.
    std::string Value;
    std::string TextItem;
    if (!parseTextItem(TextItem)) {
      Value += TextItem;

      // Accept a text-list, not just one text-item.
      auto parseItem = [&]() -> bool {
        if (parseTextItem(TextItem))
          return TokError("expected text item");
        Value += TextItem;
        return false;
      };
      while (parseTextListComma())
        if (parseItem())
          return addErrorSuffix(" in '" + Twine(IDVal) + "' directive");

      if (!Var.IsText || Var.TextValue != Value) {
        switch (Var.Redefinable) {
        case Variable::NOT_REDEFINABLE:
          return Error(getTok().getLoc(), "invalid variable redefinition");
        case Variable::WARN_ON_REDEFINITION:
          if (Warning(NameLoc, "redefining '" + Name +
                                   "', already defined on the command line")) {
            return true;
          }
          break;
        default:
          break;
        }
      }
      Var.IsText = true;
      Var.TextValue = Value;
      Var.Redefinable = Variable::REDEFINABLE;

      return false;
    }
  }
  if (DirKind == DK_TEXTEQU)
    return TokError("expected <text> in '" + Twine(IDVal) + "' directive");

  // Parse as expression assignment.
  const MCExpr *Expr;
  SMLoc EndLoc;
  if (parseExpression(Expr, EndLoc))
    return addErrorSuffix(" in '" + Twine(IDVal) + "' directive");
  StringRef ExprAsString = StringRef(
      StartLoc.getPointer(), EndLoc.getPointer() - StartLoc.getPointer());

  int64_t Value;
  if (!Expr->evaluateAsAbsolute(Value, getStreamer().getAssemblerPtr())) {
    if (DirKind == DK_ASSIGN)
      return Error(
          StartLoc,
          "expected absolute expression; not all symbols have known values",
          {StartLoc, EndLoc});

    // Not an absolute expression; define as a text replacement.
    if (!Var.IsText || Var.TextValue != ExprAsString) {
      switch (Var.Redefinable) {
      case Variable::NOT_REDEFINABLE:
        return Error(getTok().getLoc(), "invalid variable redefinition");
      case Variable::WARN_ON_REDEFINITION:
        if (Warning(NameLoc, "redefining '" + Name +
                                 "', already defined on the command line")) {
          return true;
        }
        break;
      default:
        break;
      }
    }

    Var.IsText = true;
    Var.TextValue = ExprAsString.str();
    Var.Redefinable = Variable::REDEFINABLE;

    return false;
  }

  auto *Sym = static_cast<MCSymbolCOFF *>(getContext().parseSymbol(Var.Name));
  const MCConstantExpr *PrevValue =
      Sym->isVariable()
          ? dyn_cast_or_null<MCConstantExpr>(Sym->getVariableValue())
          : nullptr;
  if (Var.IsText || !PrevValue || PrevValue->getValue() != Value) {
    switch (Var.Redefinable) {
    case Variable::NOT_REDEFINABLE:
      return Error(getTok().getLoc(), "invalid variable redefinition");
    case Variable::WARN_ON_REDEFINITION:
      if (Warning(NameLoc, "redefining '" + Name +
                               "', already defined on the command line")) {
        return true;
      }
      break;
    default:
      break;
    }
  }

  Var.IsText = false;
  Var.TextValue.clear();
  Var.Redefinable = (DirKind == DK_ASSIGN) ? Variable::REDEFINABLE
                                           : Variable::NOT_REDEFINABLE;

  Sym->setRedefinable(Var.Redefinable != Variable::NOT_REDEFINABLE);
  Sym->setVariableValue(Expr);
  Sym->setExternal(false);

  return false;
}

bool MasmParser::parseEscapedString(std::string &Data) {
  if (check(getTok().isNot(AsmToken::String), "expected string"))
    return true;

  Data = "";
  char Quote = getTok().getString().front();
  StringRef Str = getTok().getStringContents();
  Data.reserve(Str.size());
  for (size_t i = 0, e = Str.size(); i != e; ++i) {
    Data.push_back(Str[i]);
    if (Str[i] == Quote) {
      // MASM treats doubled delimiting quotes as an escaped delimiting quote.
      // If we're escaping the string's trailing delimiter, we're definitely
      // missing a quotation mark.
      if (i + 1 == Str.size())
        return Error(getTok().getLoc(), "missing quotation mark in string");
      if (Str[i + 1] == Quote)
        ++i;
    }
  }

  Lex();
  return false;
}

bool MasmParser::parseAngleBracketString(std::string &Data) {
  SMLoc EndLoc, StartLoc = getTok().getLoc();
  if (isAngleBracketString(StartLoc, EndLoc)) {
    const char *StartChar = StartLoc.getPointer() + 1;
    const char *EndChar = EndLoc.getPointer() - 1;
    jumpToLoc(EndLoc, CurBuffer, EndStatementAtEOFStack.back());
    // Eat from '<' to '>'.
    Lex();

    Data = angleBracketString(StringRef(StartChar, EndChar - StartChar));
    return false;
  }
  return true;
}

/// textItem ::= textLiteral | textMacroID | % constExpr
bool MasmParser::parseTextItem(std::string &Data) {
  switch (getTok().getKind()) {
  default:
    return true;
  case AsmToken::Percent: {
    int64_t Res;
    if (parseToken(AsmToken::Percent) || parseAbsoluteExpression(Res))
      return true;
    Data = std::to_string(Res);
    return false;
  }
  case AsmToken::Less:
  case AsmToken::LessEqual:
  case AsmToken::LessLess:
  case AsmToken::LessGreater:
    return parseAngleBracketString(Data);
  case AsmToken::Identifier: {
    // This must be a text macro; we need to expand it accordingly.
    StringRef ID;
    SMLoc StartLoc = getTok().getLoc();
    if (parseIdentifier(ID))
      return true;
    Data = ID.str();

    bool Expanded = false;
    while (true) {
      // Try to resolve as a built-in text macro
      auto BuiltinIt = BuiltinSymbolMap.find(ID.lower());
      if (BuiltinIt != BuiltinSymbolMap.end()) {
        std::optional<std::string> BuiltinText =
            evaluateBuiltinTextMacro(BuiltinIt->getValue(), StartLoc);
        if (!BuiltinText) {
          // Not a text macro; break without substituting
          break;
        }
        Data = std::move(*BuiltinText);
        ID = StringRef(Data);
        Expanded = true;
        continue;
      }

      // Try to resolve as a built-in macro function
      auto BuiltinFuncIt = BuiltinFunctionMap.find(ID.lower());
      if (BuiltinFuncIt != BuiltinFunctionMap.end()) {
        Data.clear();
        if (evaluateBuiltinMacroFunction(BuiltinFuncIt->getValue(), ID, Data)) {
          return true;
        }
        ID = StringRef(Data);
        Expanded = true;
        continue;
      }

      // Try to resolve as a variable text macro
      auto VarIt = Variables.find(ID.lower());
      if (VarIt != Variables.end()) {
        const Variable &Var = VarIt->getValue();
        if (!Var.IsText) {
          // Not a text macro; break without substituting
          break;
        }
        Data = Var.TextValue;
        ID = StringRef(Data);
        Expanded = true;
        continue;
      }

      break;
    }

    if (!Expanded) {
      // Not a text macro; not usable in TextItem context. Since we haven't used
      // the token, put it back for better error recovery.
      getLexer().UnLex(AsmToken(AsmToken::Identifier, ID));
      return true;
    }
    return false;
  }
  }
  llvm_unreachable("unhandled token kind");
}

/// parseDirectiveAscii:
///   ::= ( .ascii | .asciz | .string ) [ "string" ( , "string" )* ]
bool MasmParser::parseDirectiveAscii(StringRef IDVal, bool ZeroTerminated) {
  auto parseOp = [&]() -> bool {
    std::string Data;
    if (checkForValidSection() || parseEscapedString(Data))
      return true;
    getStreamer().emitBytes(Data);
    if (ZeroTerminated)
      getStreamer().emitBytes(StringRef("\0", 1));
    return false;
  };

  if (parseMany(parseOp))
    return addErrorSuffix(" in '" + Twine(IDVal) + "' directive");
  return false;
}

bool MasmParser::emitIntValue(const MCExpr *Value, unsigned Size) {
  // Special case constant expressions to match code generator.
  if (const MCConstantExpr *MCE = dyn_cast<MCConstantExpr>(Value)) {
    int64_t IntValue = MCE->getValue();
    if (Size > 8) {
      // TBYTE, OWORD, ...: sign-extend the 64-bit value.
      getStreamer().emitIntValue(IntValue, 8);
      getStreamer().emitFill(Size - 8, IntValue < 0 ? 0xff : 0);
      return false;
    }
    if (!isUIntN(8 * Size, IntValue) && !isIntN(8 * Size, IntValue))
      return Error(MCE->getLoc(), "out of range literal value");
    getStreamer().emitIntValue(IntValue, Size);
  } else {
    const MCSymbolRefExpr *MSE = dyn_cast<MCSymbolRefExpr>(Value);
    if (MSE && MSE->getSymbol().getName() == "?") {
      // ? initializer; treat as 0.
      getStreamer().emitFill(Size, 0);
    } else if (Size > 8) {
      getStreamer().emitValue(Value, 8, Value->getLoc());
      getStreamer().emitFill(Size - 8, 0);
    } else {
      getStreamer().emitValue(Value, Size, Value->getLoc());
    }
  }
  return false;
}

bool MasmParser::parseScalarInitializer(unsigned Size,
                                        SmallVectorImpl<const MCExpr *> &Values,
                                        unsigned StringPadLength) {
  if (Size == 1 && getTok().is(AsmToken::String)) {
    std::string Value;
    if (parseEscapedString(Value))
      return true;
    // Treat each character as an initializer.
    for (const unsigned char CharVal : Value)
      Values.push_back(MCConstantExpr::create(CharVal, getContext()));

    // Pad the string with spaces to the specified length.
    for (size_t i = Value.size(); i < StringPadLength; ++i)
      Values.push_back(MCConstantExpr::create(' ', getContext()));
  } else {
    const MCExpr *Value;
    if (parseExpression(Value))
      return true;
    if (getTok().is(AsmToken::Identifier) &&
        getTok().getString().equals_insensitive("dup")) {
      Lex(); // Eat 'dup'.
      const MCConstantExpr *MCE = dyn_cast<MCConstantExpr>(Value);
      if (!MCE)
        return Error(Value->getLoc(),
                     "cannot repeat value a non-constant number of times");
      const int64_t Repetitions = MCE->getValue();
      if (Repetitions < 0)
        return Error(Value->getLoc(),
                     "cannot repeat value a negative number of times");

      SmallVector<const MCExpr *, 1> DuplicatedValues;
      if (parseToken(AsmToken::LParen,
                     "parentheses required for 'dup' contents") ||
          parseScalarInstList(Size, DuplicatedValues) || parseRParen())
        return true;

      for (int i = 0; i < Repetitions; ++i)
        Values.append(DuplicatedValues.begin(), DuplicatedValues.end());
    } else {
      Values.push_back(Value);
    }
  }
  return false;
}

bool MasmParser::parseScalarInstList(unsigned Size,
                                     SmallVectorImpl<const MCExpr *> &Values,
                                     const AsmToken::TokenKind EndToken) {
  while (getTok().isNot(EndToken) &&
         (EndToken != AsmToken::Greater ||
          getTok().isNot(AsmToken::GreaterGreater))) {
    parseScalarInitializer(Size, Values);

    // If we see a comma, continue, and allow line continuation.
    if (!parseOptionalToken(AsmToken::Comma))
      break;
    parseOptionalToken(AsmToken::EndOfStatement);
  }
  return false;
}

bool MasmParser::emitIntegralValues(unsigned Size, unsigned *Count) {
  SmallVector<const MCExpr *, 1> Values;
  if (checkForValidSection() || parseScalarInstList(Size, Values))
    return true;

  for (const auto *Value : Values) {
    emitIntValue(Value, Size);
  }
  if (Count)
    *Count = Values.size();
  return false;
}

// Add a field to the current structure.
bool MasmParser::addIntegralField(StringRef Name, unsigned Size,
                                  StringRef TypeName) {
  StructInfo &Struct = StructInProgress.back();
  FieldInfo &Field = Struct.addField(Name, FT_INTEGRAL, Size);
  IntFieldInfo &IntInfo = Field.Contents.IntInfo;
  Field.TypeName = TypeName.lower();

  Field.Type = Size;

  if (parseScalarInstList(Size, IntInfo.Values))
    return true;

  Field.SizeOf = Field.Type * IntInfo.Values.size();
  Field.LengthOf = IntInfo.Values.size();
  const unsigned FieldEnd = Field.Offset + Field.SizeOf;
  if (!Struct.IsUnion) {
    Struct.NextOffset = FieldEnd;
  }
  Struct.Size = std::max(Struct.Size, FieldEnd);
  return false;
}

/// parseDirectiveValue
///  ::= (byte | word | ... ) [ expression (, expression)* ]
bool MasmParser::parseDirectiveValue(StringRef IDVal, unsigned Size) {
  if (StructInProgress.empty()) {
    // Initialize data value.
    if (emitIntegralValues(Size))
      return addErrorSuffix(" in '" + Twine(IDVal) + "' directive");
  } else if (addIntegralField("", Size, IDVal)) {
    return addErrorSuffix(" in '" + Twine(IDVal) + "' directive");
  }

  return false;
}

/// parseDirectiveNamedValue
///  ::= name (byte | word | ... ) [ expression (, expression)* ]
bool MasmParser::parseDirectiveNamedValue(StringRef TypeName, unsigned Size,
                                          StringRef Name, SMLoc NameLoc) {
  if (StructInProgress.empty()) {
    // Initialize named data value.
    MCSymbol *Sym = getContext().parseSymbol(Name);
    getStreamer().emitLabel(Sym);
    unsigned Count;
    if (emitIntegralValues(Size, &Count))
      return addErrorSuffix(" in '" + Twine(TypeName) + "' directive");

    AsmTypeInfo Type;
    Type.Name = TypeName;
    Type.Size = Size * Count;
    Type.ElementSize = Size;
    Type.Length = Count;
    KnownType[Name.lower()] = Type;
  } else if (addIntegralField(Name, Size, TypeName)) {
    return addErrorSuffix(" in '" + Twine(TypeName) + "' directive");
  }

  return false;
}

bool MasmParser::parseRealValue(const fltSemantics &Semantics, APInt &Res) {
  // We don't truly support arithmetic on floating point expressions, so we
  // have to manually parse unary prefixes.
  bool IsNeg = false;
  SMLoc SignLoc;
  if (getLexer().is(AsmToken::Minus)) {
    SignLoc = getLexer().getLoc();
    Lexer.Lex();
    IsNeg = true;
  } else if (getLexer().is(AsmToken::Plus)) {
    SignLoc = getLexer().getLoc();
    Lexer.Lex();
  }

  if (Lexer.is(AsmToken::Error))
    return TokError(Lexer.getErr());
  if (Lexer.isNot(AsmToken::Integer) && Lexer.isNot(AsmToken::Real) &&
      Lexer.isNot(AsmToken::Identifier))
    return TokError("unexpected token in directive");

  // Convert to an APFloat.
  APFloat Value(Semantics);
  StringRef IDVal = getTok().getString();
  if (getLexer().is(AsmToken::Identifier)) {
    if (IDVal.equals_insensitive("infinity") || IDVal.equals_insensitive("inf"))
      Value = APFloat::getInf(Semantics);
    else if (IDVal.equals_insensitive("nan"))
      Value = APFloat::getNaN(Semantics, false, ~0);
    else if (IDVal.equals_insensitive("?"))
      Value = APFloat::getZero(Semantics);
    else
      return TokError("invalid floating point literal");
  } else if (IDVal.consume_back("r") || IDVal.consume_back("R")) {
    // MASM hexadecimal floating-point literal; no APFloat conversion needed.
    // To match ML64.exe, ignore the initial sign.
    unsigned SizeInBits = Value.getSizeInBits(Semantics);
    if (SizeInBits != (IDVal.size() << 2))
      return TokError("invalid floating point literal");

    // Consume the numeric token.
    Lex();

    Res = APInt(SizeInBits, IDVal, 16);
    if (SignLoc.isValid())
      return Warning(SignLoc, "MASM-style hex floats ignore explicit sign");
    return false;
  } else if (errorToBool(
                 Value.convertFromString(IDVal, APFloat::rmNearestTiesToEven)
                     .takeError())) {
    return TokError("invalid floating point literal");
  }
  if (IsNeg)
    Value.changeSign();

  // Consume the numeric token.
  Lex();

  Res = Value.bitcastToAPInt();

  return false;
}

bool MasmParser::parseRealInstList(const fltSemantics &Semantics,
                                   SmallVectorImpl<APInt> &ValuesAsInt,
                                   const AsmToken::TokenKind EndToken) {
  while (getTok().isNot(EndToken) ||
         (EndToken == AsmToken::Greater &&
          getTok().isNot(AsmToken::GreaterGreater))) {
    const AsmToken NextTok = peekTok();
    if (NextTok.is(AsmToken::Identifier) &&
        NextTok.getString().equals_insensitive("dup")) {
      const MCExpr *Value;
      if (parseExpression(Value) || parseToken(AsmToken::Identifier))
        return true;
      const MCConstantExpr *MCE = dyn_cast<MCConstantExpr>(Value);
      if (!MCE)
        return Error(Value->getLoc(),
                     "cannot repeat value a non-constant number of times");
      const int64_t Repetitions = MCE->getValue();
      if (Repetitions < 0)
        return Error(Value->getLoc(),
                     "cannot repeat value a negative number of times");

      SmallVector<APInt, 1> DuplicatedValues;
      if (parseToken(AsmToken::LParen,
                     "parentheses required for 'dup' contents") ||
          parseRealInstList(Semantics, DuplicatedValues) || parseRParen())
        return true;

      for (int i = 0; i < Repetitions; ++i)
        ValuesAsInt.append(DuplicatedValues.begin(), DuplicatedValues.end());
    } else {
      APInt AsInt;
      if (parseRealValue(Semantics, AsInt))
        return true;
      ValuesAsInt.push_back(AsInt);
    }

    // Continue if we see a comma. (Also, allow line continuation.)
    if (!parseOptionalToken(AsmToken::Comma))
      break;
    parseOptionalToken(AsmToken::EndOfStatement);
  }

  return false;
}

// Initialize real data values.
bool MasmParser::emitRealValues(const fltSemantics &Semantics,
                                unsigned *Count) {
  if (checkForValidSection())
    return true;

  SmallVector<APInt, 1> ValuesAsInt;
  if (parseRealInstList(Semantics, ValuesAsInt))
    return true;

  for (const APInt &AsInt : ValuesAsInt) {
    getStreamer().emitIntValue(AsInt);
  }
  if (Count)
    *Count = ValuesAsInt.size();
  return false;
}

// Add a real field to the current struct.
bool MasmParser::addRealField(StringRef Name, const fltSemantics &Semantics,
                              size_t Size) {
  StructInfo &Struct = StructInProgress.back();
  FieldInfo &Field = Struct.addField(Name, FT_REAL, Size);
  RealFieldInfo &RealInfo = Field.Contents.RealInfo;

  Field.SizeOf = 0;

  if (parseRealInstList(Semantics, RealInfo.AsIntValues))
    return true;

  Field.Type = RealInfo.AsIntValues.back().getBitWidth() / 8;
  Field.LengthOf = RealInfo.AsIntValues.size();
  Field.SizeOf = Field.Type * Field.LengthOf;

  const unsigned FieldEnd = Field.Offset + Field.SizeOf;
  if (!Struct.IsUnion) {
    Struct.NextOffset = FieldEnd;
  }
  Struct.Size = std::max(Struct.Size, FieldEnd);
  return false;
}

/// parseDirectiveRealValue
///  ::= (real4 | real8 | real10) [ expression (, expression)* ]
bool MasmParser::parseDirectiveRealValue(StringRef IDVal,
                                         const fltSemantics &Semantics,
                                         size_t Size) {
  if (StructInProgress.empty()) {
    // Initialize data value.
    if (emitRealValues(Semantics))
      return addErrorSuffix(" in '" + Twine(IDVal) + "' directive");
  } else if (addRealField("", Semantics, Size)) {
    return addErrorSuffix(" in '" + Twine(IDVal) + "' directive");
  }
  return false;
}

/// parseDirectiveNamedRealValue
///  ::= name (real4 | real8 | real10) [ expression (, expression)* ]
bool MasmParser::parseDirectiveNamedRealValue(StringRef TypeName,
                                              const fltSemantics &Semantics,
                                              unsigned Size, StringRef Name,
                                              SMLoc NameLoc) {
  if (StructInProgress.empty()) {
    // Initialize named data value.
    MCSymbol *Sym = getContext().parseSymbol(Name);
    getStreamer().emitLabel(Sym);
    unsigned Count;
    if (emitRealValues(Semantics, &Count))
      return addErrorSuffix(" in '" + TypeName + "' directive");

    AsmTypeInfo Type;
    Type.Name = TypeName;
    Type.Size = Size * Count;
    Type.ElementSize = Size;
    Type.Length = Count;
    KnownType[Name.lower()] = Type;
  } else if (addRealField(Name, Semantics, Size)) {
    return addErrorSuffix(" in '" + TypeName + "' directive");
  }
  return false;
}

bool MasmParser::parseOptionalAngleBracketOpen() {
  const AsmToken Tok = getTok();
  if (parseOptionalToken(AsmToken::LessLess)) {
    AngleBracketDepth++;
    Lexer.UnLex(AsmToken(AsmToken::Less, Tok.getString().substr(1)));
    return true;
  } else if (parseOptionalToken(AsmToken::LessGreater)) {
    AngleBracketDepth++;
    Lexer.UnLex(AsmToken(AsmToken::Greater, Tok.getString().substr(1)));
    return true;
  } else if (parseOptionalToken(AsmToken::Less)) {
    AngleBracketDepth++;
    return true;
  }

  return false;
}

bool MasmParser::parseAngleBracketClose(const Twine &Msg) {
  const AsmToken Tok = getTok();
  if (parseOptionalToken(AsmToken::GreaterGreater)) {
    Lexer.UnLex(AsmToken(AsmToken::Greater, Tok.getString().substr(1)));
  } else if (parseToken(AsmToken::Greater, Msg)) {
    return true;
  }
  AngleBracketDepth--;
  return false;
}

bool MasmParser::parseFieldInitializer(const FieldInfo &Field,
                                       const IntFieldInfo &Contents,
                                       FieldInitializer &Initializer) {
  SMLoc Loc = getTok().getLoc();

  SmallVector<const MCExpr *, 1> Values;
  if (parseOptionalToken(AsmToken::LCurly)) {
    if (Field.LengthOf == 1 && Field.Type > 1)
      return Error(Loc, "Cannot initialize scalar field with array value");
    if (parseScalarInstList(Field.Type, Values, AsmToken::RCurly) ||
        parseToken(AsmToken::RCurly))
      return true;
  } else if (parseOptionalAngleBracketOpen()) {
    if (Field.LengthOf == 1 && Field.Type > 1)
      return Error(Loc, "Cannot initialize scalar field with array value");
    if (parseScalarInstList(Field.Type, Values, AsmToken::Greater) ||
        parseAngleBracketClose())
      return true;
  } else if (Field.LengthOf > 1 && Field.Type > 1) {
    return Error(Loc, "Cannot initialize array field with scalar value");
  } else if (parseScalarInitializer(Field.Type, Values,
                                    /*StringPadLength=*/Field.LengthOf)) {
    return true;
  }

  if (Values.size() > Field.LengthOf) {
    return Error(Loc, "Initializer too long for field; expected at most " +
                          std::to_string(Field.LengthOf) + " elements, got " +
                          std::to_string(Values.size()));
  }
  // Default-initialize all remaining values.
  Values.append(Contents.Values.begin() + Values.size(), Contents.Values.end());

  Initializer = FieldInitializer(std::move(Values));
  return false;
}

bool MasmParser::parseFieldInitializer(const FieldInfo &Field,
                                       const RealFieldInfo &Contents,
                                       FieldInitializer &Initializer) {
  const fltSemantics *Semantics;
  switch (Field.Type) {
  case 4:
    Semantics = &APFloat::IEEEsingle();
    break;
  case 8:
    Semantics = &APFloat::IEEEdouble();
    break;
  case 10:
    Semantics = &APFloat::x87DoubleExtended();
    break;
  default:
    llvm_unreachable("unknown real field type");
  }

  SMLoc Loc = getTok().getLoc();

  SmallVector<APInt, 1> AsIntValues;
  if (parseOptionalToken(AsmToken::LCurly)) {
    if (Field.LengthOf == 1)
      return Error(Loc, "Cannot initialize scalar field with array value");
    if (parseRealInstList(*Semantics, AsIntValues, AsmToken::RCurly) ||
        parseToken(AsmToken::RCurly))
      return true;
  } else if (parseOptionalAngleBracketOpen()) {
    if (Field.LengthOf == 1)
      return Error(Loc, "Cannot initialize scalar field with array value");
    if (parseRealInstList(*Semantics, AsIntValues, AsmToken::Greater) ||
        parseAngleBracketClose())
      return true;
  } else if (Field.LengthOf > 1) {
    return Error(Loc, "Cannot initialize array field with scalar value");
  } else {
    AsIntValues.emplace_back();
    if (parseRealValue(*Semantics, AsIntValues.back()))
      return true;
  }

  if (AsIntValues.size() > Field.LengthOf) {
    return Error(Loc, "Initializer too long for field; expected at most " +
                          std::to_string(Field.LengthOf) + " elements, got " +
                          std::to_string(AsIntValues.size()));
  }
  // Default-initialize all remaining values.
  AsIntValues.append(Contents.AsIntValues.begin() + AsIntValues.size(),
                     Contents.AsIntValues.end());

  Initializer = FieldInitializer(std::move(AsIntValues));
  return false;
}

bool MasmParser::parseFieldInitializer(const FieldInfo &Field,
                                       const StructFieldInfo &Contents,
                                       FieldInitializer &Initializer) {
  SMLoc Loc = getTok().getLoc();

  std::vector<StructInitializer> Initializers;
  if (Field.LengthOf > 1) {
    if (parseOptionalToken(AsmToken::LCurly)) {
      if (parseStructInstList(Contents.Structure, Initializers,
                              AsmToken::RCurly) ||
          parseToken(AsmToken::RCurly))
        return true;
    } else if (parseOptionalAngleBracketOpen()) {
      if (parseStructInstList(Contents.Structure, Initializers,
                              AsmToken::Greater) ||
          parseAngleBracketClose())
        return true;
    } else {
      return Error(Loc, "Cannot initialize array field with scalar value");
    }
  } else {
    Initializers.emplace_back();
    if (parseStructInitializer(Contents.Structure, Initializers.back()))
      return true;
  }

  if (Initializers.size() > Field.LengthOf) {
    return Error(Loc, "Initializer too long for field; expected at most " +
                          std::to_string(Field.LengthOf) + " elements, got " +
                          std::to_string(Initializers.size()));
  }
  // Default-initialize all remaining values.
  llvm::append_range(Initializers, llvm::drop_begin(Contents.Initializers,
                                                    Initializers.size()));

  Initializer = FieldInitializer(std::move(Initializers), Contents.Structure);
  return false;
}

bool MasmParser::parseFieldInitializer(const FieldInfo &Field,
                                       FieldInitializer &Initializer) {
  switch (Field.Contents.FT) {
  case FT_INTEGRAL:
    return parseFieldInitializer(Field, Field.Contents.IntInfo, Initializer);
  case FT_REAL:
    return parseFieldInitializer(Field, Field.Contents.RealInfo, Initializer);
  case FT_STRUCT:
    return parseFieldInitializer(Field, Field.Contents.StructInfo, Initializer);
  }
  llvm_unreachable("Unhandled FieldType enum");
}

bool MasmParser::parseStructInitializer(const StructInfo &Structure,
                                        StructInitializer &Initializer) {
  const AsmToken FirstToken = getTok();

  std::optional<AsmToken::TokenKind> EndToken;
  if (parseOptionalToken(AsmToken::LCurly)) {
    EndToken = AsmToken::RCurly;
  } else if (parseOptionalAngleBracketOpen()) {
    EndToken = AsmToken::Greater;
    AngleBracketDepth++;
  } else if (FirstToken.is(AsmToken::Identifier) &&
             FirstToken.getString() == "?") {
    // ? initializer; leave EndToken uninitialized to treat as empty.
    if (parseToken(AsmToken::Identifier))
      return true;
  } else {
    return Error(FirstToken.getLoc(), "Expected struct initializer");
  }

  auto &FieldInitializers = Initializer.FieldInitializers;
  size_t FieldIndex = 0;
  if (EndToken) {
    // Initialize all fields with given initializers.
    while (getTok().isNot(*EndToken) && FieldIndex < Structure.Fields.size()) {
      const FieldInfo &Field = Structure.Fields[FieldIndex++];
      if (parseOptionalToken(AsmToken::Comma)) {
        // Empty initializer; use the default and continue. (Also, allow line
        // continuation.)
        FieldInitializers.push_back(Field.Contents);
        parseOptionalToken(AsmToken::EndOfStatement);
        continue;
      }
      FieldInitializers.emplace_back(Field.Contents.FT);
      if (parseFieldInitializer(Field, FieldInitializers.back()))
        return true;

      // Continue if we see a comma. (Also, allow line continuation.)
      SMLoc CommaLoc = getTok().getLoc();
      if (!parseOptionalToken(AsmToken::Comma))
        break;
      if (FieldIndex == Structure.Fields.size())
        return Error(CommaLoc, "'" + Structure.Name +
                                   "' initializer initializes too many fields");
      parseOptionalToken(AsmToken::EndOfStatement);
    }
  }
  // Default-initialize all remaining fields.
  for (const FieldInfo &Field : llvm::drop_begin(Structure.Fields, FieldIndex))
    FieldInitializers.push_back(Field.Contents);

  if (EndToken) {
    if (*EndToken == AsmToken::Greater)
      return parseAngleBracketClose();

    return parseToken(*EndToken);
  }

  return false;
}

bool MasmParser::parseStructInstList(
    const StructInfo &Structure, std::vector<StructInitializer> &Initializers,
    const AsmToken::TokenKind EndToken) {
  while (getTok().isNot(EndToken) ||
         (EndToken == AsmToken::Greater &&
          getTok().isNot(AsmToken::GreaterGreater))) {
    const AsmToken NextTok = peekTok();
    if (NextTok.is(AsmToken::Identifier) &&
        NextTok.getString().equals_insensitive("dup")) {
      const MCExpr *Value;
      if (parseExpression(Value) || parseToken(AsmToken::Identifier))
        return true;
      const MCConstantExpr *MCE = dyn_cast<MCConstantExpr>(Value);
      if (!MCE)
        return Error(Value->getLoc(),
                     "cannot repeat value a non-constant number of times");
      const int64_t Repetitions = MCE->getValue();
      if (Repetitions < 0)
        return Error(Value->getLoc(),
                     "cannot repeat value a negative number of times");

      std::vector<StructInitializer> DuplicatedValues;
      if (parseToken(AsmToken::LParen,
                     "parentheses required for 'dup' contents") ||
          parseStructInstList(Structure, DuplicatedValues) || parseRParen())
        return true;

      for (int i = 0; i < Repetitions; ++i)
        llvm::append_range(Initializers, DuplicatedValues);
    } else {
      Initializers.emplace_back();
      if (parseStructInitializer(Structure, Initializers.back()))
        return true;
    }

    // Continue if we see a comma. (Also, allow line continuation.)
    if (!parseOptionalToken(AsmToken::Comma))
      break;
    parseOptionalToken(AsmToken::EndOfStatement);
  }

  return false;
}

bool MasmParser::emitFieldValue(const FieldInfo &Field,
                                const IntFieldInfo &Contents) {
  // Default-initialize all values.
  for (const MCExpr *Value : Contents.Values) {
    if (emitIntValue(Value, Field.Type))
      return true;
  }
  return false;
}

bool MasmParser::emitFieldValue(const FieldInfo &Field,
                                const RealFieldInfo &Contents) {
  for (const APInt &AsInt : Contents.AsIntValues) {
    getStreamer().emitIntValue(AsInt.getLimitedValue(),
                               AsInt.getBitWidth() / 8);
  }
  return false;
}

bool MasmParser::emitFieldValue(const FieldInfo &Field,
                                const StructFieldInfo &Contents) {
  for (const auto &Initializer : Contents.Initializers) {
    size_t Index = 0, Offset = 0;
    for (const auto &SubField : Contents.Structure.Fields) {
      getStreamer().emitZeros(SubField.Offset - Offset);
      Offset = SubField.Offset + SubField.SizeOf;
      emitFieldInitializer(SubField, Initializer.FieldInitializers[Index++]);
    }
  }
  return false;
}

bool MasmParser::emitFieldValue(const FieldInfo &Field) {
  switch (Field.Contents.FT) {
  case FT_INTEGRAL:
    return emitFieldValue(Field, Field.Contents.IntInfo);
  case FT_REAL:
    return emitFieldValue(Field, Field.Contents.RealInfo);
  case FT_STRUCT:
    return emitFieldValue(Field, Field.Contents.StructInfo);
  }
  llvm_unreachable("Unhandled FieldType enum");
}

bool MasmParser::emitFieldInitializer(const FieldInfo &Field,
                                      const IntFieldInfo &Contents,
                                      const IntFieldInfo &Initializer) {
  for (const auto &Value : Initializer.Values) {
    if (emitIntValue(Value, Field.Type))
      return true;
  }
  // Default-initialize all remaining values.
  for (const auto &Value :
           llvm::drop_begin(Contents.Values, Initializer.Values.size())) {
    if (emitIntValue(Value, Field.Type))
      return true;
  }
  return false;
}

bool MasmParser::emitFieldInitializer(const FieldInfo &Field,
                                      const RealFieldInfo &Contents,
                                      const RealFieldInfo &Initializer) {
  for (const auto &AsInt : Initializer.AsIntValues) {
    getStreamer().emitIntValue(AsInt.getLimitedValue(),
                               AsInt.getBitWidth() / 8);
  }
  // Default-initialize all remaining values.
  for (const auto &AsInt :
       llvm::drop_begin(Contents.AsIntValues, Initializer.AsIntValues.size())) {
    getStreamer().emitIntValue(AsInt.getLimitedValue(),
                               AsInt.getBitWidth() / 8);
  }
  return false;
}

bool MasmParser::emitFieldInitializer(const FieldInfo &Field,
                                      const StructFieldInfo &Contents,
                                      const StructFieldInfo &Initializer) {
  for (const auto &Init : Initializer.Initializers) {
    if (emitStructInitializer(Contents.Structure, Init))
      return true;
  }
  // Default-initialize all remaining values.
  for (const auto &Init : llvm::drop_begin(Contents.Initializers,
                                           Initializer.Initializers.size())) {
    if (emitStructInitializer(Contents.Structure, Init))
      return true;
  }
  return false;
}

bool MasmParser::emitFieldInitializer(const FieldInfo &Field,
                                      const FieldInitializer &Initializer) {
  switch (Field.Contents.FT) {
  case FT_INTEGRAL:
    return emitFieldInitializer(Field, Field.Contents.IntInfo,
                                Initializer.IntInfo);
  case FT_REAL:
    return emitFieldInitializer(Field, Field.Contents.RealInfo,
                                Initializer.RealInfo);
  case FT_STRUCT:
    return emitFieldInitializer(Field, Field.Contents.StructInfo,
                                Initializer.StructInfo);
  }
  llvm_unreachable("Unhandled FieldType enum");
}

bool MasmParser::emitStructInitializer(const StructInfo &Structure,
                                       const StructInitializer &Initializer) {
  if (!Structure.Initializable)
    return Error(getLexer().getLoc(),
                 "cannot initialize a value of type '" + Structure.Name +
                     "'; 'org' was used in the type's declaration");
  size_t Index = 0, Offset = 0;
  for (const auto &Init : Initializer.FieldInitializers) {
    const auto &Field = Structure.Fields[Index++];
    getStreamer().emitZeros(Field.Offset - Offset);
    Offset = Field.Offset + Field.SizeOf;
    if (emitFieldInitializer(Field, Init))
      return true;
  }
  // Default-initialize all remaining fields.
  for (const auto &Field : llvm::drop_begin(
           Structure.Fields, Initializer.FieldInitializers.size())) {
    getStreamer().emitZeros(Field.Offset - Offset);
    Offset = Field.Offset + Field.SizeOf;
    if (emitFieldValue(Field))
      return true;
  }
  // Add final padding.
  if (Offset != Structure.Size)
    getStreamer().emitZeros(Structure.Size - Offset);
  return false;
}

// Set data values from initializers.
bool MasmParser::emitStructValues(const StructInfo &Structure,
                                  unsigned *Count) {
  std::vector<StructInitializer> Initializers;
  if (parseStructInstList(Structure, Initializers))
    return true;

  for (const auto &Initializer : Initializers) {
    if (emitStructInitializer(Structure, Initializer))
      return true;
  }

  if (Count)
    *Count = Initializers.size();
  return false;
}

// Declare a field in the current struct.
bool MasmParser::addStructField(StringRef Name, const StructInfo &Structure) {
  StructInfo &OwningStruct = StructInProgress.back();
  FieldInfo &Field =
      OwningStruct.addField(Name, FT_STRUCT, Structure.AlignmentSize);
  StructFieldInfo &StructInfo = Field.Contents.StructInfo;

  StructInfo.Structure = Structure;
  Field.Type = Structure.Size;

  if (parseStructInstList(Structure, StructInfo.Initializers))
    return true;

  Field.LengthOf = StructInfo.Initializers.size();
  Field.SizeOf = Field.Type * Field.LengthOf;

  const unsigned FieldEnd = Field.Offset + Field.SizeOf;
  if (!OwningStruct.IsUnion) {
    OwningStruct.NextOffset = FieldEnd;
  }
  OwningStruct.Size = std::max(OwningStruct.Size, FieldEnd);

  return false;
}

/// parseDirectiveStructValue
///  ::= struct-id (<struct-initializer> | {struct-initializer})
///                [, (<struct-initializer> | {struct-initializer})]*
bool MasmParser::parseDirectiveStructValue(const StructInfo &Structure,
                                           StringRef Directive, SMLoc DirLoc) {
  if (StructInProgress.empty()) {
    if (emitStructValues(Structure))
      return true;
  } else if (addStructField("", Structure)) {
    return addErrorSuffix(" in '" + Twine(Directive) + "' directive");
  }

  return false;
}

/// parseDirectiveNamedValue
///  ::= name (byte | word | ... ) [ expression (, expression)* ]
bool MasmParser::parseDirectiveNamedStructValue(const StructInfo &Structure,
                                                StringRef Directive,
                                                SMLoc DirLoc, StringRef Name) {
  if (StructInProgress.empty()) {
    // Initialize named data value.
    MCSymbol *Sym = getContext().parseSymbol(Name);
    getStreamer().emitLabel(Sym);
    unsigned Count;
    if (emitStructValues(Structure, &Count))
      return true;
    AsmTypeInfo Type;
    Type.Name = Structure.Name;
    Type.Size = Structure.Size * Count;
    Type.ElementSize = Structure.Size;
    Type.Length = Count;
    KnownType[Name.lower()] = Type;
  } else if (addStructField(Name, Structure)) {
    return addErrorSuffix(" in '" + Twine(Directive) + "' directive");
  }

  return false;
}

/// parseDirectiveStruct
///  ::= <name> (STRUC | STRUCT | UNION) [fieldAlign] [, NONUNIQUE]
///      (dataDir | generalDir | offsetDir | nestedStruct)+
///      <name> ENDS
////// dataDir = data declaration
////// offsetDir = EVEN, ORG, ALIGN
bool MasmParser::parseDirectiveStruct(StringRef Directive,
                                      DirectiveKind DirKind, StringRef Name,
                                      SMLoc NameLoc) {
  // We ignore NONUNIQUE; we do not support OPTION M510 or OPTION OLDSTRUCTS
  // anyway, so all field accesses must be qualified.
  AsmToken NextTok = getTok();
  // Without an explicit alignment, OPTION FIELDALIGN (or /Zp) applies.
  int64_t AlignmentValue = OptionFieldAlign;
  if (NextTok.isNot(AsmToken::Comma) &&
      NextTok.isNot(AsmToken::EndOfStatement) &&
      parseAbsoluteExpression(AlignmentValue)) {
    return addErrorSuffix(" in alignment value for '" + Twine(Directive) +
                          "' directive");
  }
  if (!isPowerOf2_64(AlignmentValue)) {
    return Error(NextTok.getLoc(), "alignment must be a power of two; was " +
                                       std::to_string(AlignmentValue));
  }

  StringRef Qualifier;
  SMLoc QualifierLoc;
  if (parseOptionalToken(AsmToken::Comma)) {
    QualifierLoc = getTok().getLoc();
    if (parseIdentifier(Qualifier))
      return addErrorSuffix(" in '" + Twine(Directive) + "' directive");
    if (!Qualifier.equals_insensitive("nonunique"))
      return Error(QualifierLoc, "Unrecognized qualifier for '" +
                                     Twine(Directive) +
                                     "' directive; expected none or NONUNIQUE");
  }

  if (parseEOL())
    return addErrorSuffix(" in '" + Twine(Directive) + "' directive");

  StructInProgress.emplace_back(Name, DirKind == DK_UNION, AlignmentValue);
  return false;
}

/// parseDirectiveNestedStruct
///  ::= (STRUC | STRUCT | UNION) [name]
///      (dataDir | generalDir | offsetDir | nestedStruct)+
///      ENDS
bool MasmParser::parseDirectiveNestedStruct(StringRef Directive,
                                            DirectiveKind DirKind) {
  if (StructInProgress.empty())
    return TokError("missing name in top-level '" + Twine(Directive) +
                    "' directive");

  StringRef Name;
  if (getTok().is(AsmToken::Identifier)) {
    Name = getTok().getIdentifier();
    parseToken(AsmToken::Identifier);
  }
  if (parseEOL())
    return addErrorSuffix(" in '" + Twine(Directive) + "' directive");

  // Reserve space to ensure Alignment doesn't get invalidated when
  // StructInProgress grows.
  StructInProgress.reserve(StructInProgress.size() + 1);
  StructInProgress.emplace_back(Name, DirKind == DK_UNION,
                                StructInProgress.back().Alignment);
  return false;
}

bool MasmParser::parseDirectiveEnds(StringRef Name, SMLoc NameLoc) {
  if (StructInProgress.empty())
    return Error(NameLoc, "ENDS directive without matching STRUC/STRUCT/UNION");
  if (StructInProgress.size() > 1)
    return Error(NameLoc, "unexpected name in nested ENDS directive");
  if (StructInProgress.back().Name.compare_insensitive(Name))
    return Error(NameLoc, "mismatched name in ENDS directive; expected '" +
                              StructInProgress.back().Name + "'");
  StructInfo Structure = StructInProgress.pop_back_val();
  // Pad to make the structure's size divisible by the smaller of its alignment
  // and the size of its largest field.
  Structure.Size = llvm::alignTo(
      Structure.Size, std::min(Structure.Alignment, Structure.AlignmentSize));
  Structs[Name.lower()] = std::move(Structure);

  if (parseEOL())
    return addErrorSuffix(" in ENDS directive");

  return false;
}

bool MasmParser::parseDirectiveNestedEnds() {
  if (StructInProgress.empty())
    return TokError("ENDS directive without matching STRUC/STRUCT/UNION");
  if (StructInProgress.size() == 1)
    return TokError("missing name in top-level ENDS directive");

  if (parseEOL())
    return addErrorSuffix(" in nested ENDS directive");

  StructInfo Structure = StructInProgress.pop_back_val();
  // Pad to make the structure's size divisible by its alignment.
  Structure.Size = llvm::alignTo(Structure.Size, Structure.Alignment);

  StructInfo &ParentStruct = StructInProgress.back();
  if (Structure.Name.empty()) {
    // Anonymous substructures' fields are addressed as if they belong to the
    // parent structure - so we transfer them to the parent here.
    const size_t OldFields = ParentStruct.Fields.size();
    ParentStruct.Fields.insert(
        ParentStruct.Fields.end(),
        std::make_move_iterator(Structure.Fields.begin()),
        std::make_move_iterator(Structure.Fields.end()));
    for (const auto &FieldByName : Structure.FieldsByName) {
      ParentStruct.FieldsByName[FieldByName.getKey()] =
          FieldByName.getValue() + OldFields;
    }

    unsigned FirstFieldOffset = 0;
    if (!Structure.Fields.empty() && !ParentStruct.IsUnion) {
      FirstFieldOffset = llvm::alignTo(
          ParentStruct.NextOffset,
          std::min(ParentStruct.Alignment, Structure.AlignmentSize));
    }
    for (const auto &E : Structure.Labels) {
      StructInfo::LabelAlias L = E.getValue();
      L.Offset += FirstFieldOffset;
      ParentStruct.Labels[E.getKey()] = L;
    }

    if (ParentStruct.IsUnion) {
      ParentStruct.Size = std::max(ParentStruct.Size, Structure.Size);
    } else {
      for (auto &Field : llvm::drop_begin(ParentStruct.Fields, OldFields))
        Field.Offset += FirstFieldOffset;

      const unsigned StructureEnd = FirstFieldOffset + Structure.Size;
      if (!ParentStruct.IsUnion) {
        ParentStruct.NextOffset = StructureEnd;
      }
      ParentStruct.Size = std::max(ParentStruct.Size, StructureEnd);
    }
  } else {
    FieldInfo &Field = ParentStruct.addField(Structure.Name, FT_STRUCT,
                                             Structure.AlignmentSize);
    StructFieldInfo &StructInfo = Field.Contents.StructInfo;
    Field.Type = Structure.Size;
    Field.LengthOf = 1;
    Field.SizeOf = Structure.Size;

    const unsigned StructureEnd = Field.Offset + Field.SizeOf;
    if (!ParentStruct.IsUnion) {
      ParentStruct.NextOffset = StructureEnd;
    }
    ParentStruct.Size = std::max(ParentStruct.Size, StructureEnd);

    StructInfo.Structure = Structure;
    StructInfo.Initializers.emplace_back();
    auto &FieldInitializers = StructInfo.Initializers.back().FieldInitializers;
    for (const auto &SubField : Structure.Fields) {
      FieldInitializers.push_back(SubField.Contents);
    }
  }

  return false;
}

/// parseDirectiveOrg
///  ::= org expression
bool MasmParser::parseDirectiveOrg() {
  const MCExpr *Offset;
  SMLoc OffsetLoc = Lexer.getLoc();
  if (checkForValidSection() || parseExpression(Offset))
    return true;
  if (parseEOL())
    return addErrorSuffix(" in 'org' directive");

  if (StructInProgress.empty()) {
    // Not in a struct; change the offset for the next instruction or data
    if (checkForValidSection())
      return addErrorSuffix(" in 'org' directive");

    getStreamer().emitValueToOffset(Offset, 0, OffsetLoc);
  } else {
    // Offset the next field of this struct
    StructInfo &Structure = StructInProgress.back();
    int64_t OffsetRes;
    if (!Offset->evaluateAsAbsolute(OffsetRes, getStreamer().getAssemblerPtr()))
      return Error(OffsetLoc,
                   "expected absolute expression in 'org' directive");
    if (OffsetRes < 0)
      return Error(
          OffsetLoc,
          "expected non-negative value in struct's 'org' directive; was " +
              std::to_string(OffsetRes));
    Structure.NextOffset = static_cast<unsigned>(OffsetRes);

    // ORG-affected structures cannot be initialized
    Structure.Initializable = false;
  }

  return false;
}

bool MasmParser::emitAlignTo(int64_t Alignment) {
  if (StructInProgress.empty()) {
    // Not in a struct; align the next instruction or data
    if (checkForValidSection())
      return true;

    // Check whether we should use optimal code alignment for this align
    // directive.
    const MCSection *Section = getStreamer().getCurrentSectionOnly();
    if (MAI.useCodeAlign(*Section)) {
      getStreamer().emitCodeAlignment(Align(Alignment),
                                      getTargetParser().getSTI(),
                                      /*MaxBytesToEmit=*/0);
    } else {
      // FIXME: Target specific behavior about how the "extra" bytes are filled.
      getStreamer().emitValueToAlignment(Align(Alignment), /*Value=*/0,
                                         /*ValueSize=*/1,
                                         /*MaxBytesToEmit=*/0);
    }
  } else {
    // Align the next field of this struct
    StructInfo &Structure = StructInProgress.back();
    Structure.NextOffset = llvm::alignTo(Structure.NextOffset, Alignment);
  }

  return false;
}

/// parseDirectiveAlign
///  ::= align expression
bool MasmParser::parseDirectiveAlign() {
  SMLoc AlignmentLoc = getLexer().getLoc();
  int64_t Alignment;

  // Ignore empty 'align' directives.
  if (getTok().is(AsmToken::EndOfStatement)) {
    return Warning(AlignmentLoc,
                   "align directive with no operand is ignored") &&
           parseEOL();
  }
  if (parseAbsoluteExpression(Alignment) || parseEOL())
    return addErrorSuffix(" in align directive");

  // Always emit an alignment here even if we throw an error.
  bool ReturnVal = false;

  // Reject alignments that aren't either a power of two or zero, for ML.exe
  // compatibility. Alignment of zero is silently rounded up to one.
  if (Alignment == 0)
    Alignment = 1;
  if (!isPowerOf2_64(Alignment))
    ReturnVal |= Error(AlignmentLoc, "alignment must be a power of 2; was " +
                                         std::to_string(Alignment));

  if (emitAlignTo(Alignment))
    ReturnVal |= addErrorSuffix(" in align directive");

  return ReturnVal;
}

/// parseDirectiveEven
///  ::= even
bool MasmParser::parseDirectiveEven() {
  if (parseEOL() || emitAlignTo(2))
    return addErrorSuffix(" in even directive");

  return false;
}

/// parseDirectiveMacro
/// ::= name macro [parameters]
///     ["LOCAL" identifiers]
///   parameters ::= parameter [, parameter]*
///   parameter ::= name ":" qualifier
///   qualifier ::= "req" | "vararg" | "=" macro_argument
bool MasmParser::parseDirectiveMacro(StringRef Name, SMLoc NameLoc) {
  MCAsmMacroParameters Parameters;
  while (getLexer().isNot(AsmToken::EndOfStatement)) {
    if (!Parameters.empty() && Parameters.back().Vararg)
      return Error(Lexer.getLoc(),
                   "Vararg parameter '" + Parameters.back().Name +
                       "' should be last in the list of parameters");

    MCAsmMacroParameter Parameter;
    if (parseIdentifier(Parameter.Name))
      return TokError("expected identifier in 'macro' directive");

    // Emit an error if two (or more) named parameters share the same name.
    for (const MCAsmMacroParameter& CurrParam : Parameters)
      if (CurrParam.Name.equals_insensitive(Parameter.Name))
        return TokError("macro '" + Name + "' has multiple parameters"
                        " named '" + Parameter.Name + "'");

    if (Lexer.is(AsmToken::Colon)) {
      Lex();  // consume ':'

      if (parseOptionalToken(AsmToken::Equal)) {
        // Default value
        SMLoc ParamLoc;

        ParamLoc = Lexer.getLoc();
        if (parseMacroArgument(nullptr, Parameter.Value))
          return true;
      } else {
        SMLoc QualLoc;
        StringRef Qualifier;

        QualLoc = Lexer.getLoc();
        if (parseIdentifier(Qualifier))
          return Error(QualLoc, "missing parameter qualifier for "
                                "'" +
                                    Parameter.Name + "' in macro '" + Name +
                                    "'");

        if (Qualifier.equals_insensitive("req"))
          Parameter.Required = true;
        else if (Qualifier.equals_insensitive("vararg"))
          Parameter.Vararg = true;
        else
          return Error(QualLoc,
                       Qualifier + " is not a valid parameter qualifier for '" +
                           Parameter.Name + "' in macro '" + Name + "'");
      }
    }

    Parameters.push_back(std::move(Parameter));

    if (getLexer().is(AsmToken::Comma))
      Lex();
  }

  // Eat just the end of statement.
  Lexer.Lex();

  std::vector<std::string> Locals;
  if (getTok().is(AsmToken::Identifier) &&
      getTok().getIdentifier().equals_insensitive("local")) {
    Lex(); // Eat the LOCAL directive.

    StringRef ID;
    while (true) {
      if (parseIdentifier(ID))
        return true;
      Locals.push_back(ID.lower());

      // If we see a comma, continue (and allow line continuation).
      if (!parseOptionalToken(AsmToken::Comma))
        break;
      parseOptionalToken(AsmToken::EndOfStatement);
    }
  }

  // Consuming deferred text, so use Lexer.Lex to ignore Lexing Errors.
  AsmToken EndToken, StartToken = getTok();
  unsigned MacroDepth = 0;
  bool IsMacroFunction = false;
  // Lex the macro definition.
  while (true) {
    // Ignore Lexing errors in macros.
    while (Lexer.is(AsmToken::Error)) {
      Lexer.Lex();
    }

    // Check whether we have reached the end of the file.
    if (getLexer().is(AsmToken::Eof))
      return Error(NameLoc, "no matching 'endm' in definition");

    // Otherwise, check whether we have reached the 'endm'... and determine if
    // this is a macro function.
    if (getLexer().is(AsmToken::Identifier)) {
      if (getTok().getIdentifier().equals_insensitive("endm")) {
        if (MacroDepth == 0) { // Outermost macro.
          EndToken = getTok();
          Lexer.Lex();
          if (getLexer().isNot(AsmToken::EndOfStatement))
            return TokError("unexpected token in '" + EndToken.getIdentifier() +
                            "' directive");
          break;
        } else {
          // Otherwise we just found the end of an inner macro.
          --MacroDepth;
        }
      } else if (getTok().getIdentifier().equals_insensitive("exitm")) {
        if (MacroDepth == 0 && peekTok().isNot(AsmToken::EndOfStatement)) {
          IsMacroFunction = true;
        }
      } else if (isMacroLikeDirective()) {
        // We allow nested macros. Those aren't instantiated until the
        // outermost macro is expanded so just ignore them for now.
        ++MacroDepth;
      }
    }

    // Otherwise, scan til the end of the statement.
    eatToEndOfStatement();
  }

  if (getContext().lookupMacro(Name.lower())) {
    return Error(NameLoc, "macro '" + Name + "' is already defined");
  }

  const char *BodyStart = StartToken.getLoc().getPointer();
  const char *BodyEnd = EndToken.getLoc().getPointer();
  StringRef Body = StringRef(BodyStart, BodyEnd - BodyStart);
  MCAsmMacro Macro(Name, Body, std::move(Parameters), std::move(Locals),
                   IsMacroFunction);
  DEBUG_WITH_TYPE("asm-macros", dbgs() << "Defining new macro:\n";
                  Macro.dump());
  getContext().defineMacro(Name.lower(), std::move(Macro));
  return false;
}

/// Append a linker option to the .drectve section.
void MasmParser::emitLinkerDirective(StringRef Text) {
  if (!getStreamer().getCurrentSection().first) {
    // No section yet; emit once the first section exists.
    PendingLinkerDirectives += Text;
    return;
  }
  if (!PendingLinkerDirectives.empty()) {
    std::string Pending = std::move(PendingLinkerDirectives);
    PendingLinkerDirectives.clear();
    emitLinkerDirective(Pending);
  }
  getStreamer().pushSection();
  getStreamer().switchSection(getContext().getCOFFSection(
      ".drectve", COFF::IMAGE_SCN_LNK_INFO | COFF::IMAGE_SCN_LNK_REMOVE));
  getStreamer().emitBytes(Text);
  getStreamer().popSection();
}

/// parseDirectiveExitMacro
/// ::= "exitm" [textitem]
bool MasmParser::parseDirectiveExitMacro(SMLoc DirectiveLoc,
                                         StringRef Directive,
                                         std::string &Value) {
  SMLoc EndLoc = getTok().getLoc();
  if (getTok().isNot(AsmToken::EndOfStatement) && parseTextItem(Value))
    return Error(EndLoc,
                 "unable to parse text item in '" + Directive + "' directive");
  eatToEndOfStatement();

  if (!isInsideMacroInstantiation())
    return TokError("unexpected '" + Directive + "' in file, "
                                                 "no current macro definition");

  // Exit all conditionals that are active in the current macro.
  while (TheCondStack.size() != ActiveMacros.back()->CondStackDepth) {
    TheCondState = TheCondStack.back();
    TheCondStack.pop_back();
  }

  handleMacroExit();
  return false;
}

/// parseDirectiveEndMacro
/// ::= endm
bool MasmParser::parseDirectiveEndMacro(StringRef Directive) {
  if (getLexer().isNot(AsmToken::EndOfStatement))
    return TokError("unexpected token in '" + Directive + "' directive");

  // If we are inside a macro instantiation, terminate the current
  // instantiation.
  if (isInsideMacroInstantiation()) {
    handleMacroExit();
    return false;
  }

  // Otherwise, this .endmacro is a stray entry in the file; well formed
  // .endmacro directives are handled during the macro definition parsing.
  return TokError("unexpected '" + Directive + "' in file, "
                                               "no current macro definition");
}

/// parseDirectivePurgeMacro
/// ::= purge identifier ( , identifier )*
bool MasmParser::parseDirectivePurgeMacro(SMLoc DirectiveLoc) {
  StringRef Name;
  while (true) {
    SMLoc NameLoc;
    if (parseTokenLoc(NameLoc) ||
        check(parseIdentifier(Name), NameLoc,
              "expected identifier in 'purge' directive"))
      return true;

    DEBUG_WITH_TYPE("asm-macros", dbgs()
                                      << "Un-defining macro: " << Name << "\n");
    if (!getContext().lookupMacro(Name.lower()))
      return Error(NameLoc, "macro '" + Name + "' is not defined");
    getContext().undefineMacro(Name.lower());

    if (!parseOptionalToken(AsmToken::Comma))
      break;
    parseOptionalToken(AsmToken::EndOfStatement);
  }

  return false;
}

/// parseDirectiveSymbolAttribute
///  ::= { ".globl", ".weak", ... } [ identifier ( , identifier )* ]
bool MasmParser::parseDirectiveSymbolAttribute(MCSymbolAttr Attr) {
  auto parseOp = [&]() -> bool {
    SMLoc Loc = getTok().getLoc();
    MCSymbol *Sym;
    if (parseSymbol(Sym))
      return Error(Loc, "expected identifier");

    // Assembler local symbols don't make any sense here. Complain loudly.
    if (Sym->isTemporary())
      return Error(Loc, "non-local symbol required");

    if (!getStreamer().emitSymbolAttribute(Sym, Attr))
      return Error(Loc, "unable to emit symbol attribute");
    return false;
  };

  if (parseMany(parseOp))
    return addErrorSuffix(" in directive");
  return false;
}

/// parseDirectiveComm
///  ::= ( .comm | .lcomm ) identifier , size_expression [ , align_expression ]
bool MasmParser::parseDirectiveComm(bool IsLocal) {
  if (checkForValidSection())
    return true;

  SMLoc IDLoc = getLexer().getLoc();
  MCSymbol *Sym;
  if (parseSymbol(Sym))
    return TokError("expected identifier in directive");

  if (getLexer().isNot(AsmToken::Comma))
    return TokError("unexpected token in directive");
  Lex();

  int64_t Size;
  SMLoc SizeLoc = getLexer().getLoc();
  if (parseAbsoluteExpression(Size))
    return true;

  int64_t Pow2Alignment = 0;
  SMLoc Pow2AlignmentLoc;
  if (getLexer().is(AsmToken::Comma)) {
    Lex();
    Pow2AlignmentLoc = getLexer().getLoc();
    if (parseAbsoluteExpression(Pow2Alignment))
      return true;

    LCOMM::LCOMMType LCOMM = Lexer.getMAI().getLCOMMDirectiveAlignmentType();
    if (IsLocal && LCOMM == LCOMM::NoAlignment)
      return Error(Pow2AlignmentLoc, "alignment not supported on this target");

    // If this target takes alignments in bytes (not log) validate and convert.
    if ((!IsLocal && Lexer.getMAI().getCOMMDirectiveAlignmentIsInBytes()) ||
        (IsLocal && LCOMM == LCOMM::ByteAlignment)) {
      if (!isPowerOf2_64(Pow2Alignment))
        return Error(Pow2AlignmentLoc, "alignment must be a power of 2");
      Pow2Alignment = Log2_64(Pow2Alignment);
    }
  }

  if (parseEOL())
    return true;

  // NOTE: a size of zero for a .comm should create a undefined symbol
  // but a size of .lcomm creates a bss symbol of size zero.
  if (Size < 0)
    return Error(SizeLoc, "invalid '.comm' or '.lcomm' directive size, can't "
                          "be less than zero");

  // NOTE: The alignment in the directive is a power of 2 value, the assembler
  // may internally end up wanting an alignment in bytes.
  // FIXME: Diagnose overflow.
  if (Pow2Alignment < 0)
    return Error(Pow2AlignmentLoc, "invalid '.comm' or '.lcomm' directive "
                                   "alignment, can't be less than zero");

  Sym->redefineIfPossible();
  if (!Sym->isUndefined())
    return Error(IDLoc, "invalid symbol redefinition");

  // Create the Symbol as a common or local common with Size and Pow2Alignment.
  if (IsLocal) {
    getStreamer().emitLocalCommonSymbol(Sym, Size,
                                        Align(1ULL << Pow2Alignment));
    return false;
  }

  getStreamer().emitCommonSymbol(Sym, Size, Align(1ULL << Pow2Alignment));
  return false;
}

/// parseDirectiveComment
///  ::= comment delimiter [[text]]
///              [[text]]
///              [[text]] delimiter [[text]]
bool MasmParser::parseDirectiveComment(SMLoc DirectiveLoc) {
  std::string FirstLine = parseStringTo(AsmToken::EndOfStatement);
  size_t DelimiterEnd = FirstLine.find_first_of("\b\t\v\f\r\x1A ");
  assert(DelimiterEnd != std::string::npos);
  StringRef Delimiter = StringRef(FirstLine).take_front(DelimiterEnd);
  if (Delimiter.empty())
    return Error(DirectiveLoc, "no delimiter in 'comment' directive");
  do {
    if (getTok().is(AsmToken::Eof))
      return Error(DirectiveLoc, "unmatched delimiter in 'comment' directive");
    Lex();  // eat end of statement
  } while (
      !StringRef(parseStringTo(AsmToken::EndOfStatement)).contains(Delimiter));
  return parseEOL();
}

/// parseDirectiveInclude
///  ::= include <filename>
///    | include filename
bool MasmParser::parseDirectiveInclude() {
  // Allow the strings to have escaped octal character sequence.
  std::string Filename;
  SMLoc IncludeLoc = getTok().getLoc();

  if (parseAngleBracketString(Filename))
    Filename = parseStringTo(AsmToken::EndOfStatement);
  if (check(Filename.empty(), "missing filename in 'include' directive") ||
      check(getTok().isNot(AsmToken::EndOfStatement),
            "unexpected token in 'include' directive") ||
      // Attempt to switch the lexer to the included file before consuming the
      // end of statement to avoid losing it when we switch.
      check(enterIncludeFile(Filename), IncludeLoc,
            "Could not find include file '" + Filename + "'"))
    return true;

  return false;
}

/// parseDirectiveIf
/// ::= .if{,eq,ge,gt,le,lt,ne} expression
bool MasmParser::parseDirectiveIf(SMLoc DirectiveLoc, DirectiveKind DirKind) {
  TheCondStack.push_back(TheCondState);
  TheCondState.TheCond = AsmCond::IfCond;
  if (TheCondState.Ignore) {
    eatToEndOfStatement();
  } else {
    int64_t ExprValue;
    if (parseAbsoluteExpression(ExprValue) || parseEOL())
      return true;

    switch (DirKind) {
    default:
      llvm_unreachable("unsupported directive");
    case DK_IF:
      break;
    case DK_IFE:
      ExprValue = ExprValue == 0;
      break;
    }

    TheCondState.CondMet = ExprValue;
    TheCondState.Ignore = !TheCondState.CondMet;
  }

  return false;
}

/// parseDirectiveIfb
/// ::= .ifb textitem
bool MasmParser::parseDirectiveIfb(SMLoc DirectiveLoc, bool ExpectBlank) {
  TheCondStack.push_back(TheCondState);
  TheCondState.TheCond = AsmCond::IfCond;

  if (TheCondState.Ignore) {
    eatToEndOfStatement();
  } else {
    std::string Str;
    if (parseTextItem(Str))
      return TokError("expected text item parameter for 'ifb' directive");

    if (parseEOL())
      return true;

    TheCondState.CondMet = ExpectBlank == Str.empty();
    TheCondState.Ignore = !TheCondState.CondMet;
  }

  return false;
}

/// parseDirectiveIfidn
///   ::= ifidn textitem, textitem
bool MasmParser::parseDirectiveIfidn(SMLoc DirectiveLoc, bool ExpectEqual,
                                     bool CaseInsensitive) {
  std::string String1, String2;

  if (parseTextItem(String1)) {
    if (ExpectEqual)
      return TokError("expected text item parameter for 'ifidn' directive");
    return TokError("expected text item parameter for 'ifdif' directive");
  }

  if (Lexer.isNot(AsmToken::Comma)) {
    if (ExpectEqual)
      return TokError(
          "expected comma after first string for 'ifidn' directive");
    return TokError("expected comma after first string for 'ifdif' directive");
  }
  Lex();

  if (parseTextItem(String2)) {
    if (ExpectEqual)
      return TokError("expected text item parameter for 'ifidn' directive");
    return TokError("expected text item parameter for 'ifdif' directive");
  }

  TheCondStack.push_back(TheCondState);
  TheCondState.TheCond = AsmCond::IfCond;
  if (CaseInsensitive)
    TheCondState.CondMet =
        ExpectEqual == (StringRef(String1).equals_insensitive(String2));
  else
    TheCondState.CondMet = ExpectEqual == (String1 == String2);
  TheCondState.Ignore = !TheCondState.CondMet;

  return false;
}

/// parseDirectiveIfdef
/// ::= ifdef symbol
///   | ifdef variable
bool MasmParser::parseDirectiveIfdef(SMLoc DirectiveLoc, bool expect_defined) {
  TheCondStack.push_back(TheCondState);
  TheCondState.TheCond = AsmCond::IfCond;

  if (TheCondState.Ignore) {
    eatToEndOfStatement();
  } else {
    bool is_defined = false;
    MCRegister Reg;
    SMLoc StartLoc, EndLoc;
    is_defined =
        getTargetParser().tryParseRegister(Reg, StartLoc, EndLoc).isSuccess();
    if (!is_defined) {
      StringRef Name;
      if (check(parseIdentifier(Name), "expected identifier after 'ifdef'") ||
          parseEOL())
        return true;

      if (BuiltinSymbolMap.contains(Name.lower())) {
        is_defined = true;
      } else if (Variables.contains(Name.lower())) {
        is_defined = true;
      } else {
        MCSymbol *Sym = getContext().lookupSymbol(Name.lower());
        is_defined = (Sym && !Sym->isUndefined());
      }
    }

    TheCondState.CondMet = (is_defined == expect_defined);
    TheCondState.Ignore = !TheCondState.CondMet;
  }

  return false;
}

/// parseDirectiveElseIf
/// ::= elseif expression
bool MasmParser::parseDirectiveElseIf(SMLoc DirectiveLoc,
                                      DirectiveKind DirKind) {
  if (TheCondState.TheCond != AsmCond::IfCond &&
      TheCondState.TheCond != AsmCond::ElseIfCond)
    return Error(DirectiveLoc, "Encountered a .elseif that doesn't follow an"
                               " .if or  an .elseif");
  TheCondState.TheCond = AsmCond::ElseIfCond;

  bool LastIgnoreState = false;
  if (!TheCondStack.empty())
    LastIgnoreState = TheCondStack.back().Ignore;
  if (LastIgnoreState || TheCondState.CondMet) {
    TheCondState.Ignore = true;
    eatToEndOfStatement();
  } else {
    int64_t ExprValue;
    if (parseAbsoluteExpression(ExprValue))
      return true;

    if (parseEOL())
      return true;

    switch (DirKind) {
    default:
      llvm_unreachable("unsupported directive");
    case DK_ELSEIF:
      break;
    case DK_ELSEIFE:
      ExprValue = ExprValue == 0;
      break;
    }

    TheCondState.CondMet = ExprValue;
    TheCondState.Ignore = !TheCondState.CondMet;
  }

  return false;
}

/// parseDirectiveElseIfb
/// ::= elseifb textitem
bool MasmParser::parseDirectiveElseIfb(SMLoc DirectiveLoc, bool ExpectBlank) {
  if (TheCondState.TheCond != AsmCond::IfCond &&
      TheCondState.TheCond != AsmCond::ElseIfCond)
    return Error(DirectiveLoc, "Encountered an elseif that doesn't follow an"
                               " if or an elseif");
  TheCondState.TheCond = AsmCond::ElseIfCond;

  bool LastIgnoreState = false;
  if (!TheCondStack.empty())
    LastIgnoreState = TheCondStack.back().Ignore;
  if (LastIgnoreState || TheCondState.CondMet) {
    TheCondState.Ignore = true;
    eatToEndOfStatement();
  } else {
    std::string Str;
    if (parseTextItem(Str)) {
      if (ExpectBlank)
        return TokError("expected text item parameter for 'elseifb' directive");
      return TokError("expected text item parameter for 'elseifnb' directive");
    }

    if (parseEOL())
      return true;

    TheCondState.CondMet = ExpectBlank == Str.empty();
    TheCondState.Ignore = !TheCondState.CondMet;
  }

  return false;
}

/// parseDirectiveElseIfdef
/// ::= elseifdef symbol
///   | elseifdef variable
bool MasmParser::parseDirectiveElseIfdef(SMLoc DirectiveLoc,
                                         bool expect_defined) {
  if (TheCondState.TheCond != AsmCond::IfCond &&
      TheCondState.TheCond != AsmCond::ElseIfCond)
    return Error(DirectiveLoc, "Encountered an elseif that doesn't follow an"
                               " if or an elseif");
  TheCondState.TheCond = AsmCond::ElseIfCond;

  bool LastIgnoreState = false;
  if (!TheCondStack.empty())
    LastIgnoreState = TheCondStack.back().Ignore;
  if (LastIgnoreState || TheCondState.CondMet) {
    TheCondState.Ignore = true;
    eatToEndOfStatement();
  } else {
    bool is_defined = false;
    MCRegister Reg;
    SMLoc StartLoc, EndLoc;
    is_defined =
        getTargetParser().tryParseRegister(Reg, StartLoc, EndLoc).isSuccess();
    if (!is_defined) {
      StringRef Name;
      if (check(parseIdentifier(Name),
                "expected identifier after 'elseifdef'") ||
          parseEOL())
        return true;

      if (BuiltinSymbolMap.contains(Name.lower())) {
        is_defined = true;
      } else if (Variables.contains(Name.lower())) {
        is_defined = true;
      } else {
        MCSymbol *Sym = getContext().lookupSymbol(Name);
        is_defined = (Sym && !Sym->isUndefined());
      }
    }

    TheCondState.CondMet = (is_defined == expect_defined);
    TheCondState.Ignore = !TheCondState.CondMet;
  }

  return false;
}

/// parseDirectiveElseIfidn
/// ::= elseifidn textitem, textitem
bool MasmParser::parseDirectiveElseIfidn(SMLoc DirectiveLoc, bool ExpectEqual,
                                         bool CaseInsensitive) {
  if (TheCondState.TheCond != AsmCond::IfCond &&
      TheCondState.TheCond != AsmCond::ElseIfCond)
    return Error(DirectiveLoc, "Encountered an elseif that doesn't follow an"
                               " if or an elseif");
  TheCondState.TheCond = AsmCond::ElseIfCond;

  bool LastIgnoreState = false;
  if (!TheCondStack.empty())
    LastIgnoreState = TheCondStack.back().Ignore;
  if (LastIgnoreState || TheCondState.CondMet) {
    TheCondState.Ignore = true;
    eatToEndOfStatement();
  } else {
    std::string String1, String2;

    if (parseTextItem(String1)) {
      if (ExpectEqual)
        return TokError(
            "expected text item parameter for 'elseifidn' directive");
      return TokError("expected text item parameter for 'elseifdif' directive");
    }

    if (Lexer.isNot(AsmToken::Comma)) {
      if (ExpectEqual)
        return TokError(
            "expected comma after first string for 'elseifidn' directive");
      return TokError(
          "expected comma after first string for 'elseifdif' directive");
    }
    Lex();

    if (parseTextItem(String2)) {
      if (ExpectEqual)
        return TokError(
            "expected text item parameter for 'elseifidn' directive");
      return TokError("expected text item parameter for 'elseifdif' directive");
    }

    if (CaseInsensitive)
      TheCondState.CondMet =
          ExpectEqual == (StringRef(String1).equals_insensitive(String2));
    else
      TheCondState.CondMet = ExpectEqual == (String1 == String2);
    TheCondState.Ignore = !TheCondState.CondMet;
  }

  return false;
}

/// parseDirectiveElse
/// ::= else
bool MasmParser::parseDirectiveElse(SMLoc DirectiveLoc) {
  if (parseEOL())
    return true;

  if (TheCondState.TheCond != AsmCond::IfCond &&
      TheCondState.TheCond != AsmCond::ElseIfCond)
    return Error(DirectiveLoc, "Encountered an else that doesn't follow an if"
                               " or an elseif");
  TheCondState.TheCond = AsmCond::ElseCond;
  bool LastIgnoreState = false;
  if (!TheCondStack.empty())
    LastIgnoreState = TheCondStack.back().Ignore;
  if (LastIgnoreState || TheCondState.CondMet)
    TheCondState.Ignore = true;
  else
    TheCondState.Ignore = false;

  return false;
}

/// parseDirectiveEnd
/// ::= end
bool MasmParser::parseDirectiveEnd(SMLoc DirectiveLoc) {
  // END [start]: the start address becomes the image entry point.
  if (getTok().isNot(AsmToken::EndOfStatement)) {
    StringRef Entry;
    SMLoc EntryLoc = getTok().getLoc();
    if (parseIdentifier(Entry))
      return Error(EntryLoc, "expected start address in 'end' directive");
    emitLinkerDirective((" /ENTRY:" + Entry).str());
  }
  if (parseEOL())
    return true;

  while (Lexer.isNot(AsmToken::Eof))
    Lexer.Lex();

  return false;
}

/// parseDirectiveError
///   ::= .err [message]
bool MasmParser::parseDirectiveError(SMLoc DirectiveLoc) {
  if (!TheCondStack.empty()) {
    if (TheCondStack.back().Ignore) {
      eatToEndOfStatement();
      return false;
    }
  }

  std::string Message = ".err directive invoked in source file";
  if (Lexer.isNot(AsmToken::EndOfStatement))
    Message = parseStringTo(AsmToken::EndOfStatement);
  Lex();

  return Error(DirectiveLoc, Message);
}

/// parseDirectiveErrorIfb
///   ::= .errb textitem[, message]
bool MasmParser::parseDirectiveErrorIfb(SMLoc DirectiveLoc, bool ExpectBlank) {
  if (!TheCondStack.empty()) {
    if (TheCondStack.back().Ignore) {
      eatToEndOfStatement();
      return false;
    }
  }

  std::string Text;
  if (parseTextItem(Text))
    return Error(getTok().getLoc(), "missing text item in '.errb' directive");

  std::string Message = ".errb directive invoked in source file";
  if (Lexer.isNot(AsmToken::EndOfStatement)) {
    if (parseToken(AsmToken::Comma))
      return addErrorSuffix(" in '.errb' directive");
    Message = parseStringTo(AsmToken::EndOfStatement);
  }
  Lex();

  if (Text.empty() == ExpectBlank)
    return Error(DirectiveLoc, Message);
  return false;
}

/// parseDirectiveErrorIfdef
///   ::= .errdef name[, message]
bool MasmParser::parseDirectiveErrorIfdef(SMLoc DirectiveLoc,
                                          bool ExpectDefined) {
  if (!TheCondStack.empty()) {
    if (TheCondStack.back().Ignore) {
      eatToEndOfStatement();
      return false;
    }
  }

  bool IsDefined = false;
  MCRegister Reg;
  SMLoc StartLoc, EndLoc;
  IsDefined =
      getTargetParser().tryParseRegister(Reg, StartLoc, EndLoc).isSuccess();
  if (!IsDefined) {
    StringRef Name;
    if (check(parseIdentifier(Name), "expected identifier after '.errdef'"))
      return true;

    if (BuiltinSymbolMap.contains(Name.lower())) {
      IsDefined = true;
    } else if (Variables.contains(Name.lower())) {
      IsDefined = true;
    } else {
      MCSymbol *Sym = getContext().lookupSymbol(Name);
      IsDefined = (Sym && !Sym->isUndefined());
    }
  }

  std::string Message = ".errdef directive invoked in source file";
  if (Lexer.isNot(AsmToken::EndOfStatement)) {
    if (parseToken(AsmToken::Comma))
      return addErrorSuffix(" in '.errdef' directive");
    Message = parseStringTo(AsmToken::EndOfStatement);
  }
  Lex();

  if (IsDefined == ExpectDefined)
    return Error(DirectiveLoc, Message);
  return false;
}

/// parseDirectiveErrorIfidn
///   ::= .erridn textitem, textitem[, message]
bool MasmParser::parseDirectiveErrorIfidn(SMLoc DirectiveLoc, bool ExpectEqual,
                                          bool CaseInsensitive) {
  if (!TheCondStack.empty()) {
    if (TheCondStack.back().Ignore) {
      eatToEndOfStatement();
      return false;
    }
  }

  std::string String1, String2;

  if (parseTextItem(String1)) {
    if (ExpectEqual)
      return TokError("expected string parameter for '.erridn' directive");
    return TokError("expected string parameter for '.errdif' directive");
  }

  if (Lexer.isNot(AsmToken::Comma)) {
    if (ExpectEqual)
      return TokError(
          "expected comma after first string for '.erridn' directive");
    return TokError(
        "expected comma after first string for '.errdif' directive");
  }
  Lex();

  if (parseTextItem(String2)) {
    if (ExpectEqual)
      return TokError("expected string parameter for '.erridn' directive");
    return TokError("expected string parameter for '.errdif' directive");
  }

  std::string Message;
  if (ExpectEqual)
    Message = ".erridn directive invoked in source file";
  else
    Message = ".errdif directive invoked in source file";
  if (Lexer.isNot(AsmToken::EndOfStatement)) {
    if (parseToken(AsmToken::Comma))
      return addErrorSuffix(" in '.erridn' directive");
    Message = parseStringTo(AsmToken::EndOfStatement);
  }
  Lex();

  if (CaseInsensitive)
    TheCondState.CondMet =
        ExpectEqual == (StringRef(String1).equals_insensitive(String2));
  else
    TheCondState.CondMet = ExpectEqual == (String1 == String2);
  TheCondState.Ignore = !TheCondState.CondMet;

  if ((CaseInsensitive &&
       ExpectEqual == StringRef(String1).equals_insensitive(String2)) ||
      (ExpectEqual == (String1 == String2)))
    return Error(DirectiveLoc, Message);
  return false;
}

/// parseDirectiveErrorIfe
///   ::= .erre expression[, message]
bool MasmParser::parseDirectiveErrorIfe(SMLoc DirectiveLoc, bool ExpectZero) {
  if (!TheCondStack.empty()) {
    if (TheCondStack.back().Ignore) {
      eatToEndOfStatement();
      return false;
    }
  }

  int64_t ExprValue;
  if (parseAbsoluteExpression(ExprValue))
    return addErrorSuffix(" in '.erre' directive");

  std::string Message = ".erre directive invoked in source file";
  if (Lexer.isNot(AsmToken::EndOfStatement)) {
    if (parseToken(AsmToken::Comma))
      return addErrorSuffix(" in '.erre' directive");
    Message = parseStringTo(AsmToken::EndOfStatement);
  }
  Lex();

  if ((ExprValue == 0) == ExpectZero)
    return Error(DirectiveLoc, Message);
  return false;
}

/// parseDirectiveEndIf
/// ::= .endif
bool MasmParser::parseDirectiveEndIf(SMLoc DirectiveLoc) {
  if (parseEOL())
    return true;

  if ((TheCondState.TheCond == AsmCond::NoCond) || TheCondStack.empty())
    return Error(DirectiveLoc, "Encountered a .endif that doesn't follow "
                               "an .if or .else");
  if (!TheCondStack.empty()) {
    TheCondState = TheCondStack.back();
    TheCondStack.pop_back();
  }

  return false;
}

void MasmParser::initializeDirectiveKindMap() {
  DirectiveKindMap["="] = DK_ASSIGN;
  DirectiveKindMap["equ"] = DK_EQU;
  DirectiveKindMap["textequ"] = DK_TEXTEQU;
  DirectiveKindMap["catstr"] = DK_CATSTR;
  DirectiveKindMap["substr"] = DK_SUBSTR;
  DirectiveKindMap["instr"] = DK_INSTR;
  DirectiveKindMap["sizestr"] = DK_SIZESTR;
  DirectiveKindMap[".if"] = DK_HLL_IF;
  DirectiveKindMap[".elseif"] = DK_HLL_ELSEIF;
  DirectiveKindMap[".else"] = DK_HLL_ELSE;
  DirectiveKindMap[".endif"] = DK_HLL_ENDIF;
  DirectiveKindMap[".while"] = DK_HLL_WHILE;
  DirectiveKindMap[".endw"] = DK_HLL_ENDW;
  DirectiveKindMap[".repeat"] = DK_HLL_REPEAT;
  DirectiveKindMap[".until"] = DK_HLL_UNTIL;
  DirectiveKindMap[".untilcxz"] = DK_HLL_UNTILCXZ;
  DirectiveKindMap[".break"] = DK_HLL_BREAK;
  DirectiveKindMap[".continue"] = DK_HLL_CONTINUE;
  // "assume" is handled by the target parser (register types).
  DirectiveKindMap["assume"] = DK_ASSUME;
  DirectiveKindMap["tbyte"] = DK_TBYTE;
  DirectiveKindMap["dt"] = DK_TBYTE;
  DirectiveKindMap["mmword"] = DK_MMWORD;
  DirectiveKindMap["oword"] = DK_OWORD;
  DirectiveKindMap["xmmword"] = DK_OWORD;
  DirectiveKindMap["ymmword"] = DK_YMMWORD;
  DirectiveKindMap["zmmword"] = DK_ZMMWORD;
  DirectiveKindMap["typedef"] = DK_TYPEDEF;
  DirectiveKindMap["record"] = DK_RECORD;
  DirectiveKindMap["label"] = DK_LABEL;
  DirectiveKindMap["externdef"] = DK_EXTERNDEF;
  DirectiveKindMap["comm"] = DK_MASM_COMM;
  DirectiveKindMap["proto"] = DK_PROTO;
  DirectiveKindMap["proc"] = DK_PROC;
  DirectiveKindMap["endp"] = DK_ENDP;
  DirectiveKindMap["local"] = DK_LOCAL;
  DirectiveKindMap["invoke"] = DK_INVOKE;
  DirectiveKindMap["option"] = DK_OPTION;
  DirectiveKindMap[".model"] = DK_MODEL;
  DirectiveKindMap["goto"] = DK_GOTO;
  DirectiveKindMap["pushcontext"] = DK_PUSHCONTEXT;
  DirectiveKindMap["popcontext"] = DK_POPCONTEXT;
  DirectiveKindMap["if1"] = DK_IF1;
  DirectiveKindMap["if2"] = DK_IF2;
  DirectiveKindMap["elseif1"] = DK_ELSEIF1;
  DirectiveKindMap["elseif2"] = DK_ELSEIF2;
  DirectiveKindMap[".err1"] = DK_ERR1;
  DirectiveKindMap[".err2"] = DK_ERR2;
  DirectiveKindMap[".safeseh"] = DK_SAFESEH;
  DirectiveKindMap["includelib"] = DK_INCLUDELIB;
  DirectiveKindMap[".const"] = DK_CONST;
  DirectiveKindMap[".fardata"] = DK_FARDATA;
  DirectiveKindMap[".fardata?"] = DK_FARDATA_UN;
  DirectiveKindMap[".stack"] = DK_STACK;
  DirectiveKindMap[".startup"] = DK_STARTUP;
  DirectiveKindMap[".exit"] = DK_EXIT;
  DirectiveKindMap["group"] = DK_GROUP;
  // DirectiveKindMap[".ascii"] = DK_ASCII;
  // DirectiveKindMap[".asciz"] = DK_ASCIZ;
  // DirectiveKindMap[".string"] = DK_STRING;
  DirectiveKindMap["byte"] = DK_BYTE;
  DirectiveKindMap["sbyte"] = DK_SBYTE;
  DirectiveKindMap["word"] = DK_WORD;
  DirectiveKindMap["sword"] = DK_SWORD;
  DirectiveKindMap["dword"] = DK_DWORD;
  DirectiveKindMap["sdword"] = DK_SDWORD;
  DirectiveKindMap["fword"] = DK_FWORD;
  DirectiveKindMap["qword"] = DK_QWORD;
  DirectiveKindMap["sqword"] = DK_SQWORD;
  DirectiveKindMap["real4"] = DK_REAL4;
  DirectiveKindMap["real8"] = DK_REAL8;
  DirectiveKindMap["real10"] = DK_REAL10;
  DirectiveKindMap["align"] = DK_ALIGN;
  DirectiveKindMap["even"] = DK_EVEN;
  DirectiveKindMap["org"] = DK_ORG;
  DirectiveKindMap["extern"] = DK_EXTERN;
  DirectiveKindMap["extrn"] = DK_EXTERN;
  DirectiveKindMap["public"] = DK_PUBLIC;
  // DirectiveKindMap[".comm"] = DK_COMM;
  DirectiveKindMap["comment"] = DK_COMMENT;
  DirectiveKindMap["include"] = DK_INCLUDE;
  DirectiveKindMap["repeat"] = DK_REPEAT;
  DirectiveKindMap["rept"] = DK_REPEAT;
  DirectiveKindMap["while"] = DK_WHILE;
  DirectiveKindMap["for"] = DK_FOR;
  DirectiveKindMap["irp"] = DK_FOR;
  DirectiveKindMap["forc"] = DK_FORC;
  DirectiveKindMap["irpc"] = DK_FORC;
  DirectiveKindMap["if"] = DK_IF;
  DirectiveKindMap["ife"] = DK_IFE;
  DirectiveKindMap["ifb"] = DK_IFB;
  DirectiveKindMap["ifnb"] = DK_IFNB;
  DirectiveKindMap["ifdef"] = DK_IFDEF;
  DirectiveKindMap["ifndef"] = DK_IFNDEF;
  DirectiveKindMap["ifdif"] = DK_IFDIF;
  DirectiveKindMap["ifdifi"] = DK_IFDIFI;
  DirectiveKindMap["ifidn"] = DK_IFIDN;
  DirectiveKindMap["ifidni"] = DK_IFIDNI;
  DirectiveKindMap["elseif"] = DK_ELSEIF;
  DirectiveKindMap["elseifdef"] = DK_ELSEIFDEF;
  DirectiveKindMap["elseifndef"] = DK_ELSEIFNDEF;
  DirectiveKindMap["elseifdif"] = DK_ELSEIFDIF;
  DirectiveKindMap["elseifidn"] = DK_ELSEIFIDN;
  DirectiveKindMap["else"] = DK_ELSE;
  DirectiveKindMap["end"] = DK_END;
  DirectiveKindMap["endif"] = DK_ENDIF;
  // DirectiveKindMap[".file"] = DK_FILE;
  // DirectiveKindMap[".line"] = DK_LINE;
  // DirectiveKindMap[".loc"] = DK_LOC;
  // DirectiveKindMap[".stabs"] = DK_STABS;
  // DirectiveKindMap[".cv_file"] = DK_CV_FILE;
  // DirectiveKindMap[".cv_func_id"] = DK_CV_FUNC_ID;
  // DirectiveKindMap[".cv_loc"] = DK_CV_LOC;
  // DirectiveKindMap[".cv_linetable"] = DK_CV_LINETABLE;
  // DirectiveKindMap[".cv_inline_linetable"] = DK_CV_INLINE_LINETABLE;
  // DirectiveKindMap[".cv_inline_site_id"] = DK_CV_INLINE_SITE_ID;
  // DirectiveKindMap[".cv_def_range"] = DK_CV_DEF_RANGE;
  // DirectiveKindMap[".cv_string"] = DK_CV_STRING;
  // DirectiveKindMap[".cv_stringtable"] = DK_CV_STRINGTABLE;
  // DirectiveKindMap[".cv_filechecksums"] = DK_CV_FILECHECKSUMS;
  // DirectiveKindMap[".cv_filechecksumoffset"] = DK_CV_FILECHECKSUM_OFFSET;
  // DirectiveKindMap[".cv_fpo_data"] = DK_CV_FPO_DATA;
  // DirectiveKindMap[".cfi_sections"] = DK_CFI_SECTIONS;
  // DirectiveKindMap[".cfi_startproc"] = DK_CFI_STARTPROC;
  // DirectiveKindMap[".cfi_endproc"] = DK_CFI_ENDPROC;
  // DirectiveKindMap[".cfi_def_cfa"] = DK_CFI_DEF_CFA;
  // DirectiveKindMap[".cfi_def_cfa_offset"] = DK_CFI_DEF_CFA_OFFSET;
  // DirectiveKindMap[".cfi_adjust_cfa_offset"] = DK_CFI_ADJUST_CFA_OFFSET;
  // DirectiveKindMap[".cfi_def_cfa_register"] = DK_CFI_DEF_CFA_REGISTER;
  // DirectiveKindMap[".cfi_offset"] = DK_CFI_OFFSET;
  // DirectiveKindMap[".cfi_rel_offset"] = DK_CFI_REL_OFFSET;
  // DirectiveKindMap[".cfi_llvm_register_pair"] = DK_CFI_LLVM_REGISTER_PAIR;
  // DirectiveKindMap[".cfi_llvm_vector_registers"] =
  //   DK_CFI_LLVM_VECTOR_REGISTERS;
  // DirectiveKindMap[".cfi_llvm_vector_offset"] = DK_CFI_LLVM_VECTOR_OFFSET;
  // DirectiveKindMap[".cfi_personality"] = DK_CFI_PERSONALITY;
  // DirectiveKindMap[".cfi_lsda"] = DK_CFI_LSDA;
  // DirectiveKindMap[".cfi_remember_state"] = DK_CFI_REMEMBER_STATE;
  // DirectiveKindMap[".cfi_restore_state"] = DK_CFI_RESTORE_STATE;
  // DirectiveKindMap[".cfi_same_value"] = DK_CFI_SAME_VALUE;
  // DirectiveKindMap[".cfi_restore"] = DK_CFI_RESTORE;
  // DirectiveKindMap[".cfi_escape"] = DK_CFI_ESCAPE;
  // DirectiveKindMap[".cfi_return_column"] = DK_CFI_RETURN_COLUMN;
  // DirectiveKindMap[".cfi_signal_frame"] = DK_CFI_SIGNAL_FRAME;
  // DirectiveKindMap[".cfi_undefined"] = DK_CFI_UNDEFINED;
  // DirectiveKindMap[".cfi_register"] = DK_CFI_REGISTER;
  // DirectiveKindMap[".cfi_window_save"] = DK_CFI_WINDOW_SAVE;
  // DirectiveKindMap[".cfi_b_key_frame"] = DK_CFI_B_KEY_FRAME;
  // DirectiveKindMap[".cfi_val_offset"] = DK_CFI_VAL_OFFSET;
  DirectiveKindMap["macro"] = DK_MACRO;
  DirectiveKindMap["exitm"] = DK_EXITM;
  DirectiveKindMap["endm"] = DK_ENDM;
  DirectiveKindMap["purge"] = DK_PURGE;
  DirectiveKindMap[".err"] = DK_ERR;
  DirectiveKindMap[".errb"] = DK_ERRB;
  DirectiveKindMap[".errnb"] = DK_ERRNB;
  DirectiveKindMap[".errdef"] = DK_ERRDEF;
  DirectiveKindMap[".errndef"] = DK_ERRNDEF;
  DirectiveKindMap[".errdif"] = DK_ERRDIF;
  DirectiveKindMap[".errdifi"] = DK_ERRDIFI;
  DirectiveKindMap[".erridn"] = DK_ERRIDN;
  DirectiveKindMap[".erridni"] = DK_ERRIDNI;
  DirectiveKindMap[".erre"] = DK_ERRE;
  DirectiveKindMap[".errnz"] = DK_ERRNZ;
  DirectiveKindMap[".pushframe"] = DK_PUSHFRAME;
  DirectiveKindMap[".pushreg"] = DK_PUSHREG;
  DirectiveKindMap[".push2reg"] = DK_PUSH2REGS;
  DirectiveKindMap[".pop2reg"] = DK_PUSH2REGS;
  DirectiveKindMap[".popreg"] = DK_PUSHREG;
  DirectiveKindMap[".savereg"] = DK_SAVEREG;
  DirectiveKindMap[".restorereg"] = DK_SAVEREG;
  DirectiveKindMap[".savexmm128"] = DK_SAVEXMM128;
  DirectiveKindMap[".restorexmm128"] = DK_SAVEXMM128;
  DirectiveKindMap[".setframe"] = DK_SETFRAME;
  DirectiveKindMap[".unsetframe"] = DK_SETFRAME;
  DirectiveKindMap[".radix"] = DK_RADIX;
  DirectiveKindMap["db"] = DK_DB;
  DirectiveKindMap["dd"] = DK_DD;
  DirectiveKindMap["df"] = DK_DF;
  DirectiveKindMap["dq"] = DK_DQ;
  DirectiveKindMap["dw"] = DK_DW;
  DirectiveKindMap["echo"] = DK_ECHO;
  DirectiveKindMap["struc"] = DK_STRUCT;
  DirectiveKindMap["struct"] = DK_STRUCT;
  DirectiveKindMap["union"] = DK_UNION;
  DirectiveKindMap["ends"] = DK_ENDS;
}

bool MasmParser::isMacroLikeDirective() {
  if (getLexer().is(AsmToken::Identifier)) {
    bool IsMacroLike = StringSwitch<bool>(getTok().getIdentifier())
                           .CasesLower({"repeat", "rept"}, true)
                           .CaseLower("while", true)
                           .CasesLower({"for", "irp"}, true)
                           .CasesLower({"forc", "irpc"}, true)
                           .Default(false);
    if (IsMacroLike)
      return true;
  }
  if (peekTok().is(AsmToken::Identifier) &&
      peekTok().getIdentifier().equals_insensitive("macro"))
    return true;

  return false;
}

MCAsmMacro *MasmParser::parseMacroLikeBody(SMLoc DirectiveLoc) {
  AsmToken EndToken, StartToken = getTok();

  unsigned NestLevel = 0;
  while (true) {
    // Check whether we have reached the end of the file.
    if (getLexer().is(AsmToken::Eof)) {
      printError(DirectiveLoc, "no matching 'endm' in definition");
      return nullptr;
    }

    if (isMacroLikeDirective())
      ++NestLevel;

    // Otherwise, check whether we have reached the endm.
    if (Lexer.is(AsmToken::Identifier) &&
        getTok().getIdentifier().equals_insensitive("endm")) {
      if (NestLevel == 0) {
        EndToken = getTok();
        Lex();
        if (Lexer.isNot(AsmToken::EndOfStatement)) {
          printError(getTok().getLoc(), "unexpected token in 'endm' directive");
          return nullptr;
        }
        break;
      }
      --NestLevel;
    }

    // Otherwise, scan till the end of the statement.
    eatToEndOfStatement();
  }

  const char *BodyStart = StartToken.getLoc().getPointer();
  const char *BodyEnd = EndToken.getLoc().getPointer();
  StringRef Body = StringRef(BodyStart, BodyEnd - BodyStart);

  // We Are Anonymous.
  MacroLikeBodies.emplace_back(StringRef(), Body, MCAsmMacroParameters());
  return &MacroLikeBodies.back();
}

bool MasmParser::expandStatement(SMLoc Loc) {
  std::string Body = parseStringTo(AsmToken::EndOfStatement);
  SMLoc EndLoc = getTok().getLoc();

  MCAsmMacroParameters Parameters;
  MCAsmMacroArguments Arguments;

  StringMap<std::string> BuiltinValues;
  for (const auto &S : BuiltinSymbolMap) {
    const BuiltinSymbol &Sym = S.getValue();
    if (std::optional<std::string> Text = evaluateBuiltinTextMacro(Sym, Loc)) {
      BuiltinValues[S.getKey().lower()] = std::move(*Text);
    }
  }
  for (const auto &B : BuiltinValues) {
    MCAsmMacroParameter P;
    MCAsmMacroArgument A;
    P.Name = B.getKey();
    P.Required = true;
    A.push_back(AsmToken(AsmToken::String, B.getValue()));

    Parameters.push_back(std::move(P));
    Arguments.push_back(std::move(A));
  }

  for (const auto &V : Variables) {
    const Variable &Var = V.getValue();
    if (Var.IsText) {
      MCAsmMacroParameter P;
      MCAsmMacroArgument A;
      P.Name = Var.Name;
      P.Required = true;
      A.push_back(AsmToken(AsmToken::String, Var.TextValue));

      Parameters.push_back(std::move(P));
      Arguments.push_back(std::move(A));
    }
  }
  MacroLikeBodies.emplace_back(StringRef(), Body, Parameters);
  MCAsmMacro M = MacroLikeBodies.back();

  // Expand the statement in a new buffer.
  SmallString<80> Buf;
  raw_svector_ostream OS(Buf);
  if (expandMacro(OS, M.Body, M.Parameters, Arguments, M.Locals, EndLoc))
    return true;
  std::unique_ptr<MemoryBuffer> Expansion =
      MemoryBuffer::getMemBufferCopy(OS.str(), "<expansion>");

  // Jump to the expanded statement and prime the lexer.
  CurBuffer = SrcMgr.AddNewSourceBuffer(std::move(Expansion), EndLoc);
  Lexer.setBuffer(SrcMgr.getMemoryBuffer(CurBuffer)->getBuffer());
  EndStatementAtEOFStack.push_back(false);
  Lex();
  return false;
}

void MasmParser::instantiateMacroLikeBody(MCAsmMacro *M, SMLoc DirectiveLoc,
                                          raw_svector_ostream &OS) {
  instantiateMacroLikeBody(M, DirectiveLoc, /*ExitLoc=*/getTok().getLoc(), OS);
}
void MasmParser::instantiateMacroLikeBody(MCAsmMacro *M, SMLoc DirectiveLoc,
                                          SMLoc ExitLoc,
                                          raw_svector_ostream &OS) {
  OS << "endm\n";

  std::unique_ptr<MemoryBuffer> Instantiation =
      MemoryBuffer::getMemBufferCopy(OS.str(), "<instantiation>");

  // Create the macro instantiation object and add to the current macro
  // instantiation stack.
  MacroInstantiation *MI = new MacroInstantiation{DirectiveLoc, CurBuffer,
                                                  ExitLoc, TheCondStack.size()};
  ActiveMacros.push_back(MI);

  // Jump to the macro instantiation and prime the lexer.
  CurBuffer = SrcMgr.AddNewSourceBuffer(std::move(Instantiation), SMLoc());
  Lexer.setBuffer(SrcMgr.getMemoryBuffer(CurBuffer)->getBuffer());
  EndStatementAtEOFStack.push_back(true);
  Lex();
}

/// parseDirectiveRepeat
///   ::= ("repeat" | "rept") count
///       body
///     endm
bool MasmParser::parseDirectiveRepeat(SMLoc DirectiveLoc, StringRef Dir) {
  const MCExpr *CountExpr;
  SMLoc CountLoc = getTok().getLoc();
  if (parseExpression(CountExpr))
    return true;

  int64_t Count;
  if (!CountExpr->evaluateAsAbsolute(Count, getStreamer().getAssemblerPtr())) {
    return Error(CountLoc, "unexpected token in '" + Dir + "' directive");
  }

  if (check(Count < 0, CountLoc, "Count is negative") || parseEOL())
    return true;

  // Lex the repeat definition.
  MCAsmMacro *M = parseMacroLikeBody(DirectiveLoc);
  if (!M)
    return true;

  // Macro instantiation is lexical, unfortunately. We construct a new buffer
  // to hold the macro body with substitutions.
  SmallString<256> Buf;
  raw_svector_ostream OS(Buf);
  while (Count--) {
    if (expandMacro(OS, M->Body, {}, {}, M->Locals, getTok().getLoc()))
      return true;
  }
  instantiateMacroLikeBody(M, DirectiveLoc, OS);

  return false;
}

/// parseDirectiveWhile
/// ::= "while" expression
///       body
///     endm
bool MasmParser::parseDirectiveWhile(SMLoc DirectiveLoc) {
  const MCExpr *CondExpr;
  SMLoc CondLoc = getTok().getLoc();
  if (parseExpression(CondExpr))
    return true;

  // Lex the repeat definition.
  MCAsmMacro *M = parseMacroLikeBody(DirectiveLoc);
  if (!M)
    return true;

  // Macro instantiation is lexical, unfortunately. We construct a new buffer
  // to hold the macro body with substitutions.
  SmallString<256> Buf;
  raw_svector_ostream OS(Buf);
  int64_t Condition;
  if (!CondExpr->evaluateAsAbsolute(Condition, getStreamer().getAssemblerPtr()))
    return Error(CondLoc, "expected absolute expression in 'while' directive");
  if (Condition) {
    // Instantiate the macro, then resume at this directive to recheck the
    // condition.
    if (expandMacro(OS, M->Body, {}, {}, M->Locals, getTok().getLoc()))
      return true;
    instantiateMacroLikeBody(M, DirectiveLoc, /*ExitLoc=*/DirectiveLoc, OS);
  }

  return false;
}

/// parseDirectiveFor
/// ::= ("for" | "irp") symbol [":" qualifier], <values>
///       body
///     endm
bool MasmParser::parseDirectiveFor(SMLoc DirectiveLoc, StringRef Dir) {
  MCAsmMacroParameter Parameter;
  MCAsmMacroArguments A;
  if (check(parseIdentifier(Parameter.Name),
            "expected identifier in '" + Dir + "' directive"))
    return true;

  // Parse optional qualifier (default value, or "req")
  if (parseOptionalToken(AsmToken::Colon)) {
    if (parseOptionalToken(AsmToken::Equal)) {
      // Default value
      SMLoc ParamLoc;

      ParamLoc = Lexer.getLoc();
      if (parseMacroArgument(nullptr, Parameter.Value))
        return true;
    } else {
      SMLoc QualLoc;
      StringRef Qualifier;

      QualLoc = Lexer.getLoc();
      if (parseIdentifier(Qualifier))
        return Error(QualLoc, "missing parameter qualifier for "
                              "'" +
                                  Parameter.Name + "' in '" + Dir +
                                  "' directive");

      if (Qualifier.equals_insensitive("req"))
        Parameter.Required = true;
      else
        return Error(QualLoc,
                     Qualifier + " is not a valid parameter qualifier for '" +
                         Parameter.Name + "' in '" + Dir + "' directive");
    }
  }

  if (parseToken(AsmToken::Comma,
                 "expected comma in '" + Dir + "' directive") ||
      parseToken(AsmToken::Less,
                 "values in '" + Dir +
                     "' directive must be enclosed in angle brackets"))
    return true;

  while (true) {
    A.emplace_back();
    if (parseMacroArgument(&Parameter, A.back(), /*EndTok=*/AsmToken::Greater))
      return addErrorSuffix(" in arguments for '" + Dir + "' directive");

    // If we see a comma, continue, and allow line continuation.
    if (!parseOptionalToken(AsmToken::Comma))
      break;
    parseOptionalToken(AsmToken::EndOfStatement);
  }

  if (parseToken(AsmToken::Greater,
                 "values in '" + Dir +
                     "' directive must be enclosed in angle brackets") ||
      parseEOL())
    return true;

  // Lex the for definition.
  MCAsmMacro *M = parseMacroLikeBody(DirectiveLoc);
  if (!M)
    return true;

  // Macro instantiation is lexical, unfortunately. We construct a new buffer
  // to hold the macro body with substitutions.
  SmallString<256> Buf;
  raw_svector_ostream OS(Buf);

  for (const MCAsmMacroArgument &Arg : A) {
    if (expandMacro(OS, M->Body, Parameter, Arg, M->Locals, getTok().getLoc()))
      return true;
  }

  instantiateMacroLikeBody(M, DirectiveLoc, OS);

  return false;
}

/// parseDirectiveForc
/// ::= ("forc" | "irpc") symbol, <string>
///       body
///     endm
bool MasmParser::parseDirectiveForc(SMLoc DirectiveLoc, StringRef Directive) {
  MCAsmMacroParameter Parameter;

  std::string Argument;
  if (check(parseIdentifier(Parameter.Name),
            "expected identifier in '" + Directive + "' directive") ||
      parseToken(AsmToken::Comma,
                 "expected comma in '" + Directive + "' directive"))
    return true;
  if (parseAngleBracketString(Argument)) {
    // Match ml64.exe; treat all characters to end of statement as a string,
    // ignoring comment markers, then discard anything following a space (using
    // the C locale).
    Argument = parseStringTo(AsmToken::EndOfStatement);
    if (getTok().is(AsmToken::EndOfStatement))
      Argument += getTok().getString();
    size_t End = 0;
    for (; End < Argument.size(); ++End) {
      if (isSpace(Argument[End]))
        break;
    }
    Argument.resize(End);
  }
  if (parseEOL())
    return true;

  // Lex the irpc definition.
  MCAsmMacro *M = parseMacroLikeBody(DirectiveLoc);
  if (!M)
    return true;

  // Macro instantiation is lexical, unfortunately. We construct a new buffer
  // to hold the macro body with substitutions.
  SmallString<256> Buf;
  raw_svector_ostream OS(Buf);

  StringRef Values(Argument);
  for (std::size_t I = 0, End = Values.size(); I != End; ++I) {
    MCAsmMacroArgument Arg;
    Arg.emplace_back(AsmToken::Identifier, Values.substr(I, 1));

    if (expandMacro(OS, M->Body, Parameter, Arg, M->Locals, getTok().getLoc()))
      return true;
  }

  instantiateMacroLikeBody(M, DirectiveLoc, OS);

  return false;
}

bool MasmParser::parseDirectiveMSEmit(SMLoc IDLoc, ParseStatementInfo &Info,
                                      size_t Len) {
  const MCExpr *Value;
  SMLoc ExprLoc = getLexer().getLoc();
  if (parseExpression(Value))
    return true;
  const MCConstantExpr *MCE = dyn_cast<MCConstantExpr>(Value);
  if (!MCE)
    return Error(ExprLoc, "unexpected expression in _emit");
  uint64_t IntValue = MCE->getValue();
  if (!isUInt<8>(IntValue) && !isInt<8>(IntValue))
    return Error(ExprLoc, "literal value out of range for directive");

  Info.AsmRewrites->emplace_back(AOK_Emit, IDLoc, Len);
  return false;
}

bool MasmParser::parseDirectiveMSAlign(SMLoc IDLoc, ParseStatementInfo &Info) {
  const MCExpr *Value;
  SMLoc ExprLoc = getLexer().getLoc();
  if (parseExpression(Value))
    return true;
  const MCConstantExpr *MCE = dyn_cast<MCConstantExpr>(Value);
  if (!MCE)
    return Error(ExprLoc, "unexpected expression in align");
  uint64_t IntValue = MCE->getValue();
  if (!isPowerOf2_64(IntValue))
    return Error(ExprLoc, "literal value not a power of two greater then zero");

  Info.AsmRewrites->emplace_back(AOK_Align, IDLoc, 5, Log2_64(IntValue));
  return false;
}

bool MasmParser::parseDirectiveRadix(SMLoc DirectiveLoc) {
  const SMLoc Loc = getLexer().getLoc();
  std::string RadixStringRaw = parseStringTo(AsmToken::EndOfStatement);
  StringRef RadixString = StringRef(RadixStringRaw).trim();
  unsigned Radix;
  if (RadixString.getAsInteger(10, Radix)) {
    return Error(Loc,
                 "radix must be a decimal number in the range 2 to 16; was " +
                     RadixString);
  }
  if (Radix < 2 || Radix > 16)
    return Error(Loc, "radix must be in the range 2 to 16; was " +
                          std::to_string(Radix));
  getLexer().setMasmDefaultRadix(Radix);
  return false;
}

/// parseDirectiveEcho
///   ::= "echo" message
bool MasmParser::parseDirectiveEcho(SMLoc DirectiveLoc) {
  std::string Message = parseStringTo(AsmToken::EndOfStatement);
  llvm::outs() << Message;
  if (!StringRef(Message).ends_with("\n"))
    llvm::outs() << '\n';
  return false;
}

// We are comparing pointers, but the pointers are relative to a single string.
// Thus, this should always be deterministic.
static int rewritesSort(const AsmRewrite *AsmRewriteA,
                        const AsmRewrite *AsmRewriteB) {
  if (AsmRewriteA->Loc.getPointer() < AsmRewriteB->Loc.getPointer())
    return -1;
  if (AsmRewriteB->Loc.getPointer() < AsmRewriteA->Loc.getPointer())
    return 1;

  // It's possible to have a SizeDirective, Imm/ImmPrefix and an Input/Output
  // rewrite to the same location.  Make sure the SizeDirective rewrite is
  // performed first, then the Imm/ImmPrefix and finally the Input/Output.  This
  // ensures the sort algorithm is stable.
  if (AsmRewritePrecedence[AsmRewriteA->Kind] >
      AsmRewritePrecedence[AsmRewriteB->Kind])
    return -1;

  if (AsmRewritePrecedence[AsmRewriteA->Kind] <
      AsmRewritePrecedence[AsmRewriteB->Kind])
    return 1;
  llvm_unreachable("Unstable rewrite sort.");
}

bool MasmParser::defineMacro(StringRef Name, StringRef Value) {
  Variable &Var = Variables[Name.lower()];
  if (Var.Name.empty()) {
    Var.Name = Name;
  } else if (Var.Redefinable == Variable::NOT_REDEFINABLE) {
    return Error(SMLoc(), "invalid variable redefinition");
  } else if (Var.Redefinable == Variable::WARN_ON_REDEFINITION &&
             Warning(SMLoc(), "redefining '" + Name +
                                  "', already defined on the command line")) {
    return true;
  }
  Var.Redefinable = Variable::WARN_ON_REDEFINITION;
  Var.IsText = true;
  Var.TextValue = Value.str();
  return false;
}

bool MasmParser::lookUpField(StringRef Name, AsmFieldInfo &Info) const {
  const std::pair<StringRef, StringRef> BaseMember = Name.split('.');
  const StringRef Base = BaseMember.first, Member = BaseMember.second;
  return lookUpField(Base, Member, Info);
}

bool MasmParser::lookUpField(StringRef Base, StringRef Member,
                             AsmFieldInfo &Info) const {
  if (Base.empty())
    return true;

  AsmFieldInfo BaseInfo;
  if (Base.contains('.') && !lookUpField(Base, BaseInfo))
    Base = BaseInfo.Type.Name;

  auto StructIt = Structs.find(Base.lower());
  auto TypeIt = KnownType.find(Base.lower());
  if (TypeIt != KnownType.end()) {
    StructIt = Structs.find(TypeIt->second.Name.lower());
  }
  if (StructIt != Structs.end())
    return lookUpField(StructIt->second, Member, Info);

  return true;
}

bool MasmParser::lookUpField(const StructInfo &Structure, StringRef Member,
                             AsmFieldInfo &Info) const {
  if (Member.empty()) {
    Info.Type.Name = Structure.Name;
    Info.Type.Size = Structure.Size;
    Info.Type.ElementSize = Structure.Size;
    Info.Type.Length = 1;
    return false;
  }

  std::pair<StringRef, StringRef> Split = Member.split('.');
  const StringRef FieldName = Split.first, FieldMember = Split.second;

  auto StructIt = Structs.find(FieldName.lower());
  if (StructIt != Structs.end())
    return lookUpField(StructIt->second, FieldMember, Info);

  auto FieldIt = Structure.FieldsByName.find(FieldName.lower());
  if (FieldIt == Structure.FieldsByName.end()) {
    auto LIt = Structure.Labels.find(FieldName.lower());
    if (LIt == Structure.Labels.end())
      return true;
    const StructInfo::LabelAlias &L = LIt->second;
    if (!FieldMember.empty()) {
      auto SIt = Structs.find(StringRef(L.TypeName).lower());
      if (L.TypeName.empty() || SIt == Structs.end() ||
          lookUpField(SIt->second, FieldMember, Info))
        return true;
      Info.Offset += L.Offset;
      return false;
    }
    Info.Offset += L.Offset;
    Info.Type.Size = L.Size;
    Info.Type.ElementSize = L.Size;
    Info.Type.Length = 1;
    Info.Type.Name = L.TypeName.empty() ? StringRef() : StringRef(L.TypeName);
    return false;
  }

  const FieldInfo &Field = Structure.Fields[FieldIt->second];
  if (FieldMember.empty()) {
    Info.Offset += Field.Offset;
    Info.Type.Size = Field.SizeOf;
    Info.Type.ElementSize = Field.Type;
    Info.Type.Length = Field.LengthOf;
    if (Field.Contents.FT == FT_STRUCT)
      Info.Type.Name = Field.Contents.StructInfo.Structure.Name;
    else
      Info.Type.Name = "";
    return false;
  }

  if (Field.Contents.FT != FT_STRUCT)
    return true;
  const StructFieldInfo &StructInfo = Field.Contents.StructInfo;

  if (lookUpField(StructInfo.Structure, FieldMember, Info))
    return true;

  Info.Offset += Field.Offset;
  return false;
}

bool MasmParser::lookUpType(StringRef Name, AsmTypeInfo &Info) const {
  MasmType Type;
  if (!resolveType(Name, Type) || !Type.Proto.empty())
    return true;
  Info.Name = Name;
  if (Type.IsStruct)
    Info.Name = Structs.find(StringRef(Type.Name).lower())->second.Name;
  Info.ElementSize = Type.Size;
  Info.Length = 1;
  Info.Size = Type.Size;
  return false;
}

bool MasmParser::parseMSInlineAsm(
    std::string &AsmString, unsigned &NumOutputs, unsigned &NumInputs,
    SmallVectorImpl<std::pair<void *, bool>> &OpDecls,
    SmallVectorImpl<std::string> &Constraints,
    SmallVectorImpl<std::string> &Clobbers, const MCInstrInfo *MII,
    MCInstPrinter *IP, MCAsmParserSemaCallback &SI) {
  SmallVector<void *, 4> InputDecls;
  SmallVector<void *, 4> OutputDecls;
  SmallVector<bool, 4> InputDeclsAddressOf;
  SmallVector<bool, 4> OutputDeclsAddressOf;
  SmallVector<std::string, 4> InputConstraints;
  SmallVector<std::string, 4> OutputConstraints;
  SmallVector<MCRegister, 4> ClobberRegs;

  SmallVector<AsmRewrite, 4> AsmStrRewrites;

  // Prime the lexer.
  Lex();

  // While we have input, parse each statement.
  unsigned InputIdx = 0;
  unsigned OutputIdx = 0;
  while (getLexer().isNot(AsmToken::Eof)) {
    // Parse curly braces marking block start/end.
    if (parseCurlyBlockScope(AsmStrRewrites))
      continue;

    ParseStatementInfo Info(&AsmStrRewrites);
    bool StatementErr = parseStatement(Info, &SI);

    if (StatementErr || Info.ParseError) {
      // Emit pending errors if any exist.
      printPendingErrors();
      return true;
    }

    // No pending error should exist here.
    assert(!hasPendingError() && "unexpected error from parseStatement");

    if (Info.Opcode == ~0U)
      continue;

    const MCInstrDesc &Desc = MII->get(Info.Opcode);

    // Build the list of clobbers, outputs and inputs.
    for (unsigned i = 1, e = Info.ParsedOperands.size(); i != e; ++i) {
      MCParsedAsmOperand &Operand = *Info.ParsedOperands[i];

      // Register operand.
      if (Operand.isReg() && !Operand.needAddressOf() &&
          !getTargetParser().omitRegisterFromClobberLists(Operand.getReg())) {
        unsigned NumDefs = Desc.getNumDefs();
        // Clobber.
        if (NumDefs && Operand.getMCOperandNum() < NumDefs)
          ClobberRegs.push_back(Operand.getReg());
        continue;
      }

      // Expr/Input or Output.
      StringRef SymName = Operand.getSymName();
      if (SymName.empty())
        continue;

      void *OpDecl = Operand.getOpDecl();
      if (!OpDecl)
        continue;

      StringRef Constraint = Operand.getConstraint();
      if (Operand.isImm()) {
        // Offset as immediate.
        if (Operand.isOffsetOfLocal())
          Constraint = "r";
        else
          Constraint = "i";
      }

      bool isOutput = (i == 1) && Desc.mayStore();
      SMLoc Start = SMLoc::getFromPointer(SymName.data());
      if (isOutput) {
        ++InputIdx;
        OutputDecls.push_back(OpDecl);
        OutputDeclsAddressOf.push_back(Operand.needAddressOf());
        OutputConstraints.push_back(("=" + Constraint).str());
        AsmStrRewrites.emplace_back(AOK_Output, Start, SymName.size());
      } else {
        InputDecls.push_back(OpDecl);
        InputDeclsAddressOf.push_back(Operand.needAddressOf());
        InputConstraints.push_back(Constraint.str());
        if (Desc.operands()[i - 1].isBranchTarget())
          AsmStrRewrites.emplace_back(AOK_CallInput, Start, SymName.size());
        else
          AsmStrRewrites.emplace_back(AOK_Input, Start, SymName.size());
      }
    }

    // Consider implicit defs to be clobbers.  Think of cpuid and push.
    llvm::append_range(ClobberRegs, Desc.implicit_defs());
  }

  // Set the number of Outputs and Inputs.
  NumOutputs = OutputDecls.size();
  NumInputs = InputDecls.size();

  // Set the unique clobbers.
  array_pod_sort(ClobberRegs.begin(), ClobberRegs.end());
  ClobberRegs.erase(llvm::unique(ClobberRegs), ClobberRegs.end());
  Clobbers.assign(ClobberRegs.size(), std::string());
  for (unsigned I = 0, E = ClobberRegs.size(); I != E; ++I) {
    raw_string_ostream OS(Clobbers[I]);
    IP->printRegName(OS, ClobberRegs[I]);
  }

  // Merge the various outputs and inputs.  Output are expected first.
  if (NumOutputs || NumInputs) {
    unsigned NumExprs = NumOutputs + NumInputs;
    OpDecls.resize(NumExprs);
    Constraints.resize(NumExprs);
    for (unsigned i = 0; i < NumOutputs; ++i) {
      OpDecls[i] = std::make_pair(OutputDecls[i], OutputDeclsAddressOf[i]);
      Constraints[i] = OutputConstraints[i];
    }
    for (unsigned i = 0, j = NumOutputs; i < NumInputs; ++i, ++j) {
      OpDecls[j] = std::make_pair(InputDecls[i], InputDeclsAddressOf[i]);
      Constraints[j] = InputConstraints[i];
    }
  }

  // Build the IR assembly string.
  std::string AsmStringIR;
  raw_string_ostream OS(AsmStringIR);
  StringRef ASMString =
      SrcMgr.getMemoryBuffer(SrcMgr.getMainFileID())->getBuffer();
  const char *AsmStart = ASMString.begin();
  const char *AsmEnd = ASMString.end();
  array_pod_sort(AsmStrRewrites.begin(), AsmStrRewrites.end(), rewritesSort);
  for (auto I = AsmStrRewrites.begin(), E = AsmStrRewrites.end(); I != E; ++I) {
    const AsmRewrite &AR = *I;
    // Check if this has already been covered by another rewrite...
    if (AR.Done)
      continue;
    AsmRewriteKind Kind = AR.Kind;

    const char *Loc = AR.Loc.getPointer();
    assert(Loc >= AsmStart && "Expected Loc to be at or after Start!");

    // Emit everything up to the immediate/expression.
    if (unsigned Len = Loc - AsmStart)
      OS << StringRef(AsmStart, Len);

    // Skip the original expression.
    if (Kind == AOK_Skip) {
      AsmStart = Loc + AR.Len;
      continue;
    }

    unsigned AdditionalSkip = 0;
    // Rewrite expressions in $N notation.
    switch (Kind) {
    default:
      break;
    case AOK_IntelExpr:
      assert(AR.IntelExp.isValid() && "cannot write invalid intel expression");
      if (AR.IntelExp.NeedBracs)
        OS << "[";
      if (AR.IntelExp.hasBaseReg())
        OS << AR.IntelExp.BaseReg;
      if (AR.IntelExp.hasIndexReg())
        OS << (AR.IntelExp.hasBaseReg() ? " + " : "")
           << AR.IntelExp.IndexReg;
      if (AR.IntelExp.Scale > 1)
        OS << " * $$" << AR.IntelExp.Scale;
      if (AR.IntelExp.hasOffset()) {
        if (AR.IntelExp.hasRegs())
          OS << " + ";
        // Fuse this rewrite with a rewrite of the offset name, if present.
        StringRef OffsetName = AR.IntelExp.OffsetName;
        SMLoc OffsetLoc = SMLoc::getFromPointer(AR.IntelExp.OffsetName.data());
        size_t OffsetLen = OffsetName.size();
        auto rewrite_it = std::find_if(
            I, AsmStrRewrites.end(), [&](const AsmRewrite &FusingAR) {
              return FusingAR.Loc == OffsetLoc && FusingAR.Len == OffsetLen &&
                     (FusingAR.Kind == AOK_Input ||
                      FusingAR.Kind == AOK_CallInput);
            });
        if (rewrite_it == AsmStrRewrites.end()) {
          OS << "offset " << OffsetName;
        } else if (rewrite_it->Kind == AOK_CallInput) {
          OS << "${" << InputIdx++ << ":P}";
          rewrite_it->Done = true;
        } else {
          OS << '$' << InputIdx++;
          rewrite_it->Done = true;
        }
      }
      if (AR.IntelExp.Imm || AR.IntelExp.emitImm())
        OS << (AR.IntelExp.emitImm() ? "$$" : " + $$") << AR.IntelExp.Imm;
      if (AR.IntelExp.NeedBracs)
        OS << "]";
      break;
    case AOK_Label:
      OS << Ctx.getAsmInfo().getInternalSymbolPrefix() << AR.Label;
      break;
    case AOK_Input:
      OS << '$' << InputIdx++;
      break;
    case AOK_CallInput:
      OS << "${" << InputIdx++ << ":P}";
      break;
    case AOK_Output:
      OS << '$' << OutputIdx++;
      break;
    case AOK_SizeDirective:
      switch (AR.Val) {
      default: break;
      case 8:  OS << "byte ptr "; break;
      case 16: OS << "word ptr "; break;
      case 32: OS << "dword ptr "; break;
      case 64: OS << "qword ptr "; break;
      case 80: OS << "xword ptr "; break;
      case 128: OS << "xmmword ptr "; break;
      case 256: OS << "ymmword ptr "; break;
      }
      break;
    case AOK_Emit:
      OS << ".byte";
      break;
    case AOK_Align: {
      // MS alignment directives are measured in bytes. If the native assembler
      // measures alignment in bytes, we can pass it straight through.
      OS << ".align";
      if (getContext().getAsmInfo().getAlignmentIsInBytes())
        break;

      // Alignment is in log2 form, so print that instead and skip the original
      // immediate.
      unsigned Val = AR.Val;
      OS << ' ' << Val;
      assert(Val < 10 && "Expected alignment less then 2^10.");
      AdditionalSkip = (Val < 4) ? 2 : Val < 7 ? 3 : 4;
      break;
    }
    case AOK_EVEN:
      OS << ".even";
      break;
    case AOK_EndOfStatement:
      OS << "\n\t";
      break;
    }

    // Skip the original expression.
    AsmStart = Loc + AR.Len + AdditionalSkip;
  }

  // Emit the remainder of the asm string.
  if (AsmStart != AsmEnd)
    OS << StringRef(AsmStart, AsmEnd - AsmStart);

  AsmString = OS.str();
  return false;
}

void MasmParser::initializeBuiltinSymbolMaps() {
  // Numeric built-ins (supported in all versions)
  BuiltinSymbolMap["@version"] = BI_VERSION;
  BuiltinSymbolMap["@line"] = BI_LINE;
  BuiltinSymbolMap["@unwindversion"] = BI_UNWINDVERSION;

  // Text built-ins (supported in all versions)
  BuiltinSymbolMap["@date"] = BI_DATE;
  BuiltinSymbolMap["@time"] = BI_TIME;
  BuiltinSymbolMap["@filecur"] = BI_FILECUR;
  BuiltinSymbolMap["@filename"] = BI_FILENAME;
  BuiltinSymbolMap["@curseg"] = BI_CURSEG;

  // Function built-ins (supported in all versions)
  BuiltinFunctionMap["@catstr"] = BI_CATSTR;
  BuiltinFunctionMap["@substr"] = BI_SUBSTR;
  BuiltinFunctionMap["@instr"] = BI_INSTR;
  BuiltinFunctionMap["@sizestr"] = BI_SIZESTR;

  // Some built-ins exist only for MASM32 (32-bit x86)
  if (getContext().getSubtargetInfo()->getTargetTriple().getArch() ==
      Triple::x86) {
    // Numeric built-ins
    // BuiltinSymbolMap["@cpu"] = BI_CPU;
    // BuiltinSymbolMap["@interface"] = BI_INTERFACE;
    // BuiltinSymbolMap["@wordsize"] = BI_WORDSIZE;
    // BuiltinSymbolMap["@codesize"] = BI_CODESIZE;
    // BuiltinSymbolMap["@datasize"] = BI_DATASIZE;
    // BuiltinSymbolMap["@model"] = BI_MODEL;

    // Text built-ins
    // BuiltinSymbolMap["@code"] = BI_CODE;
    // BuiltinSymbolMap["@data"] = BI_DATA;
    // BuiltinSymbolMap["@fardata?"] = BI_FARDATA;
    // BuiltinSymbolMap["@stack"] = BI_STACK;
  }
}

const MCExpr *MasmParser::evaluateBuiltinValue(BuiltinSymbol Symbol,
                                               SMLoc StartLoc) {
  switch (Symbol) {
  default:
    return nullptr;
  case BI_VERSION:
    // Match a recent version of ML.EXE.
    return MCConstantExpr::create(1427, getContext());
  case BI_LINE: {
    int64_t Line;
    if (ActiveMacros.empty())
      Line = SrcMgr.FindLineNumber(StartLoc, CurBuffer);
    else
      Line = SrcMgr.FindLineNumber(ActiveMacros.front()->InstantiationLoc,
                                   ActiveMacros.front()->ExitBuffer);
    return MCConstantExpr::create(Line, getContext());
  }
  case BI_UNWINDVERSION:
    return MCConstantExpr::create(getStreamer().getDefaultWinCFIUnwindVersion(),
                                  getContext());
  }
  llvm_unreachable("unhandled built-in symbol");
}

std::optional<std::string>
MasmParser::evaluateBuiltinTextMacro(BuiltinSymbol Symbol, SMLoc StartLoc) {
  switch (Symbol) {
  default:
    return {};
  case BI_DATE: {
    // Current local date, formatted MM/DD/YY
    char TmpBuffer[sizeof("mm/dd/yy")];
    const size_t Len = strftime(TmpBuffer, sizeof(TmpBuffer), "%D", &TM);
    return std::string(TmpBuffer, Len);
  }
  case BI_TIME: {
    // Current local time, formatted HH:MM:SS (24-hour clock)
    char TmpBuffer[sizeof("hh:mm:ss")];
    const size_t Len = strftime(TmpBuffer, sizeof(TmpBuffer), "%T", &TM);
    return std::string(TmpBuffer, Len);
  }
  case BI_FILECUR:
    return SrcMgr
        .getMemoryBuffer(
            ActiveMacros.empty() ? CurBuffer : ActiveMacros.front()->ExitBuffer)
        ->getBufferIdentifier()
        .str();
  case BI_FILENAME:
    return sys::path::stem(SrcMgr.getMemoryBuffer(SrcMgr.getMainFileID())
                               ->getBufferIdentifier())
        .upper();
  case BI_CURSEG:
    return getStreamer().getCurrentSectionOnly()->getName().str();
  }
  llvm_unreachable("unhandled built-in symbol");
}

bool MasmParser::evaluateBuiltinMacroFunction(BuiltinFunction Function,
                                              StringRef Name,
                                              std::string &Res) {
  // Arguments are text items, which expand text macros themselves, so the
  // tokens after '(' and ',' are not expanded lexically.
  if (getTok().isNot(AsmToken::LParen))
    return TokError("invoking macro function '" + Name +
                    "' requires arguments in parentheses");
  Lex(DoNotExpandMacros);

  switch (Function) {
  default:
    return true;
  case BI_CATSTR:
    // @CatStr(text [, text]*): a text item, or the raw tokens of an
    // unbracketed argument.
    while (getTok().isNot(AsmToken::RParen)) {
      std::string Item;
      if (!parseTextItem(Item)) {
        Res += Item;
      } else {
        int Depth = 0;
        while (!getTok().is(AsmToken::EndOfStatement) &&
               !getTok().is(AsmToken::Eof) &&
               !(Depth == 0 && (getTok().is(AsmToken::Comma) ||
                                getTok().is(AsmToken::RParen)))) {
          if (getTok().is(AsmToken::LParen))
            ++Depth;
          else if (getTok().is(AsmToken::RParen))
            --Depth;
          Res += getTok().is(AsmToken::String)
                     ? getTok().getStringContents().str()
                     : getTok().getString().str();
          Lex(DoNotExpandMacros);
        }
      }
      if (!parseTextListComma())
        break;
    }
    break;
  case BI_SUBSTR:
  case BI_INSTR:
  case BI_SIZESTR:
    if (parseStringFunctionArgs(Function, Name, Res))
      return true;
    // The numeric results are re-lexed under the current radix; mark them
    // as decimal when that radix is not 10.
    if (Function != BI_SUBSTR && getLexer().getMasmDefaultRadix() != 10)
      Res += "t";
    break;
  }
  if (getTok().isNot(AsmToken::RParen))
    return TokError("expected ')' in '" + Name + "'");
  Lex(DoNotExpandMacros);
  return false;
}

bool MasmParser::parseStringFunctionArgs(BuiltinFunction Function,
                                         StringRef Name, std::string &Res) {
  auto parseText = [&](std::string &T) -> bool {
    if (parseTextItem(T))
      return TokError("expected text item in '" + Name + "'");
    return false;
  };
  auto parseTextComma = [&]() -> bool {
    if (!parseTextListComma())
      return TokError("expected ',' in '" + Name + "'");
    return false;
  };
  switch (Function) {
  default:
    llvm_unreachable("not a string function");
  case BI_SUBSTR: {
    // SUBSTR text, start [, length]
    std::string Text;
    int64_t Start, Length = -1;
    SMLoc StartLoc;
    if (parseText(Text) ||
        parseToken(AsmToken::Comma, "expected ',' in '" + Name + "'"))
      return true;
    StartLoc = getTok().getLoc();
    if (parseAbsoluteExpression(Start))
      return true;
    if (parseOptionalToken(AsmToken::Comma) && parseAbsoluteExpression(Length))
      return true;
    if (Start < 1 || static_cast<uint64_t>(Start) > Text.size() + 1)
      return Error(StartLoc, "start position out of range in '" + Name + "'");
    uint64_t Avail = Text.size() - (Start - 1);
    if (Length < 0)
      Length = Avail;
    if (static_cast<uint64_t>(Length) > Avail)
      return Error(StartLoc, "length out of range in '" + Name + "'");
    Res = Text.substr(Start - 1, Length);
    return false;
  }
  case BI_INSTR: {
    // INSTR [start,] text1, text2
    int64_t Start = 1;
    std::string Text, Find;
    SMLoc StartLoc = getTok().getLoc();
    if (parseTextItem(Text)) {
      if (parseAbsoluteExpression(Start) || parseTextComma() || parseText(Text))
        return true;
    }
    if (parseTextComma() || parseText(Find))
      return true;
    if (Start < 1 || static_cast<uint64_t>(Start) > Text.size() + 1)
      return Error(StartLoc, "start position out of range in '" + Name + "'");
    size_t Pos = StringRef(Text).find(Find, Start - 1);
    Res = std::to_string(Pos == StringRef::npos ? 0 : Pos + 1);
    return false;
  }
  case BI_SIZESTR: {
    std::string Text;
    if (parseText(Text))
      return true;
    Res = std::to_string(Text.size());
    return false;
  }
  }
}

/// parseDirectiveStringFunction
///  ::= name "catstr" text-item [, text-item]*
///    | name "substr" text-item, start [, length]
///    | name "instr" [start,] text-item, text-item
///    | name "sizestr" text-item
bool MasmParser::parseDirectiveStringFunction(StringRef IDVal, StringRef Name,
                                              DirectiveKind DirKind,
                                              SMLoc NameLoc) {
  if (BuiltinSymbolMap.count(Name.lower()))
    return Error(NameLoc, "cannot redefine a built-in symbol");

  std::string Value;
  bool IsNumber = false;
  switch (DirKind) {
  default:
    llvm_unreachable("not a string directive");
  case DK_CATSTR: {
    std::string Item;
    auto parseItem = [&]() -> bool {
      if (parseTextItem(Item))
        return TokError("expected text item");
      Value += Item;
      return false;
    };
    if (getTok().isNot(AsmToken::EndOfStatement)) {
      do {
        if (parseItem())
          return addErrorSuffix(" in '" + Twine(IDVal) + "' directive");
      } while (parseTextListComma());
    }
    break;
  }
  case DK_SUBSTR:
    if (parseStringFunctionArgs(BI_SUBSTR, IDVal, Value))
      return true;
    break;
  case DK_INSTR:
    IsNumber = true;
    if (parseStringFunctionArgs(BI_INSTR, IDVal, Value))
      return true;
    break;
  case DK_SIZESTR:
    IsNumber = true;
    if (parseStringFunctionArgs(BI_SIZESTR, IDVal, Value))
      return true;
    break;
  }
  if (parseEOL())
    return true;

  Variable &Var = Variables[Name.lower()];
  if (Var.Name.empty())
    Var.Name = Name;
  if (Var.Redefinable == Variable::NOT_REDEFINABLE)
    return Error(NameLoc, "invalid variable redefinition");
  Var.Redefinable = Variable::REDEFINABLE;
  if (!IsNumber) {
    Var.IsText = true;
    Var.TextValue = Value;
    return false;
  }
  int64_t N = 0;
  StringRef(Value).getAsInteger(10, N);
  Var.IsText = false;
  Var.TextValue.clear();
  auto *Sym = static_cast<MCSymbolCOFF *>(getContext().parseSymbol(Var.Name));
  Sym->setRedefinable(true);
  Sym->setVariableValue(MCConstantExpr::create(N, getContext()));
  Sym->setExternal(false);
  return false;
}

std::string MasmParser::newHLLLabel() {
  std::string Label;
  raw_string_ostream(Label) << "@C"
                            << format_hex_no_prefix(++HLLLabelCounter, 4,
                                                    /*Upper=*/true);
  return Label;
}

namespace {
// Position of the first depth-0 occurrence of Op in S, skipping quoted
// strings and parenthesized or bracketed subexpressions.
size_t findTopLevel(StringRef S, StringRef Op, size_t From = 0) {
  int Depth = 0;
  for (size_t I = From; I < S.size(); ++I) {
    char C = S[I];
    if (C == '\'' || C == '"') {
      size_t End = S.find(C, I + 1);
      if (End == StringRef::npos)
        return StringRef::npos;
      I = End;
      continue;
    }
    if (C == '(' || C == '[') {
      ++Depth;
      continue;
    }
    if (C == ')' || C == ']') {
      --Depth;
      continue;
    }
    if (Depth == 0 && S.substr(I).starts_with(Op))
      return I;
  }
  return StringRef::npos;
}

SmallVector<StringRef, 4> splitTopLevel(StringRef S, StringRef Op) {
  SmallVector<StringRef, 4> Parts;
  size_t Start = 0;
  for (size_t Pos = findTopLevel(S, Op); Pos != StringRef::npos;
       Pos = findTopLevel(S, Op, Start)) {
    Parts.push_back(S.slice(Start, Pos).trim());
    Start = Pos + Op.size();
  }
  Parts.push_back(S.substr(Start).trim());
  return Parts;
}

// "(...)" where the parentheses enclose the whole condition.
bool isFullyParenthesized(StringRef S) {
  if (!S.starts_with("(") || !S.ends_with(")"))
    return false;
  int Depth = 0;
  for (size_t I = 0; I < S.size(); ++I) {
    if (S[I] == '(')
      ++Depth;
    else if (S[I] == ')' && --Depth == 0)
      return I == S.size() - 1;
  }
  return false;
}

StringRef invertCondCode(StringRef CC) {
  return StringSwitch<StringRef>(CC)
      .Case("e", "ne")
      .Case("ne", "e")
      .Case("b", "ae")
      .Case("ae", "b")
      .Case("be", "a")
      .Case("a", "be")
      .Case("l", "ge")
      .Case("ge", "l")
      .Case("le", "g")
      .Case("g", "le")
      .Case("c", "nc")
      .Case("nc", "c")
      .Case("z", "nz")
      .Case("nz", "z")
      .Case("s", "ns")
      .Case("ns", "s")
      .Case("o", "no")
      .Case("no", "o")
      .Case("p", "np")
      .Case("np", "p")
      .Default("");
}
// Split an operand into identifier tokens (offset, length), so that
// brackets and other punctuation never hide or split a name.
SmallVector<std::pair<size_t, size_t>, 8> hllIdentifiers(StringRef Operand) {
  SmallVector<std::pair<size_t, size_t>, 8> Ids;
  auto IsIdChar = [](char C) {
    return isAlnum(C) || C == '_' || C == '@' || C == '?' || C == '$';
  };
  for (size_t I = 0, E = Operand.size(); I < E;) {
    if (!IsIdChar(Operand[I])) {
      ++I;
      continue;
    }
    size_t B = I;
    while (I < E && IsIdChar(Operand[I]))
      ++I;
    if (!isDigit(Operand[B]))
      Ids.push_back({B, I - B});
  }
  return Ids;
}

bool isSignedTypeName(StringRef Name) {
  std::string L = Name.lower();
  return L == "sbyte" || L == "sword" || L == "sdword" || L == "sqword";
}

// The instruction parser only knows the unsigned PTR sizes: rewrite a
// signed type name only where it is a size qualifier ("sdword ptr").
std::string hllUnsign(StringRef Operand) {
  std::string Text = Operand.str();
  auto Ids = hllIdentifiers(Operand);
  SmallVector<size_t, 2> Erase;
  for (size_t I = 0; I + 1 < Ids.size(); ++I)
    if (isSignedTypeName(Operand.substr(Ids[I].first, Ids[I].second)) &&
        Operand.substr(Ids[I + 1].first, Ids[I + 1].second)
            .equals_insensitive("ptr"))
      Erase.push_back(Ids[I].first);
  for (size_t Pos : llvm::reverse(Erase))
    Text.erase(Pos, 1);
  return Text;
}
} // namespace

/// Emit code that jumps to Target when Cond is true (JumpIfTrue) or false.
///   cond ::= cond || cond | cond && cond | ! cond | ( cond )
///          | operand relop operand | operand & operand | operand
///          | CARRY? | ZERO? | SIGN? | OVERFLOW? | PARITY?
/// relop compares unsigned unless an operand has a signed type (SBYTE, SWORD,
/// SDWORD, SQWORD), either by declaration or through "sdword ptr" etc.
bool MasmParser::emitHLLCondJump(StringRef Cond, bool JumpIfTrue,
                                 StringRef Target, SMLoc Loc, raw_ostream &OS) {
  Cond = Cond.trim();
  if (Cond.empty())
    return Error(Loc, "expected condition");

  SmallVector<StringRef, 4> Parts = splitTopLevel(Cond, "||");
  if (Parts.size() > 1) {
    if (JumpIfTrue) {
      for (StringRef P : Parts)
        if (emitHLLCondJump(P, true, Target, Loc, OS))
          return true;
      return false;
    }
    std::string Skip = newHLLLabel();
    for (StringRef P : ArrayRef(Parts).drop_back())
      if (emitHLLCondJump(P, true, Skip, Loc, OS))
        return true;
    if (emitHLLCondJump(Parts.back(), false, Target, Loc, OS))
      return true;
    OS << Skip << ":\n";
    return false;
  }
  Parts = splitTopLevel(Cond, "&&");
  if (Parts.size() > 1) {
    if (!JumpIfTrue) {
      for (StringRef P : Parts)
        if (emitHLLCondJump(P, false, Target, Loc, OS))
          return true;
      return false;
    }
    std::string Skip = newHLLLabel();
    for (StringRef P : ArrayRef(Parts).drop_back())
      if (emitHLLCondJump(P, false, Skip, Loc, OS))
        return true;
    if (emitHLLCondJump(Parts.back(), true, Target, Loc, OS))
      return true;
    OS << Skip << ":\n";
    return false;
  }
  if (Cond.starts_with("!") && !Cond.starts_with("!="))
    return emitHLLCondJump(Cond.drop_front(), !JumpIfTrue, Target, Loc, OS);
  if (isFullyParenthesized(Cond))
    return emitHLLCondJump(Cond.drop_front().drop_back(), JumpIfTrue, Target,
                           Loc, OS);

  auto Identifiers = hllIdentifiers;
  auto IsSignedType = [&](StringRef Name) {
    MasmType T;
    return isSignedTypeName(Name) || (resolveType(Name, T) && T.Signed);
  };
  // The declared type of a structure field reference such as "var.f.g",
  // "STRUCT.f" or "[reg].STRUCT.f", or "" when it is not one.
  auto FieldTypeName = [&](ArrayRef<StringRef> Path) -> std::string {
    auto FindStruct = [&](StringRef N) -> const StructInfo * {
      auto It = Structs.find(N.lower());
      return It == Structs.end() ? nullptr : &It->second;
    };
    const StructInfo *S = FindStruct(Path[0]);
    if (!S) {
      auto It = KnownType.find(Path[0].lower());
      if (It != KnownType.end())
        S = FindStruct(It->second.Name);
    }
    for (size_t I = 1; S && I < Path.size(); ++I) {
      auto FIt = S->FieldsByName.find(Path[I].lower());
      if (FIt == S->FieldsByName.end()) {
        S = FindStruct(Path[I]);
        continue;
      }
      const FieldInfo &F = S->Fields[FIt->second];
      if (F.Contents.FT == FT_STRUCT) {
        S = &F.Contents.StructInfo.Structure;
        continue;
      }
      return I + 1 == Path.size() ? F.TypeName : std::string();
    }
    return std::string();
  };
  // An explicit "type PTR" decides the signedness; otherwise the declared
  // type of a referenced variable or structure field does.
  auto IsSigned = [&](StringRef Operand) {
    auto Ids = Identifiers(Operand);
    for (size_t I = 0; I + 1 < Ids.size(); ++I)
      if (Operand.substr(Ids[I + 1].first, Ids[I + 1].second)
              .equals_insensitive("ptr"))
        return IsSignedType(Operand.substr(Ids[I].first, Ids[I].second));
    for (size_t I = 0; I < Ids.size();) {
      // Group names joined by '.' into one reference.
      SmallVector<StringRef, 4> Path;
      size_t J = I;
      Path.push_back(Operand.substr(Ids[J].first, Ids[J].second));
      while (J + 1 < Ids.size() &&
             Ids[J + 1].first == Ids[J].first + Ids[J].second + 1 &&
             Operand[Ids[J].first + Ids[J].second] == '.') {
        ++J;
        Path.push_back(Operand.substr(Ids[J].first, Ids[J].second));
      }
      I = J + 1;
      if (isSignedTypeName(Path[0]))
        return true;
      if (Path.size() > 1) {
        std::string FT = FieldTypeName(Path);
        if (!FT.empty() && IsSignedType(FT))
          return true;
        continue;
      }
      auto It = KnownType.find(Path[0].lower());
      if (It != KnownType.end() && IsSignedType(It->second.Name))
        return true;
    }
    return false;
  };
  auto Unsign = hllUnsign;

  // Primary condition.
  StringRef CC;
  size_t OpPos = StringRef::npos;
  StringRef Op;
  for (StringRef Candidate : {"==", "!=", "<=", ">=", "<", ">", "&"}) {
    size_t Pos = findTopLevel(Cond, Candidate);
    if (Pos != StringRef::npos && (OpPos == StringRef::npos || Pos < OpPos ||
                                   (Pos == OpPos && Candidate.size() > 1))) {
      OpPos = Pos;
      Op = Candidate;
    }
  }
  if (OpPos != StringRef::npos) {
    StringRef LHS = Cond.substr(0, OpPos).trim();
    StringRef RHS = Cond.substr(OpPos + Op.size()).trim();
    if (LHS.empty() || RHS.empty())
      return Error(Loc, "invalid condition '" + Cond + "'");

    bool Signed = IsSigned(LHS) || IsSigned(RHS);
    std::string LHSText = Unsign(LHS), RHSText = Unsign(RHS);
    LHS = LHSText;
    RHS = RHSText;

    if (Op == "&") {
      int64_t LV, RV;
      bool LConst = tryEvaluateConstant(LHS, LV);
      bool RConst = tryEvaluateConstant(RHS, RV);
      if (LConst && RConst) {
        if (((LV & RV) != 0) == JumpIfTrue)
          OS << "jmp " << Target << "\n";
        return false;
      }
      // TEST is commutative; the immediate goes on the right.
      if (LConst) {
        LHSText = RHS.str();
        RHSText = std::to_string(LV) + "t";
        LHS = LHSText;
        RHS = RHSText;
      } else if (RConst) {
        RHSText = std::to_string(RV) + "t";
        RHS = RHSText;
      }
      OS << "test " << LHS << ", " << RHS << "\n";
      CC = "nz";
    } else {
      int64_t LV, RV;
      bool LConst = tryEvaluateConstant(LHS, LV);
      bool RConst = tryEvaluateConstant(RHS, RV);
      if (LConst && RConst) {
        // Both sides are constants: fold the comparison.
        bool Result;
        if (Op == "==")
          Result = LV == RV;
        else if (Op == "!=")
          Result = LV != RV;
        else if (Signed)
          Result = Op == "<"    ? LV < RV
                   : Op == "<=" ? LV <= RV
                   : Op == ">"  ? LV > RV
                                : LV >= RV;
        else
          Result = Op == "<"    ? uint64_t(LV) < uint64_t(RV)
                   : Op == "<=" ? uint64_t(LV) <= uint64_t(RV)
                   : Op == ">"  ? uint64_t(LV) > uint64_t(RV)
                                : uint64_t(LV) >= uint64_t(RV);
        if (Result == JumpIfTrue)
          OS << "jmp " << Target << "\n";
        return false;
      }
      // Spell folded constants as decimal literals for the instruction.
      if (LConst) {
        LHSText = std::to_string(LV) + "t";
        LHS = LHSText;
      }
      if (RConst) {
        RHSText = std::to_string(RV) + "t";
        RHS = RHSText;
      }
      if (LConst && !RConst) {
        // cmp needs the immediate on the right: mirror the relation.
        std::swap(LHS, RHS);
        Op = StringSwitch<StringRef>(Op)
                 .Case("<", ">")
                 .Case(">", "<")
                 .Case("<=", ">=")
                 .Case(">=", "<=")
                 .Default(Op);
      }
      OS << "cmp " << LHS << ", " << RHS << "\n";
      CC = StringSwitch<StringRef>(Op)
               .Case("==", "e")
               .Case("!=", "ne")
               .Case("<", Signed ? "l" : "b")
               .Case("<=", Signed ? "le" : "be")
               .Case(">", Signed ? "g" : "a")
               .Case(">=", Signed ? "ge" : "ae");
    }
  } else {
    std::string Lower = Cond.lower();
    CC = StringSwitch<StringRef>(Lower)
             .Case("carry?", "c")
             .Case("zero?", "z")
             .Case("sign?", "s")
             .Case("overflow?", "o")
             .Case("parity?", "p")
             .Default("");
    if (CC.empty()) {
      int64_t CV;
      if (tryEvaluateConstant(Cond, CV)) {
        // Constant condition: an unconditional jump or nothing.
        bool Zero = CV == 0;
        if (Zero != JumpIfTrue)
          OS << "jmp " << Target << "\n";
        return false;
      }
      OS << "cmp " << Unsign(Cond) << ", 0\n";
      CC = "ne";
    }
  }
  OS << "j" << (JumpIfTrue ? CC : invertCondCode(CC)) << " " << Target << "\n";
  return false;
}

bool MasmParser::emitHLLText(SMLoc DirectiveLoc, StringRef Text) {
  if (Text.empty())
    return false;
  SmallString<256> Buf;
  raw_svector_ostream OS(Buf);
  OS << Text;
  instantiateMacroLikeBody(/*M=*/nullptr, DirectiveLoc, OS);
  return false;
}

/// parseDirectiveHLL
///   ::= ".if" cond | ".elseif" cond | ".else" | ".endif"
///     | ".while" cond | ".endw"
///     | ".repeat" | ".until" cond | ".untilcxz" [cond]
///     | (".break" | ".continue") [".if" cond]
bool MasmParser::parseDirectiveHLL(DirectiveKind DirKind, StringRef IDVal,
                                   SMLoc DirectiveLoc) {
  std::string Cond;
  bool HasIf = false;
  switch (DirKind) {
  case DK_HLL_BREAK:
  case DK_HLL_CONTINUE:
    if (getTok().is(AsmToken::Identifier) &&
        getTok().getIdentifier().equals_insensitive(".if")) {
      Lex();
      HasIf = true;
      Cond = StringRef(parseExpandedText()).trim().str();
      if (Cond.empty())
        return TokError("expected condition after '.if'");
    }
    break;
  case DK_HLL_IF:
  case DK_HLL_ELSEIF:
  case DK_HLL_WHILE:
  case DK_HLL_UNTIL:
    Cond = StringRef(parseExpandedText()).trim().str();
    if (Cond.empty())
      return TokError("expected condition in '" + IDVal + "' directive");
    break;
  case DK_HLL_UNTILCXZ:
    Cond = StringRef(parseExpandedText()).trim().str();
    break;
  default:
    break;
  }
  if (parseEOL())
    return true;

  SmallString<256> Buf;
  raw_svector_ostream OS(Buf);
  auto findLoop = [&]() -> HLLBlock * {
    for (HLLBlock &B : llvm::reverse(HLLStack))
      if (B.Kind == DK_HLL_WHILE || B.Kind == DK_HLL_REPEAT)
        return &B;
    return nullptr;
  };
  auto expectTop = [&](DirectiveKind Open, StringRef OpenName) -> bool {
    if (HLLStack.empty() || HLLStack.back().Kind != Open)
      return Error(DirectiveLoc,
                   "'" + IDVal + "' without matching '" + OpenName + "'");
    return false;
  };

  switch (DirKind) {
  default:
    llvm_unreachable("not an HLL directive");
  case DK_HLL_IF: {
    HLLBlock B{DK_HLL_IF, DirectiveLoc, newHLLLabel(), newHLLLabel(), "", "",
               ""};
    if (emitHLLCondJump(Cond, /*JumpIfTrue=*/false, B.Next, DirectiveLoc, OS))
      return true;
    HLLStack.push_back(B);
    break;
  }
  case DK_HLL_ELSEIF:
  case DK_HLL_ELSE: {
    if (expectTop(DK_HLL_IF, ".if"))
      return true;
    HLLBlock &B = HLLStack.back();
    if (B.Next.empty())
      return Error(DirectiveLoc, "'" + IDVal + "' after '.else'");
    OS << "jmp " << B.Exit << "\n" << B.Next << ":\n";
    if (DirKind == DK_HLL_ELSE) {
      B.Next.clear();
    } else {
      B.Next = newHLLLabel();
      if (emitHLLCondJump(Cond, false, B.Next, DirectiveLoc, OS))
        return true;
    }
    break;
  }
  case DK_HLL_ENDIF: {
    if (expectTop(DK_HLL_IF, ".if"))
      return true;
    HLLBlock B = HLLStack.pop_back_val();
    if (!B.Next.empty())
      OS << B.Next << ":\n";
    OS << B.Exit << ":\n";
    break;
  }
  case DK_HLL_WHILE: {
    HLLBlock B{DK_HLL_WHILE,  DirectiveLoc,  "", newHLLLabel(),
               newHLLLabel(), newHLLLabel(), ""};
    // Lower the test now, so constants and the radix in effect here apply.
    raw_string_ostream CondOS(B.Cond);
    if (emitHLLCondJump(Cond, true, B.Top, DirectiveLoc, CondOS))
      return true;
    B.Radix = getLexer().getMasmDefaultRadix();
    OS << "jmp " << B.Continue << "\n" << B.Top << ":\n";
    HLLStack.push_back(B);
    break;
  }
  case DK_HLL_ENDW: {
    if (expectTop(DK_HLL_WHILE, ".while"))
      return true;
    HLLBlock B = HLLStack.pop_back_val();
    // The test is re-read here; read it with the radix of the .while.
    unsigned Radix = getLexer().getMasmDefaultRadix();
    OS << B.Continue << ":\n";
    if (Radix != B.Radix)
      OS << ".radix " << B.Radix << "\n"
         << B.Cond << ".radix " << Radix << "\n";
    else
      OS << B.Cond;
    OS << B.Exit << ":\n";
    break;
  }
  case DK_HLL_REPEAT: {
    HLLBlock B{DK_HLL_REPEAT, DirectiveLoc,  "", newHLLLabel(),
               newHLLLabel(), newHLLLabel(), ""};
    OS << B.Top << ":\n";
    HLLStack.push_back(B);
    break;
  }
  case DK_HLL_UNTIL:
  case DK_HLL_UNTILCXZ: {
    if (expectTop(DK_HLL_REPEAT, ".repeat"))
      return true;
    HLLBlock B = HLLStack.pop_back_val();
    OS << B.Continue << ":\n";
    if (DirKind == DK_HLL_UNTIL) {
      if (emitHLLCondJump(Cond, false, B.Top, DirectiveLoc, OS))
        return true;
    } else if (Cond.empty()) {
      OS << "loop " << B.Top << "\n";
    } else {
      // Only a single == or != comparison maps onto loope/loopne.
      StringRef C(Cond);
      size_t Eq = findTopLevel(C, "=="), Ne = findTopLevel(C, "!=");
      if ((Eq == StringRef::npos) == (Ne == StringRef::npos) ||
          findTopLevel(C, "&&") != StringRef::npos ||
          findTopLevel(C, "||") != StringRef::npos)
        return Error(DirectiveLoc,
                     "'.untilcxz' supports a single '==' or '!=' condition");
      size_t Pos = Eq != StringRef::npos ? Eq : Ne;
      std::string LHS = hllUnsign(C.substr(0, Pos).trim());
      std::string RHS = hllUnsign(C.substr(Pos + 2).trim());
      int64_t LV, RV;
      bool LConst = tryEvaluateConstant(LHS, LV);
      bool RConst = tryEvaluateConstant(RHS, RV);
      if (LConst && RConst) {
        // A constant condition: LOOP still counts down the register.
        bool Done = (LV == RV) == (Eq != StringRef::npos);
        OS << "loop " << (Done ? B.Exit : B.Top) << "\n";
      } else {
        // The comparison is symmetric: keep the immediate on the right.
        if (LConst) {
          LHS = std::move(RHS);
          RHS = std::to_string(LV) + "t";
        } else if (RConst) {
          RHS = std::to_string(RV) + "t";
        }
        OS << "cmp " << LHS << ", " << RHS << "\n";
        // Repeat while the condition is false.
        OS << (Eq != StringRef::npos ? "loopne " : "loope ") << B.Top << "\n";
      }
    }
    OS << B.Exit << ":\n";
    break;
  }
  case DK_HLL_BREAK:
  case DK_HLL_CONTINUE: {
    HLLBlock *Loop = findLoop();
    if (!Loop)
      return Error(DirectiveLoc, "'" + IDVal + "' outside of a loop");
    StringRef Target = DirKind == DK_HLL_BREAK ? Loop->Exit : Loop->Continue;
    if (!HasIf)
      OS << "jmp " << Target << "\n";
    else if (emitHLLCondJump(Cond, true, Target, DirectiveLoc, OS))
      return true;
    break;
  }
  }
  return emitHLLText(DirectiveLoc, OS.str());
}

//===----------------------------------------------------------------------===//
// Types, TYPEDEF, RECORD, LABEL and MASM expression operators.
//===----------------------------------------------------------------------===//

bool MasmParser::is64Bit() const { return Ctx.getTargetTriple().isArch64Bit(); }

static std::optional<unsigned> masmRegisterSize(StringRef Name) {
  std::string L = Name.lower();
  StringRef R(L);
  static const char *const R8[] = {"al", "ah", "bl",  "bh",  "cl",  "ch",
                                   "dl", "dh", "sil", "dil", "spl", "bpl"};
  static const char *const R16[] = {"ax", "bx", "cx", "dx", "si", "di", "sp",
                                    "bp", "cs", "ds", "es", "fs", "gs", "ss"};
  static const char *const R32[] = {"eax", "ebx", "ecx", "edx",
                                    "esi", "edi", "esp", "ebp"};
  static const char *const R64[] = {"rax", "rbx", "rcx", "rdx",
                                    "rsi", "rdi", "rsp", "rbp"};
  for (const char *N : R8)
    if (R == N)
      return 1;
  for (const char *N : R16)
    if (R == N)
      return 2;
  for (const char *N : R32)
    if (R == N)
      return 4;
  for (const char *N : R64)
    if (R == N)
      return 8;
  unsigned Num;
  if (R.size() > 1 && R[0] == 'r' && isDigit(R[1])) {
    StringRef Rest = R.drop_front();
    StringRef Digits = Rest.take_while([](char C) { return isDigit(C); });
    StringRef Suffix = Rest.drop_front(Digits.size());
    if (Digits.getAsInteger(10, Num) || Num < 8 || Num > 31)
      return std::nullopt;
    if (Suffix.empty())
      return 8;
    if (Suffix == "d")
      return 4;
    if (Suffix == "w")
      return 2;
    if (Suffix == "b")
      return 1;
    return std::nullopt;
  }
  auto VecSize = [&](StringRef Prefix,
                     unsigned Size) -> std::optional<unsigned> {
    if (!R.starts_with(Prefix))
      return std::nullopt;
    if (R.drop_front(Prefix.size()).getAsInteger(10, Num))
      return std::nullopt;
    return Size;
  };
  if (auto S = VecSize("xmm", 16))
    return S;
  if (auto S = VecSize("ymm", 32))
    return S;
  if (auto S = VecSize("zmm", 64))
    return S;
  if (auto S = VecSize("mm", 8))
    return S;
  if (auto S = VecSize("k", 8))
    return S;
  if (R == "st" || (R.starts_with("st(") && R.ends_with(")")))
    return 10;
  return std::nullopt;
}

bool MasmParser::resolveType(StringRef Name, MasmType &Type) const {
  struct Builtin {
    const char *Name;
    unsigned Size;
    bool Signed;
    bool Real;
    const char *Canonical;
  };
  static const Builtin Builtins[] = {
      {"byte", 1, false, false, "byte"},
      {"db", 1, false, false, "byte"},
      {"sbyte", 1, true, false, "sbyte"},
      {"word", 2, false, false, "word"},
      {"dw", 2, false, false, "word"},
      {"sword", 2, true, false, "sword"},
      {"dword", 4, false, false, "dword"},
      {"dd", 4, false, false, "dword"},
      {"sdword", 4, true, false, "sdword"},
      {"fword", 6, false, false, "fword"},
      {"df", 6, false, false, "fword"},
      {"qword", 8, false, false, "qword"},
      {"dq", 8, false, false, "qword"},
      {"sqword", 8, true, false, "sqword"},
      {"tbyte", 10, false, false, "tbyte"},
      {"dt", 10, false, false, "tbyte"},
      {"mmword", 8, false, false, "mmword"},
      {"oword", 16, false, false, "xmmword"},
      {"xmmword", 16, false, false, "xmmword"},
      {"ymmword", 32, false, false, "ymmword"},
      {"zmmword", 64, false, false, "zmmword"},
      {"real4", 4, false, true, "real4"},
      {"real8", 8, false, true, "real8"},
      {"real10", 10, false, true, "real10"},
  };
  for (const Builtin &B : Builtins) {
    if (Name.equals_insensitive(B.Name)) {
      Type = MasmType();
      Type.Name = B.Canonical;
      Type.Size = B.Size;
      Type.Signed = B.Signed;
      Type.Real = B.Real;
      return true;
    }
  }
  auto TDIt = Typedefs.find(Name.lower());
  if (TDIt != Typedefs.end()) {
    Type = TDIt->second;
    return true;
  }
  auto SIt = Structs.find(Name.lower());
  if (SIt != Structs.end()) {
    Type = MasmType();
    Type.Name = SIt->second.Name.str();
    Type.Size = SIt->second.Size;
    Type.IsStruct = true;
    return true;
  }
  auto RIt = Records.find(Name.lower());
  if (RIt != Records.end()) {
    Type = MasmType();
    Type.Size = RIt->second.Size;
    Type.Name = Type.Size == 1   ? "byte"
                : Type.Size == 2 ? "word"
                : Type.Size == 4 ? "dword"
                                 : "qword";
    Type.IsRecord = true;
    Type.Record = Name.lower();
    return true;
  }
  return false;
}

/// parseTypeSpec
///   ::= [NEAR | FAR | NEAR32 | FAR32] PTR [type]
///     | type
bool MasmParser::parseTypeSpec(MasmType &Type, StringRef &Spelled) {
  SMLoc Loc = getTok().getLoc();
  StringRef Id;
  if (getTok().isNot(AsmToken::Identifier) || parseIdentifier(Id))
    return Error(Loc, "expected type");
  Spelled = Id;
  bool Distance = StringSwitch<bool>(Id)
                      .CasesLower({"near", "far", "near32", "far32"}, true)
                      .Default(false);
  if (Distance && getTok().is(AsmToken::Identifier) &&
      getTok().getString().equals_insensitive("ptr")) {
    Lex();
    Id = "ptr";
  }
  if (Id.equals_insensitive("ptr")) {
    // Optional pointee type; possibly another PTR.
    MasmType Pointee;
    if (getTok().is(AsmToken::Identifier)) {
      StringRef PointeeName;
      if (parseTypeSpec(Pointee, PointeeName))
        return true;
    }
    Type = MasmType();
    Type.Name = is64Bit() ? "qword" : "dword";
    Type.Size = pointerSize();
    Type.IsPtr = true;
    Type.Proto = Pointee.Proto;
    return false;
  }
  if (Distance || Id.equals_insensitive("proc")) {
    // Code label type (LABEL NEAR, EXTERN x:PROC, ...).
    Type = MasmType();
    Type.Name = is64Bit() ? "qword" : "dword";
    Type.Size = pointerSize();
    Type.IsPtr = true;
    return false;
  }
  if (!resolveType(Id, Type))
    return Error(Loc, "unknown type '" + Id + "'");
  return false;
}

void MasmParser::defineConstant(StringRef Name, int64_t Value) {
  Variable &Var = Variables[Name.lower()];
  if (Var.Name.empty())
    Var.Name = NameSaver.save(Name);
  Var.IsText = false;
  Var.TextValue.clear();
  Var.Redefinable = Variable::REDEFINABLE;
  MCSymbol *Sym = getContext().parseSymbol(Var.Name);
  Sym->setRedefinable(true);
  Sym->setVariableValue(MCConstantExpr::create(Value, getContext()));
  static_cast<MCSymbolCOFF *>(Sym)->setExternal(false);
}

/// parseDirectiveTypedef
///   ::= name TYPEDEF type-spec
///     | name TYPEDEF PROTO [distance] [langtype] [params]
bool MasmParser::parseDirectiveTypedef(StringRef Name, SMLoc NameLoc) {
  if (getTok().is(AsmToken::Identifier) &&
      getTok().getString().equals_insensitive("proto")) {
    Lex();
    ParsingTypedefProto = true;
    bool Failed = parseDirectiveProto(Name, NameLoc);
    ParsingTypedefProto = false;
    if (Failed)
      return true;
    MasmType Type;
    Type.Name = is64Bit() ? "qword" : "dword";
    Type.Size = pointerSize();
    Type.Proto = Name.lower();
    Typedefs[Name.lower()] = Type;
    return false;
  }
  MasmType Type;
  StringRef Spelled;
  if (parseTypeSpec(Type, Spelled))
    return addErrorSuffix(" in 'typedef' directive");
  if (parseEOL())
    return true;
  Typedefs[Name.lower()] = Type;
  return false;
}

/// Data definition with a TYPEDEF, RECORD or extended builtin type.
bool MasmParser::parseDirectiveTypedValue(const MasmType &Type,
                                          StringRef TypeName, StringRef Name,
                                          SMLoc NameLoc) {
  if (Type.IsStruct) {
    const StructInfo &Structure =
        Structs
            .find(Type.Name.size() ? StringRef(Type.Name).lower()
                                   : TypeName.lower())
            ->second;
    if (Name.empty())
      return parseDirectiveStructValue(Structure, TypeName, NameLoc);
    return parseDirectiveNamedStructValue(Structure, TypeName, NameLoc, Name);
  }
  if (Type.IsRecord) {
    // A TYPEDEF of a record carries the record's name.
    auto It = Records.find(Type.Record.empty() ? TypeName.lower()
                                               : StringRef(Type.Record));
    if (It == Records.end())
      return Error(NameLoc, "unknown record type '" + TypeName + "'");
    return parseDirectiveRecordValue(It->second, Name, NameLoc);
  }
  if (Type.Real) {
    const fltSemantics &Sem = Type.Size == 4   ? APFloat::IEEEsingle()
                              : Type.Size == 8 ? APFloat::IEEEdouble()
                                               : APFloat::x87DoubleExtended();
    if (Name.empty())
      return parseDirectiveRealValue(TypeName, Sem, Type.Size);
    return parseDirectiveNamedRealValue(NameSaver.save(Type.Name), Sem,
                                        Type.Size, Name, NameLoc);
  }
  if (Name.empty())
    return parseDirectiveValue(TypeName, Type.Size);
  return parseDirectiveNamedValue(NameSaver.save(Type.Name), Type.Size, Name,
                                  NameLoc);
}

/// parseDirectiveRecord
///   ::= name RECORD field:width [= default] [, field:width [= default]]*
bool MasmParser::parseDirectiveRecord(StringRef Name, SMLoc NameLoc) {
  RecordInfo Record;
  Record.Name = Name.str();
  struct PendingField {
    std::string Name;
    unsigned Width;
    int64_t Default;
  };
  std::vector<PendingField> Pending;
  while (true) {
    StringRef FieldName;
    SMLoc FieldLoc = getTok().getLoc();
    if (parseIdentifier(FieldName))
      return Error(FieldLoc, "expected record field name");
    int64_t Width;
    if (parseToken(AsmToken::Colon, "expected ':' after record field name") ||
        parseAbsoluteExpression(Width))
      return addErrorSuffix(" in 'record' directive");
    if (Width <= 0 || Width > 64)
      return Error(FieldLoc, "record field width must be between 1 and 64");
    int64_t Default = 0;
    if (parseOptionalToken(AsmToken::Equal) && parseAbsoluteExpression(Default))
      return addErrorSuffix(" in 'record' directive");
    Pending.push_back({FieldName.str(), unsigned(Width), Default});
    Record.Width += Width;
    if (!parseOptionalToken(AsmToken::Comma))
      break;
    parseOptionalToken(AsmToken::EndOfStatement);
  }
  if (parseEOL())
    return true;
  if (Record.Width > 64)
    return Error(NameLoc, "record '" + Name + "' is wider than 64 bits");
  Record.Size = Record.Width <= 8    ? 1
                : Record.Width <= 16 ? 2
                : Record.Width <= 32 ? 4
                                     : 8;
  unsigned Shift = Record.Width;
  for (const PendingField &F : Pending) {
    Shift -= F.Width;
    RecordField Field;
    Field.Name = F.Name;
    Field.Width = F.Width;
    Field.Shift = Shift;
    Field.Default = F.Default;
    RecordFieldOwner[StringRef(F.Name).lower()] = {
        Name.lower(), unsigned(Record.Fields.size())};
    // A field name evaluates to its shift count.
    defineConstant(F.Name, Shift);
    Record.Fields.push_back(Field);
  }
  Records[Name.lower()] = std::move(Record);
  return false;
}

bool MasmParser::parseRecordInitializer(const RecordInfo &Record,
                                        int64_t &Value) {
  std::optional<AsmToken::TokenKind> EndToken;
  if (parseOptionalToken(AsmToken::LCurly)) {
    EndToken = AsmToken::RCurly;
  } else if (parseOptionalAngleBracketOpen()) {
    EndToken = AsmToken::Greater;
  } else if (getTok().is(AsmToken::Identifier) && getTok().getString() == "?") {
    Lex();
  } else {
    return TokError("expected record initializer");
  }
  Value = 0;
  size_t Index = 0;
  auto Mask = [](unsigned Width) {
    return Width >= 64 ? ~uint64_t(0) : ((uint64_t(1) << Width) - 1);
  };
  if (EndToken) {
    while (getTok().isNot(*EndToken) && Index < Record.Fields.size()) {
      const RecordField &F = Record.Fields[Index++];
      int64_t V = F.Default;
      if (getTok().isNot(AsmToken::Comma)) {
        if (parseAbsoluteExpression(V))
          return true;
      }
      Value |= int64_t((uint64_t(V) & Mask(F.Width)) << F.Shift);
      if (!parseOptionalToken(AsmToken::Comma))
        break;
      parseOptionalToken(AsmToken::EndOfStatement);
    }
  }
  for (; Index < Record.Fields.size(); ++Index) {
    const RecordField &F = Record.Fields[Index];
    Value |= int64_t((uint64_t(F.Default) & Mask(F.Width)) << F.Shift);
  }
  if (EndToken) {
    if (*EndToken == AsmToken::Greater)
      return parseAngleBracketClose();
    return parseToken(*EndToken);
  }
  return false;
}

bool MasmParser::parseRecordInstList(const RecordInfo &Record,
                                     SmallVectorImpl<const MCExpr *> &Values,
                                     AsmToken::TokenKind EndToken) {
  while (getTok().isNot(EndToken)) {
    const AsmToken NextTok = peekTok();
    if (NextTok.is(AsmToken::Identifier) &&
        NextTok.getString().equals_insensitive("dup")) {
      int64_t Count;
      if (parseAbsoluteExpression(Count) || parseToken(AsmToken::Identifier) ||
          parseToken(AsmToken::LParen,
                     "parentheses required for 'dup' contents"))
        return true;
      if (Count < 0)
        return TokError("cannot repeat value a negative number of times");
      SmallVector<const MCExpr *, 1> Dup;
      if (parseRecordInstList(Record, Dup, AsmToken::RParen) || parseRParen())
        return true;
      for (int64_t I = 0; I < Count; ++I)
        Values.append(Dup.begin(), Dup.end());
    } else {
      int64_t Value;
      if (parseRecordInitializer(Record, Value))
        return true;
      Values.push_back(MCConstantExpr::create(Value, getContext()));
    }
    if (!parseOptionalToken(AsmToken::Comma))
      break;
    parseOptionalToken(AsmToken::EndOfStatement);
  }
  return false;
}

bool MasmParser::parseDirectiveRecordValue(const RecordInfo &Record,
                                           StringRef Name, SMLoc NameLoc) {
  SmallVector<const MCExpr *, 1> Values;
  if (parseRecordInstList(Record, Values, AsmToken::EndOfStatement) ||
      parseEOL())
    return addErrorSuffix(" in '" + Twine(Record.Name) + "' initializer");
  if (Values.empty())
    return Error(NameLoc, "expected record initializer");

  if (!StructInProgress.empty()) {
    StructInfo &Struct = StructInProgress.back();
    FieldInfo &Field = Struct.addField(Name, FT_INTEGRAL, Record.Size);
    Field.Type = Record.Size;
    Field.Contents.IntInfo.Values.assign(Values.begin(), Values.end());
    Field.LengthOf = Values.size();
    Field.SizeOf = Field.Type * Field.LengthOf;
    const unsigned FieldEnd = Field.Offset + Field.SizeOf;
    if (!Struct.IsUnion)
      Struct.NextOffset = FieldEnd;
    Struct.Size = std::max(Struct.Size, FieldEnd);
    return false;
  }

  if (checkForValidSection())
    return true;
  if (!Name.empty()) {
    MCSymbol *Sym = getContext().parseSymbol(Name);
    getStreamer().emitLabel(Sym);
    AsmTypeInfo Type;
    Type.Name = NameSaver.save(Record.Size == 1   ? "byte"
                               : Record.Size == 2 ? "word"
                               : Record.Size == 4 ? "dword"
                                                  : "qword");
    Type.ElementSize = Record.Size;
    Type.Length = Values.size();
    Type.Size = Record.Size * Values.size();
    KnownType[Name.lower()] = Type;
  }
  for (const MCExpr *V : Values)
    if (emitIntValue(V, Record.Size))
      return true;
  return false;
}

bool MasmParser::lookUpRecordMaskWidth(StringRef Name, bool Mask,
                                       int64_t &Res) const {
  auto MaskOf = [](unsigned Width) {
    return Width >= 64 ? ~uint64_t(0) : ((uint64_t(1) << Width) - 1);
  };
  auto RIt = Records.find(Name.lower());
  if (RIt != Records.end()) {
    Res = Mask ? int64_t(MaskOf(RIt->second.Width)) : RIt->second.Width;
    return false;
  }
  auto FIt = RecordFieldOwner.find(Name.lower());
  if (FIt != RecordFieldOwner.end()) {
    const RecordField &F =
        Records.find(FIt->second.first)->second.Fields[FIt->second.second];
    Res = Mask ? int64_t(MaskOf(F.Width) << F.Shift) : F.Width;
    return false;
  }
  return true;
}

/// parseDirectiveLabel
///   ::= name LABEL type
bool MasmParser::parseDirectiveLabel(StringRef Name, SMLoc NameLoc) {
  MasmType Type;
  StringRef Spelled;
  if (!StructInProgress.empty()) {
    if (parseTypeSpec(Type, Spelled) || parseEOL())
      return addErrorSuffix(" in 'label' directive");
    if (StringSwitch<bool>(Spelled)
            .CasesLower({"near", "far", "near32", "far32", "proc"}, true)
            .Default(false))
      return Error(NameLoc, "code labels are not allowed inside a structure");
    StructInfo &Struct = StructInProgress.back();
    StructInfo::LabelAlias L;
    L.Offset = Struct.IsUnion ? 0 : Struct.NextOffset;
    L.TypeName = Type.IsStruct ? Type.Name : "";
    L.Size = Type.Size;
    Struct.Labels[Name.lower()] = L;
    return false;
  }
  if (checkForValidSection())
    return true;
  if (parseTypeSpec(Type, Spelled) || parseEOL())
    return addErrorSuffix(" in 'label' directive");
  MCSymbol *Sym = getContext().parseSymbol(Name);
  getStreamer().emitLabel(Sym, NameLoc);
  bool CodeLabel =
      StringSwitch<bool>(Spelled)
          .CasesLower({"near", "far", "near32", "far32", "proc"}, true)
          .Default(false);
  if (!CodeLabel) {
    AsmTypeInfo Info;
    Info.Name = NameSaver.save(Type.Name);
    Info.Size = Type.Size;
    Info.ElementSize = Type.Size;
    Info.Length = 1;
    KnownType[Name.lower()] = Info;
  }
  return false;
}

/// Parse the operand of SIZEOF, LENGTHOF, TYPE, SIZE and LENGTH.
bool MasmParser::parseTypeOperand(AsmTypeInfo &Info, bool &IsRegister,
                                  unsigned &RegSize) {
  IsRegister = false;
  RegSize = 0;
  if (parseOptionalToken(AsmToken::LParen)) {
    if (parseTypeOperand(Info, IsRegister, RegSize))
      return true;
    return parseRParen();
  }
  if (getTok().is(AsmToken::Identifier)) {
    StringRef Id = getTok().getIdentifier();
    if (std::optional<unsigned> Size = masmRegisterSize(Id)) {
      Lex();
      IsRegister = true;
      RegSize = *Size;
      Info.Size = Info.ElementSize = *Size;
      Info.Length = 1;
      return false;
    }
    MasmType Type;
    if (!Id.contains('.') && resolveType(Id, Type) &&
        !KnownType.count(Id.lower())) {
      Lex();
      // "TYPE ptr" forms such as SIZEOF DWORD PTR x use the cast type.
      if (getTok().is(AsmToken::Identifier) &&
          getTok().getString().equals_insensitive("ptr")) {
        Lex();
        const MCExpr *Ignored;
        SMLoc End;
        if (parseExpression(Ignored, End))
          return true;
      }
      Info.Name = NameSaver.save(Type.Name);
      Info.Size = Info.ElementSize = Type.Size;
      Info.Length = 1;
      return false;
    }
    if (Id.contains('.')) {
      AsmFieldInfo Field;
      if (!lookUpField(Id, Field)) {
        Lex();
        Info = Field.Type;
        if (!Info.ElementSize)
          Info.ElementSize = Info.Size;
        if (!Info.Length)
          Info.Length = 1;
        return false;
      }
    }
  }
  const MCExpr *Expr;
  SMLoc End;
  AsmTypeInfo TI;
  if (parsePrimaryExpr(Expr, End, &TI))
    return true;
  Info = TI;
  return false;
}

int64_t MasmParser::evaluateOpAttr(StringRef Operand) {
  Operand = Operand.trim();
  if (Operand.empty())
    return 0;
  if (masmRegisterSize(Operand))
    return 0x30;
  if (Operand.contains('[')) {
    std::string L = Operand.lower();
    bool StackRel = StringRef(L).contains("bp") || StringRef(L).contains("sp");
    return 0x22 | (StackRel ? 0x40 : 0);
  }
  return -1; // Needs expression evaluation.
}

bool MasmParser::parseMasmOperator(StringRef Op, SMLoc OpLoc,
                                   const MCExpr *&Res, SMLoc &EndLoc,
                                   bool &Handled) {
  Handled = true;
  std::string L = Op.lower();
  MCContext &Ctx = getContext();
  auto Const = [&](int64_t V) {
    Res = MCConstantExpr::create(V, Ctx);
    EndLoc = getTok().getLoc();
    return false;
  };

  if (L == "offset" || L == "short") {
    return parsePrimaryExpr(Res, EndLoc, nullptr);
  }
  if (L == "imagerel" || L == "sectionrel" || L == "seg") {
    const MCExpr *E;
    if (parsePrimaryExpr(E, EndLoc, nullptr))
      return true;
    // SEG: COFF has no segments; the index of the symbol's section stands in.
    std::optional<uint32_t> Spec =
        MAI.getSpecifierForName(L == "imagerel" ? "IMGREL"
                                : L == "seg"    ? "SECIDX"
                                                : "SECREL32");
    if (!Spec)
      return Error(OpLoc, "'" + Op + "' is not supported on this target");
    const MCExpr *Addend = nullptr;
    const MCSymbolRefExpr *SRE = dyn_cast<MCSymbolRefExpr>(E);
    if (!SRE) {
      if (auto *BE = dyn_cast<MCBinaryExpr>(E);
          BE && BE->getOpcode() == MCBinaryExpr::Add) {
        SRE = dyn_cast<MCSymbolRefExpr>(BE->getLHS());
        Addend = BE->getRHS();
      }
    }
    if (!SRE)
      return Error(OpLoc, "'" + Op + "' requires a symbol operand");
    Res = MCSymbolRefExpr::create(&SRE->getSymbol(), *Spec, Ctx, OpLoc);
    if (Addend && L != "seg")
      Res = MCBinaryExpr::createAdd(Res, Addend, Ctx);
    return false;
  }
  if (L == "high" || L == "low" || L == "highword" || L == "lowword" ||
      L == "high32" || L == "low32") {
    const MCExpr *E;
    if (parsePrimaryExpr(E, EndLoc, nullptr))
      return true;
    unsigned Shift = L == "high"       ? 8
                     : L == "highword" ? 16
                     : L == "high32"   ? 32
                                       : 0;
    uint64_t Mask = (L == "high" || L == "low")           ? 0xff
                    : (L == "highword" || L == "lowword") ? 0xffff
                                                          : 0xffffffffULL;
    int64_t V;
    if (E->evaluateAsAbsolute(V, getStreamer().getAssemblerPtr())) {
      Res = MCConstantExpr::create(int64_t((uint64_t(V) >> Shift) & Mask), Ctx);
      return false;
    }
    if (Shift)
      E = MCBinaryExpr::createLShr(E, MCConstantExpr::create(Shift, Ctx), Ctx);
    Res = MCBinaryExpr::createAnd(E, MCConstantExpr::create(Mask, Ctx), Ctx);
    return false;
  }
  if (L == "sizeof" || L == "size" || L == "lengthof" || L == "length" ||
      L == "type") {
    AsmTypeInfo Info;
    bool IsRegister;
    unsigned RegSize;
    if (parseTypeOperand(Info, IsRegister, RegSize))
      return true;
    if (L == "type")
      return Const(IsRegister ? RegSize : Info.ElementSize);
    if (L == "lengthof" || L == "length")
      return Const(Info.Length ? Info.Length : (Info.Size ? 1 : 0));
    return Const(Info.Size);
  }
  if (L == "mask" || L == "width") {
    StringRef Name;
    SMLoc NameLoc = getTok().getLoc();
    bool Paren = parseOptionalToken(AsmToken::LParen);
    if (parseIdentifier(Name))
      return Error(NameLoc, "expected record or record field name");
    if (Paren && parseRParen())
      return true;
    int64_t V;
    if (lookUpRecordMaskWidth(Name, L == "mask", V))
      return Error(NameLoc, "'" + Name + "' is not a record or record field");
    return Const(V);
  }
  if (L == "opattr" || L == ".type") {
    // The operand extends to the end of the enclosing expression.
    const char *Start = getTok().getLoc().getPointer();
    const char *P = Start;
    const char *BufEnd = SrcMgr.getMemoryBuffer(CurBuffer)->getBuffer().end();
    int Depth = 0;
    while (P < BufEnd && *P != '\n' && *P != '\r' && *P != ';') {
      char C = *P;
      if (C == '(' || C == '[')
        ++Depth;
      else if (C == ')' || C == ']') {
        if (Depth == 0)
          break;
        --Depth;
      } else if ((C == ',' || C == '>') && Depth == 0)
        break;
      ++P;
    }
    StringRef Operand(Start, P - Start);
    int64_t Attr = evaluateOpAttr(Operand);
    if (Attr >= 0) {
      while (getTok().isNot(AsmToken::EndOfStatement) &&
             getTok().isNot(AsmToken::Eof) &&
             getTok().getLoc().getPointer() < P)
        Lex();
    } else {
      const MCExpr *E;
      SMLoc End;
      // Undefined symbols are not an error for OPATTR.
      if (getTok().is(AsmToken::Identifier) && !Operand.contains(' ')) {
        StringRef Id = getTok().getIdentifier();
        MCSymbol *Sym = Ctx.lookupSymbol(Id);
        auto VarIt = Variables.find(Id.lower());
        bool Known = (Sym && !Sym->isUndefined()) ||
                     (VarIt != Variables.end()) || KnownType.count(Id.lower());
        bool IsExtern =
            Sym && Sym->isUndefined() &&
            llvm::any_of(DeferredExterns,
                         [&](const DeferredExtern &D) { return D.Sym == Sym; });
        if (!Known && !IsExtern) {
          Lex();
          return Const(0);
        }
        if (IsExtern) {
          Lex();
          return Const(0xA2 | (KnownType.count(Id.lower()) ? 0 : 0x01));
        }
      }
      if (parseExpression(E, End))
        return true;
      int64_t V;
      if (E->evaluateAsAbsolute(V, getStreamer().getAssemblerPtr())) {
        Attr = 0x24;
      } else if (auto *SRE = dyn_cast<MCSymbolRefExpr>(E)) {
        const MCSymbol &Sym = SRE->getSymbol();
        bool IsCode = Sym.isInSection() && Sym.getSection().isText();
        Attr = IsCode ? 0x25 : 0x2A;
      } else {
        Attr = 0x26;
      }
    }
    if (L == ".type")
      Attr &= 0xff;
    return Const(Attr);
  }
  if (L == "this") {
    MasmType Type;
    StringRef Spelled;
    if (parseTypeSpec(Type, Spelled))
      return true;
    MCSymbol *Sym = Ctx.createTempSymbol();
    Out.emitLabel(Sym);
    Res = MCSymbolRefExpr::create(Sym, Ctx);
    EndLoc = getTok().getLoc();
    return false;
  }

  // A type name used as a value evaluates to its size.
  MasmType Type;
  if (!Op.contains('.') && resolveType(Op, Type) && !Type.IsRecord &&
      !Ctx.lookupSymbol(Op) && getTok().isNot(AsmToken::Colon))
    return Const(Type.Size);

  Handled = false;
  return false;
}

//===----------------------------------------------------------------------===//
// Languages, symbol declarations and assembler options.
//===----------------------------------------------------------------------===//

std::optional<MasmParser::MasmLanguage>
MasmParser::parseLanguageName(StringRef Name) {
  return StringSwitch<std::optional<MasmLanguage>>(Name.lower())
      .Case("c", LANG_C)
      .Case("syscall", LANG_SYSCALL)
      .Case("stdcall", LANG_STDCALL)
      .Case("pascal", LANG_PASCAL)
      .Case("fortran", LANG_FORTRAN)
      .Case("basic", LANG_BASIC)
      .Case("fastcall", LANG_FASTCALL)
      .Case("vectorcall", LANG_VECTORCALL)
      .Default(std::nullopt);
}

bool MasmParser::parseOptionalLanguage(MasmLanguage &Lang, bool BeforeColon) {
  if (getTok().isNot(AsmToken::Identifier))
    return false;
  // "name:" starts a parameter, even if it is spelled like a language;
  // PROTO parameters have no names, so there a language always wins.
  if (!BeforeColon && peekTok().is(AsmToken::Colon))
    return false;
  if (std::optional<MasmLanguage> L =
          parseLanguageName(getTok().getIdentifier())) {
    Lang = *L;
    Lex();
    return true;
  }
  return false;
}

std::string MasmParser::decorateName(StringRef Name, MasmLanguage Lang,
                                     bool IsProc, unsigned ParamBytes) const {
  // x64 has a single calling convention; only VECTORCALL is decorated.
  if (is64Bit()) {
    if (Lang == LANG_VECTORCALL && IsProc)
      return (Name + "@@" + Twine(ParamBytes)).str();
    return Name.str();
  }
  switch (Lang) {
  case LANG_NONE:
  case LANG_SYSCALL:
    return Name.str();
  case LANG_C:
    return ("_" + Name).str();
  case LANG_STDCALL:
    if (IsProc)
      return ("_" + Name + "@" + Twine(ParamBytes)).str();
    return ("_" + Name).str();
  case LANG_PASCAL:
  case LANG_FORTRAN:
  case LANG_BASIC:
    return Name.upper();
  case LANG_FASTCALL:
    if (IsProc)
      return ("@" + Name + "@" + Twine(ParamBytes)).str();
    return ("_" + Name).str();
  case LANG_VECTORCALL:
    if (IsProc)
      return (Name + "@@" + Twine(ParamBytes)).str();
    return Name.str();
  }
  return Name.str();
}

/// parseDirectiveExternDef
///   ::= (EXTERN | EXTRN | EXTERNDEF) [langtype] name[(altname)] : type
///         [, ...]
bool MasmParser::parseDirectiveExternDef(bool IsExternDef) {
  bool ObjectMode = getStreamer().getAssemblerPtr() != nullptr;
  auto parseOp = [&]() -> bool {
    MasmLanguage Lang = DefaultLanguage;
    parseOptionalLanguage(Lang);
    StringRef Name;
    SMLoc NameLoc = getTok().getLoc();
    if (parseIdentifier(Name))
      return Error(NameLoc, "expected name");
    std::optional<std::string> AltName;
    if (parseOptionalToken(AsmToken::LParen)) {
      StringRef Alt;
      if (parseIdentifier(Alt) || parseRParen())
        return Error(NameLoc, "expected (altname)");
      AltName = Alt.str();
    }
    if (parseToken(AsmToken::Colon))
      return true;

    MasmType Type;
    StringRef Spelled;
    bool IsAbs = false;
    if (getTok().is(AsmToken::Identifier) &&
        getTok().getString().equals_insensitive("abs")) {
      Lex();
      IsAbs = true;
    } else {
      if (getTok().is(AsmToken::Identifier)) {
        StringRef T = getTok().getIdentifier();
        MasmType Probe;
        if (!resolveType(T, Probe) &&
            !StringSwitch<bool>(T)
                 .CasesLower({"ptr", "near", "far", "near32", "far32", "proc"},
                             true)
                 .Default(false))
          return TokError("unrecognized type");
      }
      if (parseTypeSpec(Type, Spelled))
        return true;
    }
    bool IsProc =
        StringSwitch<bool>(Spelled)
            .CasesLower({"proc", "near", "far", "near32", "far32"}, true)
            .Default(false);

    std::string SymName = Name.str();
    auto Existing = DecoratedNames.find(Name.lower());
    if (Existing != DecoratedNames.end()) {
      SymName = Existing->second;
    } else {
      SymName = decorateName(Name, Lang, IsProc, 0);
      if (SymName != Name) {
        DecoratedNames[Name.lower()] = SymName;
        Variable &Var = Variables[Name.lower()];
        Var.Name = NameSaver.save(Name);
        Var.IsText = true;
        Var.TextValue = SymName;
        Var.Redefinable = Variable::REDEFINABLE;
      }
    }
    MCSymbol *Sym = getContext().parseSymbol(SymName);
    if (!IsAbs && !IsProc) {
      AsmTypeInfo Info;
      Info.Name = NameSaver.save(Type.Name);
      Info.Size = Info.ElementSize = Type.Size;
      Info.Length = 1;
      KnownType[Name.lower()] = Info;
      KnownType[StringRef(SymName).lower()] = Info;
    }
    if (AltName) {
      MCSymbol *Alt = getContext().parseSymbol(*AltName);
      getStreamer().emitWeakReference(Sym, Alt);
      return false;
    }
    if (ObjectMode || IsExternDef) {
      DeferredExterns.push_back({Sym, IsExternDef});
    } else {
      static_cast<MCSymbolCOFF *>(Sym)->setExternal(true);
      getStreamer().emitSymbolAttribute(Sym, MCSA_Extern);
    }
    return false;
  };

  if (parseMany(parseOp))
    return addErrorSuffix(IsExternDef ? " in directive 'externdef'"
                                      : " in directive 'extern'");
  return false;
}

/// parseDirectiveMasmComm
///   ::= COMM [langtype] [NEAR | FAR] name:type[:count] [, ...]
bool MasmParser::parseDirectiveMasmComm() {
  auto parseOp = [&]() -> bool {
    MasmLanguage Lang = DefaultLanguage;
    parseOptionalLanguage(Lang);
    if (getTok().is(AsmToken::Identifier) &&
        (getTok().getString().equals_insensitive("near") ||
         getTok().getString().equals_insensitive("far")) &&
        peekTok().isNot(AsmToken::Colon))
      Lex();
    StringRef Name;
    SMLoc NameLoc = getTok().getLoc();
    if (parseIdentifier(Name))
      return Error(NameLoc, "expected name");
    MasmType Type;
    StringRef Spelled;
    if (parseToken(AsmToken::Colon) || parseTypeSpec(Type, Spelled))
      return true;
    int64_t Count = 1;
    if (parseOptionalToken(AsmToken::Colon) && parseAbsoluteExpression(Count))
      return true;
    if (Count <= 0)
      return Error(NameLoc, "COMM count must be positive");
    std::string SymName = decorateName(Name, Lang, false, 0);
    MCSymbol *Sym = getContext().parseSymbol(SymName);
    uint64_t AlignVal =
        std::min<uint64_t>(PowerOf2Ceil(std::max(1u, Type.Size)), 16);
    getStreamer().emitCommonSymbol(Sym, Type.Size * Count, Align(AlignVal));
    AsmTypeInfo Info;
    Info.Name = NameSaver.save(Type.Name);
    Info.ElementSize = Type.Size;
    Info.Length = Count;
    Info.Size = Type.Size * Count;
    KnownType[Name.lower()] = Info;
    KnownType[StringRef(SymName).lower()] = Info;
    if (SymName != Name) {
      DecoratedNames[Name.lower()] = SymName;
      Variable &Var = Variables[Name.lower()];
      Var.Name = NameSaver.save(Name);
      Var.IsText = true;
      Var.TextValue = SymName;
    }
    return false;
  };
  if (parseMany(parseOp))
    return addErrorSuffix(" in directive 'comm'");
  return false;
}

/// parseDirectivePublic
///   ::= PUBLIC [langtype] name [, [langtype] name]*
bool MasmParser::parseDirectivePublic() {
  auto parseOp = [&]() -> bool {
    MasmLanguage Lang = DefaultLanguage;
    parseOptionalLanguage(Lang);
    SMLoc Loc = getTok().getLoc();
    StringRef Name;
    if (parseIdentifier(Name))
      return Error(Loc, "expected identifier");
    MCSymbol *Sym = getContext().parseSymbol(Name);
    if (Sym->isTemporary())
      return Error(Loc, "non-local symbol required");
    if (!is64Bit() && Lang != LANG_NONE && Lang != LANG_SYSCALL &&
        !DecoratedNames.count(Name.lower()) &&
        !llvm::any_of(DecoratedNames,
                      [&](const auto &E) { return E.second == Name; })) {
      PublicRequests.push_back({Name.str(), Lang});
      return false;
    }
    if (!getStreamer().emitSymbolAttribute(Sym, MCSA_Global))
      return Error(Loc, "unable to emit symbol attribute");
    return false;
  };
  if (parseMany(parseOp))
    return addErrorSuffix(" in directive");
  return false;
}

void MasmParser::finalizeMasmSymbols() {
  // /Zf: every label defined in a section becomes public.
  if (AllPublic) {
    std::vector<MCSymbol *> Defined;
    for (const auto &E : getContext().getSymbols()) {
      MCSymbol *Sym = E.second.Symbol;
      StringRef Name = E.first();
      if (!Sym || Sym->isTemporary() || !Sym->isInSection() ||
          Sym->isVariable() || Name.starts_with("@") || Name.starts_with(".") ||
          Name.starts_with("$"))
        continue;
      Defined.push_back(Sym);
    }
    for (MCSymbol *Sym : Defined)
      getStreamer().emitSymbolAttribute(Sym, MCSA_Global);
  }
  if (!PendingLinkerDirectives.empty()) {
    if (!getStreamer().getCurrentSection().first)
      Out.initSections(getTargetParser().getSTI());
    emitLinkerDirective("");
  }
  bool ObjectMode = getStreamer().getAssemblerPtr() != nullptr;
  for (const DeferredExtern &D : DeferredExterns) {
    if (!D.Sym->isUndefined() || D.Sym->isVariable()) {
      getStreamer().emitSymbolAttribute(D.Sym, MCSA_Global);
      continue;
    }
    // Unreferenced externals are not emitted, so that include files can
    // declare far more than a module uses.
    if (ObjectMode && !D.Sym->isRegistered())
      continue;
    static_cast<MCSymbolCOFF *>(D.Sym)->setExternal(true);
    getStreamer().emitSymbolAttribute(D.Sym, MCSA_Extern);
  }
  DeferredExterns.clear();

  for (const PublicRequest &R : PublicRequests) {
    MCSymbol *Sym = getContext().lookupSymbol(R.Name);
    if (!Sym)
      continue;
    auto PIt = Protos.find(StringRef(R.Name).lower());
    bool IsProc = PIt != Protos.end();
    unsigned Bytes = 0;
    if (IsProc)
      for (const ProcParam &P : PIt->second.Params)
        Bytes += alignTo(std::max(4u, P.Type.Size), 4);
    std::string Decorated = decorateName(R.Name, R.Lang, IsProc, Bytes);
    if (Decorated == R.Name) {
      getStreamer().emitSymbolAttribute(Sym, MCSA_Global);
      continue;
    }
    MCSymbol *Alias = getContext().parseSymbol(Decorated);
    if (!Alias->isUndefined() || Alias->isVariable())
      continue;
    getStreamer().emitAssignment(Alias,
                                 MCSymbolRefExpr::create(Sym, getContext()));
    getStreamer().emitSymbolAttribute(Alias, MCSA_Global);
  }
  PublicRequests.clear();
  if (CVLevel)
    cvFinish();
}

/// parseDirectiveOption
///   ::= OPTION option [, option]*
bool MasmParser::parseDirectiveOption(SMLoc Loc) {
  auto parseOption = [&]() -> bool {
    StringRef Option;
    SMLoc OptLoc = getTok().getLoc();
    if (parseIdentifier(Option))
      return Error(OptLoc, "expected identifier for option name");
    std::string O = Option.lower();
    auto parseValue = [&](StringRef &Value) -> bool {
      if (parseToken(AsmToken::Colon, "expected ':' after OPTION " + Option))
        return true;
      SMLoc ValLoc = getTok().getLoc();
      if (parseIdentifier(Value))
        return Error(ValLoc, "expected value for OPTION " + Option);
      return false;
    };
    // Options that take no argument.
    if (StringSwitch<bool>(O)
            .Cases({"dotname", "nodotname", "m510", "nom510", "oldstructs",
                    "nooldstructs", "oldmacros", "nooldmacros"},
                   true)
            .Cases({"expr16", "expr32", "emulator", "noemulator", "ljmp",
                    "noljmp", "readonly", "noreadonly", "nosignextend"},
                   true)
            .Default(false))
      return false;
    if (O == "scoped") {
      OptionScoped = true;
      return false;
    }
    if (O == "noscoped") {
      OptionScoped = false;
      return false;
    }
    StringRef Value;
    if (O == "casemap") {
      if (parseValue(Value))
        return true;
      std::string V = Value.lower();
      if (V == "none")
        setCaseMap(CASEMAP_NONE);
      else if (V == "notpublic")
        setCaseMap(CASEMAP_NOTPUBLIC);
      else if (V == "all")
        setCaseMap(CASEMAP_ALL);
      else
        return Error(OptLoc, "invalid OPTION CASEMAP value '" + Value + "'");
      return false;
    }
    if (O == "language") {
      if (parseValue(Value))
        return true;
      std::optional<MasmLanguage> Lang = parseLanguageName(Value);
      if (!Lang)
        return Error(OptLoc, "unknown language type '" + Value + "'");
      DefaultLanguage = *Lang;
      return false;
    }
    if (O == "proc") {
      if (parseValue(Value))
        return true;
      std::string V = Value.lower();
      if (V == "private") {
        OptionProcPrivate = true;
        OptionProcExport = false;
      } else if (V == "public") {
        OptionProcPrivate = OptionProcExport = false;
      } else if (V == "export") {
        OptionProcPrivate = false;
        OptionProcExport = true;
      } else {
        return Error(OptLoc, "invalid OPTION PROC value '" + Value + "'");
      }
      return false;
    }
    if (O == "prologue" || O == "epilogue") {
      if (parseToken(AsmToken::Colon) || parseIdentifier(Value))
        return TokError("expected :macroId after OPTION " + Option.upper());
      std::string V = Value.lower();
      std::string &Target = O == "prologue" ? OptionPrologue : OptionEpilogue;
      if (V == "none")
        Target = "none";
      else if (V == "prologuedef" || V == "epiloguedef")
        Target.clear();
      else
        Target = Value.str();
      return false;
    }
    if (O == "fieldalign" || O == "procalign") {
      int64_t N;
      SMLoc ValLoc;
      if (parseToken(AsmToken::Colon))
        return true;
      ValLoc = getTok().getLoc();
      if (parseAbsoluteExpression(N))
        return true;
      if (N < 1 || N > 256 || !isPowerOf2_64(N))
        return Error(ValLoc, "alignment must be a power of two from 1 to 256");
      (O == "fieldalign" ? OptionFieldAlign : OptionProcAlign) = unsigned(N);
      return false;
    }
    if (O == "segment" || O == "offset" || O == "frame" || O == "win64") {
      // Accepted for compatibility; flat COFF output is unaffected.
      if (parseToken(AsmToken::Colon))
        return true;
      if (getTok().is(AsmToken::Integer)) {
        Lex();
        return false;
      }
      return parseIdentifier(Value);
    }
    if (O == "nokeyword") {
      std::string List;
      if (parseToken(AsmToken::Colon) || parseAngleBracketString(List))
        return TokError("expected :<keyword list> after OPTION NOKEYWORD");
      SmallVector<StringRef, 8> Words;
      StringRef(List).split(Words, ',', -1, false);
      for (StringRef W : Words)
        DirectiveKindMap.erase(W.trim().lower());
      return false;
    }
    return Error(OptLoc, "OPTION '" + Option + "' is not supported");
  };

  if (parseMany(parseOption))
    return addErrorSuffix(" in OPTION directive");
  return false;
}

/// parseDirectiveModel
///   ::= .MODEL memorymodel [, langtype] [, stackoption]
bool MasmParser::parseDirectiveModel(SMLoc Loc) {
  StringRef Model;
  if (parseIdentifier(Model))
    return TokError("expected memory model in '.model' directive");
  while (parseOptionalToken(AsmToken::Comma)) {
    StringRef Word;
    SMLoc WordLoc = getTok().getLoc();
    if (parseIdentifier(Word))
      return Error(WordLoc, "expected language or stack option");
    if (std::optional<MasmLanguage> Lang = parseLanguageName(Word)) {
      DefaultLanguage = *Lang;
      continue;
    }
    if (!Word.equals_insensitive("nearstack") &&
        !Word.equals_insensitive("farstack"))
      return Error(WordLoc, "unexpected '" + Word + "' in '.model' directive");
  }
  return parseEOL();
}

/// parseDirectiveGoto
///   ::= GOTO label      (inside a macro; jumps to the ":label" line)
bool MasmParser::parseDirectiveGoto(SMLoc Loc) {
  StringRef Label;
  if (parseIdentifier(Label))
    return TokError("expected label in 'goto' directive");
  if (ActiveMacros.empty())
    return Error(Loc, "'goto' is only valid inside a macro");
  StringRef Buf = SrcMgr.getMemoryBuffer(CurBuffer)->getBuffer();
  const char *Target = nullptr;
  size_t Pos = 0;
  while (Pos < Buf.size()) {
    size_t EOL = Buf.find_first_of("\r\n", Pos);
    if (EOL == StringRef::npos)
      EOL = Buf.size();
    StringRef Line = Buf.slice(Pos, EOL).trim();
    if (Line.consume_front(":") && Line.trim().equals_insensitive(Label)) {
      size_t Next = EOL;
      while (Next < Buf.size() && (Buf[Next] == '\r' || Buf[Next] == '\n'))
        ++Next;
      Target = Buf.data() + Next;
      break;
    }
    Pos = EOL + 1;
  }
  if (!Target)
    return Error(Loc, "'goto' target ':" + Label + "' not found in macro");
  // Leave any conditional blocks opened since the macro was entered.
  while (TheCondStack.size() > ActiveMacros.back()->CondStackDepth) {
    TheCondState = TheCondStack.back();
    TheCondStack.pop_back();
  }
  jumpToLoc(SMLoc::getFromPointer(Target), CurBuffer,
            EndStatementAtEOFStack.back());
  Lexer.UnLex(AsmToken(AsmToken::EndOfStatement, StringRef(Target, 0)));
  Lex();
  return false;
}

/// parseDirectiveContext
///   ::= (PUSHCONTEXT | POPCONTEXT) (ASSUMES | RADIX | LISTING | CPU | ALL)
bool MasmParser::parseDirectiveContext(bool Push, SMLoc Loc) {
  StringRef Kind;
  if (parseIdentifier(Kind) ||
      !StringSwitch<bool>(Kind.lower())
           .Cases({"assumes", "radix", "listing", "cpu", "all"}, true)
           .Default(false))
    return Error(Loc, "expected ASSUMES, RADIX, LISTING, CPU or ALL");
  if (parseEOL())
    return true;
  bool Assumes = Kind.equals_insensitive("assumes") ||
                 Kind.equals_insensitive("all");
  if (Push) {
    if (Assumes)
      getTargetParser().pushMasmAssumptions();
    ContextStack.push_back({getLexer().getMasmDefaultRadix(), OptionScoped,
                            DefaultLanguage, Assumes});
    return false;
  }
  if (ContextStack.empty())
    return Error(Loc, "'popcontext' without matching 'pushcontext'");
  getLexer().setMasmDefaultRadix(ContextStack.back().Radix);
  OptionScoped = ContextStack.back().Scoped;
  DefaultLanguage = ContextStack.back().Language;
  if (ContextStack.back().Assumes)
    getTargetParser().popMasmAssumptions();
  ContextStack.pop_back();
  return false;
}

/// IF1/IF2/ELSEIF1/ELSEIF2: this assembler makes a single pass, so pass-one
/// blocks are always assembled and pass-two blocks never are.
bool MasmParser::parseDirectiveIfPass(SMLoc Loc, DirectiveKind DirKind) {
  bool PassOne = DirKind == DK_IF1 || DirKind == DK_ELSEIF1;
  if (DirKind == DK_IF1 || DirKind == DK_IF2) {
    TheCondStack.push_back(TheCondState);
    TheCondState.TheCond = AsmCond::IfCond;
    if (TheCondState.Ignore) {
      eatToEndOfStatement();
      return false;
    }
    if (parseEOL())
      return true;
    TheCondState.CondMet = PassOne;
    TheCondState.Ignore = !PassOne;
    return false;
  }
  if (TheCondState.TheCond != AsmCond::IfCond &&
      TheCondState.TheCond != AsmCond::ElseIfCond)
    return Error(Loc, "Encountered a .elseif that doesn't follow an .if or  an"
                      " .elseif");
  TheCondState.TheCond = AsmCond::ElseIfCond;
  bool LastIgnoreState = !TheCondStack.empty() && TheCondStack.back().Ignore;
  if (LastIgnoreState || TheCondState.CondMet) {
    TheCondState.Ignore = true;
    eatToEndOfStatement();
    return false;
  }
  if (parseEOL())
    return true;
  TheCondState.CondMet = PassOne;
  TheCondState.Ignore = !PassOne;
  return false;
}

/// parseDirectiveSafeSEH
///   ::= .SAFESEH handler
bool MasmParser::parseDirectiveSafeSEH(SMLoc Loc) {
  MCSymbol *Sym;
  SMLoc SymLoc = getTok().getLoc();
  if (parseSymbol(Sym))
    return Error(SymLoc, "expected handler name in '.safeseh' directive");
  if (parseEOL())
    return true;
  if (is64Bit())
    return Error(Loc, "'.safeseh' is only valid in 32-bit code");
  getStreamer().emitCOFFSafeSEH(Sym);
  return false;
}

/// parseDirectiveIncludelib
///   ::= INCLUDELIB libname | <libname> | "libname"
bool MasmParser::parseDirectiveIncludelib(SMLoc Loc) {
  std::string Lib;
  if (getTok().is(AsmToken::String)) {
    Lib = getTok().getStringContents().str();
    Lex();
  } else if (getTok().is(AsmToken::Less) && !parseAngleBracketString(Lib)) {
  } else {
    Lib = StringRef(parseStringTo(AsmToken::EndOfStatement)).trim().str();
  }
  if (Lib.empty())
    return Error(Loc, "expected library name in 'includelib' directive");
  if (parseEOL())
    return true;
  std::string Arg = " /DEFAULTLIB:";
  if (StringRef(Lib).contains(' '))
    Arg += "\"" + Lib + "\"";
  else
    Arg += Lib;
  emitLinkerDirective(Arg);
  return false;
}

/// .CONST, .FARDATA, .FARDATA?, .STACK, .STARTUP
bool MasmParser::parseDirectiveSimplifiedSegment(DirectiveKind DirKind,
                                                 SMLoc Loc) {
  if (DirKind == DK_STACK) {
    // The stack size is a linker setting (/STACK) for COFF images.
    eatToEndOfStatement();
    return false;
  }
  if (parseEOL())
    return true;
  switch (DirKind) {
  case DK_CONST:
    getStreamer().switchSection(getContext().getCOFFSection(
        ".rdata",
        COFF::IMAGE_SCN_CNT_INITIALIZED_DATA | COFF::IMAGE_SCN_MEM_READ));
    break;
  case DK_FARDATA:
    getStreamer().switchSection(getContext().getCOFFSection(
        ".data", COFF::IMAGE_SCN_CNT_INITIALIZED_DATA |
                     COFF::IMAGE_SCN_MEM_READ | COFF::IMAGE_SCN_MEM_WRITE));
    break;
  case DK_FARDATA_UN:
    getStreamer().switchSection(getContext().getCOFFSection(
        ".bss", COFF::IMAGE_SCN_CNT_UNINITIALIZED_DATA |
                    COFF::IMAGE_SCN_MEM_READ | COFF::IMAGE_SCN_MEM_WRITE));
    break;
  case DK_STARTUP:
    // Flat model programs need no start-up code.
    break;
  default:
    llvm_unreachable("unexpected simplified segment directive");
  }
  return false;
}

/// parseDirectiveExit
///   ::= .EXIT [expression]
bool MasmParser::parseDirectiveExit(SMLoc Loc) {
  std::string ValueText = parseExpandedText();
  StringRef Value = StringRef(ValueText).trim();
  std::string Text;
  if (!Value.empty())
    Text += "mov eax, " + Value.str() + "\n";
  Text += "ret\n";
  ++RawRetCount;
  return emitHLLText(Loc, Text);
}

//===----------------------------------------------------------------------===//
// PROC, LOCAL, PROTO, INVOKE and procedure-scoped labels.
//===----------------------------------------------------------------------===//

static bool isCalleeCleanup(int Lang) {
  // Matches MasmParser::MasmLanguage: STDCALL, PASCAL, FORTRAN, BASIC,
  // FASTCALL and VECTORCALL.
  return Lang >= 3 && Lang <= 8;
}

// 32-bit FASTCALL and VECTORCALL pass leading arguments in registers.
static bool isRegisterConvention(int Lang) { return Lang == 7 || Lang == 8; }

static std::string ptrTypeText(StringRef TypeName, bool IsStruct,
                               StringRef Mem) {
  if (IsStruct)
    return ("(" + TypeName + " ptr " + Mem + ")").str();
  return (TypeName + " ptr " + Mem).str();
}

/// Parameters of PROC and PROTO:
///   [name]:type | name:VARARG  [, ...]
bool MasmParser::parseProcParams(std::vector<ProcParam> &Params, bool &Vararg,
                                 bool NamesRequired) {
  Vararg = false;
  while (getTok().isNot(AsmToken::EndOfStatement) &&
         getTok().isNot(AsmToken::Eof)) {
    if (parseOptionalToken(AsmToken::Comma)) {
      // A trailing comma continues the list on the next line.
      parseOptionalToken(AsmToken::EndOfStatement);
      continue;
    }
    if (Vararg)
      return TokError("VARARG must be the last parameter");
    ProcParam P;
    SMLoc ParamLoc = getTok().getLoc();
    if (getTok().is(AsmToken::Identifier)) {
      StringRef Name;
      if (parseIdentifier(Name))
        return Error(ParamLoc, "expected parameter name");
      P.Name = Name.str();
    } else if (NamesRequired) {
      return Error(ParamLoc, "expected parameter name");
    }
    if (parseOptionalToken(AsmToken::Colon)) {
      if (getTok().is(AsmToken::Identifier) &&
          getTok().getString().equals_insensitive("vararg")) {
        Lex();
        P.Vararg = true;
        Vararg = true;
      } else {
        StringRef Spelled;
        if (parseTypeSpec(P.Type, Spelled))
          return true;
      }
    } else if (!NamesRequired) {
      return Error(ParamLoc, "expected ':' and parameter type");
    } else {
      // Untyped PROC parameters default to the stack word size.
      resolveType(is64Bit() ? "qword" : "dword", P.Type);
    }
    Params.push_back(std::move(P));
  }
  return false;
}

/// parseDirectiveProto
///   ::= name PROTO [distance] [langtype] [[name]:type [, ...]]
bool MasmParser::parseDirectiveProto(StringRef Name, SMLoc NameLoc) {
  ProtoInfo Proto;
  Proto.Name = Name.str();
  Proto.Lang = DefaultLanguage;
  if (getTok().is(AsmToken::Identifier) && peekTok().isNot(AsmToken::Colon)) {
    StringRef W = getTok().getString();
    if (W.equals_insensitive("near") || W.equals_insensitive("near32"))
      Lex();
    else if (W.equals_insensitive("far") || W.equals_insensitive("far32")) {
      if (is64Bit())
        return TokError("far procedures are not supported in 64-bit mode");
      Proto.Far = true;
      Lex();
    }
  }
  parseOptionalLanguage(Proto.Lang, /*BeforeColon=*/true);
  if (parseOptionalToken(AsmToken::Comma))
    parseOptionalToken(AsmToken::EndOfStatement);
  if (parseProcParams(Proto.Params, Proto.Vararg, /*NamesRequired=*/false))
    return addErrorSuffix(" in 'proto' directive");
  if (Proto.Vararg)
    Proto.Params.pop_back();
  if (parseEOL())
    return true;

  if (!ParsingTypedefProto) {
    unsigned Bytes = 0;
    for (const ProcParam &P : Proto.Params)
      Bytes += is64Bit() ? 8 : alignTo(std::max(4u, P.Type.Size), 4);
    std::string Decorated = decorateName(Name, Proto.Lang, true, Bytes);
    if (Decorated != Name) {
      DecoratedNames[Name.lower()] = Decorated;
      Variable &Var = Variables[Name.lower()];
      Var.Name = NameSaver.save(Name);
      Var.IsText = true;
      Var.TextValue = Decorated;
      Var.Redefinable = Variable::REDEFINABLE;
      Protos[StringRef(Decorated).lower()] = Proto;
    }
  }
  Protos[Name.lower()] = std::move(Proto);
  return false;
}

/// parseDirectiveProc
///   ::= name PROC [distance] [langtype] [visibility] [<prologuearg>]
///         [FRAME [:handler]] [USES reglist] [,] [param[:type] [, ...]]
bool MasmParser::parseDirectiveProc(StringRef Name, SMLoc NameLoc,
                                    StringRef Directive) {
  if (!getStreamer().getCurrentFragment())
    return Error(NameLoc, "expected section directive");

  ProcInfo P;
  P.Id = ++ProcCounter;
  P.Loc = NameLoc;
  P.Lang = DefaultLanguage;
  bool Private = OptionProcPrivate, Export = OptionProcExport;
  std::string Handler;

  // The name may already be the decorated form from a PROTO text macro.
  std::string SourceName = Name.str();
  bool FromProto = false;
  for (const auto &E : DecoratedNames) {
    if (E.second == Name) {
      auto PIt = Protos.find(E.first());
      if (PIt != Protos.end()) {
        SourceName = PIt->second.Name;
        P.Lang = PIt->second.Lang;
        FromProto = true;
      }
      break;
    }
  }

  int Stage = 0;
  while (getTok().is(AsmToken::Identifier) &&
         (peekTok().isNot(AsmToken::Colon) ||
          getTok().getString().equals_insensitive("frame"))) {
    StringRef W = getTok().getString();
    SMLoc WLoc = getTok().getLoc();
    std::string L = W.lower();
    // Attributes come in order: distance, language, visibility, then
    // FRAME / USES / <prologuearg>.
    int WStage = (L == "near" || L == "near32" || L == "far" || L == "far32")
                     ? 1
                 : parseLanguageName(W)                               ? 2
                 : (L == "private" || L == "public" || L == "export") ? 3
                 : (L == "frame" || L == "uses")                      ? 4
                                                                      : 0;
    if (WStage && (WStage < Stage || (WStage < 4 && WStage == Stage)))
      return Error(WLoc, "expected newline in '" + Directive + "' directive");
    if (WStage)
      Stage = WStage;
    if (L == "near" || L == "near32") {
      Lex();
    } else if (L == "far" || L == "far32") {
      Lex();
      if (is64Bit())
        return Error(WLoc, "far procedures are not supported in 64-bit mode");
      P.Far = true;
    } else if (std::optional<MasmLanguage> Lang = parseLanguageName(W)) {
      P.Lang = *Lang;
      Lex();
    } else if (L == "private") {
      Private = true;
      Lex();
    } else if (L == "public") {
      Private = false;
      Lex();
    } else if (L == "export") {
      Export = true;
      Private = false;
      Lex();
    } else if (L == "frame") {
      P.Framed = true;
      Lex();
      if (parseOptionalToken(AsmToken::Colon)) {
        StringRef H;
        if (parseIdentifier(H))
          return TokError("expected exception handler after 'frame:'");
        Handler = H.str();
      }
    } else if (L == "uses") {
      Lex();
      while (getTok().is(AsmToken::Identifier) &&
             masmRegisterSize(getTok().getString())) {
        std::string R = getTok().getString().lower();
        unsigned Width = pushWidth(R);
        if (Width == 1 || Width > 8 || (is64Bit() && Width == 4))
          return TokError("register '" + R + "' cannot be saved by USES");
        P.Uses.push_back(R);
        Lex();
      }
      if (P.Uses.empty())
        return TokError("expected register list after USES");
    } else {
      break;
    }
    if (getTok().is(AsmToken::Less)) {
      std::string Arg;
      if (parseAngleBracketString(Arg))
        return true;
      P.PrologueArg = Arg;
    }
  }
  if (getTok().is(AsmToken::Less)) {
    std::string Arg;
    if (parseAngleBracketString(Arg))
      return true;
    P.PrologueArg = Arg;
  }
  if (parseOptionalToken(AsmToken::Comma))
    parseOptionalToken(AsmToken::EndOfStatement);
  bool Vararg = false;
  if (parseProcParams(P.Params, Vararg, /*NamesRequired=*/true))
    return addErrorSuffix(" in 'proc' directive");
  if (parseEOL())
    return true;

  // Parameter layout.
  const bool Is64 = is64Bit();
  P.Vararg = Vararg;
  const char *FrameReg = Is64 ? "rbp" : "ebp";
  // A FAR return address also holds CS.
  unsigned Offset = Is64 ? 16 : P.Far ? 12 : 8;
  // 32-bit FASTCALL / VECTORCALL: registers for the leading arguments.
  std::vector<std::string> RegFor(P.Params.size());
  if (!Is64 && isRegisterConvention(P.Lang) && !Vararg) {
    static const char *const Regs[3][2] = {
        {"cl", "dl"}, {"cx", "dx"}, {"ecx", "edx"}};
    unsigned IntRegs = 0, VecRegs = 0;
    for (size_t I = 0; I < P.Params.size(); ++I) {
      const MasmType &T = P.Params[I].Type;
      if (T.Real) {
        if (P.Lang == LANG_VECTORCALL && VecRegs < 6)
          RegFor[I] = "xmm" + std::to_string(VecRegs++);
      } else if (!T.IsStruct && T.Size <= 4 && IntRegs < 2) {
        RegFor[I] = Regs[T.Size == 1 ? 0 : T.Size == 2 ? 1 : 2][IntRegs++];
      }
    }
  }
  bool Reverse =
      P.Lang == LANG_PASCAL || P.Lang == LANG_FORTRAN || P.Lang == LANG_BASIC;
  std::vector<size_t> Order(P.Params.size());
  for (size_t I = 0; I < Order.size(); ++I)
    Order[I] = Reverse ? Order.size() - 1 - I : I;
  for (size_t I : Order) {
    ProcParam &Param = P.Params[I];
    unsigned Slot = Is64 ? 8 : alignTo(std::max(4u, Param.Type.Size), 4);
    if (!RegFor[I].empty()) {
      // A register parameter lives in a hidden local of the frame.
      unsigned Size = Param.Type.Size;
      P.LocalBytes =
          alignTo(P.LocalBytes + Size, std::min(std::max(1u, Size), 4u));
      ProcSymbol S;
      S.Offset = -int(P.LocalBytes);
      S.Size = S.ElementSize = Size;
      S.Replacement = Param.Type.Name;
      P.Symbols[StringRef(Param.Name).lower()] = S;
      P.RegParams.push_back({RegFor[I], StringRef(Param.Name).lower()});
      P.ParamBytes += Slot;
      continue;
    }
    if (!Param.Vararg) {
      ProcSymbol S;
      S.Offset = Offset;
      S.Size = S.ElementSize = Param.Type.Size;
      S.Replacement = ptrTypeText(
          Param.Type.Name, Param.Type.IsStruct,
          ("[" + Twine(FrameReg) + "+" + Twine(Offset) + "t]").str());
      P.Symbols[StringRef(Param.Name).lower()] = S;
      P.ParamBytes += Slot;
      P.StackParamBytes += Slot;
    } else {
      // VARARG: the parameter names the first variable argument.
      ProcSymbol S;
      S.Offset = Offset;
      S.Size = S.ElementSize = pointerSize();
      S.Replacement =
          ("[" + Twine(FrameReg) + "+" + Twine(Offset) + "t]").str();
      P.Symbols[StringRef(Param.Name).lower()] = S;
    }
    Offset += Slot;
  }
  P.Name = SourceName;

  // Record a prototype so that INVOKE works for procedures defined first.
  if (!Protos.count(StringRef(SourceName).lower())) {
    ProtoInfo Proto;
    Proto.Name = SourceName;
    Proto.Lang = P.Lang;
    for (const ProcParam &Param : P.Params)
      if (!Param.Vararg)
        Proto.Params.push_back(Param);
    Proto.Vararg = Vararg;
    Proto.Far = P.Far;
    Protos[StringRef(SourceName).lower()] = Proto;
  }

  // 32-bit name decoration: keep the source name local and publish the
  // decorated name as an alias.
  std::string SymName = Name.str();
  std::string Decorated = SymName;
  if (!FromProto)
    Decorated =
        decorateName(SourceName, P.Lang, true, Vararg ? 0 : P.ParamBytes);
  bool Aliased = Decorated != SymName;

  std::string Text;
  if (OptionProcAlign > 1)
    Text = "align " + std::to_string(OptionProcAlign) + "t\n";
  Text += ".masm_proc " + SymName;
  if (Private || Aliased)
    Text += " private";
  if (Export && !Aliased)
    Text += " export";
  if (P.Framed) {
    Text += " frame";
    if (!Handler.empty())
      Text += ":" + Handler;
  }
  Text += "\n";

  if (Aliased) {
    MCSymbol *Sym = getContext().parseSymbol(SymName);
    MCSymbol *Alias = getContext().parseSymbol(Decorated);
    getStreamer().emitAssignment(Alias,
                                 MCSymbolRefExpr::create(Sym, getContext()));
    if (!Private)
      getStreamer().emitSymbolAttribute(Alias, MCSA_Global);
    if (Export)
      emitLinkerDirective(" /EXPORT:" + Decorated);
    Protos[StringRef(Decorated).lower()] =
        Protos[StringRef(SourceName).lower()];
  }

  P.Name = SymName;
  ProcStack.push_back(std::move(P));
  return emitHLLText(NameLoc, Text);
}

/// parseDirectiveLocal
///   ::= LOCAL name[[count]][:type] [, ...]
bool MasmParser::parseDirectiveLocal(SMLoc Loc) {
  if (ProcStack.empty())
    return Error(Loc, "LOCAL is only valid inside a procedure or macro");
  ProcInfo &P = ProcStack.back();
  if (P.PrologueDone)
    return Error(Loc, "LOCAL must come before the first instruction of a "
                      "procedure");
  auto parseOp = [&]() -> bool {
    StringRef Name;
    SMLoc NameLoc = getTok().getLoc();
    if (parseIdentifier(Name))
      return Error(NameLoc, "expected local variable name");
    int64_t Count = 1;
    if (parseOptionalToken(AsmToken::LBrac)) {
      if (parseAbsoluteExpression(Count) ||
          parseToken(AsmToken::RBrac, "expected ']'"))
        return true;
      if (Count <= 0)
        return Error(NameLoc, "array size must be positive");
    }
    MasmType Type;
    if (parseOptionalToken(AsmToken::Colon)) {
      StringRef Spelled;
      if (parseTypeSpec(Type, Spelled))
        return true;
    } else {
      resolveType(is64Bit() ? "qword" : "dword", Type);
    }
    unsigned Size = Type.Size * Count;
    unsigned AlignTo = std::min(
        std::max(1u, Type.IsStruct ? pointerSize() : Type.Size), pointerSize());
    P.LocalBytes = alignTo(P.LocalBytes + Size, AlignTo);
    ProcSymbol S;
    S.Offset = -int(P.LocalBytes);
    S.Size = Size;
    S.ElementSize = Type.Size;
    S.Length = Count;
    // The frame-relative text is finalized with the prologue.
    S.Replacement = Type.Name + (Type.IsStruct ? "\x01" : "");
    P.Symbols[Name.lower()] = S;
    return false;
  };
  if (parseMany(parseOp))
    return addErrorSuffix(" in 'local' directive");
  return false;
}

unsigned MasmParser::pushWidth(StringRef Reg) const {
  std::string L = Reg.lower();
  if (L.size() == 2 && L[1] == 's' && StringRef("cdefgs").contains(L[0]))
    return pointerSize();
  return masmRegisterSize(L).value_or(0);
}

unsigned MasmParser::usesBytes(const ProcInfo &P) const {
  unsigned Bytes = 0;
  for (const std::string &R : P.Uses)
    Bytes += pushWidth(R);
  return Bytes;
}

bool MasmParser::procNeedsFrame(const ProcInfo &P) const {
  bool HasParams = llvm::any_of(
      P.Params, [](const ProcParam &Param) { return !Param.Name.empty(); });
  return HasParams || P.LocalBytes > 0;
}

bool MasmParser::emitPrologue(ProcInfo &P, SMLoc Loc, SMLoc ExitLoc) {
  P.PrologueDone = true;
  const bool Is64 = is64Bit();
  const char *FrameReg = Is64 ? "rbp" : "ebp";
  const char *StackReg = Is64 ? "rsp" : "esp";
  unsigned UsesBytes = usesBytes(P);
  P.HasFrame = procNeedsFrame(P) && OptionPrologue != "none";
  bool FramePointer = procNeedsFrame(P);
  // Locals live below the saved USES registers.
  unsigned LocalBytes = P.LocalBytes;
  if (Is64)
    LocalBytes = alignTo(UsesBytes + LocalBytes, 16) - UsesBytes;
  else
    LocalBytes = alignTo(LocalBytes, 4);
  P.LocalBytes = LocalBytes;
  for (auto &E : P.Symbols) {
    ProcSymbol &S = E.second;
    if (S.Offset >= 0)
      continue;
    StringRef Type = S.Replacement;
    bool IsStruct = Type.consume_back("\x01");
    int Off = S.Offset - int(UsesBytes);
    S.Replacement = ptrTypeText(
        Type, IsStruct, ("[" + Twine(FrameReg) + Twine(Off) + "t]").str());
  }
  (void)FramePointer;

  std::string Text;
  if (!OptionPrologue.empty() && OptionPrologue != "none") {
    std::string Regs;
    for (const std::string &R : P.Uses)
      Regs += (Regs.empty() ? "" : ",") + R;
    Text = OptionPrologue + " " + P.Name + ", 0, " +
           std::to_string(P.ParamBytes) + "t, " + std::to_string(LocalBytes) +
           "t" + ", <" + Regs + ">, <" + P.PrologueArg + ">\n";
  } else if (OptionPrologue != "none") {
    // Win64: the caller only reserves the home slots of the register
    // parameters; store them so the [rbp+16+8*i] references are valid.
    if (Is64 && P.HasFrame) {
      static const char *const HomeRegs[] = {"rcx", "rdx", "r8", "r9"};
      for (size_t I = 0; I < std::min<size_t>(4, P.Params.size()); ++I) {
        const ProcParam &Param = P.Params[I];
        if (Param.Vararg) {
          // Variable arguments arrive in the integer registers (reals are
          // duplicated there); home them all so they are contiguous with
          // the stack arguments.
          for (size_t J = I; J < 4; ++J)
            Text += "mov qword ptr [rsp+" + std::to_string(8 + 8 * J) + "t], " +
                    HomeRegs[J] + "\n";
          break;
        }
        std::string Slot = "[rsp+" + std::to_string(8 + 8 * I) + "t]";
        if (Param.Type.Real)
          Text += std::string(Param.Type.Size == 4 ? "movss dword ptr "
                                                   : "movsd qword ptr ") +
                  Slot + ", xmm" + std::to_string(I) + "\n";
        else
          Text += "mov qword ptr " + Slot + ", " + HomeRegs[I] + "\n";
      }
      // VECTORCALL: reals in positions 4 and 5 arrive in XMM4/XMM5; their
      // stack slots are reserved but not written by the caller.
      if (P.Lang == LANG_VECTORCALL && !P.Vararg)
        for (size_t I = 4; I < std::min<size_t>(6, P.Params.size()); ++I)
          if (P.Params[I].Type.Real)
            Text += std::string(P.Params[I].Type.Size == 4
                                    ? "movss dword ptr "
                                    : "movsd qword ptr ") +
                    "[rsp+" + std::to_string(8 + 8 * I) + "t], xmm" +
                    std::to_string(I) + "\n";
    }
    if (P.HasFrame) {
      Text += std::string("push ") + FrameReg + "\n";
      if (P.Framed)
        Text += std::string(".pushreg ") + FrameReg + "\n";
      Text += std::string("mov ") + FrameReg + ", " + StackReg + "\n";
      if (P.Framed)
        Text += std::string(".setframe ") + FrameReg + ", 0\n";
    }
    for (const std::string &R : P.Uses) {
      Text += "push " + R + "\n";
      if (P.Framed)
        Text += ".pushreg " + R + "\n";
    }
    if (P.HasFrame && LocalBytes) {
      Text += std::string("sub ") + StackReg + ", " +
              std::to_string(LocalBytes) + "t\n";
      if (P.Framed)
        Text += ".allocstack " + std::to_string(LocalBytes) + "t\n";
    }
    if (P.Framed && (P.HasFrame || !P.Uses.empty()))
      Text += ".endprolog\n";
  }
  // Spill FASTCALL / VECTORCALL register parameters to their locals.
  if (P.HasFrame || (!OptionPrologue.empty() && OptionPrologue != "none")) {
    for (const auto &[Reg, Name] : P.RegParams) {
      const ProcSymbol &S = P.Symbols.find(Name)->second;
      if (StringRef(Reg).starts_with("xmm"))
        Text += std::string(S.Size == 4 ? "movss " : "movsd ") + S.Replacement +
                ", " + Reg + "\n";
      else
        Text += "mov " + S.Replacement + ", " + Reg + "\n";
    }
  }
  if (Text.empty())
    return false;
  SmallString<256> Buf;
  raw_svector_ostream OS(Buf);
  OS << Text;
  instantiateMacroLikeBody(/*M=*/nullptr, Loc, ExitLoc, OS);
  return true;
}

std::string MasmParser::epilogueText(const ProcInfo &P) const {
  const bool Is64 = is64Bit();
  const char *FrameReg = Is64 ? "rbp" : "ebp";
  const char *StackReg = Is64 ? "rsp" : "esp";
  std::string Text;
  if (!OptionEpilogue.empty() && OptionEpilogue != "none") {
    std::string Regs;
    for (const std::string &R : P.Uses)
      Regs += (Regs.empty() ? "" : ",") + R;
    return OptionEpilogue + " " + P.Name + ", 0, " +
           std::to_string(P.ParamBytes) + "t, " + std::to_string(P.LocalBytes) +
           "t" + ", <" + Regs + ">, <" + P.PrologueArg + ">\n";
  }
  unsigned UsesBytes = usesBytes(P);
  if (P.HasFrame && (P.LocalBytes || !P.Uses.empty())) {
    if (UsesBytes)
      Text += std::string("lea ") + StackReg + ", [" + FrameReg + "-" +
              std::to_string(UsesBytes) + "t]\n";
    else
      Text += std::string("mov ") + StackReg + ", " + FrameReg + "\n";
  }
  for (auto It = P.Uses.rbegin(); It != P.Uses.rend(); ++It)
    Text += "pop " + *It + "\n";
  if (P.HasFrame)
    Text += std::string("pop ") + FrameReg + "\n";
  return Text;
}

bool MasmParser::handleProcRet(StringRef IDVal, SMLoc IDLoc) {
  if (ProcStack.empty() || !IDVal.equals_insensitive("ret"))
    return false;
  if (RawRetCount) {
    --RawRetCount;
    return false;
  }
  ProcInfo &P = ProcStack.back();
  if (!P.PrologueDone && !P.Far)
    return false;
  if (OptionEpilogue == "none")
    return false;
  bool Custom = !OptionEpilogue.empty();
  unsigned RetBytes = 0;
  if (!is64Bit() && isCalleeCleanup(P.Lang) && !P.Vararg)
    RetBytes = isRegisterConvention(P.Lang) ? P.StackParamBytes : P.ParamBytes;
  if (!Custom && !P.HasFrame && P.Uses.empty() && RetBytes == 0 && !P.Far)
    return false;
  std::string OperandText = parseExpandedText();
  StringRef Operand = StringRef(OperandText).trim();
  std::string Text = epilogueText(P);
  if (!Custom) {
    Text += P.Far ? "retf" : "ret";
    if (!Operand.empty())
      Text += " " + Operand.str();
    else if (RetBytes)
      Text += " " + std::to_string(RetBytes) + "t";
    Text += "\n";
  }
  // The generated RET must not be rewritten again; RETF is never matched.
  if (Custom || !P.Far)
    ++RawRetCount;
  emitHLLText(IDLoc, Text);
  return true;
}

/// parseDirectiveEndp
///   ::= name ENDP
bool MasmParser::parseDirectiveEndp(StringRef Name, SMLoc NameLoc,
                                    StringRef Directive, SMLoc DirectiveLoc) {
  if (ProcStack.empty())
    return Error(DirectiveLoc, "endp outside of procedure block");
  ProcInfo &P = ProcStack.back();
  if (!StringRef(P.Name).equals_insensitive(Name) &&
      !(DecoratedNames.count(Name.lower()) &&
        StringRef(DecoratedNames[Name.lower()]).equals_insensitive(P.Name)))
    return Error(NameLoc,
                 "endp does not match current procedure '" + P.Name + "'");
  if (parseEOL())
    return addErrorSuffix(" in '" + Twine(Directive) + "' directive");
  // Unresolved forward references inside the procedure refer to symbols
  // outside of it.
  for (const auto &F : P.ForwardLabels) {
    MCSymbol *Sym = P.Labels[F.first()];
    if (Sym->isUndefined() && !Sym->isVariable()) {
      MCSymbol *Global = getContext().parseSymbol(F.first());
      getStreamer().emitAssignment(
          Sym, MCSymbolRefExpr::create(Global, getContext()));
    }
  }
  std::string Text = ".masm_endp " + P.Name + "\n";
  if (P.CVFunc >= 0)
    cvEndProc(P.CVFunc);
  ProcStack.pop_back();
  return emitHLLText(NameLoc, Text);
}

const MasmParser::ProcSymbol *
MasmParser::lookUpProcSymbol(StringRef Name) const {
  if (ProcStack.empty())
    return nullptr;
  const ProcInfo &P = ProcStack.back();
  auto It = P.Symbols.find(Name.lower());
  return It == P.Symbols.end() ? nullptr : &It->second;
}

MCSymbol *MasmParser::lookUpScopedSymbol(StringRef Name) {
  if (ProcStack.empty() || !OptionScoped || Name == "@@")
    return nullptr;
  ProcInfo &P = ProcStack.back();
  auto It = P.Labels.find(Name);
  if (It != P.Labels.end())
    return It->second;
  MCSymbol *Global = getContext().lookupSymbol(Name);
  if (!Global)
    return nullptr;
  auto Owner = ScopedLabelOwner.find(Global);
  if (Owner == ScopedLabelOwner.end() || Owner->second == P.Id)
    return nullptr;
  // A label of another procedure is not visible here.
  MCSymbol *Placeholder =
      getContext().parseSymbol((Name + "@" + Twine(P.Id)).str());
  P.Labels[Name] = Placeholder;
  P.ForwardLabels[Name] = true;
  return Placeholder;
}

MCSymbol *MasmParser::defineScopedLabel(StringRef Name, SMLoc Loc) {
  ProcInfo &P = ProcStack.back();
  auto It = P.Labels.find(Name);
  if (It != P.Labels.end()) {
    P.ForwardLabels.erase(Name);
    ScopedLabelOwner[It->second] = P.Id;
    return It->second;
  }
  MCSymbol *Sym = getContext().lookupSymbol(Name);
  if (Sym && (!Sym->isUndefined() || Sym->isVariable())) {
    auto Owner = ScopedLabelOwner.find(Sym);
    if (Owner != ScopedLabelOwner.end() && Owner->second != P.Id)
      Sym = getContext().parseSymbol((Name + "@" + Twine(P.Id)).str());
  } else {
    Sym = getContext().parseSymbol(Name);
  }
  P.Labels[Name] = Sym;
  ScopedLabelOwner[Sym] = P.Id;
  return Sym;
}

bool MasmParser::maybeEmitPrologue(SMLoc Loc) {
  if (ProcStack.empty() || TheCondState.Ignore)
    return false;
  ProcInfo &P = ProcStack.back();
  if (P.PrologueDone)
    return false;
  if (getTok().is(AsmToken::Identifier)) {
    StringRef Id = getTok().getIdentifier();
    if (Id.equals_insensitive("local") || Id.equals_insensitive(".masm_proc") ||
        Id.equals_insensitive(".masm_endp") || Id.equals_insensitive("endm") ||
        Id.equals_insensitive("option") || Id.equals_insensitive("assume"))
      return false;
    // Directives that emit nothing must not fix the frame layout; a LOCAL
    // may still follow (for example inside an IF block).
    static const char *const NonEmitting[] = {
        "if",      "ife",     "ifdef",    "ifndef",  "ifb",     "ifnb",
        "ifidn",   "ifidni",  "ifdif",    "ifdifi",  "if1",     "if2",
        "elseif",  "elseife", "elseifdef", "elseifndef", "elseifb",
        "elseifnb", "elseifidn", "elseifidni", "elseifdif", "elseifdifi",
        "else",    "endif",   "include",  "echo",    "%out",    "comment",
        "pushcontext", "popcontext", "purge"};
    for (const char *D : NonEmitting)
      if (Id.equals_insensitive(D))
        return false;
    // A nested procedure or the end of this one, or a definition that
    // reserves no storage.
    AsmToken Next = peekTok();
    if (Next.is(AsmToken::Identifier)) {
      StringRef N = Next.getString();
      if (N.equals_insensitive("endp") || N.equals_insensitive("proc") ||
          N.equals_insensitive("equ") || N.equals_insensitive("textequ") ||
          N.equals_insensitive("macro") || N.equals_insensitive("struct") ||
          N.equals_insensitive("struc") || N.equals_insensitive("union") ||
          N.equals_insensitive("typedef") || N.equals_insensitive("record") ||
          N.equals_insensitive("proto") || N.equals_insensitive("catstr") ||
          N.equals_insensitive("substr") || N.equals_insensitive("instr") ||
          N.equals_insensitive("sizestr"))
        return false;
    } else if (Next.is(AsmToken::Equal)) {
      return false;
    }
  }
  return emitPrologue(P, Loc, getTok().getLoc());
}

bool MasmParser::rewriteProcSymbols(StringRef Line, std::string &Out) const {
  auto IsIdStart = [](char C) {
    return isAlpha(C) || C == '_' || C == '@' || C == '$' || C == '?';
  };
  auto IsIdChar = [&](char C) { return IsIdStart(C) || isDigit(C); };
  bool Changed = false;
  size_t I = 0, N = Line.size();
  // Output position and spelling of the previous identifier.
  size_t PrevOutPos = std::string::npos;
  std::string PrevId;
  bool First = true;
  while (I < N) {
    char C = Line[I];
    if (C == ';') {
      Out.append(Line.substr(I));
      break;
    }
    if (C == '\'' || C == '"') {
      size_t End = Line.find(C, I + 1);
      End = End == StringRef::npos ? N : End + 1;
      Out.append(Line.substr(I, End - I));
      I = End;
      PrevId.clear();
      continue;
    }
    if (isDigit(C)) {
      while (I < N && IsIdChar(Line[I]))
        Out.push_back(Line[I++]);
      PrevId.clear();
      continue;
    }
    if (!IsIdStart(C)) {
      if (!isSpace(C))
        PrevId.clear();
      Out.push_back(C);
      ++I;
      continue;
    }
    size_t Start = I;
    while (I < N && IsIdChar(Line[I]))
      ++I;
    StringRef Id = Line.slice(Start, I);
    // Skip member names after '.', and the name being defined by a
    // statement such as "x equ ...".
    size_t Before = Start;
    while (Before > 0 && isSpace(Line[Before - 1]))
      --Before;
    bool AfterDot = Before > 0 && Line[Before - 1] == '.';
    bool Defining = false;
    if (First) {
      StringRef Rest = Line.substr(I).ltrim();
      StringRef NextWord = Rest.take_while(IsIdChar);
      Defining =
          Rest.starts_with(":") ||
          (!NextWord.empty() && DirectiveKindMap.count(NextWord.lower()) &&
           !masmRegisterSize(Id));
    }
    First = false;
    const ProcSymbol *S = nullptr;
    if (!AfterDot && !Defining)
      S = lookUpProcSymbol(Id);
    if (!S) {
      PrevOutPos = Out.size();
      PrevId = Id.lower();
      Out.append(Id);
      continue;
    }
    Changed = true;
    if (PrevOutPos != std::string::npos &&
        (PrevId == "sizeof" || PrevId == "size" || PrevId == "lengthof" ||
         PrevId == "length" || PrevId == "type")) {
      unsigned V = PrevId == "type" ? S->ElementSize
                   : (PrevId == "lengthof" || PrevId == "length") ? S->Length
                                                                  : S->Size;
      Out.resize(PrevOutPos);
      Out.append(std::to_string(V) + "t");
    } else {
      Out.append(S->Replacement);
    }
    PrevId.clear();
    PrevOutPos = std::string::npos;
  }
  return Changed;
}

bool MasmParser::maybeRewriteProcSymbols() {
  if (ProcStack.empty() || TheCondState.Ignore)
    return false;
  ProcInfo &P = ProcStack.back();
  if (!P.PrologueDone || P.Symbols.empty())
    return false;
  // Only rewrite whole lines from a file or a macro body, once.
  if (EndStatementAtEOFStack.empty() || !EndStatementAtEOFStack.back() ||
      RewrittenBuffers.count(CurBuffer))
    return false;
  if (getTok().is(AsmToken::EndOfStatement) || getTok().is(AsmToken::Eof))
    return false;
  if (getTok().is(AsmToken::Identifier)) {
    StringRef Id = getTok().getIdentifier();
    if (Id.equals_insensitive("local") || Id.equals_insensitive("endm") ||
        Id.equals_insensitive(".masm_endp") || isMacroLikeDirective())
      return false;
  }
  StringRef Buf = SrcMgr.getMemoryBuffer(CurBuffer)->getBuffer();
  const char *Start = getTok().getLoc().getPointer();
  if (Start < Buf.begin() || Start > Buf.end())
    return false;
  const char *End = Start;
  while (End < Buf.end() && *End != '\n' && *End != '\r')
    ++End;
  StringRef Line(Start, End - Start);
  if (Line.rtrim().ends_with("\\"))
    return false;
  std::string Out;
  if (!rewriteProcSymbols(Line, Out))
    return false;
  SmallString<256> Text;
  raw_svector_ostream OS(Text);
  OS << Out << "\n";
  instantiateMacroLikeBody(/*M=*/nullptr, getTok().getLoc(),
                           SMLoc::getFromPointer(End), OS);
  RewrittenBuffers.insert(CurBuffer);
  return true;
}

/// parseDirectiveInvoke
///   ::= INVOKE target [, arg]*     (arg ::= expr | ADDR expr)
bool MasmParser::parseDirectiveInvoke(SMLoc Loc) {
  std::string RestText = parseExpandedText();
  StringRef Rest = RestText;
  // Split at top-level commas.
  SmallVector<std::string, 8> Args;
  {
    int Depth = 0;
    char Quote = 0;
    std::string Cur;
    for (char C : Rest) {
      if (Quote) {
        Cur.push_back(C);
        if (C == Quote)
          Quote = 0;
        continue;
      }
      if (C == ';')
        break;
      if (C == '\'' || C == '"')
        Quote = C;
      else if (C == '(' || C == '[' || C == '<')
        ++Depth;
      else if (C == ')' || C == ']' || C == '>')
        --Depth;
      if (C == ',' && Depth == 0) {
        Args.push_back(StringRef(Cur).trim().str());
        Cur.clear();
        continue;
      }
      Cur.push_back(C);
    }
    if (!StringRef(Cur).trim().empty() || !Args.empty())
      Args.push_back(StringRef(Cur).trim().str());
  }
  if (Args.empty() || Args[0].empty())
    return Error(Loc, "expected procedure in 'invoke' directive");
  std::string Target = Args[0];
  Args.erase(Args.begin());

  const ProtoInfo *Proto = nullptr;
  {
    StringRef T = StringRef(Target).trim();
    auto It = Protos.find(T.lower());
    if (It != Protos.end())
      Proto = &It->second;
    if (!Proto) {
      // "(PFN ptr [reg])" or "PFN ptr [reg]" through a PROTO typedef.
      StringRef Inner = T;
      if (Inner.starts_with("(") && Inner.ends_with(")"))
        Inner = Inner.drop_front().drop_back().trim();
      StringRef TypeName = Inner.take_while([](char C) {
        return isAlnum(C) || C == '_' || C == '@' || C == '$' || C == '?';
      });
      auto TD = Typedefs.find(TypeName.lower());
      if (TD != Typedefs.end() && !TD->second.Proto.empty()) {
        auto PIt = Protos.find(TD->second.Proto);
        if (PIt != Protos.end())
          Proto = &PIt->second;
        // Rewrite the call target: the typedef name is unknown to the
        // instruction parser, so use the pointer size (or a bare register).
        StringRef Operand = Inner.drop_front(TypeName.size()).trim();
        if (Operand.size() >= 3 &&
            Operand.take_front(3).equals_insensitive("ptr") &&
            (Operand.size() == 3 || !isAlnum(Operand[3])))
          Operand = Operand.drop_front(3).trim();
        bool IsRegister = masmRegisterSize(Operand).has_value();
        Target = IsRegister ? Operand.str()
                            : std::string(is64Bit() ? "qword" : "dword") +
                                  " ptr " + Operand.str();
      }
    }
  }
  if (!Proto)
    return Error(Loc, "'invoke' requires a prototype for '" + Target + "'");
  if (Args.size() < Proto->Params.size())
    return Error(Loc, "too few arguments to 'invoke' of '" + Proto->Name + "'");
  if (Args.size() > Proto->Params.size() && !Proto->Vararg)
    return Error(Loc,
                 "too many arguments to 'invoke' of '" + Proto->Name + "'");

  MasmLanguage Lang = Proto->Lang;
  const bool Is64 = is64Bit();
  struct ArgInfo {
    std::string Text;
    bool Addr = false;
    bool IsReg = false;
    unsigned RegSize = 0;
    bool IsMem = false;
    unsigned MemSize = 0;
    bool MemSigned = false;
    std::string Mem; // memory operand without the "type ptr" prefix
  };
  auto Classify = [&](StringRef A) {
    ArgInfo Info;
    A = A.trim();
    if (A.size() > 5 && A.substr(0, 5).equals_insensitive("addr ")) {
      Info.Addr = true;
      A = A.drop_front(5).trim();
    } else if (A.starts_with("&")) {
      Info.Addr = true;
      A = A.drop_front().trim();
    }
    Info.Text = A.str();
    if (std::optional<unsigned> RS = masmRegisterSize(A)) {
      Info.IsReg = true;
      Info.RegSize = *RS;
      return Info;
    }
    // "type ptr mem"
    StringRef Lower = A;
    size_t PtrPos = StringRef(A.lower()).find(" ptr ");
    if (PtrPos != StringRef::npos) {
      StringRef TypeName = A.substr(0, PtrPos).trim();
      if (TypeName.starts_with("("))
        TypeName = TypeName.drop_front();
      MasmType T;
      if (resolveType(TypeName, T)) {
        Info.IsMem = true;
        Info.MemSize = T.Size;
        Info.MemSigned = T.Signed;
        Info.Mem = A.substr(PtrPos + 5).trim().str();
        if (StringRef(Info.Mem).ends_with(")") && A.starts_with("("))
          Info.Mem.pop_back();
        return Info;
      }
    }
    (void)Lower;
    // "var[index]" keeps the element type of var; a bare "[...]" has none.
    StringRef Base = A.take_until([](char C) { return C == '['; }).trim();
    auto KT = KnownType.find(Base.lower());
    if (A.contains('[') && KT == KnownType.end()) {
      Info.IsMem = true;
      Info.Mem = A.str();
      return Info;
    }
    if (KT != KnownType.end()) {
      Info.IsMem = true;
      // A scalar use of an array name refers to its first element.
      Info.MemSize =
          KT->second.ElementSize ? KT->second.ElementSize : KT->second.Size;
      MasmType T;
      Info.MemSigned = resolveType(KT->second.Name, T) && T.Signed;
      Info.Mem = A.str();
    }
    return Info;
  };
  auto AddOffset = [](StringRef Mem, unsigned Off) -> std::string {
    if (!Off)
      return Mem.str();
    if (Mem.ends_with("]"))
      return (Mem.drop_back() + "+" + Twine(Off) + "t]").str();
    return (Mem + "+" + Twine(Off) + "t").str();
  };
  auto RegFamily = [](StringRef R) -> std::string {
    std::string L = R.lower();
    StringRef S(L);
    if (S.starts_with("r") && S.size() > 1 && isDigit(S[1]))
      return S.drop_front().take_while([](char C) { return isDigit(C); }).str();
    if (S.starts_with("xmm") || S.starts_with("ymm") || S.starts_with("zmm"))
      return "x" + S.drop_front(3).str();
    if (S.size() == 3 && (S[0] == 'e' || S[0] == 'r'))
      S = S.drop_front();
    if (S == "al" || S == "ah" || S == "ax")
      return "a";
    if (S == "bl" || S == "bh" || S == "bx")
      return "b";
    if (S == "cl" || S == "ch" || S == "cx")
      return "c";
    if (S == "dl" || S == "dh" || S == "dx")
      return "d";
    if (S == "sil" || S == "si")
      return "si";
    if (S == "dil" || S == "di")
      return "di";
    return S.str();
  };

  // Whether Operand mentions a register of family Fam.
  auto Mentions = [&](StringRef Operand, StringRef Fam) {
    for (size_t I = 0; I < Operand.size();) {
      if (!isAlnum(Operand[I]) && Operand[I] != '_') {
        ++I;
        continue;
      }
      size_t J = I;
      while (J < Operand.size() && (isAlnum(Operand[J]) || Operand[J] == '_'))
        ++J;
      StringRef Id = Operand.slice(I, J);
      if (masmRegisterSize(Id) && RegFamily(Id) == Fam)
        return true;
      I = J;
    }
    return false;
  };
  // Memory operands addressed through the stack pointer see it moved by
  // Delta bytes once the arguments are being set up.
  auto Rebase = [&](StringRef Operand, unsigned Delta) -> std::string {
    if (!Delta || !Mentions(Operand, "sp") || !Operand.contains('['))
      return Operand.str();
    size_t Close = Operand.rfind(']');
    return (Operand.substr(0, Close) + "+" + Twine(Delta) + "t" +
            Operand.substr(Close))
        .str();
  };
  auto RebaseArg = [&](ArgInfo &A, unsigned Delta) {
    A.Text = Rebase(A.Text, Delta);
    A.Mem = Rebase(A.Mem, Delta);
  };
  auto BareSP = [&](const ArgInfo &A) {
    return A.IsReg && RegFamily(A.Text) == "sp";
  };

  auto SizeName = [](unsigned S) -> std::string {
    return S == 1 ? "byte" : S == 2 ? "word" : S == 4 ? "dword" : "qword";
  };
  std::string Text;
  if (!Is64) {
    bool Reverse =
        !(Lang == LANG_PASCAL || Lang == LANG_FORTRAN || Lang == LANG_BASIC);
    unsigned Pushed = 0;
    std::vector<size_t> Order(Args.size());
    for (size_t I = 0; I < Order.size(); ++I)
      Order[I] = Reverse ? Order.size() - 1 - I : I;
    bool EaxUsed = false;
    // FASTCALL / VECTORCALL: the first two integer arguments of at most a
    // dword go in ECX and EDX; VECTORCALL also passes the first six
    // floating-point arguments in XMM0-XMM5. Variadic calls use the stack.
    std::vector<int> RegOf(Args.size(), -1);
    if (isRegisterConvention(Lang) && !Proto->Vararg) {
      unsigned IntRegs = 0, VecRegs = 0;
      for (size_t I = 0; I < Args.size(); ++I) {
        const MasmType &T = Proto->Params[I].Type;
        if (T.Real) {
          if (Lang == LANG_VECTORCALL && VecRegs < 6)
            RegOf[I] = 2 + VecRegs++;
        } else if (!T.IsStruct && T.Size <= 4 && IntRegs < 2) {
          RegOf[I] = IntRegs++;
        }
      }
    }
    for (size_t I : Order) {
      if (RegOf[I] >= 0)
        continue;
      ArgInfo A = Classify(Args[I]);
      if (EaxUsed && Mentions(A.Text, "a"))
        return Error(Loc, "'" + A.Text +
                              "' uses EAX, which 'invoke' overwrites while "
                              "pushing a later argument");
      if (Pushed && BareSP(A))
        return Error(Loc, "'invoke' cannot pass the stack pointer once "
                          "arguments have been pushed");
      RebaseArg(A, Pushed);
      const ProcParam *Param =
          I < Proto->Params.size() ? &Proto->Params[I] : nullptr;
      unsigned Size = Param                  ? Param->Type.Size
                      : A.IsReg              ? std::max(4u, A.RegSize)
                      : A.IsMem && A.MemSize ? std::max(4u, A.MemSize)
                                             : 4;
      bool Signed = A.MemSigned || (Param && Param->Type.Signed);
      if (A.Addr) {
        if (A.Text.find('[') != std::string::npos) {
          Text += "lea eax, " + A.Text + "\npush eax\n";
          EaxUsed = true;
        } else {
          Text += "push offset " + A.Text + "\n";
        }
        Pushed += 4;
        continue;
      }
      if (Size <= 4) {
        if (A.IsReg && A.RegSize < 4) {
          Text += std::string(Signed ? "movsx" : "movzx") + " eax, " + A.Text +
                  "\npush eax\n";
          EaxUsed = true;
        } else if (A.IsMem && A.MemSize && A.MemSize < 4) {
          Text += std::string(Signed ? "movsx" : "movzx") + " eax, " + A.Text +
                  "\npush eax\n";
          EaxUsed = true;
        } else if (A.IsMem) {
          Text += "push dword ptr " + A.Mem + "\n";
        } else {
          Text += "push " + A.Text + "\n";
        }
        Pushed += 4;
        continue;
      }
      // Arguments wider than a dword are pushed high part first.
      size_t Pair = A.Text.find("::");
      if (Pair != std::string::npos) {
        Text += "push " + A.Text.substr(0, Pair) + "\npush " +
                A.Text.substr(Pair + 2) + "\n";
        Pushed += 8;
        continue;
      }
      // A dword or narrower source widened to a qword: extend it in EAX,
      // push it twice and then fix the high half in place.
      if (Size == 8 && ((A.IsReg && A.RegSize <= 4) ||
                        (A.IsMem && A.MemSize && A.MemSize <= 4))) {
        unsigned SrcSize = A.IsReg ? A.RegSize : A.MemSize;
        if (SrcSize < 4)
          Text += std::string(Signed ? "movsx" : "movzx") + " eax, " +
                  (A.IsReg ? A.Text : SizeName(SrcSize) + " ptr " + A.Mem) +
                  "\n";
        else if (A.IsMem)
          Text += "mov eax, dword ptr " + A.Mem + "\n";
        else if (!StringRef(A.Text).equals_insensitive("eax"))
          Text += "mov eax, " + A.Text + "\n";
        Text += "push eax\npush eax\n";
        Text += Signed ? "sar dword ptr [esp+4], 31t\n"
                       : "mov dword ptr [esp+4], 0\n";
        EaxUsed = true;
        Pushed += 8;
        continue;
      }
      if (A.IsMem) {
        // Each push moves ESP; keep ESP-relative operands pointing at the
        // original location.
        ArgInfo Orig = Classify(Args[I]);
        for (int Off = int(alignTo(Size, 4)) - 4; Off >= 0; Off -= 4) {
          Text += "push dword ptr " + AddOffset(Rebase(Orig.Mem, Pushed), Off) +
                  "\n";
          Pushed += 4;
        }
        continue;
      }
      if (A.IsReg)
        return Error(Loc, "register '" + A.Text +
                              "' is too small for an argument of " +
                              Twine(Size) + " bytes");
      Text += "push high32 (" + A.Text + ")\npush low32 (" + A.Text + ")\n";
      Pushed += 8;
    }
    // Register arguments are loaded after the pushes, which may use EAX.
    static const char *const IntReg32[] = {"ecx", "edx"};
    static const char *const IntReg16[] = {"cx", "dx"};
    static const char *const IntReg8[] = {"cl", "dl"};
    std::vector<std::string> Loaded;
    for (size_t I = 0; I < Args.size(); ++I) {
      if (RegOf[I] < 0)
        continue;
      ArgInfo A = Classify(Args[I]);
      if (EaxUsed && Mentions(A.Text, "a"))
        return Error(Loc, "'" + A.Text +
                              "' uses EAX, which 'invoke' overwrites while "
                              "pushing the stack arguments");
      for (const std::string &F : Loaded)
        if (Mentions(A.Text, F))
          return Error(Loc, "'" + A.Text +
                                "' uses a register that 'invoke' has already "
                                "overwritten while setting up arguments");
      if (BareSP(A) && Pushed)
        return Error(Loc, "'invoke' cannot pass the stack pointer once "
                          "arguments have been pushed");
      RebaseArg(A, Pushed);
      const MasmType &T = Proto->Params[I].Type;
      if (RegOf[I] >= 2) {
        std::string X = "xmm" + std::to_string(RegOf[I] - 2);
        if (A.IsReg && StringRef(A.Text).starts_with_insensitive("xmm")) {
          if (!StringRef(A.Text).equals_insensitive(X))
            Text += "movaps " + X + ", " + A.Text + "\n";
        } else if (A.IsMem) {
          Text += std::string(T.Size == 4 ? "movss " : "movsd ") + X + ", " +
                  SizeName(T.Size) + " ptr " + A.Mem + "\n";
        } else {
          return Error(Loc, "floating-point 'invoke' arguments must be in a "
                            "register or memory");
        }
        Loaded.push_back(RegFamily(X));
        continue;
      }
      unsigned R = RegOf[I];
      std::string Reg = IntReg32[R];
      bool Signed = A.MemSigned || T.Signed;
      if (A.Addr) {
        if (A.Text.find('[') != std::string::npos)
          Text += "lea " + Reg + ", " + A.Text + "\n";
        else
          Text += "mov " + Reg + ", offset " + A.Text + "\n";
      } else if (A.IsReg) {
        unsigned RS = A.RegSize;
        std::string Dst = RS >= 4 ? Reg : RS == 2 ? IntReg16[R] : IntReg8[R];
        if (RS < 4 && T.Size > RS)
          Text += std::string(Signed ? "movsx " : "movzx ") + Reg + ", " +
                  A.Text + "\n";
        else if (!StringRef(Dst).equals_insensitive(A.Text))
          Text += "mov " + Dst + ", " + A.Text + "\n";
      } else if (A.IsMem) {
        unsigned S = A.MemSize ? A.MemSize : std::max(1u, T.Size);
        if (S >= 4)
          Text += "mov " + Reg + ", dword ptr " + A.Mem + "\n";
        else
          Text += std::string(Signed ? "movsx " : "movzx ") + Reg + ", " +
                  SizeName(S) + " ptr " + A.Mem + "\n";
      } else {
        Text += "mov " + Reg + ", " + A.Text + "\n";
      }
      Loaded.push_back(RegFamily(Reg));
    }
    if (EaxUsed && Mentions(Target, "a"))
      return Error(Loc, "'invoke' target '" + Target +
                            "' uses EAX, which is overwritten by the "
                            "arguments");
    for (const std::string &F : Loaded)
      if (Mentions(Target, F))
        return Error(Loc, "'invoke' target '" + Target +
                              "' uses a register that is overwritten by the "
                              "arguments");
    // A FAR procedure returns with RETF: push CS for a near call.
    if (Proto->Far) {
      Text += "push cs\n";
      Pushed += 4;
    }
    Text += "call " + Rebase(Target, Pushed) + "\n";
    if (Proto->Far)
      Pushed -= 4;
    if (Pushed && (!isCalleeCleanup(Lang) || Proto->Vararg))
      Text += "add esp, " + std::to_string(Pushed) + "t\n";
    return emitHLLText(Loc, Text);
  }

  // x64: Microsoft calling convention with 32 bytes of home space.
  static const char *const R64[] = {"rcx", "rdx", "r8", "r9"};
  static const char *const R32[] = {"ecx", "edx", "r8d", "r9d"};
  static const char *const R16[] = {"cx", "dx", "r8w", "r9w"};
  static const char *const R8[] = {"cl", "dl", "r8b", "r9b"};
  size_t NumArgs = Args.size();
  // Keep RSP 16-byte aligned at the CALL. Inside a procedure, RSP is
  // 8 mod 16 at entry; a generated frame realigns it, otherwise each pushed
  // USES register moves it by 8.
  unsigned Pad = 0;
  if (!ProcStack.empty()) {
    const ProcInfo &P = ProcStack.back();
    // The unwind data of a FRAME procedure describes only its prologue; a
    // body-time RSP adjustment is unwindable only relative to RBP.
    if (P.Framed && !P.HasFrame && OptionPrologue.empty())
      return Error(Loc, "'invoke' in a FRAME procedure requires a frame "
                        "pointer; give the procedure a parameter or a LOCAL");
    if (!P.HasFrame)
      Pad = (8 + (OptionPrologue == "none" ? 0 : usesBytes(P))) % 16;
  }
  unsigned Stack = alignTo(std::max<size_t>(4, NumArgs) * 8, 16) + Pad;
  Text += "sub rsp, " + std::to_string(Stack) + "t\n";
  // Stack arguments first; they may use RAX as scratch.
  bool RaxUsed = false;
  for (size_t I = 0; I < NumArgs; ++I) {
    ArgInfo A = Classify(Args[I]);
    if (BareSP(A))
      return Error(Loc, "'invoke' cannot pass the stack pointer");
    // Win64 passes aggregates other than 1, 2, 4 or 8 bytes by reference
    // to a caller-owned copy, which INVOKE cannot allocate.
    if (I < Proto->Params.size() && !A.Addr) {
      const MasmType &T = Proto->Params[I].Type;
      if (T.IsStruct && T.Size != 1 && T.Size != 2 && T.Size != 4 &&
          T.Size != 8)
        return Error(Loc, "a " + Twine(T.Size) +
                              "-byte structure argument is passed by "
                              "reference on x64; pass ADDR of a copy and "
                              "declare the parameter as a pointer");
    }
  }
  // x64 VECTORCALL passes floating-point arguments in the first six
  // positions in XMM0-XMM5.
  auto InVectorReg = [&](size_t I) {
    return Lang == LANG_VECTORCALL && I < 6 && !Proto->Vararg &&
           I < Proto->Params.size() && Proto->Params[I].Type.Real;
  };
  for (size_t I = 4; I < NumArgs; ++I) {
    if (InVectorReg(I))
      continue;
    ArgInfo A = Classify(Args[I]);
    if (RaxUsed && Mentions(A.Text, "a"))
      return Error(Loc, "'" + A.Text +
                            "' uses RAX, which 'invoke' overwrites while "
                            "storing another stack argument");
    RebaseArg(A, Stack);
    const ProcParam *Param =
        I < Proto->Params.size() ? &Proto->Params[I] : nullptr;
    std::string Dest = "[rsp+" + std::to_string(I * 8) + "t]";
    bool Signed = A.MemSigned || (Param && Param->Type.Signed);
    bool Real = Param && Param->Type.Real;
    bool IsXmm = A.IsReg && StringRef(A.Text).starts_with_insensitive("xmm");
    if (!IsXmm && !(A.IsReg && A.RegSize >= 8))
      RaxUsed = true;
    // Integer arguments fill the whole 8-byte slot, extended according to
    // their signedness; reals are stored at their own size.
    auto ExtendToRax = [&](StringRef Src, unsigned S) {
      if (S >= 8)
        Text += "mov rax, " + Src.str() + "\n";
      else if (S == 4)
        Text += Signed ? "movsxd rax, " + Src.str() + "\n"
                       : "mov eax, " + Src.str() + "\n";
      else
        Text += std::string(Signed ? "movsx rax, " : "movzx eax, ") +
                Src.str() + "\n";
      Text += "mov qword ptr " + Dest + ", rax\n";
    };
    if (A.Addr) {
      Text += "lea rax, " + A.Text + "\nmov qword ptr " + Dest + ", rax\n";
    } else if (IsXmm) {
      Text += std::string(Real && Param->Type.Size == 4 ? "movss dword ptr "
                                                        : "movsd qword ptr ") +
              Dest + ", " + A.Text + "\n";
    } else if (A.IsReg) {
      if (A.RegSize >= 8)
        Text += "mov qword ptr " + Dest + ", " + A.Text + "\n";
      else
        ExtendToRax(A.Text, A.RegSize);
    } else if (A.IsMem) {
      unsigned S = A.MemSize ? A.MemSize : (Param ? Param->Type.Size : 8);
      if (Real && S == 4)
        Text += "mov eax, dword ptr " + A.Mem + "\nmov dword ptr " + Dest +
                ", eax\n";
      else
        ExtendToRax(SizeName(std::min(S, 8u)) + " ptr " + A.Mem,
                    std::min(S, 8u));
    } else {
      Text += "mov rax, " + A.Text + "\nmov qword ptr " + Dest + ", rax\n";
    }
  }
  SmallVector<std::string, 4> Assigned;
  if (RaxUsed)
    Assigned.push_back("a");
  auto CheckClobber = [&](StringRef Operand) -> bool {
    for (const std::string &Fam : Assigned)
      if (Mentions(Operand, Fam))
        return Error(Loc, "'" + Operand +
                              "' uses a register that 'invoke' has already "
                              "overwritten while setting up arguments");
    return false;
  };
  for (size_t I = 0; I < std::min<size_t>(4, NumArgs); ++I) {
    ArgInfo A = Classify(Args[I]);
    if (CheckClobber(A.Text))
      return true;
    RebaseArg(A, Stack);
    const ProcParam *Param =
        I < Proto->Params.size() ? &Proto->Params[I] : nullptr;
    unsigned PSize = Param                  ? Param->Type.Size
                     : A.IsReg              ? A.RegSize
                     : A.IsMem && A.MemSize ? A.MemSize
                                            : 8;
    bool Signed = A.MemSigned || (Param && Param->Type.Signed);
    bool XmmVararg =
        !Param && A.IsReg && StringRef(A.Text).starts_with_insensitive("xmm");
    if ((Param && Param->Type.Real) || XmmVararg) {
      std::string X = "xmm" + std::to_string(I);
      unsigned RealSize = Param ? Param->Type.Size : 8;
      std::string Mov = RealSize == 4 ? "movss" : "movsd";
      if (A.IsReg) {
        if (!StringRef(A.Text).equals_insensitive(X))
          Text += "movaps " + X + ", " + A.Text + "\n";
      } else if (A.IsMem) {
        Text +=
            Mov + " " + X + ", " + SizeName(RealSize) + " ptr " + A.Mem + "\n";
      } else {
        return Error(Loc, "floating-point 'invoke' arguments must be in a "
                          "register or memory");
      }
      Assigned.push_back("x" + std::to_string(I));
      // Variadic callees read register arguments from the integer
      // registers as well.
      if (Proto->Vararg) {
        Text += std::string("movq ") + R64[I] + ", " + X + "\n";
        Assigned.push_back(RegFamily(R64[I]));
      }
      continue;
    }
    std::string Reg64 = R64[I];
    if (A.Addr) {
      Text += "lea " + Reg64 + ", " + A.Text + "\n";
    } else if (A.IsReg) {
      unsigned RS = A.RegSize;
      std::string Dst = RS >= 8   ? R64[I]
                        : RS == 4 ? R32[I]
                        : RS == 2 ? R16[I]
                                  : R8[I];
      if (RS < 4 && PSize > RS)
        Text += std::string(Signed ? "movsx " : "movzx ") +
                (PSize >= 8 && Signed ? Reg64 : R32[I]) + ", " + A.Text + "\n";
      else if (RS == 4 && PSize >= 8 && Signed)
        Text += "movsxd " + Reg64 + ", " + A.Text + "\n";
      else if (!StringRef(Dst).equals_insensitive(A.Text) ||
               (RS == 4 && PSize >= 8))
        // A 32-bit self-move still zero-extends into the full register.
        Text += "mov " + Dst + ", " + A.Text + "\n";
    } else if (A.IsMem) {
      unsigned S = A.MemSize ? A.MemSize : PSize;
      if (S >= 8)
        Text += "mov " + Reg64 + ", qword ptr " + A.Mem + "\n";
      else if (S == 4 && PSize >= 8 && Signed)
        Text += "movsxd " + Reg64 + ", dword ptr " + A.Mem + "\n";
      else if (S == 4)
        Text += std::string("mov ") + R32[I] + ", dword ptr " + A.Mem + "\n";
      else
        Text += std::string(Signed ? "movsx " : "movzx ") +
                (PSize >= 8 && Signed ? Reg64 : R32[I]) + ", " + SizeName(S) +
                " ptr " + A.Mem + "\n";
    } else {
      Text += "mov " + std::string(PSize >= 8 ? R64[I] : R32[I]) + ", " +
              A.Text + "\n";
    }
    Assigned.push_back(RegFamily(Reg64));
  }
  for (size_t I = 4; I < std::min<size_t>(6, NumArgs); ++I) {
    if (!InVectorReg(I))
      continue;
    ArgInfo A = Classify(Args[I]);
    if (CheckClobber(A.Text))
      return true;
    RebaseArg(A, Stack);
    std::string X = "xmm" + std::to_string(I);
    unsigned RealSize = Proto->Params[I].Type.Size;
    if (A.IsReg && StringRef(A.Text).starts_with_insensitive("xmm")) {
      if (!StringRef(A.Text).equals_insensitive(X))
        Text += "movaps " + X + ", " + A.Text + "\n";
    } else if (A.IsMem) {
      Text += std::string(RealSize == 4 ? "movss " : "movsd ") + X + ", " +
              SizeName(RealSize) + " ptr " + A.Mem + "\n";
    } else {
      return Error(Loc, "floating-point 'invoke' arguments must be in a "
                        "register or memory");
    }
    Assigned.push_back("x" + std::to_string(I));
  }
  if (CheckClobber(Target))
    return true;
  Text += "call " + Rebase(Target, Stack) + "\nadd rsp, " +
          std::to_string(Stack) + "t\n";
  return emitHLLText(Loc, Text);
}

//===----------------------------------------------------------------------===//
// CodeView line numbers and symbols (/Zd, /Zi).
//===----------------------------------------------------------------------===//

void MasmParser::cvCloseImplicit() {
  if (CVImplicit < 0)
    return;
  CVFunctions[CVImplicit].End = CVLastEnd;
  CVImplicit = -1;
}

void MasmParser::cvEndProc(int Func) {
  MCSymbol *End = getContext().createTempSymbol();
  getStreamer().emitLabel(End);
  CVFunctions[Func].End = End;
}

void MasmParser::cvBeforeInstruction(SMLoc Loc) {
  MCSection *Sec = getStreamer().getCurrentSectionOnly();
  if (!Sec || !Sec->isText())
    return;
  MCContext &Ctx = getContext();

  // Find the source line: generated text reports the line it came from.
  unsigned Buf = SrcMgr.FindBufferContainingLoc(Loc);
  auto IsFile = [&](unsigned B) {
    return B &&
           !SrcMgr.getMemoryBuffer(B)->getBufferIdentifier().starts_with("<");
  };
  if (!IsFile(Buf)) {
    for (const MacroInstantiation *MI : llvm::reverse(ActiveMacros)) {
      unsigned B = SrcMgr.FindBufferContainingLoc(MI->InstantiationLoc);
      if (IsFile(B)) {
        Loc = MI->InstantiationLoc;
        Buf = B;
        break;
      }
    }
    if (!IsFile(Buf))
      return;
  }
  unsigned Line = SrcMgr.getLineAndColumn(Loc, Buf).first;

  auto [FIt, NewFile] = CVFileOfBuffer.try_emplace(Buf, 0);
  if (NewFile) {
    FIt->second = CVFileOfBuffer.size();
    const MemoryBuffer *MB = SrcMgr.getMemoryBuffer(Buf);
    SmallString<256> Path(MB->getBufferIdentifier());
    sys::fs::make_absolute(Path);
    std::array<uint8_t, 32> Hash =
        SHA256::hash(arrayRefFromStringRef(MB->getBuffer()));
    uint8_t *Bytes = static_cast<uint8_t *>(Ctx.allocate(Hash.size(), 1));
    std::copy(Hash.begin(), Hash.end(), Bytes);
    getStreamer().emitCVFileDirective(
        FIt->second, Path, ArrayRef<uint8_t>(Bytes, Hash.size()),
        uint8_t(codeview::FileChecksumKind::SHA256));
  }

  // The function this instruction belongs to.
  int Func;
  if (!ProcStack.empty()) {
    cvCloseImplicit();
    ProcInfo &P = ProcStack.back();
    if (P.CVFunc < 0) {
      // The line table starts at the procedure's own symbol, which keeps
      // the tables of different procedures apart.
      MCSymbol *Begin = Ctx.lookupSymbol(P.Name);
      bool OwnLabel =
          !Begin || !Begin->isInSection() || &Begin->getSection() != Sec;
      if (OwnLabel)
        Begin = Ctx.createTempSymbol();
      CVFunction F{unsigned(CVFunctions.size()), Begin, nullptr, Sec, P.Name};
      getStreamer().emitCVFuncIdDirective(F.Id);
      if (OwnLabel)
        getStreamer().emitLabel(F.Begin);
      P.CVFunc = F.Id;
      CVFunctions.push_back(F);
    }
    Func = P.CVFunc;
  } else {
    if (CVImplicit >= 0 && CVFunctions[CVImplicit].Section != Sec)
      cvCloseImplicit();
    if (CVImplicit < 0) {
      CVFunction F{unsigned(CVFunctions.size()), Ctx.createTempSymbol(),
                   nullptr, Sec, ""};
      getStreamer().emitCVFuncIdDirective(F.Id);
      getStreamer().emitLabel(F.Begin);
      CVImplicit = F.Id;
      CVFunctions.push_back(F);
    }
    Func = CVImplicit;
  }
  getStreamer().emitCVLocDirective(
      Func, FIt->second, Line, 0,
      /*PrologueEnd=*/false, /*IsStmt=*/true,
      SrcMgr.getMemoryBuffer(Buf)->getBufferIdentifier(), Loc);
}

void MasmParser::cvAfterInstruction() {
  if (CVImplicit < 0 || !ProcStack.empty())
    return;
  CVLastEnd = getContext().createTempSymbol();
  getStreamer().emitLabel(CVLastEnd);
}

void MasmParser::cvFinish() {
  cvCloseImplicit();
  for (const auto &P : ProcStack)
    if (P.CVFunc >= 0 && !CVFunctions[P.CVFunc].End)
      return; // Unterminated procedure; already diagnosed.
  if (CVFunctions.empty() && CVLevel < 2)
    return;
  MCStreamer &OS = getStreamer();
  MCContext &Ctx = getContext();
  OS.switchSection(Ctx.getObjectFileInfo()->getCOFFDebugSymbolsSection());
  OS.emitValueToAlignment(Align(4));
  OS.emitInt32(COFF::DEBUG_SECTION_MAGIC);

  if (CVLevel >= 2) {
    MCSymbol *SubBegin = Ctx.createTempSymbol(),
             *SubEnd = Ctx.createTempSymbol();
    OS.emitInt32(uint32_t(codeview::DebugSubsectionKind::Symbols));
    OS.emitAbsoluteSymbolDiff(SubEnd, SubBegin, 4);
    OS.emitLabel(SubBegin);
    auto BeginRecord = [&](codeview::SymbolKind Kind) {
      MCSymbol *B = Ctx.createTempSymbol(), *E = Ctx.createTempSymbol();
      OS.emitAbsoluteSymbolDiff(E, B, 2);
      OS.emitLabel(B);
      OS.emitInt16(uint16_t(Kind));
      return E;
    };
    auto EndRecord = [&](MCSymbol *E) {
      OS.emitValueToAlignment(Align(4));
      OS.emitLabel(E);
    };
    auto EmitName = [&](StringRef Name) {
      OS.emitBytes(Name);
      OS.emitInt8(0);
    };

    // S_OBJNAME and S_COMPILE3.
    SmallString<256> ObjName(Ctx.getMainFileName());
    sys::fs::make_absolute(ObjName);
    sys::path::replace_extension(ObjName, "obj");
    MCSymbol *E = BeginRecord(codeview::SymbolKind::S_OBJNAME);
    OS.emitInt32(0);
    EmitName(ObjName);
    EndRecord(E);
    E = BeginRecord(codeview::SymbolKind::S_COMPILE3);
    OS.emitInt32(uint32_t(codeview::SourceLanguage::Masm));
    OS.emitInt16(uint16_t(is64Bit() ? codeview::CPUType::X64
                                    : codeview::CPUType::Pentium3));
    for (int I = 0; I < 8; ++I)
      OS.emitInt16(0); // front end and back end versions
    EmitName("LLVM MASM");
    EndRecord(E);

    // Procedures.
    for (const CVFunction &F : CVFunctions) {
      if (F.ProcName.empty() || !F.End)
        continue;
      MCSymbol *Sym = Ctx.lookupSymbol(F.ProcName);
      if (!Sym)
        continue;
      E = BeginRecord(static_cast<MCSymbolCOFF *>(Sym)->isExternal()
                          ? codeview::SymbolKind::S_GPROC32
                          : codeview::SymbolKind::S_LPROC32);
      OS.emitInt32(0); // parent
      OS.emitInt32(0); // end
      OS.emitInt32(0); // next
      OS.emitAbsoluteSymbolDiff(F.End, Sym, 4);
      OS.emitInt32(0); // debug start
      OS.emitAbsoluteSymbolDiff(F.End, Sym, 4);
      OS.emitInt32(0); // type
      OS.emitCOFFSecRel32(Sym, 0);
      OS.emitCOFFSectionIndex(Sym);
      OS.emitInt8(0); // flags
      EmitName(F.ProcName);
      EndRecord(E);
      E = BeginRecord(codeview::SymbolKind::S_END);
      EndRecord(E);
    }

    // Data defined with a scalar type.
    auto TypeIndexFor = [](StringRef TypeName) -> uint32_t {
      using codeview::SimpleTypeKind;
      return uint32_t(StringSwitch<SimpleTypeKind>(TypeName.lower())
                          .Case("byte", SimpleTypeKind::UnsignedCharacter)
                          .Case("sbyte", SimpleTypeKind::SignedCharacter)
                          .Case("word", SimpleTypeKind::UInt16Short)
                          .Case("sword", SimpleTypeKind::Int16Short)
                          .Case("dword", SimpleTypeKind::UInt32Long)
                          .Case("sdword", SimpleTypeKind::Int32Long)
                          .Case("qword", SimpleTypeKind::UInt64Quad)
                          .Case("sqword", SimpleTypeKind::Int64Quad)
                          .Case("real4", SimpleTypeKind::Float32)
                          .Case("real8", SimpleTypeKind::Float64)
                          .Case("real10", SimpleTypeKind::Float80)
                          .Default(SimpleTypeKind::None));
    };
    std::vector<std::pair<std::string, MCSymbol *>> Data;
    for (const auto &Entry : Ctx.getSymbols()) {
      MCSymbol *Sym = Entry.second.Symbol;
      if (!Sym || Sym->isTemporary() || Sym->isVariable() ||
          !Sym->isInSection() || Sym->getSection().isText())
        continue;
      auto TIt = KnownType.find(Entry.first().lower());
      if (TIt == KnownType.end())
        continue;
      Data.push_back({Entry.first().str(), Sym});
    }
    llvm::sort(Data);
    for (const auto &[Name, Sym] : Data) {
      E = BeginRecord(static_cast<MCSymbolCOFF *>(Sym)->isExternal()
                          ? codeview::SymbolKind::S_GDATA32
                          : codeview::SymbolKind::S_LDATA32);
      OS.emitInt32(
          TypeIndexFor(KnownType.find(StringRef(Name).lower())->second.Name));
      OS.emitCOFFSecRel32(Sym, 0);
      OS.emitCOFFSectionIndex(Sym);
      EmitName(Name);
      EndRecord(E);
    }
    OS.emitLabel(SubEnd);
    OS.emitValueToAlignment(Align(4));
  }

  for (const CVFunction &F : CVFunctions) {
    if (!F.End)
      continue;
    OS.emitCVLinetableDirective(F.Id, F.Begin, F.End);
    OS.emitValueToAlignment(Align(4));
  }
  OS.emitCVFileChecksumsDirective();
  OS.emitValueToAlignment(Align(4));
  OS.emitCVStringTableDirective();
  OS.emitValueToAlignment(Align(4));
}

/// Create an MCAsmParser instance.
MCAsmParser *llvm::createMCMasmParser(SourceMgr &SM, MCContext &C,
                                      MCStreamer &Out, const MCAsmInfo &MAI,
                                      struct tm TM, unsigned CB) {
  return new MasmParser(SM, C, Out, MAI, TM, CB);
}
