//===- COFFMasmParser.cpp - COFF MASM Assembly Parser ---------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/ADT/Twine.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/MC/MCAsmMacro.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCParser/AsmLexer.h"
#include "llvm/MC/MCParser/MCAsmParserExtension.h"
#include "llvm/MC/MCParser/MCTargetAsmParser.h"
#include "llvm/MC/MCSectionCOFF.h"
#include "llvm/MC/MCStreamer.h"
#include "llvm/MC/MCSymbolCOFF.h"
#include "llvm/MC/SectionKind.h"
#include "llvm/Support/SMLoc.h"
#include <cstdint>

using namespace llvm;

namespace {

class COFFMasmParser : public MCAsmParserExtension {
  template <bool (COFFMasmParser::*HandlerMethod)(StringRef, SMLoc)>
  void addDirectiveHandler(StringRef Directive) {
    MCAsmParser::ExtensionDirectiveHandler Handler =
        std::make_pair(this, HandleDirective<COFFMasmParser, HandlerMethod>);
    getParser().addDirectiveHandler(Directive, Handler);
  }

  bool parseSectionSwitch(StringRef SectionName, unsigned Characteristics);

  bool parseSectionSwitch(StringRef SectionName, unsigned Characteristics,
                          StringRef COMDATSymName, COFF::COMDATType Type,
                          Align Alignment);

  bool parseDirectiveProc(StringRef, SMLoc);
  bool parseDirectiveEndProc(StringRef, SMLoc);
  bool parseDirectiveSegment(StringRef, SMLoc);
  bool parseDirectiveSegmentEnd(StringRef, SMLoc);

  bool parseDirectiveAlias(StringRef, SMLoc);

  bool parseSEHDirectiveAllocStack(StringRef, SMLoc);
  bool parseSEHDirectiveFreeStack(StringRef, SMLoc);
  bool parseSEHDirectiveEndProlog(StringRef, SMLoc);
  bool parseSEHDirectiveBeginEpilog(StringRef, SMLoc);
  bool parseSEHDirectiveEndEpilog(StringRef, SMLoc);

  /// Check that we are inside a PROC FRAME.
  bool ensureInsideFrame(SMLoc Loc);
  /// Check that we are in the prolog (before .endprolog).
  bool ensureInProlog(SMLoc Loc);
  /// Check that we are inside a .beginepilog/.endepilog block.
  bool ensureInEpilog(SMLoc Loc);

  bool IgnoreDirective(StringRef, SMLoc) {
    while (!getLexer().is(AsmToken::EndOfStatement)) {
      Lex();
    }
    return false;
  }

