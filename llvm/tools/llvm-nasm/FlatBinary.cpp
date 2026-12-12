//===- FlatBinary.cpp - NASM flat binary output ---------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// NASM's bin, ith and srec formats. The NASM parser assembles a flat binary
// source into an ELF64 object, one ELF section per bin section, and records
// the bin sections' attributes, the origin and the map requests in the
// object's ".nasm.bin" section. This file lays the sections out with the
// rules of NASM's output/outbin.c (the same steps, order and messages),
// resolves the relocations against the section addresses and writes the
// image and the map file.
//
//===----------------------------------------------------------------------===//

#include "FlatBinary.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/Object/ELFObjectFile.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include <algorithm>
#include <map>
#include <memory>
#include <vector>

using namespace llvm;
using namespace llvm::object;
using namespace llvm::nasm;

namespace {

// The flags written by the parser (NasmParser::BinFlags).
enum : unsigned {
  START_DEFINED = 1,
  VSTART_DEFINED = 2,
  ALIGN_DEFINED = 4,
  VALIGN_DEFINED = 8,
  FOLLOWS_DEFINED = 16,
  VFOLLOWS_DEFINED = 32,
  TYPE_DEFINED = 64,
  TYPE_PROGBITS = 128,
  TYPE_NOBITS = 256,
};

struct Label {
  std::string Name;
  uint64_t Offset;
};

struct Section {
  std::string Name;
  unsigned Flags = 0;
  uint64_t Start = 0, VStart = 0, Align = 0, VAlign = 0, Length = 0;
  std::string Follows, VFollows;
  Section *Next = nullptr;
  // The section created before this one (NULL for .text and .bss).
  Section *Prev = nullptr;
  std::vector<uint8_t> Contents;
  std::vector<Label> Labels;
  // A field of Size bytes at Offset that receives Value plus the address of
  // Ref (its start or vstart), less the field's own address if PCRel.
  struct Reloc {
    uint64_t Offset;
    unsigned Size;
    bool PCRel;
    Section *Ref;
    bool RefStart;
    uint64_t Value;
  };
  std::vector<Reloc> Relocs;
};

class FlatBinary {
  const FlatBinaryOptions &Opts;
  raw_ostream &Err;
  std::vector<std::unique_ptr<Section>> Owned;
  Section *Sections = nullptr;
  bool OriginDefined = false;
  uint64_t Origin = 0;
  std::vector<std::string> Maps;
  std::vector<std::string> Externs;
  std::vector<Label> NoSegLabels;
  bool HadError = false;

public:
  FlatBinary(const FlatBinaryOptions &Opts, raw_ostream &Err)
      : Opts(Opts), Err(Err) {}
  bool run(StringRef Object, raw_ostream &Out);

private:
  // NASM reports layout problems against the input file, with no line.
  StringRef where() const {
    return Opts.InputName.empty() ? StringRef(Opts.ProgName)
                                  : StringRef(Opts.InputName);
  }
  bool fatal(const Twine &Msg) {
    Err << where() << ": fatal: " << Msg << '\n';
    return false;
  }
  void error(const Twine &Msg) {
    Err << where() << ": error: " << Msg << '\n';
    HadError = true;
  }
  void warning(const Twine &Msg) {
    Err << where() << ": warning: " << Msg << '\n';
  }
  Section *find(StringRef Name) {
    for (auto &S : Owned)
      if (S->Name == Name)
        return S.get();
    return nullptr;
  }
  bool readDescription(StringRef Text);
  bool readObject(const ELF64LEObjectFile &Obj);
  bool layout();
  void writeBin(raw_ostream &OS);
  void writeIth(raw_ostream &OS);
  void writeSrec(raw_ostream &OS);
  void writeMap();
  void writeMap(raw_ostream &OS, unsigned Control);
};

// The largest flat binary file llvm-nasm writes.
static constexpr uint64_t MaxBinSize = uint64_t(1) << 40;

// The zeros written before a section that starts at Start when the file has
// reached Addr. As in NASM, a section placed below Addr, such as one at
// "start=-1", follows on with no gap.
static uint64_t binGap(uint64_t Start, uint64_t Addr) {
  return int64_t(Start - Addr) > 0 ? Start - Addr : 0;
}

static uint64_t alignUp(uint64_t V, uint64_t A) {
  return (V + A - 1) & ~(A - 1);
}

bool FlatBinary::readDescription(StringRef Text) {
  Section *Last = nullptr;
  SmallVector<StringRef, 0> Lines;
  Text.split(Lines, '\n', -1, false);
  for (StringRef L : Lines) {
    SmallVector<StringRef, 9> F;
    L.split(F, '\t');
    if (F[0] == "org" && F.size() == 2) {
      OriginDefined = true;
      F[1].getAsInteger(10, Origin);
    } else if (F[0] == "section" && F.size() == 9) {
      auto S = std::make_unique<Section>();
      S->Name = F[1].str();
      F[2].getAsInteger(10, S->Flags);
      F[3].getAsInteger(10, S->Start);
      F[4].getAsInteger(10, S->VStart);
      F[5].getAsInteger(10, S->Align);
      F[6].getAsInteger(10, S->VAlign);
      S->Follows = F[7].str();
      S->VFollows = F[8].str();
      S->Prev = Last;
      if (S->Name == ".bss")
        S->Prev = nullptr;
      if (Last)
        Last->Next = S.get();
      else
        Sections = S.get();
      Last = S.get();
      Owned.push_back(std::move(S));
    } else if (F[0] == "map" && F.size() == 2) {
      Maps.push_back(F[1].str());
    } else if (F[0] == "extern" && F.size() == 2) {
      Externs.push_back(F[1].str());
    } else {
      return false;
    }
  }
  return Sections != nullptr;
}

bool FlatBinary::readObject(const ELF64LEObjectFile &Obj) {
  std::map<uint64_t, Section *> ByIndex;
  for (const SectionRef &Sec : Obj.sections()) {
    Expected<StringRef> Name = Sec.getName();
    if (!Name) {
      consumeError(Name.takeError());
      continue;
    }
    Section *S = find(*Name);
    if (!S)
      continue;
    ByIndex[Sec.getIndex()] = S;
    S->Length = Sec.getSize();
    if (!Sec.isBSS()) {
      Expected<StringRef> C = Sec.getContents();
      if (!C) {
        consumeError(C.takeError());
        return false;
      }
      S->Contents.assign(C->begin(), C->end());
    }
    // NASM writes nothing for a nobits section, whatever it holds.
    if (S->Flags & TYPE_NOBITS)
      S->Contents.clear();
  }

  // The labels, for the map file.
  for (const ELFSymbolRef Sym : Obj.symbols()) {
    uint8_t Type = Sym.getELFType();
    if (Type == ELF::STT_SECTION || Type == ELF::STT_FILE)
      continue;
    Expected<StringRef> Name = Sym.getName();
    Expected<uint32_t> Flags = Sym.getFlags();
    Expected<uint64_t> Value = Sym.getValue();
    Expected<section_iterator> SI = Sym.getSection();
    if (!Name || !Flags || !Value || !SI) {
      consumeError(Name.takeError());
      consumeError(Flags.takeError());
      consumeError(Value.takeError());
      consumeError(SI.takeError());
      continue;
    }
    if (Name->empty() || (*Flags & SymbolRef::SF_Undefined))
      continue;
    if (*Flags & SymbolRef::SF_Absolute) {
      NoSegLabels.push_back({Name->str(), *Value});
      continue;
    }
    if (*SI == Obj.section_end())
      continue;
    auto It = ByIndex.find((*SI)->getIndex());
    if (It != ByIndex.end())
      It->second->Labels.push_back({Name->str(), *Value});
  }
  for (auto &S : Owned)
    llvm::stable_sort(S->Labels, [](const Label &A, const Label &B) {
      return A.Offset < B.Offset;
    });

  // The relocations, resolved against the section addresses.
  for (const SectionRef &RelSec : Obj.sections()) {
    Expected<section_iterator> Target = RelSec.getRelocatedSection();
    if (!Target) {
      consumeError(Target.takeError());
      continue;
    }
    if (*Target == Obj.section_end())
      continue;
    auto TIt = ByIndex.find((*Target)->getIndex());
    if (TIt == ByIndex.end())
      continue;
    Section *T = TIt->second;
    for (const RelocationRef &R : RelSec.relocations()) {
      ELFRelocationRef ER(R);
      int64_t Addend = 0;
      if (Expected<int64_t> A = ER.getAddend())
        Addend = *A;
      else
        consumeError(A.takeError());
      uint64_t Offset = R.getOffset();
      unsigned Size = 0;
      bool PCRel = false;
      switch (R.getType()) {
      case ELF::R_X86_64_8:
        Size = 1;
        break;
      case ELF::R_X86_64_16:
        Size = 2;
        break;
      case ELF::R_X86_64_32:
      case ELF::R_X86_64_32S:
        Size = 4;
        break;
      case ELF::R_X86_64_64:
        Size = 8;
        break;
      case ELF::R_X86_64_PC8:
        Size = 1;
        PCRel = true;
        break;
      case ELF::R_X86_64_PC16:
        Size = 2;
        PCRel = true;
        break;
      case ELF::R_X86_64_PC32:
        Size = 4;
        PCRel = true;
        break;
      case ELF::R_X86_64_PC64:
        Size = 8;
        PCRel = true;
        break;
      default:
        error("unsupported relocation in section " + T->Name);
        continue;
      }
      symbol_iterator SymI = R.getSymbol();
      if (SymI == Obj.symbol_end()) {
        // An absolute address, as the target of "jmp 0x10": NASM takes a
        // number as an address, whatever the origin.
        if (Offset + Size <= T->Contents.size())
          T->Relocs.push_back(
              {Offset, Size, PCRel, nullptr, false, uint64_t(Addend)});
        continue;
      }
      ELFSymbolRef Sym(*SymI);
      Expected<StringRef> Name = Sym.getName();
      Expected<uint32_t> Flags = Sym.getFlags();
      Expected<uint64_t> Value = Sym.getValue();
      Expected<section_iterator> SI = Sym.getSection();
      if (!Name || !Flags || !Value || !SI) {
        consumeError(Name.takeError());
        consumeError(Flags.takeError());
        consumeError(Value.takeError());
        consumeError(SI.takeError());
        error("unreadable relocation in section " + T->Name);
        continue;
      }
      // The reference: a section (its vstart, or its start through
      // section.NAME.start) plus an offset, or an absolute value.
      Section *Ref = nullptr;
      bool RefStart = false;
      uint64_t S = *Value;
      if (*Flags & SymbolRef::SF_Undefined) {
        StringRef N = *Name;
        if (N.consume_front("section.")) {
          if (N.consume_back(".vstart"))
            Ref = find(N);
          else if (N.consume_back(".start")) {
            Ref = find(N);
            RefStart = true;
          }
        }
        if (!Ref) {
          if (is_contained(Externs, *Name))
            error("binary output format does not support external "
                  "references (`" +
                  *Name + "')");
          else
            error("symbol `" + *Name + "' not defined");
          continue;
        }
        S = 0;
      } else if (!(*Flags & SymbolRef::SF_Absolute)) {
        auto It = *SI == Obj.section_end() ? ByIndex.end()
                                           : ByIndex.find((*SI)->getIndex());
        if (It == ByIndex.end()) {
          error("reference to `" + *Name + "' in an unknown section");
          continue;
        }
        Ref = It->second;
      }
      if (Offset + Size > T->Contents.size())
        continue; // A nobits section: nothing is written.
      T->Relocs.push_back(
          {Offset, Size, PCRel, Ref, RefStart, S + uint64_t(Addend)});
    }
  }
  return true;
}

// Steps 1 to 5 of outbin.c's bin_cleanup.
bool FlatBinary::layout() {
  Section *G, **GP, *GS = nullptr, **GSP, *S, **SP;
  Section *Nobits = nullptr, **NT;

  // A chain of follows= that comes back to where it started has no layout
  // (NASM 3.02 loops forever on one).
  for (S = Sections; S; S = S->Next) {
    unsigned Steps = 0;
    for (Section *F = S; F && (F->Flags & FOLLOWS_DEFINED);) {
      Section *Next = nullptr;
      for (G = Sections; G && G->Name != F->Follows; G = G->Next)
        ;
      Next = G;
      if (Next == S || ++Steps > Owned.size())
        return fatal("section " + S->Name +
                     " follows itself through a cycle of follows=");
      F = Next;
    }
  }

  // Step 1: Split progbits and nobits sections into separate lists.
  NT = &Nobits;
  for (SP = &Sections->Next, S = Sections->Next; S; S = *SP) {
    if (S->Flags & TYPE_PROGBITS) {
      SP = &S->Next;
      continue;
    }
    if (S->Flags & (START_DEFINED | ALIGN_DEFINED | FOLLOWS_DEFINED)) {
      if (S->Flags & (VSTART_DEFINED | VALIGN_DEFINED | VFOLLOWS_DEFINED))
        return fatal(
            "cannot mix real and virtual attributes in nobits section (" +
            S->Name + ")");
      // Real and virtual attributes mean the same thing for nobits
      // sections.
      if (S->Flags & START_DEFINED) {
        S->VStart = S->Start;
        S->Flags |= VSTART_DEFINED;
      }
      if (S->Flags & ALIGN_DEFINED) {
        S->VAlign = S->Align;
        S->Flags |= VALIGN_DEFINED;
      }
      if (S->Flags & FOLLOWS_DEFINED) {
        S->VFollows = S->Follows;
        S->Flags |= VFOLLOWS_DEFINED;
        S->Flags &= ~FOLLOWS_DEFINED;
      }
    }
    // Every section must have a start address.
    if (S->Flags & VSTART_DEFINED) {
      S->Start = S->VStart;
      S->Flags |= START_DEFINED;
    }
    // Move the section into the nobits list.
    *SP = S->Next;
    S->Next = nullptr;
    *NT = S;
    NT = &S->Next;
  }

  // Step 2: Sort the progbits sections into their output order. Groups
  // begin with a section that has a start address or follows another; the
  // sections after it without either belong to its group.
  for (GP = &Sections, G = Sections; G; G = GS) {
    // Find the next follows group that is out of place (G).
    if (!(G->Flags & FOLLOWS_DEFINED)) {
      while (G->Next) {
        if ((G->Next->Flags & FOLLOWS_DEFINED) && G->Name != G->Next->Follows)
          break;
        G = G->Next;
      }
      if (!G->Next)
        break;
      GP = &G->Next;
      G = G->Next;
    }
    // Find the section that this group follows (S).
    for (SP = &Sections, S = Sections; S && S->Name != G->Follows;
         SP = &S->Next, S = S->Next)
      ;
    if (!S)
      return fatal("section " + G->Name +
                   " follows an invalid or unknown section (" + G->Follows +
                   ")");
    if (S == G)
      return fatal("section " + S->Name + " is self following");
    if (S->Next && (S->Next->Flags & FOLLOWS_DEFINED) &&
        S->Name == S->Next->Follows)
      return fatal("sections " + G->Name + " and " + S->Next->Name +
                   " can't both follow section " + S->Name);
    // Find the end of the current follows group (GS).
    for (GSP = &G->Next, GS = G->Next;
         GS && GS != S && !(GS->Flags & START_DEFINED);
         GSP = &GS->Next, GS = GS->Next) {
      if (GS->Next && (GS->Next->Flags & FOLLOWS_DEFINED) &&
          GS->Name != GS->Next->Follows) {
        GSP = &GS->Next;
        GS = GS->Next;
        break;
      }
    }
    // Re-link the group after its follows section.
    *GSP = S->Next;
    S->Next = G;
    *GP = GS;
  }

  // Link all start groups to their place, sorted by start address.
  for (G = Sections, Sections = nullptr; G; G = GS) {
    for (SP = &Sections, S = Sections; S; SP = &S->Next, S = S->Next)
      if ((S->Flags & START_DEFINED) && G->Start < S->Start)
        break;
    for (GS = G->Next, GSP = &G->Next; GS && !(GS->Flags & START_DEFINED);
         GSP = &GS->Next, GS = GS->Next)
      ;
    *SP = G;
    *GSP = S;
  }

  // Step 3: Compute start addresses for all progbits sections.
  if (OriginDefined) {
    if (Sections->Flags & START_DEFINED) {
      if (Sections->Start < Origin)
        return fatal("section " + Sections->Name +
                     " begins before program origin");
    } else if (Sections->Flags & ALIGN_DEFINED) {
      Sections->Start = alignUp(Origin, Sections->Align);
    } else {
      Sections->Start = Origin;
    }
  } else {
    if (!(Sections->Flags & START_DEFINED))
      Sections->Start = 0;
    Origin = Sections->Start;
  }
  Sections->Flags |= START_DEFINED;

  uint64_t PEnd = Sections->Start;
  GS = nullptr;
  for (G = S = Sections; G; G = G->Next) {
    // Find the next section that could overlap: one with a start address
    // and a length.
    if (G == S)
      for (S = G->Next; S && (S->Length == 0 || !(S->Flags & START_DEFINED));
           S = S->Next)
        ;
    if (!(G->Flags & START_DEFINED)) {
      if (!(G->Flags & ALIGN_DEFINED)) {
        G->Align = 4;
        G->Flags |= ALIGN_DEFINED;
      }
      G->Start = alignUp(PEnd, G->Align);
      G->Flags |= START_DEFINED;
    }
    // A progbits section with a valign but no vstart or vfollows is
    // valigned after the previous progbits section; one without virtual
    // attributes has its vstart at its start.
    if (!(G->Flags & (VSTART_DEFINED | VFOLLOWS_DEFINED))) {
      if (G->Flags & VALIGN_DEFINED)
        G->VStart = alignUp(PEnd, G->VAlign);
      else
        G->VStart = G->Start;
      G->Flags |= VSTART_DEFINED;
    }
    // Ignore zero-length sections.
    if (G->Start < PEnd)
      continue;
    PEnd = G->Start + G->Length;
    if (S) {
      if (S->Start < Origin)
        return fatal("section " + S->Name + " beings before program origin");
      if (G->Start > S->Start)
        return fatal("sections " + (GS ? GS->Name : G->Name) + " ~ " + G->Name +
                     " and " + S->Name + " overlap!");
      if (PEnd > S->Start)
        return fatal("sections " + G->Name + " and " + S->Name + " overlap!");
    }
    GS = G;
  }

  // Step 4: Compute vstart addresses for all sections. The nobits sections
  // go after the progbits sections.
  for (S = Sections; S->Next; S = S->Next)
    ;
  S->Next = Nobits;
  Section *LastProgbits = S;
  unsigned H;
  do {
    H = 0;
    for (G = Sections; G; G = G->Next) {
      if (G->Flags & VSTART_DEFINED)
        continue;
      if (G->Flags & VFOLLOWS_DEFINED) {
        for (S = Sections; S && G->VFollows != S->Name; S = S->Next)
          ;
        if (!S)
          return fatal("section " + G->Name + " vfollows unknown section (" +
                       G->VFollows + ")");
      } else if (G->Prev) {
        for (S = Sections; S && S != G->Prev; S = S->Next)
          ;
      } else {
        // .bss follows the last progbits section.
        S = LastProgbits;
      }
      if (S && (S->Flags & VSTART_DEFINED)) {
        if (!(G->Flags & VALIGN_DEFINED)) {
          G->VAlign = 4;
          G->Flags |= VALIGN_DEFINED;
        }
        G->VStart = alignUp(S->VStart + S->Length, G->VAlign);
        G->Flags |= VSTART_DEFINED;
        ++H;
        if (G->Flags & TYPE_NOBITS)
          G->Start = G->VStart;
      }
    }
  } while (H);

  H = 0;
  for (S = Sections; S; S = S->Next) {
    if (!(S->Flags & VSTART_DEFINED)) {
      error("cannot compute vstart for section " + S->Name);
      ++H;
    }
  }
  if (H)
    return fatal("circular vfollows path detected");

  // Step 5: Apply relocations.
  for (S = Sections; S; S = S->Next) {
    for (const Section::Reloc &R : S->Relocs) {
      uint64_t V = R.Value;
      if (R.Ref)
        V += R.RefStart ? R.Ref->Start : R.Ref->VStart;
      if (R.PCRel)
        V -= S->VStart + R.Offset;
      for (unsigned I = 0; I != R.Size; ++I)
        S->Contents[R.Offset + I] = uint8_t(V >> (8 * I));
    }
  }
  return true;
}

void FlatBinary::writeBin(raw_ostream &OS) {
  uint64_t Addr = Origin;
  for (Section *S = Sections; S; S = S->Next) {
    if (!(S->Flags & TYPE_PROGBITS) || S->Length == 0)
      continue;
    // write_zeros takes an unsigned count: write a gap of 4 GiB or more in
    // parts.
    for (uint64_t Gap = binGap(S->Start, Addr); Gap;) {
      unsigned N = unsigned(std::min<uint64_t>(Gap, 1u << 30));
      OS.write_zeros(N);
      Gap -= N;
    }
    OS.write(reinterpret_cast<const char *>(S->Contents.data()),
             S->Contents.size());
    Addr = S->Start + S->Length;
  }
}

static void writeIthRecord(raw_ostream &OS, unsigned Len, uint16_t Addr,
                           uint8_t Type, const uint8_t *Data) {
  uint8_t Sum = Len + Addr + (Addr >> 8) + Type;
  for (unsigned I = 0; I != Len; ++I)
    Sum += Data[I];
  Sum = -Sum;
  OS << format(":%02X%04X%02X", Len, Addr, Type);
  for (unsigned I = 0; I != Len; ++I)
    OS << format("%02X", Data[I]);
  OS << format("%02X\n", Sum);
}

void FlatBinary::writeIth(raw_ostream &OS) {
  uint64_t HiLBA = 0;
  for (Section *S = Sections; S; S = S->Next) {
    if (!(S->Flags & TYPE_PROGBITS) || S->Length == 0)
      continue;
    uint64_t Addr = S->Start, Length = S->Length, Pos = 0;
    while (Length) {
      uint64_t HiAddr = Addr >> 16;
      if (HiAddr != HiLBA) {
        uint8_t B[2] = {uint8_t(HiAddr >> 8), uint8_t(HiAddr)};
        writeIthRecord(OS, 2, 0, 4, B);
        HiLBA = HiAddr;
      }
      unsigned Chunk = 32 - (Addr & 31);
      if (Length < Chunk)
        Chunk = Length;
      writeIthRecord(OS, Chunk, uint16_t(Addr), 0, &S->Contents[Pos]);
      Addr += Chunk;
      Pos += Chunk;
      Length -= Chunk;
    }
  }
  writeIthRecord(OS, 0, 0, 1, nullptr);
}

static void writeSRecord(raw_ostream &OS, unsigned Len, unsigned ALen,
                         uint32_t Addr, char Type, const uint8_t *Data) {
  if (ALen == 2)
    Addr &= 0xffff;
  else if (ALen == 3)
    Addr &= 0xffffff;
  uint8_t Sum =
      (Len + ALen + 1) + Addr + (Addr >> 8) + (Addr >> 16) + (Addr >> 24);
  for (unsigned I = 0; I != Len; ++I)
    Sum += Data[I];
  Sum = 0xff - Sum;
  OS << 'S' << Type << format("%02X", Len + ALen + 1)
     << format_hex_no_prefix(Addr, ALen * 2, /*Upper=*/true);
  for (unsigned I = 0; I != Len; ++I)
    OS << format("%02X", Data[I]);
  OS << format("%02X\n", Sum);
}

void FlatBinary::writeSrec(raw_ostream &OS) {
  uint64_t MaxAddr = 0;
  for (Section *S = Sections; S; S = S->Next)
    if ((S->Flags & TYPE_PROGBITS) && S->Length &&
        S->Start + S->Length - 1 > MaxAddr)
      MaxAddr = S->Start + S->Length - 1;
  unsigned ALen;
  char DType, EType;
  if (MaxAddr <= 0xffff) {
    ALen = 2;
    DType = '1';
    EType = '9';
  } else if (MaxAddr <= 0xffffff) {
    ALen = 3;
    DType = '2';
    EType = '8';
  } else {
    ALen = 4;
    DType = '3';
    EType = '7';
  }
  writeSRecord(OS, 0, 2, 0, '0', nullptr);
  for (Section *S = Sections; S; S = S->Next) {
    if (!(S->Flags & TYPE_PROGBITS) || S->Length == 0)
      continue;
    uint64_t Addr = S->Start, Length = S->Length, Pos = 0;
    while (Length) {
      unsigned Chunk = 32 - (Addr & 31);
      if (Length < Chunk)
        Chunk = Length;
      writeSRecord(OS, Chunk, ALen, uint32_t(Addr), DType, &S->Contents[Pos]);
      Addr += Chunk;
      Pos += Chunk;
      Length -= Chunk;
    }
  }
  writeSRecord(OS, 0, ALen, 0, EType, nullptr);
}

enum : unsigned {
  MAP_ORIGIN = 1,
  MAP_SUMMARY = 2,
  MAP_SECTIONS = 4,
  MAP_SYMBOLS = 8,
};

// Step 7: the map file. The [map] directives are read as NASM reads them:
// the options accumulate, and the first file name wins.
void FlatBinary::writeMap() {
  if (Maps.empty())
    return;
  unsigned Control = 0;
  std::string File;
  for (StringRef Args : Maps) {
    SmallVector<StringRef, 4> Words;
    SplitString(Args, Words, " \t");
    for (StringRef W : Words) {
      if (W.equals_insensitive("all"))
        Control |= MAP_ORIGIN | MAP_SUMMARY | MAP_SECTIONS | MAP_SYMBOLS;
      else if (W.equals_insensitive("brief"))
        Control |= MAP_ORIGIN | MAP_SUMMARY;
      else if (W.equals_insensitive("sections") ||
               W.equals_insensitive("segments"))
        Control |= MAP_ORIGIN | MAP_SUMMARY | MAP_SECTIONS;
      else if (W.equals_insensitive("symbols"))
        Control |= MAP_SYMBOLS;
      else if (File.empty())
        File = W.str();
      else
        warning("map file already specified");
    }
    if (Control == 0)
      Control = MAP_ORIGIN | MAP_SUMMARY;
  }
  if (File.empty() || File == "stdout" ||
      StringRef(File).equals_insensitive("stdout")) {
    writeMap(outs(), Control);
    return;
  }
  if (StringRef(File).equals_insensitive("stderr")) {
    writeMap(errs(), Control);
    return;
  }
  std::error_code EC;
  raw_fd_ostream OS(File, EC, sys::fs::OF_Text);
  if (EC) {
    error("unable to open map file `" + File + "'");
    return;
  }
  writeMap(OS, Control);
}

static void dashes(raw_ostream &OS, unsigned N) { OS << std::string(N, '-'); }

void FlatBinary::writeMap(raw_ostream &OS, unsigned Control) {
  const char *NotDefined = "not defined";
  OS << "\n- NASM Map file ";
  dashes(OS, 63);
  OS << "\n\nSource file:  " << Opts.InputName
     << "\nOutput file:  " << Opts.OutputName << "\n\n";
  if (Control & MAP_ORIGIN) {
    OS << "-- Program origin ";
    dashes(OS, 61);
    OS << "\n\n" << format("%08llX", (unsigned long long)Origin) << "\n\n";
  }
  auto Hex16 = [](uint64_t V) {
    return format("%16llX", (unsigned long long)V);
  };
  if (Control & MAP_SUMMARY) {
    OS << "-- Sections (summary) ";
    dashes(OS, 57);
    OS << "\n\nVstart            Start             Stop              "
          "Length    Class     Name\n";
    for (Section *S = Sections; S; S = S->Next) {
      OS << Hex16(S->VStart) << "  " << Hex16(S->Start) << "  "
         << Hex16(S->Start + S->Length) << "  "
         << format("%08llX", (unsigned long long)S->Length) << "  "
         << ((S->Flags & TYPE_PROGBITS) ? "progbits  " : "nobits    ")
         << S->Name << '\n';
    }
    OS << '\n';
  }
  if (Control & MAP_SECTIONS) {
    OS << "-- Sections (detailed) ";
    dashes(OS, 56);
    OS << "\n\n";
    for (Section *S = Sections; S; S = S->Next) {
      OS << "---- Section " << S->Name << ' ';
      if (S->Name.size() < 65)
        dashes(OS, 65 - S->Name.size());
      OS << "\n\nclass:     "
         << ((S->Flags & TYPE_PROGBITS) ? "progbits" : "nobits")
         << "\nlength:    " << Hex16(S->Length)
         << "\nstart:     " << Hex16(S->Start) << "\nalign:     ";
      if (S->Flags & ALIGN_DEFINED)
        OS << Hex16(S->Align);
      else
        OS << NotDefined;
      OS << "\nfollows:   ";
      if (S->Flags & FOLLOWS_DEFINED)
        OS << S->Follows;
      else
        OS << NotDefined;
      OS << "\nvstart:    " << Hex16(S->VStart) << "\nvalign:    ";
      if (S->Flags & VALIGN_DEFINED)
        OS << Hex16(S->VAlign);
      else
        OS << NotDefined;
      OS << "\nvfollows:  ";
      if (S->Flags & VFOLLOWS_DEFINED)
        OS << S->VFollows;
      else
        OS << NotDefined;
      OS << "\n\n";
    }
  }
  if (Control & MAP_SYMBOLS) {
    OS << "-- Symbols ";
    dashes(OS, 68);
    OS << "\n\n";
    if (!NoSegLabels.empty()) {
      OS << "---- No Section ";
      dashes(OS, 63);
      OS << "\n\nValue     Name\n";
      for (const Label &L : NoSegLabels)
        OS << format("%08llX", (unsigned long long)L.Offset) << "  " << L.Name
           << '\n';
      OS << "\n\n";
    }
    for (Section *S = Sections; S; S = S->Next) {
      if (S->Labels.empty())
        continue;
      OS << "---- Section " << S->Name << ' ';
      if (S->Name.size() < 65)
        dashes(OS, 65 - S->Name.size());
      OS << "\n\nReal              Virtual           Name\n";
      for (const Label &L : S->Labels)
        OS << Hex16(S->Start + L.Offset) << "  " << Hex16(S->VStart + L.Offset)
           << "  " << L.Name << '\n';
      OS << '\n';
    }
  }
}

bool FlatBinary::run(StringRef Object, raw_ostream &Out) {
  Expected<std::unique_ptr<ObjectFile>> ObjOrErr =
      ObjectFile::createObjectFile(MemoryBufferRef(Object, "<assembled>"));
  if (!ObjOrErr) {
    consumeError(ObjOrErr.takeError());
    error("internal error: unreadable assembler output");
    return false;
  }
  auto *Obj = dyn_cast<ELF64LEObjectFile>(ObjOrErr->get());
  if (!Obj) {
    error("internal error: unexpected assembler output");
    return false;
  }
  std::optional<StringRef> Desc;
  for (const SectionRef &Sec : Obj->sections()) {
    Expected<StringRef> Name = Sec.getName();
    if (Name && *Name == ".nasm.bin") {
      if (Expected<StringRef> C = Sec.getContents())
        Desc = *C;
      else
        consumeError(C.takeError());
    } else if (!Name) {
      consumeError(Name.takeError());
    }
  }
  if (!Desc || !readDescription(*Desc) || !readObject(*Obj)) {
    error("internal error: missing flat binary description");
    return false;
  }
  if (!layout() || HadError)
    return false;
  // A start address far from the others would ask for a file that fills
  // the disk.
  if (Opts.Format == "bin") {
    uint64_t Size = 0, Addr = Origin;
    for (Section *S = Sections; S; S = S->Next) {
      if (!(S->Flags & TYPE_PROGBITS) || S->Length == 0)
        continue;
      uint64_t Gap = binGap(S->Start, Addr);
      if (Gap > MaxBinSize || Size + Gap > MaxBinSize)
        Size = MaxBinSize + 1;
      else
        Size += Gap + S->Contents.size();
      Addr = S->Start + S->Length;
    }
    if (Size > MaxBinSize) {
      error("output file would be larger than 1 TiB");
      return false;
    }
  }
  if (Opts.Format == "ith")
    writeIth(Out);
  else if (Opts.Format == "srec")
    writeSrec(Out);
  else
    writeBin(Out);
  writeMap();
  return !HadError;
}

} // namespace

bool llvm::nasm::writeFlatBinary(StringRef Object,
                                 const FlatBinaryOptions &Opts,
                                 raw_ostream &Out, raw_ostream &Err) {
  FlatBinary FB(Opts, Err);
  return FB.run(Object, Out);
}
