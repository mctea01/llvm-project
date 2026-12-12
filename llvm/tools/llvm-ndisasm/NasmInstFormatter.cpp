//===- NasmInstFormatter.cpp - NDISASM-style instruction text -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The Intel printer supplies the mnemonic, register names, operand order and
// memory operand sizes. Everything NDISASM prints differently is rebuilt from
// the MCInst and the instruction bytes: prefixes, effective addresses with
// their encoded displacement size, immediates with NDISASM's size keywords,
// absolute branch targets, x87 register forms and NASM condition codes.
//
//===----------------------------------------------------------------------===//

#include "NasmInstFormatter.h"
#include "MCTargetDesc/X86BaseInfo.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/MC/MCInst.h"
#include "llvm/MC/MCInstPrinter.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace {

const char *const SegNames[] = {"es", "cs", "ss", "ds", "fs", "gs"};

std::string hex(uint64_t V) { return "0x" + utohexstr(V, /*LowerCase=*/true); }

/// What the raw bytes say that the MCInst does not: the prefixes as written,
/// and the ModRM/SIB layout that decides how NDISASM prints the displacement.
struct RawInfo {
  bool Op66 = false, Ad67 = false, Lock = false, RepF3 = false, RepF2 = false;
  int Seg = -1;
  uint8_t Rex = 0;
  unsigned AddrSize = 32;
  unsigned DispBytes = 0;
  bool HasModRM = false;
  uint8_t Mod = 0, RM = 0;
  bool HasSIB = false;
  bool RipRel = false;
};

RawInfo parseRaw(ArrayRef<uint8_t> B, unsigned Bits, uint64_t TSFlags,
                 bool WantModRM) {
  RawInfo R;
  size_t P = 0, N = B.size();
  for (; P < N; ++P) {
    uint8_t C = B[P];
    if (C == 0xF0) {
      R.Lock = true;
    } else if (C == 0xF2) {
      R.RepF2 = true;
      R.RepF3 = false;
    } else if (C == 0xF3) {
      R.RepF3 = true;
      R.RepF2 = false;
    } else if (C == 0x26 || C == 0x2E || C == 0x36 || C == 0x3E) {
      R.Seg = (C >> 3) & 3;
    } else if (C == 0x64 || C == 0x65) {
      R.Seg = C - 0x60;
    } else if (C == 0x66) {
      R.Op66 = true;
    } else if (C == 0x67) {
      R.Ad67 = true;
    } else if (Bits == 64 && (C & 0xF0) == 0x40) {
      R.Rex = C;
      continue;
    } else {
      break;
    }
    R.Rex = 0; // A legacy prefix after REX cancels it.
  }
  if (Bits == 16)
    R.AddrSize = R.Ad67 ? 32 : 16;
  else if (Bits == 32)
    R.AddrSize = R.Ad67 ? 16 : 32;
  else
    R.AddrSize = R.Ad67 ? 32 : 64;

  if ((TSFlags & X86II::FormMask) == X86II::RawFrmMemOffs) {
    R.DispBytes = R.AddrSize / 8;
    return R;
  }
  if (!WantModRM || P >= N)
    return R;

  switch (TSFlags & X86II::EncodingMask) {
  case X86II::VEX:
    P += B[P] == 0xC5 ? 3 : 4;
    break;
  case X86II::XOP:
    P += 4;
    break;
  case X86II::EVEX:
    P += 5;
    break;
  default:
    if (Bits == 64 && B[P] == 0xD5) {
      P += 3;
      break;
    }
    switch (TSFlags & X86II::OpMapMask) {
    case X86II::TB:
    case X86II::ThreeDNow:
      P += 2;
      break;
    case X86II::T8:
    case X86II::TA:
      P += 3;
      break;
    default:
      P += 1;
      break;
    }
    break;
  }
  if (P >= N)
    return R;
  uint8_t ModRM = B[P++];
  R.HasModRM = true;
  R.Mod = ModRM >> 6;
  R.RM = ModRM & 7;
  if (R.Mod == 3)
    return R;
  if (R.AddrSize == 16) {
    if (R.Mod == 0 && R.RM == 6)
      R.DispBytes = 2;
    else
      R.DispBytes = R.Mod == 1 ? 1 : R.Mod == 2 ? 2 : 0;
    return R;
  }
  if (R.RM == 4) {
    R.HasSIB = true;
    uint8_t Base = P < N ? (B[P] & 7) : 0;
    if (R.Mod == 0 && Base == 5)
      R.DispBytes = 4;
  }
  if (R.Mod == 0 && R.RM == 5) {
    R.DispBytes = 4;
    R.RipRel = Bits == 64;
  } else if (R.Mod == 1) {
    R.DispBytes = 1;
  } else if (R.Mod == 2) {
    R.DispBytes = 4;
  }
  return R;
}