  void Initialize(MCAsmParser &Parser) override {
    // Call the base implementation.
    MCAsmParserExtension::Initialize(Parser);

    // x64 directives
    addDirectiveHandler<&COFFMasmParser::parseSEHDirectiveAllocStack>(
        ".allocstack");
    addDirectiveHandler<&COFFMasmParser::parseSEHDirectiveFreeStack>(
        ".freestack");
    addDirectiveHandler<&COFFMasmParser::parseSEHDirectiveEndProlog>(
        ".endprolog");
    addDirectiveHandler<&COFFMasmParser::parseSEHDirectiveBeginEpilog>(
        ".beginepilog");
    addDirectiveHandler<&COFFMasmParser::parseSEHDirectiveEndEpilog>(
        ".endepilog");

    // Code label directives
    // label
    // org

    // Conditional control flow directives
    // .break
    // .continue
    // .else
    // .elseif
    // .endif
    // .endw
    // .if
    // .repeat
    // .until
    // .untilcxz
    // .while

    // Data allocation directives
    // align
    // even
    // mmword
    // tbyte
    // xmmword
    // ymmword

    // Listing control directives
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".cref");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".list");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".listall");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".listif");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".listmacro");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".listmacroall");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".nocref");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".nolist");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".nolistif");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".nolistmacro");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>("page");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>("subtitle");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".tfcond");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>("title");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>("subttl");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".lall");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".sall");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".xall");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".xcref");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".xlist");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".lfcond");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".sfcond");

    // Macro directives
    // goto

    // Miscellaneous directives
    addDirectiveHandler<&COFFMasmParser::parseDirectiveAlias>("alias");
    // assume
    // .fpo
    // .fpo carries frame pointer omission data for debug information only.
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".fpo");
    // popcontext
    // pushcontext
    // .safeseh

    // Procedure directives
    // PROC/ENDP, PROTO and INVOKE are parsed by MasmParser, which hands the
    // COFF symbol and unwind setup to these internal directives.
    addDirectiveHandler<&COFFMasmParser::parseDirectiveEndProc>(".masm_endp");
    addDirectiveHandler<&COFFMasmParser::parseDirectiveProc>(".masm_proc");

    // Processor directives; all ignored
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".386");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".386p");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".387");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".486");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".486p");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".586");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".586p");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".686");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".686p");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".k3d");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".mmx");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".xmm");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".8086");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".8087");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".186");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".286");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".286c");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".286p");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".287");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".386c");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".no87");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".x64");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".x64p");

    // Scope directives
    // comm
    // externdef

    // Segment directives
    // Segment ordering has no meaning in COFF objects.
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".alpha");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".dosseg");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>("dosseg");
    addDirectiveHandler<&COFFMasmParser::IgnoreDirective>(".seq");
    addDirectiveHandler<&COFFMasmParser::parseDirectiveSegmentEnd>("ends");
    // group (32-bit only)
    addDirectiveHandler<&COFFMasmParser::parseDirectiveSegment>("segment");

    // Simplified segment directives
    addDirectiveHandler<&COFFMasmParser::parseSectionDirectiveCode>(".code");
    // .const
    addDirectiveHandler<&COFFMasmParser::parseSectionDirectiveInitializedData>(
        ".data");
    addDirectiveHandler<
        &COFFMasmParser::parseSectionDirectiveUninitializedData>(".data?");
    // .exit
    // .fardata
    // .fardata?
    // .stack
    // .startup

    // String directives, written <name> <directive> <params>
    // catstr (equivalent to <name> TEXTEQU <params>)
    // instr (equivalent to <name> = @InStr(<params>))
    // sizestr (equivalent to <name> = @SizeStr(<params>))
    // substr (equivalent to <name> TEXTEQU @SubStr(<params>))

    // Structure and record directives
    // record
    // typedef
  }

  bool parseSectionDirectiveCode(StringRef, SMLoc) {
    return parseSectionSwitch(".text", COFF::IMAGE_SCN_CNT_CODE |
                                           COFF::IMAGE_SCN_MEM_EXECUTE |
                                           COFF::IMAGE_SCN_MEM_READ);
  }

  bool parseSectionDirectiveInitializedData(StringRef, SMLoc) {
    return parseSectionSwitch(".data", COFF::IMAGE_SCN_CNT_INITIALIZED_DATA |
                                           COFF::IMAGE_SCN_MEM_READ |
                                           COFF::IMAGE_SCN_MEM_WRITE);
  }

  bool parseSectionDirectiveUninitializedData(StringRef, SMLoc) {
    return parseSectionSwitch(".bss", COFF::IMAGE_SCN_CNT_UNINITIALIZED_DATA |
                                          COFF::IMAGE_SCN_MEM_READ |
                                          COFF::IMAGE_SCN_MEM_WRITE);
  }

  /// Stack of active procedure definitions.
  SmallVector<StringRef, 1> CurrentProcedures;
  SmallVector<bool, 1> CurrentProceduresFramed;

  /// Stack of open SEGMENT blocks (lower-case names).
  // Open SEGMENTs, and whether a previous section was saved for each.
  SmallVector<std::pair<std::string, bool>, 1> OpenSegments;
  // For each open segment, the code size to restore at ENDS (0: none).
  SmallVector<unsigned, 1> OpenSegmentBits;

  /// AT segments: a discarded placeholder section whose labels become
  /// absolute symbols (offsets within the segment) at ENDS.
  struct AtSegment {
    MCSection *Section;
    MCSymbol *Start;
  };
  StringMap<AtSegment> AtSegments;
  bool parseAtSegment(StringRef SegmentName, SMLoc Loc);
  bool finishAtSegment(AtSegment &Seg, SMLoc Loc);

