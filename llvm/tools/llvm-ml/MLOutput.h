//===-- MLOutput.h - llvm-ml object post-processing and listings -*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Helpers for the ml options that work on the assembled COFF object: listing
// files (/Fl), preprocessed output (/EP), external name truncation (/H), OMF
// output (/omf) and .COM images (/AT).
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_ML_MLOUTPUT_H
#define LLVM_TOOLS_LLVM_ML_MLOUTPUT_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/MC/MCParser/MCAsmParser.h"
#include <cstdint>
#include <string>
#include <vector>

namespace llvm {
class SourceMgr;
class raw_ostream;

namespace ml {

struct CoffReloc {
  uint32_t Offset = 0;
  uint32_t Symbol = 0;
  uint16_t Type = 0;
};

struct CoffSection {
  std::string Name;
  uint32_t Characteristics = 0;
  uint32_t Size = 0;
  std::vector<uint8_t> Data; // empty for uninitialized data
  std::vector<CoffReloc> Relocs;
  bool isBss() const;
  unsigned alignment() const;
};

struct CoffSymbol {
  std::string Name;
  uint32_t Value = 0;
  int16_t Section = 0; // 1-based; 0 undefined, -1 absolute, -2 debug
  uint16_t Type = 0;
  uint8_t StorageClass = 0;
  uint8_t NumAux = 0;
  bool IsAux = false; // an auxiliary record slot
};

struct CoffObject {
  uint16_t Machine = 0;
  std::vector<CoffSection> Sections;
  std::vector<CoffSymbol> Symbols; // indexed by raw symbol table index
  bool parse(ArrayRef<char> Bytes, std::string &Err);
  bool is64Bit() const { return Machine == 0x8664; }
};

/// /H: shorten external and public names longer than MaxLen.
bool truncateExternalNames(SmallVectorImpl<char> &Obj, unsigned MaxLen,
                           std::string &Err);

/// /omf: convert a 32-bit COFF object to an Intel OMF object.
bool convertToOMF(const CoffObject &Obj, StringRef ModuleName,
                  SmallVectorImpl<char> &Out, std::string &Err);

/// /AT: link a tiny-model object (code starting with ORG 100h) into a .COM
/// image.
bool writeComImage(const CoffObject &Obj, SmallVectorImpl<char> &Out,
                   std::string &Err);

struct ListingOptions {
  std::string Title;
  std::string Subtitle;
  std::string Date;
  unsigned PageLength = 0; // 0: no page breaks
  unsigned Width = 0;      // 0: no truncation
  bool Symbols = true;     // not /Sn
  bool FalseConditionals = false; // /Sx
  bool Generated = false;         // /Sg
  bool AllMacros = false;         // /Sa
};

/// /Fl: write a listing from the statements recorded during assembly and the
/// object produced with listing markers.
void writeListing(raw_ostream &OS, const ListingOptions &Opts,
                  const SourceMgr &SrcMgr,
                  const std::vector<MasmListingRecord> &Records,
                  const CoffObject &Obj);

/// /EP: write the preprocessed source.
void writePreprocessed(raw_ostream &OS,
                       const std::vector<MasmListingRecord> &Records);

} // namespace ml
} // namespace llvm

#endif
