//===- NasmParser.cpp - Parser for NASM-syntax assembly files -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This class implements the parser for assembly files written in the syntax of
// the Netwide Assembler (NASM). The input is first run through the NASM
// preprocessor; the resulting lines are parsed here and handed to the target
// parser (the X86 parser in its NASM mode) for instructions.
//
//===----------------------------------------------------------------------===//

#include "NasmPreprocessor.h"
#include "NasmSupport.h"
#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/MC/MCAsmInfo.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCObjectFileInfo.h"
#include "llvm/MC/MCParser/AsmLexer.h"
#include "llvm/MC/MCParser/MCAsmParser.h"
#include "llvm/MC/MCParser/MCParsedAsmOperand.h"
#include "llvm/MC/MCParser/MCTargetAsmParser.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCSectionCOFF.h"
#include "llvm/MC/MCSectionELF.h"
#include "llvm/MC/MCSectionMachO.h"
#include "llvm/MC/MCStreamer.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCSymbol.h"
#include "llvm/MC/MCSymbolELF.h"
#include "llvm/Support/ConvertUTF.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/VersionTuple.h"
#include "llvm/Support/raw_ostream.h"
#include <ctime>
#include <optional>

using namespace llvm;

namespace {

unsigned dataSize(StringRef L) {
  return StringSwitch<unsigned>(L)
      .Case("db", 1)
      .Case("dw", 2)
      .Case("dd", 4)
      .Case("dq", 8)
      .Case("dt", 10)
      .Case("do", 16)
      .Case("dy", 32)
      .Case("dz", 64)
      .Default(0);
}

unsigned reserveSize(StringRef L) {
  return StringSwitch<unsigned>(L)
      .Case("resb", 1)
      .Case("resw", 2)
      .Case("resd", 4)
      .Case("resq", 8)
      .Case("rest", 10)
      .Case("reso", 16)
      .Case("resy", 32)
      .Case("resz", 64)
      .Default(0);
}

bool isPseudoOp(StringRef L) {
  return dataSize(L) || reserveSize(L) || L == "times" || L == "equ" ||
         L == "incbin";
}

bool isDirectiveName(StringRef L) {
  return StringSwitch<bool>(L)
      .Cases({"section", "segment", "global", "extern", "common", "static"},
             true)
      .Cases({"bits", "use16", "use32", "use64", "default", "cpu"}, true)
      .Cases({"align", "alignb", "org", "absolute", "struc", "endstruc"}, true)
      .Cases({"istruc", "at", "iend", "sectalign", "warning", "list"}, true)
      .Cases({"map", "float", "group", "required", "uppercase"}, true)
      .Default(false);
}

bool isSegmentRegister(StringRef L) {
  return L == "es" || L == "cs" || L == "ss" || L == "ds" || L == "fs" ||
         L == "gs";
}

/// Strip the "__?" and "?__" of NASM 2.15 spellings of special names.
std::string canonicalSpecial(StringRef Name) {
  std::string L = Name.lower();
  if (L.size() > 6 && StringRef(L).starts_with("__?") &&
      StringRef(L).ends_with("?__"))
    return "__" + L.substr(3, L.size() - 6) + "__";
  return L;
}

const fltSemantics *floatSemantics(unsigned Size) {
  switch (Size) {
  case 1:
    // NASM's 8-bit format: sign, 4-bit exponent with a bias of 7, 3-bit
    // mantissa, with infinities and NaNs as in IEEE 754.
    return &APFloat::Float8E4M3();
  case 2:
    return &APFloat::IEEEhalf();
  case 4:
    return &APFloat::IEEEsingle();
  case 8:
    return &APFloat::IEEEdouble();
  case 10:
    return &APFloat::x87DoubleExtended();
  case 16:
    return &APFloat::IEEEquad();
  default:
    return nullptr;
  }
}

class NasmParser : public MCAsmParser {
  SourceMgr::DiagHandlerTy SavedDiagHandler;
  void *SavedDiagContext;
  NasmPreprocessor PP;
  std::vector<std::string> CommandLineDefines;
  std::vector<std::string> CommandLineUndefines;
  unsigned PPBuffer = 0;
  std::vector<SMLoc> LineMap;
  // Diagnostics held so that those of the layout go in source order; each
  // with its offset in the preprocessed text, and whether layout gave it.
  struct HeldDiag {
    size_t Key;
    bool Late;
    SMDiagnostic D;
  };
  std::vector<HeldDiag> HeldDiags;
  bool HoldDiags = false, InLayout = false;
  size_t LastDiagKey = 0;
  // Errors so far, and those NASM gives only in its final pass, which do
  // not keep it from the layout.
  unsigned NumErrors = 0, NumFinalPassErrors = 0;
  void flushHeldDiags();
  bool ParsingMSInlineAsm = false;
  bool PreprocessOnly = false;
  // YASM mode: YASM's predefined macros and Win64 SEH directives.
  bool Yasm = false;
  std::string YasmObjFmt;
  bool DefaultRel = false, FSRel = false, GSRel = false;
  bool DefaultSet = false, WarnedImplicitAbs = false;
  bool Bracketed = false;
  std::string LocalBase;

  enum ObjFormat { OF_COFF, OF_ELF, OF_MachO, OF_Other } Format = OF_Other;
  // The -f name given to the driver, for __OUTPUT_FORMAT__.
  std::string OutputFormat;
  // Where -E writes the preprocessed text; empty for standard output.
  std::string PPOutputPath;

  // Flat binary output (-f bin, ith and srec). The source is assembled into
  // an ELF64 object whose ".nasm.bin" section describes the bin sections,
  // the origin and the map request; the llvm-nasm driver lays the sections
  // out and applies the relocations.
  bool BinMode = false;
  enum BinFlags {
    BF_Start = 1,
    BF_VStart = 2,
    BF_Align = 4,
    BF_VAlign = 8,
    BF_Follows = 16,
    BF_VFollows = 32,
    BF_TypeDefined = 64,
    BF_Progbits = 128,
    BF_Nobits = 256,
  };
  struct BinSection {
    std::string Name;
    MCSection *Sec = nullptr;
    unsigned Flags = 0;
    uint64_t Start = 0, VStart = 0, Align = 0, VAlign = 0;
    std::string Follows, VFollows;
  };
  std::vector<BinSection> BinSections;
  StringMap<unsigned> BinSectionIndex;
  unsigned CurBinSection = 0;
  std::optional<uint64_t> BinOrigin;
  std::vector<std::string> BinMaps;
  std::vector<std::string> BinExterns;
  bool SectAlignUpdates = true;

  // ABSOLUTE and STRUC state: labels become constants and RES* advances the
  // counter instead of emitting bytes.
  bool InAbsolute = false;
  unsigned CurBits = 32;
  bool PendingAddrPrefix = false;
  // A64 written outside 64-bit mode, A16 in 64-bit mode.
  bool PendingBadA64 = false;
  bool PendingBadA16 = false;
  // The size of an A16/A32/A64 prefix written, or 0.
  unsigned PendingAddrWritten = 0;
  unsigned PendingOpSize = 0;
  SmallVector<uint8_t, 4> PendingPrefixBytes;
  bool PendingBnd = false;
  bool PendingNoBnd = false;
  // The prefix written in each of NASM's prefix slots (LOCK; REP, REPE,
  // REPNE, XACQUIRE, BND, ...; segment; operand size; address size): two
  // different ones in a slot conflict, the same one twice is redundant.
  enum PrefixSlot {
    SlotLock,
    SlotRep,
    SlotSeg,
    SlotOSize,
    SlotASize,
    NumSlots
  };
  std::string PendingSlot[NumSlots];
  // DEFAULT BND: eligible branches, calls and returns get the prefix.
  bool DefaultBnd = false;
  // The FLOAT directive: rounding mode and denormals-are-zero.
  RoundingMode FloatRound = RoundingMode::NearestTiesToEven;
  bool FloatDaz = false;
  int64_t AbsCounter = 0;
  bool InStruc = false;
  std::string StrucName;
  int64_t StrucStart = 0;
  SMLoc StrucLoc;

  struct IStrucState {
    std::string Name;
    MCSymbol *Start;
    SMLoc Loc;
  };
  std::optional<IStrucState> IStruc;

  /// Label for "$" in the current statement.
  MCSymbol *LineStartSym = nullptr;
  DenseMap<const MCSection *, bool> SeenSections;

public:
  NasmParser(SourceMgr &SM, MCContext &Ctx, MCStreamer &Out,
             const MCAsmInfo &MAI);
  ~NasmParser() override;

  bool Run(bool NoInitialTextSection, bool NoFinalize = false) override;

  void addDirectiveHandler(StringRef, ExtensionDirectiveHandler) override {}
  void addAliasForDirective(StringRef, StringRef) override {}
  unsigned getAssemblerDialect() override { return 1; }
  void setAssemblerDialect(unsigned) override {}
  void setParsingMSInlineAsm(bool V) override { ParsingMSInlineAsm = V; }
  bool isParsingMSInlineAsm() override { return ParsingMSInlineAsm; }
  bool isParsingNasm() const override { return true; }
  bool isNasmDefaultRel(unsigned Seg) const override {
    return Seg == 1 ? FSRel : Seg == 2 ? GSRel : DefaultRel;
  }
  void noteNasmImplicitAbs(SMLoc Loc) override {
    if (DefaultSet || WarnedImplicitAbs)
      return;
    WarnedImplicitAbs = true;
    Warning(Loc, "implicit DEFAULT ABS is deprecated");
  }
  const MCExpr *createNasmBinary(StringRef Op, const MCExpr *L, const MCExpr *R,
                                 SMLoc Loc) override {
    return foldBinary(Op, L, R, Loc);
  }
  unsigned takeNasmOpSize() override {
    unsigned S = PendingOpSize;
    PendingOpSize = 0;
    return S;
  }
  void takeNasmPrefixBytes(SmallVectorImpl<uint8_t> &Bytes) override {
    Bytes.append(PendingPrefixBytes.begin(), PendingPrefixBytes.end());
    PendingPrefixBytes.clear();
    PendingBnd = false;
    PendingNoBnd = false;
    PendingSlot[SlotRep].clear();
  }
  bool hasNasmBndPrefix() const override { return PendingBnd; }
  bool hasNasmNoBndPrefix() const override { return PendingNoBnd; }
  bool isNasmDefaultBnd() const override { return DefaultBnd; }
  StringRef getNasmRepPrefix() const override { return PendingSlot[SlotRep]; }
  StringRef getNasmSegPrefix() const override { return PendingSlot[SlotSeg]; }
  bool checksNasmPrefixUse() const override { return !Yasm; }
  void holdNasmDiagnostics() override { HoldDiags = PPBuffer != 0; }
  void clearPendingPrefixes() {
    PendingAddrPrefix = false;
    PendingBadA64 = PendingBadA16 = false;
    PendingAddrWritten = 0;
    PendingOpSize = 0;
    PendingPrefixBytes.clear();
    PendingBnd = PendingNoBnd = false;
    for (std::string &S : PendingSlot)
      S.clear();
  }
  bool takeNasmBadAddr64() override {
    bool B = PendingBadA64;
    PendingBadA64 = false;
    return B;
  }
  bool takeNasmBadAddr16() override {
    bool B = PendingBadA16;
    PendingBadA16 = false;
    return B;
  }
  unsigned getNasmAddrPrefixSize() const override { return PendingAddrWritten; }
  bool takeNasmAddressSizePrefix() override {
    bool P = PendingAddrPrefix;
    PendingAddrPrefix = false;
    return P;
  }
  bool defineMacro(StringRef Name, StringRef Value) override {
    CommandLineDefines.push_back((Name + "=" + Value).str());
    return false;
  }
  bool addCommandLineOption(StringRef Option) override;

  bool parseMSInlineAsm(std::string &, unsigned &, unsigned &,
                        SmallVectorImpl<std::pair<void *, bool>> &,
                        SmallVectorImpl<std::string> &,
                        SmallVectorImpl<std::string> &, const MCInstrInfo *,
                        MCInstPrinter *, MCAsmParserSemaCallback &) override {
    return true;
  }

  void Note(SMLoc L, const Twine &Msg, SMRange Range = {}) override;
  bool Warning(SMLoc L, const Twine &Msg, SMRange Range = {}) override;
  bool printError(SMLoc L, const Twine &Msg, SMRange Range = {}) override;

  const AsmToken &Lex() override;
  bool parseIdentifier(StringRef &Res) override;
  StringRef parseStringToEndOfStatement() override;
  bool parseEscapedString(std::string &Data) override;
  bool parseAngleBracketString(std::string &Data) override { return true; }
  void eatToEndOfStatement() override;
  bool parseExpression(const MCExpr *&Res, SMLoc &EndLoc) override;
  bool parsePrimaryExpr(const MCExpr *&Res, SMLoc &EndLoc,
                        AsmTypeInfo *TypeInfo = nullptr) override;
  bool parseParenExpression(const MCExpr *&Res, SMLoc &EndLoc) override;
  bool parseAbsoluteExpression(int64_t &Res) override;
  bool checkForValidSection() override;

private:
  static void DiagHandler(const SMDiagnostic &Diag, void *Context);
  void printMessage(SMLoc Loc, SourceMgr::DiagKind Kind, const Twine &Msg,
                    SMRange Range = {}) const {
    SrcMgr.PrintMessage(Loc, Kind, Msg, Range);
  }

  void definePredefinedMacros();
  void jumpTo(const char *Ptr);
  // The end of the line also ends a bracketed directive, so a missing `]'
  // is diagnosed by endDirective instead of scanning past the line.
  bool isEndOfDirective() const {
    return getTok().is(AsmToken::EndOfStatement) ||
           getTok().is(AsmToken::Eof) ||
           (Bracketed && getTok().is(AsmToken::RBrac));
  }
  bool endDirective();

  // Symbols.
  std::string qualify(StringRef Name) const;
  static bool isLocalName(StringRef Name) {
    return Name.starts_with(".") && !Name.starts_with("..");
  }
  bool defineLabel(StringRef Name, SMLoc Loc);
  MCSymbol *currentLocationSymbol();

  // Expressions.
  bool parseBinary(int MinPrec, const MCExpr *&Res, SMLoc &EndLoc);
  bool parseUnary(const MCExpr *&Res, SMLoc &EndLoc);
  bool countExprOp(SMLoc Loc);
  unsigned ExprOps = 0, ExprNest = 0;
  bool parseFloatConstant(unsigned Size, APInt &Bits,
                          const fltSemantics *Sem = nullptr);
  bool parseFloatFunction(StringRef Name, const MCExpr *&Res, SMLoc &EndLoc);
  static bool isUtfFunction(StringRef Special);
  bool parseUtfFunction(std::string &Bytes);
  bool parseIlog2Function(StringRef Name, const MCExpr *&Res, SMLoc &EndLoc);
  bool parseFloatDirective();
  bool parsePragma();
  bool parseBuildVersion();
  void defineFloatMacros();
  void defineTimeMacros();
  bool parseWrt(const MCExpr *&Res, SMLoc &EndLoc);
  const MCExpr *foldBinary(StringRef Op, const MCExpr *L, const MCExpr *R,
                           SMLoc Loc);
  bool evaluateNow(const MCExpr *E, int64_t &V) const;

  // Statements.
  bool parseStatement();
  bool parseStatementBody();
  bool parseInstructionStatement();
  bool parseBracketDirective();
  bool parseYasmSehDirective(StringRef L, SMLoc Loc);
  bool parseDirective(StringRef Name, SMLoc Loc);
  bool parseEqu(StringRef Name, SMLoc Loc);
  bool parseData(unsigned Size, SMLoc Loc);
  bool parseDataItem(unsigned Size);
  bool emitDataBytes(StringRef Bytes, unsigned Size);
  bool parseReserve(unsigned Size, SMLoc Loc);
  bool parseTimes(SMLoc Loc);
  bool parseIncbin(SMLoc Loc);

  // Directives.
  bool parseSection(SMLoc Loc);
  bool switchToCOFFSection(StringRef Name, SMLoc Loc);
  bool switchToELFSection(StringRef Name, SMLoc Loc);
  bool switchToBinSection(StringRef Name, SMLoc Loc);
  BinSection &getBinSection(StringRef Name);
  std::string readRawWord();
  void binSectAlign(uint64_t A);
  void emitBinDescription();
  bool switchToMachOSection(StringRef Name, StringRef SecName, SMLoc Loc);
  void enterSection(MCSection *Sec, std::optional<uint64_t> AlignV,
                    uint64_t DefaultAlign);
  bool parseSectionAlign(std::optional<uint64_t> &AlignV);
  bool parseGlobal(StringRef Kind);
  bool parseCommon();
  bool parseBits(unsigned Bits, SMLoc Loc);
  bool parseAlign(bool IsAlignB, SMLoc Loc);
  bool emitSmartAlign(int64_t A);
  // The smartalign package's ALIGNMODE: empty until the package is used.
  std::string SmartAlignMode;
  int64_t SmartAlignJump = -1;
  bool parseAbsolute(SMLoc Loc);
  bool parseStruc(SMLoc Loc);
  bool parseEndStruc(SMLoc Loc);
  bool parseIStruc(SMLoc Loc);
  bool parseAt(SMLoc Loc);
  bool parseIEnd(SMLoc Loc);
};

} // end anonymous namespace

NasmParser::NasmParser(SourceMgr &SM, MCContext &Ctx, MCStreamer &Out,
                       const MCAsmInfo &MAI)
    : MCAsmParser(Ctx, Out, SM, MAI), PP(SM) {
  SavedDiagHandler = SrcMgr.getDiagHandler();
  SavedDiagContext = SrcMgr.getDiagContext();
  SrcMgr.setDiagHandler(DiagHandler, this);
  Lexer.setLexNasmSyntax(true);
  switch (Ctx.getObjectFileType()) {
  case MCContext::IsCOFF:
    Format = OF_COFF;
    break;
  case MCContext::IsELF:
    Format = OF_ELF;
    break;
  case MCContext::IsMachO:
    Format = OF_MachO;
    break;
  default:
    Format = OF_Other;
    break;
  }
}

