//===- NasmInstFormatter.h - NDISASM-style instruction text -----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Turns a decoded X86 MCInst into the text NDISASM prints for it: NASM
// syntax, no spaces after commas, hexadecimal numbers, absolute branch
// targets and NDISASM's choice of size keywords.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_NDISASM_NASMINSTFORMATTER_H
#define LLVM_TOOLS_LLVM_NDISASM_NASMINSTFORMATTER_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include <cstdint>
#include <string>

namespace llvm {
class MCInst;
class MCInstPrinter;
class MCInstrInfo;
class MCSubtargetInfo;

class NasmInstFormatter {
public:
  NasmInstFormatter(const MCInstrInfo &MII, MCInstPrinter &IntelPrinter,
                    const MCSubtargetInfo &STI, unsigned Bits)
      : MII(MII), IP(IntelPrinter), STI(STI), Bits(Bits) {}

  /// Format \p MI, decoded from \p Bytes at \p Address. Relative targets
  /// (branches and RIP-relative operands) are appended to \p Targets.
  std::string format(const MCInst &MI, ArrayRef<uint8_t> Bytes,
                     uint64_t Address, SmallVectorImpl<uint64_t> &Targets);

  /// The text NDISASM prints for a byte it cannot decode as part of an
  /// instruction: a lone prefix name or "db 0xNN".
  static std::string formatByte(uint8_t Byte, unsigned Bits);

private:
  const MCInstrInfo &MII;
  MCInstPrinter &IP;
  const MCSubtargetInfo &STI;
  unsigned Bits;
};

} // namespace llvm

#endif