public:
  COFFMasmParser() = default;
};

} // end anonymous namespace.

bool COFFMasmParser::parseSectionSwitch(StringRef SectionName,
                                        unsigned Characteristics) {
  return parseSectionSwitch(SectionName, Characteristics, "",
                            (COFF::COMDATType)0, Align(16));
}

bool COFFMasmParser::parseSectionSwitch(StringRef SectionName,
                                        unsigned Characteristics,
                                        StringRef COMDATSymName,
                                        COFF::COMDATType Type,
                                        Align Alignment) {
  if (getLexer().isNot(AsmToken::EndOfStatement))
    return TokError("unexpected token in section switching directive");
  Lex();

  MCSection *Section = getContext().getCOFFSection(SectionName, Characteristics,
                                                   COMDATSymName, Type);
  Section->setAlignment(Alignment);
  getStreamer().switchSection(Section);

  return false;
}

bool COFFMasmParser::parseDirectiveSegment(StringRef Directive, SMLoc Loc) {
  StringRef SegmentName;
  if (!getLexer().is(AsmToken::Identifier))
    return TokError("expected identifier in directive");
  SegmentName = getTok().getIdentifier();
  Lex();

  StringRef SectionName = SegmentName;
  SmallVector<char, 247> SectionNameVector;

  StringRef Class;
  if (SegmentName == "_TEXT" || SegmentName.starts_with("_TEXT$")) {
    if (SegmentName.size() == 5) {
      SectionName = ".text";
    } else {
      SectionName =
          (".text$" + SegmentName.substr(6)).toStringRef(SectionNameVector);
    }
    Class = "CODE";
  } else if (SegmentName.equals_insensitive("_DATA")) {
    SectionName = ".data";
    Class = "DATA";
  } else if (SegmentName.equals_insensitive("_BSS")) {
    SectionName = ".bss";
    Class = "BSS";
  }

  // Parse all options to end of statement.
  // Alignment defaults to PARA if unspecified.
  int64_t Alignment = 16;
  // Default flags are used only if no characteristics are set.
  bool DefaultCharacteristics = true;
  unsigned Flags = 0;
  // "obsolete" according to the documentation, but still supported.
  bool Readonly = false;
  unsigned SegBits = 0;
  while (getLexer().isNot(AsmToken::EndOfStatement)) {
    switch (getTok().getKind()) {
    default:
      break;
    case AsmToken::String: {
      // Class identifier; overrides Kind.
      Class = getTok().getStringContents();
      Lex();
      break;
    }
    case AsmToken::Identifier: {
      SMLoc KeywordLoc = getTok().getLoc();
      StringRef Keyword;
      if (getParser().parseIdentifier(Keyword)) {
        llvm_unreachable("failed to parse identifier at an identifier token");
      }
      if (Keyword.equals_insensitive("byte")) {
        Alignment = 1;
      } else if (Keyword.equals_insensitive("word")) {
        Alignment = 2;
      } else if (Keyword.equals_insensitive("dword")) {
        Alignment = 4;
      } else if (Keyword.equals_insensitive("para")) {
        Alignment = 16;
      } else if (Keyword.equals_insensitive("page")) {
        Alignment = 256;
      } else if (Keyword.equals_insensitive("align")) {
        if (getParser().parseToken(AsmToken::LParen) ||
            getParser().parseIntToken(Alignment,
                                      "Expected integer alignment") ||
            getParser().parseToken(AsmToken::RParen)) {
          return Error(getTok().getLoc(),
                       "Expected (n) following ALIGN in SEGMENT directive");
        }
        if (!isPowerOf2_64(Alignment) || Alignment > 8192) {
          return Error(KeywordLoc,
                       "ALIGN argument must be a power of 2 from 1 to 8192");
        }
      } else if (Keyword.equals_insensitive("alias")) {
        if (getParser().parseToken(AsmToken::LParen) ||
            !getTok().is(AsmToken::String))
          return Error(
              getTok().getLoc(),
              "Expected (string) following ALIAS in SEGMENT directive");
        SectionName = getTok().getStringContents();
        Lex();
        if (getParser().parseToken(AsmToken::RParen))
          return Error(
              getTok().getLoc(),
              "Expected (string) following ALIAS in SEGMENT directive");
      } else if (Keyword.equals_insensitive("readonly")) {
        Readonly = true;
      } else if (Keyword.equals_insensitive("use16")) {
        SegBits = 16;
      } else if (Keyword.equals_insensitive("use32") ||
                 Keyword.equals_insensitive("flat")) {
        SegBits = 32;
      } else if (StringSwitch<bool>(Keyword)
                     .CasesLower(
                         {"public", "private", "stack", "common", "memory"},
                         true)
                     .CasesLower({"use64"}, true)
                     .Default(false)) {
        // Combine types have no effect in COFF.
      } else if (Keyword.equals_insensitive("at")) {
        return parseAtSegment(SegmentName, KeywordLoc);
      } else {
        unsigned Characteristic =
            StringSwitch<unsigned>(Keyword)
                .CaseLower("info", COFF::IMAGE_SCN_LNK_INFO)
                .CaseLower("read", COFF::IMAGE_SCN_MEM_READ)
                .CaseLower("write", COFF::IMAGE_SCN_MEM_WRITE)
                .CaseLower("execute", COFF::IMAGE_SCN_MEM_EXECUTE)
                .CaseLower("shared", COFF::IMAGE_SCN_MEM_SHARED)
                .CaseLower("nopage", COFF::IMAGE_SCN_MEM_NOT_PAGED)
                .CaseLower("nocache", COFF::IMAGE_SCN_MEM_NOT_CACHED)
                .CaseLower("discard", COFF::IMAGE_SCN_MEM_DISCARDABLE)
                .Default(-1);
        if (Characteristic == static_cast<unsigned>(-1)) {
          return Error(KeywordLoc,
                       "Expected characteristic in SEGMENT directive; found '" +
                           Keyword + "'");
        }
        Flags |= Characteristic;
        DefaultCharacteristics = false;
      }
    }
    }
  }

  SectionKind Kind = StringSwitch<SectionKind>(Class)
                         .CaseLower("data", SectionKind::getData())
                         .CaseLower("code", SectionKind::getText())
                         .CaseLower("const", SectionKind::getReadOnly())
                         .CaseLower("bss", SectionKind::getBSS())
                         .Default(SectionKind::getData());
  if (Kind.isText()) {
    if (DefaultCharacteristics) {
      Flags |= COFF::IMAGE_SCN_MEM_EXECUTE | COFF::IMAGE_SCN_MEM_READ;
    }
    Flags |= COFF::IMAGE_SCN_CNT_CODE;
  } else {
    if (DefaultCharacteristics) {
      Flags |= COFF::IMAGE_SCN_MEM_READ | COFF::IMAGE_SCN_MEM_WRITE;
    }
    Flags |= Kind.isBSS() ? COFF::IMAGE_SCN_CNT_UNINITIALIZED_DATA
                          : COFF::IMAGE_SCN_CNT_INITIALIZED_DATA;
  }
  if (Readonly) {
    Flags &= ~COFF::IMAGE_SCN_MEM_WRITE;
  }

  MCSection *Section = getContext().getCOFFSection(SectionName, Flags, "",
                                                   (COFF::COMDATType)(0));
  if (Alignment != 0) {
    Section->setAlignment(Align(Alignment));
  }
  // Only save the previous section if there is one; the streamer cannot
  // restore "no section".
  bool Saved = getStreamer().getCurrentSection().first != nullptr;
  if (Saved)
    getStreamer().pushSection();
  getStreamer().switchSection(Section);
  OpenSegments.emplace_back(SegmentName.lower(), Saved);
  // USE16 / USE32 select the code size inside the segment.
  if (!SegBits)
    SegBits = getParser().getMasmDefaultSegmentBits();
  unsigned PrevBits = getParser().getTargetParser().getMasmCodeSize();
  if (SegBits && PrevBits != 64 && SegBits != PrevBits) {
    getParser().getTargetParser().setMasmCodeSize(SegBits);
    OpenSegmentBits.push_back(PrevBits);
  } else {
    OpenSegmentBits.push_back(0);
  }
  return false;
}