NasmParser::~NasmParser() {
  SrcMgr.setDiagHandler(SavedDiagHandler, SavedDiagContext);
}

bool NasmParser::addCommandLineOption(StringRef Option) {
  if (Option == "-E") {
    PreprocessOnly = true;
    return false;
  }
  // "--before=LINE": a source line read before the input, as nasm --before.
  if (Option.consume_front("--before=")) {
    PP.addPrelude(Option.str() + "\n");
    return false;
  }
  if (Option.consume_front("--preprocess-output=")) {
    PreprocessOnly = true;
    PPOutputPath = Option.str();
    return false;
  }
  // "--format=NAME": the -f name. bin, ith and srec select flat binary
  // output, which needs an ELF64 x86-64 object to assemble into.
  if (Option.consume_front("--format=")) {
    OutputFormat = Option.lower();
    BinMode = OutputFormat == "bin" || OutputFormat == "ith" ||
              OutputFormat == "srec";
    if (BinMode &&
        (Format != OF_ELF || !getContext().getTargetTriple().isArch64Bit()))
      return true;
    return false;
  }
  if (Option.consume_front("-D")) {
    CommandLineDefines.push_back(Option.str());
    return false;
  }
  if (Option.consume_front("-U")) {
    CommandLineUndefines.push_back(Option.str());
    return false;
  }
  // "--yasm" or "--yasm=OBJFMT": accept YASM's NASM dialect; OBJFMT is the
  // name given to yasm -f (for __YASM_OBJFMT__ and __OUTPUT_FORMAT__).
  if (Option.consume_front("--yasm")) {
    if (!Option.empty() && !Option.consume_front("="))
      return true;
    Yasm = true;
    YasmObjFmt = Option.lower();
    return false;
  }
  return true;
}

//===----------------------------------------------------------------------===//
// Diagnostics
//===----------------------------------------------------------------------===//

void NasmParser::DiagHandler(const SMDiagnostic &Diag, void *Context) {
  auto *P = static_cast<NasmParser *>(Context);
  const SourceMgr &SM = *Diag.getSourceMgr();
  unsigned Buf =
      Diag.getLoc().isValid() ? SM.FindBufferContainingLoc(Diag.getLoc()) : 0;
  if (P->PPBuffer && Buf == P->PPBuffer)
    P->LastDiagKey =
        Diag.getLoc().getPointer() - SM.getMemoryBuffer(Buf)->getBufferStart();
  auto Forward = [&](const SMDiagnostic &D) {
    if (P->HoldDiags)
      P->HeldDiags.push_back({P->LastDiagKey, P->InLayout, D});
    else if (P->SavedDiagHandler)
      P->SavedDiagHandler(D, P->SavedDiagContext);
    else
      D.print(nullptr, errs());
  };
  if (!P->PPBuffer || Buf != P->PPBuffer || Diag.getLineNo() <= 0 ||
      unsigned(Diag.getLineNo()) > P->LineMap.size()) {
    Forward(Diag);
    return;
  }
  // Map the location in the preprocessed text back to the source line.
  SMLoc Orig = P->LineMap[Diag.getLineNo() - 1];
  unsigned OrigBuf = SM.FindBufferContainingLoc(Orig);
  StringRef OrigText = SM.getMemoryBuffer(OrigBuf)->getBuffer();
  const char *LineStart = Orig.getPointer();
  const char *LineEnd = LineStart;
  while (LineEnd < OrigText.end() && *LineEnd != '\n' && *LineEnd != '\r')
    ++LineEnd;
  int Col = std::max(Diag.getColumnNo(), 0);
  const char *Ptr = std::min(LineStart + Col, LineEnd);
  // NASM reports a line from a macro call at the line of the call, with a
  // note for each macro; YASM at the line of the macro body.
  ArrayRef<NasmPreprocessor::MacroFrame> Frames;
  if (!P->Yasm)
    Frames = P->PP.getMacroFrames(Diag.getLineNo() - 1);
  SmallVector<SMDiagnostic, 4> Diags;
  NasmPreprocessor::macroDiagnostics(SM, SMLoc::getFromPointer(Ptr),
                                     Diag.getKind(), Diag.getMessage(), Frames,
                                     Diags);
  for (const SMDiagnostic &D : Diags)
    Forward(D);
}

void NasmParser::Note(SMLoc L, const Twine &Msg, SMRange Range) {
  printMessage(L, SourceMgr::DK_Note, Msg, Range);
}

bool NasmParser::Warning(SMLoc L, const Twine &Msg, SMRange Range) {
  if (getTargetParser().getTargetOptions().MCNoWarn)
    return false;
  if (getTargetParser().getTargetOptions().MCFatalWarnings)
    return Error(L, Msg, Range);
  printMessage(L, SourceMgr::DK_Warning, Msg, Range);
  return false;
}

bool NasmParser::printError(SMLoc L, const Twine &Msg, SMRange Range) {
  HadError = true;
  ++NumErrors;
  std::string Text = Msg.str();
  StringRef T = Text;
  if ((T.starts_with("repn") && T.ends_with(" prefix is not allowed")) ||
      (T.starts_with("instruction not supported in ") &&
       T.ends_with("-bit mode")) ||
      T.ends_with(" is only available in 64-bit mode"))
    ++NumFinalPassErrors;
  printMessage(L, SourceMgr::DK_Error, Text, Range);
  return true;
}

//===----------------------------------------------------------------------===//
// Tokens
//===----------------------------------------------------------------------===//

const AsmToken &NasmParser::Lex() {
  if (Lexer.getTok().is(AsmToken::Error))
    Error(Lexer.getErrLoc(), Lexer.getErr());
  return Lexer.Lex();
}

void NasmParser::jumpTo(const char *Ptr) {
  Lexer.setBuffer(SrcMgr.getMemoryBuffer(PPBuffer)->getBuffer(), Ptr);
  Lex();
}

bool NasmParser::parseIdentifier(StringRef &Res) {
  if (getTok().isNot(AsmToken::Identifier))
    return true;
  Res = getTok().getIdentifier();
  Lex();
  return false;
}

StringRef NasmParser::parseStringToEndOfStatement() {
  const char *Start = getTok().getLoc().getPointer();
  while (Lexer.isNot(AsmToken::EndOfStatement) && Lexer.isNot(AsmToken::Eof))
    Lexer.Lex();
  const char *End = getTok().getLoc().getPointer();
  return StringRef(Start, End - Start);
}

bool NasmParser::parseEscapedString(std::string &Data) {
  if (getTok().isNot(AsmToken::String))
    return TokError("expected string");
  std::string Err;
  if (nasm::unquoteString(getTok().getString(), Data, Err))
    return TokError(Err);
  Lex();
  return false;
}

void NasmParser::eatToEndOfStatement() {
  while (Lexer.isNot(AsmToken::EndOfStatement) && Lexer.isNot(AsmToken::Eof))
    Lexer.Lex();
  if (Lexer.is(AsmToken::EndOfStatement))
    Lexer.Lex();
}

bool NasmParser::checkForValidSection() {
  if (!ParsingMSInlineAsm && !getStreamer().getCurrentFragment()) {
    Out.initSections(getTargetParser().getSTI());
    return Error(getTok().getLoc(),
                 "expected section directive before assembly directive");
  }
  return false;
}

bool NasmParser::endDirective() {
  if (Bracketed && parseToken(AsmToken::RBrac, "expected ']'"))
    return true;
  return parseEOL();
}

//===----------------------------------------------------------------------===//
// Symbols
//===----------------------------------------------------------------------===//

/// "$name" escapes a keyword or register name; the symbol is "name".
static StringRef unescapeName(StringRef Name) {
  return Name.size() > 1 && Name[0] == '$' ? Name.drop_front() : Name;
}

std::string NasmParser::qualify(StringRef Name) const {
  Name = unescapeName(Name);
  if (isLocalName(Name))
    return LocalBase + Name.str();
  return Name.str();
}

bool NasmParser::defineLabel(StringRef Name, SMLoc Loc) {
  Name = unescapeName(Name);
  std::string Full = qualify(Name);
  if (isLocalName(Name) && LocalBase.empty())
    Warning(Loc, "local label `" + Name + "' has no preceding non-local label");
  if (!Name.starts_with("."))
    LocalBase = Name.str();
  MCSymbol *Sym = getContext().getOrCreateSymbol(Full);
  if (Sym->isDefined() || Sym->isVariable())
    return Error(Loc, "label `" + Full + "' inconsistently redefined");
  if (InAbsolute) {
    Out.emitAssignment(Sym, MCConstantExpr::create(AbsCounter, getContext()));
    return false;
  }
  if (checkForValidSection())
    return true;
  getTargetParser().doBeforeLabelEmit(Sym, Loc);
  Out.emitLabel(Sym, Loc);
  getTargetParser().onLabelParsed(Sym);
  return false;
}

MCSymbol *NasmParser::currentLocationSymbol() {
  if (!LineStartSym) {
    LineStartSym = getContext().createTempSymbol();
    Out.emitLabel(LineStartSym);
  }
  return LineStartSym;
}

//===----------------------------------------------------------------------===//
// Expressions
//===----------------------------------------------------------------------===//

bool NasmParser::evaluateNow(const MCExpr *E, int64_t &V) const {
  return E->evaluateAsAbsolute(V, Out.getAssemblerPtr());
}

static int binaryPrecedence(const AsmToken &T) {
  switch (T.getKind()) {
  case AsmToken::PipePipe:
    return 1;
  case AsmToken::Caret:
    return T.getString().size() == 2 ? 2 : 6;
  case AsmToken::AmpAmp:
    return 3;
  case AsmToken::Equal:
  case AsmToken::EqualEqual:
  case AsmToken::ExclaimEqual:
  case AsmToken::LessGreater:
  case AsmToken::Less:
  case AsmToken::LessEqual:
  case AsmToken::Greater:
  case AsmToken::GreaterEqual:
    return 4;
  case AsmToken::Pipe:
    return 5;
  case AsmToken::Amp:
    return 7;
  case AsmToken::LessLess:
  case AsmToken::GreaterGreater:
    return 8;
  case AsmToken::Plus:
  case AsmToken::Minus:
    return 9;
  case AsmToken::Star:
  case AsmToken::Slash:
  case AsmToken::Percent:
    return 10;
  default:
    return 0;
  }
}

const MCExpr *NasmParser::foldBinary(StringRef Op, const MCExpr *L,
                                     const MCExpr *R, SMLoc Loc) {
  MCContext &C = getContext();
  int64_t A, B;
  if (L->evaluateAsAbsolute(A) && R->evaluateAsAbsolute(B)) {
    uint64_t UA = A, UB = B;
    int64_t V = 0;
    if (Op == "||")
      V = A || B;
    else if (Op == "^^")
      V = !A != !B;
    else if (Op == "&&")
      V = A && B;
    else if (Op == "=" || Op == "==")
      V = A == B;
    else if (Op == "!=" || Op == "<>")
      V = A != B;
    else if (Op == "<")
      V = A < B;
    else if (Op == "<=")
      V = A <= B;
    else if (Op == ">")
      V = A > B;
    else if (Op == ">=")
      V = A >= B;
    else if (Op == "|")
      V = A | B;
    else if (Op == "^")
      V = A ^ B;
    else if (Op == "&")
      V = A & B;
    else if (Op == "<<" || Op == "<<<")
      V = UB >= 64 ? 0 : int64_t(UA << UB);
    else if (Op == ">>")
      V = UB >= 64 ? 0 : int64_t(UA >> UB);
    else if (Op == ">>>")
      V = UB >= 64 ? (A < 0 ? -1 : 0) : (A >> B);
    else if (Op == "+")
      V = int64_t(UA + UB);
    else if (Op == "-")
      V = int64_t(UA - UB);
    else if (Op == "*")
      V = int64_t(UA * UB);
    else {
      if (B == 0) {
        Error(Loc, "division by zero");
        return MCConstantExpr::create(0, C);
      }
      if (Op == "/")
        V = int64_t(UA / UB);
      else if (Op == "//")
        V = (A == INT64_MIN && B == -1) ? A : A / B;
      else if (Op == "%")
        V = int64_t(UA % UB);
      else
        V = B == -1 ? 0 : A % B;
    }
    return MCConstantExpr::create(V, C);
  }
  auto Cmp = [&](MCBinaryExpr::Opcode Opc) {
    // MC comparisons yield -1 for true; NASM yields 1.
    return MCUnaryExpr::createMinus(MCBinaryExpr::create(Opc, L, R, C), C);
  };
  if (Op == "||")
    return MCBinaryExpr::createLOr(L, R, C);
  if (Op == "^^")
    return MCUnaryExpr::createMinus(
        MCBinaryExpr::createNE(MCUnaryExpr::createLNot(L, C),
                               MCUnaryExpr::createLNot(R, C), C),
        C);
  if (Op == "&&")
    return MCBinaryExpr::createLAnd(L, R, C);
  if (Op == "=" || Op == "==")
    return Cmp(MCBinaryExpr::EQ);
  if (Op == "!=" || Op == "<>")
    return Cmp(MCBinaryExpr::NE);
  if (Op == "<")
    return Cmp(MCBinaryExpr::LT);
  if (Op == "<=")
    return Cmp(MCBinaryExpr::LTE);
  if (Op == ">")
    return Cmp(MCBinaryExpr::GT);
  if (Op == ">=")
    return Cmp(MCBinaryExpr::GTE);
  if (Op == "|")
    return MCBinaryExpr::createOr(L, R, C);
  if (Op == "^")
    return MCBinaryExpr::createXor(L, R, C);
  if (Op == "&")
    return MCBinaryExpr::createAnd(L, R, C);
  if (Op == "<<" || Op == "<<<")
    return MCBinaryExpr::createShl(L, R, C);
  if (Op == ">>")
    return MCBinaryExpr::createLShr(L, R, C);
  if (Op == ">>>")
    return MCBinaryExpr::createAShr(L, R, C);
  if (Op == "+")
    return MCBinaryExpr::createAdd(L, R, C);
  if (Op == "-")
    return MCBinaryExpr::createSub(L, R, C);
  if (Op == "*")
    return MCBinaryExpr::createMul(L, R, C);
  if (Op == "//")
    return MCBinaryExpr::createDiv(L, R, C);
  if (Op == "%%")
    return MCBinaryExpr::createMod(L, R, C);
  // MC divides signed. For "/" and "%" by a constant B below 2^63, build the
  // unsigned quotient: Q = ((L >> 1) / B) << 1 is at most one short, and
  // the remainder L - Q * B tells whether to add one.
  int64_t Divisor;
  if (!R->evaluateAsAbsolute(Divisor) || Divisor == 0) {
    Error(Loc, "unsigned `" + Op +
                   "' of a value known only after layout "
                   "needs a nonzero constant divisor");
    return MCConstantExpr::create(0, C);
  }
  // Unsigned "L >= B", as a signed comparison with both sign bits flipped;
  // it yields -1 when true.
  const MCExpr *SignBit = MCConstantExpr::create(INT64_MIN, C);
  auto UGE = [&](const MCExpr *A) {
    return MCBinaryExpr::createGTE(
        MCBinaryExpr::createXor(A, SignBit, C),
        MCConstantExpr::create(Divisor ^ INT64_MIN, C), C);
  };
  if (Divisor < 0) {
    // A divisor of 2^63 or more: the quotient is 0 or 1.
    const MCExpr *Quot = MCUnaryExpr::createMinus(UGE(L), C);
    if (Op == "/")
      return Quot;
    return MCBinaryExpr::createSub(L, MCBinaryExpr::createMul(Quot, R, C), C);
  }
  const MCExpr *Half =
      MCBinaryExpr::createLShr(L, MCConstantExpr::create(1, C), C);
  const MCExpr *Q = MCBinaryExpr::createShl(MCBinaryExpr::createDiv(Half, R, C),
                                            MCConstantExpr::create(1, C), C);
  const MCExpr *Rem =
      MCBinaryExpr::createSub(L, MCBinaryExpr::createMul(Q, R, C), C);
  // Rem is below 2 * B, which can exceed INT64_MAX, so compare unsigned.
  const MCExpr *Carry = UGE(Rem);
  const MCExpr *Quot = MCBinaryExpr::createSub(Q, Carry, C);
  if (Op == "/")
    return Quot;
  return MCBinaryExpr::createSub(L, MCBinaryExpr::createMul(Quot, R, C), C);
}

bool NasmParser::countExprOp(SMLoc Loc) {
  // NASM stops at 8192 operators and parentheses in one expression; this
  // also bounds the recursion.
  return ++ExprOps >= 8192 && Error(Loc, "expression too long");
}

bool NasmParser::parseExpression(const MCExpr *&Res, SMLoc &EndLoc) {
  SMLoc Loc = getTok().getLoc();
  if (ExprNest == 0)
    ExprOps = 0;
  ++ExprNest;
  scope_exit Leave([&] { --ExprNest; });
  if (parseBinary(0, Res, EndLoc))
    return true;
  if (getTok().isNot(AsmToken::Question))
    return false;
  // Conditional operator: the condition must be a constant.
  int64_t Cond;
  if (!Res->evaluateAsAbsolute(Cond))
    return Error(Loc, "condition of `?:' must be a constant");
  Lex();
  const MCExpr *A, *B;
  if (parseExpression(A, EndLoc))
    return true;
  if (parseToken(AsmToken::Colon, "expected `:' in conditional expression"))
    return true;
  if (parseExpression(B, EndLoc))
    return true;
  Res = Cond ? A : B;
  return false;
}