/// Split the Intel printer's text into prefix words, the mnemonic and the
/// operands.
struct IntelText {
  std::string Mnemonic;
  SmallVector<std::string, 4> Operands;
};

IntelText splitIntel(StringRef Text) {
  static const StringSet<> PrefixWords = {
      "lock",    "rep",     "repe",     "repz",     "repne",   "repnz",
      "notrack", "data16",  "data32",   "addr16",   "addr32",  "rex64",
      "rex",     "bnd",     "xacquire", "xrelease", "{vex}",   "{vex2}",
      "{vex3}",  "{evex}",  "{rex}",    "{rex2}",   "{disp8}", "{disp32}",
      "{load}",  "{store}", "cs",       "ds",       "es",      "fs",
      "gs",      "ss"};
  std::string Flat;
  for (char C : Text)
    Flat += (C == '\t' || C == '\n') ? ' ' : C;
  StringRef S = StringRef(Flat).trim();
  IntelText R;
  while (!S.empty()) {
    auto [Word, Rest] = S.split(' ');
    if (!PrefixWords.contains(Word) || Rest.trim().empty())
      break;
    S = Rest.trim();
  }
  auto [Mn, Ops] = S.split(' ');
  R.Mnemonic = Mn.str();
  Ops = Ops.trim();
  // Split at top-level ", " and glue EVEX decorations ("zmm0 {k1} {z}").
  std::string Cur;
  int Depth = 0;
  for (size_t I = 0; I < Ops.size(); ++I) {
    char C = Ops[I];
    if (C == '[' || C == '{' || C == '(')
      ++Depth;
    else if (C == ']' || C == '}' || C == ')')
      --Depth;
    if (C == ',' && Depth == 0) {
      R.Operands.push_back(StringRef(Cur).trim().str());
      Cur.clear();
      continue;
    }
    if (C == ' ' && I + 1 < Ops.size() && Ops[I + 1] == '{' && !Cur.empty() &&
        StringRef(Cur).trim() != "")
      continue;
    Cur += C;
  }
  if (!StringRef(Cur).trim().empty())
    R.Operands.push_back(StringRef(Cur).trim().str());
  return R;
}

bool isNumber(StringRef S) {
  if (S.starts_with("-"))
    S = S.drop_front();
  return !S.empty() && isDigit(S[0]);
}

int64_t parseNumber(StringRef S) {
  bool Neg = S.consume_front("-");
  uint64_t V = 0;
  if (S.consume_front("0x") || S.consume_front("0X"))
    S.getAsInteger(16, V);
  else
    S.getAsInteger(10, V);
  return Neg ? -(int64_t)V : (int64_t)V;
}

const StringSet<> &gprNames() {
  static const StringSet<> Names = [] {
    StringSet<> S;
    for (const char *R :
         {"al",  "cl",  "dl",  "bl",  "ah",  "ch",  "dh",  "bh",  "spl",
          "bpl", "sil", "dil", "ax",  "cx",  "dx",  "bx",  "sp",  "bp",
          "si",  "di",  "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi",
          "edi", "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
          "es",  "cs",  "ss",  "ds",  "fs",  "gs"})
      S.insert(R);
    for (unsigned I = 8; I < 32; ++I) {
      std::string N = "r" + std::to_string(I);
      S.insert(N);
      S.insert(N + "d");
      S.insert(N + "w");
      S.insert(N + "b");
    }
    return S;
  }();
  return Names;
}