/// parseAtSegment
///  ::= name SEGMENT [options] AT expression
/// COFF has no absolute segments. The segment name becomes an absolute
/// symbol holding the paragraph address, and every label inside the segment
/// becomes an absolute symbol holding its offset from the segment start.
/// Only labels, uninitialized data and ORG are allowed inside.
bool COFFMasmParser::parseAtSegment(StringRef SegmentName, SMLoc Loc) {
  if (getContext().getTargetTriple().isArch64Bit())
    return Error(Loc, "AT segments are not supported in 64-bit mode");
  int64_t Address;
  if (getParser().parseAbsoluteExpression(Address))
    return true;
  if (getLexer().isNot(AsmToken::EndOfStatement))
    return TokError("unexpected token in SEGMENT AT directive");
  std::string Key = SegmentName.lower();
  auto It = AtSegments.find(Key);
  if (It == AtSegments.end()) {
    MCSymbol *SegSym = getContext().getOrCreateSymbol(SegmentName);
    if (SegSym->isDefined() || SegSym->isVariable())
      return Error(Loc, "symbol '" + SegmentName + "' is already defined");
    getStreamer().emitAssignment(
        SegSym, MCConstantExpr::create(Address, getContext()));
    MCSection *Section = getContext().getCOFFSection(
        (".masm_at$" + SegmentName).str(),
        COFF::IMAGE_SCN_CNT_UNINITIALIZED_DATA | COFF::IMAGE_SCN_LNK_REMOVE |
            COFF::IMAGE_SCN_MEM_READ,
        "", (COFF::COMDATType)0);
    Section->setAlignment(Align(1));
    It = AtSegments.insert({Key, {Section, nullptr}}).first;
  }
  bool Saved = getStreamer().getCurrentSection().first != nullptr;
  if (Saved)
    getStreamer().pushSection();
  getStreamer().switchSection(It->second.Section);
  if (!It->second.Start) {
    It->second.Start = getContext().createTempSymbol("at_start");
    getStreamer().emitLabel(It->second.Start);
  }
  OpenSegments.emplace_back(Key, Saved);
  OpenSegmentBits.push_back(0);
  return false;
}