bool NasmParser::parseBinary(int MinPrec, const MCExpr *&Res, SMLoc &EndLoc) {
  if (parseUnary(Res, EndLoc))
    return true;
  while (true) {
    const AsmToken &T = getTok();
    int Prec = binaryPrecedence(T);
    if (Prec == 0 || Prec <= MinPrec)
      return false;
    std::string Op = T.getString().str();
    if (T.is(AsmToken::Equal))
      Op = "==";
    SMLoc OpLoc = T.getLoc();
    Lex();
    const MCExpr *RHS;
    if (countExprOp(OpLoc) || parseBinary(Prec, RHS, EndLoc))
      return true;
    Res = foldBinary(Op, Res, RHS, OpLoc);
  }
}

bool NasmParser::parseUnary(const MCExpr *&Res, SMLoc &EndLoc) {
  MCContext &C = getContext();
  switch (getTok().getKind()) {
  case AsmToken::Minus:
  case AsmToken::Plus:
  case AsmToken::Tilde:
  case AsmToken::Exclaim: {
    AsmToken::TokenKind K = getTok().getKind();
    SMLoc OpLoc = getTok().getLoc();
    Lex();
    if (countExprOp(OpLoc) || parseUnary(Res, EndLoc))
      return true;
    int64_t V;
    bool Abs = Res->evaluateAsAbsolute(V);
    switch (K) {
    case AsmToken::Minus:
      Res = Abs ? static_cast<const MCExpr *>(
                      MCConstantExpr::create(int64_t(0 - uint64_t(V)), C))
                : MCUnaryExpr::createMinus(Res, C);
      break;
    case AsmToken::Tilde:
      Res = Abs ? static_cast<const MCExpr *>(MCConstantExpr::create(~V, C))
                : MCUnaryExpr::createNot(Res, C);
      break;
    case AsmToken::Exclaim:
      Res = Abs ? static_cast<const MCExpr *>(MCConstantExpr::create(!V, C))
                : MCUnaryExpr::createLNot(Res, C);
      break;
    default:
      break;
    }
    return false;
  }
  default:
    return parsePrimaryExpr(Res, EndLoc, nullptr);
  }
}

bool NasmParser::parseFloatConstant(unsigned Size, APInt &Bits,
                                    const fltSemantics *Sem) {
  if (!Sem)
    Sem = floatSemantics(Size);
  if (!Sem)
    return TokError("no " + Twine(Size * 8) +
                    "-bit floating-point format is supported");
  bool Negative = false;
  if (getTok().is(AsmToken::Minus) || getTok().is(AsmToken::Plus)) {
    Negative = getTok().is(AsmToken::Minus);
    Lex();
  }
  APFloat F(*Sem);
  const AsmToken &T = getTok();
  if (T.is(AsmToken::Identifier)) {
    std::string N = canonicalSpecial(T.getIdentifier());
    if (N == "__infinity__")
      F = APFloat::getInf(*Sem);
    else if (N == "__nan__" || N == "__qnan__")
      F = APFloat::getQNaN(*Sem);
    else if (N == "__snan__")
      F = APFloat::getSNaN(*Sem);
    else
      return TokError("expected floating-point constant");
  } else if (T.is(AsmToken::Real) || T.is(AsmToken::Integer)) {
    std::string Text;
    nasm::normalizeFloat(T.getString(), Text);
    // The sign is part of the number, so that FLOAT UP and DOWN round it
    // the right way.
    if (Negative)
      Text.insert(Text.begin(), '-');
    auto Status = F.convertFromString(Text, FloatRound);
    if (!Status) {
      consumeError(Status.takeError());
      return TokError("invalid floating-point constant `" + T.getString() +
                      "'");
    }
    if (*Status & APFloat::opOverflow)
      Warning(T.getLoc(), "overflow in floating-point constant");
    Negative = false;
  } else {
    return TokError("expected floating-point constant");
  }
  Lex();
  if (Negative)
    F.changeSign();
  // FLOAT DAZ: a result too small for a normal number becomes zero.
  if (FloatDaz && F.isDenormal())
    F = APFloat::getZero(*Sem, F.isNegative());
  Bits = F.bitcastToAPInt();
  return false;
}

bool NasmParser::isUtfFunction(StringRef Special) {
  return Special == "__utf16__" || Special == "__utf16le__" ||
         Special == "__utf16be__" || Special == "__utf32__" ||
         Special == "__utf32le__" || Special == "__utf32be__";
}

// "__?utf16?__('text')" and the other UTF operators: the UTF-8 string
// converted to UTF-16 or UTF-32, little endian unless the name ends in BE.
bool NasmParser::parseUtfFunction(std::string &Bytes) {
  std::string Name = canonicalSpecial(getTok().getIdentifier());
  Lex();
  if (parseToken(AsmToken::LParen, "expected `(' after " + Name))
    return true;
  if (getTok().isNot(AsmToken::String))
    return TokError(Name + " requires a string argument");
  std::string S, Err;
  if (nasm::unquoteString(getTok().getString(), S, Err))
    return TokError(Err);
  SMLoc StrLoc = getTok().getLoc();
  Lex();
  if (parseToken(AsmToken::RParen, "expected `)'"))
    return true;
  bool Wide = Name.find("32") != std::string::npos;
  bool BigEndian = StringRef(Name).ends_with("be__");
  Bytes.clear();
  auto Put = [&](uint32_t C, unsigned N) {
    for (unsigned I = 0; I != N; ++I) {
      unsigned Shift = BigEndian ? (N - 1 - I) * 8 : I * 8;
      Bytes.push_back(char((C >> Shift) & 0xff));
    }
  };
  if (Wide) {
    const UTF8 *Src = reinterpret_cast<const UTF8 *>(S.data());
    const UTF8 *End = Src + S.size();
    while (Src != End) {
      UTF32 C;
      UTF32 *Dst = &C;
      if (ConvertUTF8toUTF32(&Src, End, &Dst, Dst + 1, strictConversion) !=
              conversionOK &&
          Dst == &C)
        return Error(StrLoc, "invalid UTF-8 string");
      Put(C, 4);
    }
    return false;
  }
  SmallVector<UTF16, 32> Units;
  if (!convertUTF8ToUTF16String(S, Units))
    return Error(StrLoc, "invalid UTF-8 string");
  // The result ends with a terminating zero that is not part of the string.
  if (!Units.empty() && Units.back() == 0)
    Units.pop_back();
  for (UTF16 U : Units)
    Put(U, 2);
  return false;
}

// "__?ilog2e?__(x)" and the other integer logarithms of the ifunc package,
// of x taken as an unsigned number: E requires a power of two, F rounds
// down and C up; W/FW and CW warn instead and round down or up.
bool NasmParser::parseIlog2Function(StringRef Name, const MCExpr *&Res,
                                    SMLoc &EndLoc) {
  SMLoc Loc = getTok().getLoc();
  Lex();
  if (parseToken(AsmToken::LParen, "expected `(' after " + Name))
    return true;
  const MCExpr *E;
  SMLoc ArgEnd;
  if (parseExpression(E, ArgEnd))
    return true;
  EndLoc = getTok().getEndLoc();
  if (parseToken(AsmToken::RParen, "expected `)'"))
    return true;
  int64_t V;
  if (!evaluateNow(E, V))
    return Error(Loc, Name + " requires a constant argument");
  uint64_t U = V;
  bool Pow2 = isPowerOf2_64(U);
  bool Up = Name == "__ilog2c__" || Name == "__ilog2cw__";
  if (!Pow2) {
    if (Name == "__ilog2e__")
      return Error(Loc, "ilog2 argument is not a power of two");
    if (Name == "__ilog2w__" || Name == "__ilog2fw__" ||
        Name == "__ilog2cw__")
      Warning(Loc, "ilog2 argument is not a power of two");
  }
  uint64_t R = U == 0 ? 0 : Up ? Log2_64_Ceil(U) : Log2_64(U);
  Res = MCConstantExpr::create(R, getContext());
  return false;
}

// "%pragma namespace directive ...": the output format pragmas this parser
// knows; the others are ignored, as NASM ignores pragmas for other output
// formats and tools.
bool NasmParser::parsePragma() {
  auto Skip = [&]() {
    while (getTok().isNot(AsmToken::RBrac) &&
           getTok().isNot(AsmToken::EndOfStatement))
      Lex();
    return endDirective();
  };
  if (getTok().isNot(AsmToken::Identifier))
    return Skip();
  std::string NS = getTok().getIdentifier().lower();
  Lex();
  if (getTok().isNot(AsmToken::Identifier))
    return Skip();
  std::string D = getTok().getIdentifier().lower();
  if (NS == "__smartalign") {
    // From the smartalign package: "[pragma __smartalign MODE THRESHOLD]".
    SmartAlignMode = D;
    Lex();
    int64_t T = -1;
    if (getTok().isNot(AsmToken::RBrac) &&
        getTok().isNot(AsmToken::EndOfStatement) && parseAbsoluteExpression(T))
      return true;
    SmartAlignJump = T;
    return endDirective();
  }
  if ((NS == "macho" || NS == "output") && Format == OF_MachO &&
      D == "build_version") {
    Lex();
    if (parseBuildVersion())
      return true;
    return endDirective();
  }
  return Skip();
}

// Mach-O "build_version platform, major, minor[, update] [sdk_version major,
// minor[, update]]": an LC_BUILD_VERSION load command.
bool NasmParser::parseBuildVersion() {
  if (getTok().isNot(AsmToken::Identifier))
    return TokError("expected a platform name");
  std::string P = getTok().getIdentifier().lower();
  unsigned Platform = StringSwitch<unsigned>(P)
                          .Case("macos", MachO::PLATFORM_MACOS)
                          .Case("ios", MachO::PLATFORM_IOS)
                          .Case("tvos", MachO::PLATFORM_TVOS)
                          .Case("watchos", MachO::PLATFORM_WATCHOS)
                          .Case("bridgeos", MachO::PLATFORM_BRIDGEOS)
                          .Case("macCatalyst", MachO::PLATFORM_MACCATALYST)
                          .Case("maccatalyst", MachO::PLATFORM_MACCATALYST)
                          .Case("iossimulator", MachO::PLATFORM_IOSSIMULATOR)
                          .Case("tvossimulator", MachO::PLATFORM_TVOSSIMULATOR)
                          .Case("watchossimulator",
                                MachO::PLATFORM_WATCHOSSIMULATOR)
                          .Case("driverkit", MachO::PLATFORM_DRIVERKIT)
                          .Default(0);
  if (!Platform)
    return TokError("unknown platform `" + getTok().getIdentifier() + "'");
  Lex();
  auto ParseVersion = [&](unsigned (&V)[3], bool &Ok) -> bool {
    for (unsigned I = 0; I != 3; ++I) {
      if (getTok().isNot(AsmToken::Comma)) {
        if (I < 2)
          return TokError("malformed version number");
        break;
      }
      Lex();
      if (getTok().isNot(AsmToken::Integer))
        return TokError("malformed version number");
      V[I] = getTok().getIntVal();
      Lex();
    }
    Ok = true;
    return false;
  };
  unsigned Min[3] = {0, 0, 0}, Sdk[3] = {0, 0, 0};
  bool Ok = false, HasSdk = false;
  if (ParseVersion(Min, Ok))
    return true;
  if (getTok().is(AsmToken::Identifier) &&
      getTok().getIdentifier().equals_insensitive("sdk_version")) {
    Lex();
    // The SDK version starts without a comma.
    if (getTok().isNot(AsmToken::Integer))
      return TokError("malformed version number");
    Sdk[0] = getTok().getIntVal();
    Lex();
    for (unsigned I = 1; I != 3 && getTok().is(AsmToken::Comma); ++I) {
      Lex();
      if (getTok().isNot(AsmToken::Integer))
        return TokError("malformed version number");
      Sdk[I] = getTok().getIntVal();
      Lex();
    }
    HasSdk = true;
  }
  Out.emitBuildVersion(Platform, Min[0], Min[1], Min[2],
                       HasSdk ? VersionTuple(Sdk[0], Sdk[1], Sdk[2])
                              : VersionTuple());
  return false;
}

// FLOAT DAZ/NODAZ/NEAR/UP/DOWN/ZERO/DEFAULT.
bool NasmParser::parseFloatDirective() {
  while (getTok().is(AsmToken::Identifier)) {
    std::string A = getTok().getIdentifier().lower();
    if (A == "daz")
      FloatDaz = true;
    else if (A == "nodaz")
      FloatDaz = false;
    else if (A == "near")
      FloatRound = RoundingMode::NearestTiesToEven;
    else if (A == "up")
      FloatRound = RoundingMode::TowardPositive;
    else if (A == "down")
      FloatRound = RoundingMode::TowardNegative;
    else if (A == "zero")
      FloatRound = RoundingMode::TowardZero;
    else if (A == "default") {
      FloatDaz = false;
      FloatRound = RoundingMode::NearestTiesToEven;
    } else
      return TokError("unknown 'float' directive: " +
                      getTok().getIdentifier());
    Lex();
  }
  return false;
}

// __?DATE?__, __?TIME?__ and the other date and time macros. With
// SOURCE_DATE_EPOCH set, that time is used, in UTC, for reproducible output.
void NasmParser::defineTimeMacros() {
  std::time_t Now = std::time(nullptr);
  bool Fixed = false;
  if (std::optional<std::string> E = sys::Process::GetEnv("SOURCE_DATE_EPOCH")) {
    long long V;
    if (!StringRef(*E).getAsInteger(10, V)) {
      Now = std::time_t(V);
      Fixed = true;
    }
  }
  std::tm Utc = *std::gmtime(&Now);
  std::tm Local = Fixed ? Utc : *std::localtime(&Now);
  auto Put = [&](StringRef Prefix, const std::tm &T) {
    char Date[16], Time[16], DateNum[16], TimeNum[16];
    std::strftime(Date, sizeof(Date), "%Y-%m-%d", &T);
    std::strftime(Time, sizeof(Time), "%H:%M:%S", &T);
    std::strftime(DateNum, sizeof(DateNum), "%Y%m%d", &T);
    std::strftime(TimeNum, sizeof(TimeNum), "%H%M%S", &T);
    PP.define(("__" + Prefix + "DATE__").str(), "\"" + std::string(Date) + "\"");
    PP.define(("__" + Prefix + "TIME__").str(), "\"" + std::string(Time) + "\"");
    PP.define(("__" + Prefix + "DATE_NUM__").str(), DateNum);
    // NASM writes the time with its leading zero, which is still decimal.
    PP.define(("__" + Prefix + "TIME_NUM__").str(), TimeNum);
  };
  Put("", Local);
  Put("UTC_", Utc);
  PP.define("__POSIX_TIME__", std::to_string((long long)Now));
}

void NasmParser::defineFloatMacros() {
  StringRef Round = FloatRound == RoundingMode::TowardPositive   ? "up"
                    : FloatRound == RoundingMode::TowardNegative ? "down"
                    : FloatRound == RoundingMode::TowardZero     ? "zero"
                                                                 : "near";
  StringRef Daz = FloatDaz ? "daz" : "nodaz";
  PP.define("__FLOAT_DAZ__", Daz.str());
  PP.define("__FLOAT_ROUND__", Round.str());
  PP.define("__FLOAT__", (Daz + "," + Round).str());
}

bool NasmParser::parseFloatFunction(StringRef Name, const MCExpr *&Res,
                                    SMLoc &EndLoc) {
  unsigned Size = StringSwitch<unsigned>(Name)
                      .Case("__float8__", 1)
                      .Case("__bfloat16__", 2)
                      .Case("__float16__", 2)
                      .Case("__float32__", 4)
                      .Case("__float64__", 8)
                      .Cases({"__float80m__", "__float80e__"}, 10)
                      .Cases({"__float128l__", "__float128h__"}, 16)
                      .Default(0);
  Lex(); // Function name.
  if (parseToken(AsmToken::LParen, "expected `(' after " + Name))
    return true;
  APInt Bits;
  if (parseFloatConstant(Size, Bits,
                         Name == "__bfloat16__" ? &APFloat::BFloat()
                                                : nullptr))
    return true;
  EndLoc = getTok().getEndLoc();
  if (parseToken(AsmToken::RParen, "expected `)'"))
    return true;
  Bits = Bits.zext(128);
  uint64_t V;
  if (Name == "__float80e__")
    V = Bits.extractBitsAsZExtValue(16, 64);
  else if (Name == "__float128h__")
    V = Bits.extractBitsAsZExtValue(64, 64);
  else
    V = Bits.extractBitsAsZExtValue(64, 0);
  Res = MCConstantExpr::create(V, getContext());
  return false;
}

