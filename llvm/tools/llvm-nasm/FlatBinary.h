//===- FlatBinary.h - NASM flat binary output -------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_NASM_FLATBINARY_H
#define LLVM_TOOLS_LLVM_NASM_FLATBINARY_H

#include "llvm/ADT/StringRef.h"
#include "llvm/Support/raw_ostream.h"
#include <string>

namespace llvm {
namespace nasm {

struct FlatBinaryOptions {
  /// "bin", "ith" or "srec".
  std::string Format;
  /// The names printed in the map file.
  std::string InputName, OutputName;
  /// Prefix of the messages, e.g. "nasm".
  std::string ProgName;
};

/// Lays out the sections of an ELF64 object assembled in NASM's flat binary
/// mode (described by its ".nasm.bin" section), applies its relocations and
/// writes the image to \p Out as NASM's bin, ith or srec format does. Writes
/// the map files the source asked for. Returns false after reporting an
/// error to \p Err.
bool writeFlatBinary(StringRef Object, const FlatBinaryOptions &Opts,
                     raw_ostream &Out, raw_ostream &Err);

} // namespace nasm
} // namespace llvm

#endif