bool COFFMasmParser::finishAtSegment(AtSegment &Seg, SMLoc Loc) {
  // Only reserved space may appear in an AT segment.
  for (const MCFragment &F : *Seg.Section) {
    bool Bad = F.hasInstructions() || !F.getFixups().empty();
    if (F.getKind() == MCFragment::FT_Data ||
        F.getKind() == MCFragment::FT_Relaxable)
      for (char C : F.getContents())
        Bad |= C != 0;
    if (Bad)
      return Error(Loc, "an AT segment may contain only labels, "
                        "uninitialized data and ORG");
  }
  // Turn the labels into absolute offsets from the segment start.
  SmallVector<MCSymbol *, 16> Labels;
  for (const auto &Entry : getContext().getSymbols()) {
    MCSymbol *Sym = Entry.second.Symbol;
    if (!Sym || Sym == Seg.Start || Sym->isVariable() || !Sym->isInSection())
      continue;
    if (&Sym->getSection() == Seg.Section)
      Labels.push_back(Sym);
  }
  for (MCSymbol *Sym : Labels) {
    MCSymbol *Pos = getContext().createTempSymbol("at_pos");
    Pos->setFragment(Sym->getFragment());
    Pos->setOffset(Sym->getOffset());
    Sym->setVariableValue(MCBinaryExpr::createSub(
        MCSymbolRefExpr::create(Pos, getContext()),
        MCSymbolRefExpr::create(Seg.Start, getContext()), getContext()));
  }
  return false;
}

/// parseDirectiveSegmentEnd
///  ::= identifier "ends"
bool COFFMasmParser::parseDirectiveSegmentEnd(StringRef Directive, SMLoc Loc) {
  StringRef SegmentName;
  if (!getLexer().is(AsmToken::Identifier))
    return TokError("expected identifier in directive");
  SegmentName = getTok().getIdentifier();
  Lex();

  auto At = AtSegments.find(SegmentName.lower());
  if (At != AtSegments.end() && !OpenSegments.empty() &&
      OpenSegments.back().first == SegmentName.lower() &&
      finishAtSegment(At->second, Loc))
    return true;

  // Return to the section that was active before the matching SEGMENT.
  if (!OpenSegments.empty() &&
      OpenSegments.back().first == SegmentName.lower()) {
    bool Saved = OpenSegments.back().second;
    OpenSegments.pop_back();
    if (!OpenSegmentBits.empty()) {
      if (unsigned Bits = OpenSegmentBits.pop_back_val())
        getParser().getTargetParser().setMasmCodeSize(Bits);
    }
    if (Saved)
      getStreamer().popSection();
  }
  return false;
}