bool NasmParser::parseWrt(const MCExpr *&Res, SMLoc &EndLoc) {
  // "sym wrt ..plt" and similar: attach a relocation specifier.
  if (getTok().isNot(AsmToken::Identifier) ||
      !getTok().getIdentifier().equals_insensitive("wrt"))
    return false;
  Lex();
  if (getTok().isNot(AsmToken::Identifier))
    return TokError("expected special symbol after `wrt'");
  StringRef Special = getTok().getIdentifier();
  SMLoc SpecLoc = getTok().getLoc();
  EndLoc = getTok().getEndLoc();
  Lex();
  std::string S = Special.lower();
  if (S == "..sym") {
    // ELF object output relocates it against the symbol itself, which
    // NASM's binding of global symbols would otherwise not do.
    uint16_t Sym = getTargetParser().getNasmSymSpecifier();
    const auto *Ref = dyn_cast<MCSymbolRefExpr>(Res);
    if (Sym && Ref && !Ref->getSpecifier() && Out.getAssemblerPtr() &&
        getContext().getObjectFileType() == MCContext::IsELF)
      Res = MCSymbolRefExpr::create(&Ref->getSymbol(), Sym, getContext(),
                                    Ref->getLoc());
    return false;
  }
  StringRef Name = StringSwitch<StringRef>(S)
                       .Case("..imagebase", "imgrel")
                       .Case("..plt", "plt")
                       .Case("..got", "got")
                       .Case("..gotpcrel", "gotpcrel")
                       .Case("..gotoff", "gotoff")
                       .Case("..gottpoff", "gottpoff")
                       .Case("..tlsie", "gottpoff")
                       .Case("..tpoff", "tpoff")
                       .Case("..tlvp", "tlvp")
                       .Default("");
  std::optional<uint32_t> Spec;
  if (!Name.empty())
    Spec = MAI.getSpecifierForName(Name);
  if (!Spec)
    return Error(SpecLoc, "`wrt " + Special +
                              "' is not supported for this output format");
  const auto *Ref = dyn_cast<MCSymbolRefExpr>(Res);
  if (!Ref || Ref->getSpecifier())
    return Error(SpecLoc, "`wrt' requires a plain symbol reference");
  Res = MCSymbolRefExpr::create(&Ref->getSymbol(), *Spec, getContext(),
                                Ref->getLoc());
  return false;
}

bool NasmParser::parsePrimaryExpr(const MCExpr *&Res, SMLoc &EndLoc,
                                  AsmTypeInfo *TypeInfo) {
  MCContext &C = getContext();
  const AsmToken &T = getTok();
  SMLoc Loc = T.getLoc();
  switch (T.getKind()) {
  case AsmToken::Integer:
    Res = MCConstantExpr::create(T.getAPIntVal().getZExtValue(), C);
    EndLoc = T.getEndLoc();
    Lex();
    return false;
  case AsmToken::String: {
    std::string S, Err;
    if (nasm::unquoteString(T.getString(), S, Err))
      return Error(Loc, Err);
    if (S.size() > 8)
      Warning(Loc, "character constant too long");
    Res = MCConstantExpr::create(nasm::charConstantValue(S), C);
    EndLoc = T.getEndLoc();
    Lex();
    return false;
  }
  case AsmToken::Dollar: {
    bool IsSectionStart = T.getString() == "$$";
    EndLoc = T.getEndLoc();
    Lex();
    if (InAbsolute) {
      Res = MCConstantExpr::create(IsSectionStart ? StrucStart : AbsCounter, C);
      return false;
    }
    if (checkForValidSection())
      return true;
    if (IsSectionStart) {
      MCSymbol *Begin = getStreamer().getCurrentSectionOnly()->getBeginSymbol();
      if (!Begin)
        return Error(Loc, "`$$' is not supported in this section");
      Res = MCSymbolRefExpr::create(Begin, C, Loc);
      return false;
    }
    Res = MCSymbolRefExpr::create(currentLocationSymbol(), C, Loc);
    return false;
  }
  case AsmToken::LParen:
    Lex();
    return parseParenExpression(Res, EndLoc);
  case AsmToken::LCurly: {
    // "{dfv=of,cf}": the default flags value of CCMPcc and CTESTcc, with OF,
    // SF, ZF and CF as bits 3 to 0 (PF is an alias for CF).
    Lex();
    if (getTok().isNot(AsmToken::Identifier) ||
        !getTok().getIdentifier().equals_insensitive("dfv"))
      return TokError("expected `dfv=' after `{' in an expression");
    Lex();
    if (parseToken(AsmToken::Equal, "expected `=' after `dfv'"))
      return true;
    uint64_t V = 0;
    while (getTok().is(AsmToken::Identifier)) {
      uint64_t F = StringSwitch<uint64_t>(getTok().getIdentifier().lower())
                       .Case("of", 8)
                       .Case("sf", 4)
                       .Case("zf", 2)
                       .Cases({"cf", "pf"}, 1)
                       .Default(0);
      if (!F)
        return TokError("invalid flag `" + getTok().getIdentifier() +
                        "' in {dfv=}");
      V |= F;
      Lex();
      if (getTok().isNot(AsmToken::Comma))
        break;
      Lex();
    }
    EndLoc = getTok().getEndLoc();
    if (parseToken(AsmToken::RCurly, "expected `}'"))
      return true;
    Res = MCConstantExpr::create(V, C);
    return false;
  }
  case AsmToken::Minus:
  case AsmToken::Plus:
  case AsmToken::Tilde:
  case AsmToken::Exclaim:
    return parseUnary(Res, EndLoc);
  case AsmToken::Real:
    return Error(Loc, "floating-point constant encountered in integer "
                      "expression");
  case AsmToken::Identifier: {
    StringRef Name = T.getIdentifier();
    std::string Special = canonicalSpecial(Name);
    if ((StringRef(Special).starts_with("__float") ||
         Special == "__bfloat16__") &&
        StringRef(Special).ends_with("__"))
      return parseFloatFunction(Special, Res, EndLoc);
    if ((Special == "__ilog2e__" || Special == "__ilog2w__" ||
         Special == "__ilog2f__" || Special == "__ilog2c__" ||
         Special == "__ilog2fw__" || Special == "__ilog2cw__") &&
        Lexer.peekTok().is(AsmToken::LParen))
      return parseIlog2Function(Special, Res, EndLoc);
    if (isUtfFunction(Special) && Lexer.peekTok().is(AsmToken::LParen)) {
      std::string Bytes;
      if (parseUtfFunction(Bytes))
        return true;
      EndLoc = getTok().getLoc();
      if (Bytes.size() > 8)
        Warning(Loc, "character constant too long");
      Res = MCConstantExpr::create(nasm::charConstantValue(Bytes), C);
      return false;
    }
    std::string Full = qualify(Name);
    EndLoc = T.getEndLoc();
    Lex();
    MCSymbol *Sym = C.getOrCreateSymbol(Full);
    // Substitute constants now so that instruction selection sees them.
    if (Sym->isVariable()) {
      int64_t V;
      if (Sym->getVariableValue()->evaluateAsAbsolute(
              V, getStreamer().getAssemblerPtr())) {
        Res = MCConstantExpr::create(V, C);
        return false;
      }
    }
    Res = MCSymbolRefExpr::create(Sym, C, Loc);
    return parseWrt(Res, EndLoc);
  }
  default:
    return Error(Loc, "expression expected");
  }
}

bool NasmParser::parseParenExpression(const MCExpr *&Res, SMLoc &EndLoc) {
  if (countExprOp(getTok().getLoc()) || parseExpression(Res, EndLoc))
    return true;
  EndLoc = getTok().getEndLoc();
  return parseToken(AsmToken::RParen, "expected `)' in expression");
}

bool NasmParser::parseAbsoluteExpression(int64_t &Res) {
  const MCExpr *E;
  SMLoc StartLoc = getTok().getLoc(), EndLoc;
  if (parseExpression(E, EndLoc))
    return true;
  if (!evaluateNow(E, Res))
    return Error(StartLoc, "expression must be a constant",
                 SMRange(StartLoc, EndLoc));
  return false;
}

//===----------------------------------------------------------------------===//
// Driver
//===----------------------------------------------------------------------===//

/// YASM's Win64 macros for structured exception handling: each emits the
/// prologue instruction and the bracketed directive that describes it.
static const char YasmWin64Macros[] = R"(%imacro proc_frame 1+.nolist
%1:
[proc_frame %1]
%endmacro
%imacro endproc_frame 0.nolist
[endproc_frame]
%endmacro
%imacro push_reg 1
push %1
[pushreg %1]
%endmacro
%imacro rex_push_reg 1
db 0x48
push %1
[pushreg %1]
%endmacro
%imacro push_eflags 0
pushfq
[allocstack 8]
%endmacro
%imacro rex_push_eflags 0
db 0x48
pushfq
[allocstack 8]
%endmacro
%imacro alloc_stack 1
sub rsp, %1
[allocstack %1]
%endmacro
%imacro save_reg 2
mov [rsp+%2], %1
[savereg %1 %2]
%endmacro
%imacro save_xmm128 2
movdqa [rsp+%2], %1
[savexmm128 %1 %2]
%endmacro
%imacro push_frame 0-1.nolist
[pushframe %1]
%endmacro
%imacro set_frame 1-2
%if %0==1
mov %1, rsp
%else
lea %1, [rsp+%2]
%endif
[setframe %1 %2]
%endmacro
%imacro end_prolog 0.nolist
[endprolog]
%endmacro
%imacro end_prologue 0.nolist
[endprolog]
%endmacro
)";

void NasmParser::definePredefinedMacros() {
  const Triple &TT = getContext().getTargetTriple();
  bool Is64 = TT.isArch64Bit();
  std::string Fmt;
  switch (Format) {
  case OF_COFF:
    Fmt = Is64 ? "win64" : "win32";
    break;
  case OF_ELF:
    Fmt = TT.isX32() ? "elfx32" : (Is64 ? "elf64" : "elf32");
    break;
  case OF_MachO:
    Fmt = Is64 ? "macho64" : "macho32";
    break;
  default:
    Fmt = "bin";
    break;
  }
  unsigned Bits = 32;
  if (Is64)
    Bits = 64;
  if (TT.getEnvironment() == Triple::CODE16)
    Bits = 16;
  if (!OutputFormat.empty())
    Fmt = OutputFormat;
  if (BinMode)
    Bits = 16;
  if (Yasm && !YasmObjFmt.empty())
    Fmt = YasmObjFmt;
  PP.define("__OUTPUT_FORMAT__", Fmt);
  CurBits = Bits;
  PP.define("__BITS__", std::to_string(Bits));
  PP.define("__SECT__", "[section .text]");
  if (Yasm) {
    // YASM 1.3.0 defines these instead of the __NASM_*__ macros, which
    // sources test to tell the two assemblers apart.
    PP.define("__YASM_MAJOR__", "1");
    PP.define("__YASM_MINOR__", "3");
    PP.define("__YASM_SUBMINOR__", "0");
    PP.define("__YASM_BUILD__", "0");
    PP.define("__YASM_VERSION_ID__", "001030000h");
    PP.define("__YASM_VER__", "\"1.3.0\"");
    PP.define("__YASM_OBJFMT__", Fmt);
    if (Format == OF_COFF && Is64)
      PP.addPrelude(YasmWin64Macros);
  } else {
    PP.define("__NASM_MAJOR__", "3");
    PP.define("__NASM_MINOR__", "2");
    PP.define("__NASM_SUBMINOR__", "0");
    PP.define("__NASM_PATCHLEVEL__", "0");
    PP.define("__NASM_VERSION_ID__", "0x03020000");
    PP.define("__NASM_VER__", "\"3.02\"");
  }
  defineFloatMacros();
  defineTimeMacros();
  // There is no listing file, so no listing options are active.
  PP.define("__LIST_OPTIONS__", "''");
  PP.define("__LIST_OPTIONS_DEFAULT__", "''");
  PP.define("__PASS__", "2");
  PP.define("__LLVM_NASM__", "1");
  // %ifdirective, %ifusable, %ifusing and %ifdef on functions work.
  PP.define("__NASM_HAS_IFDIRECTIVE__", "1");
  PP.define("__DEFAULT__", "abs,fs:abs,gs:abs,nobnd");
  for (const std::string &D : CommandLineDefines)
    PP.defineFromCommandLine(D);
  for (const std::string &U : CommandLineUndefines)
    PP.undefineFromCommandLine(U);
}

bool NasmParser::Run(bool NoInitialTextSection, bool NoFinalize) {
  PP.setYasm(Yasm);
  definePredefinedMacros();
  std::string Text;
  // Keep assembling after preprocessor errors to report more of them.
  bool PPFailed = PP.run(SrcMgr.getMainFileID(), Text, LineMap);
  if (PreprocessOnly) {
    // The incbin files are dependencies too (nasm -M lists them, yasm -M
    // does not), so load them as the assembler would.
    SmallVector<StringRef, 64> Lines;
    if (!Yasm)
      StringRef(Text).split(Lines, '\n');
    for (StringRef L : Lines) {
      L = L.ltrim();
      if (L.size() < 7 || !L.take_front(6).equals_insensitive("incbin") ||
          !isSpace(L[6]))
        continue;
      L = L.drop_front(6).ltrim();
      if (L.empty() || (L[0] != '"' && L[0] != '\'' && L[0] != '`'))
        continue;
      size_t End = L.find(L[0], 1);
      if (End == StringRef::npos)
        continue;
      StringRef File = L.slice(1, End);
      SmallVector<std::string, 4> Candidates{File.str()};
      for (const std::string &Dir : SrcMgr.getIncludeDirs()) {
        SmallString<256> P(Dir);
        sys::path::append(P, File);
        Candidates.push_back(std::string(P));
      }
      for (const std::string &C : Candidates)
        if (auto Buf = MemoryBuffer::getFile(C, /*IsText=*/false)) {
          SrcMgr.AddNewSourceBuffer(std::move(*Buf), SMLoc());
          break;
        }
    }
    if (PPOutputPath.empty() || PPOutputPath == "-") {
      outs() << Text;
      return PPFailed;
    }
    std::error_code EC;
    raw_fd_ostream OS(PPOutputPath, EC, sys::fs::OF_Text);
    if (EC) {
      errs() << "error: unable to open output file `" << PPOutputPath
             << "': " << EC.message() << "\n";
      return true;
    }
    OS << Text;
    return PPFailed;
  }
  StringRef MainName =
      SrcMgr.getMemoryBuffer(SrcMgr.getMainFileID())->getBufferIdentifier();
  PPBuffer = SrcMgr.AddNewSourceBuffer(
      MemoryBuffer::getMemBufferCopy(Text, MainName), SMLoc());
  Lexer.setBuffer(SrcMgr.getMemoryBuffer(PPBuffer)->getBuffer());

  if (!NoInitialTextSection) {
    // NASM starts in .text and creates no other section until it is used,
    // so do not let the COFF streamer create .data and .bss up front.
    if (Format == OF_COFF) {
      MCSection *Text = getContext().getObjectFileInfo()->getTextSection();
      Out.switchSection(Text);
      Text->ensureMinAlignment(Align(16));
    } else {
      Out.initSections(getTargetParser().getSTI());
    }
    // Flat binary output starts in the ".text" section.
    if (BinMode)
      getBinSection(".text").Sec = Out.getCurrentSectionOnly();
  }

  // Flat binary output starts in 16-bit mode; the target's .code16 reads
  // the first token as the end of its statement would.
  if (BinMode)
    getTargetParser().parseDirective(AsmToken(AsmToken::Identifier, ".code16"));
  else
    Lex();
  HadError = PPFailed;
  getTargetParser().onBeginOfFile();

  while (Lexer.isNot(AsmToken::Eof)) {
    SMLoc Start = getTok().getLoc();
    bool HasError = parseStatement();
    if (HasError && !hasPendingError() && Lexer.getTok().is(AsmToken::Error))
      Lex();
    printPendingErrors();
    // A statement that fails on its first token has consumed nothing, even
    // though the lexer last saw an end of line; skip the line.
    if (HasError &&
        (!getLexer().justConsumedEOL() || getTok().getLoc() == Start))
      eatToEndOfStatement();
  }

  getTargetParser().onEndOfFile();
  printPendingErrors();

  if (InStruc)
    printError(StrucLoc, "`struc' without matching `endstruc'");
  if (IStruc)
    printError(IStruc->Loc, "`istruc' without matching `iend'");

  // NASM's errors that only its final pass gives leave it the layout, which
  // can add the errors of the relaxed branches.
  bool LayoutAnyway = HoldDiags && !PPFailed && !InStruc && !IStruc &&
                      NumErrors == NumFinalPassErrors &&
                      !getContext().hadError();
  if ((!HadError || LayoutAnyway) && !NoFinalize) {
    InLayout = true;
    if (auto *TS = Out.getTargetStreamer())
      TS->emitConstantPools();
    if (BinMode)
      emitBinDescription();
    // Layout diagnostics (fixup ranges and the like) point into the
    // preprocessed text too; send them through the line map while finishing.
    MCContext &C = getContext();
    C.setDiagnosticHandler(
        [this](const SMDiagnostic &D, bool, const SourceMgr &,
               std::vector<const MDNode *> &) { DiagHandler(D, this); });
    Out.finish(Lexer.getLoc());
    C.setDiagnosticHandler(
        [](const SMDiagnostic &D, bool, const SourceMgr &,
           std::vector<const MDNode *> &) { D.print(nullptr, errs()); });
    InLayout = false;
  }
  flushHeldDiags();
  return HadError || getContext().hadError();
}

// Gives the held diagnostics, each from the layout before the first
// diagnostic of the parse that comes after it in the source.
void NasmParser::flushHeldDiags() {
  HoldDiags = false;
  std::vector<HeldDiag> Late, Out;
  for (HeldDiag &H : HeldDiags)
    if (H.Late)
      Late.push_back(std::move(H));
  llvm::stable_sort(
      Late, [](const HeldDiag &A, const HeldDiag &B) { return A.Key < B.Key; });
  auto L = Late.begin();
  for (HeldDiag &H : HeldDiags) {
    if (H.Late)
      continue;
    for (; L != Late.end() && L->Key < H.Key; ++L)
      Out.push_back(std::move(*L));
    Out.push_back(std::move(H));
  }
  for (; L != Late.end(); ++L)
    Out.push_back(std::move(*L));
  HeldDiags.clear();
  for (HeldDiag &H : Out) {
    if (SavedDiagHandler)
      SavedDiagHandler(H.D, SavedDiagContext);
    else
      H.D.print(nullptr, errs());
  }
}

//===----------------------------------------------------------------------===//
// Statements
//===----------------------------------------------------------------------===//