/// NASM's spelling of a condition code suffix.
StringRef nasmCond(StringRef CC) {
  static const StringMap<StringRef> Map = {
      {"o", "o"}, {"no", "no"}, {"b", "c"},   {"ae", "nc"},
      {"e", "z"}, {"ne", "nz"}, {"be", "na"}, {"a", "a"},
      {"s", "s"}, {"ns", "ns"}, {"p", "pe"},  {"np", "po"},
      {"l", "l"}, {"ge", "nl"}, {"le", "ng"}, {"g", "g"}};
  auto It = Map.find(CC);
  return It == Map.end() ? StringRef() : It->second;
}

std::string nasmMnemonic(StringRef Mn) {
  static const StringMap<StringRef> Renames = {
      {"movabs", "mov"},     {"pushal", "pusha"}, {"popal", "popa"},
      {"pushaw", "pushaw"},  {"iretd", "iret"},   {"ljmp", "jmp"},
      {"lcall", "call"},     {"lretq", "retfq"},  {"fcompi", "fcomip"},
      {"fucompi", "fucomip"}};
  auto It = Renames.find(Mn);
  if (It != Renames.end())
    return It->second.str();
  for (StringRef Stem : {"cmov", "set", "j"}) {
    if (!Mn.starts_with(Stem))
      continue;
    StringRef N = nasmCond(Mn.drop_front(Stem.size()));
    if (!N.empty())
      return (Stem + N).str();
  }
  return Mn.str();
}

bool isStringForm(uint64_t TSFlags) {
  unsigned Form = TSFlags & X86II::FormMask;
  return Form == X86II::RawFrmSrc || Form == X86II::RawFrmDst ||
         Form == X86II::RawFrmDstSrc;
}

std::string sizeKeyword(StringRef IntelMem) {
  size_t Ptr = IntelMem.find(" ptr ");
  if (Ptr == StringRef::npos)
    return "";
  StringRef K = IntelMem.take_front(Ptr);
  static const StringMap<StringRef> Map = {
      {"byte", "byte"},     {"word", "word"},    {"dword", "dword"},
      {"qword", "qword"},   {"tbyte", "tword"},  {"xmmword", "oword"},
      {"ymmword", "yword"}, {"zmmword", "zword"}};
  auto It = Map.find(K);
  return It == Map.end() ? "" : (It->second + " ").str();
}

/// Mnemonics whose memory operand NDISASM prints without a size even though
/// no general-purpose register fixes it.
bool omitsMemSize(StringRef Mn) {
  static const StringSet<> Set = {
      "call",      "jmp",     "movq",       "movd",     "movntdq", "movnti",
      "movntps",   "movntpd", "movntq",     "pinsrw",   "lgdt",    "sgdt",
      "lidt",      "sidt",    "lldt",       "sldt",     "ltr",     "str",
      "lmsw",      "smsw",    "verr",       "verw",     "fldcw",   "fnstcw",
      "fstcw",     "fnstsw",  "fstsw",      "fldenv",   "fnstenv", "fstenv",
      "frstor",    "fnsave",  "fsave",      "fxsave",   "fxrstor", "fxsave64",
      "fxrstor64", "xsave",   "xrstor",     "xsaveopt", "xsavec",  "xsaves",
      "xrstors",   "clflush", "clflushopt", "clwb",     "invlpg",  "lea",
      "bound",     "lds",     "les",        "lfs",      "lgs",     "lss",
      "arpl",      "lar",     "lsl",        "pinsrb",   "palignr"};
  if (Set.contains(Mn))
    return true;
  return Mn.starts_with("set");
}

/// MMX and SSE2 integer operations (0F 60-6D, 70, 74-76, D1-FE) and
/// CMPPD/CMPSD: NDISASM prints their memory operand without a size.
bool omitsVecMemSize(bool Legacy, unsigned Map, uint8_t Opc,
                     unsigned OpPrefix) {
  if (!Legacy || Map != X86II::TB)
    return false;
  if (Opc == 0xD6 || Opc == 0xD7 || Opc == 0xE7 || Opc == 0xF7)
    return false;
  if (Opc == 0xC2)
    return OpPrefix == X86II::PD || OpPrefix == X86II::XD;
  if (Opc == 0xF0)
    return OpPrefix != X86II::XD;
  return Opc == 0xE6 || (Opc >= 0x60 && Opc <= 0x6D) || Opc == 0x70 ||
         (Opc >= 0x74 && Opc <= 0x76) || (Opc >= 0xD1 && Opc <= 0xFE);
}