/// parseDirectiveProc
///  ::= ".masm_proc" name ["private" | "public" | "export"]
///        ["frame" [":" handler]]
/// Internal form of PROC; MasmParser parses the full MASM syntax (language,
/// USES, parameters, ...) and passes the symbol attributes here.
bool COFFMasmParser::parseDirectiveProc(StringRef Directive, SMLoc Loc) {
  if (!getStreamer().getCurrentFragment())
    return Error(getTok().getLoc(), "expected section directive");

  MCSymbol *Sym;
  if (getParser().parseSymbol(Sym))
    return Error(Loc, "expected identifier for procedure");

  bool Private = false, Export = false, Framed = false;
  MCSymbol *Handler = nullptr;
  while (getLexer().is(AsmToken::Identifier)) {
    StringRef Keyword = getTok().getString();
    if (Keyword.equals_insensitive("private")) {
      Private = true;
    } else if (Keyword.equals_insensitive("public")) {
      Private = false;
    } else if (Keyword.equals_insensitive("export")) {
      Export = true;
    } else if (Keyword.equals_insensitive("frame")) {
      Framed = true;
      Lex();
      if (getLexer().is(AsmToken::Colon)) {
        Lex();
        if (getParser().parseSymbol(Handler))
          return TokError("expected exception handler name after 'frame:'");
      }
      continue;
    } else {
      return TokError("unexpected token '" + Keyword + "' in PROC directive");
    }
    Lex();
  }

  auto *COFFSym = static_cast<MCSymbolCOFF *>(Sym);
  if (!Private)
    COFFSym->setExternal(true);
  COFFSym->setType(COFF::IMAGE_SYM_DTYPE_FUNCTION
                   << COFF::SCT_COMPLEX_TYPE_SHIFT);
  if (Export) {
    getStreamer().pushSection();
    getStreamer().switchSection(getContext().getCOFFSection(
        ".drectve", COFF::IMAGE_SCN_LNK_INFO | COFF::IMAGE_SCN_LNK_REMOVE, "",
        (COFF::COMDATType)(0)));
    getStreamer().emitBytes(" /EXPORT:");
    getStreamer().emitBytes(Sym->getName());
    getStreamer().popSection();
  }

  if (Framed) {
    getStreamer().emitWinCFIStartProc(Sym, Loc);
    if (Handler)
      getStreamer().emitWinEHHandler(Handler, /*Unwind=*/true,
                                     /*Except=*/true, Loc);
  }
  getStreamer().emitLabel(Sym, Loc);

  CurrentProcedures.push_back(Sym->getName());
  CurrentProceduresFramed.push_back(Framed);
  return false;
}

bool COFFMasmParser::parseDirectiveEndProc(StringRef Directive, SMLoc Loc) {
  StringRef Label;
  SMLoc LabelLoc = getTok().getLoc();
  if (getParser().parseIdentifier(Label))
    return Error(LabelLoc, "expected identifier for procedure end");

  if (CurrentProcedures.empty())
    return Error(Loc, "endp outside of procedure block");
  else if (!CurrentProcedures.back().equals_insensitive(Label))
    return Error(LabelLoc, "endp does not match current procedure '" +
                               CurrentProcedures.back() + "'");

  if (CurrentProceduresFramed.back()) {
    getStreamer().emitWinCFIEndProc(Loc);
  }
  CurrentProcedures.pop_back();
  CurrentProceduresFramed.pop_back();
  return false;
}