bool NasmParser::parseStatement() {
  LineStartSym = nullptr;
  Bracketed = false;
  const AsmToken &T = getTok();
  if (T.is(AsmToken::EndOfStatement)) {
    Lex();
    return false;
  }
  if (T.is(AsmToken::Eof))
    return false;

  // Place a label for '$' at the start of statements that use it.
  {
    const char *P = T.getLoc().getPointer();
    StringRef Rest(P, strcspn(P, "\n"));
    if (!InAbsolute && Rest.contains('$') && getStreamer().getCurrentFragment())
      currentLocationSymbol();
  }

  if (T.is(AsmToken::LBrac))
    return parseBracketDirective();

  if (T.is(AsmToken::Identifier)) {
    StringRef Name = T.getIdentifier();
    std::string L = Name.lower();
    SMLoc Loc = T.getLoc();
    AsmToken Next = Lexer.peekTok();

    if (Next.is(AsmToken::Colon) && !isSegmentRegister(L)) {
      Lex(); // Label.
      Lex(); // ':'
      if (getTok().is(AsmToken::Identifier) &&
          getTok().getIdentifier().equals_insensitive("equ"))
        return parseEqu(Name, Loc);
      if (defineLabel(Name, Loc))
        return true;
      return parseStatementBody();
    }
    if (isDirectiveName(L)) {
      Lex();
      return parseDirective(L, Loc);
    }
    if (!isPseudoOp(L) && Next.is(AsmToken::Identifier) &&
        isPseudoOp(Next.getIdentifier().lower())) {
      Lex(); // Label without a colon.
      if (getTok().getIdentifier().equals_insensitive("equ"))
        return parseEqu(Name, Loc);
      if (defineLabel(Name, Loc))
        return true;
      return parseStatementBody();
    }
  }
  return parseStatementBody();
}

bool NasmParser::parseStatementBody() {
  const AsmToken &T = getTok();
  if (T.is(AsmToken::EndOfStatement)) {
    Lex();
    return false;
  }
  // "{nf} add rax, rbx" and the other pseudo prefixes in braces.
  if (T.is(AsmToken::LCurly))
    return parseInstructionStatement();
  if (T.isNot(AsmToken::Identifier))
    return TokError("label or instruction expected at start of line");
  std::string L = T.getIdentifier().lower();
  SMLoc Loc = T.getLoc();
  if (unsigned Size = dataSize(L)) {
    Lex();
    return parseData(Size, Loc);
  }
  if (unsigned Size = reserveSize(L)) {
    Lex();
    return parseReserve(Size, Loc);
  }
  if (L == "times") {
    Lex();
    return parseTimes(Loc);
  }
  if (L == "incbin") {
    Lex();
    return parseIncbin(Loc);
  }
  if (L == "equ")
    return TokError("`equ' without a preceding label");
  if (isDirectiveName(L)) {
    Lex();
    return parseDirective(L, Loc);
  }
  if (L == "build_version" && Format == OF_MachO) {
    Lex();
    if (parseBuildVersion())
      return true;
    return endDirective();
  }
  return parseInstructionStatement();
}

bool NasmParser::parseInstructionStatement() {
  const AsmToken ID = getTok();
  SMLoc IDLoc = ID.getLoc();
  if (InAbsolute)
    return Error(IDLoc, "attempt to assemble code in [ABSOLUTE] space");
  if (checkForValidSection())
    return true;
  std::string Opcode =
      ID.is(AsmToken::LCurly) ? std::string("{") : ID.getIdentifier().lower();
  Lex();
  // NASM's branch hints {pt} and {pn} are prefixes of the segment slot.
  uint8_t HintByte = 0;
  if (Opcode == "{" && !Yasm && getTok().is(AsmToken::Identifier) &&
      getLexer().peekTok().is(AsmToken::RCurly)) {
    std::string Hint = getTok().getIdentifier().lower();
    if (Hint == "pt" || Hint == "pn") {
      HintByte = Hint == "pt" ? 0x3e : 0x2e;
      Opcode = "{" + Hint + "}";
      Lex();
      Lex();
    }
  }
  // Instruction prefixes, in any order. The bytes are kept for the target,
  // which merges them with the instruction's own prefixes.
  uint8_t PrefixByte = StringSwitch<uint8_t>(Opcode)
                           .Case("lock", 0xf0)
                           .Cases({"rep", "repe", "repz"}, 0xf3)
                           .Cases({"repne", "repnz"}, 0xf2)
                           .Cases({"xacquire", "bnd"}, 0xf2)
                           .Case("xrelease", 0xf3)
                           .Case("es", 0x26)
                           .Case("cs", 0x2e)
                           .Case("ss", 0x36)
                           .Case("ds", 0x3e)
                           .Case("fs", 0x64)
                           .Case("gs", 0x65)
                           .Default(HintByte);
  bool SizePrefix = Opcode.size() == 3 && (Opcode[0] == 'o' || Opcode[0] == 'a') &&
                    (Opcode.substr(1) == "16" || Opcode.substr(1) == "32" ||
                     Opcode.substr(1) == "64");
  bool NoBndPrefix = Opcode == "nobnd";
  if (PrefixByte || SizePrefix || NoBndPrefix) {
    PrefixSlot Slot = SizePrefix ? (Opcode[0] == 'o' ? SlotOSize : SlotASize)
                      : PrefixByte == 0xf0 ? SlotLock
                      : PrefixByte == 0xf2 || PrefixByte == 0xf3 || NoBndPrefix
                          ? SlotRep
                          : SlotSeg;
    std::string &Prev = PendingSlot[Slot];
    // YASM mode keeps the earlier behavior outside the REP slot.
    if (!Prev.empty() && Prev != Opcode && (Slot == SlotRep || !Yasm)) {
      if (Yasm) {
        clearPendingPrefixes();
        return Error(IDLoc, "instruction has conflicting prefixes");
      }
      // NASM goes on with the later prefix in the slot, so the checks of
      // the instruction still apply.
      printError(IDLoc, "instruction has conflicting prefixes");
      llvm::erase_if(PendingPrefixBytes, [&](uint8_t B) {
        switch (Slot) {
        case SlotLock:
          return B == 0xf0;
        case SlotRep:
          return B == 0xf2 || B == 0xf3;
        case SlotSeg:
          return B == 0x26 || B == 0x2e || B == 0x36 || B == 0x3e ||
                 B == 0x64 || B == 0x65;
        default:
          return false;
        }
      });
      if (Slot == SlotRep)
        PendingBnd = PendingNoBnd = false;
      if (Slot == SlotOSize)
        PendingOpSize = 0;
      if (Slot == SlotASize)
        PendingAddrPrefix = PendingBadA16 = false;
      Prev.clear();
    }
    if (!Prev.empty() && !Yasm)
      Warning(IDLoc, "instruction has redundant prefixes");
    Prev = Opcode;
    PendingBnd |= Opcode == "bnd";
    PendingNoBnd |= NoBndPrefix;
    if (NoBndPrefix) {
      // No byte: it only keeps DEFAULT BND off this instruction.
    } else if (PrefixByte) {
      PendingPrefixBytes.push_back(PrefixByte);
    } else {
      unsigned Size = std::stoi(Opcode.substr(1));
      // O64 outside 64-bit mode is refused by the target with the
      // instruction, as NASM does.
      if (Size == 64 && CurBits != 64 && Yasm) {
        clearPendingPrefixes();
        return Error(IDLoc, "`" + Opcode + "' is only valid in 64-bit mode");
      }
      if (Opcode[0] == 'a' && !Yasm)
        PendingAddrWritten = Size;
      if (Size == 64 && CurBits != 64 && Opcode[0] == 'a') {
        PendingBadA64 = true;
      } else if (Opcode[0] == 'o') {
        PendingOpSize = Size;
      } else if (CurBits == 64 && Size == 16 && !Yasm) {
        // Checked with the instruction, as NASM does.
        PendingBadA16 = true;
      } else if (Size != 64 && Size != CurBits) {
        if (CurBits == 64 && Size == 16) {
          clearPendingPrefixes();
          return Error(IDLoc, "16-bit addressing is not available in 64-bit "
                              "mode");
        }
        // A memory operand with registers of that size already gets the
        // prefix from the encoder; emit it only for implicit operands.
        PendingAddrPrefix = true;
      }
    }
    if (getTok().is(AsmToken::EndOfStatement)) {
      // Prefixes alone on their line are emitted there, as NASM does; BND
      // needs a branch.
      if (PendingBnd || PendingNoBnd) {
        bool No = PendingNoBnd;
        clearPendingPrefixes();
        Error(IDLoc,
              No ? "nobnd prefix is not allowed" : "bnd prefix is not allowed");
        Lex();
        return false;
      }
      // NASM checks such a line as an instruction without operands.
      if (!Yasm && PendingOpSize == 64 && CurBits != 64) {
        clearPendingPrefixes();
        Error(IDLoc, "invalid operands in " + Twine(CurBits) + "-bit mode");
        Lex();
        return false;
      }
      if (!Yasm && (PendingBadA64 || PendingBadA16)) {
        bool Lock = !PendingSlot[SlotLock].empty();
        bool A16 = PendingBadA16;
        clearPendingPrefixes();
        printError(IDLoc, "impossible combination of address sizes");
        if (Lock)
          Warning(IDLoc, "instruction is not lockable");
        Error(IDLoc,
              A16 ? "16-bit addressing is not supported in 64-bit mode"
                  : "64-bit addressing is only supported in 64-bit mode");
        Lex();
        return false;
      }
      if (!Yasm) {
        if (!PendingSlot[SlotLock].empty())
          Warning(IDLoc, "instruction is not lockable");
        StringRef Rep = PendingSlot[SlotRep];
        if (Rep == "xacquire" || Rep == "xrelease")
          Warning(IDLoc, Rep + " invalid with this instruction");
        StringRef Seg = PendingSlot[SlotSeg];
        if (Seg == "{pt}" || Seg == "{pn}") {
          Warning(IDLoc, "invalid branch hint prefix dropped");
          llvm::erase(PendingPrefixBytes, Seg == "{pt}" ? 0x3e : 0x2e);
        } else if (CurBits == 64 &&
                   (Seg == "es" || Seg == "cs" || Seg == "ss" || Seg == "ds")) {
          Warning(IDLoc, Seg + " segment override will be ignored in 64-bit "
                               "mode");
        }
      }
      if (PendingAddrPrefix)
        PendingPrefixBytes.push_back(0x67);
      if (PendingOpSize && PendingOpSize != 64 &&
          (PendingOpSize == 16) != (CurBits == 16))
        PendingPrefixBytes.push_back(0x66);
      static const uint8_t Order[] = {0x26, 0x2e, 0x36, 0x3e, 0x64, 0x65,
                                      0x67, 0xf0, 0x66, 0xf2, 0xf3};
      for (uint8_t O : Order)
        if (llvm::is_contained(PendingPrefixBytes, O))
          Out.emitIntValue(O, 1);
      if (PendingOpSize == 64)
        Out.emitIntValue(0x48, 1);
      clearPendingPrefixes();
      Lex();
      return false;
    }
    if (getTok().isNot(AsmToken::Identifier) &&
        (Yasm || getTok().isNot(AsmToken::LCurly))) {
      clearPendingPrefixes();
      return TokError("instruction expected after prefix");
    }
    return parseInstructionStatement();
  }
  SmallVector<AsmRewrite, 4> Rewrites;
  ParseInstructionInfo IInfo(&Rewrites);
  SmallVector<std::unique_ptr<MCParsedAsmOperand>, 8> Operands;
  bool ParseError =
      getTargetParser().parseInstruction(IInfo, Opcode, ID, Operands);
  if (getShowParsedOperands()) {
    SmallString<256> Str;
    raw_svector_ostream OS(Str);
    OS << "parsed instruction: [";
    for (unsigned I = 0; I != Operands.size(); ++I) {
      if (I != 0)
        OS << ", ";
      Operands[I]->print(OS, MAI);
    }
    OS << "]";
    printMessage(IDLoc, SourceMgr::DK_Note, OS.str());
  }
  if (ParseError || hasPendingError()) {
    clearPendingPrefixes();
    return true;
  }
  if (PendingAddrPrefix) {
    // No memory operand took the prefix (for example a string instruction
    // with implicit operands), so it goes with the other prefixes.
    PendingAddrPrefix = false;
    PendingPrefixBytes.push_back(0x67);
  }
  uint64_t ErrorInfo;
  unsigned Opc = 0;
  bool MatchError = getTargetParser().matchAndEmitInstruction(
      IDLoc, Opc, Operands, Out, ErrorInfo, false);
  clearPendingPrefixes();
  if (MatchError)
    return true;
  // A prefix such as "lock" or a segment override parsed as a separate
  // instruction leaves the rest of the line for the next one.
  if (!Lexer.justConsumedEOL() && getTok().is(AsmToken::Identifier))
    return parseInstructionStatement();
  return false;
}

bool NasmParser::parseBracketDirective() {
  Lex(); // '['
  if (getTok().isNot(AsmToken::Identifier))
    return TokError("expected directive name after `['");
  std::string L = getTok().getIdentifier().lower();
  SMLoc Loc = getTok().getLoc();
  Lex();
  Bracketed = true;
  if (L == "pragma")
    return parsePragma();
  if (L == "dollarhex") {
    // Switch the lexer now, before the next line is read.
    std::string V = getTok().is(AsmToken::Identifier)
                        ? getTok().getIdentifier().lower()
                        : std::string();
    if (V != "on" && V != "off")
      return TokError("expected `on' or `off'");
    Lexer.setNasmDollarHex(V == "on");
    Lex();
    return endDirective();
  }
  if (Yasm && Format == OF_COFF &&
      getContext().getTargetTriple().isArch64Bit() &&
      StringSwitch<bool>(L)
          .Cases({"proc_frame", "endproc_frame", "pushreg", "setframe"}, true)
          .Cases({"allocstack", "savereg", "savexmm128", "pushframe"}, true)
          .Case("endprolog", true)
          .Default(false))
    return parseYasmSehDirective(L, Loc);
  if (!isDirectiveName(L)) {
    // Unknown primitive directives are ignored, as NASM does for output
    // formats that do not understand them.
    Warning(Loc, "unrecognized directive [" + L + "] ignored");
    while (getTok().isNot(AsmToken::RBrac) &&
           getTok().isNot(AsmToken::EndOfStatement))
      Lex();
    return endDirective();
  }
  return parseDirective(L, Loc);
}

/// YASM's Win64 SEH directives, mapped to the .seh_* operations:
///   [proc_frame name [handler]]  [endproc_frame]  [endprolog]
///   [pushreg reg]  [setframe reg off]  [allocstack size]
///   [savereg reg off]  [savexmm128 xmmreg off]  [pushframe [code]]
/// Operands may be separated by a comma or by spaces.
bool NasmParser::parseYasmSehDirective(StringRef L, SMLoc Loc) {
  MCStreamer &S = getStreamer();
  auto OptComma = [&] {
    if (getTok().is(AsmToken::Comma))
      Lex();
  };
  auto Reg = [&](MCRegister &R, bool Xmm) {
    SMLoc RLoc = getTok().getLoc(), E;
    if (getTargetParser().parseRegister(R, RLoc, E))
      return Error(RLoc, "expected a register");
    std::string N = StringRef(getContext().getRegisterInfo()->getName(R)).lower();
    bool Ok = Xmm ? StringRef(N).starts_with("xmm")
                  : StringSwitch<bool>(N)
                        .Cases({"rax", "rcx", "rdx", "rbx", "rsp", "rbp"}, true)
                        .Cases({"rsi", "rdi", "r8", "r9", "r10", "r11"}, true)
                        .Cases({"r12", "r13", "r14", "r15"}, true)
                        .Default(false);
    if (!Ok)
      return Error(RLoc, Xmm ? "expected an XMM register"
                             : "expected a 64-bit general-purpose register");
    return false;
  };
  auto Value = [&](int64_t &V) {
    OptComma();
    SMLoc VLoc = getTok().getLoc();
    if (parseAbsoluteExpression(V))
      return true;
    if (V < 0)
      return Error(VLoc, "value must not be negative");
    return false;
  };

  if (L == "proc_frame") {
    StringRef Name;
    if (getTok().isNot(AsmToken::Identifier) || parseIdentifier(Name))
      return TokError("expected procedure name");
    MCSymbol *Sym = getContext().getOrCreateSymbol(qualify(Name));
    S.emitWinCFIStartProc(Sym, Loc);
    OptComma();
    if (!isEndOfDirective() && getTok().isNot(AsmToken::RBrac)) {
      StringRef H;
      if (getTok().isNot(AsmToken::Identifier) || parseIdentifier(H))
        return TokError("expected exception handler name");
      S.emitWinEHHandler(getContext().getOrCreateSymbol(qualify(H)),
                         /*Unwind=*/false, /*Except=*/true, Loc);
    }
    return endDirective();
  }
  if (L == "endproc_frame") {
    S.emitWinCFIEndProc(Loc);
    return endDirective();
  }
  if (L == "endprolog") {
    S.emitWinCFIEndProlog(Loc);
    return endDirective();
  }
  if (L == "pushframe") {
    bool Code = false;
    if (getTok().is(AsmToken::Identifier) &&
        getTok().getIdentifier().equals_insensitive("code")) {
      Code = true;
      Lex();
    } else if (!isEndOfDirective() && getTok().isNot(AsmToken::RBrac)) {
      return TokError("expected `code'");
    }
    S.emitWinCFIPushFrame(Code, Loc);
    return endDirective();
  }
  if (L == "allocstack") {
    int64_t V;
    SMLoc VLoc = getTok().getLoc();
    if (Value(V))
      return true;
    if (V == 0)
      return Error(VLoc, "stack allocation size must be non-zero");
    S.emitWinCFIAllocStack(V, Loc);
    return endDirective();
  }
  MCRegister R;
  if (Reg(R, L == "savexmm128"))
    return true;
  if (L == "pushreg") {
    S.emitWinCFIPushReg(R, Loc);
    return endDirective();
  }
  int64_t V = 0;
  // set_frame with one operand leaves the offset out: it is zero.
  bool NoOffset = L == "setframe" &&
                  (isEndOfDirective() || getTok().is(AsmToken::RBrac));
  if (!NoOffset && Value(V))
    return true;
  if (L == "setframe")
    S.emitWinCFISetFrame(R, V, Loc);
  else if (L == "savereg")
    S.emitWinCFISaveReg(R, V, Loc);
  else
    S.emitWinCFISaveXMM(R, V, Loc);
  return endDirective();
}

