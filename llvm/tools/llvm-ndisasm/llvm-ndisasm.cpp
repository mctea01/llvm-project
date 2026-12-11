//===- llvm-ndisasm.cpp - NDISASM-compatible disassembler -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Disassembles a flat binary file the way NDISASM does: one line per
// instruction with the offset, the bytes (8 per line, longer instructions
// continue on "-" lines) and the instruction in NASM syntax. Supports
// NDISASM's options: -b 16/32/64 (-u, -uu), -o origin, -e header skip,
// -s sync points, -k skip ranges, -a/-i automatic sync at branch targets
// and -p vendor.
//
//===----------------------------------------------------------------------===//

#include "NasmInstFormatter.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/MC/MCAsmInfo.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCDisassembler/MCDisassembler.h"
#include "llvm/MC/MCInst.h"
#include "llvm/MC/MCInstPrinter.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCTargetOptions.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/VersionTuple.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
#include <map>
#include <memory>

using namespace llvm;

extern "C" void LLVMInitializeX86TargetInfo();
extern "C" void LLVMInitializeX86TargetMC();
extern "C" void LLVMInitializeX86Disassembler();

static const char Help[] =
    "usage: %s [-a] [-i] [-h] [-r] [-u] [-b bits] [-o origin] [-s sync...]\n"
    "               [-e bytes] [-k start,bytes] [-p vendor] file\n"
    "   -a or -i activates auto (intelligent) sync\n"
    "   -u same as -b 32\n"
    "   -b 16, -b 32 or -b 64 sets the processor mode\n"
    "   -h displays this text\n"
    "   -r or -v displays the version number\n"
    "   -e skips <bytes> bytes of header\n"
    "   -k avoids disassembling <bytes> bytes from position <start>\n"
    "   -p selects the preferred vendor instruction set (intel, amd, cyrix, "
    "idt)\n";

static constexpr unsigned InsnMax = 32; // Longest decode window NDISASM uses.
static constexpr unsigned BytesPerLine = 8;

/// NASM number syntax: 0x/0h/$ hex, trailing h/x hex, trailing q/o octal,
/// trailing b/y binary, trailing d or plain decimal, 0q/0o/0b/0y/0d prefixes.
static bool readNum(StringRef S, uint64_t &V) {
  std::string T;
  for (char C : S.trim())
    if (C != '_')
      T += toLower(C);
  StringRef N = T;
  bool Neg = N.consume_front("-");
  unsigned Radix = 10;
  if (N.consume_front("0x") || N.consume_front("0h") || N.consume_front("$"))
    Radix = 16;
  else if (N.consume_front("0q") || N.consume_front("0o"))
    Radix = 8;
  else if (N.size() > 2 && (N.starts_with("0b") || N.starts_with("0y")) &&
           N.find_first_not_of("01", 2) == StringRef::npos)
    N = N.drop_front(2), Radix = 2;
  else if (N.consume_front("0d"))
    Radix = 10;
  else if (N.consume_back("h") || N.consume_back("x"))
    Radix = 16;
  else if (N.consume_back("q") || N.consume_back("o"))
    Radix = 8;
  else if (N.size() > 1 && (N.ends_with("b") || N.ends_with("y")) &&
           N.drop_back().find_first_not_of("01") == StringRef::npos)
    N = N.drop_back(), Radix = 2;
  else if (N.consume_back("d"))
    Radix = 10;
  if (N.empty() || N.getAsInteger(Radix, V))
    return false;
  if (Neg)
    V = -V;
  return true;
}

namespace {
/// Sync points and skip ranges, ordered by position.
class SyncPoints {
  std::multimap<uint64_t, uint32_t> Points;

public:
  void add(uint64_t Pos, uint32_t Len) { Points.emplace(Pos, Len); }
  /// Drop every point already passed and return the next one.
  bool next(uint64_t Offset, uint64_t &Pos, uint32_t &Len) {
    while (!Points.empty()) {
      auto It = Points.begin();
      if (It->first + It->second <= Offset ||
          (It->first < Offset && It->second == 0)) {
        Points.erase(It);
        continue;
      }
      Pos = It->first;
      Len = It->second;
      return true;
    }
    return false;
  }
};
} // namespace

