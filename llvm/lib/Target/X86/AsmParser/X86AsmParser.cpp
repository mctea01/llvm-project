//===-- X86AsmParser.cpp - Parse X86 assembly to MCInst instructions ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/X86BaseInfo.h"
#include "MCTargetDesc/X86EncodingOptimization.h"
#include "MCTargetDesc/X86IntelInstPrinter.h"
#include "MCTargetDesc/X86MCAsmInfo.h"
#include "MCTargetDesc/X86MCExpr.h"
#include "MCTargetDesc/X86MCTargetDesc.h"
#include "MCTargetDesc/X86TargetStreamer.h"
#include "TargetInfo/X86TargetInfo.h"
#include "X86Operand.h"
#include "X86RegisterInfo.h"
#include "llvm-c/Visibility.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/ADT/Twine.h"
#include "llvm/MC/MCAsmBackend.h"
#include "llvm/MC/MCAssembler.h"
#include "llvm/MC/MCCodeEmitter.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCInst.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCObjectStreamer.h"
#include "llvm/MC/MCParser/AsmLexer.h"
#include "llvm/MC/MCParser/MCAsmParser.h"
#include "llvm/MC/MCParser/MCParsedAsmOperand.h"
#include "llvm/MC/MCParser/MCTargetAsmParser.h"
#include "llvm/MC/MCRegister.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCSection.h"
#include "llvm/MC/MCStreamer.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCSymbol.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Compiler.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <cstdint>
#include <memory>

using namespace llvm;

static cl::opt<bool> LVIInlineAsmHardening(
    "x86-experimental-lvi-inline-asm-hardening",
    cl::desc("Harden inline assembly code that may be vulnerable to Load Value"
             " Injection (LVI). This feature is experimental."), cl::Hidden);

static bool checkScale(unsigned Scale, StringRef &ErrMsg) {
  if (Scale != 1 && Scale != 2 && Scale != 4 && Scale != 8) {
    ErrMsg = "scale factor in address must be 1, 2, 4 or 8";
    return true;
  }
  return false;
}

namespace {

// Including the generated SSE2AVX compression tables.
#define GET_X86_SSE2AVX_TABLE
#include "X86GenInstrMapping.inc"

static const char OpPrecedence[] = {
    0,  // IC_OR
    1,  // IC_XOR
    2,  // IC_AND
    4,  // IC_LSHIFT
    4,  // IC_RSHIFT
    5,  // IC_PLUS
    5,  // IC_MINUS
    6,  // IC_MULTIPLY
    6,  // IC_DIVIDE
    6,  // IC_MOD
    7,  // IC_NOT
    8,  // IC_NEG
    9,  // IC_RPAREN
    10, // IC_LPAREN
    0,  // IC_IMM
    0,  // IC_REGISTER
    3,  // IC_EQ
    3,  // IC_NE
    3,  // IC_LT
    3,  // IC_LE
    3,  // IC_GT
    3   // IC_GE
};

class X86AsmParser : public MCTargetAsmParser {
  ParseInstructionInfo *InstInfo;
  bool Code16GCC;
  unsigned ForcedDataPrefix = 0;

  enum OpcodePrefix {
    OpcodePrefix_Default,
    OpcodePrefix_REX,
    OpcodePrefix_REX2,
    OpcodePrefix_VEX,
    OpcodePrefix_VEX2,
    OpcodePrefix_VEX3,
    OpcodePrefix_EVEX,
  };

  OpcodePrefix ForcedOpcodePrefix = OpcodePrefix_Default;

  enum DispEncoding {
    DispEncoding_Default,
    DispEncoding_Disp8,
    DispEncoding_Disp32,
  };

  DispEncoding ForcedDispEncoding = DispEncoding_Default;

  // NASM "strict" on an immediate: keep the full-width immediate form.
  bool ForcedLongImmediate = false;
  // NASM "push word imm" / "push dword imm": the push size, or 0.
  unsigned NasmPushSize = 0;
  // NASM A16/A32 on a memory operand without registers: the address size.
  unsigned NasmAddressSize = 0;
  // NASM "jmp short" / "jcc short": keep the 2-byte form, never relax.
  bool NasmShortBranch = false;
  // NASM far "jmp/call seg:off" or "jmp/call far [mem]": the operand size
  // of the far pointer (16, 32 or 64), or 0 for the mode's default; -1 when
  // the instruction is not far.
  int NasmFarSize = -1;
  // NASM "mov r64, dword imm": keep the sign-extended imm32 form.
  bool NasmDwordImm = false;
  // An immediate written with BYTE on a wider operand: its value as written
  // and where it starts. Whether NASM checks it as a signed or an unsigned
  // byte depends on the form the instruction takes.
  std::optional<int64_t> NasmByteImm;
  SMLoc NasmByteImmLoc;
  unsigned NasmByteImmWidth = 0;
  // A negative unsized value just inside a 16- or 32-bit operand's bounds
  // that is a signed byte once cut to that width ("and eax, -0xffffffff"):
  // NASM takes the sign-extended imm8 form for it and warns.
  SMLoc NasmWideSByteLoc;
  unsigned NasmWideSByteWidth = 0;
  // NASM "mov r64, strict qword imm": keep the 10-byte MOV64ri form.
  bool NasmStrictQword = false;
  // NASM O16/O32/O64, or the size of a sized mnemonic such as RETW: the
  // operand size, or 0.
  unsigned NasmOpSize = 0;
  // NasmOpSize comes from a sized mnemonic such as RETD, not O16/O32/O64.
  bool NasmSizedMnemonic = false;
  // The O16/O32/O64 prefix written, the size of a sized mnemonic such as
  // RETW, and the last size keyword on an operand: each 0 when absent. They
  // decide NASM's "invalid operand size prefix" warning.
  unsigned NasmPrefixOpSize = 0;
  // O64 and A64 written outside 64-bit mode, A16 in 64-bit mode.
  bool NasmBadO64 = false, NasmBadA64 = false, NasmBadA16 = false;
  // NASM: no address size suits a memory operand and the prefix written;
  // "impossible combination of address sizes" has been reported.
  bool NasmAddrImpossible = false;
  // NASM: a register-less memory operand written with a displacement size
  // its address size ignores; warned of unless a moffs form takes it.
  SMLoc NasmDispSizeLoc;
  bool NasmDispSizeMoffs = false;
  // NASM: the registers of a memory reference are being parsed, where
  // 64-bit ones are checked with the address size.
  bool InNasmEA = false;
  unsigned NasmMnemonicSize = 0;
  unsigned NasmKeywordSize = 0;
  std::string NasmWrittenMnemonic;
  // NASM instructions that LLVM lacks (UD0, INT1, HINT_NOPn) are assembled
  // as an instruction of the same shape, then given this opcode byte and
  // ModRM reg field; -1 when unused.
  int NasmOpcodeByte = -1;
  int NasmModRMReg = -1;
  // The written REP-group prefix takes the place of the instruction's
  // mandatory F2 or F3.
  bool NasmRepOverride = false;
  // GNU as syntax: XRELEASE written before the instruction on its line.
  bool GasXRelease = false, PendingGasXRelease = false;
  // That XRELEASE, held back until the instruction after it is known: a
  // store it turns into the ModRM form carries it, so that it is printed on
  // the same line and assembles back the same.
  bool HeldGasXRelease = false;
  // NASM: XRELEASE was the REP-group prefix written.
  bool NasmXRelease = false;
  // NASM: LOCK is written on an instruction GNU as does not take it on.
  bool NasmLockNotLockable = false;
  // NASM: the instruction failed to match after all; nothing else about it
  // is reported.
  bool NasmNoMatch = false;
  // GNU as syntax: DATA16 written before the instruction on its line, held
  // back the same way: a relaxable branch takes it as its operand size.
  bool PendingGasData16 = false, HeldGasData16 = false;
  // GNU as syntax: ADDR16 or ADDR32 written before the instruction on its
  // line, held back too: a MOV with a moffs operand takes it as its address
  // size, which decides the size of the offset.
  bool PendingGasAddr = false, HeldGasAddr = false;
  // GNU as syntax: XACQUIRE written before the instruction on its line, held
  // back the same way.
  bool PendingGasXAcquire = false, HeldGasXAcquire = false;
  bool gasPrefixBeforeHLE(const MCInst &Inst, bool Has67, bool Acquire);
  void flushHeldGasXRelease(MCStreamer &Out) {
    // In GNU as's order: 0x67, 0x66, then XRELEASE or XACQUIRE.
    for (bool *Held :
         {&HeldGasAddr, &HeldGasData16, &HeldGasXRelease, &HeldGasXAcquire}) {
      if (!*Held)
        continue;
      *Held = false;
      MCInst P;
      P.setOpcode(Held == &HeldGasData16 ? X86::DATA16_PREFIX
                  : Held == &HeldGasAddr ? (is32BitMode() ? X86::ADDR16_PREFIX
                                                          : X86::ADDR32_PREFIX)
                  : Held == &HeldGasXAcquire ? X86::XACQUIRE_PREFIX
                                             : X86::XRELEASE_PREFIX);
      Out.emitInstruction(P, getSTI());
    }
  }
  // A MOV with a moffs operand of the mode's address size: the same MOV with
  // the other address size (16 and 32 bits in 32-bit mode, 32 and 16 bits
  // in 16-bit mode, 32 and 64 bits in 64-bit mode). Returns false for any
  // other instruction.
  bool setMoffsOtherAddrSize(MCInst &Inst) {
    static const unsigned Moffs[][3] = {
        {X86::MOV8o16a, X86::MOV8o32a, X86::MOV8o64a},
        {X86::MOV16o16a, X86::MOV16o32a, X86::MOV16o64a},
        {X86::MOV32o16a, X86::MOV32o32a, X86::MOV32o64a},
        {0, X86::MOV64o32a, X86::MOV64o64a},
        {X86::MOV8ao16, X86::MOV8ao32, X86::MOV8ao64},
        {X86::MOV16ao16, X86::MOV16ao32, X86::MOV16ao64},
        {X86::MOV32ao16, X86::MOV32ao32, X86::MOV32ao64},
        {0, X86::MOV64ao32, X86::MOV64ao64}};
    unsigned From = is16BitMode() ? 0 : is32BitMode() ? 1 : 2;
    unsigned To = From == 1 ? 0 : 1;
    for (const auto &Row : Moffs) {
      if (Row[From] == Inst.getOpcode() && Row[To]) {
        Inst.setOpcode(Row[To]);
        return true;
      }
    }
    return false;
  }
  // An instruction whose ModRM memory operand has no registers, outside
  // 64-bit mode: the operand takes the other address size's displacement
  // (disp16 after 0x67 in 32-bit mode, disp32 in 16-bit mode). Returns
  // false for any other instruction.
  // NASM: the displacement size of a register-less operand is ignored,
  // except by a moffs form (which NASM takes only when the displacement
  // size is the address size).
  void warnNasmDispSize(const MCInst &Inst) {
    if (!NasmDispSizeLoc.isValid())
      return;
    SMLoc L = NasmDispSizeLoc;
    NasmDispSizeLoc = SMLoc();
    if (!NasmDispSizeMoffs || (MII.get(Inst.getOpcode()).TSFlags &
                               X86II::FormMask) != X86II::RawFrmMemOffs)
      Warning(L, "displacement size ignored on absolute address");
  }
  bool setModRMOtherAddrSize(MCInst &Inst) {
    if (is64BitMode())
      return false;
    const MCInstrDesc &Desc = MII.get(Inst.getOpcode());
    int MemOp = X86II::getMemoryOperandNo(Desc.TSFlags);
    if (MemOp < 0)
      return false;
    MemOp += X86II::getOperandBias(Desc);
    if (Inst.getOperand(MemOp + X86::AddrBaseReg).getReg() ||
        Inst.getOperand(MemOp + X86::AddrIndexReg).getReg())
      return false;
    Inst.setFlags(Inst.getFlags() | X86::IP_HAS_AD_SIZE |
                  X86::IP_NASM_OTHER_AD_SIZE);
    return true;
  }
  // A JMP or Jcc given the operand size that is not the mode's (outside
  // 64-bit mode): the relaxable form keeps it, the near form takes that
  // size's displacement. Returns false for any other instruction.
  bool setBranchOtherOpSize(MCInst &Inst) {
    if (is64BitMode())
      return false;
    bool In16 = is16BitMode();
    switch (Inst.getOpcode()) {
    case X86::JMP_1:
    case X86::JCC_1:
      break;
    case X86::JMP_2:
    case X86::JMP_4:
      Inst.setOpcode(In16 ? X86::JMP_4 : X86::JMP_2);
      break;
    case X86::JCC_2:
    case X86::JCC_4:
      Inst.setOpcode(In16 ? X86::JCC_4 : X86::JCC_2);
      break;
    default:
      return false;
    }
    Inst.setFlags(Inst.getFlags() | X86::IP_BRANCH_OTHER_OP_SIZE);
    return true;
  }
  // NASM "mov sreg, reg": the size of the register written, or 0.
  unsigned NasmMovSregSize = 0;
  // NASM: the lower-case mnemonic after a pseudo prefix such as {nf}.
  std::string NasmMnemonic;
  // NASM {zu}, and the SETZUcc mnemonic of "setb eax".
  bool NasmZU = false;
  std::string NasmSetZU;

  // Does this instruction use apx extended register?
  bool UseApxExtendedReg = false;
  // Is this instruction explicitly required not to update flags?
  bool ForcedNoFlag = false;

private:
  SMLoc consumeToken() {
    MCAsmParser &Parser = getParser();
    SMLoc Result = Parser.getTok().getLoc();
    Parser.Lex();
    return Result;
  }

  bool tokenIsStartOfStatement(AsmToken::TokenKind Token) override {
    return Token == AsmToken::LCurly;
  }

  X86TargetStreamer &getTargetStreamer() {
    assert(getParser().getStreamer().getTargetStreamer() &&
           "do not have a target streamer");
    MCTargetStreamer &TS = *getParser().getStreamer().getTargetStreamer();
    return static_cast<X86TargetStreamer &>(TS);
  }

  unsigned MatchInstruction(const OperandVector &Operands, MCInst &Inst,
                            uint64_t &ErrorInfo, FeatureBitset &MissingFeatures,
                            bool matchingInlineAsm, unsigned VariantID = 0) {
    // In Code16GCC mode, match as 32-bit.
    if (Code16GCC)
      SwitchMode(X86::Is32Bit);
    unsigned rv = MatchInstructionImpl(Operands, Inst, ErrorInfo,
                                       MissingFeatures, matchingInlineAsm,
                                       VariantID);
    if (Code16GCC)
      SwitchMode(X86::Is16Bit);
    return rv;
  }

  enum InfixCalculatorTok {
    IC_OR = 0,
    IC_XOR,
    IC_AND,
    IC_LSHIFT,
    IC_RSHIFT,
    IC_PLUS,
    IC_MINUS,
    IC_MULTIPLY,
    IC_DIVIDE,
    IC_MOD,
    IC_NOT,
    IC_NEG,
    IC_RPAREN,
    IC_LPAREN,
    IC_IMM,
    IC_REGISTER,
    IC_EQ,
    IC_NE,
    IC_LT,
    IC_LE,
    IC_GT,
    IC_GE
  };

  enum IntelOperatorKind {
    IOK_INVALID = 0,
    IOK_LENGTH,
    IOK_SIZE,
    IOK_TYPE,
  };

  enum MasmOperatorKind {
    MOK_INVALID = 0,
    MOK_LENGTHOF,
    MOK_SIZEOF,
    MOK_TYPE,
  };

  class InfixCalculator {
    typedef std::pair< InfixCalculatorTok, int64_t > ICToken;
    SmallVector<InfixCalculatorTok, 4> InfixOperatorStack;
    SmallVector<ICToken, 4> PostfixStack;

    bool isUnaryOperator(InfixCalculatorTok Op) const {
      return Op == IC_NEG || Op == IC_NOT;
    }

  public:
    int64_t popOperand() {
      assert (!PostfixStack.empty() && "Poped an empty stack!");
      ICToken Op = PostfixStack.pop_back_val();
      if (!(Op.first == IC_IMM || Op.first == IC_REGISTER))
        return -1; // The invalid Scale value will be caught later by checkScale
      return Op.second;
    }
    void pushOperand(InfixCalculatorTok Op, int64_t Val = 0) {
      assert ((Op == IC_IMM || Op == IC_REGISTER) &&
              "Unexpected operand!");
      PostfixStack.push_back(std::make_pair(Op, Val));
    }

    void popOperator() { InfixOperatorStack.pop_back(); }
    void pushOperator(InfixCalculatorTok Op) {
      // Push the new operator if the stack is empty.
      if (InfixOperatorStack.empty()) {
        InfixOperatorStack.push_back(Op);
        return;
      }

      // Push the new operator if it has a higher precedence than the operator
      // on the top of the stack or the operator on the top of the stack is a
      // left parentheses.
      unsigned Idx = InfixOperatorStack.size() - 1;
      InfixCalculatorTok StackOp = InfixOperatorStack[Idx];
      if (OpPrecedence[Op] > OpPrecedence[StackOp] || StackOp == IC_LPAREN) {
        InfixOperatorStack.push_back(Op);
        return;
      }

      // The operator on the top of the stack has higher precedence than the
      // new operator.
      unsigned ParenCount = 0;
      while (true) {
        // Nothing to process.
        if (InfixOperatorStack.empty())
          break;

        Idx = InfixOperatorStack.size() - 1;
        StackOp = InfixOperatorStack[Idx];
        if (!(OpPrecedence[StackOp] >= OpPrecedence[Op] || ParenCount))
          break;

        // If we have an even parentheses count and we see a left parentheses,
        // then stop processing.
        if (!ParenCount && StackOp == IC_LPAREN)
          break;

        if (StackOp == IC_RPAREN) {
          ++ParenCount;
          InfixOperatorStack.pop_back();
        } else if (StackOp == IC_LPAREN) {
          --ParenCount;
          InfixOperatorStack.pop_back();
        } else {
          InfixOperatorStack.pop_back();
          PostfixStack.push_back(std::make_pair(StackOp, 0));
        }
      }
      // Push the new operator.
      InfixOperatorStack.push_back(Op);
    }

    int64_t execute() {
      // Push any remaining operators onto the postfix stack.
      while (!InfixOperatorStack.empty()) {
        InfixCalculatorTok StackOp = InfixOperatorStack.pop_back_val();
        if (StackOp != IC_LPAREN && StackOp != IC_RPAREN)
          PostfixStack.push_back(std::make_pair(StackOp, 0));
      }

      if (PostfixStack.empty())
        return 0;

      SmallVector<ICToken, 16> OperandStack;
      for (const ICToken &Op : PostfixStack) {
        if (Op.first == IC_IMM || Op.first == IC_REGISTER) {
          OperandStack.push_back(Op);
        } else if (isUnaryOperator(Op.first)) {
          assert (OperandStack.size() > 0 && "Too few operands.");
          ICToken Operand = OperandStack.pop_back_val();
          assert (Operand.first == IC_IMM &&
                  "Unary operation with a register!");
          switch (Op.first) {
          default:
            report_fatal_error("Unexpected operator!");
            break;
          case IC_NEG:
            OperandStack.push_back(std::make_pair(IC_IMM, -Operand.second));
            break;
          case IC_NOT:
            OperandStack.push_back(std::make_pair(IC_IMM, ~Operand.second));
            break;
          }
        } else {
          assert (OperandStack.size() > 1 && "Too few operands.");
          int64_t Val;
          ICToken Op2 = OperandStack.pop_back_val();
          ICToken Op1 = OperandStack.pop_back_val();
          switch (Op.first) {
          default:
            report_fatal_error("Unexpected operator!");
            break;
          case IC_PLUS:
            Val = Op1.second + Op2.second;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          case IC_MINUS:
            Val = Op1.second - Op2.second;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          case IC_MULTIPLY:
            assert (Op1.first == IC_IMM && Op2.first == IC_IMM &&
                    "Multiply operation with an immediate and a register!");
            Val = Op1.second * Op2.second;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          case IC_DIVIDE:
            assert (Op1.first == IC_IMM && Op2.first == IC_IMM &&
                    "Divide operation with an immediate and a register!");
            assert (Op2.second != 0 && "Division by zero!");
            Val = Op1.second / Op2.second;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          case IC_MOD:
            assert (Op1.first == IC_IMM && Op2.first == IC_IMM &&
                    "Modulo operation with an immediate and a register!");
            Val = Op1.second % Op2.second;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          case IC_OR:
            assert (Op1.first == IC_IMM && Op2.first == IC_IMM &&
                    "Or operation with an immediate and a register!");
            Val = Op1.second | Op2.second;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          case IC_XOR:
            assert(Op1.first == IC_IMM && Op2.first == IC_IMM &&
              "Xor operation with an immediate and a register!");
            Val = Op1.second ^ Op2.second;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          case IC_AND:
            assert (Op1.first == IC_IMM && Op2.first == IC_IMM &&
                    "And operation with an immediate and a register!");
            Val = Op1.second & Op2.second;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          case IC_LSHIFT:
            assert (Op1.first == IC_IMM && Op2.first == IC_IMM &&
                    "Left shift operation with an immediate and a register!");
            Val = Op1.second << Op2.second;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          case IC_RSHIFT:
            assert (Op1.first == IC_IMM && Op2.first == IC_IMM &&
                    "Right shift operation with an immediate and a register!");
            Val = Op1.second >> Op2.second;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          case IC_EQ:
            assert(Op1.first == IC_IMM && Op2.first == IC_IMM &&
                   "Equals operation with an immediate and a register!");
            Val = (Op1.second == Op2.second) ? -1 : 0;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          case IC_NE:
            assert(Op1.first == IC_IMM && Op2.first == IC_IMM &&
                   "Not-equals operation with an immediate and a register!");
            Val = (Op1.second != Op2.second) ? -1 : 0;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          case IC_LT:
            assert(Op1.first == IC_IMM && Op2.first == IC_IMM &&
                   "Less-than operation with an immediate and a register!");
            Val = (Op1.second < Op2.second) ? -1 : 0;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          case IC_LE:
            assert(Op1.first == IC_IMM && Op2.first == IC_IMM &&
                   "Less-than-or-equal operation with an immediate and a "
                   "register!");
            Val = (Op1.second <= Op2.second) ? -1 : 0;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          case IC_GT:
            assert(Op1.first == IC_IMM && Op2.first == IC_IMM &&
                   "Greater-than operation with an immediate and a register!");
            Val = (Op1.second > Op2.second) ? -1 : 0;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          case IC_GE:
            assert(Op1.first == IC_IMM && Op2.first == IC_IMM &&
                   "Greater-than-or-equal operation with an immediate and a "
                   "register!");
            Val = (Op1.second >= Op2.second) ? -1 : 0;
            OperandStack.push_back(std::make_pair(IC_IMM, Val));
            break;
          }
        }
      }
      assert (OperandStack.size() == 1 && "Expected a single result.");
      return OperandStack.pop_back_val().second;
    }
  };

  enum IntelExprState {
    IES_INIT,
    IES_OR,
    IES_XOR,
    IES_AND,
    IES_EQ,
    IES_NE,
    IES_LT,
    IES_LE,
    IES_GT,
    IES_GE,
    IES_LSHIFT,
    IES_RSHIFT,
    IES_PLUS,
    IES_MINUS,
    IES_OFFSET,
    IES_CAST,
    IES_NOT,
    IES_MULTIPLY,
    IES_DIVIDE,
    IES_MOD,
    IES_LBRAC,
    IES_RBRAC,
    IES_LPAREN,
    IES_RPAREN,
    IES_REGISTER,
    IES_INTEGER,
    IES_ERROR
  };

  class IntelExprStateMachine {
    IntelExprState State = IES_INIT, PrevState = IES_ERROR;
    MCRegister BaseReg, IndexReg, TmpReg;
    unsigned Scale = 0;
    int64_t Imm = 0;
    const MCExpr *Sym = nullptr;
    StringRef SymName;
    InfixCalculator IC;
    InlineAsmIdentifierInfo Info;
    short BracCount = 0;
    bool MemExpr = false;
    bool BracketUsed = false;
    bool NegativeAdditiveTerm = false;
    SMLoc NegativeAdditiveTermLoc;
    bool OffsetOperator = false;
    bool AttachToOperandIdx = false;
    bool IsPIC = false;
    SMLoc OffsetOperatorLoc;
    AsmTypeInfo CurType;

    // MASM: "sym1 - sym2" is a difference of two addresses.
    MCContext *DiffCtx = nullptr;
    const MCAssembler *DiffAsm = nullptr;
    bool SymDifference = false;
    // A difference already known (labels in one fragment) is folded into
    // the constant part; this holds the value to push for the subtrahend.
    std::optional<int64_t> DiffFold;
    // An operator other than + or - applied after an unresolved difference.
    bool DiffArith = false;
    void noteArith() {
      if (SymDifference)
        DiffArith = true;
    }

    bool setSymRef(const MCExpr *Val, StringRef ID, StringRef &ErrMsg) {
      DiffFold.reset();
      if (Sym && DiffCtx && State == IES_MINUS && !SymDifference) {
        const MCExpr *Diff = MCBinaryExpr::createSub(Sym, Val, *DiffCtx);
        int64_t V;
        if (DiffAsm && Diff->evaluateAsAbsolute(V, *DiffAsm)) {
          // "a - b" is pushed as 0 - (-V).
          Sym = nullptr;
          SymName = StringRef();
          DiffFold = -V;
          MemExpr = BracketUsed;
          return false;
        }
        Sym = Diff;
        SymDifference = true;
        // The difference is a constant, not a memory reference.
        MemExpr = BracketUsed;
        return false;
      }
      if (Sym) {
        ErrMsg = "cannot use more than one symbol in memory operand";
        return true;
      }
      Sym = Val;
      SymName = ID;
      return false;
    }

  public:
    IntelExprStateMachine() = default;

    void enableSymbolDifferences(MCContext &Ctx, const MCAssembler *Asm) {
      DiffCtx = &Ctx;
      DiffAsm = Asm;
    }
    bool hasArithOnDifference() const { return DiffArith; }

    void addImm(int64_t imm) { Imm += imm; }
    short getBracCount() const { return BracCount; }
    bool isMemExpr() const { return MemExpr; }
    bool isBracketUsed() const { return BracketUsed; }
    bool isOffsetOperator() const { return OffsetOperator; }
    SMLoc getOffsetLoc() const { return OffsetOperatorLoc; }
    MCRegister getBaseReg() const { return BaseReg; }
    MCRegister getIndexReg() const { return IndexReg; }
    unsigned getScale() const { return Scale; }
    const MCExpr *getSym() const { return Sym; }
    StringRef getSymName() const { return SymName; }
    StringRef getType() const { return CurType.Name; }
    unsigned getSize() const { return CurType.Size; }
    unsigned getElementSize() const { return CurType.ElementSize; }
    unsigned getLength() const { return CurType.Length; }
    int64_t getImm() { return Imm + IC.execute(); }
    bool isValidEndState() const {
      return State == IES_RBRAC || State == IES_RPAREN ||
             State == IES_INTEGER || State == IES_REGISTER ||
             State == IES_OFFSET;
    }

    // Is the intel expression appended after an operand index.
    // [OperandIdx][Intel Expression]
    // This is neccessary for checking if it is an independent
    // intel expression at back end when parse inline asm.
    void setAppendAfterOperand() { AttachToOperandIdx = true; }

    bool isPIC() const { return IsPIC; }
    void setPIC() { IsPIC = true; }

    bool hadError() const { return State == IES_ERROR; }
    SMLoc getErrorLoc(SMLoc DefaultLoc) const {
      return NegativeAdditiveTerm ? NegativeAdditiveTermLoc : DefaultLoc;
    }
    const InlineAsmIdentifierInfo &getIdentifierInfo() const { return Info; }

    bool regsUseUpError(StringRef &ErrMsg) {
      // This case mostly happen in inline asm, e.g. Arr[BaseReg + IndexReg]
      // can not intruduce additional register in inline asm in PIC model.
      if (IsPIC && AttachToOperandIdx)
        ErrMsg = "Don't use 2 or more regs for mem offset in PIC model!";
      else
        ErrMsg = "BaseReg/IndexReg already set!";
      return true;
    }

    void onOr() {
      noteArith();
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_RPAREN:
      case IES_REGISTER:
        State = IES_OR;
        IC.pushOperator(IC_OR);
        break;
      }
      PrevState = CurrState;
    }
    void onXor() {
      noteArith();
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_RPAREN:
      case IES_REGISTER:
        State = IES_XOR;
        IC.pushOperator(IC_XOR);
        break;
      }
      PrevState = CurrState;
    }
    void onAnd() {
      noteArith();
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_RPAREN:
      case IES_REGISTER:
        State = IES_AND;
        IC.pushOperator(IC_AND);
        break;
      }
      PrevState = CurrState;
    }
    void onEq() {
      noteArith();
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_RPAREN:
      case IES_REGISTER:
        State = IES_EQ;
        IC.pushOperator(IC_EQ);
        break;
      }
      PrevState = CurrState;
    }
    void onNE() {
      noteArith();
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_RPAREN:
      case IES_REGISTER:
        State = IES_NE;
        IC.pushOperator(IC_NE);
        break;
      }
      PrevState = CurrState;
    }
    void onLT() {
      noteArith();
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_RPAREN:
      case IES_REGISTER:
        State = IES_LT;
        IC.pushOperator(IC_LT);
        break;
      }
      PrevState = CurrState;
    }
    void onLE() {
      noteArith();
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_RPAREN:
      case IES_REGISTER:
        State = IES_LE;
        IC.pushOperator(IC_LE);
        break;
      }
      PrevState = CurrState;
    }
    void onGT() {
      noteArith();
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_RPAREN:
      case IES_REGISTER:
        State = IES_GT;
        IC.pushOperator(IC_GT);
        break;
      }
      PrevState = CurrState;
    }
    void onGE() {
      noteArith();
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_RPAREN:
      case IES_REGISTER:
        State = IES_GE;
        IC.pushOperator(IC_GE);
        break;
      }
      PrevState = CurrState;
    }
    void onLShift() {
      noteArith();
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_RPAREN:
      case IES_REGISTER:
        State = IES_LSHIFT;
        IC.pushOperator(IC_LSHIFT);
        break;
      }
      PrevState = CurrState;
    }
    void onRShift() {
      noteArith();
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_RPAREN:
      case IES_REGISTER:
        State = IES_RSHIFT;
        IC.pushOperator(IC_RSHIFT);
        break;
      }
      PrevState = CurrState;
    }
    bool onPlus(StringRef &ErrMsg) {
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_RPAREN:
      case IES_REGISTER:
      case IES_OFFSET:
        State = IES_PLUS;
        IC.pushOperator(IC_PLUS);
        NegativeAdditiveTerm = false;
        NegativeAdditiveTermLoc = SMLoc();
        if (CurrState == IES_REGISTER && PrevState != IES_MULTIPLY) {
          // If we already have a BaseReg, then assume this is the IndexReg with
          // no explicit scale.
          if (!BaseReg) {
            BaseReg = TmpReg;
          } else {
            if (IndexReg)
              return regsUseUpError(ErrMsg);
            IndexReg = TmpReg;
            Scale = 0;
          }
        }
        break;
      }
      PrevState = CurrState;
      return false;
    }
    bool onMinus(SMLoc MinusLoc, StringRef &ErrMsg) {
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_OR:
      case IES_XOR:
      case IES_AND:
      case IES_EQ:
      case IES_NE:
      case IES_LT:
      case IES_LE:
      case IES_GT:
      case IES_GE:
      case IES_LSHIFT:
      case IES_RSHIFT:
      case IES_PLUS:
      case IES_NOT:
      case IES_MULTIPLY:
      case IES_DIVIDE:
      case IES_MOD:
      case IES_LPAREN:
      case IES_RPAREN:
      case IES_LBRAC:
      case IES_RBRAC:
      case IES_INTEGER:
      case IES_REGISTER:
      case IES_INIT:
      case IES_OFFSET:
        State = IES_MINUS;
        // push minus operator if it is not a negate operator
        if (CurrState == IES_REGISTER || CurrState == IES_RPAREN ||
            CurrState == IES_INTEGER || CurrState == IES_RBRAC ||
            CurrState == IES_OFFSET) {
          IC.pushOperator(IC_MINUS);
          NegativeAdditiveTerm = true;
          NegativeAdditiveTermLoc = MinusLoc;
        } else if (PrevState == IES_REGISTER && CurrState == IES_MULTIPLY) {
          // We have negate operator for Scale: it's illegal
          ErrMsg = "Scale can't be negative";
          return true;
        } else
          IC.pushOperator(IC_NEG);
        if (CurrState == IES_REGISTER && PrevState != IES_MULTIPLY) {
          // If we already have a BaseReg, then assume this is the IndexReg with
          // no explicit scale.
          if (!BaseReg) {
            BaseReg = TmpReg;
          } else {
            if (IndexReg)
              return regsUseUpError(ErrMsg);
            IndexReg = TmpReg;
            Scale = 0;
          }
        }
        break;
      }
      PrevState = CurrState;
      return false;
    }
    void onNot() {
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_OR:
      case IES_XOR:
      case IES_AND:
      case IES_EQ:
      case IES_NE:
      case IES_LT:
      case IES_LE:
      case IES_GT:
      case IES_GE:
      case IES_LSHIFT:
      case IES_RSHIFT:
      case IES_PLUS:
      case IES_MINUS:
      case IES_NOT:
      case IES_MULTIPLY:
      case IES_DIVIDE:
      case IES_MOD:
      case IES_LPAREN:
      case IES_LBRAC:
      case IES_INIT:
        State = IES_NOT;
        IC.pushOperator(IC_NOT);
        break;
      }
      PrevState = CurrState;
    }
    bool onRegister(MCRegister Reg, StringRef &ErrMsg) {
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_PLUS:
      case IES_MINUS:
      case IES_LPAREN:
      case IES_LBRAC:
        State = IES_REGISTER;
        TmpReg = Reg;
        IC.pushOperand(IC_REGISTER);
        break;
      case IES_MULTIPLY:
        // Index Register - Scale * Register
        if (PrevState == IES_INTEGER) {
          if (IndexReg)
            return regsUseUpError(ErrMsg);
          if (NegativeAdditiveTerm) {
            ErrMsg = "Scale can't be negative";
            return true;
          }
          State = IES_REGISTER;
          IndexReg = Reg;
          // Get the scale and replace the 'Scale * Register' with '0'.
          Scale = IC.popOperand();
          if (checkScale(Scale, ErrMsg))
            return true;
          IC.pushOperand(IC_IMM);
          IC.popOperator();
        } else {
          State = IES_ERROR;
        }
        break;
      }
      PrevState = CurrState;
      return false;
    }
    bool onIdentifierExpr(const MCExpr *SymRef, StringRef SymRefName,
                          const InlineAsmIdentifierInfo &IDInfo,
                          const AsmTypeInfo &Type, bool ParsingMSInlineAsm,
                          StringRef &ErrMsg) {
      // InlineAsm: Treat an enum value as an integer
      if (ParsingMSInlineAsm)
        if (IDInfo.isKind(InlineAsmIdentifierInfo::IK_EnumVal))
          return onInteger(IDInfo.Enum.EnumVal, ErrMsg);
      // Treat a symbolic constant like an integer
      if (auto *CE = dyn_cast<MCConstantExpr>(SymRef))
        return onInteger(CE->getValue(), ErrMsg);
      PrevState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_CAST:
      case IES_PLUS:
      case IES_MINUS:
      case IES_NOT:
      case IES_INIT:
      case IES_LBRAC:
      case IES_LPAREN:
        if (setSymRef(SymRef, SymRefName, ErrMsg))
          return true;
        if (!SymDifference && !DiffFold)
          MemExpr = true;
        State = IES_INTEGER;
        IC.pushOperand(IC_IMM, DiffFold.value_or(0));
        if (ParsingMSInlineAsm)
          Info = IDInfo;
        setTypeInfo(Type);
        break;
      }
      return false;
    }
    bool onInteger(int64_t TmpInt, StringRef &ErrMsg) {
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_PLUS:
      case IES_MINUS:
      case IES_NOT:
      case IES_OR:
      case IES_XOR:
      case IES_AND:
      case IES_EQ:
      case IES_NE:
      case IES_LT:
      case IES_LE:
      case IES_GT:
      case IES_GE:
      case IES_LSHIFT:
      case IES_RSHIFT:
      case IES_DIVIDE:
      case IES_MOD:
      case IES_MULTIPLY:
      case IES_LPAREN:
      case IES_INIT:
      case IES_LBRAC:
        State = IES_INTEGER;
        if (PrevState == IES_REGISTER && CurrState == IES_MULTIPLY) {
          // Index Register - Register * Scale
          if (IndexReg)
            return regsUseUpError(ErrMsg);
          if (NegativeAdditiveTerm) {
            ErrMsg = "Scale can't be negative";
            return true;
          }
          IndexReg = TmpReg;
          Scale = TmpInt;
          if (checkScale(Scale, ErrMsg))
            return true;
          // Get the scale and replace the 'Register * Scale' with '0'.
          IC.popOperator();
        } else {
          IC.pushOperand(IC_IMM, TmpInt);
        }
        break;
      }
      PrevState = CurrState;
      return false;
    }
    void onStar() {
      noteArith();
      PrevState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_REGISTER:
      case IES_RPAREN:
        State = IES_MULTIPLY;
        IC.pushOperator(IC_MULTIPLY);
        break;
      }
    }
    void onDivide() {
      noteArith();
      PrevState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_RPAREN:
        State = IES_DIVIDE;
        IC.pushOperator(IC_DIVIDE);
        break;
      }
    }
    void onMod() {
      noteArith();
      PrevState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_RPAREN:
        State = IES_MOD;
        IC.pushOperator(IC_MOD);
        break;
      }
    }
    bool onLBrac() {
      if (BracCount)
        return true;
      PrevState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_RBRAC:
      case IES_INTEGER:
      case IES_RPAREN:
        State = IES_PLUS;
        IC.pushOperator(IC_PLUS);
        CurType.Length = 1;
        CurType.Size = CurType.ElementSize;
        break;
      case IES_INIT:
      case IES_CAST:
        assert(!BracCount && "BracCount should be zero on parsing's start");
        State = IES_LBRAC;
        break;
      }
      MemExpr = true;
      BracketUsed = true;
      BracCount++;
      return false;
    }
    bool onRBrac(StringRef &ErrMsg) {
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_OFFSET:
      case IES_REGISTER:
      case IES_RPAREN:
        if (BracCount-- != 1) {
          ErrMsg = "unexpected bracket encountered";
          return true;
        }
        State = IES_RBRAC;
        if (CurrState == IES_REGISTER && PrevState != IES_MULTIPLY) {
          // If we already have a BaseReg, then assume this is the IndexReg with
          // no explicit scale.
          if (!BaseReg) {
            BaseReg = TmpReg;
          } else {
            if (IndexReg)
              return regsUseUpError(ErrMsg);
            if (NegativeAdditiveTerm) {
              ErrMsg = "Scale can't be negative";
              return true;
            }
            IndexReg = TmpReg;
            Scale = 0;
          }
        }
        NegativeAdditiveTerm = false;
        NegativeAdditiveTermLoc = SMLoc();
        break;
      }
      PrevState = CurrState;
      return false;
    }
    void onLParen() {
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_PLUS:
      case IES_MINUS:
      case IES_NOT:
      case IES_OR:
      case IES_XOR:
      case IES_AND:
      case IES_EQ:
      case IES_NE:
      case IES_LT:
      case IES_LE:
      case IES_GT:
      case IES_GE:
      case IES_LSHIFT:
      case IES_RSHIFT:
      case IES_MULTIPLY:
      case IES_DIVIDE:
      case IES_MOD:
      case IES_LPAREN:
      case IES_INIT:
      case IES_LBRAC:
        State = IES_LPAREN;
        IC.pushOperator(IC_LPAREN);
        break;
      }
      PrevState = CurrState;
    }
    bool onRParen(StringRef &ErrMsg) {
      IntelExprState CurrState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INTEGER:
      case IES_OFFSET:
      case IES_REGISTER:
      case IES_RBRAC:
      case IES_RPAREN:
        State = IES_RPAREN;
        // In the case of a multiply, onRegister has already set IndexReg
        // directly, with appropriate scale.
        // Otherwise if we just saw a register it has only been stored in
        // TmpReg, so we need to store it into the state machine.
        if (CurrState == IES_REGISTER && PrevState != IES_MULTIPLY) {
          // If we already have a BaseReg, then assume this is the IndexReg with
          // no explicit scale.
          if (!BaseReg) {
            BaseReg = TmpReg;
          } else {
            if (IndexReg)
              return regsUseUpError(ErrMsg);
            if (NegativeAdditiveTerm) {
              ErrMsg = "Scale can't be negative";
              return true;
            }
            IndexReg = TmpReg;
            Scale = 0;
          }
        }
        IC.pushOperator(IC_RPAREN);
        break;
      }
      PrevState = CurrState;
      return false;
    }
    bool onOffset(const MCExpr *Val, SMLoc OffsetLoc, StringRef ID,
                  const InlineAsmIdentifierInfo &IDInfo,
                  bool ParsingMSInlineAsm, StringRef &ErrMsg) {
      PrevState = State;
      switch (State) {
      default:
        ErrMsg = "unexpected offset operator expression";
        return true;
      case IES_MINUS:
        if (!DiffCtx || !OffsetOperator) {
          ErrMsg = "unexpected offset operator expression";
          return true;
        }
        [[fallthrough]];
      case IES_PLUS:
      case IES_INIT:
      case IES_LBRAC:
        if (setSymRef(Val, ID, ErrMsg))
          return true;
        // A difference folded to a constant leaves no offset to resolve.
        OffsetOperator = !DiffFold;
        OffsetOperatorLoc = OffsetLoc;
        State = IES_OFFSET;
        // As we cannot yet resolve the actual value (offset), we retain
        // the requested semantics by pushing a '0' to the operands stack
        IC.pushOperand(IC_IMM, DiffFold.value_or(0));
        if (ParsingMSInlineAsm) {
          Info = IDInfo;
        }
        break;
      }
      return false;
    }
    void onCast(AsmTypeInfo Info) {
      PrevState = State;
      switch (State) {
      default:
        State = IES_ERROR;
        break;
      case IES_INIT:
      case IES_LPAREN:
        setTypeInfo(Info);
        State = IES_CAST;
        break;
      }
    }
    void setTypeInfo(AsmTypeInfo Type) { CurType = Type; }
  };

  bool Error(SMLoc L, const Twine &Msg, SMRange Range = {},
             bool MatchingInlineAsm = false) {
    MCAsmParser &Parser = getParser();
    if (MatchingInlineAsm) {
      return false;
    }
    return Parser.Error(L, Msg, Range);
  }

  bool MatchRegisterByName(MCRegister &RegNo, StringRef RegName, SMLoc StartLoc,
                           SMLoc EndLoc);
  bool ParseRegister(MCRegister &RegNo, SMLoc &StartLoc, SMLoc &EndLoc,
                     bool RestoreOnFailure);

  std::unique_ptr<X86Operand> DefaultMemSIOperand(SMLoc Loc);
  std::unique_ptr<X86Operand> DefaultMemDIOperand(SMLoc Loc);
  bool IsSIReg(MCRegister Reg);
  MCRegister GetSIDIForRegClass(unsigned RegClassID, bool IsSIReg);
  void
  AddDefaultSrcDestOperands(OperandVector &Operands,
                            std::unique_ptr<llvm::MCParsedAsmOperand> &&Src,
                            std::unique_ptr<llvm::MCParsedAsmOperand> &&Dst);
  bool VerifyAndAdjustOperands(OperandVector &OrigOperands,
                               OperandVector &FinalOperands);
  bool parseOperand(OperandVector &Operands, StringRef Name);
  bool parseATTOperand(OperandVector &Operands);
  bool parseIntelOperand(OperandVector &Operands, StringRef Name);
  bool ParseIntelOffsetOperator(const MCExpr *&Val, StringRef &ID,
                                InlineAsmIdentifierInfo &Info, SMLoc &End);
  bool ParseIntelDotOperator(IntelExprStateMachine &SM, SMLoc &End);

  /// MASM "assume reg:ptr type": the type of the data a general purpose
  /// register points to, used for "[reg].field" and to size "[reg]".
  DenseMap<unsigned, std::string> MasmAssumedTypes;
  SmallVector<DenseMap<unsigned, std::string>, 2> MasmAssumeStack;
  bool parseDirectiveMasmAssume(SMLoc Loc);
  void pushMasmAssumptions() override {
    MasmAssumeStack.push_back(MasmAssumedTypes);
  }
  unsigned getMasmCodeSize() const override {
    return is64BitMode() ? 64 : is32BitMode() ? 32 : 16;
  }
  uint16_t getNasmSymSpecifier() const override { return X86::S_NASM_SYM; }
  bool UsedMasm16BitCode = false;
  bool usedMasm16BitCode() const override { return UsedMasm16BitCode; }
  void setMasmCodeSize(unsigned Bits) override {
    if (Bits == 16)
      UsedMasm16BitCode = true;
    if (Bits == 16 && !is16BitMode()) {
      SwitchMode(X86::Is16Bit);
      getTargetStreamer().emitCode16();
    } else if (Bits == 32 && !is32BitMode()) {
      SwitchMode(X86::Is32Bit);
      getTargetStreamer().emitCode32();
    }
  }
  void popMasmAssumptions() override {
    if (MasmAssumeStack.empty())
      return;
    MasmAssumedTypes = std::move(MasmAssumeStack.back());
    MasmAssumeStack.pop_back();
  }
  unsigned IdentifyIntelInlineAsmOperator(StringRef Name);
  unsigned ParseIntelInlineAsmOperator(unsigned OpKind);
  unsigned IdentifyMasmOperator(StringRef Name);
  bool ParseMasmOperator(unsigned OpKind, int64_t &Val);
  bool ParseRoundingModeOp(SMLoc Start, OperandVector &Operands);
  bool parseNasmOperand(OperandVector &Operands, StringRef Name);
  bool parseNasmMemory(OperandVector &Operands, StringRef Name, unsigned Size,
                       SMLoc Start);
  struct NasmEARegister {
    MCRegister Reg;
    int64_t Scale;
    bool ExplicitScale;
  };
  bool parseNasmAddressTerm(bool Negate, SmallVectorImpl<NasmEARegister> &Regs,
                            const MCExpr *&Disp, SMLoc &End);
  bool checkNasmAddressSize(MCRegister Base, MCRegister Index,
                            unsigned DispSize, SMLoc Loc);
  bool parseNasmAddressSum(SmallVectorImpl<NasmEARegister> &Regs,
                           const MCExpr *&Disp, SMLoc &End);
  bool isNasmRegisterGroup();
  bool parseCFlagsOp(OperandVector &Operands);
  bool parseNasmCFlags(OperandVector &Operands);
  bool setNasmPseudoPrefix(StringRef Prefix);
  bool ParseIntelNamedOperator(StringRef Name, IntelExprStateMachine &SM,
                               bool &ParseError, SMLoc &End);
  bool ParseMasmNamedOperator(StringRef Name, IntelExprStateMachine &SM,
                              bool &ParseError, SMLoc &End);
  void RewriteIntelExpression(IntelExprStateMachine &SM, SMLoc Start,
                              SMLoc End);
  bool ParseIntelExpression(IntelExprStateMachine &SM, SMLoc &End);
  bool ParseIntelInlineAsmIdentifier(const MCExpr *&Val, StringRef &Identifier,
                                     InlineAsmIdentifierInfo &Info,
                                     bool IsUnevaluatedOperand, SMLoc &End,
                                     bool IsParsingOffsetOperator = false);
  void tryParseOperandIdx(AsmToken::TokenKind PrevTK,
                          IntelExprStateMachine &SM);

  bool CheckDispOverflow(MCRegister BaseReg, MCRegister IndexReg,
                         const MCExpr *Disp, SMLoc Loc);

  bool ParseMemOperand(MCRegister SegReg, const MCExpr *Disp, SMLoc StartLoc,
                       SMLoc EndLoc, OperandVector &Operands);

  X86::CondCode ParseConditionCode(StringRef CCode);

  bool ParseIntelMemoryOperandSize(unsigned &Size, StringRef *SizeStr);
  bool CreateMemForMSInlineAsm(MCRegister SegReg, const MCExpr *Disp,
                               MCRegister BaseReg, MCRegister IndexReg,
                               unsigned Scale, bool NonAbsMem, SMLoc Start,
                               SMLoc End, unsigned Size, StringRef Identifier,
                               const InlineAsmIdentifierInfo &Info,
                               OperandVector &Operands);

  bool parseDirectiveArch();
  bool parseDirectiveNops(SMLoc L);
  bool parseDirectiveEven(SMLoc L);
  bool ParseDirectiveCode(StringRef IDVal, SMLoc L);

  /// CodeView FPO data directives.
  bool parseDirectiveFPOProc(SMLoc L);
  bool parseDirectiveFPOSetFrame(SMLoc L);
  bool parseDirectiveFPOPushReg(SMLoc L);
  bool parseDirectiveFPOStackAlloc(SMLoc L);
  bool parseDirectiveFPOStackAlign(SMLoc L);
  bool parseDirectiveFPOEndPrologue(SMLoc L);
  bool parseDirectiveFPOEndProc(SMLoc L);

  /// SEH directives.
  bool parseSEHRegisterNumber(unsigned RegClassID, MCRegister &RegNo);
  bool parseDirectiveSEHPushReg(SMLoc);
  bool parseDirectiveSEHPush2Regs(SMLoc, bool SwapRegs = false);
  bool parseDirectiveSEHSetFrame(SMLoc);
  bool parseDirectiveSEHSaveReg(SMLoc);
  bool parseDirectiveSEHSaveXMM(SMLoc);
  bool parseDirectiveSEHPushFrame(SMLoc);

  bool ensureMasmEpilogContext(SMLoc Loc);
  bool ensureMasmPrologContext(SMLoc Loc);

  unsigned checkTargetMatchPredicate(MCInst &Inst) override;

  bool validateInstruction(MCInst &Inst, const OperandVector &Ops);
  bool processInstruction(MCInst &Inst, const OperandVector &Ops);

  // Load Value Injection (LVI) Mitigations for machine code
  void emitWarningForSpecialLVIInstruction(SMLoc Loc);

  void flushPendingInstructions(MCStreamer &Out) override {
    flushHeldGasXRelease(Out);
  }
  void doBeforeLabelEmit(MCSymbol *Symbol, SMLoc IDLoc) override {
    flushHeldGasXRelease(getParser().getStreamer());
  }
  void onEndOfFile() override {
    flushHeldGasXRelease(getParser().getStreamer());
  }
  void applyLVICFIMitigation(MCInst &Inst, MCStreamer &Out);
  void applyLVILoadHardeningMitigation(MCInst &Inst, MCStreamer &Out);

  /// Wrapper around MCStreamer::emitInstruction(). Possibly adds
  /// instrumentation around Inst.
  void emitInstruction(MCInst &Inst, OperandVector &Operands, MCStreamer &Out);

  /// MASM /FPi: emit a floating-point instruction with the fixups that let an
  /// emulator library replace it. Returns false if Inst is not affected.
  bool emitEmulatedFPInstruction(MCInst &Inst, MCStreamer &Out);
  void checkNasmLockAndHle(MCInst &Inst, OperandVector &Operands,
                           ArrayRef<uint8_t> Pre, StringRef RepPfx);
  void emitNasmRepneJcc(MCInst &Inst, MCStreamer &Out,
                        SmallVectorImpl<uint8_t> &Pre, unsigned Mode);
  unsigned nasmFixedOpSize(const MCInst &Inst, unsigned Mode,
                           unsigned OpSize) const;
  bool emitNasmPrefixed(MCInst &Inst, MCStreamer &Out,
                        SmallVectorImpl<uint8_t> &Pre, unsigned OpSize);
  bool nasmPrefixFlags(const MCInst &Inst, ArrayRef<uint8_t> Pre, bool Has66,
                       unsigned &F, SmallVectorImpl<uint8_t> &Segs);
  bool emitNasmPrefixedText(
      MCInst &Inst, MCStreamer &Out, SmallVectorImpl<uint8_t> &Pre, bool Relax,
      bool Has66, bool Want66, bool HasW, bool WantW,
      function_ref<void(SmallVectorImpl<uint8_t> &)> SeparatePrefixes);
  int64_t mergeNasmPrefixes(const MCInst &Inst, ArrayRef<uint8_t> Pre,
                            const SmallVectorImpl<char> &Code, bool Has66,
                            bool Want66, bool HasW, bool WantW, bool DropRep,
                            SmallVectorImpl<uint8_t> &P,
                            SmallVectorImpl<char> &Rest);
  std::unique_ptr<MCCodeEmitter> FPEmitter;
  MCCodeEmitter *getEmitter();
  bool needsVEX3(const MCInst &Inst);

  bool matchAndEmitInstruction(SMLoc IDLoc, unsigned &Opcode,
                               OperandVector &Operands, MCStreamer &Out,
                               uint64_t &ErrorInfo,
                               bool MatchingInlineAsm) override;

  void fitNasmUnsignedByte(OperandVector &Operands, bool MatchingInlineAsm);
  void MatchFPUWaitAlias(SMLoc IDLoc, X86Operand &Op, OperandVector &Operands,
                         MCStreamer &Out, bool MatchingInlineAsm);

  bool ErrorMissingFeature(SMLoc IDLoc, const FeatureBitset &MissingFeatures,
                           bool MatchingInlineAsm);

  bool matchAndEmitATTInstruction(SMLoc IDLoc, unsigned &Opcode, MCInst &Inst,
                                  OperandVector &Operands, MCStreamer &Out,
                                  uint64_t &ErrorInfo, bool MatchingInlineAsm);

  bool matchAndEmitIntelInstruction(SMLoc IDLoc, unsigned &Opcode, MCInst &Inst,
                                    OperandVector &Operands, MCStreamer &Out,
                                    uint64_t &ErrorInfo,
                                    bool MatchingInlineAsm);

  bool omitRegisterFromClobberLists(MCRegister Reg) override;

  /// Parses AVX512 specific operand primitives: masked registers ({%k<NUM>}, {z})
  /// and memory broadcasting ({1to<NUM>}) primitives, updating Operands vector if required.
  /// return false if no parsing errors occurred, true otherwise.
  bool HandleAVX512Operand(OperandVector &Operands);

  bool ParseZ(std::unique_ptr<X86Operand> &Z, SMLoc StartLoc);

  bool is64BitMode() const {
    // FIXME: Can tablegen auto-generate this?
    return getSTI().hasFeature(X86::Is64Bit);
  }
  bool is32BitMode() const {
    // FIXME: Can tablegen auto-generate this?
    return getSTI().hasFeature(X86::Is32Bit);
  }
  bool is16BitMode() const {
    // FIXME: Can tablegen auto-generate this?
    return getSTI().hasFeature(X86::Is16Bit);
  }
  void SwitchMode(unsigned mode) {
    MCSubtargetInfo &STI = copySTI();
    FeatureBitset AllModes({X86::Is64Bit, X86::Is32Bit, X86::Is16Bit});
    FeatureBitset OldMode = STI.getFeatureBits() & AllModes;
    FeatureBitset FB = ComputeAvailableFeatures(
      STI.ToggleFeature(OldMode.flip(mode)));
    setAvailableFeatures(FB);

    assert(FeatureBitset({mode}) == (STI.getFeatureBits() & AllModes));
  }

  unsigned getPointerWidth() {
    if (is16BitMode()) return 16;
    if (is32BitMode()) return 32;
    if (is64BitMode()) return 64;
    llvm_unreachable("invalid mode");
  }

  bool isParsingIntelSyntax() {
    return getParser().getAssemblerDialect();
  }

  /// @name Auto-generated Matcher Functions
  /// {

#define GET_ASSEMBLER_HEADER
#include "X86GenAsmMatcher.inc"

  /// }

public:
  enum X86MatchResultTy {
    Match_Unsupported = FIRST_TARGET_MATCH_RESULT_TY,
#define GET_OPERAND_DIAGNOSTIC_TYPES
#include "X86GenAsmMatcher.inc"
  };

  X86AsmParser(const MCSubtargetInfo &sti, MCAsmParser &Parser,
               const MCInstrInfo &mii)
      : MCTargetAsmParser(sti, mii), InstInfo(nullptr), Code16GCC(false) {

    Parser.addAliasForDirective(".word", ".2byte");

    // Initialize the set of available features.
    setAvailableFeatures(ComputeAvailableFeatures(getSTI().getFeatureBits()));
  }

  bool parseRegister(MCRegister &Reg, SMLoc &StartLoc, SMLoc &EndLoc) override;
  ParseStatus tryParseRegister(MCRegister &Reg, SMLoc &StartLoc,
                               SMLoc &EndLoc) override;

  bool parsePrimaryExpr(const MCExpr *&Res, SMLoc &EndLoc) override;

  bool parseInstruction(ParseInstructionInfo &Info, StringRef Name,
                        SMLoc NameLoc, OperandVector &Operands) override;

  bool ParseDirective(AsmToken DirectiveID) override;
};
} // end anonymous namespace

#define GET_REGISTER_MATCHER
#define GET_SUBTARGET_FEATURE_NAME
#include "X86GenAsmMatcher.inc"

static bool CheckBaseRegAndIndexRegAndScale(MCRegister BaseReg,
                                            MCRegister IndexReg, unsigned Scale,
                                            bool Is64BitMode,
                                            StringRef &ErrMsg) {
  // If we have both a base register and an index register make sure they are
  // both 64-bit or 32-bit registers.
  // To support VSIB, IndexReg can be 128-bit or 256-bit registers.

  if (BaseReg &&
      !(BaseReg == X86::RIP || BaseReg == X86::EIP ||
        getX86MCRegisterClass(X86::GR16RegClassID).contains(BaseReg) ||
        getX86MCRegisterClass(X86::GR32RegClassID).contains(BaseReg) ||
        getX86MCRegisterClass(X86::GR64RegClassID).contains(BaseReg))) {
    ErrMsg = "invalid base+index expression";
    return true;
  }

  if (IndexReg &&
      !(IndexReg == X86::EIZ || IndexReg == X86::RIZ ||
        getX86MCRegisterClass(X86::GR16RegClassID).contains(IndexReg) ||
        getX86MCRegisterClass(X86::GR32RegClassID).contains(IndexReg) ||
        getX86MCRegisterClass(X86::GR64RegClassID).contains(IndexReg) ||
        getX86MCRegisterClass(X86::VR128XRegClassID).contains(IndexReg) ||
        getX86MCRegisterClass(X86::VR256XRegClassID).contains(IndexReg) ||
        getX86MCRegisterClass(X86::VR512RegClassID).contains(IndexReg))) {
    ErrMsg = "invalid base+index expression";
    return true;
  }

  if (((BaseReg == X86::RIP || BaseReg == X86::EIP) && IndexReg) ||
      IndexReg == X86::EIP || IndexReg == X86::RIP || IndexReg == X86::ESP ||
      IndexReg == X86::RSP) {
    ErrMsg = "invalid base+index expression";
    return true;
  }

  // Check for use of invalid 16-bit registers. Only BX/BP/SI/DI are allowed,
  // and then only in non-64-bit modes.
  if (getX86MCRegisterClass(X86::GR16RegClassID).contains(BaseReg) &&
      (Is64BitMode || (BaseReg != X86::BX && BaseReg != X86::BP &&
                       BaseReg != X86::SI && BaseReg != X86::DI))) {
    ErrMsg = "invalid 16-bit base register";
    return true;
  }

  if (!BaseReg &&
      getX86MCRegisterClass(X86::GR16RegClassID).contains(IndexReg)) {
    ErrMsg = "16-bit memory operand may not include only index register";
    return true;
  }

  if (BaseReg && IndexReg) {
    if (getX86MCRegisterClass(X86::GR64RegClassID).contains(BaseReg) &&
        (getX86MCRegisterClass(X86::GR16RegClassID).contains(IndexReg) ||
         getX86MCRegisterClass(X86::GR32RegClassID).contains(IndexReg) ||
         IndexReg == X86::EIZ)) {
      ErrMsg = "base register is 64-bit, but index register is not";
      return true;
    }
    if (getX86MCRegisterClass(X86::GR32RegClassID).contains(BaseReg) &&
        (getX86MCRegisterClass(X86::GR16RegClassID).contains(IndexReg) ||
         getX86MCRegisterClass(X86::GR64RegClassID).contains(IndexReg) ||
         IndexReg == X86::RIZ)) {
      ErrMsg = "base register is 32-bit, but index register is not";
      return true;
    }
    if (getX86MCRegisterClass(X86::GR16RegClassID).contains(BaseReg)) {
      if (getX86MCRegisterClass(X86::GR32RegClassID).contains(IndexReg) ||
          getX86MCRegisterClass(X86::GR64RegClassID).contains(IndexReg)) {
        ErrMsg = "base register is 16-bit, but index register is not";
        return true;
      }
      if ((BaseReg != X86::BX && BaseReg != X86::BP) ||
          (IndexReg != X86::SI && IndexReg != X86::DI)) {
        ErrMsg = "invalid 16-bit base/index register combination";
        return true;
      }
    }
  }

  // RIP/EIP-relative addressing is only supported in 64-bit mode.
  if (!Is64BitMode && (BaseReg == X86::RIP || BaseReg == X86::EIP)) {
    ErrMsg = "IP-relative addressing requires 64-bit mode";
    return true;
  }

  return checkScale(Scale, ErrMsg);
}

bool X86AsmParser::MatchRegisterByName(MCRegister &RegNo, StringRef RegName,
                                       SMLoc StartLoc, SMLoc EndLoc) {
  // If we encounter a %, ignore it. This code handles registers with and
  // without the prefix, unprefixed registers can occur in cfi directives.
  RegName.consume_front("%");

  RegNo = MatchRegisterName(RegName);

  // If the match failed, try the register name as lowercase.
  if (!RegNo)
    RegNo = MatchRegisterName(RegName.lower());

  // NASM spells the x87 stack registers st0 to st7.
  if (!RegNo && getParser().isParsingNasm() && RegName.size() == 3 &&
      RegName.take_front(2).equals_insensitive("st") && RegName[2] >= '0' &&
      RegName[2] <= '7') {
    static const MCPhysReg STRegs[] = {X86::ST0, X86::ST1, X86::ST2, X86::ST3,
                                       X86::ST4, X86::ST5, X86::ST6, X86::ST7};
    RegNo = STRegs[RegName[2] - '0'];
  }

  // The "flags" and "mxcsr" registers cannot be referenced directly.
  // Treat it as an identifier instead.
  if (isParsingMSInlineAsm() && isParsingIntelSyntax() &&
      (RegNo == X86::EFLAGS || RegNo == X86::MXCSR))
    RegNo = MCRegister();

  // NASM gives CR8 to CR15 outside 64-bit mode with LOCK in place of REX.R.
  bool NasmLockCR = getParser().checksNasmPrefixUse() && RegNo >= X86::CR8 &&
                    RegNo <= X86::CR15;
  // In a NASM memory reference they give an invalid effective address.
  bool NasmEA64 = InNasmEA && getParser().checksNasmPrefixUse() &&
                  getX86MCRegisterClass(X86::GR64RegClassID).contains(RegNo);
  if (!is64BitMode() && !NasmLockCR && !NasmEA64) {
    // FIXME: This should be done using Requires<Not64BitMode> and
    // Requires<In64BitMode> so "eiz" usage in 64-bit instructions can be also
    // checked.
    if (RegNo == X86::RIZ || RegNo == X86::RIP ||
        getX86MCRegisterClass(X86::GR64RegClassID).contains(RegNo) ||
        X86II::isX86_64NonExtLowByteReg(RegNo) ||
        X86II::isX86_64ExtendedReg(RegNo)) {
      return Error(StartLoc,
                   "register %" + RegName + " is only available in 64-bit mode",
                   SMRange(StartLoc, EndLoc));
    }
  }

  if (X86II::isApxExtendedReg(RegNo))
    UseApxExtendedReg = true;

  // If this is "db[0-15]", match it as an alias
  // for dr[0-15].
  if (!RegNo && RegName.starts_with("db")) {
    if (RegName.size() == 3) {
      switch (RegName[2]) {
      case '0':
        RegNo = X86::DR0;
        break;
      case '1':
        RegNo = X86::DR1;
        break;
      case '2':
        RegNo = X86::DR2;
        break;
      case '3':
        RegNo = X86::DR3;
        break;
      case '4':
        RegNo = X86::DR4;
        break;
      case '5':
        RegNo = X86::DR5;
        break;
      case '6':
        RegNo = X86::DR6;
        break;
      case '7':
        RegNo = X86::DR7;
        break;
      case '8':
        RegNo = X86::DR8;
        break;
      case '9':
        RegNo = X86::DR9;
        break;
      }
    } else if (RegName.size() == 4 && RegName[2] == '1') {
      switch (RegName[3]) {
      case '0':
        RegNo = X86::DR10;
        break;
      case '1':
        RegNo = X86::DR11;
        break;
      case '2':
        RegNo = X86::DR12;
        break;
      case '3':
        RegNo = X86::DR13;
        break;
      case '4':
        RegNo = X86::DR14;
        break;
      case '5':
        RegNo = X86::DR15;
        break;
      }
    }
  }

  if (!RegNo) {
    if (isParsingIntelSyntax())
      return true;
    return Error(StartLoc, "invalid register name", SMRange(StartLoc, EndLoc));
  }
  return false;
}

bool X86AsmParser::ParseRegister(MCRegister &RegNo, SMLoc &StartLoc,
                                 SMLoc &EndLoc, bool RestoreOnFailure) {
  MCAsmParser &Parser = getParser();
  AsmLexer &Lexer = getLexer();
  RegNo = MCRegister();

  SmallVector<AsmToken, 5> Tokens;
  auto OnFailure = [RestoreOnFailure, &Lexer, &Tokens]() {
    if (RestoreOnFailure) {
      while (!Tokens.empty()) {
        Lexer.UnLex(Tokens.pop_back_val());
      }
    }
  };

  const AsmToken &PercentTok = Parser.getTok();
  StartLoc = PercentTok.getLoc();

  // If we encounter a %, ignore it. This code handles registers with and
  // without the prefix, unprefixed registers can occur in cfi directives.
  if (!isParsingIntelSyntax() && PercentTok.is(AsmToken::Percent)) {
    Tokens.push_back(PercentTok);
    Parser.Lex(); // Eat percent token.
  }

  const AsmToken &Tok = Parser.getTok();
  EndLoc = Tok.getEndLoc();

  if (Tok.isNot(AsmToken::Identifier)) {
    OnFailure();
    if (isParsingIntelSyntax()) return true;
    return Error(StartLoc, "invalid register name",
                 SMRange(StartLoc, EndLoc));
  }

  if (MatchRegisterByName(RegNo, Tok.getString(), StartLoc, EndLoc)) {
    OnFailure();
    return true;
  }

  // Parse "%st" as "%st(0)" and "%st(1)", which is multiple tokens.
  if (RegNo == X86::ST0) {
    Tokens.push_back(Tok);
    Parser.Lex(); // Eat 'st'

    // Check to see if we have '(4)' after %st.
    if (Lexer.isNot(AsmToken::LParen))
      return false;
    // Lex the paren.
    Tokens.push_back(Parser.getTok());
    Parser.Lex();

    const AsmToken &IntTok = Parser.getTok();
    if (IntTok.isNot(AsmToken::Integer)) {
      OnFailure();
      return Error(IntTok.getLoc(), "expected stack index");
    }
    switch (IntTok.getIntVal()) {
    case 0: RegNo = X86::ST0; break;
    case 1: RegNo = X86::ST1; break;
    case 2: RegNo = X86::ST2; break;
    case 3: RegNo = X86::ST3; break;
    case 4: RegNo = X86::ST4; break;
    case 5: RegNo = X86::ST5; break;
    case 6: RegNo = X86::ST6; break;
    case 7: RegNo = X86::ST7; break;
    default:
      OnFailure();
      return Error(IntTok.getLoc(), "invalid stack index");
    }

    // Lex IntTok
    Tokens.push_back(IntTok);
    Parser.Lex();
    if (Lexer.isNot(AsmToken::RParen)) {
      OnFailure();
      return Error(Parser.getTok().getLoc(), "expected ')'");
    }

    EndLoc = Parser.getTok().getEndLoc();
    Parser.Lex(); // Eat ')'
    return false;
  }

  EndLoc = Parser.getTok().getEndLoc();

  if (!RegNo) {
    OnFailure();
    if (isParsingIntelSyntax()) return true;
    return Error(StartLoc, "invalid register name",
                 SMRange(StartLoc, EndLoc));
  }

  Parser.Lex(); // Eat identifier token.
  return false;
}

bool X86AsmParser::parseRegister(MCRegister &Reg, SMLoc &StartLoc,
                                 SMLoc &EndLoc) {
  return ParseRegister(Reg, StartLoc, EndLoc, /*RestoreOnFailure=*/false);
}

ParseStatus X86AsmParser::tryParseRegister(MCRegister &Reg, SMLoc &StartLoc,
                                           SMLoc &EndLoc) {
  bool Result = ParseRegister(Reg, StartLoc, EndLoc, /*RestoreOnFailure=*/true);
  bool PendingErrors = getParser().hasPendingError();
  getParser().clearPendingErrors();
  if (PendingErrors)
    return ParseStatus::Failure;
  if (Result)
    return ParseStatus::NoMatch;
  return ParseStatus::Success;
}

std::unique_ptr<X86Operand> X86AsmParser::DefaultMemSIOperand(SMLoc Loc) {
  bool Parse32 = is32BitMode() || Code16GCC;
  MCRegister Basereg =
      is64BitMode() ? X86::RSI : (Parse32 ? X86::ESI : X86::SI);
  const MCExpr *Disp = MCConstantExpr::create(0, getContext());
  return X86Operand::CreateMem(getPointerWidth(), /*SegReg=*/0, Disp,
                               /*BaseReg=*/Basereg, /*IndexReg=*/0, /*Scale=*/1,
                               Loc, Loc, 0);
}

std::unique_ptr<X86Operand> X86AsmParser::DefaultMemDIOperand(SMLoc Loc) {
  bool Parse32 = is32BitMode() || Code16GCC;
  MCRegister Basereg =
      is64BitMode() ? X86::RDI : (Parse32 ? X86::EDI : X86::DI);
  const MCExpr *Disp = MCConstantExpr::create(0, getContext());
  return X86Operand::CreateMem(getPointerWidth(), /*SegReg=*/0, Disp,
                               /*BaseReg=*/Basereg, /*IndexReg=*/0, /*Scale=*/1,
                               Loc, Loc, 0);
}

bool X86AsmParser::IsSIReg(MCRegister Reg) {
  switch (Reg.id()) {
  default: llvm_unreachable("Only (R|E)SI and (R|E)DI are expected!");
  case X86::RSI:
  case X86::ESI:
  case X86::SI:
    return true;
  case X86::RDI:
  case X86::EDI:
  case X86::DI:
    return false;
  }
}

MCRegister X86AsmParser::GetSIDIForRegClass(unsigned RegClassID, bool IsSIReg) {
  switch (RegClassID) {
  default: llvm_unreachable("Unexpected register class");
  case X86::GR64RegClassID:
    return IsSIReg ? X86::RSI : X86::RDI;
  case X86::GR32RegClassID:
    return IsSIReg ? X86::ESI : X86::EDI;
  case X86::GR16RegClassID:
    return IsSIReg ? X86::SI : X86::DI;
  }
}

void X86AsmParser::AddDefaultSrcDestOperands(
    OperandVector& Operands, std::unique_ptr<llvm::MCParsedAsmOperand> &&Src,
    std::unique_ptr<llvm::MCParsedAsmOperand> &&Dst) {
  if (isParsingIntelSyntax()) {
    Operands.push_back(std::move(Dst));
    Operands.push_back(std::move(Src));
  }
  else {
    Operands.push_back(std::move(Src));
    Operands.push_back(std::move(Dst));
  }
}

bool X86AsmParser::VerifyAndAdjustOperands(OperandVector &OrigOperands,
                                           OperandVector &FinalOperands) {

  if (OrigOperands.size() > 1) {
    // Check if sizes match, OrigOperands also contains the instruction name
    assert(OrigOperands.size() == FinalOperands.size() + 1 &&
           "Operand size mismatch");

    SmallVector<std::pair<SMLoc, std::string>, 2> Warnings;
    // Verify types match
    int RegClassID = -1;
    for (unsigned int i = 0; i < FinalOperands.size(); ++i) {
      X86Operand &OrigOp = static_cast<X86Operand &>(*OrigOperands[i + 1]);
      X86Operand &FinalOp = static_cast<X86Operand &>(*FinalOperands[i]);

      if (FinalOp.isReg() &&
          (!OrigOp.isReg() || FinalOp.getReg() != OrigOp.getReg()))
        // Return false and let a normal complaint about bogus operands happen
        return false;

      if (FinalOp.isMem()) {

        if (!OrigOp.isMem())
          // Return false and let a normal complaint about bogus operands happen
          return false;

        MCRegister OrigReg = OrigOp.Mem.BaseReg;
        MCRegister FinalReg = FinalOp.Mem.BaseReg;

        // If we've already encounterd a register class, make sure all register
        // bases are of the same register class
        if (RegClassID != -1 &&
            !getX86MCRegisterClass(RegClassID).contains(OrigReg)) {
          return Error(OrigOp.getStartLoc(),
                       "mismatching source and destination index registers");
        }

        if (getX86MCRegisterClass(X86::GR64RegClassID).contains(OrigReg))
          RegClassID = X86::GR64RegClassID;
        else if (getX86MCRegisterClass(X86::GR32RegClassID).contains(OrigReg))
          RegClassID = X86::GR32RegClassID;
        else if (getX86MCRegisterClass(X86::GR16RegClassID).contains(OrigReg))
          RegClassID = X86::GR16RegClassID;
        else
          // Unexpected register class type
          // Return false and let a normal complaint about bogus operands happen
          return false;

        bool IsSI = IsSIReg(FinalReg);
        FinalReg = GetSIDIForRegClass(RegClassID, IsSI);

        if (FinalReg != OrigReg) {
          std::string RegName = IsSI ? "ES:(R|E)SI" : "ES:(R|E)DI";
          Warnings.push_back(std::make_pair(
              OrigOp.getStartLoc(),
              "memory operand is only for determining the size, " + RegName +
                  " will be used for the location"));
        }

        FinalOp.Mem.Size = OrigOp.Mem.Size;
        FinalOp.Mem.SegReg = OrigOp.Mem.SegReg;
        FinalOp.Mem.BaseReg = FinalReg;
      }
    }

    // Produce warnings only if all the operands passed the adjustment - prevent
    // legal cases like "movsd (%rax), %xmm0" mistakenly produce warnings
    for (auto &WarningMsg : Warnings) {
      Warning(WarningMsg.first, WarningMsg.second);
    }

    // Remove old operands
    for (unsigned int i = 0; i < FinalOperands.size(); ++i)
      OrigOperands.pop_back();
  }
  // OrigOperands.append(FinalOperands.begin(), FinalOperands.end());
  for (auto &Op : FinalOperands)
    OrigOperands.push_back(std::move(Op));

  return false;
}

bool X86AsmParser::parseOperand(OperandVector &Operands, StringRef Name) {
  if (getParser().isParsingNasm())
    return parseNasmOperand(Operands, Name);
  if (isParsingIntelSyntax())
    return parseIntelOperand(Operands, Name);

  return parseATTOperand(Operands);
}

bool X86AsmParser::CreateMemForMSInlineAsm(
    MCRegister SegReg, const MCExpr *Disp, MCRegister BaseReg,
    MCRegister IndexReg, unsigned Scale, bool NonAbsMem, SMLoc Start, SMLoc End,
    unsigned Size, StringRef Identifier, const InlineAsmIdentifierInfo &Info,
    OperandVector &Operands) {
  // If we found a decl other than a VarDecl, then assume it is a FuncDecl or
  // some other label reference.
  if (Info.isKind(InlineAsmIdentifierInfo::IK_Label)) {
    // Create an absolute memory reference in order to match against
    // instructions taking a PC relative operand.
    Operands.push_back(X86Operand::CreateMem(getPointerWidth(), Disp, Start,
                                             End, Size, Identifier,
                                             Info.Label.Decl));
    return false;
  }
  // We either have a direct symbol reference, or an offset from a symbol.  The
  // parser always puts the symbol on the LHS, so look there for size
  // calculation purposes.
  unsigned FrontendSize = 0;
  void *Decl = nullptr;
  bool IsGlobalLV = false;
  if (Info.isKind(InlineAsmIdentifierInfo::IK_Var)) {
    // Size is in terms of bits in this context.
    FrontendSize = Info.Var.Type * 8;
    Decl = Info.Var.Decl;
    IsGlobalLV = Info.Var.IsGlobalLV;
  }
  // It is widely common for MS InlineAsm to use a global variable and one/two
  // registers in a mmory expression, and though unaccessible via rip/eip.
  if (IsGlobalLV) {
    if (BaseReg || IndexReg) {
      Operands.push_back(X86Operand::CreateMem(getPointerWidth(), Disp, Start,
                                               End, Size, Identifier, Decl, 0,
                                               BaseReg && IndexReg));
      return false;
    }
    if (NonAbsMem)
      BaseReg = 1; // Make isAbsMem() false
  }
  Operands.push_back(X86Operand::CreateMem(
      getPointerWidth(), SegReg, Disp, BaseReg, IndexReg, Scale, Start, End,
      Size,
      /*DefaultBaseReg=*/X86::RIP, Identifier, Decl, FrontendSize));
  return false;
}

// Some binary bitwise operators have a named synonymous
// Query a candidate string for being such a named operator
// and if so - invoke the appropriate handler
bool X86AsmParser::ParseIntelNamedOperator(StringRef Name,
                                           IntelExprStateMachine &SM,
                                           bool &ParseError, SMLoc &End) {
  // A named operator should be either lower or upper case, but not a mix...
  // except in MASM, which uses full case-insensitivity.
  if (Name != Name.lower() && Name != Name.upper() &&
      !getParser().isParsingMasm())
    return false;
  if (Name.equals_insensitive("not")) {
    SM.onNot();
  } else if (Name.equals_insensitive("or")) {
    SM.onOr();
  } else if (Name.equals_insensitive("shl")) {
    SM.onLShift();
  } else if (Name.equals_insensitive("shr")) {
    SM.onRShift();
  } else if (Name.equals_insensitive("xor")) {
    SM.onXor();
  } else if (Name.equals_insensitive("and")) {
    SM.onAnd();
  } else if (Name.equals_insensitive("mod")) {
    SM.onMod();
  } else if (Name.equals_insensitive("offset")) {
    SMLoc OffsetLoc = getTok().getLoc();
    const MCExpr *Val = nullptr;
    StringRef ID;
    InlineAsmIdentifierInfo Info;
    ParseError = ParseIntelOffsetOperator(Val, ID, Info, End);
    if (ParseError)
      return true;
    StringRef ErrMsg;
    ParseError =
        SM.onOffset(Val, OffsetLoc, ID, Info, isParsingMSInlineAsm(), ErrMsg);
    if (ParseError)
      return Error(SMLoc::getFromPointer(Name.data()), ErrMsg);
  } else if (getParser().isParsingMasm() &&
             (Name.equals_insensitive("imagerel") ||
              Name.equals_insensitive("sectionrel") ||
              Name.equals_insensitive("seg"))) {
    // MASM IMAGEREL/SECTIONREL: an immediate relocated relative to the image
    // base or to the containing section, like OFFSET. SEG yields the index
    // of the section holding the symbol, which COFF calls its segment.
    SMLoc OffsetLoc = getTok().getLoc();
    const MCExpr *Val = nullptr;
    StringRef ID;
    InlineAsmIdentifierInfo Info;
    ParseError = ParseIntelOffsetOperator(Val, ID, Info, End);
    if (ParseError)
      return true;
    if (const auto *SRE = dyn_cast<MCSymbolRefExpr>(Val)) {
      if (SRE->getSpecifier() == 0)
        Val = MCSymbolRefExpr::create(&SRE->getSymbol(),
                                      Name.equals_insensitive("imagerel")
                                          ? MCSymbolRefExpr::VK_COFF_IMGREL32
                                      : Name.equals_insensitive("seg")
                                          ? uint16_t(X86::S_COFF_SECIDX)
                                          : uint16_t(X86::S_COFF_SECREL),
                                      getContext());
    }
    StringRef ErrMsg;
    ParseError =
        SM.onOffset(Val, OffsetLoc, ID, Info, isParsingMSInlineAsm(), ErrMsg);
    if (ParseError)
      return Error(SMLoc::getFromPointer(Name.data()), ErrMsg);
    return true;
  } else {
    return false;
  }
  if (!Name.equals_insensitive("offset"))
    End = consumeToken();
  return true;
}
bool X86AsmParser::ParseMasmNamedOperator(StringRef Name,
                                          IntelExprStateMachine &SM,
                                          bool &ParseError, SMLoc &End) {
  if (Name.equals_insensitive("eq")) {
    SM.onEq();
  } else if (Name.equals_insensitive("ne")) {
    SM.onNE();
  } else if (Name.equals_insensitive("lt")) {
    SM.onLT();
  } else if (Name.equals_insensitive("le")) {
    SM.onLE();
  } else if (Name.equals_insensitive("gt")) {
    SM.onGT();
  } else if (Name.equals_insensitive("ge")) {
    SM.onGE();
  } else {
    return false;
  }
  End = consumeToken();
  return true;
}

// Check if current intel expression append after an operand.
// Like: [Operand][Intel Expression]
void X86AsmParser::tryParseOperandIdx(AsmToken::TokenKind PrevTK,
                                      IntelExprStateMachine &SM) {
  if (PrevTK != AsmToken::RBrac)
    return;

  SM.setAppendAfterOperand();
}

bool X86AsmParser::ParseIntelExpression(IntelExprStateMachine &SM, SMLoc &End) {
  MCAsmParser &Parser = getParser();
  StringRef ErrMsg;

  AsmToken::TokenKind PrevTK = AsmToken::Error;

  if (getContext().getObjectFileInfo()->isPositionIndependent())
    SM.setPIC();

  bool Done = false;
  while (!Done) {
    // Get a fresh reference on each loop iteration in case the previous
    // iteration moved the token storage during UnLex().
    const AsmToken &Tok = Parser.getTok();

    bool UpdateLocLex = true;
    AsmToken::TokenKind TK = getLexer().getKind();

    switch (TK) {
    default:
      if ((Done = SM.isValidEndState()))
        break;
      return Error(Tok.getLoc(), "unknown token in expression");
    case AsmToken::Error:
      return Error(getLexer().getErrLoc(), getLexer().getErr());
      break;
    case AsmToken::Real:
      // DotOperator: [ebx].0
      UpdateLocLex = false;
      if (ParseIntelDotOperator(SM, End))
        return true;
      break;
    case AsmToken::Dot:
      if (!Parser.isParsingMasm()) {
        if ((Done = SM.isValidEndState()))
          break;
        return Error(Tok.getLoc(), "unknown token in expression");
      }
      // MASM allows spaces around the dot operator (e.g., "var . x")
      Lex();
      UpdateLocLex = false;
      if (ParseIntelDotOperator(SM, End))
        return true;
      break;
    case AsmToken::Dollar:
      if (!Parser.isParsingMasm()) {
        if ((Done = SM.isValidEndState()))
          break;
        return Error(Tok.getLoc(), "unknown token in expression");
      }
      [[fallthrough]];
    case AsmToken::String: {
      if (Parser.isParsingMasm()) {
        // MASM parsers handle strings in expressions as constants.
        SMLoc ValueLoc = Tok.getLoc();
        int64_t Res;
        const MCExpr *Val;
        if (Parser.parsePrimaryExpr(Val, End, nullptr))
          return true;
        UpdateLocLex = false;
        if (!Val->evaluateAsAbsolute(Res, getStreamer().getAssemblerPtr()))
          return Error(ValueLoc, "expected absolute value");
        if (SM.onInteger(Res, ErrMsg))
          return Error(SM.getErrorLoc(ValueLoc), ErrMsg);
        break;
      }
      [[fallthrough]];
    }
    case AsmToken::At:
    case AsmToken::Identifier: {
      SMLoc IdentLoc = Tok.getLoc();
      StringRef Identifier = Tok.getString();
      UpdateLocLex = false;
      if (Parser.isParsingMasm()) {
        size_t DotOffset = Identifier.find_first_of('.');
        if (DotOffset != StringRef::npos) {
          consumeToken();
          StringRef LHS = Identifier.slice(0, DotOffset);
          StringRef Dot = Identifier.substr(DotOffset, 1);
          StringRef RHS = Identifier.substr(DotOffset + 1);
          if (!RHS.empty()) {
            getLexer().UnLex(AsmToken(AsmToken::Identifier, RHS));
          }
          getLexer().UnLex(AsmToken(AsmToken::Dot, Dot));
          if (!LHS.empty()) {
            getLexer().UnLex(AsmToken(AsmToken::Identifier, LHS));
          }
          break;
        }
      }
      // (MASM only) <TYPE> PTR operator
      if (Parser.isParsingMasm()) {
        const AsmToken &NextTok = getLexer().peekTok();
        if (NextTok.is(AsmToken::Identifier) &&
            NextTok.getIdentifier().equals_insensitive("ptr")) {
          AsmTypeInfo Info;
          if (Parser.lookUpType(Identifier, Info))
            return Error(Tok.getLoc(), "unknown type");
          SM.onCast(Info);
          // Eat type and PTR.
          consumeToken();
          End = consumeToken();
          break;
        }
      }
      // Register, or (MASM only) <register>.<field>
      MCRegister Reg;
      if (Tok.is(AsmToken::Identifier)) {
        if (!ParseRegister(Reg, IdentLoc, End, /*RestoreOnFailure=*/true)) {
          if (SM.onRegister(Reg, ErrMsg))
            return Error(SM.getErrorLoc(IdentLoc), ErrMsg);
          break;
        }
        if (Parser.isParsingMasm()) {
          const std::pair<StringRef, StringRef> IDField =
              Tok.getString().split('.');
          const StringRef ID = IDField.first, Field = IDField.second;
          SMLoc IDEndLoc = SMLoc::getFromPointer(ID.data() + ID.size());
          if (!Field.empty() &&
              !MatchRegisterByName(Reg, ID, IdentLoc, IDEndLoc)) {
            if (SM.onRegister(Reg, ErrMsg))
              return Error(SM.getErrorLoc(IdentLoc), ErrMsg);

            AsmFieldInfo Info;
            SMLoc FieldStartLoc = SMLoc::getFromPointer(Field.data());
            if (Parser.lookUpField(Field, Info))
              return Error(FieldStartLoc, "unknown offset");
            else if (SM.onPlus(ErrMsg))
              return Error(getTok().getLoc(), ErrMsg);
            else if (SM.onInteger(Info.Offset, ErrMsg))
              return Error(SM.getErrorLoc(IdentLoc), ErrMsg);
            SM.setTypeInfo(Info.Type);

            End = consumeToken();
            break;
          }
        }
      }
      // Operator synonymous ("not", "or" etc.)
      bool ParseError = false;
      if (ParseIntelNamedOperator(Identifier, SM, ParseError, End)) {
        if (ParseError)
          return true;
        break;
      }
      if (Parser.isParsingMasm() &&
          ParseMasmNamedOperator(Identifier, SM, ParseError, End)) {
        if (ParseError)
          return true;
        break;
      }
      // Symbol reference, when parsing assembly content
      InlineAsmIdentifierInfo Info;
      AsmFieldInfo FieldInfo;
      const MCExpr *Val;
      if (isParsingMSInlineAsm() || Parser.isParsingMasm()) {
        // MS Dot Operator expression
        if (Identifier.contains('.') &&
            (PrevTK == AsmToken::RBrac || PrevTK == AsmToken::RParen)) {
          if (ParseIntelDotOperator(SM, End))
            return true;
          break;
        }
      }
      if (isParsingMSInlineAsm()) {
        // MS InlineAsm operators (TYPE/LENGTH/SIZE)
        if (unsigned OpKind = IdentifyIntelInlineAsmOperator(Identifier)) {
          if (int64_t Val = ParseIntelInlineAsmOperator(OpKind)) {
            if (SM.onInteger(Val, ErrMsg))
              return Error(SM.getErrorLoc(IdentLoc), ErrMsg);
          } else {
            return true;
          }
          break;
        }
        // MS InlineAsm identifier
        // Call parseIdentifier() to combine @ with the identifier behind it.
        if (TK == AsmToken::At && Parser.parseIdentifier(Identifier))
          return Error(IdentLoc, "expected identifier");
        if (ParseIntelInlineAsmIdentifier(Val, Identifier, Info, false, End))
          return true;
        else if (SM.onIdentifierExpr(Val, Identifier, Info, FieldInfo.Type,
                                     true, ErrMsg))
          return Error(SM.getErrorLoc(IdentLoc), ErrMsg);
        break;
      }
      if (Parser.isParsingMasm()) {
        if (unsigned OpKind = IdentifyMasmOperator(Identifier)) {
          int64_t Val;
          if (ParseMasmOperator(OpKind, Val))
            return true;
          if (SM.onInteger(Val, ErrMsg))
            return Error(SM.getErrorLoc(IdentLoc), ErrMsg);
          break;
        }
        if (!getParser().lookUpType(Identifier, FieldInfo.Type)) {
          // Field offset immediate; <TYPE>.<field specification>
          Lex(); // eat type
          bool EndDot = parseOptionalToken(AsmToken::Dot);
          while (EndDot || (getTok().is(AsmToken::Identifier) &&
                            getTok().getString().starts_with("."))) {
            getParser().parseIdentifier(Identifier);
            if (!EndDot)
              Identifier.consume_front(".");
            EndDot = Identifier.consume_back(".");
            if (getParser().lookUpField(FieldInfo.Type.Name, Identifier,
                                        FieldInfo)) {
              SMLoc IDEnd =
                  SMLoc::getFromPointer(Identifier.data() + Identifier.size());
              return Error(IdentLoc, "Unable to lookup field reference!",
                           SMRange(IdentLoc, IDEnd));
            }
            if (!EndDot)
              EndDot = parseOptionalToken(AsmToken::Dot);
          }
          if (SM.onInteger(FieldInfo.Offset, ErrMsg))
            return Error(SM.getErrorLoc(IdentLoc), ErrMsg);
          break;
        }
      }
      if (getParser().parsePrimaryExpr(Val, End, &FieldInfo.Type)) {
        return Error(Tok.getLoc(), "Unexpected identifier!");
      } else if (SM.onIdentifierExpr(Val, Identifier, Info, FieldInfo.Type,
                                     false, ErrMsg)) {
        return Error(SM.getErrorLoc(IdentLoc), ErrMsg);
      }
      break;
    }
    case AsmToken::Integer: {
      // Look for 'b' or 'f' following an Integer as a directional label
      SMLoc Loc = getTok().getLoc();
      int64_t IntVal = getTok().getIntVal();
      End = consumeToken();
      UpdateLocLex = false;
      if (getLexer().getKind() == AsmToken::Identifier) {
        StringRef IDVal = getTok().getString();
        if (IDVal == "f" || IDVal == "b") {
          MCSymbol *Sym =
              getContext().getDirectionalLocalSymbol(IntVal, IDVal == "b");
          auto Variant = X86::S_None;
          const MCExpr *Val =
              MCSymbolRefExpr::create(Sym, Variant, getContext());
          if (IDVal == "b" && Sym->isUndefined())
            return Error(Loc, "invalid reference to undefined symbol");
          StringRef Identifier = Sym->getName();
          InlineAsmIdentifierInfo Info;
          AsmTypeInfo Type;
          if (SM.onIdentifierExpr(Val, Identifier, Info, Type,
                                  isParsingMSInlineAsm(), ErrMsg))
            return Error(SM.getErrorLoc(Loc), ErrMsg);
          End = consumeToken();
        } else {
          if (SM.onInteger(IntVal, ErrMsg))
            return Error(SM.getErrorLoc(Loc), ErrMsg);
        }
      } else {
        if (SM.onInteger(IntVal, ErrMsg))
          return Error(SM.getErrorLoc(Loc), ErrMsg);
      }
      break;
    }
    case AsmToken::Plus:
      if (SM.onPlus(ErrMsg))
        return Error(getTok().getLoc(), ErrMsg);
      break;
    case AsmToken::Minus:
      if (SM.onMinus(getTok().getLoc(), ErrMsg))
        return Error(SM.getErrorLoc(getTok().getLoc()), ErrMsg);
      break;
    case AsmToken::Tilde:   SM.onNot(); break;
    case AsmToken::Star:    SM.onStar(); break;
    case AsmToken::Slash:   SM.onDivide(); break;
    case AsmToken::Percent: SM.onMod(); break;
    case AsmToken::Pipe:    SM.onOr(); break;
    case AsmToken::Caret:   SM.onXor(); break;
    case AsmToken::Amp:     SM.onAnd(); break;
    case AsmToken::LessLess:
                            SM.onLShift(); break;
    case AsmToken::GreaterGreater:
                            SM.onRShift(); break;
    case AsmToken::LBrac:
      if (SM.onLBrac())
        return Error(Tok.getLoc(), "unexpected bracket encountered");
      tryParseOperandIdx(PrevTK, SM);
      break;
    case AsmToken::RBrac:
      if (SM.onRBrac(ErrMsg)) {
        return Error(SM.getErrorLoc(Tok.getLoc()), ErrMsg);
      }
      break;
    case AsmToken::LParen:  SM.onLParen(); break;
    case AsmToken::RParen:
      if (SM.onRParen(ErrMsg)) {
        return Error(SM.getErrorLoc(Tok.getLoc()), ErrMsg);
      }
      break;
    }
    if (SM.hadError())
      return Error(Tok.getLoc(), "unknown token in expression");

    if (!Done && UpdateLocLex)
      End = consumeToken();

    PrevTK = TK;
  }
  if (SM.hasArithOnDifference())
    return Error(End, "an address difference that is not known until layout "
                      "can only be added to or subtracted from; define it "
                      "with EQU after both labels");
  return false;
}

void X86AsmParser::RewriteIntelExpression(IntelExprStateMachine &SM,
                                          SMLoc Start, SMLoc End) {
  SMLoc Loc = Start;
  unsigned ExprLen = End.getPointer() - Start.getPointer();
  // Skip everything before a symbol displacement (if we have one)
  if (SM.getSym() && !SM.isOffsetOperator()) {
    StringRef SymName = SM.getSymName();
    if (unsigned Len = SymName.data() - Start.getPointer())
      InstInfo->AsmRewrites->emplace_back(AOK_Skip, Start, Len);
    Loc = SMLoc::getFromPointer(SymName.data() + SymName.size());
    ExprLen = End.getPointer() - (SymName.data() + SymName.size());
    // If we have only a symbol than there's no need for complex rewrite,
    // simply skip everything after it
    if (!(SM.getBaseReg() || SM.getIndexReg() || SM.getImm())) {
      if (ExprLen)
        InstInfo->AsmRewrites->emplace_back(AOK_Skip, Loc, ExprLen);
      return;
    }
  }
  // Build an Intel Expression rewrite
  StringRef BaseRegStr;
  StringRef IndexRegStr;
  StringRef OffsetNameStr;
  if (SM.getBaseReg())
    BaseRegStr = X86IntelInstPrinter::getRegisterName(SM.getBaseReg());
  if (SM.getIndexReg())
    IndexRegStr = X86IntelInstPrinter::getRegisterName(SM.getIndexReg());
  if (SM.isOffsetOperator())
    OffsetNameStr = SM.getSymName();
  // Emit it
  IntelExpr Expr(BaseRegStr, IndexRegStr, SM.getScale(), OffsetNameStr,
                 SM.getImm(), SM.isMemExpr());
  InstInfo->AsmRewrites->emplace_back(Loc, ExprLen, Expr);
}

// Inline assembly may use variable names with namespace alias qualifiers.
bool X86AsmParser::ParseIntelInlineAsmIdentifier(
    const MCExpr *&Val, StringRef &Identifier, InlineAsmIdentifierInfo &Info,
    bool IsUnevaluatedOperand, SMLoc &End, bool IsParsingOffsetOperator) {
  MCAsmParser &Parser = getParser();
  assert(isParsingMSInlineAsm() && "Expected to be parsing inline assembly.");
  Val = nullptr;

  StringRef LineBuf(Identifier.data());
  SemaCallback->LookupInlineAsmIdentifier(LineBuf, Info, IsUnevaluatedOperand);

  const AsmToken &Tok = Parser.getTok();
  SMLoc Loc = Tok.getLoc();

  // Advance the token stream until the end of the current token is
  // after the end of what the frontend claimed.
  const char *EndPtr = Tok.getLoc().getPointer() + LineBuf.size();
  do {
    End = Tok.getEndLoc();
    getLexer().Lex();
  } while (End.getPointer() < EndPtr);
  Identifier = LineBuf;

  // The frontend should end parsing on an assembler token boundary, unless it
  // failed parsing.
  assert((End.getPointer() == EndPtr ||
          Info.isKind(InlineAsmIdentifierInfo::IK_Invalid)) &&
          "frontend claimed part of a token?");

  // If the identifier lookup was unsuccessful, assume that we are dealing with
  // a label.
  if (Info.isKind(InlineAsmIdentifierInfo::IK_Invalid)) {
    StringRef InternalName =
      SemaCallback->LookupInlineAsmLabel(Identifier, getSourceManager(),
                                         Loc, false);
    assert(InternalName.size() && "We should have an internal name here.");
    // Push a rewrite for replacing the identifier name with the internal name,
    // unless we are parsing the operand of an offset operator
    if (!IsParsingOffsetOperator)
      InstInfo->AsmRewrites->emplace_back(AOK_Label, Loc, Identifier.size(),
                                          InternalName);
    else
      Identifier = InternalName;
  } else if (Info.isKind(InlineAsmIdentifierInfo::IK_EnumVal))
    return false;
  // Create the symbol reference.
  MCSymbol *Sym = getContext().getOrCreateSymbol(Identifier);
  auto Variant = X86::S_None;
  Val = MCSymbolRefExpr::create(Sym, Variant, getParser().getContext());
  return false;
}

//ParseRoundingModeOp - Parse AVX-512 rounding mode operand
bool X86AsmParser::ParseRoundingModeOp(SMLoc Start, OperandVector &Operands) {
  MCAsmParser &Parser = getParser();
  const AsmToken &Tok = Parser.getTok();
  // Eat "{" and mark the current place.
  const SMLoc consumedToken = consumeToken();
  if (Tok.isNot(AsmToken::Identifier))
    return Error(Tok.getLoc(), "Expected an identifier after {");
  if (Tok.getIdentifier().starts_with("r")) {
    int rndMode = StringSwitch<int>(Tok.getIdentifier())
      .Case("rn", X86::STATIC_ROUNDING::TO_NEAREST_INT)
      .Case("rd", X86::STATIC_ROUNDING::TO_NEG_INF)
      .Case("ru", X86::STATIC_ROUNDING::TO_POS_INF)
      .Case("rz", X86::STATIC_ROUNDING::TO_ZERO)
      .Default(-1);
    if (-1 == rndMode)
      return Error(Tok.getLoc(), "Invalid rounding mode.");
     Parser.Lex();  // Eat "r*" of r*-sae
    if (!getLexer().is(AsmToken::Minus))
      return Error(Tok.getLoc(), "Expected - at this point");
    Parser.Lex();  // Eat "-"
    Parser.Lex();  // Eat the sae
    if (!getLexer().is(AsmToken::RCurly))
      return Error(Tok.getLoc(), "Expected } at this point");
    SMLoc End = Tok.getEndLoc();
    Parser.Lex();  // Eat "}"
    const MCExpr *RndModeOp =
      MCConstantExpr::create(rndMode, Parser.getContext());
    Operands.push_back(X86Operand::CreateImm(RndModeOp, Start, End));
    return false;
  }
  if (Tok.getIdentifier() == "sae") {
    Parser.Lex();  // Eat the sae
    if (!getLexer().is(AsmToken::RCurly))
      return Error(Tok.getLoc(), "Expected } at this point");
    Parser.Lex();  // Eat "}"
    Operands.push_back(X86Operand::CreateToken("{sae}", consumedToken));
    return false;
  }
  return Error(Tok.getLoc(), "unknown token in expression");
}

/// Parse condtional flags for CCMP/CTEST, e.g {dfv=of,sf,zf,cf} right after
/// mnemonic.
bool X86AsmParser::parseCFlagsOp(OperandVector &Operands) {
  MCAsmParser &Parser = getParser();
  AsmToken Tok = Parser.getTok();
  const SMLoc Start = Tok.getLoc();
  if (!Tok.is(AsmToken::LCurly))
    return Error(Tok.getLoc(), "Expected { at this point");
  Parser.Lex(); // Eat "{"
  Tok = Parser.getTok();
  if (Tok.getIdentifier().lower() != "dfv")
    return Error(Tok.getLoc(), "Expected dfv at this point");
  Parser.Lex(); // Eat "dfv"
  Tok = Parser.getTok();
  if (!Tok.is(AsmToken::Equal))
    return Error(Tok.getLoc(), "Expected = at this point");
  Parser.Lex(); // Eat "="

  Tok = Parser.getTok();
  SMLoc End;
  if (Tok.is(AsmToken::RCurly)) {
    End = Tok.getEndLoc();
    Operands.push_back(X86Operand::CreateImm(
        MCConstantExpr::create(0, Parser.getContext()), Start, End));
    Parser.Lex(); // Eat "}"
    return false;
  }
  unsigned CFlags = 0;
  for (unsigned I = 0; I < 4; ++I) {
    Tok = Parser.getTok();
    unsigned CFlag = StringSwitch<unsigned>(Tok.getIdentifier().lower())
                         .Case("of", 0x8)
                         .Case("sf", 0x4)
                         .Case("zf", 0x2)
                         .Case("cf", 0x1)
                         .Case("pf", getParser().isParsingNasm() ? 0x1 : ~0U)
                         .Default(~0U);
    if (CFlag == ~0U)
      return Error(Tok.getLoc(), "Invalid conditional flags");

    if (CFlags & CFlag)
      return Error(Tok.getLoc(), "Duplicated conditional flag");
    CFlags |= CFlag;

    Parser.Lex(); // Eat one conditional flag
    Tok = Parser.getTok();
    if (Tok.is(AsmToken::RCurly)) {
      End = Tok.getEndLoc();
      Operands.push_back(X86Operand::CreateImm(
          MCConstantExpr::create(CFlags, Parser.getContext()), Start, End));
      Parser.Lex(); // Eat "}"
      return false;
    } else if (I == 3) {
      return Error(Tok.getLoc(), "Expected } at this point");
    } else if (Tok.isNot(AsmToken::Comma)) {
      return Error(Tok.getLoc(), "Expected } or , at this point");
    }
    Parser.Lex(); // Eat ","
  }
  llvm_unreachable("Unexpected control flow");
}

// NASM: the default flags value of CCMPcc and CTESTcc, as {dfv=...} with an
// optional comma after it, or as an immediate followed by a comma.
bool X86AsmParser::parseNasmCFlags(OperandVector &Operands) {
  MCAsmParser &Parser = getParser();
  if (getLexer().is(AsmToken::LCurly)) {
    if (parseCFlagsOp(Operands))
      return true;
    if (getLexer().is(AsmToken::Comma))
      Parser.Lex();
    return false;
  }
  SMLoc Start = getLexer().getLoc(), End;
  const MCExpr *Val;
  if (Parser.parseExpression(Val, End))
    return true;
  int64_t V;
  if (!Val->evaluateAsAbsolute(V) || V < 0 || V > 15)
    return Error(Start, "the default flags value must be a constant from 0 "
                        "to 15");
  Operands.push_back(X86Operand::CreateImm(
      MCConstantExpr::create(V, Parser.getContext()), Start, End));
  if (getLexer().isNot(AsmToken::Comma))
    return Error(getLexer().getLoc(), "expected `,' after the default flags "
                                      "value");
  Parser.Lex();
  return false;
}

// Applies a pseudo prefix written in braces; returns false if Prefix is not
// one.
bool X86AsmParser::setNasmPseudoPrefix(StringRef Prefix) {
  if (Prefix == "rex")
    ForcedOpcodePrefix = OpcodePrefix_REX;
  else if (Prefix == "rex2")
    ForcedOpcodePrefix = OpcodePrefix_REX2;
  else if (Prefix == "vex")
    ForcedOpcodePrefix = OpcodePrefix_VEX;
  else if (Prefix == "vex2")
    ForcedOpcodePrefix = OpcodePrefix_VEX2;
  else if (Prefix == "vex3")
    ForcedOpcodePrefix = OpcodePrefix_VEX3;
  else if (Prefix == "evex")
    ForcedOpcodePrefix = OpcodePrefix_EVEX;
  else if (Prefix == "disp8")
    ForcedDispEncoding = DispEncoding_Disp8;
  else if (Prefix == "disp32")
    ForcedDispEncoding = DispEncoding_Disp32;
  else if (Prefix == "nf")
    ForcedNoFlag = true;
  else if (Prefix == "zu")
    NasmZU = true;
  else
    return false;
  return true;
}

/// Parse the '.' operator.
bool X86AsmParser::ParseIntelDotOperator(IntelExprStateMachine &SM,
                                         SMLoc &End) {
  const AsmToken &Tok = getTok();
  AsmFieldInfo Info;

  // Drop the optional '.'.
  StringRef DotDispStr = Tok.getString();
  DotDispStr.consume_front(".");
  bool TrailingDot = false;

  // .Imm gets lexed as a real.
  if (Tok.is(AsmToken::Real)) {
    APInt DotDisp;
    if (DotDispStr.getAsInteger(10, DotDisp))
      return Error(Tok.getLoc(), "Unexpected offset");
    Info.Offset = DotDisp.getZExtValue();
  } else if ((isParsingMSInlineAsm() || getParser().isParsingMasm()) &&
             Tok.is(AsmToken::Identifier)) {
    TrailingDot = DotDispStr.consume_back(".");
    const std::pair<StringRef, StringRef> BaseMember = DotDispStr.split('.');
    const StringRef Base = BaseMember.first, Member = BaseMember.second;
    auto LookUpAssumed = [&]() {
      if (!getParser().isParsingMasm() || !SM.getBaseReg())
        return true;
      auto It = MasmAssumedTypes.find(SM.getBaseReg().id());
      return It == MasmAssumedTypes.end() ||
             getParser().lookUpField(It->second, DotDispStr, Info);
    };
    if (getParser().lookUpField(SM.getType(), DotDispStr, Info) &&
        getParser().lookUpField(SM.getSymName(), DotDispStr, Info) &&
        getParser().lookUpField(DotDispStr, Info) && LookUpAssumed() &&
        (!SemaCallback ||
         SemaCallback->LookupInlineAsmField(Base, Member, Info.Offset)))
      return Error(Tok.getLoc(), "Unable to lookup field reference!");
  } else {
    return Error(Tok.getLoc(), "Unexpected token type!");
  }

  // Eat the DotExpression and update End
  End = SMLoc::getFromPointer(DotDispStr.data());
  const char *DotExprEndLoc = DotDispStr.data() + DotDispStr.size();
  while (Tok.getLoc().getPointer() < DotExprEndLoc)
    Lex();
  if (TrailingDot)
    getLexer().UnLex(AsmToken(AsmToken::Dot, "."));
  SM.addImm(Info.Offset);
  SM.setTypeInfo(Info.Type);
  return false;
}

/// Parse the 'offset' operator.
/// This operator is used to specify the location of a given operand
bool X86AsmParser::ParseIntelOffsetOperator(const MCExpr *&Val, StringRef &ID,
                                            InlineAsmIdentifierInfo &Info,
                                            SMLoc &End) {
  // Eat offset, mark start of identifier.
  SMLoc Start = Lex().getLoc();
  ID = getTok().getString();
  if (!isParsingMSInlineAsm()) {
    if ((getTok().isNot(AsmToken::Identifier) &&
         getTok().isNot(AsmToken::String)) ||
        getParser().parsePrimaryExpr(Val, End, nullptr))
      return Error(Start, "unexpected token!");
  } else if (ParseIntelInlineAsmIdentifier(Val, ID, Info, false, End, true)) {
    return Error(Start, "unable to lookup expression");
  } else if (Info.isKind(InlineAsmIdentifierInfo::IK_EnumVal)) {
    return Error(Start, "offset operator cannot yet handle constants");
  }
  return false;
}

// Query a candidate string for being an Intel assembly operator
// Report back its kind, or IOK_INVALID if does not evaluated as a known one
unsigned X86AsmParser::IdentifyIntelInlineAsmOperator(StringRef Name) {
  return StringSwitch<unsigned>(Name)
      .Cases({"TYPE", "type"}, IOK_TYPE)
      .Cases({"SIZE", "size"}, IOK_SIZE)
      .Cases({"LENGTH", "length"}, IOK_LENGTH)
      .Default(IOK_INVALID);
}

/// Parse the 'LENGTH', 'TYPE' and 'SIZE' operators.  The LENGTH operator
/// returns the number of elements in an array.  It returns the value 1 for
/// non-array variables.  The SIZE operator returns the size of a C or C++
/// variable.  A variable's size is the product of its LENGTH and TYPE.  The
/// TYPE operator returns the size of a C or C++ type or variable. If the
/// variable is an array, TYPE returns the size of a single element.
unsigned X86AsmParser::ParseIntelInlineAsmOperator(unsigned OpKind) {
  MCAsmParser &Parser = getParser();
  const AsmToken &Tok = Parser.getTok();
  Parser.Lex(); // Eat operator.

  const MCExpr *Val = nullptr;
  InlineAsmIdentifierInfo Info;
  SMLoc Start = Tok.getLoc(), End;
  StringRef Identifier = Tok.getString();
  if (ParseIntelInlineAsmIdentifier(Val, Identifier, Info,
                                    /*IsUnevaluatedOperand=*/true, End))
    return 0;

  if (!Info.isKind(InlineAsmIdentifierInfo::IK_Var)) {
    Error(Start, "unable to lookup expression");
    return 0;
  }

  unsigned CVal = 0;
  switch(OpKind) {
  default: llvm_unreachable("Unexpected operand kind!");
  case IOK_LENGTH: CVal = Info.Var.Length; break;
  case IOK_SIZE: CVal = Info.Var.Size; break;
  case IOK_TYPE: CVal = Info.Var.Type; break;
  }

  return CVal;
}

// Query a candidate string for being an Intel assembly operator
// Report back its kind, or IOK_INVALID if does not evaluated as a known one
unsigned X86AsmParser::IdentifyMasmOperator(StringRef Name) {
  return StringSwitch<unsigned>(Name.lower())
      .Case("type", MOK_TYPE)
      .Cases({"size", "sizeof"}, MOK_SIZEOF)
      .Cases({"length", "lengthof"}, MOK_LENGTHOF)
      .Default(MOK_INVALID);
}

/// Parse the 'LENGTHOF', 'SIZEOF', and 'TYPE' operators.  The LENGTHOF operator
/// returns the number of elements in an array.  It returns the value 1 for
/// non-array variables.  The SIZEOF operator returns the size of a type or
/// variable in bytes.  A variable's size is the product of its LENGTH and TYPE.
/// The TYPE operator returns the size of a variable. If the variable is an
/// array, TYPE returns the size of a single element.
bool X86AsmParser::ParseMasmOperator(unsigned OpKind, int64_t &Val) {
  MCAsmParser &Parser = getParser();
  SMLoc OpLoc = Parser.getTok().getLoc();
  Parser.Lex(); // Eat operator.

  Val = 0;
  if (OpKind == MOK_SIZEOF || OpKind == MOK_TYPE) {
    // Check for SIZEOF(<type>) and TYPE(<type>).
    bool InParens = Parser.getTok().is(AsmToken::LParen);
    const AsmToken &IDTok = InParens ? getLexer().peekTok() : Parser.getTok();
    AsmTypeInfo Type;
    if (IDTok.is(AsmToken::Identifier) &&
        !Parser.lookUpType(IDTok.getIdentifier(), Type)) {
      Val = Type.Size;

      // Eat tokens.
      if (InParens)
        parseToken(AsmToken::LParen);
      parseToken(AsmToken::Identifier);
      if (InParens)
        parseToken(AsmToken::RParen);
    }
  }

  if (!Val) {
    IntelExprStateMachine SM;
    if (Parser.isParsingMasm() && !isParsingMSInlineAsm())
      SM.enableSymbolDifferences(getContext(),
                                 getParser().getStreamer().getAssemblerPtr());
    SMLoc End, Start = Parser.getTok().getLoc();
    if (ParseIntelExpression(SM, End))
      return true;

    switch (OpKind) {
    default:
      llvm_unreachable("Unexpected operand kind!");
    case MOK_SIZEOF:
      Val = SM.getSize();
      break;
    case MOK_LENGTHOF:
      Val = SM.getLength();
      break;
    case MOK_TYPE:
      Val = SM.getElementSize();
      break;
    }

    if (!Val)
      return Error(OpLoc, "expression has unknown type", SMRange(Start, End));
  }

  return false;
}

bool X86AsmParser::ParseIntelMemoryOperandSize(unsigned &Size,
                                               StringRef *SizeStr) {
  // MASM keywords are case-insensitive, and its signed, floating-point and
  // TYPEDEF names also select an operand size.
  if (getParser().isParsingMasm() && getTok().is(AsmToken::Identifier) &&
      getLexer().peekTok().is(AsmToken::Identifier) &&
      getLexer().peekTok().getString().equals_insensitive("ptr")) {
    std::string L = getTok().getString().lower();
    Size = StringSwitch<unsigned>(L)
               .Cases({"byte", "sbyte"}, 8)
               .Cases({"word", "sword"}, 16)
               .Cases({"dword", "sdword", "real4", "float", "long"}, 32)
               .Case("fword", 48)
               .Cases({"qword", "sqword", "real8", "double", "mmword"}, 64)
               .Cases({"tbyte", "real10", "xword"}, 80)
               .Cases({"xmmword", "oword"}, 128)
               .Case("ymmword", 256)
               .Case("zmmword", 512)
               .Default(0);
    if (!Size) {
      // A structure type is a cast handled by the expression parser, so
      // that "S PTR [reg].field" can find the field.
      AsmTypeInfo Info;
      AsmFieldInfo FI;
      if (!getParser().lookUpType(getTok().getString(), Info) &&
          getParser().lookUpField(Info.Name, FI))
        switch (Info.Size) {
        case 1:
        case 2:
        case 4:
        case 6:
        case 8:
        case 10:
        case 16:
        case 32:
        case 64:
          Size = Info.Size * 8;
          break;
        default:
          break;
        }
    }
    if (Size) {
      if (SizeStr)
        *SizeStr = getTok().getString();
      Lex(); // Eat the type.
      Lex(); // Eat ptr.
    }
    return false;
  }
  Size = StringSwitch<unsigned>(getTok().getString())
             .Cases({"BYTE", "byte"}, 8)
             .Cases({"WORD", "word"}, 16)
             .Cases({"DWORD", "dword"}, 32)
             .Cases({"FLOAT", "float"}, 32)
             .Cases({"LONG", "long"}, 32)
             .Cases({"FWORD", "fword"}, 48)
             .Cases({"DOUBLE", "double"}, 64)
             .Cases({"QWORD", "qword"}, 64)
             .Cases({"MMWORD", "mmword"}, 64)
             .Cases({"XWORD", "xword"}, 80)
             .Cases({"TBYTE", "tbyte"}, 80)
             .Cases({"XMMWORD", "xmmword"}, 128)
             .Cases({"OWORD", "oword"}, 128)
             .Cases({"YMMWORD", "ymmword"}, 256)
             .Cases({"ZMMWORD", "zmmword"}, 512)
             .Default(0);
  if (Size) {
    if (SizeStr)
      *SizeStr = getTok().getString();
    const AsmToken &Tok = Lex(); // Eat operand size (e.g., byte, word).
    if (!(Tok.getString() == "PTR" || Tok.getString() == "ptr"))
      return Error(Tok.getLoc(), "Expected 'PTR' or 'ptr' token!");
    Lex(); // Eat ptr.
  }
  return false;
}

uint16_t RegSizeInBits(const MCRegisterInfo &MRI, MCRegister RegNo) {
  if (getX86MCRegisterClass(X86::GR8RegClassID).contains(RegNo))
    return 8;
  if (getX86MCRegisterClass(X86::GR16RegClassID).contains(RegNo))
    return 16;
  if (getX86MCRegisterClass(X86::GR32RegClassID).contains(RegNo))
    return 32;
  if (getX86MCRegisterClass(X86::GR64RegClassID).contains(RegNo))
    return 64;
  // Unknown register size
  return 0;
}

bool X86AsmParser::parseIntelOperand(OperandVector &Operands, StringRef Name) {
  MCAsmParser &Parser = getParser();
  const AsmToken &Tok = Parser.getTok();
  SMLoc Start, End;

  // Parse optional Size directive.
  unsigned Size;
  StringRef SizeStr;
  if (ParseIntelMemoryOperandSize(Size, &SizeStr))
    return true;
  bool PtrInOperand = bool(Size);

  Start = Tok.getLoc();

  // Rounding mode operand.
  if (getLexer().is(AsmToken::LCurly))
    return ParseRoundingModeOp(Start, Operands);

  // Register operand.
  MCRegister RegNo;
  if (Tok.is(AsmToken::Identifier) && !parseRegister(RegNo, Start, End)) {
    if (RegNo == X86::RIP)
      return Error(Start, "rip can only be used as a base register");
    // A Register followed by ':' is considered a segment override
    if (Tok.isNot(AsmToken::Colon)) {
      if (PtrInOperand) {
        if (!Parser.isParsingMasm())
          return Error(Start, "expected memory operand after 'ptr', "
                              "found register operand instead");

        // If we are parsing MASM, we are allowed to cast registers to their own
        // sizes, but not to other types.
        uint16_t RegSize =
            RegSizeInBits(*getContext().getRegisterInfo(), RegNo);
        if (RegSize == 0)
          return Error(
              Start,
              "cannot cast register '" +
                  StringRef(getContext().getRegisterInfo()->getName(RegNo)) +
                  "'; its size is not easily defined.");
        if (RegSize != Size)
          return Error(
              Start,
              std::to_string(RegSize) + "-bit register '" +
                  StringRef(getContext().getRegisterInfo()->getName(RegNo)) +
                  "' cannot be used as a " + std::to_string(Size) + "-bit " +
                  SizeStr.upper());
      }
      Operands.push_back(X86Operand::CreateReg(RegNo, Start, End));
      return false;
    }
    // An alleged segment override. check if we have a valid segment register
    if (!getX86MCRegisterClass(X86::SEGMENT_REGRegClassID).contains(RegNo))
      return Error(Start, "invalid segment register");
    // Eat ':' and update Start location
    Start = Lex().getLoc();
  }

  // Immediates and Memory
  IntelExprStateMachine SM;
  if (Parser.isParsingMasm() && !isParsingMSInlineAsm())
    SM.enableSymbolDifferences(getContext(),
                                 getParser().getStreamer().getAssemblerPtr());
  if (ParseIntelExpression(SM, End))
    return true;

  if (isParsingMSInlineAsm())
    RewriteIntelExpression(SM, Start, Tok.getLoc());

  int64_t Imm = SM.getImm();
  const MCExpr *Disp = SM.getSym();
  const MCExpr *ImmDisp = MCConstantExpr::create(Imm, getContext());
  if (Disp && Imm)
    Disp = MCBinaryExpr::createAdd(Disp, ImmDisp, getContext());
  if (!Disp)
    Disp = ImmDisp;

  // RegNo != 0 specifies a valid segment register,
  // and we are parsing a segment override
  if (!SM.isMemExpr() && !RegNo) {
    if (isParsingMSInlineAsm() && SM.isOffsetOperator()) {
      const InlineAsmIdentifierInfo &Info = SM.getIdentifierInfo();
      if (Info.isKind(InlineAsmIdentifierInfo::IK_Var)) {
        // Disp includes the address of a variable; make sure this is recorded
        // for later handling.
        Operands.push_back(X86Operand::CreateImm(Disp, Start, End,
                                                 SM.getSymName(), Info.Var.Decl,
                                                 Info.Var.IsGlobalLV));
        return false;
      }
    }

    Operands.push_back(X86Operand::CreateImm(Disp, Start, End));
    return false;
  }

  StringRef ErrMsg;
  MCRegister BaseReg = SM.getBaseReg();
  MCRegister IndexReg = SM.getIndexReg();
  if (IndexReg && BaseReg == X86::RIP)
    BaseReg = MCRegister();
  unsigned Scale = SM.getScale();
  if (!PtrInOperand)
    Size = SM.getElementSize() << 3;
  // MASM: "assume reg:ptr type" gives "[reg]" the size of a scalar type.
  if (!PtrInOperand && Size == 0 && Parser.isParsingMasm() && BaseReg &&
      !IndexReg) {
    auto It = MasmAssumedTypes.find(BaseReg.id());
    AsmTypeInfo TypeInfo;
    if (It != MasmAssumedTypes.end() &&
        !getParser().lookUpType(It->second, TypeInfo) &&
        TypeInfo.Size == TypeInfo.ElementSize &&
        is_contained({1u, 2u, 4u, 8u, 10u, 16u, 32u, 64u}, TypeInfo.Size))
      Size = TypeInfo.Size << 3;
  }

  if (Scale == 0 && BaseReg != X86::ESP && BaseReg != X86::RSP &&
      (IndexReg == X86::ESP || IndexReg == X86::RSP))
    std::swap(BaseReg, IndexReg);

  // If BaseReg is a vector register and IndexReg is not, swap them unless
  // Scale was specified in which case it would be an error.
  if (Scale == 0 &&
      !(getX86MCRegisterClass(X86::VR128XRegClassID).contains(IndexReg) ||
        getX86MCRegisterClass(X86::VR256XRegClassID).contains(IndexReg) ||
        getX86MCRegisterClass(X86::VR512RegClassID).contains(IndexReg)) &&
      (getX86MCRegisterClass(X86::VR128XRegClassID).contains(BaseReg) ||
       getX86MCRegisterClass(X86::VR256XRegClassID).contains(BaseReg) ||
       getX86MCRegisterClass(X86::VR512RegClassID).contains(BaseReg)))
    std::swap(BaseReg, IndexReg);

  if (Scale != 0 &&
      getX86MCRegisterClass(X86::GR16RegClassID).contains(IndexReg))
    return Error(Start, "16-bit addresses cannot have a scale");

  // If there was no explicit scale specified, change it to 1.
  if (Scale == 0)
    Scale = 1;

  // If this is a 16-bit addressing mode with the base and index in the wrong
  // order, swap them so CheckBaseRegAndIndexRegAndScale doesn't fail. It is
  // shared with att syntax where order matters.
  if ((BaseReg == X86::SI || BaseReg == X86::DI) &&
      (IndexReg == X86::BX || IndexReg == X86::BP))
    std::swap(BaseReg, IndexReg);

  if ((BaseReg || IndexReg) &&
      CheckBaseRegAndIndexRegAndScale(BaseReg, IndexReg, Scale, is64BitMode(),
                                      ErrMsg))
    return Error(Start, ErrMsg);
  bool IsUnconditionalBranch =
      Name.equals_insensitive("jmp") || Name.equals_insensitive("call");
  if (isParsingMSInlineAsm())
    return CreateMemForMSInlineAsm(RegNo, Disp, BaseReg, IndexReg, Scale,
                                   IsUnconditionalBranch && is64BitMode(),
                                   Start, End, Size, SM.getSymName(),
                                   SM.getIdentifierInfo(), Operands);

  // When parsing x64 MS-style assembly, all non-absolute references to a named
  // variable default to RIP-relative.
  MCRegister DefaultBaseReg;
  bool MaybeDirectBranchDest = true;

  if (Parser.isParsingMasm()) {
    if (is64BitMode() &&
        ((PtrInOperand && !IndexReg) || SM.getElementSize() > 0)) {
      DefaultBaseReg = X86::RIP;
    }
    if (IsUnconditionalBranch) {
      if (PtrInOperand) {
        MaybeDirectBranchDest = false;
        if (is64BitMode())
          DefaultBaseReg = X86::RIP;
      } else if (!BaseReg && !IndexReg && Disp &&
                 Disp->getKind() == MCExpr::SymbolRef) {
        if (is64BitMode()) {
          if (SM.getSize() == 8) {
            MaybeDirectBranchDest = false;
            DefaultBaseReg = X86::RIP;
          }
        } else {
          if (SM.getSize() == 4 || SM.getSize() == 2)
            MaybeDirectBranchDest = false;
        }
      }
    }
  } else if (IsUnconditionalBranch) {
    // Treat `call [offset fn_ref]` (or `jmp`) syntax as an error.
    if (!PtrInOperand && SM.isOffsetOperator())
      return Error(
          Start, "`OFFSET` operator cannot be used in an unconditional branch");
    if (PtrInOperand || SM.isBracketUsed())
      MaybeDirectBranchDest = false;
  }

  if (CheckDispOverflow(BaseReg, IndexReg, Disp, Start))
    return true;

  if ((BaseReg || IndexReg || RegNo || DefaultBaseReg))
    Operands.push_back(X86Operand::CreateMem(
        getPointerWidth(), RegNo, Disp, BaseReg, IndexReg, Scale, Start, End,
        Size, DefaultBaseReg, /*SymName=*/StringRef(), /*OpDecl=*/nullptr,
        /*FrontendSize=*/0, /*UseUpRegs=*/false, MaybeDirectBranchDest));
  else
    Operands.push_back(X86Operand::CreateMem(
        getPointerWidth(), Disp, Start, End, Size, /*SymName=*/StringRef(),
        /*OpDecl=*/nullptr, /*FrontendSize=*/0, /*UseUpRegs=*/false,
        MaybeDirectBranchDest));
  return false;
}

//===----------------------------------------------------------------------===//
// NASM operands
//===----------------------------------------------------------------------===//

static unsigned nasmSizeKeyword(StringRef L) {
  return StringSwitch<unsigned>(L)
      .Case("byte", 8)
      .Case("word", 16)
      .Case("dword", 32)
      .Case("qword", 64)
      .Case("mmword", 64)
      .Case("tword", 80)
      .Case("oword", 128)
      .Case("xmmword", 128)
      .Case("yword", 256)
      .Case("ymmword", 256)
      .Case("zword", 512)
      .Case("zmmword", 512)
      .Default(0);
}

static bool isNasmBranch(StringRef Name) {
  std::string L = Name.lower();
  return (StringRef(L).starts_with("j") && L != "jmpabs") || L == "call" ||
         L == "loop" ||
         L == "loope" || L == "loopz" || L == "loopne" || L == "loopnz" ||
         L == "xbegin";
}

// Fold "L op R" for the multiplicative NASM operators, with NASM semantics
// for constants ("/" and "%" are unsigned, "//" and "%%" are signed).
static const MCExpr *foldNasmMul(const MCExpr *L, const MCExpr *R,
                                 AsmToken::TokenKind K, bool Signed,
                                 MCAsmParser &Parser, SMLoc Loc,
                                 MCAssembler *Asm, StringRef &Err) {
  MCContext &Ctx = Parser.getContext();
  int64_t A, B;
  if (L->evaluateAsAbsolute(A, Asm) && R->evaluateAsAbsolute(B, Asm)) {
    if (K != AsmToken::Star && B == 0) {
      Err = "division by zero";
      return nullptr;
    }
    int64_t V;
    if (K == AsmToken::Star)
      V = int64_t(uint64_t(A) * uint64_t(B));
    else if (K == AsmToken::Slash)
      V = Signed ? A / B : int64_t(uint64_t(A) / uint64_t(B));
    else
      V = Signed ? A % B : int64_t(uint64_t(A) % uint64_t(B));
    return MCConstantExpr::create(V, Ctx);
  }
  // A value known only after layout: let the NASM parser lower it, so "/"
  // and "%" stay unsigned.
  StringRef Op = K == AsmToken::Star    ? "*"
                 : K == AsmToken::Slash ? (Signed ? "//" : "/")
                                        : (Signed ? "%%" : "%");
  if (const MCExpr *E = Parser.createNasmBinary(Op, L, R, Loc)) {
    if (K == AsmToken::Star || Signed)
      return E;
    // An unsigned quotient can exceed the 32-bit displacement field, which
    // NASM truncates; keep the low 32 bits, sign-extended, so the encoded
    // field is the same.
    const MCExpr *Bias = MCConstantExpr::create(0x80000000, Ctx);
    return MCBinaryExpr::createSub(
        MCBinaryExpr::createAnd(MCBinaryExpr::createAdd(E, Bias, Ctx),
                                MCConstantExpr::create(0xFFFFFFFF, Ctx), Ctx),
        Bias, Ctx);
  }
  if (K == AsmToken::Star)
    return MCBinaryExpr::createMul(L, R, Ctx);
  if (K == AsmToken::Slash)
    return MCBinaryExpr::createDiv(L, R, Ctx);
  return MCBinaryExpr::createMod(L, R, Ctx);
}

// Parse one term of a NASM effective address: a product of factors, at most
// one of which is a register. Registers are collected with their scale and
// everything else is added to Disp.
bool X86AsmParser::parseNasmAddressTerm(bool Negate,
                                        SmallVectorImpl<NasmEARegister> &Regs,
                                        const MCExpr *&Disp, SMLoc &End) {
  MCAsmParser &Parser = getParser();
  MCContext &Ctx = getContext();
  MCAssembler *Asm = getStreamer().getAssemblerPtr();
  MCRegister Reg;
  SMLoc RegLoc;
  const MCExpr *Val = nullptr;
  AsmToken::TokenKind Op = AsmToken::Star;
  bool Signed = false;
  bool First = true;
  bool HasGroup = false;
  SmallVector<NasmEARegister, 4> GroupRegs;
  const MCExpr *GroupDisp = nullptr;
  StringRef Err;
  while (true) {
    SMLoc Loc = getTok().getLoc();
    MCRegister R;
    SMLoc RS, RE;
    if (getTok().is(AsmToken::LParen) && isNasmRegisterGroup()) {
      // "(rcx*4)": a parenthesized sum with registers, scaled as a whole.
      if (Reg || HasGroup)
        return Error(Loc, "invalid effective address: two registers "
                          "multiplied");
      if (!First && Op != AsmToken::Star)
        return Error(Loc, "invalid effective address: register in a "
                          "division");
      Lex(); // '('
      if (parseNasmAddressSum(GroupRegs, GroupDisp, End))
        return true;
      if (getTok().isNot(AsmToken::RParen))
        return TokError("expected `)'");
      End = getTok().getEndLoc();
      Lex();
      HasGroup = true;
      RegLoc = Loc;
    } else if (getTok().is(AsmToken::Identifier) &&
               !ParseRegister(R, RS, RE, /*RestoreOnFailure=*/true)) {
      if (Reg || HasGroup)
        return Error(Loc, "invalid effective address: two registers "
                          "multiplied");
      if (!First && Op != AsmToken::Star)
        return Error(Loc, "invalid effective address: register in a "
                          "division");
      Reg = R;
      RegLoc = RS;
      End = RE;
    } else {
      if (Parser.hasPendingError())
        return true;
      const MCExpr *F;
      if (Parser.parsePrimaryExpr(F, End, nullptr))
        return true;
      if (!Val) {
        if ((Reg || HasGroup) && Op != AsmToken::Star)
          return Error(Loc, "invalid effective address: register in a "
                            "division");
        Val = F;
      } else {
        if ((Reg || HasGroup) && Op != AsmToken::Star)
          return Error(Loc, "invalid effective address: register in a "
                            "division");
        Val = foldNasmMul(Val, F, Op, Signed, Parser, Loc, Asm, Err);
        if (!Val)
          return Error(Loc, Err);
      }
    }
    First = false;
    AsmToken::TokenKind K = getTok().getKind();
    if (K != AsmToken::Star && K != AsmToken::Slash && K != AsmToken::Percent)
      break;
    Op = K;
    Signed = getTok().getString().size() == 2;
    Lex();
  }

  if (HasGroup) {
    int64_t Mul = 1;
    if (Val && !Val->evaluateAsAbsolute(Mul, Asm))
      return Error(RegLoc, "invalid effective address: scale is not a "
                           "constant");
    if (Negate)
      Mul = -Mul;
    for (const NasmEARegister &G : GroupRegs) {
      int64_t Scale = G.Scale * Mul;
      bool Explicit = G.ExplicitScale || Val != nullptr;
      auto It = find_if(
          Regs, [&](const NasmEARegister &P) { return P.Reg == G.Reg; });
      if (It != Regs.end()) {
        It->Scale += Scale;
        It->ExplicitScale |= Explicit;
      } else {
        Regs.push_back({G.Reg, Scale, Explicit});
      }
    }
    if (!GroupDisp)
      return false;
    // The group's displacement times the factor joins the term's sum.
    int64_t A;
    if (GroupDisp->evaluateAsAbsolute(A, Asm)) {
      Val = MCConstantExpr::create(int64_t(uint64_t(A) * uint64_t(Mul)), Ctx);
      Negate = false;
    } else {
      int64_t M = Mul < 0 ? -Mul : Mul;
      Val = M == 1 ? GroupDisp
                   : MCBinaryExpr::createMul(
                         GroupDisp, MCConstantExpr::create(M, Ctx), Ctx);
      Negate = Mul < 0;
    }
  } else if (Reg) {
    int64_t Scale = 1;
    if (Val && !Val->evaluateAsAbsolute(Scale, Asm))
      return Error(RegLoc, "invalid effective address: scale is not a "
                           "constant");
    if (Negate)
      Scale = -Scale;
    for (auto &P : Regs)
      if (P.Reg == Reg) {
        P.Scale += Scale;
        P.ExplicitScale |= Val != nullptr;
        return false;
      }
    Regs.push_back({Reg, Scale, Val != nullptr});
    return false;
  }

  int64_t A, B;
  if (!Disp) {
    if (!Negate)
      Disp = Val;
    else if (Val->evaluateAsAbsolute(A, Asm))
      Disp = MCConstantExpr::create(int64_t(0 - uint64_t(A)), Ctx);
    else
      Disp = MCUnaryExpr::createMinus(Val, Ctx);
    return false;
  }
  if (Disp->evaluateAsAbsolute(A, Asm) && Val->evaluateAsAbsolute(B, Asm)) {
    Disp = MCConstantExpr::create(
        int64_t(Negate ? uint64_t(A) - uint64_t(B) : uint64_t(A) + uint64_t(B)),
        Ctx);
    return false;
  }
  Disp = Negate ? MCBinaryExpr::createSub(Disp, Val, Ctx)
                : MCBinaryExpr::createAdd(Disp, Val, Ctx);
  return false;
}

// Parse "term +/- term ..." of an effective address.
// NASM: the address size that the registers of a memory reference, its
// displacement size and an A16/A32/A64 prefix allow, as NASM 3.02 works it
// out. When none does, "impossible combination of address sizes" is
// reported and the reference is checked at the mode's address size, where
// it may be an invalid effective address. True on that error.
bool X86AsmParser::checkNasmAddressSize(MCRegister Base, MCRegister Index,
                                        unsigned DispSize, SMLoc Loc) {
  if (Base == X86::RIP || Base == X86::EIP)
    return false;
  unsigned Mode = is64BitMode() ? 64 : is32BitMode() ? 32 : 16;
  auto SizeOf = [](MCRegister R) -> unsigned {
    if (!R)
      return 0;
    if (getX86MCRegisterClass(X86::GR16RegClassID).contains(R))
      return 16;
    if (getX86MCRegisterClass(X86::GR32RegClassID).contains(R))
      return 32;
    if (getX86MCRegisterClass(X86::GR64RegClassID).contains(R))
      return 64;
    return 0;
  };
  unsigned BS = SizeOf(Base), IS = SizeOf(Index);
  if ((Base && !BS) || (Index && !IS))
    return false; // a vector index; checked elsewhere
  unsigned Valid = Mode == 64 ? (64 | 32) : (32 | 16);
  if (unsigned Pfx = getParser().getNasmAddrPrefixSize())
    Valid &= Pfx;
  if (!BS && !IS) {
    if ((Mode != 64 && DispSize > 8) || (Mode == 64 && DispSize == 16))
      Valid &= DispSize;
  } else {
    Valid &= (BS ? BS : 0xff) & (IS ? IS : 0xff);
  }
  unsigned Other = Mode == 32 ? 16 : 32;
  if (!BS && !IS) {
    // The address size NASM picks (the mode's if nothing allows any), whose
    // displacement is 16 bits for a 16-bit address and 32 bits otherwise.
    unsigned AddrBits = (Valid & Mode) ? Mode : (Valid & Other) ? Other : Mode;
    if (DispSize == 8 ||
        (DispSize && DispSize != (AddrBits == 16 ? 16u : 32u))) {
      NasmDispSizeLoc = Loc;
      NasmDispSizeMoffs = DispSize == AddrBits;
    }
  }
  if (Valid & (Mode | Other))
    return false;
  if (!NasmAddrImpossible)
    getParser().printError(Loc, "impossible combination of address sizes");
  NasmAddrImpossible = true;
  // At the mode's address size: 16-bit registers only outside 64-bit mode,
  // 32-bit or 64-bit ones of the mode's size, all of one size.
  bool Bad = false;
  if (BS || IS) {
    unsigned S = BS ? BS : IS;
    if (BS && IS && BS != IS)
      Bad = true;
    else if (S == 16)
      Bad = Mode == 64;
    else
      Bad = S != Mode;
  }
  if (Bad)
    return Error(Loc, "invalid " + Twine(Mode) + "-bit effective address");
  return false;
}

bool X86AsmParser::parseNasmAddressSum(SmallVectorImpl<NasmEARegister> &Regs,
                                       const MCExpr *&Disp, SMLoc &End) {
  bool Negate = false;
  if (getTok().is(AsmToken::Plus)) {
    Lex();
  } else if (getTok().is(AsmToken::Minus)) {
    Negate = true;
    Lex();
  }
  while (true) {
    if (parseNasmAddressTerm(Negate, Regs, Disp, End))
      return true;
    if (getTok().is(AsmToken::Plus))
      Negate = false;
    else if (getTok().is(AsmToken::Minus))
      Negate = true;
    else
      return false;
    Lex();
  }
}

// Whether the parenthesized group at the current '(' names a register, in
// which case it is part of the address rather than a plain expression.
bool X86AsmParser::isNasmRegisterGroup() {
  AsmToken Buf[64];
  size_t N = getLexer().peekTokens(Buf);
  int Depth = 1;
  for (size_t I = 0; I < N && Depth > 0; ++I) {
    const AsmToken &T = Buf[I];
    if (T.is(AsmToken::LParen))
      ++Depth;
    else if (T.is(AsmToken::RParen))
      --Depth;
    else if (T.is(AsmToken::EndOfStatement) || T.is(AsmToken::RBrac))
      return false;
    else if (T.is(AsmToken::Identifier) &&
             MatchRegisterName(T.getIdentifier().lower()))
      return true;
  }
  return false;
}

static bool isVectorIndexReg(MCRegister R) {
  return getX86MCRegisterClass(X86::VR128XRegClassID).contains(R) ||
         getX86MCRegisterClass(X86::VR256XRegClassID).contains(R) ||
         getX86MCRegisterClass(X86::VR512RegClassID).contains(R);
}

// Parse a NASM memory reference "[...]"; the current token is '['.
bool X86AsmParser::parseNasmMemory(OperandVector &Operands, StringRef Name,
                                   unsigned Size, SMLoc Start) {
  MCAsmParser &Parser = getParser();
  MCContext &Ctx = getContext();
  Lex(); // '['

  MCRegister SegReg;
  bool Rel = false, Abs = false, NoSplit = false;
  unsigned DispSize = 0;
  while (getTok().is(AsmToken::Identifier)) {
    std::string L = getTok().getIdentifier().lower();
    if (L == "rel" || L == "abs") {
      Rel = L == "rel";
      Abs = L == "abs";
      Lex();
      continue;
    }
    if (L == "nosplit") {
      NoSplit = true;
      Lex();
      continue;
    }
    if (unsigned DS = nasmSizeKeyword(L)) {
      DispSize = DS;
      if (DS == 8)
        ForcedDispEncoding = DispEncoding_Disp8;
      else if (DS == 16 || DS == 32)
        ForcedDispEncoding = DispEncoding_Disp32;
      else if (DS != 64)
        return TokError("invalid displacement size");
      Lex();
      continue;
    }
    if (getLexer().peekTok().is(AsmToken::Colon)) {
      MCRegister R;
      SMLoc RS, RE;
      if (ParseRegister(R, RS, RE, /*RestoreOnFailure=*/true))
        break;
      if (!getX86MCRegisterClass(X86::SEGMENT_REGRegClassID).contains(R))
        return Error(RS, "invalid segment register");
      SegReg = R;
      Lex(); // ':'
      continue;
    }
    break;
  }

  SmallVector<NasmEARegister, 4> Regs;
  const MCExpr *Disp = nullptr;
  SMLoc End;
  InNasmEA = true;
  bool SumFailed = parseNasmAddressSum(Regs, Disp, End);
  InNasmEA = false;
  if (SumFailed)
    return true;
  if (getTok().isNot(AsmToken::RBrac))
    return TokError("expected `]' at end of memory reference");
  End = getTok().getEndLoc();
  Lex();

  // Turn the register vector into base, index and scale.
  SmallVector<NasmEARegister, 4> Live;
  for (auto &P : Regs) {
    if (P.Scale < 0)
      return Error(Start, "invalid effective address: negative register "
                          "scale");
    if (P.Scale != 0)
      Live.push_back(P);
  }
  auto ValidScale = [](int64_t S) {
    return S == 1 || S == 2 || S == 4 || S == 8;
  };
  MCRegister BaseReg, IndexReg;
  int64_t Scale = 1;
  if (Live.size() == 1) {
    MCRegister R = Live[0].Reg;
    int64_t S = Live[0].Scale;
    if (isVectorIndexReg(R)) {
      IndexReg = R;
      Scale = S;
    } else if (S == 1 && !NoSplit) {
      BaseReg = R;
    } else if ((S == 3 || S == 5 || S == 9) && !NoSplit) {
      BaseReg = IndexReg = R;
      Scale = S - 1;
    } else if (S == 2 && !NoSplit) {
      BaseReg = IndexReg = R;
      Scale = 1;
    } else {
      IndexReg = R;
      Scale = S;
    }
  } else if (Live.size() == 2) {
    NasmEARegister A = Live[0], B = Live[1];
    // The base is a general register with scale 1; with two candidates, a
    // register written with an explicit scale ("r10*1") is the index.
    bool AOk = A.Scale == 1 && !isVectorIndexReg(A.Reg);
    bool BOk = B.Scale == 1 && !isVectorIndexReg(B.Reg);
    if (!AOk && !BOk)
      return Error(Start, "invalid effective address");
    if (!AOk || (BOk && A.ExplicitScale && !B.ExplicitScale))
      std::swap(A, B);
    BaseReg = A.Reg;
    IndexReg = B.Reg;
    Scale = B.Scale;
    // ESP and RSP can only be a base register.
    if (Scale == 1 && (IndexReg == X86::ESP || IndexReg == X86::RSP))
      std::swap(BaseReg, IndexReg);
  } else if (Live.size() > 2) {
    return Error(Start, "invalid effective address: too many registers");
  }
  if (IndexReg && !ValidScale(Scale))
    return Error(Start, "invalid effective address: impossible scale");
  if ((BaseReg == X86::SI || BaseReg == X86::DI) &&
      (IndexReg == X86::BX || IndexReg == X86::BP))
    std::swap(BaseReg, IndexReg);
  if (IndexReg == X86::RIP || IndexReg == X86::EIP)
    return Error(Start, "rip can only be used as a base register");

  // NASM checks a register-less operand's address size after it warns of
  // an implicit DEFAULT ABS.
  if (getParser().checksNasmPrefixUse() && (BaseReg || IndexReg) &&
      checkNasmAddressSize(BaseReg, IndexReg, DispSize, Start))
    return true;

  StringRef ErrMsg;
  if ((BaseReg || IndexReg) &&
      CheckBaseRegAndIndexRegAndScale(BaseReg, IndexReg, Scale, is64BitMode(),
                                      ErrMsg))
    return Error(Start, ErrMsg);

  if (!Disp)
    Disp = MCConstantExpr::create(0, Ctx);

  // An A16/A32 prefix: an operand with registers gets the prefix from the
  // encoder; one without registers needs it emitted here.
  bool AddrPrefix = Parser.takeNasmAddressSizePrefix();
  // "[dword addr]" in 16-bit code and "[word addr]" in 32-bit code give a
  // register-free operand that address size, like an A32/A16 prefix.
  if (!BaseReg && !IndexReg && !is64BitMode() &&
      (DispSize == 16 || DispSize == 32) &&
      DispSize != (is16BitMode() ? 16u : 32u))
    AddrPrefix = true;
  // "[dword addr]" in 64-bit code is a sign-extended 32-bit displacement.
  if (!BaseReg && !IndexReg && is64BitMode() && DispSize == 32) {
    int64_t V;
    if (Disp->evaluateAsAbsolute(V) && !isInt<32>(V)) {
      Warning(Start, "dword data exceeds bounds");
      Disp = MCConstantExpr::create(int32_t(V), Ctx);
    }
  }

  // [REL ...] and DEFAULT REL make base-less, index-less references
  // RIP-relative in 64-bit mode. An FS or GS override cancels DEFAULT REL
  // but not an explicit REL, and an absolute constant stays absolute.
  unsigned SegKind = SegReg == X86::FS ? 1 : SegReg == X86::GS ? 2 : 0;
  if (is64BitMode() && !BaseReg && !IndexReg && !Abs && !Rel && !SegKind &&
      !Parser.isNasmDefaultRel())
    Parser.noteNasmImplicitAbs(Start);
  if (getParser().checksNasmPrefixUse() && !BaseReg && !IndexReg)
    checkNasmAddressSize(BaseReg, IndexReg, DispSize, Start);
  if (is64BitMode() && !BaseReg && !IndexReg && !Abs &&
      (Rel || Parser.isNasmDefaultRel(SegKind))) {
    int64_t V;
    if (Disp->evaluateAsAbsolute(V, getStreamer().getAssemblerPtr()))
      Warning(Start, "absolute address can not be RIP-relative");
    else
      BaseReg = AddrPrefix ? X86::EIP : X86::RIP;
    // NASM's "wrt ..got" in a RIP-relative operand addresses the symbol's
    // GOT entry, which is R_X86_64_GOTPCREL rather than GOTPC32.
    if (BaseReg && Ctx.getObjectFileType() == MCContext::IsELF) {
      auto ToGotPcRel = [&](const MCExpr *E) -> const MCExpr * {
        const auto *Ref = dyn_cast<MCSymbolRefExpr>(E);
        if (!Ref || Ref->getSpecifier() != X86::S_GOT)
          return nullptr;
        return MCSymbolRefExpr::create(&Ref->getSymbol(), X86::S_GOTPCREL, Ctx,
                                       Ref->getLoc());
      };
      if (const MCExpr *E = ToGotPcRel(Disp)) {
        Disp = E;
      } else if (const auto *B = dyn_cast<MCBinaryExpr>(Disp)) {
        if (B->getOpcode() == MCBinaryExpr::Add ||
            B->getOpcode() == MCBinaryExpr::Sub)
          if (const MCExpr *L = ToGotPcRel(B->getLHS()))
            Disp = MCBinaryExpr::create(B->getOpcode(), L, B->getRHS(), Ctx);
      }
    }
  }
  // Without registers a displacement size only picks the address size;
  // the displacement is the address size's either way, and GNU as takes no
  // {disp32} on a 16-bit address.
  if (!BaseReg && !IndexReg && DispSize)
    ForcedDispEncoding = DispEncoding_Default;
  // Without registers the operand itself carries the address size: moffs
  // forms are selected by it, and processInstruction checks the rest.
  unsigned ModeSize = getPointerWidth();
  if (AddrPrefix && !BaseReg && !IndexReg) {
    ModeSize = is32BitMode() ? 16 : 32;
    NasmAddressSize = ModeSize;
  }

  if (CheckDispOverflow(BaseReg, IndexReg, Disp, Start))
    return true;

  if (BaseReg || IndexReg || SegReg)
    Operands.push_back(X86Operand::CreateMem(
        ModeSize, SegReg, Disp, BaseReg, IndexReg, unsigned(Scale), Start, End,
        Size, /*DefaultBaseReg=*/MCRegister(),
        /*SymName=*/StringRef(), /*OpDecl=*/nullptr, /*FrontendSize=*/0,
        /*UseUpRegs=*/false, /*MaybeDirectBranchDest=*/false));
  else
    Operands.push_back(X86Operand::CreateMem(
        ModeSize, Disp, Start, End, Size, /*SymName=*/StringRef(),
        /*OpDecl=*/nullptr, /*FrontendSize=*/0, /*UseUpRegs=*/false,
        /*MaybeDirectBranchDest=*/false));
  return false;
}

bool X86AsmParser::parseNasmOperand(OperandVector &Operands, StringRef Name) {
  MCAsmParser &Parser = getParser();
  SMLoc Start = getTok().getLoc();

  // Size and distance keywords.
  unsigned Size = 0;
  bool To = false, Strict = false, Near = false;
  while (getTok().is(AsmToken::Identifier)) {
    std::string L = getTok().getIdentifier().lower();
    if (unsigned S = nasmSizeKeyword(L)) {
      Size = S;
      NasmKeywordSize = S;
    } else if (L == "strict") {
      Strict = true;
    } else if (L == "short") {
      if (Name.equals_insensitive("jmp") && Parser.hasNasmBndPrefix())
        return TokError("bnd prefix is not allowed");
      if (Name.equals_insensitive("jmp") && Parser.hasNasmNoBndPrefix())
        return TokError("nobnd prefix is not allowed");
      if (isNasmBranch(Name))
        NasmShortBranch = true;
    } else if (L == "near") {
      Near = true;
    } else if (L == "far") {
      if (!Name.equals_insensitive("jmp") && !Name.equals_insensitive("call"))
        return TokError("FAR is only valid on JMP and CALL");
      NasmFarSize = 0;
    } else if (L == "to") {
      To = true;
    } else {
      break;
    }
    Lex();
  }
  // NEAR on a branch target asks for the rel16/32 form; on a memory operand
  // ("call near [rbx+0x38]") it changes nothing.
  if (Near && isNasmBranch(Name) && getTok().isNot(AsmToken::LBrac))
    ForcedDispEncoding = DispEncoding_Disp32;

  // AVX-512 rounding control as a separate operand.
  if (getTok().is(AsmToken::LCurly))
    return ParseRoundingModeOp(Start, Operands);

  // NASM accepts "movsx r64, r/m32" for MOVSXD.
  auto FixMovsx = [&]() {
    X86Operand &Mnemonic = static_cast<X86Operand &>(*Operands[0]);
    X86Operand &Op = static_cast<X86Operand &>(*Operands.back());
    if (Operands.size() == 3 && Mnemonic.isToken() &&
        Mnemonic.getToken().equals_insensitive("movsx") &&
        ((Op.isMem() && Op.Mem.Size == 32) ||
         (Op.isReg() &&
          getX86MCRegisterClass(X86::GR32RegClassID).contains(Op.getReg()))))
      Mnemonic.setTokenValue("movsxd");
  };

  if (getTok().is(AsmToken::LBrac)) {
    if (parseNasmMemory(Operands, Name, Size, Start))
      return true;
    if (NasmFarSize >= 0) {
      // "jmp far dword [bx]": the size is that of the offset part.
      if (Size && Size != 16 && Size != 32 && Size != 64)
        return Error(Start, "invalid operand sizes for instruction");
      if (Size == 64 && !is64BitMode())
        return Error(Start, "instruction not supported in " +
                                Twine(is32BitMode() ? 32 : 16) + "-bit mode");
      NasmFarSize = Size;
    }
    FixMovsx();
    return false;
  }

  // Register operand.
  MCRegister Reg;
  SMLoc RS, RE;
  if (getTok().is(AsmToken::Identifier) &&
      !ParseRegister(Reg, RS, RE, /*RestoreOnFailure=*/true)) {
    if (Reg == X86::RIP || Reg == X86::EIP)
      return Error(RS, "rip can only be used as a base register");
    X86Operand &Mnem = static_cast<X86Operand &>(*Operands[0]);
    std::string M = Mnem.isToken() ? Mnem.getToken().lower() : std::string();
    if (getTok().is(AsmToken::Colon) && Operands.size() == 1 &&
        (M == "push2" || M == "push2p" || M == "pop2" || M == "pop2p")) {
      // "push2 rax:rbx": a register pair, high:low, for PUSH2 and POP2.
      Lex();
      MCRegister Low;
      SMLoc LS, LE;
      if (getTok().isNot(AsmToken::Identifier) ||
          ParseRegister(Low, LS, LE, /*RestoreOnFailure=*/true))
        return Error(getTok().getLoc(), "expected a register after `:'");
      bool Push = M[1] == 'u';
      Operands.push_back(X86Operand::CreateReg(Push ? Reg : Low, RS, LE));
      Operands.push_back(X86Operand::CreateReg(Push ? Low : Reg, RS, LE));
      return false;
    }
    if (getTok().is(AsmToken::Colon))
      return Error(RS, "segment overrides go inside the brackets in NASM, "
                       "as in [fs:rax]");
    // "setb eax": SETcc with a wider register is the zero-upper form.
    if (Operands.size() == 1 && StringRef(M).starts_with("set") &&
        !getX86MCRegisterClass(X86::GR8RegClassID).contains(Reg) &&
        (getX86MCRegisterClass(X86::GR16RegClassID).contains(Reg) ||
         getX86MCRegisterClass(X86::GR32RegClassID).contains(Reg) ||
         getX86MCRegisterClass(X86::GR64RegClassID).contains(Reg))) {
      Reg = getX86SubSuperRegister(Reg, 8);
      if (!StringRef(M).starts_with("setzu")) {
        NasmSetZU = "setzu" + M.substr(3);
        Mnem.setTokenValue(NasmSetZU);
      }
    }
    Operands.push_back(X86Operand::CreateReg(Reg, RS, RE));
    FixMovsx();
    // "fadd to st1" means "fadd st1, st0".
    if (To)
      Operands.push_back(X86Operand::CreateReg(X86::ST0, RS, RE));
    return false;
  }
  if (Parser.hasPendingError())
    return true;
  if (To)
    return Error(Start, "`to' must be followed by an FPU register");

  // Immediate, or the target of a direct branch.
  const MCExpr *Val;
  SMLoc End;
  if (Parser.parseExpression(Val, End))
    return true;
  bool FarName = Name.equals_insensitive("jmp") || Name.equals_insensitive("call");
  if (FarName && Operands.size() == 1 && getTok().is(AsmToken::Colon)) {
    // "jmp seg:off": a direct far jump or call.
    Lex();
    const MCExpr *Off;
    SMLoc OffEnd;
    if (Parser.parseExpression(Off, OffEnd))
      return true;
    if (is64BitMode())
      return Error(Start, "instruction not supported in 64-bit mode");
    // NASM 3 also takes "jmp far seg:off" (NASM 2 rejected it); FAR adds
    // nothing, since the segment already makes the branch far.
    if (Size && Size != 16 && Size != 32)
      return Error(Start, "invalid operand sizes for instruction");
    NasmFarSize = Size;
    Operands.push_back(X86Operand::CreateImm(Val, Start, End));
    Operands.push_back(X86Operand::CreateImm(Off, Start, OffEnd));
    return false;
  }
  if (NasmFarSize >= 0)
    return Error(Start, "output format does not support segment base "
                        "references");
  if (isNasmBranch(Name)) {
    // As in NASM 3, a size on a branch target is the operand size of the
    // branch, like O16/O32: BYTE means SHORT, and the mode's own size (DWORD
    // or QWORD in 64-bit mode) changes nothing. STRICT asks for the near
    // form unless SHORT was given.
    if (Size == 8) {
      NasmShortBranch = true;
      Size = 0;
    }
    if (Size > 64)
      return Error(Start, "mismatch in operand sizes");
    if (Size == 64 && !is64BitMode())
      return Error(Start, "instruction not supported in " +
                              Twine(is32BitMode() ? 32 : 16) + "-bit mode");
    unsigned Mode = is64BitMode() ? 64 : is32BitMode() ? 32 : 16;
    if (Size && Size != Mode && !(Mode == 64 && Size == 32) && !NasmOpSize)
      NasmOpSize = Size;
    if (Strict && !NasmShortBranch)
      ForcedDispEncoding = DispEncoding_Disp32;
    // A number is an address, not a displacement: keep LOOP and JCXZ from
    // taking it for one that must fit in a byte.
    if (isa<MCConstantExpr>(Val))
      Val = MCUnaryExpr::createPlus(Val, getContext());
    Operands.push_back(X86Operand::CreateMem(
        getPointerWidth(), Val, Start, End, /*Size=*/0, /*SymName=*/StringRef(),
        /*OpDecl=*/nullptr, /*FrontendSize=*/0, /*UseUpRegs=*/false,
        /*MaybeDirectBranchDest=*/true));
    return false;
  }
  if (Size && Operands.size() == 1) {
    // "push word 5": the size picks the operand size of the push.
    X86Operand &Mnemonic = static_cast<X86Operand &>(*Operands[0]);
    // The Intel matcher has no sized push mnemonics; processInstruction
    // switches to the push of the requested size.
    if (Mnemonic.isToken() && Mnemonic.getToken().equals_insensitive("push") &&
        ((Size == 16 && !is16BitMode()) || (Size == 32 && is16BitMode())))
      NasmPushSize = Size;
  }
  // The size of the operand the immediate goes with, or 0 if unknown. A
  // lone immediate (push) is as wide as the mode's stack slot.
  unsigned DestSize = Operands.size() != 1 ? 0
                      : is64BitMode()     ? 64
                      : is32BitMode()     ? 32
                                          : 16;
  X86Operand &Mnemonic = static_cast<X86Operand &>(*Operands[0]);
  bool IsMov = Mnemonic.isToken() && Mnemonic.getToken().equals_insensitive("mov");
  bool IsPush =
      Mnemonic.isToken() && Mnemonic.getToken().equals_insensitive("push");
  bool RegDest = false;
  if (Operands.size() >= 2) {
    X86Operand &Prev = static_cast<X86Operand &>(*Operands.back());
    // In "imul ecx, [eax], byte 0x48" the register sets the operand size;
    // the immediate's size only picks its encoding.
    X86Operand *SizeFrom = &Prev;
    if (Operands.size() >= 3 && Prev.isMem() && Prev.Mem.Size == 0 &&
        static_cast<X86Operand &>(*Operands[1]).isReg())
      SizeFrom = &static_cast<X86Operand &>(*Operands[1]);
    // "mov [rax], dword 1": an immediate size gives an unsized memory
    // operand its size.
    else if (Size && Prev.isMem() && Prev.Mem.Size == 0)
      Prev.Mem.Size = Size;
    if (SizeFrom->isMem()) {
      DestSize = SizeFrom->Mem.Size;
    } else if (SizeFrom->isReg()) {
      RegDest = SizeFrom == &Prev;
      MCRegister R = SizeFrom->getReg();
      if (getX86MCRegisterClass(X86::GR8RegClassID).contains(R))
        DestSize = 8;
      else if (getX86MCRegisterClass(X86::GR16RegClassID).contains(R))
        DestSize = 16;
      else if (getX86MCRegisterClass(X86::GR32RegClassID).contains(R))
        DestSize = 32;
      else if (getX86MCRegisterClass(X86::GR64RegClassID).contains(R))
        DestSize = 64;
    }
  }
  // A shift or bit count is an unsigned byte whatever the operand's width:
  // "shl eax, 0x100000000" is cut to a byte, not to a dword.
  std::string MnemonicName =
      Mnemonic.isToken() ? Mnemonic.getToken().lower() : std::string();
  bool IsShift = is_contained(
      {"shl", "shr", "sal", "sar", "rol", "ror", "rcl", "rcr"}, MnemonicName);
  bool IsCount =
      Operands.size() >= 2 &&
      (IsShift ||
       is_contained({"bt", "bts", "btr", "btc", "shld", "shrd"}, MnemonicName));
  if (!Size && IsCount)
    DestSize = 0;
  int64_t V;
  bool Known = Val->evaluateAsAbsolute(V);
  // A count written with a size other than BYTE is refused, except a shift
  // by 1, which has a form of its own: "shl eax, dword 1" is "shl eax, 1".
  if (IsCount && Size && Size != 8 && Known && !(IsShift && V == 1))
    return Error(Start, "invalid operand sizes for instruction");
  // As in NASM 3, DWORD on "mov r64, imm" is only a hint: a value that fits
  // in 32 bits, signed or unsigned, is assembled as if no size were given.
  bool MovHint = IsMov && RegDest && DestSize == 64 && Size == 32 && !Strict &&
                 Known && (isInt<32>(V) || isUInt<32>(V));
  // "add eax, byte 255" and "add rax, dword 0xffffffff": a size smaller than
  // the operand selects the sign-extended immediate form, so the value is
  // taken as a signed byte or dword.
  if (!MovHint &&
      ((Size == 8 && DestSize != 8) || (Size == 32 && DestSize == 64))) {
    if (Known) {
      if (Size == 8) {
        NasmByteImm = V;
        NasmByteImmLoc = Start;
        NasmByteImmWidth = DestSize;
      }
      if (Size == 32 && !isInt<32>(V))
        Warning(Start, "signed dword exceeds bounds");
      Val = MCConstantExpr::create(
          Size == 8 ? int64_t(int8_t(V)) : int64_t(int32_t(V)), getContext());
    } else if (Size == 8 && DestSize) {
      return Error(Start, "a relocatable BYTE immediate is only supported "
                          "with 8-bit operands");
    }
    NasmDwordImm = Size == 32;
    // NASM 3 keeps the imm32 form for DWORD, even when a byte would do.
    if (Size == 32 && !IsMov && Operands.size() >= 2)
      ForcedLongImmediate = true;
  }
  // An unsized immediate for a 64-bit operand that does not fit in a signed
  // dword is cut to one ("cmp rax, 0x80000000"), except in "mov r64, imm",
  // which has a 64-bit immediate form.
  if ((!Size || Size == 64) && Known && !isInt<32>(V) &&
      ((DestSize == 64 && !(IsMov && RegDest) && Operands.size() >= 2) ||
       (IsPush && Operands.size() == 1 && is64BitMode()))) {
    Warning(Start, "signed dword exceeds bounds");
    Val = MCConstantExpr::create(int64_t(int32_t(V)), getContext());
  }
  // An unsized value too wide for a 16- or 32-bit operand is cut to the
  // operand's width, with NASM's warning, before an encoding is picked:
  // "and esp, 0x1fffffff0" is "and esp, byte -0x10".
  // "push word" takes a word whatever the mode.
  unsigned Width = IsPush && Operands.size() == 1 && (Size == 16 || Size == 32)
                       ? Size
                       : DestSize;
  if ((Width == 16 || Width == 32) && (!Size || Size == Width) && Known &&
      !MovHint) {
    int64_t Max = int64_t((uint64_t(1) << Width) - 1);
    if (V > Max || V < -Max) {
      Warning(Start, Twine(Width == 16 ? "word" : "dword") + " exceeds bounds");
      V = Width == 16 ? int64_t(int16_t(V)) : int64_t(int32_t(V));
      Val = MCConstantExpr::create(V, getContext());
    } else if (int64_t T =
                   Width == 16 ? int64_t(int16_t(V)) : int64_t(int32_t(V));
               V < 0 && T != V && isInt<8>(T)) {
      // The cut value is the same at the operand's width; only the form
      // and NASM's warning change.
      NasmWideSByteLoc = Start;
      NasmWideSByteWidth = Width;
      Val = MCConstantExpr::create(T, getContext());
    }
  }
  // "push word 0xffff": the value is taken as a 16-bit one.
  if (IsPush && Operands.size() == 1 && Size == 16 && Known && isUInt<16>(V))
    Val = MCConstantExpr::create(int64_t(int16_t(V)), getContext());
  // "strict dword 1" keeps the full-width immediate; processInstruction
  // replaces the sign-extended imm8 form the matcher picks.
  if (Strict && Size > 8)
    ForcedLongImmediate = true;
  NasmStrictQword = Strict && Size == 64;
  Operands.push_back(X86Operand::CreateImm(Val, Start, End));
  return false;
}

bool X86AsmParser::parseATTOperand(OperandVector &Operands) {
  MCAsmParser &Parser = getParser();
  switch (getLexer().getKind()) {
  case AsmToken::Dollar: {
    // $42 or $ID -> immediate.
    SMLoc Start = Parser.getTok().getLoc(), End;
    Parser.Lex();
    const MCExpr *Val;
    // This is an immediate, so we should not parse a register. Do a precheck
    // for '%' to supercede intra-register parse errors.
    SMLoc L = Parser.getTok().getLoc();
    if (check(getLexer().is(AsmToken::Percent), L,
              "expected immediate expression") ||
        getParser().parseExpression(Val, End) ||
        check(isa<X86MCExpr>(Val), L, "expected immediate expression"))
      return true;
    Operands.push_back(X86Operand::CreateImm(Val, Start, End));
    return false;
  }
  case AsmToken::LCurly: {
    SMLoc Start = Parser.getTok().getLoc();
    return ParseRoundingModeOp(Start, Operands);
  }
  default: {
    // This a memory operand or a register. We have some parsing complications
    // as a '(' may be part of an immediate expression or the addressing mode
    // block. This is complicated by the fact that an assembler-level variable
    // may refer either to a register or an immediate expression.

    SMLoc Loc = Parser.getTok().getLoc(), EndLoc;
    const MCExpr *Expr = nullptr;
    MCRegister Reg;
    if (getLexer().isNot(AsmToken::LParen)) {
      // No '(' so this is either a displacement expression or a register.
      if (Parser.parseExpression(Expr, EndLoc))
        return true;
      if (auto *RE = dyn_cast<X86MCExpr>(Expr)) {
        // Segment Register. Reset Expr and copy value to register.
        Expr = nullptr;
        Reg = RE->getReg();

        // Check the register.
        if (Reg == X86::EIZ || Reg == X86::RIZ)
          return Error(
              Loc, "%eiz and %riz can only be used as index registers",
              SMRange(Loc, EndLoc));
        if (Reg == X86::RIP)
          return Error(Loc, "%rip can only be used as a base register",
                       SMRange(Loc, EndLoc));
        // Return register that are not segment prefixes immediately.
        if (!Parser.parseOptionalToken(AsmToken::Colon)) {
          Operands.push_back(X86Operand::CreateReg(Reg, Loc, EndLoc));
          return false;
        }
        if (!getX86MCRegisterClass(X86::SEGMENT_REGRegClassID).contains(Reg))
          return Error(Loc, "invalid segment register");
        // Accept a '*' absolute memory reference after the segment. Place it
        // before the full memory operand.
        if (getLexer().is(AsmToken::Star))
          Operands.push_back(X86Operand::CreateToken("*", consumeToken()));
      }
    }
    // This is a Memory operand.
    return ParseMemOperand(Reg, Expr, Loc, EndLoc, Operands);
  }
  }
}

// X86::COND_INVALID if not a recognized condition code or alternate mnemonic,
// otherwise the EFLAGS Condition Code enumerator.
X86::CondCode X86AsmParser::ParseConditionCode(StringRef CC) {
  return StringSwitch<X86::CondCode>(CC)
      .Case("o", X86::COND_O)            // Overflow
      .Case("no", X86::COND_NO)          // No Overflow
      .Cases({"b", "nae"}, X86::COND_B)  // Below/Neither Above nor Equal
      .Cases({"ae", "nb"}, X86::COND_AE) // Above or Equal/Not Below
      .Cases({"e", "z"}, X86::COND_E)    // Equal/Zero
      .Cases({"ne", "nz"}, X86::COND_NE) // Not Equal/Not Zero
      .Cases({"be", "na"}, X86::COND_BE) // Below or Equal/Not Above
      .Cases({"a", "nbe"}, X86::COND_A)  // Above/Neither Below nor Equal
      .Case("s", X86::COND_S)            // Sign
      .Case("ns", X86::COND_NS)          // No Sign
      .Cases({"p", "pe"}, X86::COND_P)   // Parity/Parity Even
      .Cases({"np", "po"}, X86::COND_NP) // No Parity/Parity Odd
      .Cases({"l", "nge"}, X86::COND_L)  // Less/Neither Greater nor Equal
      .Cases({"ge", "nl"}, X86::COND_GE) // Greater or Equal/Not Less
      .Cases({"le", "ng"}, X86::COND_LE) // Less or Equal/Not Greater
      .Cases({"g", "nle"}, X86::COND_G)  // Greater/Neither Less nor Equal
      .Default(X86::COND_INVALID);
}

// true on failure, false otherwise
// If no {z} mark was found - Parser doesn't advance
bool X86AsmParser::ParseZ(std::unique_ptr<X86Operand> &Z, SMLoc StartLoc) {
  MCAsmParser &Parser = getParser();
  // Assuming we are just pass the '{' mark, quering the next token
  // Searched for {z}, but none was found. Return false, as no parsing error was
  // encountered
  if (!(getLexer().is(AsmToken::Identifier) &&
        (getLexer().getTok().getIdentifier() == "z")))
    return false;
  Parser.Lex(); // Eat z
  // Query and eat the '}' mark
  if (!getLexer().is(AsmToken::RCurly))
    return Error(getLexer().getLoc(), "Expected } at this point");
  Parser.Lex(); // Eat '}'
  // Assign Z with the {z} mark operand
  Z = X86Operand::CreateToken("{z}", StartLoc);
  return false;
}

// true on failure, false otherwise
bool X86AsmParser::HandleAVX512Operand(OperandVector &Operands) {
  MCAsmParser &Parser = getParser();
  if (getLexer().is(AsmToken::LCurly)) {
    // Eat "{" and mark the current place.
    const SMLoc consumedToken = consumeToken();
    // Distinguish {1to<NUM>} from {%k<NUM>}.
    if(getLexer().is(AsmToken::Integer)) {
      // Parse memory broadcasting ({1to<NUM>}).
      if (getLexer().getTok().getIntVal() != 1)
        return TokError("Expected 1to<NUM> at this point");
      StringRef Prefix = getLexer().getTok().getString();
      Parser.Lex(); // Eat first token of 1to8
      if (!getLexer().is(AsmToken::Identifier))
        return TokError("Expected 1to<NUM> at this point");
      // Recognize only reasonable suffixes.
      SmallVector<char, 5> BroadcastVector;
      StringRef BroadcastString = (Prefix + getLexer().getTok().getIdentifier())
                                      .toStringRef(BroadcastVector);
      if (!BroadcastString.starts_with("1to"))
        return TokError("Expected 1to<NUM> at this point");
      const char *BroadcastPrimitive =
          StringSwitch<const char *>(BroadcastString)
              .Case("1to2", "{1to2}")
              .Case("1to4", "{1to4}")
              .Case("1to8", "{1to8}")
              .Case("1to16", "{1to16}")
              .Case("1to32", "{1to32}")
              .Default(nullptr);
      if (!BroadcastPrimitive)
        return TokError("Invalid memory broadcast primitive.");
      Parser.Lex(); // Eat trailing token of 1toN
      if (!getLexer().is(AsmToken::RCurly))
        return TokError("Expected } at this point");
      Parser.Lex();  // Eat "}"
      Operands.push_back(X86Operand::CreateToken(BroadcastPrimitive,
                                                 consumedToken));
      // No AVX512 specific primitives can pass
      // after memory broadcasting, so return.
      return false;
    } else {
      // Parse either {k}{z}, {z}{k}, {k} or {z}
      // last one have no meaning, but GCC accepts it
      // Currently, we're just pass a '{' mark
      std::unique_ptr<X86Operand> Z;
      if (ParseZ(Z, consumedToken))
        return true;
      // Reaching here means that parsing of the allegadly '{z}' mark yielded
      // no errors.
      // Query for the need of further parsing for a {%k<NUM>} mark
      if (!Z || getLexer().is(AsmToken::LCurly)) {
        SMLoc StartLoc = Z ? consumeToken() : consumedToken;
        // Parse an op-mask register mark ({%k<NUM>}), which is now to be
        // expected
        MCRegister RegNo;
        SMLoc RegLoc;
        if (!parseRegister(RegNo, RegLoc, StartLoc) &&
            getX86MCRegisterClass(X86::VK1RegClassID).contains(RegNo)) {
          if (RegNo == X86::K0)
            return Error(RegLoc, "Register k0 can't be used as write mask");
          if (!getLexer().is(AsmToken::RCurly))
            return Error(getLexer().getLoc(), "Expected } at this point");
          Operands.push_back(X86Operand::CreateToken("{", StartLoc));
          Operands.push_back(
              X86Operand::CreateReg(RegNo, StartLoc, StartLoc));
          Operands.push_back(X86Operand::CreateToken("}", consumeToken()));
        } else
          return Error(getLexer().getLoc(),
                        "Expected an op-mask register at this point");
        // {%k<NUM>} mark is found, inquire for {z}
        if (getLexer().is(AsmToken::LCurly) && !Z) {
          // Have we've found a parsing error, or found no (expected) {z} mark
          // - report an error
          if (ParseZ(Z, consumeToken()) || !Z)
            return Error(getLexer().getLoc(),
                         "Expected a {z} mark at this point");

        }
        // '{z}' on its own is meaningless, hence should be ignored.
        // on the contrary - have it been accompanied by a K register,
        // allow it.
        if (Z)
          Operands.push_back(std::move(Z));
      }
    }
  }
  return false;
}

/// Returns false if okay and true if there was an overflow.
bool X86AsmParser::CheckDispOverflow(MCRegister BaseReg, MCRegister IndexReg,
                                     const MCExpr *Disp, SMLoc Loc) {
  // If the displacement is a constant, check overflows. For 64-bit addressing,
  // gas requires isInt<32> and otherwise reports an error. For others, gas
  // reports a warning and allows a wider range. E.g. gas allows
  // [-0xffffffff,0xffffffff] for 32-bit addressing (e.g. Linux kernel uses
  // `leal -__PAGE_OFFSET(%ecx),%esp` where __PAGE_OFFSET is 0xc0000000).
  if (BaseReg || IndexReg) {
    if (auto CE = dyn_cast<MCConstantExpr>(Disp)) {
      auto Imm = CE->getValue();
      bool Is64 =
          getX86MCRegisterClass(X86::GR64RegClassID).contains(BaseReg) ||
          getX86MCRegisterClass(X86::GR64RegClassID).contains(IndexReg);
      bool Is16 = getX86MCRegisterClass(X86::GR16RegClassID).contains(BaseReg);
      if (Is64) {
        if (!isInt<32>(Imm))
          return Error(Loc, "displacement " + Twine(Imm) +
                                " is not within [-2147483648, 2147483647]");
      } else if (!Is16) {
        if (!isUInt<32>(Imm < 0 ? -uint64_t(Imm) : uint64_t(Imm))) {
          Warning(Loc, "displacement " + Twine(Imm) +
                           " shortened to 32-bit signed " +
                           Twine(static_cast<int32_t>(Imm)));
        }
      } else if (!isUInt<16>(Imm < 0 ? -uint64_t(Imm) : uint64_t(Imm))) {
        Warning(Loc, "displacement " + Twine(Imm) +
                         " shortened to 16-bit signed " +
                         Twine(static_cast<int16_t>(Imm)));
      }
    }
  }
  return false;
}

/// ParseMemOperand: 'seg : disp(basereg, indexreg, scale)'.  The '%ds:' prefix
/// has already been parsed if present. disp may be provided as well.
bool X86AsmParser::ParseMemOperand(MCRegister SegReg, const MCExpr *Disp,
                                   SMLoc StartLoc, SMLoc EndLoc,
                                   OperandVector &Operands) {
  MCAsmParser &Parser = getParser();
  SMLoc Loc;
  // Based on the initial passed values, we may be in any of these cases, we are
  // in one of these cases (with current position (*)):

  //   1. seg : * disp  (base-index-scale-expr)
  //   2. seg : *(disp) (base-index-scale-expr)
  //   3. seg :       *(base-index-scale-expr)
  //   4.        disp  *(base-index-scale-expr)
  //   5.      *(disp)  (base-index-scale-expr)
  //   6.             *(base-index-scale-expr)
  //   7.  disp *
  //   8. *(disp)

  // If we do not have an displacement yet, check if we're in cases 4 or 6 by
  // checking if the first object after the parenthesis is a register (or an
  // identifier referring to a register) and parse the displacement or default
  // to 0 as appropriate.
  auto isAtMemOperand = [this]() {
    if (this->getLexer().isNot(AsmToken::LParen))
      return false;
    AsmToken Buf[2];
    StringRef Id;
    auto TokCount = this->getLexer().peekTokens(Buf, true);
    if (TokCount == 0)
      return false;
    switch (Buf[0].getKind()) {
    case AsmToken::Percent:
    case AsmToken::Comma:
      return true;
    // These lower cases are doing a peekIdentifier.
    case AsmToken::At:
    case AsmToken::Dollar:
      if ((TokCount > 1) &&
          (Buf[1].is(AsmToken::Identifier) || Buf[1].is(AsmToken::String)) &&
          (Buf[0].getLoc().getPointer() + 1 == Buf[1].getLoc().getPointer()))
        Id = StringRef(Buf[0].getLoc().getPointer(),
                       Buf[1].getIdentifier().size() + 1);
      break;
    case AsmToken::Identifier:
    case AsmToken::String:
      Id = Buf[0].getIdentifier();
      break;
    default:
      return false;
    }
    // We have an ID. Check if it is bound to a register.
    if (!Id.empty()) {
      MCSymbol *Sym = this->getContext().getOrCreateSymbol(Id);
      if (Sym->isVariable()) {
        auto V = Sym->getVariableValue();
        return isa<X86MCExpr>(V);
      }
    }
    return false;
  };

  if (!Disp) {
    // Parse immediate if we're not at a mem operand yet.
    if (!isAtMemOperand()) {
      if (Parser.parseTokenLoc(Loc) || Parser.parseExpression(Disp, EndLoc))
        return true;
      assert(!isa<X86MCExpr>(Disp) && "Expected non-register here.");
    } else {
      // Disp is implicitly zero if we haven't parsed it yet.
      Disp = MCConstantExpr::create(0, Parser.getContext());
    }
  }

  // We are now either at the end of the operand or at the '(' at the start of a
  // base-index-scale-expr.

  if (!parseOptionalToken(AsmToken::LParen)) {
    if (!SegReg)
      Operands.push_back(
          X86Operand::CreateMem(getPointerWidth(), Disp, StartLoc, EndLoc));
    else
      Operands.push_back(X86Operand::CreateMem(getPointerWidth(), SegReg, Disp,
                                               0, 0, 1, StartLoc, EndLoc));
    return false;
  }

  // If we reached here, then eat the '(' and Process
  // the rest of the memory operand.
  MCRegister BaseReg, IndexReg;
  unsigned Scale = 1;
  SMLoc BaseLoc = getLexer().getLoc();
  const MCExpr *E;
  StringRef ErrMsg;

  // Parse BaseReg if one is provided.
  if (getLexer().isNot(AsmToken::Comma) && getLexer().isNot(AsmToken::RParen)) {
    if (Parser.parseExpression(E, EndLoc) ||
        check(!isa<X86MCExpr>(E), BaseLoc, "expected register here"))
      return true;

    // Check the register.
    BaseReg = cast<X86MCExpr>(E)->getReg();
    if (BaseReg == X86::EIZ || BaseReg == X86::RIZ)
      return Error(BaseLoc, "eiz and riz can only be used as index registers",
                   SMRange(BaseLoc, EndLoc));
  }

  if (parseOptionalToken(AsmToken::Comma)) {
    // Following the comma we should have either an index register, or a scale
    // value. We don't support the later form, but we want to parse it
    // correctly.
    //
    // Even though it would be completely consistent to support syntax like
    // "1(%eax,,1)", the assembler doesn't. Use "eiz" or "riz" for this.
    if (getLexer().isNot(AsmToken::RParen)) {
      if (Parser.parseTokenLoc(Loc) || Parser.parseExpression(E, EndLoc))
        return true;

      if (!isa<X86MCExpr>(E)) {
        // We've parsed an unexpected Scale Value instead of an index
        // register. Interpret it as an absolute.
        int64_t ScaleVal;
        if (!E->evaluateAsAbsolute(ScaleVal, getStreamer().getAssemblerPtr()))
          return Error(Loc, "expected absolute expression");
        if (ScaleVal != 1)
          Warning(Loc, "scale factor without index register is ignored");
        Scale = 1;
      } else { // IndexReg Found.
        IndexReg = cast<X86MCExpr>(E)->getReg();

        if (BaseReg == X86::RIP)
          return Error(Loc,
                       "%rip as base register can not have an index register");
        if (IndexReg == X86::RIP)
          return Error(Loc, "%rip is not allowed as an index register");

        if (parseOptionalToken(AsmToken::Comma)) {
          // Parse the scale amount:
          //  ::= ',' [scale-expression]

          // A scale amount without an index is ignored.
          if (getLexer().isNot(AsmToken::RParen)) {
            int64_t ScaleVal;
            if (Parser.parseTokenLoc(Loc) ||
                Parser.parseAbsoluteExpression(ScaleVal))
              return Error(Loc, "expected scale expression");
            Scale = (unsigned)ScaleVal;
            // Validate the scale amount.
            if (getX86MCRegisterClass(X86::GR16RegClassID).contains(BaseReg) &&
                Scale != 1)
              return Error(Loc, "scale factor in 16-bit address must be 1");
            if (checkScale(Scale, ErrMsg))
              return Error(Loc, ErrMsg);
          }
        }
      }
    }
  }

  // Ok, we've eaten the memory operand, verify we have a ')' and eat it too.
  if (parseToken(AsmToken::RParen, "unexpected token in memory operand"))
    return true;

  // This is to support otherwise illegal operand (%dx) found in various
  // unofficial manuals examples (e.g. "out[s]?[bwl]? %al, (%dx)") and must now
  // be supported. Mark such DX variants separately fix only in special cases.
  if (BaseReg == X86::DX && !IndexReg && Scale == 1 && !SegReg &&
      isa<MCConstantExpr>(Disp) &&
      cast<MCConstantExpr>(Disp)->getValue() == 0) {
    Operands.push_back(X86Operand::CreateDXReg(BaseLoc, BaseLoc));
    return false;
  }

  if (CheckBaseRegAndIndexRegAndScale(BaseReg, IndexReg, Scale, is64BitMode(),
                                      ErrMsg))
    return Error(BaseLoc, ErrMsg);

  if (CheckDispOverflow(BaseReg, IndexReg, Disp, BaseLoc))
    return true;

  if (SegReg || BaseReg || IndexReg)
    Operands.push_back(X86Operand::CreateMem(getPointerWidth(), SegReg, Disp,
                                             BaseReg, IndexReg, Scale, StartLoc,
                                             EndLoc));
  else
    Operands.push_back(
        X86Operand::CreateMem(getPointerWidth(), Disp, StartLoc, EndLoc));
  return false;
}

// Parse either a standard primary expression or a register.
bool X86AsmParser::parsePrimaryExpr(const MCExpr *&Res, SMLoc &EndLoc) {
  MCAsmParser &Parser = getParser();
  // See if this is a register first.
  if (getTok().is(AsmToken::Percent) ||
      (isParsingIntelSyntax() && getTok().is(AsmToken::Identifier) &&
       MatchRegisterName(Parser.getTok().getString()))) {
    SMLoc StartLoc = Parser.getTok().getLoc();
    MCRegister RegNo;
    if (parseRegister(RegNo, StartLoc, EndLoc))
      return true;
    Res = X86MCExpr::create(RegNo, Parser.getContext());
    return false;
  }
  return Parser.parsePrimaryExpr(Res, EndLoc, nullptr);
}

/// NASM's "np" templates: instructions that must have no 66, F2 or F3
/// prefix, since with one they would be another instruction.
static bool isNasmNoPrefix(const MCInstrInfo &MII, unsigned Opc) {
  uint64_t TS = MII.get(Opc).TSFlags;
  if ((TS & X86II::EncodingMask) != X86II::LEGACY || (TS & X86II::OpPrefixMask))
    return false;
  StringRef N = MII.getName(Opc);
  if (N.starts_with("MMX_"))
    return N != "MMX_EMMS";
  if ((TS & X86II::OpMapMask) == X86II::TB &&
      ((TS >> X86II::SSEDomainShift) & 3) == 1)
    return true;
  return StringSwitch<bool>(N)
      .Cases({"CLAC", "STAC", "CLFLUSH", "CLDEMOTE", "LFENCE", "MFENCE"}, true)
      .Cases({"SFENCE", "FXSAVE", "FXSAVE64", "FXRSTOR", "FXRSTOR64"}, true)
      .Cases({"XSAVE", "XSAVE64", "XRSTOR", "XRSTOR64", "XSAVEC"}, true)
      .Cases({"XSAVEC64", "XSAVEOPT", "XSAVEOPT64", "XSAVES", "XSAVES64"}, true)
      .Cases({"XRSTORS", "XRSTORS64", "LDMXCSR", "STMXCSR"}, true)
      .Cases({"MOVNTImr", "MOVNTI_64mr", "WBINVD", "SERIALIZE"}, true)
      .Cases({"ENCLS", "ENCLU", "ENCLV", "PCONFIG", "WRMSRNS"}, true)
      .Cases({"VMREAD32rr", "VMREAD32mr", "VMREAD64rr", "VMREAD64mr"}, true)
      .Cases({"VMWRITE32rr", "VMWRITE32rm", "VMWRITE64rr"}, true)
      .Cases({"VMWRITE64rm", "VMPTRLDm", "VMPTRSTm"}, true)
      .Default(false);
}

bool X86AsmParser::parseInstruction(ParseInstructionInfo &Info, StringRef Name,
                                    SMLoc NameLoc, OperandVector &Operands) {
  MCAsmParser &Parser = getParser();
  InstInfo = &Info;

  // Reset the forced VEX encoding.
  ForcedOpcodePrefix = OpcodePrefix_Default;
  ForcedDispEncoding = DispEncoding_Default;
  ForcedLongImmediate = false;
  // XRELEASE stays with the line's instruction across the prefixes after it.
  GasXRelease = PendingGasXRelease ||
                (GasXRelease && (PendingGasData16 || PendingGasAddr));
  PendingGasXRelease = false;
  PendingGasXAcquire = false;
  PendingGasData16 = false;
  PendingGasAddr = false;
  NasmPushSize = 0;
  NasmAddressSize = 0;
  NasmShortBranch = false;
  NasmFarSize = -1;
  NasmDwordImm = false;
  NasmByteImm.reset();
  NasmWideSByteWidth = 0;
  NasmStrictQword = false;
  NasmOpSize = Parser.takeNasmOpSize();
  NasmSizedMnemonic = false;
  NasmPrefixOpSize = NasmOpSize;
  // NASM: O64 outside 64-bit mode leaves the instruction's operands invalid;
  // it is checked like any other size prefix, then refused.
  NasmBadO64 = NasmOpSize == 64 && !is64BitMode();
  NasmBadA64 = Parser.takeNasmBadAddr64();
  NasmBadA16 = Parser.takeNasmBadAddr16();
  NasmAddrImpossible = false;
  NasmDispSizeLoc = SMLoc();
  if (NasmBadO64)
    NasmOpSize = 0;
  NasmMnemonicSize = NasmKeywordSize = NasmMovSregSize = 0;
  NasmWrittenMnemonic = Name.lower();
  NasmOpcodeByte = NasmModRMReg = -1;
  NasmZU = false;
  UseApxExtendedReg = false;
  ForcedNoFlag = false;

  // Parse pseudo prefixes.
  while (true) {
    if (Name == "{") {
      if (getLexer().isNot(AsmToken::Identifier))
        return Error(Parser.getTok().getLoc(), "Unexpected token after '{'");
      std::string Prefix = Parser.getTok().getString().lower();
      Parser.Lex(); // Eat identifier.
      if (getLexer().isNot(AsmToken::RCurly))
        return Error(Parser.getTok().getLoc(), "Expected '}'");
      Parser.Lex(); // Eat curly.

      if (Prefix == "rex")
        ForcedOpcodePrefix = OpcodePrefix_REX;
      else if (Prefix == "rex2")
        ForcedOpcodePrefix = OpcodePrefix_REX2;
      else if (Prefix == "vex")
        ForcedOpcodePrefix = OpcodePrefix_VEX;
      else if (Prefix == "vex2")
        ForcedOpcodePrefix = OpcodePrefix_VEX2;
      else if (Prefix == "vex3")
        ForcedOpcodePrefix = OpcodePrefix_VEX3;
      else if (Prefix == "evex")
        ForcedOpcodePrefix = OpcodePrefix_EVEX;
      else if (Prefix == "disp8")
        ForcedDispEncoding = DispEncoding_Disp8;
      else if (Prefix == "disp32")
        ForcedDispEncoding = DispEncoding_Disp32;
      else if (Prefix == "nf")
        ForcedNoFlag = true;
      else if (Prefix == "zu" && Parser.isParsingNasm())
        NasmZU = true;
      else
        return Error(NameLoc, "unknown prefix");

      NameLoc = Parser.getTok().getLoc();
      if (getLexer().is(AsmToken::LCurly)) {
        Parser.Lex();
        Name = "{";
      } else {
        if (getLexer().isNot(AsmToken::Identifier))
          return Error(Parser.getTok().getLoc(), "Expected identifier");
        // FIXME: The mnemonic won't match correctly if its not in lower case.
        Name = Parser.getTok().getString();
        if (Parser.isParsingNasm()) {
          NasmMnemonic = Name.lower();
          Name = NasmMnemonic;
        }
        Parser.Lex();
      }
      continue;
    }
    // Parse MASM style pseudo prefixes.
    if (isParsingMSInlineAsm()) {
      if (Name.equals_insensitive("vex"))
        ForcedOpcodePrefix = OpcodePrefix_VEX;
      else if (Name.equals_insensitive("vex2"))
        ForcedOpcodePrefix = OpcodePrefix_VEX2;
      else if (Name.equals_insensitive("vex3"))
        ForcedOpcodePrefix = OpcodePrefix_VEX3;
      else if (Name.equals_insensitive("evex"))
        ForcedOpcodePrefix = OpcodePrefix_EVEX;

      if (ForcedOpcodePrefix != OpcodePrefix_Default) {
        if (getLexer().isNot(AsmToken::Identifier))
          return Error(Parser.getTok().getLoc(), "Expected identifier");
        // FIXME: The mnemonic won't match correctly if its not in lower case.
        Name = Parser.getTok().getString();
        NameLoc = Parser.getTok().getLoc();
        Parser.Lex();
      }
    }
    break;
  }

  if (Parser.isParsingNasm()) {
    // NASM also takes pseudo prefixes after the mnemonic: "add {nf} rax, rbx".
    while (getLexer().is(AsmToken::LCurly)) {
      AsmToken Buf[2];
      if (getLexer().peekTokens(Buf) != 2 ||
          Buf[0].isNot(AsmToken::Identifier) ||
          Buf[1].isNot(AsmToken::RCurly) ||
          !setNasmPseudoPrefix(Buf[0].getIdentifier().lower()))
        break;
      Parser.Lex();
      Parser.Lex();
      Parser.Lex();
    }
    // {zu} selects SETZUcc; other instructions are handled once their
    // operands are known.
    if (NasmZU && Name.starts_with_insensitive("set") &&
        !Name.starts_with_insensitive("setzu")) {
      NasmMnemonic = "setzu" + Name.substr(3).lower();
      Name = NasmMnemonic;
      NasmZU = false;
    }
  }

  // Support the suffix syntax for overriding displacement size as well.
  if (Name.consume_back(".d32")) {
    ForcedDispEncoding = DispEncoding_Disp32;
  } else if (Name.consume_back(".d8")) {
    ForcedDispEncoding = DispEncoding_Disp8;
  }

  StringRef PatchedName = Name;

  // NASM sized mnemonics that the Intel tables lack: assemble the base
  // mnemonic with that operand size, unless O16/O32/O64 already gave one.
  if (Parser.isParsingNasm()) {
    static const struct {
      const char *Name, *Base;
      unsigned Size;
    } Sized[] = {
        {"retw", "ret", 16},      {"retd", "ret", 32},
        {"retq", "ret", 64},      {"retnw", "ret", 16},
        {"retnd", "ret", 32},     {"retnq", "ret", 64},
        {"retfw", "retf", 16},    {"retfd", "retf", 32},
        {"iretw", "iret", 16},    {"pushfw", "pushf", 16},
        {"popfw", "popf", 16},    {"leavew", "leave", 16},
        {"leaved", "leave", 32},  {"leaveq", "leave", 64},
        {"enterw", "enter", 16},  {"enterd", "enter", 32},
        {"enterq", "enter", 64},
    };
    // JCXZ needs a 16-bit address size, which 64-bit mode does not have.
    if (is64BitMode() && Name.equals_insensitive("jcxz"))
      return Error(NameLoc, "invalid operand sizes for instruction");
    // UD0 is 0F FF, with or without operands, as UD1 (0F B9 /r) or UD2
    // (0F 0B); INT1 is F1, as INT3 (CC); HINT_NOPn is 0F 18+n/8 /(n%8), as
    // NOP r/m (0F 1F /0).
    unsigned HintNop;
    if (Name.equals_insensitive("ud0")) {
      Name = PatchedName =
          getLexer().is(AsmToken::EndOfStatement) ? "ud2" : "ud1";
      NasmOpcodeByte = 0xff;
    } else if (Name.equals_insensitive("int1") ||
               Name.equals_insensitive("icebp")) {
      Name = PatchedName = "int3";
      NasmOpcodeByte = 0xf1;
    } else if (Name.size() > 8 &&
               Name.substr(0, 8).equals_insensitive("hint_nop") &&
               !Name.substr(8).getAsInteger(10, HintNop) && HintNop < 64 &&
               (Name.size() == 9 || Name[8] != '0')) {
      Name = PatchedName = "nop";
      NasmOpcodeByte = 0x18 + HintNop / 8;
      NasmModRMReg = HintNop % 8;
    }
    for (const auto &E : Sized)
      if (Name.equals_insensitive(E.Name)) {
        Name = PatchedName = E.Base;
        NasmMnemonicSize = E.Size;
        if (!NasmOpSize) {
          NasmOpSize = E.Size;
          NasmSizedMnemonic = true;
        }
        break;
      }
  }

  // Hack to skip "short" following Jcc.
  if (isParsingIntelSyntax() &&
      (PatchedName == "jmp" || PatchedName == "jc" || PatchedName == "jnc" ||
       PatchedName == "jcxz" || PatchedName == "jecxz" ||
       (PatchedName.starts_with("j") &&
        ParseConditionCode(PatchedName.substr(1)) != X86::COND_INVALID))) {
    StringRef NextTok = Parser.getTok().getString();
    if (Parser.isParsingMasm() || Parser.isParsingNasm()
            ? NextTok.equals_insensitive("short")
            : NextTok == "short") {
      SMLoc NameEndLoc =
          NameLoc.getFromPointer(NameLoc.getPointer() + Name.size());
      if (Parser.isParsingNasm() && PatchedName.equals_insensitive("jmp") &&
          Parser.hasNasmBndPrefix())
        return TokError("bnd prefix is not allowed");
      if (Parser.isParsingNasm() && PatchedName.equals_insensitive("jmp") &&
          Parser.hasNasmNoBndPrefix())
        return TokError("nobnd prefix is not allowed");
      // Eat the short keyword.
      Parser.Lex();
      NasmShortBranch = Parser.isParsingNasm();
      // MS and GAS ignore the short keyword; they both determine the jmp type
      // based on the distance of the label. (NASM does emit different code with
      // and without "short," though.)
      InstInfo->AsmRewrites->emplace_back(AOK_Skip, NameEndLoc,
                                          NextTok.size() + 1);
    }
  }

  // FIXME: Hack to recognize setneb as setne.
  if (PatchedName.starts_with("set") && PatchedName.ends_with("b") &&
      PatchedName != "setzub" && PatchedName != "setzunb" &&
      PatchedName != "setb" && PatchedName != "setnb")
    PatchedName = PatchedName.substr(0, Name.size()-1);

  unsigned ComparisonPredicate = ~0U;

  // FIXME: Hack to recognize cmp<comparison code>{sh,ss,sd,ph,ps,pd}.
  if ((PatchedName.starts_with("cmp") || PatchedName.starts_with("vcmp")) &&
      (PatchedName.ends_with("ss") || PatchedName.ends_with("sd") ||
       PatchedName.ends_with("sh") || PatchedName.ends_with("ph") ||
       PatchedName.ends_with("bf16") || PatchedName.ends_with("ps") ||
       PatchedName.ends_with("pd"))) {
    bool IsVCMP = PatchedName[0] == 'v';
    unsigned CCIdx = IsVCMP ? 4 : 3;
    unsigned suffixLength = PatchedName.ends_with("bf16") ? 5 : 2;
    unsigned CC = StringSwitch<unsigned>(
      PatchedName.slice(CCIdx, PatchedName.size() - suffixLength))
      .Case("eq",       0x00)
      .Case("eq_oq",    0x00)
      .Case("lt",       0x01)
      .Case("lt_os",    0x01)
      .Case("le",       0x02)
      .Case("le_os",    0x02)
      .Case("unord",    0x03)
      .Case("unord_q",  0x03)
      .Case("neq",      0x04)
      .Case("neq_uq",   0x04)
      .Case("nlt",      0x05)
      .Case("nlt_us",   0x05)
      .Case("nle",      0x06)
      .Case("nle_us",   0x06)
      .Case("ord",      0x07)
      .Case("ord_q",    0x07)
      /* AVX only from here */
      .Case("eq_uq",    0x08)
      .Case("nge",      0x09)
      .Case("nge_us",   0x09)
      .Case("ngt",      0x0A)
      .Case("ngt_us",   0x0A)
      .Case("false",    0x0B)
      .Case("false_oq", 0x0B)
      .Case("neq_oq",   0x0C)
      .Case("ge",       0x0D)
      .Case("ge_os",    0x0D)
      .Case("gt",       0x0E)
      .Case("gt_os",    0x0E)
      .Case("true",     0x0F)
      .Case("true_uq",  0x0F)
      .Case("eq_os",    0x10)
      .Case("lt_oq",    0x11)
      .Case("le_oq",    0x12)
      .Case("unord_s",  0x13)
      .Case("neq_us",   0x14)
      .Case("nlt_uq",   0x15)
      .Case("nle_uq",   0x16)
      .Case("ord_s",    0x17)
      .Case("eq_us",    0x18)
      .Case("nge_uq",   0x19)
      .Case("ngt_uq",   0x1A)
      .Case("false_os", 0x1B)
      .Case("neq_os",   0x1C)
      .Case("ge_oq",    0x1D)
      .Case("gt_oq",    0x1E)
      .Case("true_us",  0x1F)
      .Default(~0U);
    if (CC != ~0U && (IsVCMP || CC < 8) &&
        (IsVCMP || PatchedName.back() != 'h')) {
      if (PatchedName.ends_with("ss"))
        PatchedName = IsVCMP ? "vcmpss" : "cmpss";
      else if (PatchedName.ends_with("sd"))
        PatchedName = IsVCMP ? "vcmpsd" : "cmpsd";
      else if (PatchedName.ends_with("ps"))
        PatchedName = IsVCMP ? "vcmpps" : "cmpps";
      else if (PatchedName.ends_with("pd"))
        PatchedName = IsVCMP ? "vcmppd" : "cmppd";
      else if (PatchedName.ends_with("sh"))
        PatchedName = "vcmpsh";
      else if (PatchedName.ends_with("ph"))
        PatchedName = "vcmpph";
      else if (PatchedName.ends_with("bf16"))
        PatchedName = "vcmpbf16";
      else
        llvm_unreachable("Unexpected suffix!");

      ComparisonPredicate = CC;
    }
  }

  // FIXME: Hack to recognize vpcmp<comparison code>{ub,uw,ud,uq,b,w,d,q}.
  if (PatchedName.starts_with("vpcmp") &&
      (PatchedName.back() == 'b' || PatchedName.back() == 'w' ||
       PatchedName.back() == 'd' || PatchedName.back() == 'q')) {
    unsigned SuffixSize = PatchedName.drop_back().back() == 'u' ? 2 : 1;
    unsigned CC = StringSwitch<unsigned>(
      PatchedName.slice(5, PatchedName.size() - SuffixSize))
      .Case("eq",    0x0) // Only allowed on unsigned. Checked below.
      .Case("lt",    0x1)
      .Case("le",    0x2)
      //.Case("false", 0x3) // Not a documented alias.
      .Case("neq",   0x4)
      .Case("nlt",   0x5)
      .Case("nle",   0x6)
      //.Case("true",  0x7) // Not a documented alias.
      .Default(~0U);
    if (CC != ~0U && (CC != 0 || SuffixSize == 2)) {
      switch (PatchedName.back()) {
      default: llvm_unreachable("Unexpected character!");
      case 'b': PatchedName = SuffixSize == 2 ? "vpcmpub" : "vpcmpb"; break;
      case 'w': PatchedName = SuffixSize == 2 ? "vpcmpuw" : "vpcmpw"; break;
      case 'd': PatchedName = SuffixSize == 2 ? "vpcmpud" : "vpcmpd"; break;
      case 'q': PatchedName = SuffixSize == 2 ? "vpcmpuq" : "vpcmpq"; break;
      }
      // Set up the immediate to push into the operands later.
      ComparisonPredicate = CC;
    }
  }

  // FIXME: Hack to recognize vpcom<comparison code>{ub,uw,ud,uq,b,w,d,q}.
  if (PatchedName.starts_with("vpcom") &&
      (PatchedName.back() == 'b' || PatchedName.back() == 'w' ||
       PatchedName.back() == 'd' || PatchedName.back() == 'q')) {
    unsigned SuffixSize = PatchedName.drop_back().back() == 'u' ? 2 : 1;
    unsigned CC = StringSwitch<unsigned>(
      PatchedName.slice(5, PatchedName.size() - SuffixSize))
      .Case("lt",    0x0)
      .Case("le",    0x1)
      .Case("gt",    0x2)
      .Case("ge",    0x3)
      .Case("eq",    0x4)
      .Case("neq",   0x5)
      .Case("false", 0x6)
      .Case("true",  0x7)
      .Default(~0U);
    if (CC != ~0U) {
      switch (PatchedName.back()) {
      default: llvm_unreachable("Unexpected character!");
      case 'b': PatchedName = SuffixSize == 2 ? "vpcomub" : "vpcomb"; break;
      case 'w': PatchedName = SuffixSize == 2 ? "vpcomuw" : "vpcomw"; break;
      case 'd': PatchedName = SuffixSize == 2 ? "vpcomud" : "vpcomd"; break;
      case 'q': PatchedName = SuffixSize == 2 ? "vpcomuq" : "vpcomq"; break;
      }
      // Set up the immediate to push into the operands later.
      ComparisonPredicate = CC;
    }
  }

  // Determine whether this is an instruction prefix.
  // FIXME:
  // Enhance prefixes integrity robustness. for example, following forms
  // are currently tolerated:
  // repz repnz <insn>    ; GAS errors for the use of two similar prefixes
  // lock addq %rax, %rbx ; Destination operand must be of memory type
  // xacquire <insn>      ; xacquire must be accompanied by 'lock'
  bool IsPrefix =
      StringSwitch<bool>(Name)
          .Cases({"cs", "ds", "es", "fs", "gs", "ss"}, true)
          .Cases({"rex64", "data32", "data16", "addr32", "addr16"}, true)
          .Cases({"xacquire", "xrelease"}, true)
          .Cases({"acquire", "release"}, isParsingIntelSyntax())
          .Default(false);
  if (Name == "xrelease" && !Parser.isParsingNasm() &&
      getLexer().isNot(AsmToken::EndOfStatement))
    PendingGasXRelease = true;
  if (Name == "xacquire" && !Parser.isParsingNasm() &&
      getLexer().isNot(AsmToken::EndOfStatement))
    PendingGasXAcquire = true;
  if (Name == "data16" && !Parser.isParsingNasm() && is32BitMode() &&
      getLexer().isNot(AsmToken::EndOfStatement))
    PendingGasData16 = true;
  if (Name == (is32BitMode() ? "addr16" : "addr32") &&
      !Parser.isParsingNasm() && getLexer().isNot(AsmToken::EndOfStatement))
    PendingGasAddr = true;

  auto isLockRepeatNtPrefix = [](StringRef N) {
    return StringSwitch<bool>(N)
        .Cases({"lock", "rep", "repe", "repz", "repne", "repnz", "notrack"},
               true)
        .Default(false);
  };

  bool CurlyAsEndOfStatement = false;

  unsigned Flags = X86::IP_NO_PREFIX;
  while (isLockRepeatNtPrefix(Name.lower())) {
    unsigned Prefix =
        StringSwitch<unsigned>(Name)
            .Case("lock", X86::IP_HAS_LOCK)
            .Cases({"rep", "repe", "repz"}, X86::IP_HAS_REPEAT)
            .Cases({"repne", "repnz"}, X86::IP_HAS_REPEAT_NE)
            .Case("notrack", X86::IP_HAS_NOTRACK)
            .Default(X86::IP_NO_PREFIX); // Invalid prefix (impossible)
    Flags |= Prefix;
    if (getLexer().is(AsmToken::EndOfStatement)) {
      // We don't have real instr with the given prefix
      //  let's use the prefix as the instr.
      // TODO: there could be several prefixes one after another
      Flags = X86::IP_NO_PREFIX;
      break;
    }
    // FIXME: The mnemonic won't match correctly if its not in lower case.
    Name = Parser.getTok().getString();
    Parser.Lex(); // eat the prefix
    // Hack: we could have something like "rep # some comment" or
    //    "lock; cmpxchg16b $1" or "lock\0A\09incl" or "lock/incl"
    while (Name.starts_with(";") || Name.starts_with("\n") ||
           Name.starts_with("#") || Name.starts_with("\t") ||
           Name.starts_with("/")) {
      // FIXME: The mnemonic won't match correctly if its not in lower case.
      Name = Parser.getTok().getString();
      Parser.Lex(); // go to next prefix or instr
    }
  }

  if (Flags)
    PatchedName = Name;

  // Hacks to handle 'data16' and 'data32'
  if (PatchedName == "data16" && is16BitMode()) {
    return Error(NameLoc, "redundant data16 prefix");
  }
  if (PatchedName == "data32") {
    if (is32BitMode())
      return Error(NameLoc, "redundant data32 prefix");
    if (is64BitMode())
      return Error(NameLoc, "'data32' is not supported in 64-bit mode");
    // Hack to 'data16' for the table lookup.
    PatchedName = "data16";

    if (getLexer().isNot(AsmToken::EndOfStatement)) {
      StringRef Next = Parser.getTok().getString();
      getLexer().Lex();
      // data32 effectively changes the instruction suffix.
      // TODO Generalize.
      if (Next == "callw")
        Next = "calll";
      if (Next == "ljmpw")
        Next = "ljmpl";

      Name = Next;
      PatchedName = Name;
      ForcedDataPrefix = X86::Is32Bit;
      IsPrefix = false;
    }
  }

  Operands.push_back(X86Operand::CreateToken(PatchedName, NameLoc));

  // Push the immediate if we extracted one from the mnemonic.
  if (ComparisonPredicate != ~0U && !isParsingIntelSyntax()) {
    const MCExpr *ImmOp = MCConstantExpr::create(ComparisonPredicate,
                                                 getParser().getContext());
    Operands.push_back(X86Operand::CreateImm(ImmOp, NameLoc, NameLoc));
  }

  // Parse condtional flags after mnemonic.
  if ((Name.starts_with("ccmp") || Name.starts_with("ctest")) &&
      (getParser().isParsingNasm() ? parseNasmCFlags(Operands)
                                   : parseCFlagsOp(Operands)))
    return true;

  // This does the actual operand parsing.  Don't parse any more if we have a
  // prefix juxtaposed with an operation like "lock incl 4(%rax)", because we
  // just want to parse the "lock" as the first instruction and the "incl" as
  // the next one.
  if (getLexer().isNot(AsmToken::EndOfStatement) && !IsPrefix) {
    // Parse '*' modifier.
    if (getLexer().is(AsmToken::Star))
      Operands.push_back(X86Operand::CreateToken("*", consumeToken()));

    // Read the operands.
    while (true) {
      if (parseOperand(Operands, Name))
        return true;
      if (HandleAVX512Operand(Operands))
        return true;

      // check for comma and eat it
      if (getLexer().is(AsmToken::Comma))
        Parser.Lex();
      else
        break;
     }

    // In MS inline asm curly braces mark the beginning/end of a block,
    // therefore they should be interepreted as end of statement
    CurlyAsEndOfStatement =
        isParsingIntelSyntax() && isParsingMSInlineAsm() &&
        (getLexer().is(AsmToken::LCurly) || getLexer().is(AsmToken::RCurly));
    if (getLexer().isNot(AsmToken::EndOfStatement) && !CurlyAsEndOfStatement)
      return TokError("unexpected token in argument list");
  }

  // NASM {zu}: an operation with a register destination that has a new
  // data destination form uses it, with the destination repeated, which
  // zeroes the rest of the register; "imul r, r/m, imm" becomes IMULZU.
  // Other instructions with a 32- or 64-bit register destination zero the
  // upper part anyway, so ADCX and ADOX keep their legacy forms.
  if (NasmZU && Parser.isParsingNasm() && Operands.size() >= 2) {
    NasmZU = false;
    X86Operand &Mnem = static_cast<X86Operand &>(*Operands[0]);
    X86Operand &Dst = static_cast<X86Operand &>(*Operands[1]);
    std::string M = Mnem.getToken().lower();
    size_t N = Operands.size() - 1;
    bool Unary = M == "inc" || M == "dec" || M == "neg" || M == "not";
    bool Binary = M == "add" || M == "adc" || M == "and" || M == "or" ||
                  M == "sub" || M == "sbb" || M == "xor" || M == "imul" ||
                  M == "shl" || M == "sal" || M == "shr" || M == "sar" ||
                  M == "rol" || M == "ror" || M == "rcl" || M == "rcr";
    bool Double = M == "shld" || M == "shrd";
    bool Narrow =
        Dst.isReg() &&
        (getX86MCRegisterClass(X86::GR8RegClassID).contains(Dst.getReg()) ||
         getX86MCRegisterClass(X86::GR16RegClassID).contains(Dst.getReg()));
    bool Carry = M == "adcx" || M == "adox";
    if (!Dst.isReg() || (Carry && Narrow) ||
        !(Unary || Binary || Double || Carry || M == "imulzu"))
      return Error(NameLoc, "{zu} not applicable to this instruction");
    if (M == "imul" && N == 3) {
      NasmMnemonic = "imulzu";
      Mnem.setTokenValue(NasmMnemonic);
    } else if ((Unary && N == 1) || (Binary && N == 2) || (Double && N == 3)) {
      Operands.insert(Operands.begin() + 1,
                      X86Operand::CreateReg(Dst.getReg(), Dst.getStartLoc(),
                                            Dst.getEndLoc()));
    }
  }

  // Push the immediate if we extracted one from the mnemonic.
  if (ComparisonPredicate != ~0U && isParsingIntelSyntax()) {
    const MCExpr *ImmOp = MCConstantExpr::create(ComparisonPredicate,
                                                 getParser().getContext());
    Operands.push_back(X86Operand::CreateImm(ImmOp, NameLoc, NameLoc));
  }

  // Consume the EndOfStatement or the prefix separator Slash
  if (getLexer().is(AsmToken::EndOfStatement) ||
      (IsPrefix && getLexer().is(AsmToken::Slash)))
    Parser.Lex();
  else if (CurlyAsEndOfStatement)
    // Add an actual EndOfStatement before the curly brace
    Info.AsmRewrites->emplace_back(AOK_EndOfStatement,
                                   getLexer().getTok().getLoc(), 0);

  // This is for gas compatibility and cannot be done in td.
  // Adding "p" for some floating point with no argument.
  // For example: fsub --> fsubp
  bool IsFp =
    Name == "fsub" || Name == "fdiv" || Name == "fsubr" || Name == "fdivr";
  if (IsFp && Operands.size() == 1) {
    const char *Repl = StringSwitch<const char *>(Name)
      .Case("fsub", "fsubp")
      .Case("fdiv", "fdivp")
      .Case("fsubr", "fsubrp")
      .Case("fdivr", "fdivrp");
    static_cast<X86Operand &>(*Operands[0]).setTokenValue(Repl);
  }

  if ((Name == "mov" || Name == "movw" || Name == "movl") &&
      (Operands.size() == 3)) {
    X86Operand &Op1 = (X86Operand &)*Operands[1];
    X86Operand &Op2 = (X86Operand &)*Operands[2];
    SMLoc Loc = Op1.getEndLoc();
    // NASM encodes "mov r16, sreg" with an operand size prefix and
    // "mov sreg, r16" without one.
    if (getParser().isParsingNasm()) {
      // The size written, for the operand size prefix check.
      if (Op1.isReg() && Op2.isReg() &&
          getX86MCRegisterClass(X86::SEGMENT_REGRegClassID)
              .contains(Op1.getReg())) {
        MCRegister R = Op2.getReg();
        NasmMovSregSize =
            getX86MCRegisterClass(X86::GR16RegClassID).contains(R)   ? 16
            : getX86MCRegisterClass(X86::GR32RegClassID).contains(R) ? 32
            : getX86MCRegisterClass(X86::GR64RegClassID).contains(R) ? 64
                                                                     : 0;
      }
      if (Op1.isReg() && Op2.isReg() &&
          getX86MCRegisterClass(X86::SEGMENT_REGRegClassID)
              .contains(Op1.getReg()) &&
          getX86MCRegisterClass(X86::GR16RegClassID).contains(Op2.getReg()) &&
          !is16BitMode())
        Operands[2] =
            X86Operand::CreateReg(getX86SubSuperRegister(Op2.getReg(), 32),
                                  Op2.getStartLoc(), Op2.getEndLoc());
    }
    // Moving a 32 or 16 bit value into a segment register has the same
    // behavior. Modify such instructions to always take shorter form.
    else if (Op1.isReg() && Op2.isReg() &&
             getX86MCRegisterClass(X86::SEGMENT_REGRegClassID)
                 .contains(Op2.getReg()) &&
             (getX86MCRegisterClass(X86::GR16RegClassID)
                  .contains(Op1.getReg()) ||
              getX86MCRegisterClass(X86::GR32RegClassID)
                  .contains(Op1.getReg()))) {
      // Change instruction name to match new instruction.
      if (Name != "mov" && Name[3] == (is16BitMode() ? 'l' : 'w')) {
        Name = is16BitMode() ? "movw" : "movl";
        Operands[0] = X86Operand::CreateToken(Name, NameLoc);
      }
      // Select the correct equivalent 16-/32-bit source register.
      MCRegister Reg =
          getX86SubSuperRegister(Op1.getReg(), is16BitMode() ? 16 : 32);
      Operands[1] = X86Operand::CreateReg(Reg, Loc, Loc);
    }
  }

  // This is a terrible hack to handle "out[s]?[bwl]? %al, (%dx)" ->
  // "outb %al, %dx".  Out doesn't take a memory form, but this is a widely
  // documented form in various unofficial manuals, so a lot of code uses it.
  if ((Name == "outb" || Name == "outsb" || Name == "outw" || Name == "outsw" ||
       Name == "outl" || Name == "outsl" || Name == "out" || Name == "outs") &&
      Operands.size() == 3) {
    X86Operand &Op = (X86Operand &)*Operands.back();
    if (Op.isDXReg())
      Operands.back() = X86Operand::CreateReg(X86::DX, Op.getStartLoc(),
                                              Op.getEndLoc());
  }
  // Same hack for "in[s]?[bwl]? (%dx), %al" -> "inb %dx, %al".
  if ((Name == "inb" || Name == "insb" || Name == "inw" || Name == "insw" ||
       Name == "inl" || Name == "insl" || Name == "in" || Name == "ins") &&
      Operands.size() == 3) {
    X86Operand &Op = (X86Operand &)*Operands[1];
    if (Op.isDXReg())
      Operands[1] = X86Operand::CreateReg(X86::DX, Op.getStartLoc(),
                                          Op.getEndLoc());
  }

  SmallVector<std::unique_ptr<MCParsedAsmOperand>, 2> TmpOperands;
  bool HadVerifyError = false;

  // Append default arguments to "ins[bwld]"
  if (Name.starts_with("ins") &&
      (Operands.size() == 1 || Operands.size() == 3) &&
      (Name == "insb" || Name == "insw" || Name == "insl" || Name == "insd" ||
       Name == "ins")) {

    AddDefaultSrcDestOperands(TmpOperands,
                              X86Operand::CreateReg(X86::DX, NameLoc, NameLoc),
                              DefaultMemDIOperand(NameLoc));
    HadVerifyError = VerifyAndAdjustOperands(Operands, TmpOperands);
  }

  // Append default arguments to "outs[bwld]"
  if (Name.starts_with("outs") &&
      (Operands.size() == 1 || Operands.size() == 3) &&
      (Name == "outsb" || Name == "outsw" || Name == "outsl" ||
       Name == "outsd" || Name == "outs")) {
    AddDefaultSrcDestOperands(TmpOperands, DefaultMemSIOperand(NameLoc),
                              X86Operand::CreateReg(X86::DX, NameLoc, NameLoc));
    HadVerifyError = VerifyAndAdjustOperands(Operands, TmpOperands);
  }

  // Transform "lods[bwlq]" into "lods[bwlq] ($SIREG)" for appropriate
  // values of $SIREG according to the mode. It would be nice if this
  // could be achieved with InstAlias in the tables.
  if (Name.starts_with("lods") &&
      (Operands.size() == 1 || Operands.size() == 2) &&
      (Name == "lods" || Name == "lodsb" || Name == "lodsw" ||
       Name == "lodsl" || Name == "lodsd" || Name == "lodsq")) {
    TmpOperands.push_back(DefaultMemSIOperand(NameLoc));
    HadVerifyError = VerifyAndAdjustOperands(Operands, TmpOperands);
  }

  // Transform "stos[bwlq]" into "stos[bwlq] ($DIREG)" for appropriate
  // values of $DIREG according to the mode. It would be nice if this
  // could be achieved with InstAlias in the tables.
  if (Name.starts_with("stos") &&
      (Operands.size() == 1 || Operands.size() == 2) &&
      (Name == "stos" || Name == "stosb" || Name == "stosw" ||
       Name == "stosl" || Name == "stosd" || Name == "stosq")) {
    TmpOperands.push_back(DefaultMemDIOperand(NameLoc));
    HadVerifyError = VerifyAndAdjustOperands(Operands, TmpOperands);
  }

  // Transform "scas[bwlq]" into "scas[bwlq] ($DIREG)" for appropriate
  // values of $DIREG according to the mode. It would be nice if this
  // could be achieved with InstAlias in the tables.
  if (Name.starts_with("scas") &&
      (Operands.size() == 1 || Operands.size() == 2) &&
      (Name == "scas" || Name == "scasb" || Name == "scasw" ||
       Name == "scasl" || Name == "scasd" || Name == "scasq")) {
    TmpOperands.push_back(DefaultMemDIOperand(NameLoc));
    HadVerifyError = VerifyAndAdjustOperands(Operands, TmpOperands);
  }

  // Add default SI and DI operands to "cmps[bwlq]".
  if (Name.starts_with("cmps") &&
      (Operands.size() == 1 || Operands.size() == 3) &&
      (Name == "cmps" || Name == "cmpsb" || Name == "cmpsw" ||
       Name == "cmpsl" || Name == "cmpsd" || Name == "cmpsq")) {
    AddDefaultSrcDestOperands(TmpOperands, DefaultMemDIOperand(NameLoc),
                              DefaultMemSIOperand(NameLoc));
    HadVerifyError = VerifyAndAdjustOperands(Operands, TmpOperands);
  }

  // Add default SI and DI operands to "movs[bwlq]".
  if (((Name.starts_with("movs") &&
        (Name == "movs" || Name == "movsb" || Name == "movsw" ||
         Name == "movsl" || Name == "movsd" || Name == "movsq")) ||
       (Name.starts_with("smov") &&
        (Name == "smov" || Name == "smovb" || Name == "smovw" ||
         Name == "smovl" || Name == "smovd" || Name == "smovq"))) &&
      (Operands.size() == 1 || Operands.size() == 3)) {
    if (Name == "movsd" && Operands.size() == 1 && !isParsingIntelSyntax())
      Operands.back() = X86Operand::CreateToken("movsl", NameLoc);
    AddDefaultSrcDestOperands(TmpOperands, DefaultMemSIOperand(NameLoc),
                              DefaultMemDIOperand(NameLoc));
    HadVerifyError = VerifyAndAdjustOperands(Operands, TmpOperands);
  }

  // Check if we encountered an error for one the string insturctions
  if (HadVerifyError) {
    return HadVerifyError;
  }

  // Transforms "xlat mem8" into "xlatb"
  if ((Name == "xlat" || Name == "xlatb") && Operands.size() == 2) {
    X86Operand &Op1 = static_cast<X86Operand &>(*Operands[1]);
    if (Op1.isMem8()) {
      Warning(Op1.getStartLoc(), "memory operand is only for determining the "
                                 "size, (R|E)BX will be used for the location");
      Operands.pop_back();
      static_cast<X86Operand &>(*Operands[0]).setTokenValue("xlatb");
    }
  }

  if (Flags)
    Operands.push_back(X86Operand::CreatePrefix(Flags, NameLoc, NameLoc));
  return false;
}

static bool convertSSEToAVX(MCInst &Inst) {
  ArrayRef<X86TableEntry> Table{X86SSE2AVXTable};
  unsigned Opcode = Inst.getOpcode();
  const auto I = llvm::lower_bound(Table, Opcode);
  if (I == Table.end() || I->OldOpc != Opcode)
    return false;

  Inst.setOpcode(I->NewOpc);
  // AVX variant of BLENDVPD/BLENDVPS/PBLENDVB instructions has more
  // operand compare to SSE variant, which is added below
  if (X86::isBLENDVPD(Opcode) || X86::isBLENDVPS(Opcode) ||
      X86::isPBLENDVB(Opcode))
    Inst.addOperand(Inst.getOperand(2));

  return true;
}

static bool isNasmDefault64(unsigned Opc);

// NASM encodes the EVEX forms of the ALU instructions with two registers
// with the "reg, r/m" opcode (03 for ADD).
static unsigned getNasmEvexAluRev(unsigned Opc) {
#define NASM_REV(OP, V)                                                        \
  case X86::OP##8rr_##V:                                                       \
    return X86::OP##8rr_##V##_REV;                                             \
  case X86::OP##16rr_##V:                                                      \
    return X86::OP##16rr_##V##_REV;                                            \
  case X86::OP##32rr_##V:                                                      \
    return X86::OP##32rr_##V##_REV;                                            \
  case X86::OP##64rr_##V:                                                      \
    return X86::OP##64rr_##V##_REV;
#define NASM_REV4(OP)                                                          \
  NASM_REV(OP, EVEX) NASM_REV(OP, ND) NASM_REV(OP, NF) NASM_REV(OP, NF_ND)
  switch (Opc) {
    NASM_REV4(ADD)
    NASM_REV4(SUB)
    NASM_REV4(AND)
    NASM_REV4(OR)
    NASM_REV4(XOR)
    NASM_REV(ADC, EVEX)
    NASM_REV(ADC, ND)
    NASM_REV(SBB, EVEX)
    NASM_REV(SBB, ND)
  }
#undef NASM_REV4
#undef NASM_REV
  return 0;
}

bool X86AsmParser::processInstruction(MCInst &Inst, const OperandVector &Ops) {
  // XRELEASE goes only with the ModRM forms of a MOV store (Intel SDM,
  // "Hardware Lock Elision"), so GNU as gives XRELEASE on the same line as a
  // store of the accumulator to a direct address that form, not the moffs
  // form, which would take the prefix as REP.
  // DATA16, ADDR16 or ADDR32 written after it leaves it for the instruction.
  unsigned PfxOpc = Inst.getOpcode();
  if (GasXRelease && PfxOpc != X86::DATA16_PREFIX &&
      PfxOpc != X86::ADDR16_PREFIX && PfxOpc != X86::ADDR32_PREFIX) {
    GasXRelease = false;
    unsigned NewOpc = 0, Reg = 0;
    // The moffs form of the mode's address size; ADDR16 or ADDR32 written
    // on the line gives the ModRM form the other one later.
    bool Ad16 = is16BitMode();
    switch (Inst.getOpcode()) {
    case X86::MOV8o32a:
      NewOpc = Ad16 ? 0 : X86::MOV8mr, Reg = X86::AL;
      break;
    case X86::MOV16o32a:
      NewOpc = Ad16 ? 0 : X86::MOV16mr, Reg = X86::AX;
      break;
    case X86::MOV32o32a:
      NewOpc = Ad16 ? 0 : X86::MOV32mr, Reg = X86::EAX;
      break;
    case X86::MOV8o16a:
      NewOpc = Ad16 ? X86::MOV8mr : 0, Reg = X86::AL;
      break;
    case X86::MOV16o16a:
      NewOpc = Ad16 ? X86::MOV16mr : 0, Reg = X86::AX;
      break;
    case X86::MOV32o16a:
      NewOpc = Ad16 ? X86::MOV32mr : 0, Reg = X86::EAX;
      break;
    }
    if (NewOpc && !is64BitMode()) {
      MCInst New;
      New.setOpcode(NewOpc);
      New.setLoc(Inst.getLoc());
      New.setFlags(Inst.getFlags() |
                   (HeldGasXRelease ? unsigned(X86::IP_HAS_XRELEASE) : 0));
      New.addOperand(MCOperand::createReg(0));
      New.addOperand(MCOperand::createImm(1));
      New.addOperand(MCOperand::createReg(0));
      New.addOperand(Inst.getOperand(0));
      New.addOperand(Inst.getOperand(1));
      New.addOperand(MCOperand::createReg(Reg));
      Inst = New;
      return true;
    }
  }
  if (getParser().isParsingNasm())
    if (unsigned Rev = getNasmEvexAluRev(Inst.getOpcode())) {
      Inst.setOpcode(Rev);
      return true;
    }
  // NASM, like its optimizer: {nf} ROR/ROL with a new destination and an
  // immediate count becomes RORX, and {nf} SAR/SHL/SHR with a new
  // destination and a CL count becomes SARX/SHLX/SHRX, which leave the flags
  // alone without an EVEX prefix.
  if (getParser().isParsingNasm() && ForcedOpcodePrefix != OpcodePrefix_EVEX) {
    unsigned Opc = Inst.getOpcode();
    unsigned New = 0;
    bool Rol = false, Shift = false;
    switch (Opc) {
    case X86::ROL32ri_NF_ND: Rol = true; [[fallthrough]];
    case X86::ROR32ri_NF_ND: New = X86::RORX32ri; break;
    case X86::ROL64ri_NF_ND: Rol = true; [[fallthrough]];
    case X86::ROR64ri_NF_ND: New = X86::RORX64ri; break;
    case X86::ROL32mi_NF_ND: Rol = true; [[fallthrough]];
    case X86::ROR32mi_NF_ND: New = X86::RORX32mi; break;
    case X86::ROL64mi_NF_ND: Rol = true; [[fallthrough]];
    case X86::ROR64mi_NF_ND: New = X86::RORX64mi; break;
    case X86::SAR32rCL_NF_ND: New = X86::SARX32rr; Shift = true; break;
    case X86::SAR64rCL_NF_ND: New = X86::SARX64rr; Shift = true; break;
    case X86::SHL32rCL_NF_ND: New = X86::SHLX32rr; Shift = true; break;
    case X86::SHL64rCL_NF_ND: New = X86::SHLX64rr; Shift = true; break;
    case X86::SHR32rCL_NF_ND: New = X86::SHRX32rr; Shift = true; break;
    case X86::SHR64rCL_NF_ND: New = X86::SHRX64rr; Shift = true; break;
    case X86::SAR32mCL_NF_ND: New = X86::SARX32rm; Shift = true; break;
    case X86::SAR64mCL_NF_ND: New = X86::SARX64rm; Shift = true; break;
    case X86::SHL32mCL_NF_ND: New = X86::SHLX32rm; Shift = true; break;
    case X86::SHL64mCL_NF_ND: New = X86::SHLX64rm; Shift = true; break;
    case X86::SHR32mCL_NF_ND: New = X86::SHRX32rm; Shift = true; break;
    case X86::SHR64mCL_NF_ND: New = X86::SHRX64rm; Shift = true; break;
    }
    if (New) {
      MCInst Out;
      Out.setOpcode(New);
      Out.setLoc(Inst.getLoc());
      Out.setFlags(Inst.getFlags());
      for (const MCOperand &Op : Inst)
        Out.addOperand(Op);
      bool Is64 = MII.get(New).TSFlags & X86II::REX_W;
      if (Shift) {
        Out.addOperand(MCOperand::createReg(Is64 ? X86::RCX : X86::ECX));
      } else {
        MCOperand &Imm = Out.getOperand(Out.getNumOperands() - 1);
        if (Imm.isImm()) {
          unsigned Bits = Is64 ? 64 : 32;
          int64_t N = Imm.getImm() & (Bits - 1);
          Imm.setImm(Rol ? (Bits - N) & (Bits - 1) : N);
        } else if (Rol) {
          New = 0;
        }
      }
      if (New) {
        Inst = Out;
        return true;
      }
    }
  }
  // NASM in 64-bit mode: relative branches have no 16-bit form, and RETD,
  // LEAVED and the like have no 32-bit one.
  if (getParser().isParsingNasm() && is64BitMode() && NasmOpSize) {
    unsigned Opc = Inst.getOpcode();
    bool RelBranch = Opc == X86::JMP_1 || Opc == X86::JMP_2 ||
                     Opc == X86::JMP_4 || Opc == X86::JCC_1 ||
                     Opc == X86::JCC_2 || Opc == X86::JCC_4 ||
                     Opc == X86::CALL64pcrel32 || Opc == X86::LOOP ||
                     Opc == X86::LOOPE || Opc == X86::LOOPNE ||
                     Opc == X86::JRCXZ;
    if ((NasmOpSize == 16 && RelBranch) ||
        (NasmOpSize == 32 && NasmSizedMnemonic && isNasmDefault64(Opc))) {
      NasmOpSize = NasmPrefixOpSize = 0;
      NasmNoMatch = true;
      Error(Ops[0]->getStartLoc(),
            Opc == X86::JRCXZ ? "invalid operand sizes for instruction"
                              : "instruction not supported in 64-bit mode");
      return false;
    }
  }
  // NASM assembles IRET, PUSHF, POPF and segment register pushes and pops in
  // the mode's operand size; O16 or a sized mnemonic adds the prefix back.
  if (getParser().isParsingNasm() && !is16BitMode()) {
    bool In64 = is64BitMode();
    unsigned New = 0;
    switch (Inst.getOpcode()) {
    case X86::IRET16: New = X86::IRET32; break;
    case X86::PUSHF16: New = In64 ? X86::PUSHF64 : X86::PUSHF32; break;
    case X86::POPF16: New = In64 ? X86::POPF64 : X86::POPF32; break;
    case X86::PUSHFS16: New = In64 ? X86::PUSHFS64 : X86::PUSHFS32; break;
    case X86::PUSHGS16: New = In64 ? X86::PUSHGS64 : X86::PUSHGS32; break;
    case X86::POPFS16: New = In64 ? X86::POPFS64 : X86::POPFS32; break;
    case X86::POPGS16: New = In64 ? X86::POPGS64 : X86::POPGS32; break;
    case X86::PUSHCS16: New = X86::PUSHCS32; break;
    case X86::PUSHDS16: New = X86::PUSHDS32; break;
    case X86::PUSHES16: New = X86::PUSHES32; break;
    case X86::PUSHSS16: New = X86::PUSHSS32; break;
    case X86::POPDS16: New = X86::POPDS32; break;
    case X86::POPES16: New = X86::POPES32; break;
    case X86::POPSS16: New = X86::POPSS32; break;
    case X86::CALLpcrel32:
      // "o16 call label": a 16-bit displacement.
      if (NasmOpSize == 16 && !In64)
        New = X86::CALLpcrel16;
      break;
    }
    if (New) {
      Inst.setOpcode(New);
      return true;
    }
  }
  // NASM keeps a BND or NOBND JMP in its near form: neither prefix is
  // accepted on the short form. {disp32} keeps it near in assembly output,
  // where the prefix itself may not survive.
  if (getParser().isParsingNasm() && Inst.getOpcode() == X86::JMP_1 &&
      !NasmShortBranch &&
      (getParser().hasNasmBndPrefix() || getParser().hasNasmNoBndPrefix())) {
    Inst.setOpcode(is16BitMode() ? X86::JMP_2 : X86::JMP_4);
    Inst.setFlags(Inst.getFlags() | X86::IP_USE_DISP32);
    return true;
  }
  // NASM "o16 push 1000" in 32-bit code and the like: the immediate takes
  // the operand size written.
  if (getParser().isParsingNasm() && NasmOpSize) {
    unsigned Opc = Inst.getOpcode(), New = 0;
    if (NasmOpSize == 16 && (Opc == X86::PUSH32i || Opc == X86::PUSH64i32))
      New = X86::PUSH16i;
    else if (NasmOpSize == 32 && Opc == X86::PUSH16i && !is64BitMode())
      New = X86::PUSH32i;
    if (New) {
      Inst.setOpcode(New);
      return true;
    }
  }
  if (getParser().isParsingNasm() && is16BitMode() && NasmOpSize == 32 &&
      Inst.getOpcode() == X86::CALLpcrel16) {
    Inst.setOpcode(X86::CALLpcrel32);
    return true;
  }
  // NASM "jmp word label" in 32-bit code and the like: a branch with an
  // operand size other than the mode's. As in NASM it stays short where it
  // can, and its near form takes a displacement of that size. SHORT is
  // emitted as fixed bytes with the prefix.
  if (getParser().isParsingNasm() && !is64BitMode() && NasmOpSize &&
      NasmOpSize != (is16BitMode() ? 16u : 32u)) {
    unsigned Opc = Inst.getOpcode();
    bool Short = Opc == X86::JMP_1 || Opc == X86::JCC_1;
    // The mode's own near form (NEAR is {disp32}) is turned to the other.
    bool ModeNear = is16BitMode() ? Opc == X86::JMP_2 || Opc == X86::JCC_2
                                  : Opc == X86::JMP_4 || Opc == X86::JCC_4;
    if (((Short && !NasmShortBranch &&
          !(Inst.getFlags() & X86::IP_BRANCH_OTHER_OP_SIZE)) ||
         ModeNear) &&
        setBranchOtherOpSize(Inst))
      return true;
  }
  // NASM gives "mov r64, symbol" a full 64-bit immediate, and turns
  // "mov r64, imm" with an unsigned 32-bit imm into "mov r32, imm".
  if (getParser().isParsingNasm() && NasmStrictQword &&
      Inst.getOpcode() == X86::MOV64ri32) {
    Inst.setOpcode(X86::MOV64ri);
    return true;
  }
  if (getParser().isParsingNasm() && !NasmDwordImm && !NasmStrictQword &&
      (Inst.getOpcode() == X86::MOV64ri32 ||
       Inst.getOpcode() == X86::MOV64ri)) {
    const MCOperand &Op = Inst.getOperand(1);
    int64_t V = 0;
    if (Inst.getOpcode() == X86::MOV64ri32 && Op.isExpr() &&
        !Op.getExpr()->evaluateAsAbsolute(V)) {
      Inst.setOpcode(X86::MOV64ri);
      return true;
    }
    if ((Op.isImm() && isUInt<32>(Op.getImm())) ||
        (Op.isExpr() && Op.getExpr()->evaluateAsAbsolute(V) && isUInt<32>(V))) {
      // The 32-bit form must not get O64's REX.W.
      NasmOpSize = 0;
      MCInst New;
      New.setOpcode(X86::MOV32ri);
      New.setLoc(Inst.getLoc());
      New.setFlags(Inst.getFlags());
      New.addOperand(MCOperand::createReg(
          getX86SubSuperRegister(Inst.getOperand(0).getReg(), 32)));
      New.addOperand(Op);
      Inst = New;
      return true;
    }
  }
  if (NasmAddressSize) {
    unsigned Size = NasmAddressSize;
    NasmAddressSize = 0;
    uint64_t AdSize = MII.get(Inst.getOpcode()).TSFlags & X86II::AdSizeMask;
    bool Selected = (Size == 16 && AdSize == X86II::AdSize16) ||
                    (Size == 32 && AdSize == X86II::AdSize32);
    if (!Selected) {
      // A ModRM operand without registers takes the other address size's
      // displacement form (disp16 or disp32); in 64-bit mode the SIB form
      // also works with a 32-bit address.
      unsigned F = Inst.getFlags() | X86::IP_HAS_AD_SIZE;
      if (!is64BitMode())
        F |= X86::IP_NASM_OTHER_AD_SIZE;
      Inst.setFlags(F);
    }
  }
  if (NasmPushSize) {
    bool Short = Inst.getOpcode() == X86::PUSH16i8 ||
                 Inst.getOpcode() == X86::PUSH32i8 ||
                 Inst.getOpcode() == X86::PUSH64i8;
    bool Long = Inst.getOpcode() == X86::PUSH16i ||
                Inst.getOpcode() == X86::PUSH32i ||
                Inst.getOpcode() == X86::PUSH64i32;
    unsigned Size = NasmPushSize;
    NasmPushSize = 0;
    if (Short || Long) {
      unsigned New = Size == 16 ? (Short ? X86::PUSH16i8 : X86::PUSH16i)
                                : (Short ? X86::PUSH32i8 : X86::PUSH32i);
      if (New != Inst.getOpcode()) {
        Inst.setOpcode(New);
        return true;
      }
    }
  }
  if (ForcedLongImmediate) {
    ForcedLongImmediate = false;
    if (X86::useLongImmediateForm(Inst))
      return true;
  }

  if (getTargetOptions().X86Sse2Avx && convertSSEToAVX(Inst))
    return true;

  // NASM keeps the operands in the order written: swapping the sources of
  // "vaddps xmm0, xmm1, xmm9" changes which NaN comes out.
  if (ForcedOpcodePrefix != OpcodePrefix_VEX3 && !getParser().isParsingNasm() &&
      X86::optimizeInstFromVEX3ToVEX2(Inst, MII.get(Inst.getOpcode())))
    return true;

  if (X86::optimizeShiftRotateWithImmediateOne(Inst))
    return true;

  auto replaceWithCCMPCTEST = [&](unsigned Opcode) -> bool {
    if (ForcedOpcodePrefix == OpcodePrefix_EVEX) {
      Inst.setFlags(~(X86::IP_USE_EVEX)&Inst.getFlags());
      Inst.setOpcode(Opcode);
      Inst.addOperand(MCOperand::createImm(0));
      Inst.addOperand(MCOperand::createImm(10));
      return true;
    }
    return false;
  };

  switch (Inst.getOpcode()) {
  default: return false;
  case X86::JMP_1:
    // {disp32} forces a larger displacement as if the instruction was relaxed.
    // NOTE: 16-bit mode uses 16-bit displacement even though it says {disp32}.
    // This matches GNU assembler.
    if (ForcedDispEncoding == DispEncoding_Disp32) {
      Inst.setOpcode(is16BitMode() ? X86::JMP_2 : X86::JMP_4);
      return true;
    }

    return false;
  case X86::JCC_1:
    // {disp32} forces a larger displacement as if the instruction was relaxed.
    // NOTE: 16-bit mode uses 16-bit displacement even though it says {disp32}.
    // This matches GNU assembler.
    if (ForcedDispEncoding == DispEncoding_Disp32) {
      Inst.setOpcode(is16BitMode() ? X86::JCC_2 : X86::JCC_4);
      return true;
    }

    return false;
  case X86::INT: {
    // Transforms "int $3" into "int3" as a size optimization.
    // We can't write this as an InstAlias. NASM keeps "int 3" as CD 03.
    if (getParser().isParsingNasm() || !Inst.getOperand(0).isImm() ||
        Inst.getOperand(0).getImm() != 3)
      return false;
    Inst.clear();
    Inst.setOpcode(X86::INT3);
    return true;
  }
  // `{evex} cmp <>, <>` is alias of `ccmpt {dfv=} <>, <>`, and
  // `{evex} test <>, <>` is alias of `ctest {dfv=} <>, <>`
#define FROM_TO(FROM, TO)                                                      \
  case X86::FROM:                                                              \
    return replaceWithCCMPCTEST(X86::TO);
    FROM_TO(CMP64rr, CCMP64rr)
    FROM_TO(CMP64mi32, CCMP64mi32)
    FROM_TO(CMP64mi8, CCMP64mi8)
    FROM_TO(CMP64mr, CCMP64mr)
    FROM_TO(CMP64ri32, CCMP64ri32)
    FROM_TO(CMP64ri8, CCMP64ri8)
    FROM_TO(CMP64rm, CCMP64rm)

    FROM_TO(CMP32rr, CCMP32rr)
    FROM_TO(CMP32mi, CCMP32mi)
    FROM_TO(CMP32mi8, CCMP32mi8)
    FROM_TO(CMP32mr, CCMP32mr)
    FROM_TO(CMP32ri, CCMP32ri)
    FROM_TO(CMP32ri8, CCMP32ri8)
    FROM_TO(CMP32rm, CCMP32rm)

    FROM_TO(CMP16rr, CCMP16rr)
    FROM_TO(CMP16mi, CCMP16mi)
    FROM_TO(CMP16mi8, CCMP16mi8)
    FROM_TO(CMP16mr, CCMP16mr)
    FROM_TO(CMP16ri, CCMP16ri)
    FROM_TO(CMP16ri8, CCMP16ri8)
    FROM_TO(CMP16rm, CCMP16rm)

    FROM_TO(CMP8rr, CCMP8rr)
    FROM_TO(CMP8mi, CCMP8mi)
    FROM_TO(CMP8mr, CCMP8mr)
    FROM_TO(CMP8ri, CCMP8ri)
    FROM_TO(CMP8rm, CCMP8rm)

    FROM_TO(TEST64rr, CTEST64rr)
    FROM_TO(TEST64mi32, CTEST64mi32)
    FROM_TO(TEST64mr, CTEST64mr)
    FROM_TO(TEST64ri32, CTEST64ri32)

    FROM_TO(TEST32rr, CTEST32rr)
    FROM_TO(TEST32mi, CTEST32mi)
    FROM_TO(TEST32mr, CTEST32mr)
    FROM_TO(TEST32ri, CTEST32ri)

    FROM_TO(TEST16rr, CTEST16rr)
    FROM_TO(TEST16mi, CTEST16mi)
    FROM_TO(TEST16mr, CTEST16mr)
    FROM_TO(TEST16ri, CTEST16ri)

    FROM_TO(TEST8rr, CTEST8rr)
    FROM_TO(TEST8mi, CTEST8mi)
    FROM_TO(TEST8mr, CTEST8mr)
    FROM_TO(TEST8ri, CTEST8ri)
#undef FROM_TO
  }
}

bool X86AsmParser::validateInstruction(MCInst &Inst, const OperandVector &Ops) {
  using namespace X86;
  const MCRegisterInfo *MRI = getContext().getRegisterInfo();
  unsigned Opcode = Inst.getOpcode();
  uint64_t TSFlags = MII.get(Opcode).TSFlags;
  if (isVFCMADDCPH(Opcode) || isVFCMADDCSH(Opcode) || isVFMADDCPH(Opcode) ||
      isVFMADDCSH(Opcode)) {
    MCRegister Dest = Inst.getOperand(0).getReg();
    for (unsigned i = 2; i < Inst.getNumOperands(); i++)
      if (Inst.getOperand(i).isReg() && Dest == Inst.getOperand(i).getReg())
        return Warning(Ops[0]->getStartLoc(), "Destination register should be "
                                              "distinct from source registers");
  } else if (isVFCMULCPH(Opcode) || isVFCMULCSH(Opcode) || isVFMULCPH(Opcode) ||
             isVFMULCSH(Opcode)) {
    MCRegister Dest = Inst.getOperand(0).getReg();
    // The mask variants have different operand list. Scan from the third
    // operand to avoid emitting incorrect warning.
    //    VFMULCPHZrr   Dest, Src1, Src2
    //    VFMULCPHZrrk  Dest, Dest, Mask, Src1, Src2
    //    VFMULCPHZrrkz Dest, Mask, Src1, Src2
    for (unsigned i = ((TSFlags & X86II::EVEX_K) ? 2 : 1);
         i < Inst.getNumOperands(); i++)
      if (Inst.getOperand(i).isReg() && Dest == Inst.getOperand(i).getReg())
        return Warning(Ops[0]->getStartLoc(), "Destination register should be "
                                              "distinct from source registers");
  } else if (isV4FMADDPS(Opcode) || isV4FMADDSS(Opcode) ||
             isV4FNMADDPS(Opcode) || isV4FNMADDSS(Opcode) ||
             isVP4DPWSSDS(Opcode) || isVP4DPWSSD(Opcode)) {
    MCRegister Src2 =
        Inst.getOperand(Inst.getNumOperands() - X86::AddrNumOperands - 1)
            .getReg();
    unsigned Src2Enc = MRI->getEncodingValue(Src2);
    if (Src2Enc % 4 != 0) {
      StringRef RegName = X86IntelInstPrinter::getRegisterName(Src2);
      unsigned GroupStart = (Src2Enc / 4) * 4;
      unsigned GroupEnd = GroupStart + 3;
      return Warning(Ops[0]->getStartLoc(),
                     "source register '" + RegName + "' implicitly denotes '" +
                     RegName.take_front(3) + Twine(GroupStart) + "' to '" +
                     RegName.take_front(3) + Twine(GroupEnd) +
                     "' source group");
    }
  } else if (isVGATHERDPD(Opcode) || isVGATHERDPS(Opcode) ||
             isVGATHERQPD(Opcode) || isVGATHERQPS(Opcode) ||
             isVPGATHERDD(Opcode) || isVPGATHERDQ(Opcode) ||
             isVPGATHERQD(Opcode) || isVPGATHERQQ(Opcode)) {
    bool HasEVEX = (TSFlags & X86II::EncodingMask) == X86II::EVEX;
    if (HasEVEX) {
      unsigned Dest = MRI->getEncodingValue(Inst.getOperand(0).getReg());
      unsigned Index = MRI->getEncodingValue(
          Inst.getOperand(4 + X86::AddrIndexReg).getReg());
      if (Dest == Index)
        return Warning(Ops[0]->getStartLoc(), "index and destination registers "
                                              "should be distinct");
    } else {
      unsigned Dest = MRI->getEncodingValue(Inst.getOperand(0).getReg());
      unsigned Mask = MRI->getEncodingValue(Inst.getOperand(1).getReg());
      unsigned Index = MRI->getEncodingValue(
          Inst.getOperand(3 + X86::AddrIndexReg).getReg());
      if (Dest == Mask || Dest == Index || Mask == Index)
        return Warning(Ops[0]->getStartLoc(), "mask, index, and destination "
                                              "registers should be distinct");
    }
  } else if (isTCMMIMFP16PS(Opcode) || isTCMMRLFP16PS(Opcode) ||
             isTDPBF16PS(Opcode) || isTDPFP16PS(Opcode) || isTDPBSSD(Opcode) ||
             isTDPBSUD(Opcode) || isTDPBUSD(Opcode) || isTDPBUUD(Opcode)) {
    MCRegister SrcDest = Inst.getOperand(0).getReg();
    MCRegister Src1 = Inst.getOperand(2).getReg();
    MCRegister Src2 = Inst.getOperand(3).getReg();
    if (SrcDest == Src1 || SrcDest == Src2 || Src1 == Src2)
      return Error(Ops[0]->getStartLoc(), "all tmm registers must be distinct");
  }

  // High 8-bit regs (AH/BH/CH/DH) are incompatible with encodings that imply
  // extended prefixes:
  //  * Legacy path that would emit a REX (e.g. uses r8..r15 or sil/dil/bpl/spl)
  //  * EVEX
  //  * REX2
  // VEX/XOP don't use REX; they are excluded from the legacy check.
  const unsigned Enc = TSFlags & X86II::EncodingMask;
  if (Enc != X86II::VEX && Enc != X86II::XOP) {
    MCRegister HReg;
    bool UsesRex = TSFlags & X86II::REX_W;
    unsigned NumOps = Inst.getNumOperands();
    for (unsigned i = 0; i != NumOps; ++i) {
      const MCOperand &MO = Inst.getOperand(i);
      if (!MO.isReg())
        continue;
      MCRegister Reg = MO.getReg();
      if (Reg == X86::AH || Reg == X86::BH || Reg == X86::CH || Reg == X86::DH)
        HReg = Reg;
      if (X86II::isX86_64NonExtLowByteReg(Reg) ||
          X86II::isX86_64ExtendedReg(Reg))
        UsesRex = true;
    }

    if (HReg &&
        (Enc == X86II::EVEX || ForcedOpcodePrefix == OpcodePrefix_REX2 ||
         ForcedOpcodePrefix == OpcodePrefix_REX || UsesRex)) {
      StringRef RegName = X86IntelInstPrinter::getRegisterName(HReg);
      return Error(Ops[0]->getStartLoc(),
                   "can't encode '" + RegName.str() +
                       "' in an instruction requiring EVEX/REX2/REX prefix");
    }
  }

  if ((Opcode == X86::PREFETCHIT0 || Opcode == X86::PREFETCHIT1)) {
    const MCOperand &MO = Inst.getOperand(X86::AddrBaseReg);
    if (!MO.isReg() || MO.getReg() != X86::RIP)
      return Warning(
          Ops[0]->getStartLoc(),
          Twine((Inst.getOpcode() == X86::PREFETCHIT0 ? "'prefetchit0'"
                                                      : "'prefetchit1'")) +
              " only supports RIP-relative address");
  }
  return false;
}

void X86AsmParser::emitWarningForSpecialLVIInstruction(SMLoc Loc) {
  Warning(Loc, "Instruction may be vulnerable to LVI and "
               "requires manual mitigation");
  Note(SMLoc(), "See https://software.intel.com/"
                "security-software-guidance/insights/"
                "deep-dive-load-value-injection#specialinstructions"
                " for more information");
}

/// RET instructions and also instructions that indirect calls/jumps from memory
/// combine a load and a branch within a single instruction. To mitigate these
/// instructions against LVI, they must be decomposed into separate load and
/// branch instructions, with an LFENCE in between. For more details, see:
/// - X86LoadValueInjectionRetHardening.cpp
/// - X86LoadValueInjectionIndirectThunks.cpp
/// - https://software.intel.com/security-software-guidance/insights/deep-dive-load-value-injection
///
/// Returns `true` if a mitigation was applied or warning was emitted.
void X86AsmParser::applyLVICFIMitigation(MCInst &Inst, MCStreamer &Out) {
  // Information on control-flow instructions that require manual mitigation can
  // be found here:
  // https://software.intel.com/security-software-guidance/insights/deep-dive-load-value-injection#specialinstructions
  switch (Inst.getOpcode()) {
  case X86::RET16:
  case X86::RET32:
  case X86::RET64:
  case X86::RETI16:
  case X86::RETI32:
  case X86::RETI64: {
    MCInst ShlInst, FenceInst;
    bool Parse32 = is32BitMode() || Code16GCC;
    MCRegister Basereg =
        is64BitMode() ? X86::RSP : (Parse32 ? X86::ESP : X86::SP);
    const MCExpr *Disp = MCConstantExpr::create(0, getContext());
    auto ShlMemOp = X86Operand::CreateMem(getPointerWidth(), /*SegReg=*/0, Disp,
                                          /*BaseReg=*/Basereg, /*IndexReg=*/0,
                                          /*Scale=*/1, SMLoc{}, SMLoc{}, 0);
    ShlInst.setOpcode(X86::SHL64mi);
    ShlMemOp->addMemOperands(ShlInst, 5);
    ShlInst.addOperand(MCOperand::createImm(0));
    FenceInst.setOpcode(X86::LFENCE);
    Out.emitInstruction(ShlInst, getSTI());
    Out.emitInstruction(FenceInst, getSTI());
    return;
  }
  case X86::JMP16m:
  case X86::JMP32m:
  case X86::JMP64m:
  case X86::CALL16m:
  case X86::CALL32m:
  case X86::CALL64m:
    emitWarningForSpecialLVIInstruction(Inst.getLoc());
    return;
  }
}

/// To mitigate LVI, every instruction that performs a load can be followed by
/// an LFENCE instruction to squash any potential mis-speculation. There are
/// some instructions that require additional considerations, and may requre
/// manual mitigation. For more details, see:
/// https://software.intel.com/security-software-guidance/insights/deep-dive-load-value-injection
///
/// Returns `true` if a mitigation was applied or warning was emitted.
void X86AsmParser::applyLVILoadHardeningMitigation(MCInst &Inst,
                                                   MCStreamer &Out) {
  auto Opcode = Inst.getOpcode();
  auto Flags = Inst.getFlags();
  if ((Flags & X86::IP_HAS_REPEAT) || (Flags & X86::IP_HAS_REPEAT_NE)) {
    // Information on REP string instructions that require manual mitigation can
    // be found here:
    // https://software.intel.com/security-software-guidance/insights/deep-dive-load-value-injection#specialinstructions
    switch (Opcode) {
    case X86::CMPSB:
    case X86::CMPSW:
    case X86::CMPSL:
    case X86::CMPSQ:
    case X86::SCASB:
    case X86::SCASW:
    case X86::SCASL:
    case X86::SCASQ:
      emitWarningForSpecialLVIInstruction(Inst.getLoc());
      return;
    }
  } else if (Opcode == X86::REP_PREFIX || Opcode == X86::REPNE_PREFIX) {
    // If a REP instruction is found on its own line, it may or may not be
    // followed by a vulnerable instruction. Emit a warning just in case.
    emitWarningForSpecialLVIInstruction(Inst.getLoc());
    return;
  }

  const MCInstrDesc &MCID = MII.get(Inst.getOpcode());

  // Can't mitigate after terminators or calls. A control flow change may have
  // already occurred.
  if (MCID.isTerminator() || MCID.isCall())
    return;

  // LFENCE has the mayLoad property, don't double fence.
  if (MCID.mayLoad() && Inst.getOpcode() != X86::LFENCE) {
    MCInst FenceInst;
    FenceInst.setOpcode(X86::LFENCE);
    Out.emitInstruction(FenceInst, getSTI());
  }
}

MCCodeEmitter *X86AsmParser::getEmitter() {
  if (!FPEmitter) {
    std::string Err;
    const Target *T =
        TargetRegistry::lookupTarget(getSTI().getTargetTriple(), Err);
    if (!T)
      return nullptr;
    FPEmitter.reset(T->createMCCodeEmitter(MII, getContext()));
  }
  return FPEmitter.get();
}

// Whether the encoder gives a VEX instruction the three-byte (C4) form.
bool X86AsmParser::needsVEX3(const MCInst &Inst) {
  MCCodeEmitter *E = getEmitter();
  if (!E)
    return false;
  SmallVector<char, 16> Code;
  SmallVector<MCFixup, 4> Fixups;
  E->encodeInstruction(Inst, Code, Fixups, getSTI());
  for (char C : Code) {
    uint8_t B = C;
    // Skip any legacy prefix in front of the VEX prefix.
    if (B == 0x26 || B == 0x2E || B == 0x36 || B == 0x3E || B == 0x64 ||
        B == 0x65 || B == 0x66 || B == 0x67 || B == 0xF0 || B == 0xF2 ||
        B == 0xF3)
      continue;
    return B == 0xC4;
  }
  return false;
}

// An instruction XACQUIRE or XRELEASE goes with (Intel SDM, "Hardware Lock
// Elision": a locked instruction, XCHG with memory, and for XRELEASE a MOV
// store) that has a segment, 0x67 or 0x66 prefix of its own, which GNU as
// puts before the XACQUIRE or XRELEASE written ahead of the instruction.
bool X86AsmParser::gasPrefixBeforeHLE(const MCInst &Inst, bool Has67,
                                      bool Acquire) {
  const MCInstrDesc &Desc = MII.get(Inst.getOpcode());
  uint64_t TS = Desc.TSFlags;
  bool HLE = TS & X86II::LOCK || Inst.getFlags() & X86::IP_HAS_LOCK;
  switch (Inst.getOpcode()) {
  case X86::XCHG8rm:
  case X86::XCHG16rm:
  case X86::XCHG32rm:
  case X86::XCHG64rm:
    HLE = true;
    break;
  case X86::MOV8mr:
  case X86::MOV16mr:
  case X86::MOV32mr:
  case X86::MOV64mr:
  case X86::MOV8mi:
  case X86::MOV16mi:
  case X86::MOV32mi:
  case X86::MOV64mi32:
    HLE |= !Acquire;
    break;
  }
  if (!HLE || Inst.getFlags() & (X86::IP_HAS_REPEAT | X86::IP_HAS_REPEAT_NE))
    return false;
  int Mem = X86II::getMemoryOperandNo(TS);
  if (Mem >= 0) {
    Mem += X86II::getOperandBias(Desc);
    if (Inst.getOperand(Mem + X86::AddrSegmentReg).getReg())
      return true;
  }
  if (Has67 || Inst.getFlags() & X86::IP_HAS_AD_SIZE ||
      X86_MC::needsAddressSizeOverride(Inst, getSTI(), Mem, TS))
    return true;
  uint64_t OpSize = TS & X86II::OpSizeMask;
  return is16BitMode() ? OpSize == X86II::OpSize32 : OpSize == X86II::OpSize16;
}

void X86AsmParser::emitInstruction(MCInst &Inst, OperandVector &Operands,
                                   MCStreamer &Out) {
  // GNU as syntax: hold XRELEASE written before an instruction on its line
  // (see processInstruction); emit it here otherwise.
  if (!getParser().isParsingNasm()) {
    // The prefixes written before an instruction on its line are all held
    // until it is known; one written twice lets the first go.
    auto Hold = [&](bool &Held) {
      if (Held)
        flushHeldGasXRelease(Out);
      Held = true;
    };
    if (Inst.getOpcode() == X86::XRELEASE_PREFIX && PendingGasXRelease) {
      Hold(HeldGasXRelease);
      return;
    }
    if (Inst.getOpcode() == X86::XACQUIRE_PREFIX && PendingGasXAcquire) {
      Hold(HeldGasXAcquire);
      return;
    }
    if (Inst.getOpcode() == X86::DATA16_PREFIX && PendingGasData16) {
      Hold(HeldGasData16);
      return;
    }
    if ((Inst.getOpcode() == X86::ADDR16_PREFIX ||
         Inst.getOpcode() == X86::ADDR32_PREFIX) &&
        PendingGasAddr) {
      Hold(HeldGasAddr);
      return;
    }
    // DATA16 before a JMP or Jcc gives it the 16-bit operand size, which its
    // near form needs too: E9 with 0x66 takes a 16-bit displacement. A CALL
    // takes its 16-bit form.
    if (HeldGasData16 && setBranchOtherOpSize(Inst))
      HeldGasData16 = false;
    if (HeldGasData16 && Inst.getOpcode() == X86::CALLpcrel32) {
      Inst.setOpcode(X86::CALLpcrel16);
      HeldGasData16 = false;
    }
    // ADDR16 or ADDR32 before a moffs MOV: 0x67 changes the size of the
    // offset that follows the opcode.
    bool AddrTaken = HeldGasAddr && (setMoffsOtherAddrSize(Inst) ||
                                     setModRMOtherAddrSize(Inst));
    if (AddrTaken)
      HeldGasAddr = false;
    if (Inst.getFlags() & X86::IP_HAS_XRELEASE)
      HeldGasXRelease = false;
    // XACQUIRE or XRELEASE before an instruction it can go with goes with it
    // when the instruction has a segment, 0x67 or 0x66 prefix: GNU as puts
    // those first.
    if (HeldGasXRelease && gasPrefixBeforeHLE(Inst, AddrTaken, false)) {
      Inst.setFlags(Inst.getFlags() | X86::IP_HAS_XRELEASE);
      HeldGasXRelease = false;
    }
    if (HeldGasXAcquire && gasPrefixBeforeHLE(Inst, AddrTaken, true)) {
      Inst.setFlags(Inst.getFlags() | X86::IP_HAS_XACQUIRE);
      HeldGasXAcquire = false;
    }
    if (Inst.getFlags() & (X86::IP_HAS_XRELEASE | X86::IP_HAS_XACQUIRE) &&
        gasPrefixBeforeHLE(Inst, AddrTaken, false))
      Inst.setFlags(Inst.getFlags() | X86::IP_GAS_PREFIX_ORDER);
    // With the address size taken by the instruction, the other prefixes go
    // with it too, in GNU as's order (0x67, 0x66, then XRELEASE).
    if (AddrTaken &&
        (HeldGasData16 || Inst.getFlags() & X86::IP_HAS_XRELEASE)) {
      Inst.setFlags(Inst.getFlags() | X86::IP_GAS_PREFIX_ORDER |
                    (HeldGasData16 ? unsigned(X86::IP_HAS_OP_SIZE) : 0));
      HeldGasData16 = false;
    }
    flushHeldGasXRelease(Out);
  }
  if (LVIInlineAsmHardening &&
      getSTI().hasFeature(X86::FeatureLVIControlFlowIntegrity))
    applyLVICFIMitigation(Inst, Out);

  if (getParser().isParsingNasm() && NasmNoMatch) {
    SmallVector<uint8_t, 4> Pre;
    getParser().takeNasmPrefixBytes(Pre);
    NasmNoMatch = NasmBadA64 = NasmBadA16 = NasmAddrImpossible = false;
    NasmBadO64 = false;
    NasmByteImm.reset();
    NasmWideSByteWidth = 0;
    return;
  }
  if (getParser().isParsingNasm()) {
    // NASM warns about an immediate that does not fit; the encoder keeps
    // its low bytes.
    auto CheckImm = [&](unsigned Idx, unsigned Bytes) {
      if (Idx >= Inst.getNumOperands() || !Inst.getOperand(Idx).isImm())
        return;
      int64_t V = Inst.getOperand(Idx).getImm();
      int64_t Max = int64_t((uint64_t(1) << (Bytes * 8)) - 1);
      if (V > Max || V < -Max)
        Warning(Inst.getLoc(), Twine(Bytes == 1   ? "byte"
                                     : Bytes == 2 ? "word"
                                                  : "dword") +
                                   " exceeds bounds");
    };
    uint64_t TS = MII.get(Inst.getOpcode()).TSFlags;
    uint64_t ImmT = TS & X86II::ImmMask;
    // The sign-extended imm8 forms (0x83, 0x6a, 0x6b) hold a value of the
    // operand's width that fits once sign-extended.
    uint8_t Base = X86II::getBaseOpcodeFor(TS);
    uint64_t Map = TS & X86II::OpMapMask;
    bool SExt8 = ImmT == X86II::Imm8 &&
                 (Map == X86II::OB || Map == X86II::T_MAP4) &&
                 (Base == 0x83 || Base == 0x6a || Base == 0x6b);
    // "add eax, byte 0x90" takes a signed byte, "shufps xmm0, xmm1, byte
    // 0x90" an unsigned one. As in NASM, "and esp, byte 0xfffffff0" is a
    // signed byte written at the operand's width.
    std::optional<int64_t> ByteImm = NasmByteImm;
    NasmByteImm.reset();
    if (NasmWideSByteWidth && SExt8)
      Warning(NasmWideSByteLoc,
              Twine(NasmWideSByteWidth == 16 ? "word" : "dword") +
                  " exceeds bounds");
    NasmWideSByteWidth = 0;
    // BYTE goes with an imm8 form only: "test eax, byte 1" has none.
    if (ByteImm && Inst.getOpcode() != X86::ENTER &&
        (ImmT == X86II::Imm16 || ImmT == X86II::Imm32 ||
         ImmT == X86II::Imm32S || ImmT == X86II::Imm64)) {
      SmallVector<uint8_t, 4> Pre;
      getParser().takeNasmPrefixBytes(Pre);
      NasmOpSize = 0;
      Error(NasmByteImmLoc, "invalid operand sizes for instruction");
      return;
    }
    if (ByteImm && SExt8) {
      uint64_t UV = *ByteImm;
      unsigned W = NasmByteImmWidth;
      uint64_t Top = W == 16 || W == 32 ? uint64_t(1) << W : 0;
      if (UV > 127 && UV < uint64_t(-128) &&
          (!Top || UV < Top - 128 || UV > Top - 1))
        Warning(NasmByteImmLoc, "signed byte exceeds bounds");
    } else if (ByteImm && ImmT != 0 && !isUInt<8>(*ByteImm)) {
      Warning(NasmByteImmLoc, "unsigned byte exceeds bounds");
    }
    switch (Inst.getOpcode()) {
    case X86::FARJMP16i:
    case X86::FARCALL16i:
    case X86::FARJMP32i:
    case X86::FARCALL32i:
      // Offset, then segment.
      CheckImm(0, X86II::getSizeOfImm(TS));
      CheckImm(1, 2);
      break;
    case X86::AAD8i8:
    case X86::AAM8i8:
      // The base is an unsigned byte: "aad -1" and "aam 300" warn.
      if (!ByteImm && Inst.getOperand(0).isImm() &&
          !isUInt<8>(Inst.getOperand(0).getImm()))
        Warning(Inst.getLoc(), "unsigned byte exceeds bounds");
      break;
    case X86::ENTER:
      CheckImm(0, 2);
      if (!ByteImm && Inst.getOperand(1).isImm() &&
          !isUInt<8>(Inst.getOperand(1).getImm()))
        Warning(Inst.getLoc(), "unsigned byte exceeds bounds");
      break;
    default: {
      // parseNasmOperand has already checked a sign-extended imm8 against
      // the operand's width.
      if (!SExt8 &&
          (ImmT == X86II::Imm8 || ImmT == X86II::Imm16 || ImmT == X86II::Imm32))
        CheckImm(Inst.getNumOperands() - 1, X86II::getSizeOfImm(TS));
    }
    }
    SmallVector<uint8_t, 4> Pre;
    // BND goes with a near branch, call or return only: not with LOOP,
    // JCXZ or a far transfer.
    const MCInstrDesc &Desc = MII.get(Inst.getOpcode());
    auto NoBnd = [](unsigned Opc) {
      switch (Opc) {
      case X86::LOOP:
      case X86::LOOPE:
      case X86::LOOPNE:
      case X86::JCXZ:
      case X86::JECXZ:
      case X86::JRCXZ:
      case X86::FARJMP16i:
      case X86::FARJMP32i:
      case X86::FARJMP16m:
      case X86::FARJMP32m:
      case X86::FARJMP64m:
      case X86::FARCALL16i:
      case X86::FARCALL32i:
      case X86::FARCALL16m:
      case X86::FARCALL32m:
      case X86::FARCALL64m:
      case X86::LRET16:
      case X86::LRET32:
      case X86::LRET64:
      case X86::LRETI16:
      case X86::LRETI32:
      case X86::LRETI64:
      case X86::IRET16:
      case X86::IRET32:
      case X86::IRET64:
      case X86::XBEGIN_2:
      case X86::XBEGIN_4:
        return true;
      }
      return false;
    };
    bool BndOk = (Desc.isBranch() || Desc.isCall() || Desc.isReturn()) &&
                 !NoBnd(Inst.getOpcode());
    // NASM: an address size that nothing allows is an error, reported
    // with the memory operand (where an invalid effective address stops
    // the instruction) or here, before the instruction's own checks.
    bool NasmBadAddr = NasmBadA64 || NasmBadA16 || NasmAddrImpossible;
    if (NasmBadAddr && !NasmAddrImpossible)
      getParser().printError(Inst.getLoc(),
                             "impossible combination of address sizes");
    if (getParser().hasNasmBndPrefix() && !BndOk) {
      getParser().takeNasmPrefixBytes(Pre);
      Error(Inst.getLoc(), "bnd prefix is not allowed");
      return;
    }
    if (getParser().hasNasmNoBndPrefix() && !BndOk) {
      getParser().takeNasmPrefixBytes(Pre);
      Error(Inst.getLoc(), "nobnd prefix is not allowed");
      return;
    }
    // NASM refuses REPNE and REPNZ (but not XACQUIRE or BND, which are the
    // same byte) where BND would be accepted: a near JMP, CALL or RET. A
    // JMP that may stay short is checked once its form is known. Jcc is
    // left alone: NASM 3.02 assembles "repne jz" as a jump around a JMP.
    std::string RepPfx = getParser().getNasmRepPrefix().str();
    bool CheckPfx = getParser().checksNasmPrefixUse();
    NasmXRelease = RepPfx == "xrelease";
    NasmLockNotLockable = false;
    std::string SegPfx = getParser().getNasmSegPrefix().str();
    bool Repne = CheckPfx && (RepPfx == "repne" || RepPfx == "repnz");
    bool Jcc = Inst.getOpcode() == X86::JCC_1 ||
               Inst.getOpcode() == X86::JCC_2 || Inst.getOpcode() == X86::JCC_4;
    // O64 outside 64-bit mode leaves no near JMP or CALL to match, which
    // NASM reports first.
    unsigned BrOpc = Inst.getOpcode();
    bool NoO64Branch =
        NasmBadO64 && NasmKeywordSize == 0 &&
        (BrOpc == X86::CALLpcrel16 || BrOpc == X86::CALLpcrel32 ||
         BrOpc == X86::JMP_1 || BrOpc == X86::JMP_2 || BrOpc == X86::JMP_4);
    if (Repne && BndOk && !Jcc && !NoO64Branch) {
      if (Inst.getOpcode() != X86::JMP_1) {
        getParser().takeNasmPrefixBytes(Pre);
        Error(Inst.getLoc(), RepPfx + " prefix is not allowed");
        return;
      }
      if (!NasmShortBranch) {
        // Assembly output cannot say whether the JMP stays short, which
        // decides whether REPNE is an error.
        if (!Out.getAssemblerPtr()) {
          getParser().takeNasmPrefixBytes(Pre);
          Error(Inst.getLoc(),
                "instruction is only supported in object output");
          return;
        }
        Inst.setFlags(Inst.getFlags() |
                      (RepPfx == "repnz" ? X86::IP_NASM_REPNZ_IF_NEAR
                                         : X86::IP_NASM_REPNE_IF_NEAR));
        getParser().holdNasmDiagnostics();
      }
    }
    // DEFAULT BND adds the prefix where BND would be accepted, unless NOBND
    // was written. A JMP that may stay short gets it only if it is relaxed
    // to the near form: NASM drops BND from a short JMP.
    bool AddBnd = getParser().isNasmDefaultBnd() && BndOk &&
                  !getParser().hasNasmBndPrefix() &&
                  !getParser().hasNasmNoBndPrefix();
    if (AddBnd && Inst.getOpcode() == X86::JMP_1) {
      if (!NasmShortBranch)
        Inst.setFlags(Inst.getFlags() | X86::IP_NASM_BND_IF_NEAR);
      AddBnd = false;
    }
    // {vex2} is a demand in NASM: an instruction that needs the three-byte
    // form is an error, not quietly given it.
    if (ForcedOpcodePrefix == OpcodePrefix_VEX2 &&
        (Desc.TSFlags & X86II::EncodingMask) == X86II::VEX && needsVEX3(Inst)) {
      getParser().takeNasmPrefixBytes(Pre);
      Error(Inst.getLoc(), "instruction not encodable with {vex2} prefix");
      return;
    }
    getParser().takeNasmPrefixBytes(Pre);
    // Outside 64-bit mode NASM reaches CR8 to CR15 through LOCK, which
    // stands in for REX.R, so LOCK cannot be written as well.
    bool LockCR = false;
    if (CheckPfx && !is64BitMode() &&
        (Inst.getOpcode() == X86::MOV32rc ||
         Inst.getOpcode() == X86::MOV32cr)) {
      MCOperand &CR = Inst.getOperand(Inst.getOpcode() == X86::MOV32rc);
      if (CR.getReg() >= X86::CR8 && CR.getReg() <= X86::CR15) {
        if (llvm::is_contained(Pre, 0xf0)) {
          Error(Inst.getLoc(), "invalid lock prefix");
          return;
        }
        CR.setReg(X86::CR0 + (CR.getReg() - X86::CR8));
        LockCR = true;
      }
    }
    // NASM: after an address size that nothing allows come the operand
    // size checks, the LOCK and HLE checks and the segment override
    // warning, and A64 outside 64-bit mode or A16 in it is a second error.
    warnNasmDispSize(Inst);
    // The operand size comes from O16, O32 or O64 or a sized mnemonic; only
    // the prefix is checked against the instruction's size.
    unsigned OpSize = NasmOpSize, PfxSize = NasmPrefixOpSize;
    NasmOpSize = NasmPrefixOpSize = 0;
    // NASM has no near CALL or JMP through a WORD in memory in 64-bit
    // mode; LLVM would take it as a far one.
    unsigned Opc = Inst.getOpcode();
    if (is64BitMode() && NasmFarSize < 0 && NasmKeywordSize == 16 &&
        (Opc == X86::FARCALL16m || Opc == X86::FARJMP16m ||
         Opc == X86::FARCALL32m || Opc == X86::FARJMP32m ||
         Opc == X86::CALL16m || Opc == X86::JMP16m)) {
      Error(Inst.getLoc(), "instruction not supported in 64-bit mode");
      return;
    }
    // NASM: O64 outside 64-bit mode on an instruction whose only O64 form
    // is a 64-bit mode one (an unsized PUSH imm, a near branch or LOOP, a
    // CALL or JMP through memory, LGDT and the like).
    if (NasmBadO64 && NasmKeywordSize == 0) {
      switch (Opc) {
      case X86::PUSH16i8:
      case X86::PUSH32i8:
      case X86::PUSH16i:
      case X86::PUSH32i:
      case X86::CALL16m:
      case X86::CALL32m:
      case X86::JMP16m:
      case X86::JMP32m:
      case X86::FARCALL16m:
      case X86::FARCALL32m:
      case X86::FARJMP16m:
      case X86::FARJMP32m:
      case X86::JECXZ:
      case X86::CALLpcrel16:
      case X86::CALLpcrel32:
      case X86::JMP_1:
      case X86::JMP_2:
      case X86::JMP_4:
      case X86::LOOP:
      case X86::LOOPE:
      case X86::LOOPNE:
      case X86::LGDT16m:
      case X86::LGDT32m:
      case X86::SGDT16m:
      case X86::SGDT32m:
      case X86::LIDT16m:
      case X86::LIDT32m:
      case X86::SIDT16m:
      case X86::SIDT32m:
        NasmBadO64 = false;
        Error(Inst.getLoc(), "instruction not supported in " +
                                 Twine(is32BitMode() ? 32 : 16) + "-bit mode");
        return;
      case X86::JCXZ:
        NasmBadO64 = false;
        Error(Inst.getLoc(), "invalid operand sizes for instruction");
        return;
      default:
        break;
      }
    }
    // NASM: O16, O32 or O64 on an instruction of another fixed operand size
    // warns, and the instruction then takes the size written.
    // NASM's emulation of REPNE Jcc takes the operand size without a word.
    if (CheckPfx && PfxSize && !(Repne && Jcc)) {
      unsigned Mode = is64BitMode() ? 64 : is32BitMode() ? 32 : 16;
      // NASM has no 16-bit indirect JMP in 64-bit mode.
      if (Mode == 64 && PfxSize == 16 && NasmWrittenMnemonic == "jmp" &&
          (Opc == X86::JMP16m || Opc == X86::JMP64m || Opc == X86::FARJMP16m ||
           Opc == X86::FARJMP32m || Opc == X86::FARJMP64m)) {
        Error(Inst.getLoc(), "instruction not supported in 64-bit mode");
        return;
      }
      unsigned Fixed = NasmMnemonicSize;
      if (!Fixed)
        Fixed = nasmFixedOpSize(Inst, Mode, PfxSize);
      if (Fixed && Fixed != PfxSize)
        Warning(Inst.getLoc(), "invalid operand size prefix o" +
                                   Twine(PfxSize) + ", must be o" +
                                   Twine(Fixed));
    }
    if (NasmBadO64) {
      NasmBadO64 = false;
      Error(Inst.getLoc(), "invalid operands in " +
                               Twine(is32BitMode() ? 32 : 16) + "-bit mode");
      return;
    }
    if (NasmBadAddr) {
      if (CheckPfx)
        checkNasmLockAndHle(Inst, Operands, Pre, RepPfx);
      StringRef Seg = SegPfx;
      if (CheckPfx && is64BitMode() &&
          (Seg == "es" || Seg == "ss" ||
           ((Seg == "cs" || Seg == "ds") && !Jcc)))
        Warning(Inst.getLoc(),
                Seg + " segment override will be ignored in 64-bit mode");
      if (NasmBadA16)
        Error(Inst.getLoc(),
              "16-bit addressing is not supported in 64-bit mode");
      else if (NasmBadA64)
        Error(Inst.getLoc(),
              "64-bit addressing is only supported in 64-bit mode");
      NasmBadA64 = NasmBadA16 = NasmAddrImpossible = false;
      return;
    }
    if (CheckPfx)
      checkNasmLockAndHle(Inst, Operands, Pre, RepPfx);
    if (LockCR)
      Pre.push_back(0xf0);
    // BND shares NASM's REP prefix slot, so it replaces REP, REPE or
    // XRELEASE. On a relaxable JMP that is known only after layout. A JMP
    // that already has 0xF2 (XACQUIRE, REPNE) keeps it in either form.
    if (Inst.getFlags() & X86::IP_NASM_BND_IF_NEAR) {
      if (llvm::is_contained(Pre, 0xf2)) {
        Inst.setFlags(Inst.getFlags() & ~X86::IP_NASM_BND_IF_NEAR);
      } else if (llvm::is_contained(Pre, 0xf3)) {
        llvm::erase(Pre, 0xf3);
        Inst.setFlags(Inst.getFlags() | X86::IP_HAS_REPEAT);
      }
      // Assembly output cannot say "BND only if near", so the JMP would
      // lose the prefix in one of its forms.
      if (Inst.getFlags() & X86::IP_NASM_BND_IF_NEAR &&
          !Out.getAssemblerPtr()) {
        Error(Inst.getLoc(), "instruction is only supported in object output");
        return;
      }
    }
    if (AddBnd) {
      llvm::erase(Pre, 0xf3);
      if (!llvm::is_contained(Pre, 0xf2))
        Pre.push_back(0xf2);
    }
    // NASM: a branch hint on anything but Jcc is dropped; ES, CS, SS and DS
    // do nothing in 64-bit mode, but CS and DS are hints on Jcc.
    if (CheckPfx) {
      StringRef Seg = SegPfx;
      if (Seg == "{pt}" || Seg == "{pn}") {
        if (!Jcc) {
          Warning(Inst.getLoc(), "invalid branch hint prefix dropped");
          llvm::erase(Pre, Seg == "{pt}" ? 0x3e : 0x2e);
        }
      } else if (is64BitMode() && (Seg == "es" || Seg == "ss" ||
                                   ((Seg == "cs" || Seg == "ds") && !Jcc))) {
        Warning(Inst.getLoc(),
                Seg + " segment override will be ignored in 64-bit mode");
      }
    }
    // NASM: a REP-group prefix in place of the instruction's own mandatory
    // F2 or F3, or on an instruction that must have none, warns and is
    // emitted in place of the mandatory one.
    NasmRepOverride = false;
    if (CheckPfx && !RepPfx.empty()) {
      uint64_t TS = MII.get(Inst.getOpcode()).TSFlags;
      uint64_t Op = TS & X86II::OpPrefixMask;
      bool NoPfx = isNasmNoPrefix(MII, Inst.getOpcode());
      if ((TS & X86II::EncodingMask) == X86II::LEGACY &&
          (Op == X86II::XS || Op == X86II::XD || NoPfx)) {
        int Need = Op == X86II::XS ? 0xf3 : Op == X86II::XD ? 0xf2 : -1;
        int Have = StringSwitch<int>(RepPfx)
                       .Cases({"rep", "repe", "repz", "xrelease"}, 0xf3)
                       .Cases({"repne", "repnz", "xacquire", "bnd"}, 0xf2)
                       .Default(-1);
        if (Need != Have && (Need >= 0 || Have >= 0))
          Warning(Inst.getLoc(), "invalid prefix " + RepPfx +
                                     " for instruction, result may be "
                                     "unexpected");
        NasmRepOverride = Need >= 0;
      }
    }
    // NASM's Jcc forms all take BND, so with REPNE it falls back to its
    // emulation: the inverted condition jumping over a near JMP.
    unsigned Mode = is64BitMode() ? 64 : is32BitMode() ? 32 : 16;
    if (Repne && Jcc &&
        (!OpSize || OpSize == (Mode == 16 ? 16 : 32) ||
         (Mode == 64 && OpSize == 64))) {
      NasmShortBranch = false;
      if (OpSize == 64)
        Pre.push_back(0x48);
      emitNasmRepneJcc(Inst, Out, Pre, Mode);
      return;
    }
    // Assembly output: a moffs operand with a 32-bit address has no printed
    // form outside 32-bit mode, nor a register-less operand with a 32-bit
    // address in 16-bit mode (see emitNasmPrefixedText).
    uint64_t InstTS = MII.get(Inst.getOpcode()).TSFlags;
    bool NoMoffsForm =
        !Out.getAssemblerPtr() &&
        (((InstTS & X86II::FormMask) == X86II::RawFrmMemOffs &&
          (InstTS & X86II::AdSizeMask) == X86II::AdSize32 && !is32BitMode()) ||
         (is16BitMode() && (Inst.getFlags() & X86::IP_NASM_OTHER_AD_SIZE)));
    if ((OpSize || !Pre.empty() || NasmOpcodeByte >= 0 || NasmRepOverride ||
         NoMoffsForm) &&
        emitNasmPrefixed(Inst, Out, Pre, OpSize))
      return;
  }
  if (NasmShortBranch && Out.getAssemblerPtr() &&
      (Inst.getOpcode() == X86::JMP_1 || Inst.getOpcode() == X86::JCC_1)) {
    // An explicit SHORT branch is emitted as fixed bytes with a 1-byte
    // PC-relative fixup, so an out-of-range target is diagnosed instead of
    // being relaxed to the near form.
    NasmShortBranch = false;
    auto &OS = static_cast<MCObjectStreamer &>(Out);
    uint8_t Op = Inst.getOpcode() == X86::JMP_1
                     ? 0xEB
                     : 0x70 + static_cast<uint8_t>(Inst.getOperand(1).getImm());
    // A numeric target ("jmp short 0x10") is an immediate operand.
    const MCOperand &Target = Inst.getOperand(0);
    const MCExpr *Disp =
        Target.isImm() ? MCConstantExpr::create(Target.getImm(), getContext())
                       : Target.getExpr();
    OS.visitUsedExpr(*Disp);
    OS.ensureHeadroom(2);
    OS.appendContents(1, Op);
    OS.getCurrentFragment()->addFixup(
        MCFixup::create(OS.getCurFragSize(), Disp, FK_Data_1, /*PCRel=*/true));
    OS.appendContents(1, 0);
    return;
  }
  if (!emitEmulatedFPInstruction(Inst, Out))
    Out.emitInstruction(Inst, getSTI());

  if (LVIInlineAsmHardening &&
      getSTI().hasFeature(X86::FeatureLVILoadHardening))
    applyLVILoadHardeningMitigation(Inst, Out);
}

// NASM 3's checks of LOCK, XACQUIRE and XRELEASE, with its warning text.
// LOCK goes with a memory destination of the instructions that take it
// (and either operand of XCHG). XACQUIRE and XRELEASE go with a memory
// destination of those that take HLE, most of them only together with
// LOCK. A store of the accumulator to a direct address takes no HLE, so it
// is given the ModRM form, as NASM does.
void X86AsmParser::checkNasmLockAndHle(MCInst &Inst, OperandVector &Operands,
                                       ArrayRef<uint8_t> Pre,
                                       StringRef RepPfx) {
  bool Hle = RepPfx == "xacquire" || RepPfx == "xrelease";
  unsigned Opc = Inst.getOpcode();
  if (Hle && Inst.getNumOperands() == 2) {
    unsigned Mode = is64BitMode() ? 64 : is32BitMode() ? 32 : 16;
    unsigned NewOpc = 0, Reg = 0;
    switch (Opc) {
    case X86::MOV8o32a:
    case X86::MOV8o16a:
      NewOpc = X86::MOV8mr, Reg = X86::AL;
      break;
    case X86::MOV16o32a:
    case X86::MOV16o16a:
      NewOpc = X86::MOV16mr, Reg = X86::AX;
      break;
    case X86::MOV32o32a:
    case X86::MOV32o16a:
      NewOpc = X86::MOV32mr, Reg = X86::EAX;
      break;
    case X86::MOV64o32a:
      NewOpc = X86::MOV64mr, Reg = X86::RAX;
      break;
    }
    // An address size other than the mode's takes the address-size prefix.
    bool Ad16 =
        Opc == X86::MOV8o16a || Opc == X86::MOV16o16a || Opc == X86::MOV32o16a;
    bool OtherAdSize = Mode == 64 || Ad16 != (Mode == 16);
    if (NewOpc) {
      MCOperand Disp = Inst.getOperand(0), Seg = Inst.getOperand(1);
      MCInst New;
      New.setOpcode(NewOpc);
      New.setLoc(Inst.getLoc());
      if (OtherAdSize)
        New.setFlags(Inst.getFlags() | X86::IP_HAS_AD_SIZE |
                     X86::IP_NASM_OTHER_AD_SIZE);
      else
        New.setFlags(Inst.getFlags());
      New.addOperand(MCOperand::createReg(0));
      New.addOperand(MCOperand::createImm(1));
      New.addOperand(MCOperand::createReg(0));
      New.addOperand(Disp);
      New.addOperand(Seg);
      New.addOperand(MCOperand::createReg(Reg));
      Inst = New;
      Opc = NewOpc;
    }
  }
  bool Lock = llvm::is_contained(Pre, 0xf0);
  if (!Lock && !Hle)
    return;
  StringRef Mnemonic;
  if (!Operands.empty() && static_cast<X86Operand &>(*Operands[0]).isToken())
    Mnemonic = static_cast<X86Operand &>(*Operands[0]).getToken();
  std::string M = Mnemonic.lower();
  auto IsMem = [&](unsigned I) {
    return I < Operands.size() && Operands[I]->isMem();
  };
  bool Xchg = M == "xchg";
  if (Lock) {
    bool Lockable = StringSwitch<bool>(M)
                        .Cases({"adc", "add", "and", "btc", "btr", "bts"}, true)
                        .Cases({"cmpxchg", "cmpxchg8b", "cmpxchg16b"}, true)
                        .Cases({"dec", "inc", "neg", "not", "or", "sbb"}, true)
                        .Cases({"sub", "xadd", "xchg", "xor"}, true)
                        .Default(false);
    if (!Lockable || !(IsMem(1) || (Xchg && IsMem(2)))) {
      Warning(Inst.getLoc(), "instruction is not lockable");
      NasmLockNotLockable = true;
    } else if (Xchg)
      Warning(Inst.getLoc(), "superfluous LOCK prefix on XCHG instruction");
  }
  if (!Hle)
    return;
  // What NASM's table allows: none, XRELEASE only (MOV), both without LOCK
  // (XCHG), or both with LOCK. BTC, BTR and BTS are missing from NASM's
  // table, but the Intel SDM lists them with LOCK, so they take both too.
  enum { HleNone, HleRelease, HleNoLock, HleLock } Kind = HleNone;
  switch (Opc) {
  case X86::MOV8mr:
  case X86::MOV16mr:
  case X86::MOV32mr:
  case X86::MOV64mr:
  case X86::MOV8mi:
  case X86::MOV16mi:
  case X86::MOV32mi:
  case X86::MOV64mi32:
  // A store to a 64-bit direct address keeps the moffs form; it takes
  // XRELEASE too.
  case X86::MOV8o64a:
  case X86::MOV16o64a:
  case X86::MOV32o64a:
  case X86::MOV64o64a:
    Kind = HleRelease;
    break;
  default:
    if (Xchg)
      Kind = HleNoLock;
    else if (StringSwitch<bool>(M)
                 .Cases({"adc", "add", "and", "cmp", "cmpxchg", "cmpxchg8b"},
                        true)
                 .Cases({"btc", "btr", "bts"}, true)
                 .Cases({"dec", "inc", "neg", "not", "or", "sbb", "sub"}, true)
                 .Cases({"xadd", "xor"}, true)
                 .Default(false))
      Kind = HleLock;
  }
  bool Release = RepPfx == "xrelease";
  bool Invalid =
      !IsMem(1) || Kind == HleNone || (Kind == HleRelease && !Release);
  if (Invalid)
    Warning(Inst.getLoc(), RepPfx + " invalid with this instruction");
  else if (Kind == HleLock && !Lock)
    Warning(Inst.getLoc(), RepPfx + " with this instruction requires lock");
}

// NASM: instructions whose operand size is 64 bits by default in 64-bit
// mode. O64 adds no REX.W to them.
static bool isNasmDefault64(unsigned Opc) {
  switch (Opc) {
  case X86::JMP_1:
  case X86::JMP_2:
  case X86::JMP_4:
  case X86::JCC_1:
  case X86::JCC_2:
  case X86::JCC_4:
  case X86::JMP64r:
  case X86::JMP64m:
  case X86::JMP64r_REX:
  case X86::JMP64m_REX:
  case X86::CALL64r:
  case X86::CALL64m:
  case X86::CALL64pcrel32:
  case X86::RET64:
  case X86::RETI64:
  case X86::PUSH64r:
  case X86::PUSH64rmr:
  case X86::PUSH64rmm:
  case X86::PUSH64i8:
  case X86::PUSH64i32:
  case X86::POP64r:
  case X86::POP64rmr:
  case X86::POP64rmm:
  case X86::LEAVE64:
  case X86::ENTER:
  case X86::PUSHF64:
  case X86::POPF64:
  case X86::LGDT64m:
  case X86::LIDT64m:
  case X86::SGDT64m:
  case X86::SIDT64m:
  case X86::LOOP:
  case X86::LOOPE:
  case X86::LOOPNE:
  case X86::JRCXZ:
  case X86::MOV64rc:
  case X86::MOV64cr:
  case X86::MOV64rd:
  case X86::MOV64dr:
    return true;
  }
  return false;
}

// NASM's "nw" templates: O64 gives them no REX.W.
static bool isNasmNoRexW(unsigned Opc) {
  switch (Opc) {
  case X86::PUSH16r:
  case X86::POP16r:
  case X86::PUSH16rmr:
  case X86::POP16rmr:
  case X86::PUSH16rmm:
  case X86::POP16rmm:
  case X86::PUSH16i8:
  case X86::PUSH16i:
  case X86::PUSHF16:
  case X86::POPF16:
  case X86::PUSHFS16:
  case X86::PUSHGS16:
  case X86::POPFS16:
  case X86::POPGS16:
  case X86::RET16:
  case X86::RETI16:
  case X86::SMSW64r:
    return true;
  }
  return isNasmDefault64(Opc);
}

static bool isNasmLegacyPrefix(uint8_t B) {
  return B == 0x26 || B == 0x2e || B == 0x36 || B == 0x3e || B == 0x64 ||
         B == 0x65 || B == 0x66 || B == 0x67 || B == 0xf0 || B == 0xf2 ||
         B == 0xf3;
}

// The order NASM 3 writes legacy prefixes in: segment, address size, LOCK,
// operand size, then REP/REPNE (which also serve as mandatory prefixes).
static unsigned nasmPrefixRank(uint8_t B) {
  switch (B) {
  case 0x67:
    return 1;
  case 0xf0:
    return 2;
  case 0x66:
    return 3;
  case 0xf2:
  case 0xf3:
    return 4;
  case 0x48: // REX.W, only for the emulation of REPNE Jcc.
    return 5;
  default:
    return 0;
  }
}

static void sortNasmPrefixes(SmallVectorImpl<uint8_t> &P);

// The emulation NASM gives a Jcc with REPNE: the prefixes, the inverted
// Jcc over the near JMP that follows, then the JMP to the target.
void X86AsmParser::emitNasmRepneJcc(MCInst &Inst, MCStreamer &Out,
                                    SmallVectorImpl<uint8_t> &Pre,
                                    unsigned Mode) {
  unsigned Size = Mode == 16 ? 2 : 4;
  sortNasmPrefixes(Pre);
  for (uint8_t B : Pre)
    Out.emitIntValue(B, 1);
  Out.emitIntValue(0x70 + (Inst.getOperand(1).getImm() ^ 1), 1);
  Out.emitIntValue(Size + 1, 1);
  Out.emitIntValue(0xe9, 1);
  const MCOperand &Target = Inst.getOperand(0);
  const MCExpr *Dest =
      Target.isImm() ? MCConstantExpr::create(Target.getImm(), getContext())
                     : Target.getExpr();
  MCSymbol *End = getContext().createTempSymbol();
  Out.emitValue(
      MCBinaryExpr::createSub(Dest, MCSymbolRefExpr::create(End, getContext()),
                              getContext()),
      Size, Inst.getLoc());
  Out.emitLabel(End);
}

static void sortNasmPrefixes(SmallVectorImpl<uint8_t> &P) {
  llvm::stable_sort(P, [](uint8_t A, uint8_t B) {
    return nasmPrefixRank(A) < nasmPrefixRank(B);
  });
  P.erase(llvm::unique(P), P.end());
}

/// The operand size NASM fixes for \p Opc in \p Mode, as O16, O32 or O64
/// in its template, or 0 when the size follows the O16/O32/O64 prefix.
unsigned X86AsmParser::nasmFixedOpSize(const MCInst &Inst, unsigned Mode,
                                       unsigned OpSize) const {
  unsigned Opc = Inst.getOpcode();
  // Without a sized mnemonic or a size keyword, these take the prefix's size.
  bool Plain =
      NasmKeywordSize == 0 &&
      StringSwitch<bool>(NasmWrittenMnemonic)
          .Cases({"iret", "pushf", "popf", "ret", "retn", "retf"}, true)
          .Cases({"push", "pop", "call", "jmp", "mov"}, true)
          .Cases({"lgdt", "sgdt", "lidt", "sidt"}, true)
          .Default(false);
  switch (Opc) {
  case X86::IRET16:
  case X86::IRET32:
  case X86::IRET64:
  case X86::PUSHF16:
  case X86::PUSHF32:
  case X86::PUSHF64:
  case X86::POPF16:
  case X86::POPF32:
  case X86::POPF64:
  case X86::RET16:
  case X86::RET32:
  case X86::RET64:
  case X86::RETI16:
  case X86::RETI32:
  case X86::RETI64:
  case X86::LRET16:
  case X86::LRET32:
  case X86::LRET64:
  case X86::LRETI16:
  case X86::LRETI32:
  case X86::LRETI64:
  case X86::PUSHCS16:
  case X86::PUSHCS32:
  case X86::PUSHDS16:
  case X86::PUSHDS32:
  case X86::PUSHES16:
  case X86::PUSHES32:
  case X86::PUSHSS16:
  case X86::PUSHSS32:
  case X86::PUSHFS16:
  case X86::PUSHFS32:
  case X86::PUSHFS64:
  case X86::PUSHGS16:
  case X86::PUSHGS32:
  case X86::PUSHGS64:
  case X86::POPDS16:
  case X86::POPDS32:
  case X86::POPES16:
  case X86::POPES32:
  case X86::POPSS16:
  case X86::POPSS32:
  case X86::POPFS16:
  case X86::POPFS32:
  case X86::POPFS64:
  case X86::POPGS16:
  case X86::POPGS32:
  case X86::POPGS64:
  case X86::PUSH16i8:
  case X86::PUSH32i8:
  case X86::PUSH64i8:
  case X86::PUSH16i:
  case X86::PUSH32i:
  case X86::PUSH64i32:
  case X86::CALL16m:
  case X86::CALL32m:
  case X86::CALL64m:
  case X86::JMP16m:
  case X86::JMP32m:
  case X86::JMP64m:
  case X86::LGDT16m:
  case X86::LGDT32m:
  case X86::LGDT64m:
  case X86::SGDT16m:
  case X86::SGDT32m:
  case X86::SGDT64m:
  case X86::LIDT16m:
  case X86::LIDT32m:
  case X86::LIDT64m:
  case X86::SIDT16m:
  case X86::SIDT32m:
  case X86::SIDT64m:
  case X86::FARCALL16m:
  case X86::FARCALL32m:
  case X86::FARCALL64m:
  case X86::FARJMP16m:
  case X86::FARJMP32m:
  case X86::FARJMP64m:
    if (Plain) {
      // In 64-bit mode only O64, and O16 on PUSH imm, leave these alone.
      if (Mode != 64)
        return 0;
      switch (Opc) {
      case X86::PUSH16i8:
      case X86::PUSH32i8:
      case X86::PUSH64i8:
      case X86::PUSH16i:
      case X86::PUSH32i:
      case X86::PUSH64i32:
        return OpSize == 16 ? 0 : 64;
      case X86::CALL16m:
      case X86::CALL32m:
      case X86::CALL64m:
      case X86::JMP16m:
      case X86::JMP32m:
      case X86::JMP64m:
        return 64;
      case X86::LGDT16m:
      case X86::LGDT32m:
      case X86::LGDT64m:
      case X86::SGDT16m:
      case X86::SGDT32m:
      case X86::SGDT64m:
      case X86::LIDT16m:
      case X86::LIDT32m:
      case X86::LIDT64m:
      case X86::SIDT16m:
      case X86::SIDT32m:
      case X86::SIDT64m:
        return OpSize == 16 ? 0 : 64;
      case X86::FARCALL16m:
      case X86::FARCALL32m:
      case X86::FARCALL64m:
      case X86::FARJMP16m:
      case X86::FARJMP32m:
      case X86::FARJMP64m:
        return 64;
      }
      return 0;
    }
    if (NasmKeywordSize == 16 || NasmKeywordSize == 32 || NasmKeywordSize == 64)
      return NasmKeywordSize;
    break;
  case X86::MOV16sr:
  case X86::MOV32sr:
  case X86::MOV64sr: {
    // "mov es, ax": the size of the register written.
    if (NasmMovSregSize)
      return NasmMovSregSize;
    break;
  }
  case X86::LEAVE:
  case X86::LEAVE64:
  case X86::ENTER:
    return Mode;
  case X86::CRC32r64r8:
  case X86::CRC32r64m8:
    return 0;
  }
  if (Mode == 64 && isNasmDefault64(Opc))
    return 64;
  uint64_t TS = MII.get(Opc).TSFlags;
  if ((TS & X86II::EncodingMask) != X86II::LEGACY)
    return 0;
  uint64_t OpSz = TS & X86II::OpSizeMask;
  if (OpSz == X86II::OpSize16)
    return 16;
  if (OpSz == X86II::OpSize32)
    return 32;
  if (TS & X86II::REX_W && !isNasmDefault64(Opc))
    return 64;
  return 0;
}

// The bytes the object output gives a non-relaxable Inst with the prefixes
// Pre: all legacy prefixes in NASM's order (P), then the rest of the
// encoding (Rest), whose fixups are shifted by the returned amount.
int64_t X86AsmParser::mergeNasmPrefixes(const MCInst &Inst,
                                        ArrayRef<uint8_t> Pre,
                                        const SmallVectorImpl<char> &Code,
                                        bool Has66, bool Want66, bool HasW,
                                        bool WantW, bool DropRep,
                                        SmallVectorImpl<uint8_t> &P,
                                        SmallVectorImpl<char> &Rest) {
  unsigned Mode = is64BitMode() ? 64 : is32BitMode() ? 32 : 16;
  bool Legacy = (MII.get(Inst.getOpcode()).TSFlags & X86II::EncodingMask) ==
                X86II::LEGACY;
  size_t I = 0;
  while (I < Code.size() && isNasmLegacyPrefix(uint8_t(Code[I])))
    ++I;

  P.assign(Pre.begin(), Pre.end());
  bool Drop66 = Has66 && !Want66;
  for (size_t J = 0; J != I; ++J) {
    uint8_t B = uint8_t(Code[J]);
    if (B == 0x66 && Drop66) {
      Drop66 = false;
      continue;
    }
    if ((B == 0xf2 || B == 0xf3) && DropRep) {
      DropRep = false;
      continue;
    }
    P.push_back(B);
  }
  if (Want66 && !Has66)
    P.push_back(0x66);
  sortNasmPrefixes(P);

  Rest.assign(Code.begin() + I, Code.end());
  if (Legacy && Mode == 64 && HasW != WantW && !Rest.empty() &&
      uint8_t(Rest[0]) != 0xd5) {
    uint8_t R = uint8_t(Rest[0]);
    if ((R & 0xf0) == 0x40) {
      R = WantW ? (R | 0x08) : (R & ~0x08);
      bool NeedRex = ForcedOpcodePrefix == OpcodePrefix_REX;
      for (const MCOperand &Op : Inst)
        if (Op.isReg() && X86II::isX86_64NonExtLowByteReg(Op.getReg()))
          NeedRex = true;
      if (R == 0x40 && !NeedRex)
        Rest.erase(Rest.begin());
      else
        Rest[0] = char(R);
    } else if (WantW) {
      Rest.insert(Rest.begin(), char(0x48));
    }
  }

  if (NasmOpcodeByte >= 0) {
    size_t O = 0;
    if (O < Rest.size() && Mode == 64 && (uint8_t(Rest[O]) & 0xf0) == 0x40)
      ++O;
    if (O < Rest.size() && uint8_t(Rest[O]) == 0x0f)
      ++O;
    if (O < Rest.size())
      Rest[O] = char(NasmOpcodeByte);
    if (NasmModRMReg >= 0 && O + 1 < Rest.size())
      Rest[O + 1] = char((uint8_t(Rest[O + 1]) & 0xc7) | (NasmModRMReg << 3));
  }
  return int64_t(P.size()) + int64_t(Rest.size()) - int64_t(Code.size());
}

static bool isStringInstruction(unsigned Opc) {
  switch (Opc) {
  case X86::MOVSB:
  case X86::MOVSW:
  case X86::MOVSL:
  case X86::MOVSQ:
  case X86::STOSB:
  case X86::STOSW:
  case X86::STOSL:
  case X86::STOSQ:
  case X86::LODSB:
  case X86::LODSW:
  case X86::LODSL:
  case X86::LODSQ:
  case X86::CMPSB:
  case X86::CMPSW:
  case X86::CMPSL:
  case X86::CMPSQ:
  case X86::SCASB:
  case X86::SCASW:
  case X86::SCASL:
  case X86::SCASQ:
  case X86::INSB:
  case X86::INSW:
  case X86::INSL:
  case X86::OUTSB:
  case X86::OUTSW:
  case X86::OUTSL:
    return true;
  }
  return false;
}

// NASM: emit Inst with the prefixes written before it (Pre) and the operand
// size of O16/O32/O64 (OpSize, or 0). The operand-size prefix and REX.W are
// added or removed so that the instruction gets that size, and all legacy
// prefixes are written in NASM's order. Returns false when the instruction
// still has to be emitted (assembly output or a relaxable branch); the
// prefixes have then been emitted as separate bytes.
// The flags that put the prefixes Pre on Inst, to be emitted in NASM's
// order (IP_NASM_PREFIX_ORDER), and the segment prefixes, which go before
// it. False when a prefix cannot be a flag: a prefix written twice, or one
// the instruction has of its own.
bool X86AsmParser::nasmPrefixFlags(const MCInst &Inst, ArrayRef<uint8_t> Pre,
                                   bool Has66, unsigned &F,
                                   SmallVectorImpl<uint8_t> &Segs) {
  uint64_t TS = MII.get(Inst.getOpcode()).TSFlags;
  F = Inst.getFlags();
  const MCInstrDesc &Desc = MII.get(Inst.getOpcode());
  int Mem = X86II::getMemoryOperandNo(TS);
  if (Mem >= 0)
    Mem += X86II::getOperandBias(Desc);
  bool Own67 = X86_MC::needsAddressSizeOverride(Inst, getSTI(), Mem, TS);
  for (uint8_t B : Pre) {
    unsigned Bit = B == 0xf0   ? X86::IP_HAS_LOCK
                   : B == 0xf3 ? X86::IP_HAS_REPEAT
                   : B == 0xf2 ? X86::IP_HAS_REPEAT_NE
                   : B == 0x67 ? X86::IP_HAS_AD_SIZE
                   : B == 0x66 ? X86::IP_HAS_OP_SIZE
                               : 0;
    if (B == 0x26 || B == 0x2e || B == 0x36 || B == 0x3e || B == 0x64 ||
        B == 0x65) {
      Segs.push_back(B);
      continue;
    }
    bool Taken = (F & Bit) || (B == 0x67 && Own67) || (B == 0x66 && Has66) ||
                 ((B == 0xf3 || B == 0xf2) &&
                  (F & (X86::IP_HAS_REPEAT | X86::IP_HAS_REPEAT_NE)));
    if (!Bit || Taken)
      return false;
    F |= Bit;
  }
  sortNasmPrefixes(Segs);
  F |= X86::IP_NASM_PREFIX_ORDER;
  return true;
}

bool X86AsmParser::emitNasmPrefixed(MCInst &Inst, MCStreamer &Out,
                                    SmallVectorImpl<uint8_t> &Pre,
                                    unsigned OpSize) {
  unsigned Mode = is64BitMode() ? 64 : is32BitMode() ? 32 : 16;
  uint64_t TS = MII.get(Inst.getOpcode()).TSFlags;
  uint64_t OpSz = TS & X86II::OpSizeMask;
  bool Legacy = (TS & X86II::EncodingMask) == X86II::LEGACY;
  bool Has66 = (OpSz == X86II::OpSize16 && Mode != 16) ||
               (OpSz == X86II::OpSize32 && Mode == 16) ||
               (Inst.getFlags() & X86::IP_BRANCH_OTHER_OP_SIZE);
  bool HasW = TS & X86II::REX_W;
  bool Want66 = Has66, WantW = HasW;
  if (OpSize && Legacy) {
    Want66 = OpSize == 16 ? Mode != 16 : OpSize == 32 && Mode == 16;
    // A mandatory 0x66 also gives the 16-bit operand size, and an
    // instruction that must have no prefix drops O16 and O32.
    if ((TS & X86II::OpPrefixMask) == X86II::PD ||
        (isNasmNoPrefix(MII, Inst.getOpcode()) && !OpSz))
      Want66 = Has66;
    WantW = Mode == 64 && OpSize == 64 && !isNasmNoRexW(Inst.getOpcode());
  }

  MCAssembler *Asm = Out.getAssemblerPtr();
  bool Separate = !Asm || !Asm->getEmitterPtr() || !Asm->getBackendPtr();
  bool Relax;
  if (!Separate) {
    Relax = Asm->getBackend().mayNeedRelaxation(Inst.getOpcode(),
                                                Inst.getOperands(), getSTI());
  } else {
    // As X86AsmBackend::mayNeedRelaxation.
    unsigned Opc = Inst.getOpcode();
    unsigned Skip = X86::isCCMPCC(Opc) ? 2 : 0;
    Relax = Opc == X86::JCC_1 || Opc == X86::JMP_1 ||
            (X86::getOpcodeForLongImmediateForm(Opc) != Opc &&
             Inst.getNumOperands() > Skip &&
             Inst.getOperand(Inst.getNumOperands() - 1 - Skip).isExpr());
  }
  // The prefixes of the separate-bytes form: those written, the operand
  // size, without a REP written the same as the mandatory prefix (which is
  // that one).
  auto SeparatePrefixes = [&](SmallVectorImpl<uint8_t> &Bytes) {
    if (Want66 && !Has66)
      Bytes.push_back(0x66);
    if (NasmRepOverride) {
      uint8_t Need = (TS & X86II::OpPrefixMask) == X86II::XS ? 0xf3 : 0xf2;
      if (llvm::is_contained(Bytes, Need)) {
        llvm::erase(Bytes, Need);
        NasmRepOverride = false;
      }
    }
  };

  if (!Asm)
    return emitNasmPrefixedText(Inst, Out, Pre, Relax, Has66, Want66, HasW,
                                WantW, SeparatePrefixes);

  if (Separate || Relax) {
    SeparatePrefixes(Pre);
    // A replaced opcode byte or mandatory prefix has no assembly form: the
    // printed instruction would keep its own.
    if (NasmOpcodeByte >= 0 || NasmRepOverride) {
      NasmOpcodeByte = NasmModRMReg = -1;
      NasmRepOverride = false;
      return Error(Inst.getLoc(), "instruction is only supported in object "
                                  "output");
    }
    // The instruction is relaxed later, with prefixes of its own (0x67 for
    // its address, 0x66 for its size): LOCK, REP and the operand size go on
    // it as flags, emitted in NASM's order with those. A segment comes first
    // in that order anyway. Anything else (a prefix written twice, REX.W) is
    // emitted ahead of it, as before, and so is a SHORT branch's, which is
    // emitted as fixed bytes.
    if (!Separate && !(WantW && !HasW) && !NasmShortBranch) {
      SmallVector<uint8_t, 4> Segs;
      unsigned F;
      bool Ok = nasmPrefixFlags(Inst, Pre, Has66, F, Segs);
      if (Ok) {
        for (uint8_t B : Segs)
          Out.emitIntValue(B, 1);
        Inst.setFlags(F);
        return false;
      }
    }
    sortNasmPrefixes(Pre);
    for (uint8_t B : Pre)
      Out.emitIntValue(B, 1);
    if (WantW && !HasW)
      Out.emitIntValue(0x48, 1);
    return false;
  }

  SmallVector<char, 16> Code;
  SmallVector<MCFixup, 4> Fixups;
  Asm->getEmitter().encodeInstruction(Inst, Code, Fixups, getSTI());
  SmallVector<uint8_t, 8> P;
  SmallVector<char, 16> Rest;
  int64_t Shift = mergeNasmPrefixes(Inst, Pre, Code, Has66, Want66, HasW, WantW,
                                    NasmRepOverride, P, Rest);
  NasmRepOverride = false;
  NasmOpcodeByte = NasmModRMReg = -1;

  auto &OS = static_cast<MCObjectStreamer &>(Out);
  for (const MCFixup &F : Fixups)
    OS.visitUsedExpr(*F.getValue());
  OS.ensureHeadroom(P.size() + Rest.size());
  uint32_t Base = OS.getCurFragSize();
  for (MCFixup F : Fixups) {
    F.setOffset(Base + F.getOffset() + Shift);
    OS.getCurrentFragment()->addFixup(F);
  }
  for (uint8_t B : P)
    OS.appendContents(1, char(B));
  OS.appendContents(ArrayRef<char>(Rest.data(), Rest.size()));
  return true;
}

// Assembly output of a NASM instruction with prefixes. The assembler that
// reads the text writes the instruction's own prefixes (LOCK, REP and REPNE
// among them) in its fixed order, after any ".byte" before it, which is not
// always NASM's order. So each of LOCK, REP and REPNE is printed as part of
// the instruction or as a byte before it, whichever gives the bytes of the
// object output; if neither does, the instruction has no assembly form.
bool X86AsmParser::emitNasmPrefixedText(
    MCInst &Inst, MCStreamer &Out, SmallVectorImpl<uint8_t> &Pre, bool Relax,
    bool Has66, bool Want66, bool HasW, bool WantW,
    function_ref<void(SmallVectorImpl<uint8_t> &)> SeparatePrefixes) {
  SmallVector<uint8_t, 8> Written(Pre.begin(), Pre.end());
  bool RepOverride = NasmRepOverride;
  SeparatePrefixes(Pre);
  MCCodeEmitter *E = getEmitter();

  // The bytes of the object output, and whether they need a fixup.
  SmallVector<char, 32> Want;
  bool HasFixups = true;
  if (E) {
    SmallVector<char, 16> Code;
    SmallVector<MCFixup, 4> Fixups;
    E->encodeInstruction(Inst, Code, Fixups, getSTI());
    HasFixups = !Fixups.empty();
    SmallVector<uint8_t, 4> Segs;
    unsigned F;
    if (Relax && !(WantW && !HasW) && !NasmShortBranch &&
        nasmPrefixFlags(Inst, Pre, Has66, F, Segs)) {
      // As the object output: the prefixes as flags, in NASM's order.
      MCInst I = Inst;
      I.setFlags(F);
      Want.append(Segs.begin(), Segs.end());
      Fixups.clear();
      E->encodeInstruction(I, Want, Fixups, getSTI());
    } else if (Relax) {
      SmallVector<uint8_t, 8> Bytes(Pre.begin(), Pre.end());
      sortNasmPrefixes(Bytes);
      if (WantW && !HasW)
        Bytes.push_back(0x48);
      Want.append(Bytes.begin(), Bytes.end());
      Want.append(Code.begin(), Code.end());
    } else {
      SmallVector<uint8_t, 8> P;
      SmallVector<char, 16> Rest;
      mergeNasmPrefixes(Inst, Written, Code, Has66, Want66, HasW, WantW,
                        RepOverride, P, Rest);
      Want.append(P.begin(), P.end());
      Want.append(Rest.begin(), Rest.end());
    }
  }
  bool Replaced = NasmOpcodeByte >= 0 || NasmRepOverride;
  NasmOpcodeByte = NasmModRMReg = -1;
  NasmRepOverride = false;
  // When no printed form gives the bytes of the object output, an
  // instruction without fixups is written as those bytes; any other has no
  // assembly form.
  auto Fallback = [&]() {
    if (E && !Relax && !HasFixups) {
      // Say which instruction the bytes are: the source line it came from.
      const SourceMgr &SM = getSourceManager();
      const char *P = Inst.getLoc().getPointer();
      if (unsigned Buf = P ? SM.FindBufferContainingLoc(Inst.getLoc()) : 0) {
        StringRef Text = SM.getMemoryBuffer(Buf)->getBuffer();
        size_t Pos = P - Text.data();
        size_t Begin = Text.rfind('\n', Pos);
        Begin = Begin == StringRef::npos ? 0 : Begin + 1;
        StringRef Line =
            Text.slice(Begin, Text.find_first_of("\r\n", Pos)).trim();
        if (!Line.empty())
          Out.AddComment(Line);
      }
      for (char B : Want)
        Out.emitIntValue(uint8_t(B), 1);
      return true;
    }
    return Error(Inst.getLoc(), "instruction is only supported in object "
                                "output");
  };
  // A replaced opcode byte or mandatory prefix has no printed form: the
  // printed instruction would keep its own.
  if (Replaced)
    return Fallback();

  auto FlagOf = [](uint8_t B) -> unsigned {
    return B == 0xf0   ? X86::IP_HAS_LOCK
           : B == 0xf3 ? X86::IP_HAS_REPEAT
           : B == 0xf2 ? X86::IP_HAS_REPEAT_NE
                       : 0;
  };
  SmallVector<uint8_t, 3> Flaggable;
  for (uint8_t B : {0xf0, 0xf3, 0xf2})
    if (llvm::is_contained(Pre, B))
      Flaggable.push_back(B);

  bool XReleaseStore = false;
  switch (Inst.getOpcode()) {
  case X86::MOV8mr:
  case X86::MOV16mr:
  case X86::MOV32mr:
  case X86::MOV64mr:
  case X86::MOV8mi:
  case X86::MOV16mi:
  case X86::MOV32mi:
  case X86::MOV64mi32:
    XReleaseStore = NasmXRelease;
    break;
  default:
    break;
  }

  // Kept is the set of Flaggable prefixes printed as part of Inst; the rest
  // of Pre goes before it as bytes.
  auto Build = [&](unsigned Kept, MCInst &I, SmallVectorImpl<uint8_t> &Bytes) {
    I = Inst;
    unsigned Flags = Inst.getFlags();
    Bytes.clear();
    for (uint8_t B : Pre) {
      unsigned K = llvm::find(Flaggable, B) - Flaggable.begin();
      if (FlagOf(B) && (Kept >> K & 1))
        Flags |= FlagOf(B);
      else
        Bytes.push_back(B);
    }
    // XRELEASE on a MOV store is printed as such, so that GNU as gives the
    // ModRM form back for a direct address.
    // As the printed XRELEASE is parsed back: the prefix goes first.
    if (XReleaseStore && (Flags & X86::IP_HAS_REPEAT))
      Flags = (Flags & ~X86::IP_HAS_REPEAT) | X86::IP_HAS_XRELEASE;
    I.setFlags(Flags);
    sortNasmPrefixes(Bytes);
    if (WantW && !HasW)
      Bytes.push_back(0x48);
  };
  auto Emit = [&](unsigned Kept) {
    SmallVector<uint8_t, 8> Bytes;
    MCInst I;
    Build(Kept, I, Bytes);
    for (uint8_t B : Bytes)
      Out.emitIntValue(B, 1);
    Inst = I;
    return false;
  };

  unsigned All = (1u << Flaggable.size()) - 1;
  if (!E)
    return Emit(All);
  // A store of the accumulator to a direct address outside 64-bit mode is
  // parsed back as the moffs form, unless printed with XRELEASE.
  bool ParsedAsMoffs = false;
  switch (Inst.getOpcode()) {
  case X86::MOV8mr:
  case X86::MOV16mr:
  case X86::MOV32mr: {
    unsigned Reg = Inst.getOperand(X86::AddrNumOperands).getReg();
    ParsedAsMoffs = !is64BitMode() &&
                    !Inst.getOperand(X86::AddrBaseReg).getReg() &&
                    !Inst.getOperand(X86::AddrIndexReg).getReg() &&
                    (Reg == X86::AL || Reg == X86::AX || Reg == X86::EAX);
    break;
  }
  default:
    break;
  }
  // A moffs operand with a 32-bit address in 64-bit mode is parsed back as
  // a ModRM operand, and ADDR32 is not taken in 16-bit mode (on a moffs or
  // a register-less ModRM operand).
  uint64_t InstTS = MII.get(Inst.getOpcode()).TSFlags;
  bool NoMoffsForm =
      ((InstTS & X86II::FormMask) == X86II::RawFrmMemOffs &&
       (InstTS & X86II::AdSizeMask) == X86II::AdSize32 && !is32BitMode()) ||
      (is16BitMode() && (Inst.getFlags() & X86::IP_NASM_OTHER_AD_SIZE));
  auto Gives = [&](unsigned Kept) {
    SmallVector<uint8_t, 8> Bytes;
    MCInst I;
    Build(Kept, I, Bytes);
    if (NoMoffsForm ||
        (ParsedAsMoffs && !(I.getFlags() & X86::IP_HAS_XRELEASE)))
      return false;
    SmallVector<char, 32> Got(Bytes.begin(), Bytes.end());
    SmallVector<MCFixup, 4> Fixups;
    E->encodeInstruction(I, Got, Fixups, getSTI());
    return Got == Want;
  };
  // LOCK is kept where it can be, and REP or REPNE only where GNU as also
  // takes it: on a string instruction, a return, or an XRELEASE store (it
  // rejects REP and REPNE on a jump or call). LOCK goes before as a byte on
  // an instruction GNU as does not lock.
  SmallVector<unsigned, 8> Order;
  for (unsigned K = All + 1; K-- > 0;)
    Order.push_back(K);
  const MCInstrDesc &Desc = MII.get(Inst.getOpcode());
  bool String =
      isStringInstruction(Inst.getOpcode()) || Desc.isReturn() || XReleaseStore;
  auto Rank = [&](unsigned K) {
    unsigned RepKept = 0, LockKept = 0;
    for (unsigned J = 0; J != Flaggable.size(); ++J)
      if (K >> J & 1)
        (Flaggable[J] == 0xf0 ? LockKept : RepKept) = 1;
    return std::make_tuple(RepKept && !String, LockKept == NasmLockNotLockable,
                           -int(popcount(K)));
  };
  llvm::stable_sort(Order,
                    [&](unsigned A, unsigned B) { return Rank(A) < Rank(B); });
  for (unsigned K : Order)
    if (Gives(K))
      return Emit(K);
  return Fallback();
}

bool X86AsmParser::emitEmulatedFPInstruction(MCInst &Inst, MCStreamer &Out) {
  if (!getParser().isParsingMasm() || !is16BitMode() ||
      !getParser().getMasmFPEmulation())
    return false;
  MCContext &Ctx = getContext();
  auto Fixup = [&](MCSymbol *At, unsigned Delta, StringRef Name,
                   unsigned Inline) {
    MCAssembler *Asm = Out.getAssemblerPtr();
    if (!Asm)
      return;
    const MCExpr *Off =
        MCBinaryExpr::createAdd(MCSymbolRefExpr::create(At, Ctx),
                                MCConstantExpr::create(Delta, Ctx), Ctx);
    MCSymbol *Sym = Ctx.getOrCreateSymbol(Name);
    Out.emitSymbolAttribute(Sym, MCSA_Global);
    const MCExpr *Val =
        MCBinaryExpr::createAdd(MCSymbolRefExpr::create(Sym, Ctx),
                                MCConstantExpr::create(Inline, Ctx), Ctx);
    Asm->addRelocDirective({*Off, Val, FK_Data_2});
  };
  // FWAIT becomes NOP, WAIT with an FIWRQQ fixup.
  if (Inst.getOpcode() == X86::WAIT) {
    MCSymbol *At = Ctx.createTempSymbol();
    Out.emitLabel(At);
    Out.emitIntValue(0x90, 1);
    Out.emitInstruction(Inst, getSTI());
    Fixup(At, 0, "FIWRQQ", 0x9B90);
    return true;
  }
  // Every one-byte opcode D8-DF is an x87 escape, so look at the encoding.
  if (!getEmitter())
    return false;
  SmallVector<char, 16> Code;
  SmallVector<MCFixup, 4> Fixups;
  FPEmitter->encodeInstruction(Inst, Code, Fixups, getSTI());
  unsigned I = 0;
  uint8_t Seg = 0;
  while (I < Code.size() &&
         (uint8_t(Code[I]) < 0xD8 || uint8_t(Code[I]) > 0xDF)) {
    uint8_t B = Code[I];
    if (Seg || (B != 0x26 && B != 0x2E && B != 0x36 && B != 0x3E))
      return false; // not an emulated instruction
    Seg = B;
    ++I;
  }
  if (I >= Code.size())
    return false;
  uint8_t Esc = Code[I];
  MCSymbol *At = Ctx.createTempSymbol();
  Out.emitLabel(At);
  Out.emitIntValue(0x9B, 1);
  Out.emitInstruction(Inst, getSTI());
  if (!Seg) {
    Fixup(At, 0, "FIDRQQ", (Esc << 8) | 0x9B);
    return true;
  }
  StringRef FI, FJ;
  switch (Seg) {
  case 0x26:
    FI = "FIERQQ";
    break;
  case 0x2E:
    FI = "FICRQQ";
    FJ = "FJCRQQ";
    break;
  case 0x36:
    FI = "FISRQQ";
    FJ = "FJSRQQ";
    break;
  default:
    FI = "FIARQQ";
    FJ = "FJARQQ";
    break;
  }
  Fixup(At, 0, FI, (Seg << 8) | 0x9B);
  if (!FJ.empty())
    Fixup(At, 1, FJ, (Esc << 8) | Seg);
  return true;
}

static unsigned getPrefixes(OperandVector &Operands) {
  unsigned Result = 0;
  X86Operand &Prefix = static_cast<X86Operand &>(*Operands.back());
  if (Prefix.isPrefix()) {
    Result = Prefix.getPrefix();
    Operands.pop_back();
  }
  return Result;
}

bool X86AsmParser::matchAndEmitInstruction(SMLoc IDLoc, unsigned &Opcode,
                                           OperandVector &Operands,
                                           MCStreamer &Out, uint64_t &ErrorInfo,
                                           bool MatchingInlineAsm) {
  assert(!Operands.empty() && "Unexpect empty operand list!");
  assert((*Operands[0]).isToken() && "Leading operand should always be a mnemonic!");

  // First, handle aliases that expand to multiple instructions.
  MatchFPUWaitAlias(IDLoc, static_cast<X86Operand &>(*Operands[0]), Operands,
                    Out, MatchingInlineAsm);
  unsigned Prefixes = getPrefixes(Operands);

  MCInst Inst;

  // If REX/REX2/VEX/EVEX encoding is forced, we need to pass the USE_* flag to
  // the encoder and printer.
  if (ForcedOpcodePrefix == OpcodePrefix_REX)
    Prefixes |= X86::IP_USE_REX;
  else if (ForcedOpcodePrefix == OpcodePrefix_REX2)
    Prefixes |= X86::IP_USE_REX2;
  else if (ForcedOpcodePrefix == OpcodePrefix_VEX)
    Prefixes |= X86::IP_USE_VEX;
  else if (ForcedOpcodePrefix == OpcodePrefix_VEX2)
    Prefixes |= X86::IP_USE_VEX2;
  else if (ForcedOpcodePrefix == OpcodePrefix_VEX3)
    Prefixes |= X86::IP_USE_VEX3;
  else if (ForcedOpcodePrefix == OpcodePrefix_EVEX)
    Prefixes |= X86::IP_USE_EVEX;

  // Set encoded flags for {disp8} and {disp32}.
  if (ForcedDispEncoding == DispEncoding_Disp8)
    Prefixes |= X86::IP_USE_DISP8;
  else if (ForcedDispEncoding == DispEncoding_Disp32)
    Prefixes |= X86::IP_USE_DISP32;

  if (Prefixes)
    Inst.setFlags(Prefixes);

  if (getParser().isParsingNasm()) {
    // "fcmovb st4" is "fcmovb st0, st4".
    X86Operand &Op1 = static_cast<X86Operand &>(*Operands.back());
    if (Operands.size() == 2 &&
        static_cast<X86Operand &>(*Operands[0])
            .getToken()
            .starts_with_insensitive("fcmov") &&
        Op1.isReg() &&
        getX86MCRegisterClass(X86::RSTRegClassID).contains(Op1.getReg()))
      Operands.insert(Operands.begin() + 1,
                      X86Operand::CreateReg(X86::ST0, Op1.getStartLoc(),
                                            Op1.getStartLoc()));
    fitNasmUnsignedByte(Operands, MatchingInlineAsm);
  }

  return isParsingIntelSyntax()
             ? matchAndEmitIntelInstruction(IDLoc, Opcode, Inst, Operands, Out,
                                            ErrorInfo, MatchingInlineAsm)
             : matchAndEmitATTInstruction(IDLoc, Opcode, Inst, Operands, Out,
                                          ErrorInfo, MatchingInlineAsm);
}

// NASM keeps the low byte of an unsigned byte immediate (a port, an
// interrupt number, a shift or bit count) outside 0..255, with a warning,
// where LLVM's operand classes reject the value. When the instruction does
// not match as written, match it again with the last immediate cut to a
// byte.
void X86AsmParser::fitNasmUnsignedByte(OperandVector &Operands,
                                       bool MatchingInlineAsm) {
  for (unsigned I = Operands.size(); I-- > 1;) {
    X86Operand &Op = static_cast<X86Operand &>(*Operands[I]);
    if (!Op.isImm())
      continue;
    const auto *CE = dyn_cast<MCConstantExpr>(Op.getImm());
    if (!CE || isUInt<8>(CE->getValue()))
      return;
    MCInst Tmp;
    uint64_t ErrorInfo;
    FeatureBitset Missing;
    if (MatchInstruction(Operands, Tmp, ErrorInfo, Missing, MatchingInlineAsm,
                         isParsingIntelSyntax()) == Match_Success) {
      // A negative count or port matches, but NASM still warns.
      StringRef Name = static_cast<X86Operand &>(*Operands[0]).getToken();
      if (!NasmByteImm && CE->getValue() < 0 &&
          is_contained({"int", "in", "out", "shl", "shr", "sal", "sar", "rol",
                        "ror", "rcl", "rcr", "bt", "bts", "btr", "btc", "shld",
                        "shrd"},
                       Name.lower()))
        Warning(Op.getStartLoc(), "unsigned byte exceeds bounds");
      return;
    }
    const MCExpr *Old = Op.Imm.Val;
    Op.Imm.Val = MCConstantExpr::create(CE->getValue() & 0xff, getContext());
    Tmp.clear();
    if (MatchInstruction(Operands, Tmp, ErrorInfo, Missing, MatchingInlineAsm,
                         isParsingIntelSyntax()) == Match_Success) {
      if (!NasmByteImm)
        Warning(Op.getStartLoc(), "unsigned byte exceeds bounds");
    } else
      Op.Imm.Val = Old;
    return;
  }
}

void X86AsmParser::MatchFPUWaitAlias(SMLoc IDLoc, X86Operand &Op,
                                     OperandVector &Operands, MCStreamer &Out,
                                     bool MatchingInlineAsm) {
  // FIXME: This should be replaced with a real .td file alias mechanism.
  // Also, MatchInstructionImpl should actually *do* the EmitInstruction
  // call.
  const char *Repl = StringSwitch<const char *>(Op.getToken())
                         .Case("finit", "fninit")
                         .Case("fsave", "fnsave")
                         .Case("fstcw", "fnstcw")
                         .Case("fstcww", "fnstcw")
                         .Case("fstenv", "fnstenv")
                         .Case("fstsw", "fnstsw")
                         .Case("fstsww", "fnstsw")
                         .Case("fclex", "fnclex")
                         .Default(nullptr);
  if (Repl) {
    MCInst Inst;
    Inst.setOpcode(X86::WAIT);
    Inst.setLoc(IDLoc);
    if (!MatchingInlineAsm)
      emitInstruction(Inst, Operands, Out);
    Operands[0] = X86Operand::CreateToken(Repl, IDLoc);
  }
}

bool X86AsmParser::ErrorMissingFeature(SMLoc IDLoc,
                                       const FeatureBitset &MissingFeatures,
                                       bool MatchingInlineAsm) {
  assert(MissingFeatures.any() && "Unknown missing feature!");
  SmallString<126> Msg;
  raw_svector_ostream OS(Msg);
  OS << "instruction requires:";
  for (unsigned Feature : MissingFeatures)
    OS << ' ' << getSubtargetFeatureName(Feature);
  return Error(IDLoc, OS.str(), SMRange(), MatchingInlineAsm);
}

unsigned X86AsmParser::checkTargetMatchPredicate(MCInst &Inst) {
  unsigned Opc = Inst.getOpcode();
  const MCInstrDesc &MCID = MII.get(Opc);
  uint64_t TSFlags = MCID.TSFlags;

  if (UseApxExtendedReg && !X86II::canUseApxExtendedReg(MCID))
    return Match_Unsupported;
  if (ForcedNoFlag == !(TSFlags & X86II::EVEX_NF) && !X86::isCFCMOVCC(Opc) &&
      // NASM ignores {nf} on an instruction that leaves the flags alone.
      !(ForcedNoFlag && getParser().isParsingNasm() &&
        !MCID.hasImplicitDefOfPhysReg(X86::EFLAGS)))
    return Match_Unsupported;

  switch (ForcedOpcodePrefix) {
  case OpcodePrefix_Default:
    break;
  case OpcodePrefix_REX:
  case OpcodePrefix_REX2:
    if (TSFlags & X86II::EncodingMask)
      return Match_Unsupported;
    break;
  case OpcodePrefix_VEX:
  case OpcodePrefix_VEX2:
  case OpcodePrefix_VEX3:
    if ((TSFlags & X86II::EncodingMask) != X86II::VEX)
      return Match_Unsupported;
    break;
  case OpcodePrefix_EVEX:
    if (is64BitMode() && (TSFlags & X86II::EncodingMask) != X86II::EVEX &&
        !X86::isCMP(Opc) && !X86::isTEST(Opc))
      return Match_Unsupported;
    if (!is64BitMode() && (TSFlags & X86II::EncodingMask) != X86II::EVEX)
      return Match_Unsupported;
    break;
  }

  if ((TSFlags & X86II::ExplicitOpPrefixMask) == X86II::ExplicitVEXPrefix &&
      (ForcedOpcodePrefix != OpcodePrefix_VEX &&
       ForcedOpcodePrefix != OpcodePrefix_VEX2 &&
       ForcedOpcodePrefix != OpcodePrefix_VEX3))
    return Match_Unsupported;

  return Match_Success;
}

bool X86AsmParser::matchAndEmitATTInstruction(
    SMLoc IDLoc, unsigned &Opcode, MCInst &Inst, OperandVector &Operands,
    MCStreamer &Out, uint64_t &ErrorInfo, bool MatchingInlineAsm) {
  X86Operand &Op = static_cast<X86Operand &>(*Operands[0]);
  SMRange EmptyRange;
  // In 16-bit mode, if data32 is specified, temporarily switch to 32-bit mode
  // when matching the instruction.
  if (ForcedDataPrefix == X86::Is32Bit)
    SwitchMode(X86::Is32Bit);
  // First, try a direct match.
  FeatureBitset MissingFeatures;
  unsigned OriginalError = MatchInstruction(Operands, Inst, ErrorInfo,
                                            MissingFeatures, MatchingInlineAsm,
                                            isParsingIntelSyntax());
  bool Data32 = ForcedDataPrefix == X86::Is32Bit;
  if (Data32) {
    SwitchMode(X86::Is16Bit);
    ForcedDataPrefix = 0;
  }
  switch (OriginalError) {
  default: llvm_unreachable("Unexpected match result!");
  case Match_Success:
    if (!MatchingInlineAsm && validateInstruction(Inst, Operands))
      return true;
    // Some instructions need post-processing to, for example, tweak which
    // encoding is selected. Loop on it while changes happen so the
    // individual transformations can chain off each other.
    if (!MatchingInlineAsm)
      while (processInstruction(Inst, Operands))
        ;
    // DATA32 before a JMP or Jcc in 16-bit mode: the 32-bit operand size,
    // which the matched instruction does not carry.
    if (Data32)
      setBranchOtherOpSize(Inst);

    Inst.setLoc(IDLoc);
    if (!MatchingInlineAsm)
      emitInstruction(Inst, Operands, Out);
    Opcode = Inst.getOpcode();
    return false;
  case Match_InvalidImmUnsignedi4: {
    SMLoc ErrorLoc = ((X86Operand &)*Operands[ErrorInfo]).getStartLoc();
    if (ErrorLoc == SMLoc())
      ErrorLoc = IDLoc;
    return Error(ErrorLoc, "immediate must be an integer in range [0, 15]",
                 EmptyRange, MatchingInlineAsm);
  }
  case Match_InvalidImmUnsignedi6: {
    SMLoc ErrorLoc = ((X86Operand &)*Operands[ErrorInfo]).getStartLoc();
    if (ErrorLoc == SMLoc())
      ErrorLoc = IDLoc;
    return Error(ErrorLoc, "immediate must be an integer in range [0, 63]",
                 EmptyRange, MatchingInlineAsm);
  }
  case Match_MissingFeature:
    return ErrorMissingFeature(IDLoc, MissingFeatures, MatchingInlineAsm);
  case Match_InvalidOperand:
  case Match_MnemonicFail:
  case Match_Unsupported:
    break;
  }
  if (Op.getToken().empty()) {
    Error(IDLoc, "instruction must have size higher than 0", EmptyRange,
          MatchingInlineAsm);
    return true;
  }

  // FIXME: Ideally, we would only attempt suffix matches for things which are
  // valid prefixes, and we could just infer the right unambiguous
  // type. However, that requires substantially more matcher support than the
  // following hack.

  // Change the operand to point to a temporary token.
  StringRef Base = Op.getToken();
  SmallString<16> Tmp;
  Tmp += Base;
  Tmp += ' ';
  Op.setTokenValue(Tmp);

  // If this instruction starts with an 'f', then it is a floating point stack
  // instruction.  These come in up to three forms for 32-bit, 64-bit, and
  // 80-bit floating point, which use the suffixes s,l,t respectively.
  //
  // Otherwise, we assume that this may be an integer instruction, which comes
  // in 8/16/32/64-bit forms using the b,w,l,q suffixes respectively.
  const char *Suffixes = Base[0] != 'f' ? "bwlq" : "slt\0";
  // MemSize corresponding to Suffixes.  { 8, 16, 32, 64 }    { 32, 64, 80, 0 }
  const char *MemSize = Base[0] != 'f' ? "\x08\x10\x20\x40" : "\x20\x40\x50\0";

  // Check for the various suffix matches.
  uint64_t ErrorInfoIgnore;
  FeatureBitset ErrorInfoMissingFeatures; // Init suppresses compiler warnings.
  unsigned Match[4];

  // Some instruction like VPMULDQ is NOT the variant of VPMULD but a new one.
  // So we should make sure the suffix matcher only works for memory variant
  // that has the same size with the suffix.
  // FIXME: This flag is a workaround for legacy instructions that didn't
  // declare non suffix variant assembly.
  bool HasVectorReg = false;
  X86Operand *MemOp = nullptr;
  for (const auto &Op : Operands) {
    X86Operand *X86Op = static_cast<X86Operand *>(Op.get());
    if (X86Op->isVectorReg())
      HasVectorReg = true;
    else if (X86Op->isMem()) {
      MemOp = X86Op;
      assert(MemOp->Mem.Size == 0 && "Memory size always 0 under ATT syntax");
      // Have we found an unqualified memory operand,
      // break. IA allows only one memory operand.
      break;
    }
  }

  for (unsigned I = 0, E = std::size(Match); I != E; ++I) {
    Tmp.back() = Suffixes[I];
    if (MemOp && HasVectorReg)
      MemOp->Mem.Size = MemSize[I];
    Match[I] = Match_MnemonicFail;
    if (MemOp || !HasVectorReg) {
      Match[I] =
          MatchInstruction(Operands, Inst, ErrorInfoIgnore, MissingFeatures,
                           MatchingInlineAsm, isParsingIntelSyntax());
      // If this returned as a missing feature failure, remember that.
      if (Match[I] == Match_MissingFeature)
        ErrorInfoMissingFeatures = MissingFeatures;
    }
  }

  // Restore the old token.
  Op.setTokenValue(Base);

  // If exactly one matched, then we treat that as a successful match (and the
  // instruction will already have been filled in correctly, since the failing
  // matches won't have modified it).
  unsigned NumSuccessfulMatches = llvm::count(Match, Match_Success);
  if (NumSuccessfulMatches == 1) {
    if (!MatchingInlineAsm && validateInstruction(Inst, Operands))
      return true;
    // Some instructions need post-processing to, for example, tweak which
    // encoding is selected. Loop on it while changes happen so the
    // individual transformations can chain off each other.
    if (!MatchingInlineAsm)
      while (processInstruction(Inst, Operands))
        ;

    Inst.setLoc(IDLoc);
    if (!MatchingInlineAsm)
      emitInstruction(Inst, Operands, Out);
    Opcode = Inst.getOpcode();
    return false;
  }

  // Otherwise, the match failed, try to produce a decent error message.

  // If we had multiple suffix matches, then identify this as an ambiguous
  // match.
  if (NumSuccessfulMatches > 1) {
    char MatchChars[4];
    unsigned NumMatches = 0;
    for (unsigned I = 0, E = std::size(Match); I != E; ++I)
      if (Match[I] == Match_Success)
        MatchChars[NumMatches++] = Suffixes[I];

    SmallString<126> Msg;
    raw_svector_ostream OS(Msg);
    OS << "ambiguous instructions require an explicit suffix (could be ";
    for (unsigned i = 0; i != NumMatches; ++i) {
      if (i != 0)
        OS << ", ";
      if (i + 1 == NumMatches)
        OS << "or ";
      OS << "'" << Base << MatchChars[i] << "'";
    }
    OS << ")";
    Error(IDLoc, OS.str(), EmptyRange, MatchingInlineAsm);
    return true;
  }

  // Okay, we know that none of the variants matched successfully.

  // If all of the instructions reported an invalid mnemonic, then the original
  // mnemonic was invalid.
  if (llvm::count(Match, Match_MnemonicFail) == 4) {
    if (OriginalError == Match_MnemonicFail)
      return Error(IDLoc, "invalid instruction mnemonic '" + Base + "'",
                   Op.getLocRange(), MatchingInlineAsm);

    if (OriginalError == Match_Unsupported)
      return Error(IDLoc, "unsupported instruction", EmptyRange,
                   MatchingInlineAsm);

    assert(OriginalError == Match_InvalidOperand && "Unexpected error");
    // Recover location info for the operand if we know which was the problem.
    if (ErrorInfo != ~0ULL) {
      if (ErrorInfo >= Operands.size())
        return Error(IDLoc, "too few operands for instruction", EmptyRange,
                     MatchingInlineAsm);

      X86Operand &Operand = (X86Operand &)*Operands[ErrorInfo];
      if (Operand.getStartLoc().isValid()) {
        SMRange OperandRange = Operand.getLocRange();
        return Error(Operand.getStartLoc(), "invalid operand for instruction",
                     OperandRange, MatchingInlineAsm);
      }
    }

    return Error(IDLoc, "invalid operand for instruction", EmptyRange,
                 MatchingInlineAsm);
  }

  // If one instruction matched as unsupported, report this as unsupported.
  if (llvm::count(Match, Match_Unsupported) == 1) {
    return Error(IDLoc, "unsupported instruction", EmptyRange,
                 MatchingInlineAsm);
  }

  // If one instruction matched with a missing feature, report this as a
  // missing feature.
  if (llvm::count(Match, Match_MissingFeature) == 1) {
    ErrorInfo = Match_MissingFeature;
    return ErrorMissingFeature(IDLoc, ErrorInfoMissingFeatures,
                               MatchingInlineAsm);
  }

  // If one instruction matched with an invalid operand, report this as an
  // operand failure.
  if (llvm::count(Match, Match_InvalidOperand) == 1) {
    return Error(IDLoc, "invalid operand for instruction", EmptyRange,
                 MatchingInlineAsm);
  }

  // If all of these were an outright failure, report it in a useless way.
  Error(IDLoc, "unknown use of instruction mnemonic without a size suffix",
        EmptyRange, MatchingInlineAsm);
  return true;
}

bool X86AsmParser::matchAndEmitIntelInstruction(
    SMLoc IDLoc, unsigned &Opcode, MCInst &Inst, OperandVector &Operands,
    MCStreamer &Out, uint64_t &ErrorInfo, bool MatchingInlineAsm) {
  X86Operand &Op = static_cast<X86Operand &>(*Operands[0]);
  SMRange EmptyRange;
  // DATA32 in 16-bit mode, as in matchAndEmitATTInstruction: it goes with
  // this instruction only.
  bool Data32 = ForcedDataPrefix == X86::Is32Bit;
  ForcedDataPrefix = 0;
  // Find one unsized memory operand, if present.
  X86Operand *UnsizedMemOp = nullptr;
  for (const auto &Op : Operands) {
    X86Operand *X86Op = static_cast<X86Operand *>(Op.get());
    if (X86Op->isMemUnsized()) {
      UnsizedMemOp = X86Op;
      // Have we found an unqualified memory operand,
      // break. IA allows only one memory operand.
      break;
    }
  }

  // Allow some instructions to have implicitly pointer-sized operands.  This is
  // compatible with gas.
  StringRef Mnemonic = (static_cast<X86Operand &>(*Operands[0])).getToken();
  if (UnsizedMemOp) {
    static const char *const PtrSizedInstrs[] = {"call", "jmp", "push", "pop"};
    for (const char *Instr : PtrSizedInstrs) {
      if (Mnemonic == Instr) {
        UnsizedMemOp->Mem.Size = getPointerWidth();
        break;
      }
    }
  }

  SmallVector<unsigned, 8> Match;
  FeatureBitset ErrorInfoMissingFeatures;
  FeatureBitset MissingFeatures;
  StringRef Base = (static_cast<X86Operand &>(*Operands[0])).getToken();

  // NASM far jumps and calls only have AT&T-variant patterns (ljmp/lcall
  // with a size suffix); match them there.
  if (NasmFarSize >= 0) {
    unsigned W = NasmFarSize ? NasmFarSize
                 : NasmOpSize ? NasmOpSize
                 : is64BitMode() ? 64
                 : is16BitMode() ? 16
                                 : 32;
    if (W == 64 && !is64BitMode())
      return Error(IDLoc, "instruction not supported in " +
                              Twine(is32BitMode() ? 32 : 16) + "-bit mode");
    NasmOpSize = 0;
    std::string Far = (Mnemonic.equals_insensitive("call") ? "lcall" : "ljmp");
    Far += W == 16 ? 'w' : W == 32 ? 'l' : 'q';
    Op.setTokenValue(Far);
    // The AT&T patterns of the memory forms spell the operand "*mem".
    bool MemForm = Operands.size() == 2 &&
                   static_cast<X86Operand &>(*Operands[1]).isMem();
    if (MemForm)
      Operands.insert(Operands.begin() + 1,
                      X86Operand::CreateToken("*", IDLoc));
    unsigned R = MatchInstruction(Operands, Inst, ErrorInfo, MissingFeatures,
                                  MatchingInlineAsm, /*isParsingIntelSyntax=*/
                                  false);
    if (MemForm)
      Operands.erase(Operands.begin() + 1);
    Op.setTokenValue(Base);
    if (R != Match_Success)
      return Error(IDLoc, "invalid combination of opcode and operands");
    Inst.setLoc(IDLoc);
    if (!MatchingInlineAsm)
      emitInstruction(Inst, Operands, Out);
    Opcode = Inst.getOpcode();
    return false;
  }

  // If unsized push has immediate operand we should default the default pointer
  // size for the size.
  if (Mnemonic == "push" && Operands.size() == 2) {
    auto *X86Op = static_cast<X86Operand *>(Operands[1].get());
    if (X86Op->isImm()) {
      // A symbolic immediate, such as an address, is pointer sized too.
      const auto *CE = dyn_cast<MCConstantExpr>(X86Op->getImm());
      unsigned Size = getPointerWidth();
      if (!CE ||
          (isIntN(Size, CE->getValue()) || isUIntN(Size, CE->getValue()))) {
        SmallString<16> Tmp;
        Tmp += Base;
        Tmp += (is64BitMode())
                   ? "q"
                   : (is32BitMode()) ? "l" : (is16BitMode()) ? "w" : " ";
        Op.setTokenValue(Tmp);
        // Do match in ATT mode to allow explicit suffix usage.
        Match.push_back(MatchInstruction(Operands, Inst, ErrorInfo,
                                         MissingFeatures, MatchingInlineAsm,
                                         false /*isParsingIntelSyntax()*/));
        Op.setTokenValue(Base);
      }
    }
  }

  // In 16-bit code, RET, RETF and a CALL to a label use the 16-bit forms.
  if (is16BitMode() && Match.empty() && !Data32) {
    StringRef W;
    if (Mnemonic == "ret" || Mnemonic == "retn")
      W = "retw";
    else if (Mnemonic == "retf" || Mnemonic == "lret")
      W = "lretw";
    else if (Mnemonic == "call" && Operands.size() == 2 &&
             (static_cast<X86Operand &>(*Operands[1]).isImm() ||
              static_cast<X86Operand &>(*Operands[1]).isAbsMem()))
      W = "callw";
    if (!W.empty()) {
      MCInst Tmp;
      Op.setTokenValue(W);
      unsigned M =
          MatchInstruction(Operands, Tmp, ErrorInfo, MissingFeatures,
                           MatchingInlineAsm, false /*isParsingIntelSyntax()*/);
      Op.setTokenValue(Base);
      if (M == Match_Success) {
        Inst = Tmp;
        Match.push_back(M);
      }
    }
  }

  // If an unsized memory operand is present, try to match with each memory
  // operand size.  In Intel assembly, the size is not part of the instruction
  // mnemonic.
  if (UnsizedMemOp && UnsizedMemOp->isMemUnsized()) {
    static const unsigned MopSizes[] = {8, 16, 32, 64, 80, 128, 256, 512};
    for (unsigned Size : MopSizes) {
      UnsizedMemOp->Mem.Size = Size;
      uint64_t ErrorInfoIgnore;
      unsigned LastOpcode = Inst.getOpcode();
      unsigned M = MatchInstruction(Operands, Inst, ErrorInfoIgnore,
                                    MissingFeatures, MatchingInlineAsm,
                                    isParsingIntelSyntax());
      if (Match.empty() || LastOpcode != Inst.getOpcode())
        Match.push_back(M);

      // If this returned as a missing feature failure, remember that.
      if (Match.back() == Match_MissingFeature)
        ErrorInfoMissingFeatures = MissingFeatures;
    }

    // Restore the size of the unsized memory operand if we modified it.
    UnsizedMemOp->Mem.Size = 0;
  }

  // If we haven't matched anything yet, this is not a basic integer or FPU
  // operation.  There shouldn't be any ambiguity in our mnemonic table, so try
  // matching with the unsized operand.
  if (Match.empty()) {
    Match.push_back(MatchInstruction(
        Operands, Inst, ErrorInfo, MissingFeatures, MatchingInlineAsm,
        isParsingIntelSyntax()));
    // If this returned as a missing feature failure, remember that.
    if (Match.back() == Match_MissingFeature)
      ErrorInfoMissingFeatures = MissingFeatures;
  }

  // Restore the size of the unsized memory operand if we modified it.
  if (UnsizedMemOp)
    UnsizedMemOp->Mem.Size = 0;

  // If it's a bad mnemonic, all results will be the same.
  if (Match.back() == Match_MnemonicFail) {
    return Error(IDLoc, "invalid instruction mnemonic '" + Mnemonic + "'",
                 Op.getLocRange(), MatchingInlineAsm);
  }

  unsigned NumSuccessfulMatches = llvm::count(Match, Match_Success);

  // If matching was ambiguous and we had size information from the frontend,
  // try again with that. This handles cases like "movxz eax, m8/m16".
  if (UnsizedMemOp && NumSuccessfulMatches > 1 &&
      UnsizedMemOp->getMemFrontendSize()) {
    UnsizedMemOp->Mem.Size = UnsizedMemOp->getMemFrontendSize();
    unsigned M = MatchInstruction(
        Operands, Inst, ErrorInfo, MissingFeatures, MatchingInlineAsm,
        isParsingIntelSyntax());
    if (M == Match_Success)
      NumSuccessfulMatches = 1;

    // Add a rewrite that encodes the size information we used from the
    // frontend.
    InstInfo->AsmRewrites->emplace_back(
        AOK_SizeDirective, UnsizedMemOp->getStartLoc(),
        /*Len=*/0, UnsizedMemOp->getMemFrontendSize());
  }

  // If exactly one matched, then we treat that as a successful match (and the
  // instruction will already have been filled in correctly, since the failing
  // matches won't have modified it).
  if (NumSuccessfulMatches == 1) {
    if (!MatchingInlineAsm && validateInstruction(Inst, Operands))
      return true;
    // Some instructions need post-processing to, for example, tweak which
    // encoding is selected. Loop on it while changes happen so the individual
    // transformations can chain off each other.
    if (!MatchingInlineAsm)
      while (processInstruction(Inst, Operands))
        ;
    // DATA32 before a JMP or Jcc in 16-bit mode: the 32-bit operand size,
    // which the matched instruction does not carry.
    if (Data32)
      setBranchOtherOpSize(Inst);
    Inst.setLoc(IDLoc);
    if (!MatchingInlineAsm)
      emitInstruction(Inst, Operands, Out);
    Opcode = Inst.getOpcode();
    return false;
  } else if (NumSuccessfulMatches > 1) {
    assert(UnsizedMemOp &&
           "multiple matches only possible with unsized memory operands");
    return Error(UnsizedMemOp->getStartLoc(),
                 "ambiguous operand size for instruction '" + Mnemonic + "\'",
                 UnsizedMemOp->getLocRange());
  }

  // If one instruction matched as unsupported, report this as unsupported.
  if (llvm::count(Match, Match_Unsupported) == 1) {
    return Error(IDLoc, "unsupported instruction", EmptyRange,
                 MatchingInlineAsm);
  }

  // If one instruction matched with a missing feature, report this as a
  // missing feature.
  if (llvm::count(Match, Match_MissingFeature) == 1) {
    ErrorInfo = Match_MissingFeature;
    return ErrorMissingFeature(IDLoc, ErrorInfoMissingFeatures,
                               MatchingInlineAsm);
  }

  // If one instruction matched with an invalid operand, report this as an
  // operand failure.
  if (llvm::count(Match, Match_InvalidOperand) == 1) {
    return Error(IDLoc, "invalid operand for instruction", EmptyRange,
                 MatchingInlineAsm);
  }

  if (llvm::count(Match, Match_InvalidImmUnsignedi4) == 1) {
    SMLoc ErrorLoc = ((X86Operand &)*Operands[ErrorInfo]).getStartLoc();
    if (ErrorLoc == SMLoc())
      ErrorLoc = IDLoc;
    return Error(ErrorLoc, "immediate must be an integer in range [0, 15]",
                 EmptyRange, MatchingInlineAsm);
  }

  if (llvm::count(Match, Match_InvalidImmUnsignedi6) == 1) {
    SMLoc ErrorLoc = ((X86Operand &)*Operands[ErrorInfo]).getStartLoc();
    if (ErrorLoc == SMLoc())
      ErrorLoc = IDLoc;
    return Error(ErrorLoc, "immediate must be an integer in range [0, 63]",
                 EmptyRange, MatchingInlineAsm);
  }

  // If all of these were an outright failure, report it in a useless way.
  return Error(IDLoc, "unknown instruction mnemonic", EmptyRange,
               MatchingInlineAsm);
}

bool X86AsmParser::omitRegisterFromClobberLists(MCRegister Reg) {
  return getX86MCRegisterClass(X86::SEGMENT_REGRegClassID).contains(Reg);
}

bool X86AsmParser::ParseDirective(AsmToken DirectiveID) {
  MCAsmParser &Parser = getParser();
  StringRef IDVal = DirectiveID.getIdentifier();
  if (IDVal.starts_with(".arch"))
    return parseDirectiveArch();
  if (IDVal.starts_with(".code"))
    return ParseDirectiveCode(IDVal, DirectiveID.getLoc());
  else if (IDVal.starts_with(".att_syntax")) {
    if (getLexer().isNot(AsmToken::EndOfStatement)) {
      if (Parser.getTok().getString() == "prefix")
        Parser.Lex();
      else if (Parser.getTok().getString() == "noprefix")
        return Error(DirectiveID.getLoc(), "'.att_syntax noprefix' is not "
                                           "supported: registers must have a "
                                           "'%' prefix in .att_syntax");
    }
    getParser().setAssemblerDialect(0);
    return false;
  } else if (IDVal.starts_with(".intel_syntax")) {
    getParser().setAssemblerDialect(1);
    if (getLexer().isNot(AsmToken::EndOfStatement)) {
      if (Parser.getTok().getString() == "noprefix")
        Parser.Lex();
      else if (Parser.getTok().getString() == "prefix")
        return Error(DirectiveID.getLoc(), "'.intel_syntax prefix' is not "
                                           "supported: registers must not have "
                                           "a '%' prefix in .intel_syntax");
    }
    return false;
  } else if (IDVal == ".nops")
    return parseDirectiveNops(DirectiveID.getLoc());
  else if (IDVal == ".even")
    return parseDirectiveEven(DirectiveID.getLoc());
  else if (IDVal == ".cv_fpo_proc")
    return parseDirectiveFPOProc(DirectiveID.getLoc());
  else if (IDVal == ".cv_fpo_setframe")
    return parseDirectiveFPOSetFrame(DirectiveID.getLoc());
  else if (IDVal == ".cv_fpo_pushreg")
    return parseDirectiveFPOPushReg(DirectiveID.getLoc());
  else if (IDVal == ".cv_fpo_stackalloc")
    return parseDirectiveFPOStackAlloc(DirectiveID.getLoc());
  else if (IDVal == ".cv_fpo_stackalign")
    return parseDirectiveFPOStackAlign(DirectiveID.getLoc());
  else if (IDVal == ".cv_fpo_endprologue")
    return parseDirectiveFPOEndPrologue(DirectiveID.getLoc());
  else if (IDVal == ".cv_fpo_endproc")
    return parseDirectiveFPOEndProc(DirectiveID.getLoc());
  else if (IDVal == ".seh_pushreg")
    return parseDirectiveSEHPushReg(DirectiveID.getLoc());
  else if (IDVal == ".seh_push2regs")
    return parseDirectiveSEHPush2Regs(DirectiveID.getLoc());
  else if (IDVal == ".seh_setframe")
    return parseDirectiveSEHSetFrame(DirectiveID.getLoc());
  else if (IDVal == ".seh_savereg")
    return parseDirectiveSEHSaveReg(DirectiveID.getLoc());
  else if (IDVal == ".seh_savexmm")
    return parseDirectiveSEHSaveXMM(DirectiveID.getLoc());
  else if (IDVal == ".seh_pushframe")
    return parseDirectiveSEHPushFrame(DirectiveID.getLoc());
  else if (Parser.isParsingMasm()) {
    if (IDVal.equals_insensitive("assume"))
      return parseDirectiveMasmAssume(DirectiveID.getLoc());
    // MASM prolog directives.
    if (IDVal.equals_insensitive(".pushreg")) {
      return ensureMasmPrologContext(DirectiveID.getLoc()) ||
             parseDirectiveSEHPushReg(DirectiveID.getLoc());
    } else if (IDVal.equals_insensitive(".push2reg")) {
      return ensureMasmPrologContext(DirectiveID.getLoc()) ||
             parseDirectiveSEHPush2Regs(DirectiveID.getLoc());
    } else if (IDVal.equals_insensitive(".setframe")) {
      return ensureMasmPrologContext(DirectiveID.getLoc()) ||
             parseDirectiveSEHSetFrame(DirectiveID.getLoc());
    } else if (IDVal.equals_insensitive(".savereg")) {
      return ensureMasmPrologContext(DirectiveID.getLoc()) ||
             parseDirectiveSEHSaveReg(DirectiveID.getLoc());
    } else if (IDVal.equals_insensitive(".savexmm128")) {
      return ensureMasmPrologContext(DirectiveID.getLoc()) ||
             parseDirectiveSEHSaveXMM(DirectiveID.getLoc());
    } else if (IDVal.equals_insensitive(".pushframe")) {
      return ensureMasmPrologContext(DirectiveID.getLoc()) ||
             parseDirectiveSEHPushFrame(DirectiveID.getLoc());
    }
    // MASM epilog directives
    if (IDVal.equals_insensitive(".popreg")) {
      return ensureMasmEpilogContext(DirectiveID.getLoc()) ||
             parseDirectiveSEHPushReg(DirectiveID.getLoc());
    } else if (IDVal.equals_insensitive(".pop2reg")) {
      // .pop2reg args are in the order they are popped, so reverse them to get
      // the order they were pushed.
      return ensureMasmEpilogContext(DirectiveID.getLoc()) ||
             parseDirectiveSEHPush2Regs(DirectiveID.getLoc(),
                                        /*SwapRegs=*/true);
    } else if (IDVal.equals_insensitive(".unsetframe")) {
      return ensureMasmEpilogContext(DirectiveID.getLoc()) ||
             parseDirectiveSEHSetFrame(DirectiveID.getLoc());
    } else if (IDVal.equals_insensitive(".restorereg")) {
      return ensureMasmEpilogContext(DirectiveID.getLoc()) ||
             parseDirectiveSEHSaveReg(DirectiveID.getLoc());
    } else if (IDVal.equals_insensitive(".restorexmm128")) {
      return ensureMasmEpilogContext(DirectiveID.getLoc()) ||
             parseDirectiveSEHSaveXMM(DirectiveID.getLoc());
    }
  }

  return true;
}

bool X86AsmParser::parseDirectiveArch() {
  // Ignore .arch for now.
  getParser().parseStringToEndOfStatement();
  return false;
}

/// parseDirectiveNops
///  ::= .nops size[, control]
bool X86AsmParser::parseDirectiveNops(SMLoc L) {
  int64_t NumBytes = 0, Control = 0;
  SMLoc NumBytesLoc, ControlLoc;
  const MCSubtargetInfo& STI = getSTI();
  NumBytesLoc = getTok().getLoc();
  if (getParser().checkForValidSection() ||
      getParser().parseAbsoluteExpression(NumBytes))
    return true;

  if (parseOptionalToken(AsmToken::Comma)) {
    ControlLoc = getTok().getLoc();
    if (getParser().parseAbsoluteExpression(Control))
      return true;
  }
  if (getParser().parseEOL())
    return true;

  if (NumBytes <= 0) {
    Error(NumBytesLoc, "'.nops' directive with non-positive size");
    return false;
  }

  if (Control < 0) {
    Error(ControlLoc, "'.nops' directive with negative NOP size");
    return false;
  }

  /// Emit nops
  getParser().getStreamer().emitNops(NumBytes, Control, L, STI);

  return false;
}

/// parseDirectiveEven
///  ::= .even
bool X86AsmParser::parseDirectiveEven(SMLoc L) {
  if (parseEOL())
    return false;

  const MCSection *Section = getStreamer().getCurrentSectionOnly();
  if (!Section) {
    getStreamer().initSections(getSTI());
    Section = getStreamer().getCurrentSectionOnly();
  }
  if (getContext().getAsmInfo().useCodeAlign(*Section))
    getStreamer().emitCodeAlignment(Align(2), getSTI(), 0);
  else
    getStreamer().emitValueToAlignment(Align(2), 0, 1, 0);
  return false;
}

/// ParseDirectiveCode
///  ::= .code16 | .code32 | .code64
/// parseDirectiveMasmAssume
///  ::= "assume" "nothing"
///    | "assume" assumption ("," assumption)*
///  assumption ::= segreg ":" (name | "nothing" | "error")
///               | reg ":" ["ptr"] type | reg ":" ("nothing" | "error")
bool X86AsmParser::parseDirectiveMasmAssume(SMLoc Loc) {
  MCAsmParser &Parser = getParser();
  if (getTok().is(AsmToken::Identifier) &&
      getTok().getIdentifier().equals_insensitive("nothing")) {
    Parser.Lex();
    MasmAssumedTypes.clear();
    return parseEOL();
  }
  auto parseAssumption = [&]() -> bool {
    MCRegister Reg;
    SMLoc RegLoc = getTok().getLoc(), RegEnd;
    if (getTok().isNot(AsmToken::Identifier) ||
        parseRegister(Reg, RegLoc, RegEnd))
      return Error(RegLoc, "expected register in 'assume' directive");
    if (Parser.parseToken(AsmToken::Colon,
                          "expected ':' in 'assume' directive"))
      return true;
    bool IsSegment =
        getX86MCRegisterClass(X86::SEGMENT_REGRegClassID).contains(Reg);
    SMLoc TypeLoc = getTok().getLoc();
    StringRef Type;
    if (Parser.parseIdentifier(Type))
      return Error(TypeLoc, "expected type in 'assume' directive");
    if (Type.equals_insensitive("nothing") ||
        Type.equals_insensitive("error")) {
      MasmAssumedTypes.erase(Reg.id());
      return false;
    }
    if (IsSegment)
      return false; // Segment assumptions do not affect flat COFF output.
    if (Type.equals_insensitive("ptr")) {
      TypeLoc = getTok().getLoc();
      if (Parser.parseIdentifier(Type))
        return Error(TypeLoc, "expected type in 'assume' directive");
    }
    AsmTypeInfo Info;
    if (Parser.lookUpType(Type, Info))
      return Error(TypeLoc,
                   "unknown type '" + Type + "' in 'assume' directive");
    MasmAssumedTypes[Reg.id()] = Type.str();
    return false;
  };
  return Parser.parseMany(parseAssumption);
}

bool X86AsmParser::ParseDirectiveCode(StringRef IDVal, SMLoc L) {
  MCAsmParser &Parser = getParser();
  Code16GCC = false;
  if (IDVal == ".code16") {
    Parser.Lex();
    if (!is16BitMode()) {
      SwitchMode(X86::Is16Bit);
      getTargetStreamer().emitCode16();
    }
  } else if (IDVal == ".code16gcc") {
    // .code16gcc parses as if in 32-bit mode, but emits code in 16-bit mode.
    Parser.Lex();
    Code16GCC = true;
    if (!is16BitMode()) {
      SwitchMode(X86::Is16Bit);
      getTargetStreamer().emitCode16();
    }
  } else if (IDVal == ".code32") {
    Parser.Lex();
    if (!is32BitMode()) {
      SwitchMode(X86::Is32Bit);
      getTargetStreamer().emitCode32();
    }
  } else if (IDVal == ".code64") {
    Parser.Lex();
    if (!is64BitMode()) {
      SwitchMode(X86::Is64Bit);
      getTargetStreamer().emitCode64();
    }
  } else {
    Error(L, "unknown directive " + IDVal);
    return false;
  }

  return false;
}

// .cv_fpo_proc foo
bool X86AsmParser::parseDirectiveFPOProc(SMLoc L) {
  MCAsmParser &Parser = getParser();
  StringRef ProcName;
  int64_t ParamsSize;
  if (Parser.parseIdentifier(ProcName))
    return Parser.TokError("expected symbol name");
  if (Parser.parseIntToken(ParamsSize, "expected parameter byte count"))
    return true;
  if (!isUIntN(32, ParamsSize))
    return Parser.TokError("parameters size out of range");
  if (parseEOL())
    return true;
  MCSymbol *ProcSym = getContext().getOrCreateSymbol(ProcName);
  return getTargetStreamer().emitFPOProc(ProcSym, ParamsSize, L);
}

// .cv_fpo_setframe ebp
bool X86AsmParser::parseDirectiveFPOSetFrame(SMLoc L) {
  MCRegister Reg;
  SMLoc DummyLoc;
  if (parseRegister(Reg, DummyLoc, DummyLoc) || parseEOL())
    return true;
  return getTargetStreamer().emitFPOSetFrame(Reg, L);
}

// .cv_fpo_pushreg ebx
bool X86AsmParser::parseDirectiveFPOPushReg(SMLoc L) {
  MCRegister Reg;
  SMLoc DummyLoc;
  if (parseRegister(Reg, DummyLoc, DummyLoc) || parseEOL())
    return true;
  return getTargetStreamer().emitFPOPushReg(Reg, L);
}

// .cv_fpo_stackalloc 20
bool X86AsmParser::parseDirectiveFPOStackAlloc(SMLoc L) {
  MCAsmParser &Parser = getParser();
  int64_t Offset;
  if (Parser.parseIntToken(Offset, "expected offset") || parseEOL())
    return true;
  return getTargetStreamer().emitFPOStackAlloc(Offset, L);
}

// .cv_fpo_stackalign 8
bool X86AsmParser::parseDirectiveFPOStackAlign(SMLoc L) {
  MCAsmParser &Parser = getParser();
  int64_t Offset;
  if (Parser.parseIntToken(Offset, "expected offset") || parseEOL())
    return true;
  return getTargetStreamer().emitFPOStackAlign(Offset, L);
}

// .cv_fpo_endprologue
bool X86AsmParser::parseDirectiveFPOEndPrologue(SMLoc L) {
  MCAsmParser &Parser = getParser();
  if (Parser.parseEOL())
    return true;
  return getTargetStreamer().emitFPOEndPrologue(L);
}

// .cv_fpo_endproc
bool X86AsmParser::parseDirectiveFPOEndProc(SMLoc L) {
  MCAsmParser &Parser = getParser();
  if (Parser.parseEOL())
    return true;
  return getTargetStreamer().emitFPOEndProc(L);
}

bool X86AsmParser::parseSEHRegisterNumber(unsigned RegClassID,
                                          MCRegister &RegNo) {
  SMLoc startLoc = getLexer().getLoc();
  const MCRegisterInfo *MRI = getContext().getRegisterInfo();

  // Try parsing the argument as a register first.
  if (getLexer().getTok().isNot(AsmToken::Integer)) {
    SMLoc endLoc;
    if (parseRegister(RegNo, startLoc, endLoc))
      return true;

    if (!getX86MCRegisterClass(RegClassID).contains(RegNo)) {
      return Error(startLoc,
                   "register is not supported for use with this directive");
    }
  } else {
    // Otherwise, an integer number matching the encoding of the desired
    // register may appear.
    int64_t EncodedReg;
    if (getParser().parseAbsoluteExpression(EncodedReg))
      return true;

    // The SEH register number is the same as the encoding register number. Map
    // from the encoding back to the LLVM register number.
    RegNo = MCRegister();
    for (MCPhysReg Reg : getX86MCRegisterClass(RegClassID)) {
      if (MRI->getEncodingValue(Reg) == EncodedReg) {
        RegNo = Reg;
        break;
      }
    }
    if (!RegNo) {
      return Error(startLoc,
                   "incorrect register number for use with this directive");
    }
  }

  return false;
}

bool X86AsmParser::parseDirectiveSEHPushReg(SMLoc Loc) {
  MCRegister Reg;
  if (parseSEHRegisterNumber(X86::GR64RegClassID, Reg))
    return true;

  if (getLexer().isNot(AsmToken::EndOfStatement))
    return TokError("expected end of directive");

  getParser().Lex();
  getStreamer().emitWinCFIPushReg(Reg, Loc);
  return false;
}

bool X86AsmParser::parseDirectiveSEHPush2Regs(SMLoc Loc, bool SwapRegs) {
  MCRegister Reg1;
  if (parseSEHRegisterNumber(X86::GR64RegClassID, Reg1))
    return true;

  if (getLexer().isNot(AsmToken::Comma))
    return TokError("expected comma between registers");
  getParser().Lex();

  MCRegister Reg2;
  if (parseSEHRegisterNumber(X86::GR64RegClassID, Reg2))
    return true;

  if (getLexer().isNot(AsmToken::EndOfStatement))
    return TokError("expected end of directive");

  getParser().Lex();
  // Swap regs to go from pop order to push order.
  if (SwapRegs)
    std::swap(Reg1, Reg2);
  getStreamer().emitWinCFIPush2Regs(Reg1, Reg2, Loc);
  return false;
}

bool X86AsmParser::parseDirectiveSEHSetFrame(SMLoc Loc) {
  MCRegister Reg;
  int64_t Off;
  if (parseSEHRegisterNumber(X86::GR64RegClassID, Reg))
    return true;
  if (getLexer().isNot(AsmToken::Comma))
    return TokError("you must specify a stack pointer offset");

  getParser().Lex();
  if (getParser().parseAbsoluteExpression(Off))
    return true;

  if (getLexer().isNot(AsmToken::EndOfStatement))
    return TokError("expected end of directive");

  getParser().Lex();
  getStreamer().emitWinCFISetFrame(Reg, Off, Loc);
  return false;
}

bool X86AsmParser::parseDirectiveSEHSaveReg(SMLoc Loc) {
  MCRegister Reg;
  int64_t Off;
  if (parseSEHRegisterNumber(X86::GR64RegClassID, Reg))
    return true;
  if (getLexer().isNot(AsmToken::Comma))
    return TokError("you must specify an offset on the stack");

  getParser().Lex();
  if (getParser().parseAbsoluteExpression(Off))
    return true;

  if (getLexer().isNot(AsmToken::EndOfStatement))
    return TokError("expected end of directive");

  getParser().Lex();
  getStreamer().emitWinCFISaveReg(Reg, Off, Loc);
  return false;
}

bool X86AsmParser::parseDirectiveSEHSaveXMM(SMLoc Loc) {
  MCRegister Reg;
  int64_t Off;
  if (parseSEHRegisterNumber(X86::VR128XRegClassID, Reg))
    return true;
  if (getLexer().isNot(AsmToken::Comma))
    return TokError("you must specify an offset on the stack");

  getParser().Lex();
  if (getParser().parseAbsoluteExpression(Off))
    return true;

  if (getLexer().isNot(AsmToken::EndOfStatement))
    return TokError("expected end of directive");

  getParser().Lex();
  getStreamer().emitWinCFISaveXMM(Reg, Off, Loc);
  return false;
}

bool X86AsmParser::ensureMasmPrologContext(SMLoc Loc) {
  if (getStreamer().isWinCFIPrologEnded()) {
    return Error(Loc, "prolog directive must be used inside a prolog");
  }
  return false;
}

bool X86AsmParser::ensureMasmEpilogContext(SMLoc Loc) {
  if (!getStreamer().isInEpilogCFI()) {
    return Error(Loc, "epilog directive must be used inside an epilog");
  }
  return false;
}

bool X86AsmParser::parseDirectiveSEHPushFrame(SMLoc Loc) {
  bool Code = false;
  StringRef CodeID;
  if (getLexer().is(AsmToken::At)) {
    SMLoc startLoc = getLexer().getLoc();
    getParser().Lex();
    if (!getParser().parseIdentifier(CodeID)) {
      if (CodeID != "code")
        return Error(startLoc, "expected @code");
      Code = true;
    }
  } else if (getParser().isParsingMasm() &&
             getLexer().is(AsmToken::Identifier) &&
             getTok().getString().equals_insensitive("code")) {
    getParser().Lex();
    Code = true;
  }

  if (getLexer().isNot(AsmToken::EndOfStatement))
    return TokError("expected end of directive");

  getParser().Lex();
  getStreamer().emitWinCFIPushFrame(Code, Loc);
  return false;
}

// Force static initialization.
extern "C" LLVM_C_ABI void LLVMInitializeX86AsmParser() {
  RegisterMCAsmParser<X86AsmParser> X(getTheX86_32Target());
  RegisterMCAsmParser<X86AsmParser> Y(getTheX86_64Target());
}

#define GET_MATCHER_IMPLEMENTATION
#include "X86GenAsmMatcher.inc"