bool NasmParser::parseDirective(StringRef L, SMLoc Loc) {
  if (L == "section" || L == "segment")
    return parseSection(Loc);
  if (L == "global" || L == "extern" || L == "static")
    return parseGlobal(L);
  if (L == "common")
    return parseCommon();
  if (L == "bits") {
    int64_t Bits;
    SMLoc BLoc = getTok().getLoc();
    if (parseAbsoluteExpression(Bits))
      return true;
    if (Bits != 16 && Bits != 32 && Bits != 64)
      return Error(BLoc, "`bits' must be 16, 32 or 64");
    return parseBits(Bits, Loc);
  }
  if (L == "use16" || L == "use32" || L == "use64")
    return parseBits(L == "use16" ? 16 : (L == "use32" ? 32 : 64), Loc);
  if (L == "default") {
    while (!isEndOfDirective()) {
      if (getTok().isNot(AsmToken::Identifier))
        return TokError("expected `rel' or `abs'");
      std::string Mode = getTok().getIdentifier().lower();
      // "fs:rel" and "gs:abs" set the defaults for those overrides.
      bool *Target = &DefaultRel;
      if ((Mode == "fs" || Mode == "gs") &&
          Lexer.peekTok().is(AsmToken::Colon)) {
        Target = Mode == "fs" ? &FSRel : &GSRel;
        Lex();
        Lex();
        if (getTok().isNot(AsmToken::Identifier))
          return TokError("expected `rel' or `abs'");
        Mode = getTok().getIdentifier().lower();
        if (Mode != "rel" && Mode != "abs")
          return TokError("expected `rel' or `abs'");
      }
      if (Mode == "rel" || Mode == "abs") {
        *Target = Mode == "rel";
        DefaultSet |= Target == &DefaultRel;
      } else if (Mode == "bnd" || Mode == "nobnd") {
        DefaultBnd = Mode == "bnd";
      } else {
        return TokError("unknown `default' mode `" + Mode + "'");
      }
      Lex();
      if (getTok().is(AsmToken::Comma))
        Lex();
    }
    return endDirective();
  }
  if (L == "float") {
    if (parseFloatDirective())
      return true;
    return endDirective();
  }
  if (L == "map" && BinMode) {
    const char *B = getTok().getLoc().getPointer();
    while (!isEndOfDirective())
      Lex();
    StringRef Args = StringRef(B, getTok().getLoc().getPointer() - B).trim();
    if (Bracketed)
      Args = Args.rtrim("]").rtrim();
    BinMaps.push_back(Args.str());
    return endDirective();
  }
  if (L == "cpu" || L == "warning" || L == "list" || L == "map" ||
      L == "group" || L == "required" || L == "uppercase") {
    while (!isEndOfDirective() && getTok().isNot(AsmToken::EndOfStatement))
      Lex();
    return endDirective();
  }
  if (L == "align" || L == "alignb")
    return parseAlign(L == "alignb", Loc);
  if (L == "sectalign") {
    if (getTok().is(AsmToken::Identifier)) {
      std::string V = getTok().getIdentifier().lower();
      if (V == "on" || V == "off")
        SectAlignUpdates = V == "on";
      Lex();
      return endDirective();
    }
    int64_t A;
    if (parseAbsoluteExpression(A))
      return true;
    if (A <= 0 || !isPowerOf2_64(A))
      return Error(Loc, "`sectalign' requires a power of two");
    if (!InAbsolute && !checkForValidSection())
      getStreamer().getCurrentSectionOnly()->ensureMinAlignment(Align(A));
    if (!InAbsolute)
      binSectAlign(A);
    return endDirective();
  }
  if (L == "org") {
    if (!BinMode)
      return Error(Loc, "`org' is only supported in the flat binary output "
                        "format");
    int64_t V;
    if (parseAbsoluteExpression(V))
      return true;
    if (BinOrigin && *BinOrigin != uint64_t(V))
      return Error(Loc, "program origin redefined");
    BinOrigin = V;
    return endDirective();
  }
  if (L == "absolute")
    return parseAbsolute(Loc);
  if (L == "struc")
    return parseStruc(Loc);
  if (L == "endstruc")
    return parseEndStruc(Loc);
  if (L == "istruc")
    return parseIStruc(Loc);
  if (L == "at")
    return parseAt(Loc);
  if (L == "iend")
    return parseIEnd(Loc);
  return Error(Loc, "unknown directive `" + L + "'");
}

bool NasmParser::parseEqu(StringRef Name, SMLoc Loc) {
  Lex(); // 'equ'
  const MCExpr *E;
  SMLoc EndLoc;
  if (parseExpression(E, EndLoc) || parseEOL())
    return true;
  std::string Full = qualify(Name);
  MCSymbol *Sym = getContext().getOrCreateSymbol(Full);
  int64_t V;
  if (evaluateNow(E, V))
    E = MCConstantExpr::create(V, getContext());
  if (Sym->isDefined() || Sym->isVariable()) {
    int64_t Old;
    if (Sym->isVariable() && isa<MCConstantExpr>(E) &&
        Sym->getVariableValue()->evaluateAsAbsolute(Old) &&
        Old == cast<MCConstantExpr>(E)->getValue())
      return false;
    return Error(Loc, "symbol `" + Full + "' redefined");
  }
  Out.emitAssignment(Sym, E);
  return false;
}

bool NasmParser::emitDataBytes(StringRef Bytes, unsigned Size) {
  if (InAbsolute)
    return TokError("attempt to initialize memory in [ABSOLUTE] space");
  Out.emitBytes(Bytes);
  // An empty string emits nothing, as in NASM.
  if (unsigned Rem = Bytes.size() % Size)
    Out.emitZeros(Size - Rem);
  return false;
}

bool NasmParser::parseDataItem(unsigned Size) {
  // A size keyword sets the size of this item: "dw qword 1" is 8 bytes.
  if (getTok().is(AsmToken::Identifier)) {
    unsigned S = StringSwitch<unsigned>(getTok().getIdentifier().lower())
                     .Case("byte", 1)
                     .Case("word", 2)
                     .Case("dword", 4)
                     .Case("qword", 8)
                     .Case("tword", 10)
                     .Case("oword", 16)
                     .Case("yword", 32)
                     .Case("zword", 64)
                     .Default(0);
    if (S) {
      Lex();
      Size = S;
    }
  }
  const AsmToken &T = getTok();
  SMLoc Loc = T.getLoc();
  // A string standing alone is a sequence of bytes.
  if (T.is(AsmToken::String)) {
    AsmToken Next = Lexer.peekTok();
    if (Next.is(AsmToken::Comma) || Next.is(AsmToken::EndOfStatement) ||
        Next.is(AsmToken::RParen)) {
      std::string S, Err;
      if (nasm::unquoteString(T.getString(), S, Err))
        return Error(Loc, Err);
      Lex();
      return emitDataBytes(S, Size);
    }
  }
  if (T.is(AsmToken::Identifier) &&
      isUtfFunction(canonicalSpecial(T.getIdentifier())) &&
      Lexer.peekTok().is(AsmToken::LParen)) {
    std::string Bytes;
    if (parseUtfFunction(Bytes))
      return true;
    return emitDataBytes(Bytes, Size);
  }
  if (T.is(AsmToken::Question)) {
    Lex();
    // Uninitialized data only reserves space in absolute and struc space.
    if (InAbsolute)
      AbsCounter += Size;
    else
      Out.emitZeros(Size);
    return false;
  }
  // Floating-point constant.
  auto IsSpecialFloat = [&](const AsmToken &Tok) {
    if (!Tok.is(AsmToken::Identifier))
      return false;
    std::string N = canonicalSpecial(Tok.getIdentifier());
    return N == "__infinity__" || N == "__nan__" || N == "__qnan__" ||
           N == "__snan__";
  };
  bool IsFloat = T.is(AsmToken::Real) || IsSpecialFloat(T);
  if (T.is(AsmToken::Minus) || T.is(AsmToken::Plus)) {
    AsmToken Next = Lexer.peekTok();
    IsFloat = Next.is(AsmToken::Real) || IsSpecialFloat(Next);
  }
  if (IsFloat) {
    APInt Bits;
    if (parseFloatConstant(Size, Bits))
      return true;
    SmallString<64> Bytes;
    for (unsigned I = 0; I < Size; ++I)
      Bytes.push_back(char(Bits.extractBitsAsZExtValue(8, I * 8)));
    Out.emitBytes(Bytes);
    return false;
  }

  const MCExpr *E;
  SMLoc EndLoc;
  if (parseExpression(E, EndLoc))
    return true;

  // "N dup (items)" repeats the items.
  if (getTok().is(AsmToken::Identifier) &&
      getTok().getIdentifier().equals_insensitive("dup")) {
    int64_t Count;
    if (!evaluateNow(E, Count) || Count < 0)
      return Error(Loc, "`dup' count must be a non-negative constant");
    Lex();
    if (parseToken(AsmToken::LParen, "expected `(' after `dup'"))
      return true;
    const char *Body = getTok().getLoc().getPointer();
    for (int64_t I = 0; I < std::max<int64_t>(Count, 1); ++I) {
      if (I > 0)
        jumpTo(Body);
      while (true) {
        if (Count == 0) {
          // Skip the items without emitting them.
          int Depth = 1;
          while (Depth && getTok().isNot(AsmToken::EndOfStatement)) {
            if (getTok().is(AsmToken::LParen))
              ++Depth;
            else if (getTok().is(AsmToken::RParen))
              --Depth;
            if (Depth)
              Lex();
          }
          break;
        }
        if (parseDataItem(Size))
          return true;
        if (getTok().is(AsmToken::Comma)) {
          Lex();
          continue;
        }
        break;
      }
    }
    return parseToken(AsmToken::RParen, "expected `)' after `dup' items");
  }

  if (InAbsolute)
    return Error(Loc, "attempt to initialize memory in [ABSOLUTE] space");
  if (Size <= 8) {
    // NASM warns about a constant that does not fit and keeps its low bytes.
    int64_t V;
    if (Size < 8 && E->evaluateAsAbsolute(V)) {
      uint64_t Max = (uint64_t(1) << (Size * 8)) - 1;
      if (V > int64_t(Max) || V < -int64_t(Max))
        Warning(Loc, Twine(Size == 1   ? "byte"
                           : Size == 2 ? "word"
                                       : "dword") +
                         " exceeds bounds");
      E = MCConstantExpr::create(int64_t(uint64_t(V) & Max), getContext());
    }
    Out.emitValue(E, Size, Loc);
    return false;
  }
  return Error(Loc, "integer supplied as " + Twine(Size * 8) + "-bit data");
}

bool NasmParser::parseData(unsigned Size, SMLoc Loc) {
  if (!InAbsolute && checkForValidSection())
    return true;
  if (getTok().is(AsmToken::EndOfStatement))
    return Warning(Loc, "no operand for data declaration"), parseEOL();
  while (true) {
    if (parseDataItem(Size))
      return true;
    if (getTok().isNot(AsmToken::Comma))
      break;
    Lex();
  }
  return parseEOL();
}

bool NasmParser::parseReserve(unsigned Size, SMLoc Loc) {
  const MCExpr *E;
  SMLoc EndLoc;
  if (parseExpression(E, EndLoc) || parseEOL())
    return true;
  int64_t Count;
  bool Abs = evaluateNow(E, Count);
  if (Abs && Count < 0)
    return Error(Loc, "negative reserve count");
  if (InAbsolute) {
    if (!Abs)
      return Error(Loc, "reserve count in [ABSOLUTE] space must be a "
                        "constant");
    AbsCounter += Count * Size;
    return false;
  }
  if (checkForValidSection())
    return true;
  MCSection *Sec = getStreamer().getCurrentSectionOnly();
  if (!Sec->isBssSection())
    Warning(Loc, "uninitialized space declared in non-BSS section `" +
                     Sec->getName() + "': zeroing");
  if (Abs) {
    Out.emitZeros(Count * Size);
    return false;
  }
  const MCExpr *Bytes = MCBinaryExpr::createMul(
      E, MCConstantExpr::create(Size, getContext()), getContext());
  Out.emitFill(*Bytes, 0, Loc);
  return false;
}

bool NasmParser::parseTimes(SMLoc Loc) {
  const MCExpr *CountE;
  SMLoc EndLoc;
  if (parseExpression(CountE, EndLoc))
    return true;
  // The count is a signed 32-bit value: x86inc.asm relies on
  // "((a-$)>>31)+1" wrapping to 0 when a is before $.
  {
    MCContext &C = getContext();
    auto K = [&](int64_t V) { return MCConstantExpr::create(V, C); };
    CountE = MCBinaryExpr::createSub(
        MCBinaryExpr::createXor(
            MCBinaryExpr::createAnd(CountE, K(0xffffffff), C), K(0x80000000),
            C),
        K(0x80000000), C);
  }
  int64_t Count;
  if (evaluateNow(CountE, Count)) {
    if (Count < 0)
      return Error(Loc, "TIMES value " + Twine(Count) + " is negative");
    if (Count == 0) {
      eatToEndOfStatement();
      return false;
    }
    const char *Body = getTok().getLoc().getPointer();
    for (int64_t I = 0; I < Count; ++I) {
      // "$" stays at the start of the statement in every repetition.
      if (I > 0)
        jumpTo(Body);
      if (parseStatementBody())
        return true;
    }
    return false;
  }
  // A count known only after layout ("times 510-($-$$) db 0") is supported
  // for a single constant data item.
  if (InAbsolute)
    return Error(Loc, "non-constant argument supplied to `times'");
  if (getTok().is(AsmToken::Identifier)) {
    std::string L = getTok().getIdentifier().lower();
    unsigned Size = dataSize(L) ? dataSize(L) : reserveSize(L);
    // A lone one-byte prefix or instruction, as in x86inc.asm's
    // "times ((last_branch_adr-$)>>31)+1 rep".
    int OneByte = StringSwitch<int>(L)
                      .Cases({"rep", "repe", "repz", "xrelease"}, 0xf3)
                      .Cases({"repne", "repnz", "xacquire", "bnd"}, 0xf2)
                      .Case("lock", 0xf0)
                      .Case("nop", 0x90)
                      .Cases({"int3", "int03"}, 0xcc)
                      .Default(-1);
    if (OneByte >= 0 && Lexer.peekTok().is(AsmToken::EndOfStatement)) {
      Lex();
      if (checkForValidSection())
        return true;
      Out.emitFill(*CountE, 1, OneByte, Loc);
      return parseEOL();
    }
    if (Size && Size <= 8) {
      bool IsReserve = reserveSize(L) != 0;
      Lex();
      int64_t Value = 0;
      if (IsReserve) {
        int64_t N;
        if (parseAbsoluteExpression(N))
          return true;
        if (N != 1)
          return Error(Loc, "non-constant `times' supports only a single "
                            "reserved unit");
      } else if (getTok().is(AsmToken::String)) {
        std::string S, Err;
        nasm::unquoteString(getTok().getString(), S, Err);
        if (S.size() > Size)
          return Error(Loc, "non-constant `times' supports only a single "
                            "data item");
        Value = nasm::charConstantValue(S);
        Lex();
      } else if (parseAbsoluteExpression(Value)) {
        return true;
      }
      if (getTok().isNot(AsmToken::EndOfStatement))
        return Error(Loc, "non-constant `times' supports only a single data "
                          "item");
      if (checkForValidSection())
        return true;
      Out.emitFill(*CountE, Size, Value, Loc);
      return parseEOL();
    }
  }
  return Error(Loc, "non-constant argument supplied to `times'");
}

bool NasmParser::parseIncbin(SMLoc Loc) {
  std::string File;
  if (parseEscapedString(File))
    return true;
  int64_t Skip = 0, Count = -1;
  if (getTok().is(AsmToken::Comma)) {
    Lex();
    if (parseAbsoluteExpression(Skip))
      return true;
    if (getTok().is(AsmToken::Comma)) {
      Lex();
      if (parseAbsoluteExpression(Count))
        return true;
    }
  }
  if (parseEOL() || checkForValidSection())
    return true;
  SmallVector<std::string, 4> Candidates{File};
  for (const std::string &Dir : SrcMgr.getIncludeDirs()) {
    SmallString<256> P(Dir);
    sys::path::append(P, File);
    Candidates.push_back(std::string(P));
  }
  for (const std::string &C : Candidates) {
    auto Buf = MemoryBuffer::getFile(C, /*IsText=*/false);
    if (!Buf)
      continue;
    StringRef Bytes = (*Buf)->getBuffer();
    if (Skip < 0 || uint64_t(Skip) > Bytes.size())
      return Error(Loc, "`incbin' offset is past the end of the file");
    Bytes = Bytes.drop_front(Skip);
    if (Count >= 0)
      Bytes = Bytes.take_front(Count);
    Out.emitBytes(Bytes);
    // Keep the file in the source manager so that the driver can list it
    // among the dependencies (as nasm does; yasm leaves it out).
    if (!Yasm)
      SrcMgr.AddNewSourceBuffer(std::move(*Buf), SMLoc());
    return false;
  }
  return Error(Loc, "unable to open `incbin' file `" + File + "'");
}