int main(int argc, char **argv) {
  InitLLVM X(argc, argv);
  const char *Prog = argv[0];
  StringRef ProgName = sys::path::filename(Prog);
  std::string HelpText;
  {
    raw_string_ostream HS(HelpText);
    HS << format(Help, ProgName.str().c_str());
  }

  SyncPoints Sync;
  uint64_t Origin = 0, InitSkip = 0;
  bool AutoSync = false;
  unsigned Bits = 16;
  const char *FileName = nullptr;

  for (int I = 1; I < argc; ++I) {
    const char *A = argv[I];
    if (A[0] != '-' || !A[1]) {
      if (FileName) {
        errs() << ProgName << ": more than one filename specified\n";
        return 1;
      }
      FileName = A;
      continue;
    }
    const char *P = A + 1;
    while (*P) {
      char Opt = toLower(*P);
      auto TakeArg = [&](const char *&V) -> bool {
        if (P[1]) {
          V = P + 1;
        } else if (I + 1 < argc) {
          V = argv[++I];
        } else {
          errs() << ProgName << ": `-" << *P << "' requires an argument\n";
          return false;
        }
        return true;
      };
      const char *V = nullptr;
      uint64_t N = 0;
      switch (Opt) {
      case 'a':
      case 'i':
        AutoSync = true;
        ++P;
        continue;
      case 'h':
        errs() << HelpText;
        return 0;
      case 'r':
      case 'v':
        errs() << "NDISASM-compatible llvm-ndisasm, LLVM version "
               << LLVM_VERSION_STRING << "\n";
        return 0;
      case 'u':
        if (Bits < 64)
          Bits <<= 1;
        ++P;
        continue;
      case 'b': {
        if (!TakeArg(V))
          return 1;
        StringRef S(V);
        unsigned B = 0;
        if (S.getAsInteger(10, B) || (B != 16 && B != 32 && B != 64))
          errs() << ProgName << ": argument to `-b' should be 16, 32 or 64\n";
        else
          Bits = B;
        break;
      }
      case 'o':
        if (!TakeArg(V))
          return 1;
        if (!readNum(V, Origin)) {
          errs() << ProgName << ": `-o' requires a numeric argument\n";
          return 1;
        }
        break;
      case 's':
        if (!TakeArg(V))
          return 1;
        if (!readNum(V, N)) {
          errs() << ProgName << ": `-s' requires a numeric argument\n";
          return 1;
        }
        Sync.add(N, 0);
        break;
      case 'e':
        if (!TakeArg(V))
          return 1;
        if (!readNum(V, InitSkip)) {
          errs() << ProgName << ": `-e' requires a numeric argument\n";
          return 1;
        }
        break;
      case 'k': {
        if (!TakeArg(V))
          return 1;
        auto [Start, Count] = StringRef(V).split(',');
        if (Count.data() == nullptr || !StringRef(V).contains(',')) {
          errs() << ProgName
                 << ": `-k' requires two numbers separated by a comma\n";
          return 1;
        }
        uint64_t L = 0;
        if (!readNum(Start, N) || !readNum(Count, L)) {
          errs() << ProgName << ": `-k' requires numeric arguments\n";
          return 1;
        }
        Sync.add(N, (uint32_t)L);
        break;
      }
      case 'p': {
        if (!TakeArg(V))
          return 1;
        StringRef S(V);
        // LLVM decodes every vendor's opcodes at once; the choice is
        // accepted for compatibility.
        if (S != "intel" && S != "amd" && S != "cyrix" && S != "idt" &&
            S != "centaur" && S != "winchip") {
          errs() << ProgName << ": unknown vendor `" << S
                 << "' specified with `-p'\n";
          return 1;
        }
        break;
      }
      default:
        errs() << ProgName << ": unrecognised option `-" << *P << "'\n";
        return 1;
      }
      break; // Options with an argument end this word.
    }
  }

  if (!FileName) {
    errs() << HelpText;
    return 0;
  }

  auto BufOrErr =
      MemoryBuffer::getFileOrSTDIN(FileName, /*IsText=*/false,
                                   /*RequiresNullTerminator=*/false);
  if (std::error_code EC = BufOrErr.getError()) {
    errs() << ProgName << ": unable to open `" << FileName
           << "': " << EC.message() << "\n";
    return 1;
  }
  ArrayRef<uint8_t> Data(
      reinterpret_cast<const uint8_t *>((*BufOrErr)->getBufferStart()),
      (*BufOrErr)->getBufferSize());

  LLVMInitializeX86TargetInfo();
  LLVMInitializeX86TargetMC();
  LLVMInitializeX86Disassembler();

  Triple TT(Bits == 64 ? "x86_64-unknown-unknown" : "i386-unknown-unknown");
  std::string Err;
  const Target *T = TargetRegistry::lookupTarget(TT, Err);
  if (!T) {
    errs() << ProgName << ": " << Err << "\n";
    return 1;
  }
  std::unique_ptr<MCRegisterInfo> MRI(T->createMCRegInfo(TT));
  MCTargetOptions MCOptions;
  std::unique_ptr<MCAsmInfo> MAI(T->createMCAsmInfo(*MRI, TT, MCOptions));
  std::unique_ptr<MCInstrInfo> MII(T->createMCInstrInfo());
  std::string Features = Bits == 64   ? "+64bit-mode"
                         : Bits == 32 ? "+32bit-mode"
                                      : "+16bit-mode";
  std::unique_ptr<MCSubtargetInfo> STI(
      T->createMCSubtargetInfo(TT, "", Features));
  if (!MRI || !MAI || !MII || !STI) {
    errs() << ProgName << ": unable to set up the X86 target\n";
    return 1;
  }
  MCContext Ctx(TT, *MAI, *MRI, *STI);
  std::unique_ptr<MCDisassembler> DisAsm(T->createMCDisassembler(*STI, Ctx));
  std::unique_ptr<MCInstPrinter> IP(
      T->createMCInstPrinter(TT, /*Intel=*/1, *MAI, *MII, *MRI));
  if (!DisAsm || !IP) {
    errs() << ProgName << ": unable to set up the X86 disassembler\n";
    return 1;
  }
  IP->setPrintImmHex(true);
  NasmInstFormatter Fmt(*MII, *IP, *STI, Bits);

  auto Emit = [&](uint64_t Offset, ArrayRef<uint8_t> Bytes,
                  const std::string &Text) {
    std::string Line;
    raw_string_ostream LS(Line);
    LS << format("%08llX  ", (unsigned long long)Offset);
    size_t I = 0;
    for (; I < Bytes.size() && I < BytesPerLine; ++I)
      LS << format("%02X", Bytes[I]);
    LS.indent((BytesPerLine + 1 - I) * 2) << Text << "\n";
    while (I < Bytes.size()) {
      LS << "         -";
      for (size_t J = 0; I < Bytes.size() && J < BytesPerLine; ++I, ++J)
        LS << format("%02X", Bytes[I]);
      LS << "\n";
    }
    outs() << Line;
  };

  // FWAIT followed by one of these is printed as the waiting form.
  static const std::map<StringRef, StringRef> WaitForms = {
      {"fninit", "finit"}, {"fnclex", "fclex"},   {"fnstsw", "fstsw"},
      {"fnstcw", "fstcw"}, {"fnstenv", "fstenv"}, {"fnsave", "fsave"},
      {"fndisi", "fdisi"}, {"fneni", "feni"},     {"fnsetpm", "fsetpm"}};

  uint64_t Offset = Origin;
  size_t Pos = std::min<uint64_t>(InitSkip, Data.size());
  uint64_t NextSync = 0;
  uint32_t SyncLen = 0;
  bool HaveSync = Sync.next(Offset, NextSync, SyncLen);

  auto Decode = [&](MCInst &MI, uint64_t &Size, size_t At, uint64_t Avail,
                    uint64_t Addr) {
    ArrayRef<uint8_t> Win =
        Data.slice(At, std::min<uint64_t>(std::min<uint64_t>(Avail, InsnMax),
                                          Data.size() - At));
    MCDisassembler::DecodeStatus S =
        DisAsm->getInstruction(MI, Size, Win, Addr, nulls());
    return S == MCDisassembler::Success && Size > 0 && Size <= Avail;
  };

  while (Pos < Data.size()) {
    if (HaveSync && Offset >= NextSync) {
      // A skip range starting here (or one -e/-o left us inside of).
      uint64_t Skip =
          NextSync + SyncLen > Offset ? NextSync + SyncLen - Offset : 0;
      if (Skip) {
        outs() << format("%08llX  skipping 0x%llX bytes\n",
                         (unsigned long long)Offset, (unsigned long long)Skip);
        Offset += Skip;
        Pos += Skip;
      }
      HaveSync = Sync.next(Offset, NextSync, SyncLen);
      continue;
    }
    uint64_t Avail = Data.size() - Pos;
    if (HaveSync && NextSync - Offset < Avail)
      Avail = NextSync - Offset;

    MCInst MI;
    uint64_t Size = 0;
    std::string Text;
    SmallVector<uint64_t, 2> Targets;
    if (Decode(MI, Size, Pos, Avail, Offset)) {
      // LLVM can return a prefix as an instruction of its own; ndisasm
      // prints it in front of the instruction it applies to.
      if (Size == 1 && Avail > 1 &&
          StringRef(MII->getName(MI.getOpcode())).ends_with("_PREFIX") &&
          !(Bits == 64 && (Data[Pos] & 0xF0) == 0x40)) {
        // Skip over any further lone prefixes to the instruction they
        // all apply to; keep the single prefix if there is none.
        uint64_t Skip = 1;
        while (Skip < Avail && Skip < InsnMax) {
          MCInst Next;
          uint64_t NSize = 0;
          if (!Decode(Next, NSize, Pos + Skip, Avail - Skip, Offset + Skip) ||
              Skip + NSize > InsnMax)
            break;
          if (StringRef(MII->getName(Next.getOpcode())).ends_with("_PREFIX") &&
              NSize == 1) {
            ++Skip;
            continue;
          }
          MI = Next;
          Size = Skip + NSize;
          break;
        }
      }
      Text = Fmt.format(MI, Data.slice(Pos, Size), Offset, Targets);
      // Merge FWAIT with the no-wait x87 control instruction after it.
      if (Text == "wait" && Size == 1 && Avail > 1) {
        MCInst Next;
        uint64_t NSize = 0;
        if (Decode(Next, NSize, Pos + 1, Avail - 1, Offset + 1)) {
          SmallVector<uint64_t, 2> NT;
          std::string NText =
              Fmt.format(Next, Data.slice(Pos + 1, NSize), Offset + 1, NT);
          StringRef Mn =
              StringRef(NText).take_until([](char C) { return C == ' '; });
          auto It = WaitForms.find(Mn);
          if (It != WaitForms.end()) {
            Text = (It->second + StringRef(NText).drop_front(Mn.size())).str();
            Size += NSize;
          }
        }
      }
    } else {
      Size = 1;
      Text = NasmInstFormatter::formatByte(Data[Pos], Bits);
    }
    if (AutoSync)
      for (uint64_t Tgt : Targets)
        if (Tgt > Offset + Size)
          Sync.add(Tgt, 0);
    Emit(Offset, Data.slice(Pos, Size), Text);
    Pos += Size;
    Offset += Size;
    if (AutoSync && !Targets.empty())
      HaveSync = Sync.next(Offset, NextSync, SyncLen);
  }
  return 0;
}