bool COFFMasmParser::parseDirectiveAlias(StringRef Directive, SMLoc Loc) {
  std::string AliasName, ActualName;
  if (getTok().isNot(AsmToken::Less) ||
      getParser().parseAngleBracketString(AliasName))
    return Error(getTok().getLoc(), "expected <aliasName>");
  if (getParser().parseToken(AsmToken::Equal))
    return addErrorSuffix(" in " + Directive + " directive");
  if (getTok().isNot(AsmToken::Less) ||
      getParser().parseAngleBracketString(ActualName))
    return Error(getTok().getLoc(), "expected <actualName>");

  MCSymbol *Alias = getContext().parseSymbol(AliasName);
  MCSymbol *Actual = getContext().parseSymbol(ActualName);

  getStreamer().emitWeakReference(Alias, Actual);

  return false;
}

bool COFFMasmParser::ensureInsideFrame(SMLoc Loc) {
  if (CurrentProceduresFramed.empty() || !CurrentProceduresFramed.back()) {
    return Error(Loc,
                 "Missing Frame in proc, no unwind code will be generated.");
  }
  return false;
}

bool COFFMasmParser::ensureInProlog(SMLoc Loc) {
  if (ensureInsideFrame(Loc))
    return true;
  if (getStreamer().isWinCFIPrologEnded()) {
    return Error(Loc, "prolog directive must be used inside a prolog");
  }
  return false;
}

bool COFFMasmParser::ensureInEpilog(SMLoc Loc) {
  if (ensureInsideFrame(Loc))
    return true;
  if (!getStreamer().isInEpilogCFI()) {
    return Error(Loc, "epilog directive must be used inside an epilog");
  }
  return false;
}

bool COFFMasmParser::parseSEHDirectiveAllocStack(StringRef /*Directive*/,
                                                 SMLoc Loc) {
  if (ensureInProlog(Loc))
    return true;
  int64_t Size;
  SMLoc SizeLoc = getTok().getLoc();
  if (getParser().parseAbsoluteExpression(Size))
    return Error(SizeLoc, "expected integer size");
  if (Size < 0)
    return Error(SizeLoc, "stack size must be non-negative");
  if (Size % 8 != 0)
    return Error(SizeLoc, "stack size must be a multiple of 8");
  getStreamer().emitWinCFIAllocStack(static_cast<unsigned>(Size), Loc);
  return false;
}

bool COFFMasmParser::parseSEHDirectiveFreeStack(StringRef /*Directive*/,
                                                SMLoc Loc) {
  if (ensureInEpilog(Loc))
    return true;
  int64_t Size;
  SMLoc SizeLoc = getTok().getLoc();
  if (getParser().parseAbsoluteExpression(Size))
    return Error(SizeLoc, "expected integer size");
  if (Size < 0)
    return Error(SizeLoc, "stack size must be non-negative");
  if (Size % 8 != 0)
    return Error(SizeLoc, "stack size must be a multiple of 8");
  getStreamer().emitWinCFIAllocStack(static_cast<unsigned>(Size), Loc);
  return false;
}

bool COFFMasmParser::parseSEHDirectiveEndProlog(StringRef /*Directive*/,
                                                SMLoc Loc) {
  if (ensureInsideFrame(Loc))
    return true;
  getStreamer().emitWinCFIEndProlog(Loc);
  return false;
}

bool COFFMasmParser::parseSEHDirectiveBeginEpilog(StringRef /*Directive*/,
                                                  SMLoc Loc) {
  if (ensureInsideFrame(Loc))
    return true;
  // .beginepilog is only valid after the prolog has ended (.endprolog) and
  // when not already inside an epilog (i.e. after a prior .endepilog).
  if (!getStreamer().isWinCFIPrologEnded() || getStreamer().isInEpilogCFI()) {
    return Error(Loc, ".beginepilog must come after .endprolog or .endepilog");
  }
  getStreamer().emitWinCFIBeginEpilogue(Loc);
  return false;
}

bool COFFMasmParser::parseSEHDirectiveEndEpilog(StringRef /*Directive*/,
                                                SMLoc Loc) {
  if (ensureInEpilog(Loc))
    return true;
  getStreamer().emitWinCFIEndEpilogue(Loc);
  return false;
}

MCAsmParserExtension *llvm::createCOFFMasmParser() {
  return new COFFMasmParser;
}