//===----------------------------------------------------------------------===//
// Sections and symbols
//===----------------------------------------------------------------------===//

bool NasmParser::parseSectionAlign(std::optional<uint64_t> &AlignV) {
  Lex(); // "align"
  if (parseToken(AsmToken::Equal, "expected `=' after `align'"))
    return true;
  int64_t A;
  SMLoc Loc = getTok().getLoc();
  if (parseAbsoluteExpression(A))
    return true;
  if (A <= 0 || !isPowerOf2_64(A))
    return Error(Loc, "section alignment must be a power of two");
  AlignV = A;
  return false;
}

void NasmParser::enterSection(MCSection *Sec, std::optional<uint64_t> AlignV,
                              uint64_t DefaultAlign) {
  bool First = !SeenSections.count(Sec);
  SeenSections[Sec] = true;
  getStreamer().switchSection(Sec);
  if (AlignV) {
    if (First)
      Sec->setAlignment(Align(*AlignV));
    else
      Sec->ensureMinAlignment(Align(*AlignV));
  } else if (First) {
    Sec->ensureMinAlignment(Align(DefaultAlign));
  }
}

bool NasmParser::parseSection(SMLoc Loc) {
  std::string Name;
  if (getTok().is(AsmToken::String)) {
    if (parseEscapedString(Name))
      return true;
  } else if (getTok().is(AsmToken::Identifier)) {
    // A section name runs to the next blank, as in ".note.GNU-stack".
    const char *Begin = getTok().getLoc().getPointer();
    const char *End = getTok().getEndLoc().getPointer();
    Lex();
    while (getTok().isNot(AsmToken::EndOfStatement) &&
           getTok().isNot(AsmToken::Eof) && getTok().isNot(AsmToken::Comma) &&
           !(Bracketed && getTok().is(AsmToken::RBrac)) &&
           getTok().getLoc().getPointer() == End) {
      End = getTok().getEndLoc().getPointer();
      Lex();
    }
    Name = std::string(Begin, End);
  } else {
    return TokError("expected section name");
  }
  InAbsolute = false;
  if (BinMode)
    return switchToBinSection(Name, Loc);
  if (Format == OF_MachO && getTok().is(AsmToken::Comma)) {
    Lex();
    StringRef Sec;
    if (parseIdentifier(Sec))
      return TokError("expected Mach-O section name after `,'");
    return switchToMachOSection(Name, Sec, Loc);
  }
  switch (Format) {
  case OF_COFF:
    return switchToCOFFSection(Name, Loc);
  case OF_ELF:
    return switchToELFSection(Name, Loc);
  case OF_MachO:
    return switchToMachOSection(Name, "", Loc);
  default:
    return Error(Loc, "sections are not supported for this output format");
  }
}

NasmParser::BinSection &NasmParser::getBinSection(StringRef Name) {
  auto [It, New] = BinSectionIndex.try_emplace(Name, BinSections.size());
  if (New) {
    BinSection S;
    S.Name = Name.str();
    if (Name == ".text" || Name == ".data")
      S.Flags |= BF_TypeDefined | BF_Progbits;
    else if (Name == ".bss")
      S.Flags |= BF_TypeDefined | BF_Nobits;
    BinSections.push_back(S);
  }
  return BinSections[It->second];
}

/// Read the source text up to the next blank (or the end of the directive),
/// as NASM reads a section name or an attribute it does not know.
std::string NasmParser::readRawWord() {
  const char *Begin = getTok().getLoc().getPointer();
  const char *End = getTok().getEndLoc().getPointer();
  Lex();
  while (!isEndOfDirective() && getTok().getLoc().getPointer() == End) {
    End = getTok().getEndLoc().getPointer();
    Lex();
  }
  return std::string(Begin, End);
}

void NasmParser::binSectAlign(uint64_t A) {
  if (!BinMode || BinSections.empty())
    return;
  BinSection &S = BinSections[CurBinSection];
  if (A > S.Align)
    S.Align = A;
  S.Flags |= BF_Align;
}

// The attributes of NASM's bin format, with its rules and messages.
bool NasmParser::switchToBinSection(StringRef Name, SMLoc Loc) {
  BinSection *S = &getBinSection(Name);
  while (!isEndOfDirective()) {
    SMLoc ALoc = getTok().getLoc();
    std::string A = getTok().is(AsmToken::Identifier)
                        ? getTok().getIdentifier().lower()
                        : std::string();
    bool HasValue = Lexer.peekTok().is(AsmToken::Equal) &&
                    getTok().getEndLoc() == Lexer.peekTok().getLoc();
    if ((A == "nobits" || A == "progbits") && !HasValue) {
      Lex();
      bool Nobits = A == "nobits";
      if ((S->Flags & BF_TypeDefined) &&
          (S->Flags & (Nobits ? BF_Progbits : BF_Nobits)))
        Error(ALoc, Nobits ? "attempt to change section type from progbits "
                             "to nobits"
                           : "attempt to change section type from nobits "
                             "to progbits");
      else
        S->Flags |= BF_TypeDefined | (Nobits ? BF_Nobits : BF_Progbits);
      continue;
    }
    if (HasValue && (A == "follows" || A == "vfollows")) {
      Lex();
      Lex();
      bool V = A == "vfollows";
      if (isEndOfDirective()) {
        Error(ALoc, "expecting section name for `" + A + "' attribute");
        continue;
      }
      std::string Target = readRawWord();
      if (V && (S->Flags & BF_VStart)) {
        Error(ALoc, "cannot combine `vstart' and `vfollows' section "
                    "attributes");
        continue;
      }
      if (!V && (S->Flags & BF_Start))
        Error(ALoc, "cannot combine `start' and `follows' section attributes");
      (V ? S->VFollows : S->Follows) = Target;
      S->Flags |= V ? BF_VFollows : BF_Follows;
      continue;
    }
    if (HasValue &&
        (A == "start" || A == "vstart" || A == "align" || A == "valign")) {
      Lex();
      Lex();
      if (isEndOfDirective()) {
        Warning(ALoc, "No value given to attribute in `section' directive");
        continue;
      }
      int64_t SV;
      if (parseAbsoluteExpression(SV))
        return true;
      uint64_t Value = SV;
      if (A == "align" || A == "valign") {
        bool V = A == "valign";
        unsigned AF = V ? BF_VAlign : BF_Align;
        uint64_t &Cur = V ? S->VAlign : S->Align;
        if (!Value || (Value & (Value - 1))) {
          Error(ALoc, "argument to `" + A + "' is not a power of two");
          continue;
        }
        if ((S->Flags & AF) && Value < Cur)
          Value = Cur;
        if (!V && (S->Flags & BF_Start) && (S->Start & (Value - 1)))
          Error(ALoc, "`align' value conflicts with section start address");
        else if (V && (S->Flags & BF_VStart) && (S->VStart & (Value - 1)))
          Error(ALoc, "`valign' value conflicts with `vstart' address");
        else {
          Cur = Value;
          S->Flags |= AF;
        }
        continue;
      }
      if (A == "start") {
        if (S->Flags & BF_Follows)
          Error(ALoc,
                "cannot combine `start' and `follows' section attributes");
        else if ((S->Flags & BF_Start) && Value != S->Start)
          Error(ALoc, "section start address redefined");
        else {
          S->Start = Value;
          S->Flags |= BF_Start;
          if (S->Flags & BF_Align) {
            if (S->Start & (S->Align - 1))
              Error(ALoc, "`start' address conflicts with section alignment");
            S->Flags &= ~BF_Align;
          }
        }
        continue;
      }
      // vstart
      if (S->Flags & BF_VFollows)
        Error(ALoc, "cannot combine `vstart' and `vfollows' section "
                    "attributes");
      else if ((S->Flags & BF_VStart) && Value != S->VStart)
        Error(ALoc, "section virtual start address (vstart) redefined");
      else {
        S->VStart = Value;
        S->Flags |= BF_VStart;
        if (S->Flags & BF_VAlign) {
          if (S->VStart & (S->VAlign - 1))
            Error(ALoc, "`vstart' address conflicts with `valign' value");
          S->Flags &= ~BF_VAlign;
        }
      }
      continue;
    }
    std::string Word = readRawWord();
    Warning(ALoc, "ignoring unknown section attribute: \"" + Word + "\"");
  }
  if (endDirective())
    return true;
  if (!(S->Flags & BF_TypeDefined))
    S->Flags |= BF_TypeDefined | BF_Progbits;
  if (!S->Sec) {
    bool Nobits = S->Flags & BF_Nobits;
    S->Sec = getContext().getELFSection(
        S->Name, Nobits ? ELF::SHT_NOBITS : ELF::SHT_PROGBITS,
        ELF::SHF_ALLOC | ELF::SHF_WRITE | (Nobits ? 0 : ELF::SHF_EXECINSTR));
  }
  CurBinSection = BinSectionIndex[S->Name];
  getStreamer().switchSection(S->Sec);
  return false;
}

// One line per item, fields separated by tabs:
//   org VALUE
//   section NAME FLAGS START VSTART ALIGN VALIGN FOLLOWS VFOLLOWS
//   map ARGS
//   extern NAME
void NasmParser::emitBinDescription() {
  std::string D;
  raw_string_ostream OS(D);
  if (BinOrigin)
    OS << "org\t" << *BinOrigin << '\n';
  for (const BinSection &S : BinSections)
    OS << "section\t" << S.Name << '\t' << S.Flags << '\t' << S.Start << '\t'
       << S.VStart << '\t' << S.Align << '\t' << S.VAlign << '\t' << S.Follows
       << '\t' << S.VFollows << '\n';
  for (const std::string &M : BinMaps)
    OS << "map\t" << M << '\n';
  for (const std::string &E : BinExterns)
    OS << "extern\t" << E << '\n';
  Out.switchSection(
      getContext().getELFSection(".nasm.bin", ELF::SHT_PROGBITS, 0));
  Out.emitBytes(D);
}

bool NasmParser::switchToCOFFSection(StringRef Name, SMLoc Loc) {
  enum Kind { Code, Data, RData, Bss, Info };
  Kind K = Code;
  uint64_t DefAlign = 16;
  if (Name == ".text") {
    K = Code;
  } else if (Name == ".data") {
    K = Data;
    DefAlign = 4;
  } else if (Name == ".rdata") {
    K = RData;
    DefAlign = 8;
  } else if (Name == ".bss") {
    K = Bss;
    DefAlign = 4;
  } else if (Name == ".pdata") {
    K = RData;
    DefAlign = 4;
  } else if (Name == ".xdata") {
    K = RData;
    DefAlign = 8;
  } else if (Name == ".drectve" || Name == ".comment") {
    K = Info;
    DefAlign = 1;
  }
  std::optional<uint64_t> AlignV;
  while (!isEndOfDirective()) {
    if (getTok().isNot(AsmToken::Identifier))
      return TokError("expected section attribute");
    std::string A = getTok().getIdentifier().lower();
    if (A == "align") {
      if (parseSectionAlign(AlignV))
        return true;
      continue;
    }
    if (A == "code" || A == "text")
      K = Code;
    else if (A == "data")
      K = Data;
    else if (A == "rdata")
      K = RData;
    else if (A == "bss")
      K = Bss;
    else if (A == "info")
      K = Info;
    else
      Warning(getTok().getLoc(),
              "unknown section attribute `" + A + "' ignored");
    Lex();
  }
  if (endDirective())
    return true;
  unsigned Char = 0;
  switch (K) {
  case Code:
    Char = COFF::IMAGE_SCN_CNT_CODE | COFF::IMAGE_SCN_MEM_EXECUTE |
           COFF::IMAGE_SCN_MEM_READ;
    break;
  case Data:
    Char = COFF::IMAGE_SCN_CNT_INITIALIZED_DATA | COFF::IMAGE_SCN_MEM_READ |
           COFF::IMAGE_SCN_MEM_WRITE;
    break;
  case RData:
    Char = COFF::IMAGE_SCN_CNT_INITIALIZED_DATA | COFF::IMAGE_SCN_MEM_READ;
    break;
  case Bss:
    Char = COFF::IMAGE_SCN_CNT_UNINITIALIZED_DATA | COFF::IMAGE_SCN_MEM_READ |
           COFF::IMAGE_SCN_MEM_WRITE;
    break;
  case Info:
    Char = COFF::IMAGE_SCN_LNK_INFO | COFF::IMAGE_SCN_LNK_REMOVE;
    break;
  }
  enterSection(getContext().getCOFFSection(Name, Char), AlignV, DefAlign);
  return false;
}

bool NasmParser::switchToELFSection(StringRef Name, SMLoc Loc) {
  unsigned Type = ELF::SHT_PROGBITS;
  unsigned Flags = ELF::SHF_ALLOC;
  uint64_t DefAlign = 1;
  if (Name == ".text") {
    Flags = ELF::SHF_ALLOC | ELF::SHF_EXECINSTR;
    DefAlign = 16;
  } else if (Name == ".rodata" || Name.starts_with(".rodata.")) {
    DefAlign = 4;
  } else if (Name == ".data" || Name.starts_with(".data.")) {
    Flags |= ELF::SHF_WRITE;
    DefAlign = 4;
  } else if (Name == ".bss" || Name.starts_with(".bss.")) {
    Type = ELF::SHT_NOBITS;
    Flags |= ELF::SHF_WRITE;
    DefAlign = 4;
  } else if (Name == ".tdata") {
    Flags |= ELF::SHF_WRITE | ELF::SHF_TLS;
    DefAlign = 4;
  } else if (Name == ".tbss") {
    Type = ELF::SHT_NOBITS;
    Flags |= ELF::SHF_WRITE | ELF::SHF_TLS;
    DefAlign = 4;
  } else if (Name == ".comment") {
    Flags = 0;
  } else if (Name == ".preinit_array") {
    Type = ELF::SHT_PREINIT_ARRAY;
    Flags |= ELF::SHF_WRITE;
    DefAlign = 8;
  } else if (Name == ".init_array") {
    Type = ELF::SHT_INIT_ARRAY;
    Flags |= ELF::SHF_WRITE;
    DefAlign = 8;
  } else if (Name == ".fini_array") {
    Type = ELF::SHT_FINI_ARRAY;
    Flags |= ELF::SHF_WRITE;
    DefAlign = 8;
  }
  std::optional<uint64_t> AlignV;
  while (!isEndOfDirective()) {
    if (getTok().isNot(AsmToken::Identifier))
      return TokError("expected section attribute");
    std::string A = getTok().getIdentifier().lower();
    if (A == "align") {
      if (parseSectionAlign(AlignV))
        return true;
      continue;
    }
    if (A == "alloc")
      Flags |= ELF::SHF_ALLOC;
    else if (A == "noalloc")
      Flags &= ~ELF::SHF_ALLOC;
    else if (A == "exec")
      Flags |= ELF::SHF_EXECINSTR;
    else if (A == "noexec")
      Flags &= ~ELF::SHF_EXECINSTR;
    else if (A == "write")
      Flags |= ELF::SHF_WRITE;
    else if (A == "nowrite")
      Flags &= ~ELF::SHF_WRITE;
    else if (A == "tls")
      Flags |= ELF::SHF_TLS;
    else if (A == "notls")
      Flags &= ~ELF::SHF_TLS;
    else if (A == "progbits")
      Type = ELF::SHT_PROGBITS;
    else if (A == "nobits")
      Type = ELF::SHT_NOBITS;
    else if (A == "note")
      Type = ELF::SHT_NOTE;
    else if (A == "preinit_array")
      Type = ELF::SHT_PREINIT_ARRAY;
    else if (A == "init_array")
      Type = ELF::SHT_INIT_ARRAY;
    else if (A == "fini_array")
      Type = ELF::SHT_FINI_ARRAY;
    else
      Warning(getTok().getLoc(),
              "unknown section attribute `" + A + "' ignored");
    Lex();
  }
  if (endDirective())
    return true;
  enterSection(getContext().getELFSection(Name, Type, Flags), AlignV, DefAlign);
  return false;
}

bool NasmParser::switchToMachOSection(StringRef Name, StringRef SecName,
                                      SMLoc Loc) {
  std::string Seg, Sec;
  unsigned TAA = MachO::S_REGULAR;
  SectionKind K = SectionKind::getData();
  uint64_t DefAlign = 1;
  if (!SecName.empty()) {
    Seg = Name.str();
    Sec = SecName.str();
    if (Seg == "__TEXT") {
      K = SectionKind::getText();
      if (Sec == "__text")
        TAA |=
            MachO::S_ATTR_PURE_INSTRUCTIONS | MachO::S_ATTR_SOME_INSTRUCTIONS;
    }
  } else if (Name == ".text") {
    Seg = "__TEXT";
    Sec = "__text";
    TAA |= MachO::S_ATTR_PURE_INSTRUCTIONS | MachO::S_ATTR_SOME_INSTRUCTIONS;
    K = SectionKind::getText();
  } else if (Name == ".data") {
    Seg = "__DATA";
    Sec = "__data";
  } else if (Name == ".rodata") {
    Seg = "__DATA";
    Sec = "__const";
    K = SectionKind::getReadOnly();
  } else if (Name == ".const") {
    Seg = "__TEXT";
    Sec = "__const";
    K = SectionKind::getReadOnly();
  } else if (Name == ".cstring") {
    Seg = "__TEXT";
    Sec = "__cstring";
    TAA = MachO::S_CSTRING_LITERALS;
    K = SectionKind::getMergeable1ByteCString();
  } else if (Name == ".bss") {
    Seg = "__DATA";
    Sec = "__bss";
    TAA = MachO::S_ZEROFILL;
    K = SectionKind::getBSS();
  } else {
    return Error(Loc, "unknown Mach-O section `" + Name +
                          "'; use `section SEGMENT,section'");
  }
  std::optional<uint64_t> AlignV;
  while (!isEndOfDirective()) {
    if (getTok().isNot(AsmToken::Identifier))
      return TokError("expected section attribute");
    std::string A = getTok().getIdentifier().lower();
    if (A == "align") {
      if (parseSectionAlign(AlignV))
        return true;
      continue;
    }
    Warning(getTok().getLoc(), "unknown section attribute `" + A + "' ignored");
    Lex();
  }
  if (endDirective())
    return true;
  enterSection(getContext().getMachOSection(Seg, Sec, TAA, K), AlignV,
               DefAlign);
  return false;
}