/// Mnemonics that keep a memory size although a general-purpose register is
/// present, because the register does not decide the memory size.
bool keepsMemSizeWithGPR(StringRef Mn) {
  static const StringSet<> Set = {
      "movzx",    "movsx",     "movsxd",    "crc32",      "cvtsi2ss",
      "cvtsi2sd", "vcvtsi2ss", "vcvtsi2sd", "vcvtusi2ss", "vcvtusi2sd",
      "shl",      "shr",       "sal",       "sar",        "rol",
      "ror",      "rcl",       "rcr"};
  return Set.contains(Mn);
}

/// x87 forms: NDISASM drops ST0 from two-register forms and writes "to" when
/// ST(i) is the destination of a non-popping operation.
void rewriteX87(StringRef Mn, SmallVectorImpl<std::string> &Ops) {
  auto IsSt0 = [](StringRef S) { return S == "st" || S == "st(0)"; };
  for (std::string &O : Ops) {
    StringRef S = O;
    if (S == "st")
      O = "st0";
    else if (S.starts_with("st(") && S.ends_with(")"))
      O = ("st" + S.substr(3, S.size() - 4)).str();
  }
  if (Ops.size() != 2 || !StringRef(Ops[0]).starts_with("st") ||
      !StringRef(Ops[1]).starts_with("st"))
    return;
  bool FirstIs0 = IsSt0(Ops[0]) || Ops[0] == "st0";
  bool SecondIs0 = IsSt0(Ops[1]) || Ops[1] == "st0";
  if (FirstIs0 && !SecondIs0) {
    Ops.erase(Ops.begin());
  } else if (SecondIs0 && !FirstIs0) {
    std::string R = Ops[0];
    Ops.clear();
    Ops.push_back(Mn.ends_with("p") ? R : "to " + R);
  }
}

} // namespace

std::string NasmInstFormatter::formatByte(uint8_t B, unsigned Bits) {
  switch (B) {
  case 0xF2:
    return "repne";
  case 0xF3:
    return "rep";
  case 0x9B:
    return "wait";
  case 0xF0:
    return "lock";
  case 0x2E:
    return "cs";
  case 0x36:
    return "ss";
  case 0x3E:
    return "ds";
  case 0x26:
    return "es";
  case 0x64:
    return "fs";
  case 0x65:
    return "gs";
  case 0x66:
    return Bits == 16 ? "o32" : "o16";
  case 0x67:
    return Bits == 32 ? "a16" : "a32";
  default:
    break;
  }
  if (Bits == 64 && (B & 0xF0) == 0x40) {
    std::string S = "rex";
    if (B != 0x40)
      S += ".";
    if (B & 8)
      S += "w";
    if (B & 4)
      S += "r";
    if (B & 2)
      S += "x";
    if (B & 1)
      S += "b";
    return S;
  }
  std::string S;
  raw_string_ostream(S) << "db 0x" << format_hex_no_prefix(B, 2);
  return S;
}