bool NasmParser::parseGlobal(StringRef Kind) {
  while (true) {
    if (getTok().isNot(AsmToken::Identifier))
      return TokError("expected symbol name");
    StringRef Name = getTok().getIdentifier();
    SMLoc NameLoc = getTok().getLoc();
    Lex();
    MCSymbol *Sym = getContext().getOrCreateSymbol(qualify(Name));
    if (BinMode && Kind == "extern")
      BinExterns.push_back(Sym->getName().str());
    if (Kind == "global" && !Out.emitSymbolAttribute(Sym, MCSA_Global))
      return Error(NameLoc, "unable to make `" + Name + "' global");
    if (getTok().is(AsmToken::Colon)) {
      Lex();
      // Special attributes: type, visibility and size.
      while (!isEndOfDirective() && getTok().isNot(AsmToken::Comma)) {
        if (getTok().is(AsmToken::Identifier)) {
          std::string A = getTok().getIdentifier().lower();
          if (A == "wrt") {
            Lex();
            Lex(); // The special symbol (e.g. ..plt).
            continue;
          }
          MCSymbolAttr Attr = MCSA_Invalid;
          if (Format == OF_ELF) {
            Attr = StringSwitch<MCSymbolAttr>(A)
                       .Case("function", MCSA_ELF_TypeFunction)
                       .Cases({"data", "object"}, MCSA_ELF_TypeObject)
                       .Case("notype", MCSA_ELF_TypeNoType)
                       .Case("ifunc", MCSA_ELF_TypeIndFunction)
                       .Case("hidden", MCSA_Hidden)
                       .Case("internal", MCSA_Internal)
                       .Case("protected", MCSA_Protected)
                       .Case("weak", MCSA_Weak)
                       .Default(MCSA_Invalid);
          } else if (Format == OF_MachO) {
            Attr = StringSwitch<MCSymbolAttr>(A)
                       .Case("private_extern", MCSA_PrivateExtern)
                       .Case("weak", MCSA_WeakReference)
                       .Default(MCSA_Invalid);
          }
          bool Known = Attr != MCSA_Invalid || A == "function" || A == "data" ||
                       A == "object" || A == "notype" || A == "default" ||
                       A == "strong";
          if (Known) {
            // External symbols take only binding and visibility; a type
            // would make an undefined symbol look defined to some writers.
            bool ExternOK = Attr == MCSA_Weak || Attr == MCSA_WeakReference ||
                            Attr == MCSA_Hidden || Attr == MCSA_Internal ||
                            Attr == MCSA_Protected;
            if (Attr != MCSA_Invalid && (Kind != "extern" || ExternOK))
              Out.emitSymbolAttribute(Sym, Attr);
            Lex();
            continue;
          }
        }
        // Anything else is the symbol size (ELF only).
        const MCExpr *Size;
        SMLoc EndLoc;
        if (parseExpression(Size, EndLoc))
          return true;
        if (Format == OF_ELF)
          Out.emitELFSize(Sym, Size);
      }
    }
    if (getTok().isNot(AsmToken::Comma))
      break;
    Lex();
  }
  return endDirective();
}

bool NasmParser::parseCommon() {
  if (BinMode)
    return TokError("binary output format does not support common variables");
  if (getTok().isNot(AsmToken::Identifier))
    return TokError("expected symbol name");
  MCSymbol *Sym =
      getContext().getOrCreateSymbol(qualify(getTok().getIdentifier()));
  Lex();
  int64_t Size, AlignV = 1;
  SMLoc AlignLoc;
  if (parseAbsoluteExpression(Size))
    return true;
  if (getTok().is(AsmToken::Colon)) {
    Lex();
    AlignLoc = getTok().getLoc();
    if (parseAbsoluteExpression(AlignV))
      return true;
  }
  while (!isEndOfDirective())
    Lex(); // Format-specific attributes such as "near" and "far".
  if (endDirective())
    return true;
  if (AlignV <= 0 || !isPowerOf2_64(AlignV))
    return Error(AlignLoc, "common alignment must be a power of two");
  Out.emitCommonSymbol(Sym, Size, Align(AlignV));
  return false;
}

bool NasmParser::parseBits(unsigned Bits, SMLoc Loc) {
  if (Bracketed && parseToken(AsmToken::RBrac, "expected ']'"))
    return true;
  if (getTok().isNot(AsmToken::EndOfStatement))
    return TokError("expected end of line");
  // The target's .codeNN directive consumes the end of the statement.
  const char *Dir =
      Bits == 16 ? ".code16" : (Bits == 32 ? ".code32" : ".code64");
  ParseStatus S =
      getTargetParser().parseDirective(AsmToken(AsmToken::Identifier, Dir));
  if (S.isFailure())
    return true;
  if (S.isNoMatch())
    return Error(Loc, "`bits' is not supported by this target");
  CurBits = Bits;
  return false;
}

bool NasmParser::parseAlign(bool IsAlignB, SMLoc Loc) {
  int64_t A;
  if (parseAbsoluteExpression(A))
    return true;
  if (A <= 0 || !isPowerOf2_64(A))
    return Error(Loc, "alignment must be a power of two");
  int64_t Fill = IsAlignB ? 0 : 0x90;
  bool ExplicitFill = getTok().is(AsmToken::Comma);
  if (ExplicitFill) {
    Lex();
    // The padding is described by an instruction or data directive.
    if (getTok().isNot(AsmToken::Identifier))
      return TokError("expected padding instruction");
    std::string P = getTok().getIdentifier().lower();
    Lex();
    if (P == "nop")
      Fill = 0x90;
    else if (P == "int3")
      Fill = 0xcc;
    else if (P == "db") {
      if (parseAbsoluteExpression(Fill))
        return true;
    } else if (P == "resb") {
      int64_t One;
      if (parseAbsoluteExpression(One))
        return true;
      Fill = 0;
    } else
      return Error(Loc, "unsupported padding `" + P + "' for `align'");
  }
  if (endDirective())
    return true;
  if (InAbsolute) {
    AbsCounter = alignTo(AbsCounter, A);
    return false;
  }
  if (SectAlignUpdates)
    binSectAlign(A);
  if (checkForValidSection())
    return true;
  if (getStreamer().getCurrentSectionOnly()->isBssSection())
    Fill = 0;
  else if (!IsAlignB && !ExplicitFill && !SmartAlignMode.empty())
    return emitSmartAlign(A);
  Out.emitValueToAlignment(Align(A), Fill & 0xff, 1, 0);
  return false;
}

// smartalign padding. The pad length P is known only after layout, so every
// piece is a fill whose repeat count is an expression of P that is 0 or the
// number of times the piece appears. Up to the jump threshold the padding is
// whole groups of the mode's longest NOP sequence followed by the sequence
// for the rest; past it, a jump over 0x90 bytes.
bool NasmParser::emitSmartAlign(int64_t A) {
  MCContext &C = getContext();
  MCSymbol *Begin = getStreamer().getCurrentSectionOnly()->getBeginSymbol();
  if (!Begin) {
    Out.emitCodeAlignment(Align(A), getTargetParser().getSTI());
    return false;
  }
  // NOP sequences of 1 to N bytes, by mode and code size; the last one is
  // the group used for longer padding.
  static const char *const K8[] = {"90", "6690", "666690", "66666690"};
  static const char *const P6[] = {
      "90",         "6690",         "0f1f00",         "0f1f4000",
      "0f1f440000", "660f1f440000", "0f1f8000000000", "0f1f840000000000"};
  static const char *const Generic32[] = {
      "90",         "89f6",         "8d7600",        "8d742600",
      "908d742600", "8db600000000", "8db42600000000"};
  static const char *const Generic16[] = {
      "90",         "89f6",         "8d7400",         "8db40000",
      "8db4000090", "8db4000089ff", "8db400008d7d00", "8db400008dbd0000"};
  static const char *const K7_32[] = {
      "90",         "8bc0",         "8d0420",        "8d442000",
      "8d44200090", "8d8000000000", "8d040500000000"};
  static const char *const K7_16[] = {
      "90",         "6690",         "666690",         "66666690",
      "8db4000090", "8db4000089ff", "8db400008d7d00", "8db400008dbd0000"};
  static const char *const Nop[] = {"90"};
  ArrayRef<const char *> Seq;
  const std::string &M = SmartAlignMode;
  if (M == "p6")
    Seq = CurBits == 16 ? ArrayRef(P6).take_front(4) : ArrayRef(P6);
  else if (M == "nop")
    Seq = Nop;
  else if (CurBits == 64 || M == "k8")
    Seq = K8;
  else if (M == "k7")
    Seq = CurBits == 16 ? ArrayRef(K7_16) : ArrayRef(K7_32);
  else
    Seq = CurBits == 16 ? ArrayRef(Generic16) : ArrayRef(Generic32);
  auto Value = [](StringRef Hex) {
    uint64_t V = 0;
    for (size_t I = 0; I < Hex.size(); I += 2)
      V |= uint64_t(hexDigitValue(Hex[I]) * 16 + hexDigitValue(Hex[I + 1]))
           << (I * 4);
    return V;
  };
  auto K = [&](int64_t V) -> const MCExpr * {
    return MCConstantExpr::create(V, C);
  };
  auto Bin = [&](MCBinaryExpr::Opcode Op, const MCExpr *L,
                 const MCExpr *R) -> const MCExpr * {
    return MCBinaryExpr::create(Op, L, R, C);
  };
  // MC comparisons are -1 when true; counts need 1.
  auto Cmp = [&](MCBinaryExpr::Opcode Op, const MCExpr *L, int64_t R) {
    return Bin(MCBinaryExpr::LAnd, Bin(Op, L, K(R)), K(1));
  };
  const MCExpr *Off = Bin(MCBinaryExpr::Sub,
                          MCSymbolRefExpr::create(currentLocationSymbol(), C),
                          MCSymbolRefExpr::create(Begin, C));
  const MCExpr *P = Bin(
      MCBinaryExpr::Mod,
      Bin(MCBinaryExpr::Sub, K(A), Bin(MCBinaryExpr::Mod, Off, K(A))), K(A));
  SMLoc Loc = getTok().getLoc();
  auto Fill = [&](const MCExpr *Count, int64_t Size, uint64_t V) {
    Out.emitFill(*Count, Size, V, Loc);
  };
  // A jump needs two bytes; one byte of padding is always a NOP.
  int64_t T = SmartAlignJump < 0 ? -1 : std::max<int64_t>(SmartAlignJump, 1);
  bool CanJump = T >= 0 && A - 1 > T;
  const MCExpr *NoJump = CanJump ? Cmp(MCBinaryExpr::LTE, P, T) : K(1);
  int64_t G = Seq.size();
  Fill(Bin(MCBinaryExpr::Mul, NoJump, Bin(MCBinaryExpr::Div, P, K(G))), G,
       Value(Seq[G - 1]));
  for (int64_t R = 1; R < G; ++R)
    Fill(Bin(MCBinaryExpr::Mul, NoJump,
             Cmp(MCBinaryExpr::EQ, Bin(MCBinaryExpr::Mod, P, K(G)), R)),
         R, Value(Seq[R - 1]));
  if (!CanJump)
    return false;
  // A short jump reaches over up to 127 bytes; longer padding needs a near
  // jump, whose displacement is written one byte at a time.
  for (int64_t V = T + 1; V < A && V <= 129; ++V)
    Fill(Cmp(MCBinaryExpr::EQ, P, V), 2, 0xeb | uint64_t(V - 2) << 8);
  const MCExpr *Short = Bin(MCBinaryExpr::LAnd, Cmp(MCBinaryExpr::GT, P, T),
                            Cmp(MCBinaryExpr::LTE, P, 129));
  const MCExpr *Pad =
      Bin(MCBinaryExpr::Mul, Short, Bin(MCBinaryExpr::Sub, P, K(2)));
  if (A - 1 >= 130) {
    int64_t Len = CurBits == 16 ? 3 : 5;
    const MCExpr *Near = Cmp(MCBinaryExpr::GTE, P, 130);
    const MCExpr *Rel = Bin(MCBinaryExpr::Sub, P, K(Len));
    Fill(Near, 1, 0xe9);
    for (int64_t B = 0; B < Len - 1; ++B) {
      const MCExpr *Byte = Bin(MCBinaryExpr::And,
                               Bin(MCBinaryExpr::LShr, Rel, K(8 * B)), K(0xff));
      int64_t MaxByte = std::min<int64_t>(255, (A - 1 - Len) >> (8 * B));
      for (int64_t V = 0; V <= MaxByte; ++V)
        Fill(Bin(MCBinaryExpr::LAnd, Near, Cmp(MCBinaryExpr::EQ, Byte, V)), 1,
             V);
    }
    Pad = Bin(MCBinaryExpr::Add, Pad, Bin(MCBinaryExpr::Mul, Near, Rel));
  }
  Fill(Pad, 1, 0x90);
  return false;
}

bool NasmParser::parseAbsolute(SMLoc Loc) {
  int64_t V;
  if (parseAbsoluteExpression(V) || endDirective())
    return true;
  InAbsolute = true;
  AbsCounter = V;
  StrucStart = V;
  return false;
}

bool NasmParser::parseStruc(SMLoc Loc) {
  if (InStruc)
    return Error(Loc, "`struc' cannot be nested");
  if (getTok().isNot(AsmToken::Identifier))
    return TokError("expected structure name");
  StringRef Name = unescapeName(getTok().getIdentifier());
  SMLoc NameLoc = getTok().getLoc();
  Lex();
  int64_t Start = 0;
  if (getTok().is(AsmToken::Comma)) {
    Lex();
    if (parseAbsoluteExpression(Start))
      return true;
  }
  if (endDirective())
    return true;
  InStruc = true;
  InAbsolute = true;
  StrucName = Name.str();
  StrucStart = Start;
  AbsCounter = Start;
  StrucLoc = Loc;
  return defineLabel(Name, NameLoc);
}

bool NasmParser::parseEndStruc(SMLoc Loc) {
  if (endDirective())
    return true;
  if (!InStruc)
    return Error(Loc, "`endstruc' without matching `struc'");
  InStruc = false;
  InAbsolute = false;
  MCSymbol *Size = getContext().getOrCreateSymbol(StrucName + "_size");
  if (Size->isDefined() || Size->isVariable())
    return Error(Loc, "symbol `" + Size->getName() + "' redefined");
  Out.emitAssignment(
      Size, MCConstantExpr::create(AbsCounter - StrucStart, getContext()));
  return false;
}

bool NasmParser::parseIStruc(SMLoc Loc) {
  if (IStruc)
    return Error(Loc, "`istruc' cannot be nested");
  if (getTok().isNot(AsmToken::Identifier))
    return TokError("expected structure name");
  std::string Name = unescapeName(getTok().getIdentifier()).str();
  Lex();
  if (endDirective() || checkForValidSection())
    return true;
  MCSymbol *Start = getContext().createTempSymbol();
  Out.emitLabel(Start);
  IStruc = IStrucState{Name, Start, Loc};
  return false;
}

bool NasmParser::parseAt(SMLoc Loc) {
  if (!IStruc)
    return Error(Loc, "`at' outside of `istruc'");
  const MCExpr *Field;
  SMLoc EndLoc;
  if (parseExpression(Field, EndLoc))
    return true;
  MCContext &C = getContext();
  MCSymbol *Cur = C.createTempSymbol();
  Out.emitLabel(Cur);
  const MCExpr *Used =
      MCBinaryExpr::createSub(MCSymbolRefExpr::create(Cur, C),
                              MCSymbolRefExpr::create(IStruc->Start, C), C);
  // Field offsets include the structure's origin ("struc S, -8"), so
  // measure them from the structure symbol as NASM does.
  const MCExpr *Off = MCBinaryExpr::createSub(
      Field, MCSymbolRefExpr::create(C.getOrCreateSymbol(IStruc->Name), C), C);
  Out.emitFill(*MCBinaryExpr::createSub(Off, Used, C), 0, Loc);
  if (getTok().is(AsmToken::Comma)) {
    Lex();
    return parseStatementBody();
  }
  return parseEOL();
}

bool NasmParser::parseIEnd(SMLoc Loc) {
  if (endDirective())
    return true;
  if (!IStruc)
    return Error(Loc, "`iend' without matching `istruc'");
  MCContext &C = getContext();
  MCSymbol *Cur = C.createTempSymbol();
  Out.emitLabel(Cur);
  const MCExpr *Used =
      MCBinaryExpr::createSub(MCSymbolRefExpr::create(Cur, C),
                              MCSymbolRefExpr::create(IStruc->Start, C), C);
  MCSymbol *Size = C.getOrCreateSymbol(IStruc->Name + "_size");
  Out.emitFill(
      *MCBinaryExpr::createSub(MCSymbolRefExpr::create(Size, C), Used, C), 0,
      Loc);
  IStruc.reset();
  return false;
}

/// Create an MCAsmParser instance for NASM-syntax assembly.
MCAsmParser *llvm::createMCNasmParser(SourceMgr &SM, MCContext &C,
                                      MCStreamer &Out, const MCAsmInfo &MAI) {
  return new NasmParser(SM, C, Out, MAI);
}