std::string NasmInstFormatter::format(const MCInst &MI, ArrayRef<uint8_t> Bytes,
                                      uint64_t Address,
                                      SmallVectorImpl<uint64_t> &Targets) {
  const MCInstrDesc &Desc = MII.get(MI.getOpcode());
  uint64_t TSFlags = Desc.TSFlags;
  unsigned Len = Bytes.size();

  int MemNo = X86II::getMemoryOperandNo(TSFlags);
  if (MemNo >= 0)
    MemNo += X86II::getOperandBias(Desc);
  bool StringOp = isStringForm(TSFlags);
  RawInfo R = parseRaw(Bytes, Bits, TSFlags, MemNo >= 0);

  // A prefix LLVM decoded on its own (nothing usable followed it).
  if (StringRef(MII.getName(MI.getOpcode())).ends_with("_PREFIX")) {
    if (Len == 1 && (Bytes[0] & 0xF0) == 0x40 && Bits == 64)
      return formatByte(Bytes[0], Bits);
    static const std::pair<uint8_t, const char *> Names[] = {
        {0xF0, "lock"},
        {0xF2, "repne"},
        {0xF3, "rep"},
        {0x2E, "cs"},
        {0x36, "ss"},
        {0x3E, "ds"},
        {0x26, "es"},
        {0x64, "fs"},
        {0x65, "gs"},
        {0x66, Bits == 16 ? "o32" : "o16"},
        {0x67, Bits == 32 ? "a16" : "a32"}};
    for (auto &N : Names)
      if (Len == 1 && Bytes[0] == N.first)
        return N.second;
    return formatByte(Bytes[0], Bits);
  }

  std::string Text;
  raw_string_ostream OS(Text);
  IP.printInst(&MI, Address, "", STI, OS);
  IntelText IT = splitIntel(Text);
  std::string Mn = nasmMnemonic(IT.Mnemonic);
  SmallVector<std::string, 4> &Ops = IT.Operands;
  // PUSHF/POPF: NDISASM adds W or D only for a size other than the mode's.
  if (StringRef(Mn).starts_with("pushf") || StringRef(Mn).starts_with("popf")) {
    StringRef Base = StringRef(Mn).starts_with("push") ? "pushf" : "popf";
    unsigned Size = Bits == 64 ? (R.Op66 ? 16 : 64)
                    : R.Op66   ? (Bits == 16 ? 32 : 16)
                               : Bits;
    Mn = (Base + (Size == Bits ? "" : Size == 16 ? "w" : "d")).str();
  }

  unsigned Map = TSFlags & X86II::OpMapMask;
  unsigned Enc = TSFlags & X86II::EncodingMask;
  uint8_t Opc = X86II::getBaseOpcodeFor(TSFlags);
  bool Legacy = Enc == X86II::LEGACY;
  unsigned OpPrefix = TSFlags & X86II::OpPrefixMask;
  unsigned OpSize = TSFlags & X86II::OpSizeMask;

  // Operand size of the operation, for branch target wrap-around and
  // PUSH imm keywords.
  unsigned OSize = Bits == 64 ? 64 : Bits;
  if (R.Op66 && Bits != 64)
    OSize = Bits == 16 ? 32 : 16;

  bool HasGPR = false, HasVecOrX87 = false;
  for (const std::string &O : Ops) {
    StringRef S = O;
    S = S.take_until([](char C) { return C == '{'; });
    if (gprNames().contains(S))
      HasGPR = true;
    else if (S.starts_with("xmm") || S.starts_with("ymm") ||
             S.starts_with("zmm") || S.starts_with("mm") ||
             S.starts_with("st") || S.starts_with("k"))
      HasVecOrX87 = true;
  }
  (void)HasVecOrX87;

  // Immediates in MCInst order, outside the memory operand.
  SmallVector<int64_t, 2> Imms;
  for (unsigned I = 0, E = MI.getNumOperands(); I < E; ++I) {
    if (MemNo >= 0 && (int)I >= MemNo && (int)I < MemNo + X86::AddrNumOperands)
      continue;
    if (MI.getOperand(I).isImm())
      Imms.push_back(MI.getOperand(I).getImm());
  }

  bool PCRel = X86II::hasImm(TSFlags) && X86II::isImmPCRel(TSFlags);
  bool FarImm = (Map == X86II::OB && (Opc == 0xEA || Opc == 0x9A) && Legacy &&
                 Ops.size() == 2 && isNumber(Ops[0]) && isNumber(Ops[1]));
  bool SignExt8 = (Map == X86II::OB || Map == X86II::T_MAP4) &&
                  (Opc == 0x83 || Opc == 0x6B || Opc == 0x6A);

  std::string Prefix;
  auto AddPrefix = [&](StringRef P) {
    Prefix += P;
    Prefix += ' ';
  };

  SmallVector<std::string, 4> Out;
  if (StringOp) {
    // NDISASM prints string instructions bare; a segment override becomes a
    // prefix word.
  } else if (FarImm) {
    uint64_t Seg = (uint64_t)parseNumber(Ops[0]) & 0xffff;
    uint64_t Off = (uint64_t)parseNumber(Ops[1]);
    Off &= OSize == 16 ? 0xffff : 0xffffffff;
    Out.push_back(hex(Seg) + ":" + hex(Off));
  } else {
    unsigned ImmIdx = 0;
    for (std::string &O : Ops) {
      StringRef S = O;
      if (S.contains('[')) {
        std::string Kw = sizeKeyword(S);
        bool Far = IT.Mnemonic == "ljmp" || IT.Mnemonic == "lcall";
        if (Far || omitsMemSize(Mn) || (HasGPR && !keepsMemSizeWithGPR(Mn)) ||
            omitsVecMemSize(Legacy, Map, Opc, OpPrefix))
          Kw.clear();
        std::string M = Kw;
        if (Far)
          M += "far ";
        M += "[";
        std::string Deco;
        size_t Close = S.rfind(']');
        if (Close != StringRef::npos)
          Deco = S.substr(Close + 1).str();
        if (MemNo < 0) {
          // Absolute moffs operand: "[seg:size 0xNN]".
          size_t Open = S.find('[');
          StringRef Inner = S.slice(Open + 1, Close);
          if (R.Seg >= 0)
            M += std::string(SegNames[R.Seg]) + ":";
          // A 32-bit moffs in 64-bit mode prints bare, like NDISASM.
          if (R.AddrSize == 64 || (R.AddrSize != Bits && Bits != 64))
            M += R.AddrSize == 64   ? "qword "
                 : R.AddrSize == 32 ? "dword "
                                    : "word ";
          uint64_t V = (uint64_t)parseNumber(Inner);
          if (R.AddrSize == 16)
            V &= 0xffff;
          else if (R.AddrSize == 32)
            V &= 0xffffffff;
          M += hex(V);
        } else {
          const MCOperand &BaseOp = MI.getOperand(MemNo + X86::AddrBaseReg);
          const MCOperand &ScaleOp = MI.getOperand(MemNo + X86::AddrScaleAmt);
          const MCOperand &IndexOp = MI.getOperand(MemNo + X86::AddrIndexReg);
          const MCOperand &DispOp = MI.getOperand(MemNo + X86::AddrDisp);
          auto RegName = [&](MCRegister Reg) {
            std::string N;
            raw_string_ostream NS(N);
            IP.printRegName(NS, Reg);
            return StringRef(N).lower();
          };
          if (R.AddrSize == 16) {
            if (R.Mod == 0 && R.RM == 6 && Bits != 16)
              M += "word ";
          } else if (R.Mod == 0 && R.RM == 5 && R.AddrSize != 64) {
            M += "dword ";
          } else if (R.HasSIB && Bits == 16) {
            M += "dword ";
          }
          if (R.RipRel)
            M += "rel ";
          if (R.Seg >= 0)
            M += std::string(SegNames[R.Seg]) + ":";
          bool Started = false;
          std::string BaseName =
              BaseOp.isReg() && BaseOp.getReg() ? RegName(BaseOp.getReg()) : "";
          if (!BaseName.empty() && !R.RipRel && BaseName != "rip" &&
              BaseName != "eip") {
            M += BaseName;
            Started = true;
          }
          std::string IndexName = IndexOp.isReg() && IndexOp.getReg()
                                      ? RegName(IndexOp.getReg())
                                      : "";
          if (!IndexName.empty() && IndexName != "eiz" && IndexName != "riz") {
            if (Started)
              M += "+";
            M += IndexName;
            int64_t Scale = ScaleOp.isImm() ? ScaleOp.getImm() : 1;
            if (Scale > 1)
              M += "*" + std::to_string(Scale);
            Started = true;
          }
          int64_t D = DispOp.isImm() ? DispOp.getImm() : 0;
          if (R.RipRel) {
            uint64_t T = Address + Len + (uint64_t)(int64_t)(int32_t)D;
            if (R.AddrSize == 32)
              T &= 0xffffffff;
            M += hex(T);
            Targets.push_back(T);
          } else if (R.DispBytes == 1) {
            M += D < 0 ? "-" + hex(-(uint64_t)D) : "+" + hex(D);
          } else if (R.DispBytes == 2) {
            uint16_t V = D;
            if ((int16_t)V < 0 && Started)
              M += "-" + hex((uint16_t)-V);
            else
              M += (Started ? "+" : "") + hex(V);
          } else if (R.DispBytes == 4) {
            if (R.AddrSize == 64) {
              int64_t V = (int32_t)D;
              if (V < 0 && Started)
                M += "-" + hex(-(uint64_t)V);
              else
                M += (Started ? "+" : "") + hex((uint64_t)V);
            } else {
              uint32_t V = D;
              if ((int32_t)V < 0 && Started)
                M += "-" + hex((uint32_t)-V);
              else
                M += (Started ? "+" : "") + hex(V);
            }
          } else if (!Started) {
            M += hex(D);
          }
        }
        M += "]" + Deco;
        Out.push_back(M);
        continue;
      }
      if (isNumber(S)) {
        int64_t V = parseNumber(S);
        if (ImmIdx < Imms.size())
          V = Imms[ImmIdx];
        ++ImmIdx;
        if (PCRel) {
          uint64_t T = Address + Len + (uint64_t)V;
          if (OSize == 16 && Bits != 64)
            T &= 0xffff;
          else if (Bits != 64)
            T &= 0xffffffff;
          Targets.push_back(T);
          std::string Kw;
          if (Map == X86II::OB && Opc == 0xEB)
            Kw = "short ";
          else if (Map == X86II::TB && Opc == 0x80)
            Kw = "near ";
          Out.push_back(Kw + hex(T));
          continue;
        }
        unsigned ImmSize =
            X86II::hasImm(TSFlags) ? X86II::getSizeOfImm(TSFlags) : 1;
        // ENTER's second immediate and similar trailing imm8 operands.
        if (ImmIdx == 2 && ImmSize != 1)
          ImmSize = 1;
        if (SignExt8 && ImmSize == 1) {
          int8_t B = V;
          Out.push_back(std::string("byte ") + (B < 0 ? "-" : "+") +
                        hex(B < 0 ? -(int)B : B));
          continue;
        }
        uint64_t U = V;
        std::string Kw;
        if (ImmSize == 1) {
          U &= 0xff;
          if (!Legacy || (Map == X86II::TA && Opc != 0x0F) ||
              (Map == X86II::OB && (Opc == 0xC0 || Opc == 0xC1)) ||
              (Map == X86II::TB &&
               (Opc == 0xBA || Opc == 0xA4 || Opc == 0xAC || Opc == 0xC6)))
            Kw = "byte ";
        } else if (ImmSize == 2) {
          U &= 0xffff;
        } else if (ImmSize == 4) {
          // IMUL's "dword" immediate is printed as its 32 bits.
          if (X86II::isImmSigned(TSFlags) && !(Map == X86II::OB && Opc == 0x69))
            U = (uint64_t)(int64_t)(int32_t)V;
          else
            U &= 0xffffffff;
        }
        if (Map == X86II::OB && Opc == 0x68)
          Kw = OSize == 64 ? "qword " : OSize == 32 ? "dword " : "word ";
        if (Map == X86II::OB && Opc == 0x69)
          Kw = ImmSize == 2 ? "word " : "dword ";
        Out.push_back(Kw + hex(U));
        continue;
      }
      Out.push_back(O);
    }
  }

  // Shifts and rotates by one print the implicit 1.
  if (Map == X86II::OB && Legacy && (Opc == 0xD0 || Opc == 0xD1) &&
      Out.size() == 1)
    Out.push_back("1");

  rewriteX87(Mn, Out);

  // XCHG with memory: NDISASM puts the register first.
  if (Mn == "xchg" && Out.size() == 2 && StringRef(Out[0]).contains('['))
    std::swap(Out[0], Out[1]);

  // Prefix words, in NDISASM's order: xacquire/xrelease, lock, rep,
  // segment, o16/o32, a16/a32.
  bool RepAbsorbed = OpPrefix == X86II::XS || OpPrefix == X86II::XD;
  bool ImplicitLock =
      Mn == "xchg" && Out.size() == 2 &&
      (StringRef(Out[0]).contains('[') || StringRef(Out[1]).contains('['));
  bool Hle = (R.RepF3 || R.RepF2) && !RepAbsorbed && (R.Lock || ImplicitLock);
  if (Hle)
    AddPrefix(R.RepF3 ? "xrelease" : "xacquire");
  if (R.Lock)
    AddPrefix("lock");
  if (!Hle && R.RepF3 && !RepAbsorbed)
    AddPrefix(StringOp && (StringRef(Mn).starts_with("cmps") ||
                           StringRef(Mn).starts_with("scas"))
                  ? "repe"
                  : "rep");
  else if (!Hle && R.RepF2 && !RepAbsorbed)
    AddPrefix("repne");
  bool SegUsed = !StringOp && MemNo >= 0;
  for (const std::string &O : Out)
    if (StringRef(O).contains('['))
      SegUsed = true;
  if (R.Seg >= 0 && !SegUsed)
    AddPrefix(SegNames[R.Seg]);
  bool OpSizeUsed = OpPrefix == X86II::PD ||
                    (Bits != 16 && OpSize == X86II::OpSize16) ||
                    (Bits == 16 && OpSize == X86II::OpSize32);
  if (Map == X86II::OB && Legacy && Opc == 0x6A)
    OpSizeUsed = false;
  // Address-size override: LOOPcc names its counter register, INVLPGA
  // its implicit operands; JCXZ-style mnemonics already encode it.
  auto CounterReg = [&](StringRef E, StringRef R64) -> std::string {
    return R.AddrSize == 16   ? ("" + E.drop_front()).str()
           : R.AddrSize == 32 ? E.str()
                              : R64.str();
  };
  bool AddrUsed = false;
  for (const std::string &O : Out)
    if (StringRef(O).contains('['))
      AddrUsed = true;
  if (Legacy && Map == X86II::OB && Opc >= 0xE0 && Opc <= 0xE3)
    AddrUsed = true;
  if (Legacy && Map == X86II::OB && Opc >= 0xE0 && Opc <= 0xE2 && R.Ad67)
    Out.push_back(CounterReg("ecx", "rcx"));
  if (Mn == "invlpga" && Out.empty()) {
    Out = {CounterReg("eax", "rax"), "ecx"};
    AddrUsed = true;
  }
  if (Mn == "umonitor" || Mn == "movdir64b" || Mn == "enqcmd" ||
      Mn == "enqcmds")
    AddrUsed = true;

  // RET/RETF with an operand-size prefix name the size in the mnemonic.
  if (R.Op66 && Legacy && Map == X86II::OB &&
      (Opc == 0xC2 || Opc == 0xC3 || Opc == 0xCA || Opc == 0xCB)) {
    bool Far = Opc == 0xCA || Opc == 0xCB;
    if (Bits == 16)
      Mn = Far ? "retfd" : "retd";
    else
      Mn = Far ? "retfw" : (Opc == 0xC2 ? "retnw" : "retw");
    OpSizeUsed = true;
  }
  // NOP and PAUSE with a size prefix.
  if (Legacy && Map == X86II::OB && Opc == 0x90 && Out.empty() &&
      (Mn == "nop" || Mn == "pause")) {
    bool W = Bits == 64 && (R.Rex & 8);
    if (Mn == "pause" && (W || R.Op66)) {
      AddPrefix(W ? "o64" : (Bits == 16 ? "o32" : "o16"));
      OpSizeUsed = true;
    } else if (W) {
      Mn = "xchg";
      Out = {"rax", "rax"};
    } else if (Mn == "nop" && R.Ad67 && !R.Op66) {
      // Any other prefix stops NDISASM from seeing this as NOP.
      Mn = "xchg";
      Out = {Bits == 16 ? "ax" : "eax", Bits == 16 ? "ax" : "eax"};
      AddrUsed = true;
    }
  }
  // 66 90 is the operand-size form of XCHG with the accumulator.
  if (R.Op66 && !OpSizeUsed && Legacy && Mn == "nop" && Out.empty() &&
      Map == X86II::OB && Opc == 0x90 && !R.RepF3) {
    Mn = "xchg";
    Out = {Bits == 16 ? "eax" : "ax", Bits == 16 ? "eax" : "ax"};
    OpSizeUsed = true;
    AddrUsed = true;
  }
  if (R.Op66 && !OpSizeUsed && Legacy)
    AddPrefix(Bits == 16 ? "o32" : "o16");
  if (R.Ad67 && !AddrUsed && Legacy)
    AddPrefix(Bits == 32 ? "a16" : "a32");

  std::string Result = Prefix + Mn;
  for (size_t I = 0; I < Out.size(); ++I) {
    Result += I == 0 ? " " : ",";
    Result += Out[I];
  }
  return Result;
}
