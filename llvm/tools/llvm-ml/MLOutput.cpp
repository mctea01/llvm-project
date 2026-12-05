//===-- MLOutput.cpp - llvm-ml object post-processing and listings --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MLOutput.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <map>

using namespace llvm;
using namespace llvm::ml;

static uint16_t rd16(ArrayRef<char> B, size_t O) {
  return uint8_t(B[O]) | uint16_t(uint8_t(B[O + 1])) << 8;
}
static uint32_t rd32(ArrayRef<char> B, size_t O) {
  return rd16(B, O) | uint32_t(rd16(B, O + 2)) << 16;
}

bool CoffSection::isBss() const {
  return Characteristics & COFF::IMAGE_SCN_CNT_UNINITIALIZED_DATA;
}

unsigned CoffSection::alignment() const {
  unsigned Code = (Characteristics >> 20) & 0xF;
  return Code ? 1u << (Code - 1) : 16;
}

bool CoffObject::parse(ArrayRef<char> B, std::string &Err) {
  auto Fail = [&](const Twine &Msg) {
    Err = Msg.str();
    return false;
  };
  if (B.size() < 20)
    return Fail("object file is too small");
  Machine = rd16(B, 0);
  unsigned NumSections = rd16(B, 2);
  if (Machine == 0 && NumSections == 0xFFFF)
    return Fail("big object files are not supported");
  uint32_t SymPtr = rd32(B, 8), NumSyms = rd32(B, 12);
  unsigned OptSize = rd16(B, 16);
  uint64_t StrTab = uint64_t(SymPtr) + uint64_t(NumSyms) * 18;
  if (StrTab + 4 > B.size())
    return Fail("truncated symbol table");
  uint32_t StrSize = rd32(B, StrTab);
  if (StrTab + StrSize > B.size())
    return Fail("truncated string table");
  auto StrAt = [&](uint32_t Off) -> std::string {
    if (Off >= StrSize)
      return "";
    const char *P = B.data() + StrTab + Off;
    return std::string(P, strnlen(P, StrSize - Off));
  };
  for (unsigned I = 0; I < NumSections; ++I) {
    size_t H = 20 + OptSize + 40 * I;
    if (H + 40 > B.size())
      return Fail("truncated section table");
    CoffSection S;
    StringRef Raw(B.data() + H, strnlen(B.data() + H, 8));
    if (Raw.starts_with("/")) {
      uint32_t Off;
      if (Raw.drop_front().getAsInteger(10, Off))
        return Fail("unsupported section name '" + Raw + "'");
      S.Name = StrAt(Off);
    } else {
      S.Name = Raw.str();
    }
    S.Size = rd32(B, H + 16);
    uint32_t PtrRaw = rd32(B, H + 20), PtrReloc = rd32(B, H + 24);
    uint32_t NumReloc = rd16(B, H + 32);
    S.Characteristics = rd32(B, H + 36);
    if (!S.isBss() && S.Size) {
      if (uint64_t(PtrRaw) + S.Size > B.size())
        return Fail("truncated section data");
      S.Data.assign(B.begin() + PtrRaw, B.begin() + PtrRaw + S.Size);
    }
    unsigned First = 0;
    if (S.Characteristics & COFF::IMAGE_SCN_LNK_NRELOC_OVFL) {
      NumReloc = rd32(B, PtrReloc);
      First = 1;
    }
    for (unsigned J = First; J < NumReloc; ++J) {
      size_t R = PtrReloc + 10 * size_t(J);
      if (R + 10 > B.size())
        return Fail("truncated relocations");
      S.Relocs.push_back({rd32(B, R), rd32(B, R + 4), rd16(B, R + 8)});
    }
    Sections.push_back(std::move(S));
  }
  for (uint32_t I = 0; I < NumSyms; ++I) {
    size_t P = SymPtr + 18 * size_t(I);
    CoffSymbol S;
    if (rd32(B, P) == 0)
      S.Name = StrAt(rd32(B, P + 4));
    else
      S.Name = std::string(B.data() + P, strnlen(B.data() + P, 8));
    S.Value = rd32(B, P + 8);
    S.Section = int16_t(rd16(B, P + 12));
    S.Type = rd16(B, P + 14);
    S.StorageClass = uint8_t(B[P + 16]);
    S.NumAux = uint8_t(B[P + 17]);
    Symbols.push_back(S);
    for (unsigned A = 0; A < S.NumAux && I + 1 < NumSyms; ++A, ++I) {
      CoffSymbol Aux;
      Aux.IsAux = true;
      Symbols.push_back(Aux);
    }
  }
  return true;
}

//===----------------------------------------------------------------------===//
// /H
//===----------------------------------------------------------------------===//

bool ml::truncateExternalNames(SmallVectorImpl<char> &Obj, unsigned MaxLen,
                               std::string &Err) {
  ArrayRef<char> B(Obj.data(), Obj.size());
  if (B.size() < 20) {
    Err = "object file is too small";
    return false;
  }
  uint32_t SymPtr = rd32(B, 8), NumSyms = rd32(B, 12);
  uint64_t StrTab = uint64_t(SymPtr) + uint64_t(NumSyms) * 18;
  if (StrTab + 4 > B.size() || StrTab + rd32(B, StrTab) != B.size()) {
    Err = "unexpected object file layout";
    return false;
  }
  uint32_t StrSize = rd32(B, StrTab);
  for (uint32_t I = 0; I < NumSyms; ++I) {
    size_t P = SymPtr + 18 * size_t(I);
    uint8_t Class = uint8_t(Obj[P + 16]);
    uint8_t NumAux = uint8_t(Obj[P + 17]);
    if (Class == COFF::IMAGE_SYM_CLASS_EXTERNAL ||
        Class == COFF::IMAGE_SYM_CLASS_WEAK_EXTERNAL) {
      std::string Name;
      if (rd32(ArrayRef<char>(Obj.data(), Obj.size()), P) == 0) {
        uint32_t Off = rd32(ArrayRef<char>(Obj.data(), Obj.size()), P + 4);
        const char *S = Obj.data() + StrTab + Off;
        Name = std::string(S, strnlen(S, StrSize - Off));
      } else {
        Name = std::string(Obj.data() + P, strnlen(Obj.data() + P, 8));
      }
      if (Name.size() > MaxLen) {
        Name.resize(MaxLen);
        if (Name.size() <= 8) {
          std::fill(Obj.begin() + P, Obj.begin() + P + 8, 0);
          std::copy(Name.begin(), Name.end(), Obj.begin() + P);
        } else {
          uint32_t Off = StrSize;
          Obj.append(Name.begin(), Name.end());
          Obj.push_back(0);
          StrSize += Name.size() + 1;
          for (int K = 0; K < 4; ++K) {
            Obj[P + K] = 0;
            Obj[P + 4 + K] = char(Off >> (8 * K));
          }
        }
      }
    }
    I += NumAux;
  }
  for (int K = 0; K < 4; ++K)
    Obj[StrTab + K] = char(StrSize >> (8 * K));
  return true;
}

//===----------------------------------------------------------------------===//
// Shared helpers
//===----------------------------------------------------------------------===//

// Sections that carry no program contents for OMF or .COM output.
static bool isDroppedSection(const CoffSection &S) {
  StringRef N = S.Name;
  return N.starts_with(".debug$") || N == ".drectve" ||
         N.starts_with(".llvm") || N.starts_with(".masm_at$") ||
         (S.Characteristics &
          (COFF::IMAGE_SCN_LNK_REMOVE | COFF::IMAGE_SCN_LNK_INFO));
}

static unsigned relocWidth(bool Is64, uint16_t Type) {
  if (Is64)
    return Type == COFF::IMAGE_REL_AMD64_ADDR64 ? 8
           : Type == COFF::IMAGE_REL_AMD64_SECTION ? 2
                                                    : 4;
  switch (Type) {
  case COFF::IMAGE_REL_I386_DIR16:
  case COFF::IMAGE_REL_I386_REL16:
  case COFF::IMAGE_REL_I386_SECTION:
    return 2;
  default:
    return 4;
  }
}

// Linker directives of the .drectve section.
static std::vector<std::string> directives(const CoffObject &Obj) {
  std::vector<std::string> Out;
  for (const CoffSection &S : Obj.Sections) {
    if (S.Name != ".drectve")
      continue;
    StringRef Text(reinterpret_cast<const char *>(S.Data.data()),
                   S.Data.size());
    while (!(Text = Text.ltrim()).empty()) {
      std::string Tok;
      while (!Text.empty() && !isSpace(Text.front())) {
        if (Text.front() == '"') {
          Text = Text.drop_front();
          size_t Q = Text.find('"');
          Tok += Text.take_front(Q).str();
          Text = Q == StringRef::npos ? StringRef() : Text.drop_front(Q + 1);
        } else {
          Tok += Text.front();
          Text = Text.drop_front();
        }
      }
      Out.push_back(Tok);
    }
  }
  return Out;
}

static int findSymbol(const CoffObject &Obj, StringRef Name) {
  for (size_t I = 0; I < Obj.Symbols.size(); ++I) {
    const CoffSymbol &S = Obj.Symbols[I];
    if (!S.IsAux && (S.Name == Name || S.Name == ("_" + Name).str()))
      return I;
  }
  return -1;
}

//===----------------------------------------------------------------------===//
// /omf
//===----------------------------------------------------------------------===//

namespace {
class OMFWriter {
public:
  OMFWriter(SmallVectorImpl<char> &Out) : Out(Out) {}

  void record(uint8_t Type, const std::string &Body) {
    size_t Start = Out.size();
    Out.push_back(char(Type));
    uint16_t Len = Body.size() + 1;
    Out.push_back(char(Len & 0xFF));
    Out.push_back(char(Len >> 8));
    Out.append(Body.begin(), Body.end());
    uint8_t Sum = 0;
    for (size_t I = Start; I < Out.size(); ++I)
      Sum += uint8_t(Out[I]);
    Out.push_back(char(uint8_t(-Sum)));
  }

  static void index(std::string &B, unsigned I) {
    if (I < 0x80) {
      B += char(I);
    } else {
      B += char(0x80 | (I >> 8));
      B += char(I & 0xFF);
    }
  }
  static void word(std::string &B, uint16_t V) {
    B += char(V & 0xFF);
    B += char(V >> 8);
  }
  static void dword(std::string &B, uint32_t V) {
    word(B, V & 0xFFFF);
    word(B, V >> 16);
  }
  static bool name(std::string &B, StringRef N, std::string &Err) {
    if (N.size() > 255) {
      Err = ("name '" + N + "' is too long for OMF").str();
      return false;
    }
    B += char(N.size());
    B += N.str();
    return true;
  }

private:
  SmallVectorImpl<char> &Out;
};
} // namespace

bool ml::convertToOMF(const CoffObject &Obj, StringRef ModuleName,
                      SmallVectorImpl<char> &Out, std::string &Err) {
  if (Obj.Machine != COFF::IMAGE_FILE_MACHINE_I386) {
    Err = "OMF output requires 32-bit code";
    return false;
  }
  OMFWriter W(Out);
  std::string B;

  // THEADR and translator comment.
  if (!OMFWriter::name(B, ModuleName, Err))
    return false;
  W.record(0x80, B);
  B = std::string("\0\0", 2) + "llvm-ml";
  W.record(0x88, B);

  // Linker directives.
  std::string Entry;
  for (const std::string &D : directives(Obj)) {
    StringRef S(D);
    if (S.consume_front_insensitive("/DEFAULTLIB:") ||
        S.consume_front_insensitive("-defaultlib:")) {
      B = std::string("\x40\x9F", 2) + S.str();
      W.record(0x88, B);
    } else if (S.consume_front_insensitive("/ENTRY:") ||
               S.consume_front_insensitive("-entry:")) {
      Entry = S.str();
    } else if (S.consume_front_insensitive("/EXPORT:") ||
               S.consume_front_insensitive("-export:")) {
      B = std::string("\x00\xA0\x02\x00", 4);
      std::string Name = S.split(',').first.str();
      if (!OMFWriter::name(B, Name, Err))
        return false;
      B += char(0);
      W.record(0x88, B);
    }
  }

  // LNAMES, SEGDEF and GRPDEF.
  std::vector<std::string> Names = {"FLAT", "CODE", "DATA", "CONST", "BSS"};
  auto NameIndex = [&](StringRef N) -> unsigned {
    for (size_t I = 0; I < Names.size(); ++I)
      if (Names[I] == N)
        return I + 1;
    Names.push_back(N.str());
    return Names.size();
  };
  struct Seg {
    unsigned Section; // 0-based COFF section
    unsigned Name, Class;
  };
  std::vector<Seg> Segs;
  std::vector<unsigned> SegOf(Obj.Sections.size(), 0);
  for (size_t I = 0; I < Obj.Sections.size(); ++I) {
    const CoffSection &S = Obj.Sections[I];
    if (isDroppedSection(S))
      continue;
    std::string SegName = S.Name;
    if (S.Name == ".text")
      SegName = "_TEXT";
    else if (S.Name == ".data")
      SegName = "_DATA";
    else if (S.Name == ".bss")
      SegName = "_BSS";
    else if (S.Name == ".rdata")
      SegName = "CONST";
    StringRef Class = (S.Characteristics & COFF::IMAGE_SCN_CNT_CODE) ? "CODE"
                      : S.isBss()                                    ? "BSS"
                      : !(S.Characteristics & COFF::IMAGE_SCN_MEM_WRITE)
                          ? "CONST"
                          : "DATA";
    Segs.push_back({unsigned(I), NameIndex(SegName), NameIndex(Class)});
    SegOf[I] = Segs.size();
  }
  B.clear();
  B += char(0); // the null name
  for (const std::string &N : Names)
    if (!OMFWriter::name(B, N, Err))
      return false;
  W.record(0x96, B);
  for (const Seg &G : Segs) {
    const CoffSection &S = Obj.Sections[G.Section];
    unsigned A = S.alignment();
    unsigned ACode = A <= 1 ? 1 : A == 2 ? 2 : A == 4 ? 5 : A <= 16 ? 3 : 4;
    B.clear();
    B += char((ACode << 5) | (2 << 2) | 1); // public, use32
    OMFWriter::dword(B, S.Size);
    OMFWriter::index(B, G.Name + 1);
    OMFWriter::index(B, G.Class + 1);
    OMFWriter::index(B, 1); // overlay: null name
    W.record(0x99, B);
  }
  const unsigned FlatName = 2; // "FLAT" after the null name
  B.clear();
  OMFWriter::index(B, FlatName);
  W.record(0x9A, B);
  const unsigned FlatGroup = 1;

  // EXTDEF and COMDEF.
  std::vector<unsigned> ExtOf(Obj.Symbols.size(), 0);
  unsigned NumExt = 0;
  std::string Ext, Com;
  auto Flush = [&](uint8_t Type, std::string &Body) {
    if (!Body.empty())
      W.record(Type, Body);
    Body.clear();
  };
  for (size_t I = 0; I < Obj.Symbols.size(); ++I) {
    const CoffSymbol &S = Obj.Symbols[I];
    if (S.IsAux || S.Section != 0)
      continue;
    if (S.StorageClass == COFF::IMAGE_SYM_CLASS_WEAK_EXTERNAL) {
      Err = "weak external '" + S.Name + "' cannot be represented in OMF";
      return false;
    }
    if (S.StorageClass != COFF::IMAGE_SYM_CLASS_EXTERNAL || S.Value)
      continue;
    if (Ext.size() > 900)
      Flush(0x8C, Ext);
    if (!OMFWriter::name(Ext, S.Name, Err))
      return false;
    Ext += char(0);
    ExtOf[I] = ++NumExt;
  }
  Flush(0x8C, Ext);
  for (size_t I = 0; I < Obj.Symbols.size(); ++I) {
    const CoffSymbol &S = Obj.Symbols[I];
    if (S.IsAux || S.Section != 0 ||
        S.StorageClass != COFF::IMAGE_SYM_CLASS_EXTERNAL || !S.Value)
      continue;
    if (Com.size() > 900)
      Flush(0xB0, Com);
    if (!OMFWriter::name(Com, S.Name, Err))
      return false;
    Com += char(0);
    Com += char(0x62); // NEAR
    uint32_t L = S.Value;
    if (L < 0x80) {
      Com += char(L);
    } else if (L <= 0xFFFF) {
      Com += char(0x81);
      OMFWriter::word(Com, L);
    } else if (L <= 0xFFFFFF) {
      Com += char(0x84);
      OMFWriter::word(Com, L & 0xFFFF);
      Com += char(L >> 16);
    } else {
      Com += char(0x88);
      OMFWriter::dword(Com, L);
    }
    ExtOf[I] = ++NumExt;
  }
  Flush(0xB0, Com);

  // PUBDEF, one record per segment.
  for (const Seg &G : Segs) {
    std::string Body;
    auto Start = [&]() {
      Body.clear();
      OMFWriter::index(Body, FlatGroup);
      OMFWriter::index(Body, SegOf[G.Section]);
    };
    Start();
    size_t HeaderSize = Body.size();
    for (const CoffSymbol &S : Obj.Symbols) {
      if (S.IsAux || S.StorageClass != COFF::IMAGE_SYM_CLASS_EXTERNAL ||
          S.Section != int(G.Section) + 1)
        continue;
      if (Body.size() > 900) {
        W.record(0x91, Body);
        Start();
      }
      if (!OMFWriter::name(Body, S.Name, Err))
        return false;
      OMFWriter::dword(Body, S.Value);
      Body += char(0);
    }
    if (Body.size() > HeaderSize)
      W.record(0x91, Body);
  }
  {
    std::string Body;
    OMFWriter::index(Body, 0);
    OMFWriter::index(Body, 0);
    OMFWriter::word(Body, 0); // frame
    size_t HeaderSize = Body.size();
    for (const CoffSymbol &S : Obj.Symbols) {
      if (S.IsAux || S.StorageClass != COFF::IMAGE_SYM_CLASS_EXTERNAL ||
          S.Section != -1 || S.Name == "@feat.00")
        continue;
      if (!OMFWriter::name(Body, S.Name, Err))
        return false;
      OMFWriter::dword(Body, S.Value);
      Body += char(0);
    }
    if (Body.size() > HeaderSize)
      W.record(0x91, Body);
  }

  // Fix data for a target symbol; returns false on error.
  auto Target = [&](std::string &Body, const CoffSymbol &S, size_t SymIdx,
                    bool FrameIsTarget) -> bool {
    unsigned FrameMethod = FrameIsTarget ? 5 : 1;
    if (S.Section > 0) {
      unsigned SegIdx = SegOf[S.Section - 1];
      if (!SegIdx) {
        Err = "relocation against '" + S.Name + "' in a discarded section";
        return false;
      }
      bool HasDisp = S.Value != 0;
      Body += char((FrameMethod << 4) | (HasDisp ? 0 : 4) | 0);
      if (FrameMethod < 3)
        OMFWriter::index(Body, FlatGroup);
      OMFWriter::index(Body, SegIdx);
      if (HasDisp)
        OMFWriter::dword(Body, S.Value);
      return true;
    }
    if (S.Section == 0 && ExtOf[SymIdx]) {
      Body += char((FrameMethod << 4) | 4 | 2);
      if (FrameMethod < 3)
        OMFWriter::index(Body, FlatGroup);
      OMFWriter::index(Body, ExtOf[SymIdx]);
      return true;
    }
    Err = "relocation against '" + S.Name + "' cannot be represented in OMF";
    return false;
  };

  // LEDATA and FIXUPP.
  for (const Seg &G : Segs) {
    const CoffSection &S = Obj.Sections[G.Section];
    if (S.isBss() || S.Data.empty())
      continue;
    std::vector<uint8_t> Data = S.Data;
    std::vector<CoffReloc> Relocs;
    // Absolute targets are resolved here.
    for (const CoffReloc &R : S.Relocs) {
      const CoffSymbol &T = Obj.Symbols[R.Symbol];
      if (T.Section == -1 && (R.Type == COFF::IMAGE_REL_I386_DIR32 ||
                              R.Type == COFF::IMAGE_REL_I386_DIR16)) {
        unsigned Width = relocWidth(false, R.Type);
        uint32_t V = 0;
        for (unsigned K = 0; K < Width; ++K)
          V |= uint32_t(Data[R.Offset + K]) << (8 * K);
        V += T.Value;
        for (unsigned K = 0; K < Width; ++K)
          Data[R.Offset + K] = uint8_t(V >> (8 * K));
        continue;
      }
      Relocs.push_back(R);
    }
    llvm::sort(Relocs, [](const CoffReloc &A, const CoffReloc &B) {
      return A.Offset < B.Offset;
    });
    size_t RI = 0;
    for (uint32_t Pos = 0; Pos < Data.size();) {
      uint32_t End = std::min<uint32_t>(Pos + 1024, Data.size());
      for (size_t K = RI; K < Relocs.size() && Relocs[K].Offset < End; ++K) {
        uint32_t FieldEnd =
            Relocs[K].Offset + relocWidth(false, Relocs[K].Type);
        if (FieldEnd > End && Relocs[K].Offset > Pos)
          End = Relocs[K].Offset;
      }
      B.clear();
      OMFWriter::index(B, SegOf[G.Section]);
      OMFWriter::dword(B, Pos);
      B.append(reinterpret_cast<const char *>(Data.data()) + Pos, End - Pos);
      W.record(0xA1, B);
      std::string Fix;
      for (; RI < Relocs.size() && Relocs[RI].Offset < End; ++RI) {
        const CoffReloc &R = Relocs[RI];
        unsigned Loc, M = 1;
        bool FrameIsTarget = false;
        switch (R.Type) {
        case COFF::IMAGE_REL_I386_DIR32:
          Loc = 9;
          break;
        case COFF::IMAGE_REL_I386_REL32:
          Loc = 9;
          M = 0;
          break;
        case COFF::IMAGE_REL_I386_DIR16:
          Loc = 1;
          break;
        case COFF::IMAGE_REL_I386_REL16:
          Loc = 1;
          M = 0;
          break;
        case COFF::IMAGE_REL_I386_SECTION:
          Loc = 2;
          FrameIsTarget = true;
          break;
        default:
          Err = "relocation type " + std::to_string(R.Type) +
                " in section '" + S.Name + "' cannot be represented in OMF";
          return false;
        }
        uint32_t Off = R.Offset - Pos;
        Fix += char(0x80 | (M << 6) | (Loc << 2) | (Off >> 8));
        Fix += char(Off & 0xFF);
        if (!Target(Fix, Obj.Symbols[R.Symbol], R.Symbol, FrameIsTarget))
          return false;
      }
      if (!Fix.empty())
        W.record(0x9D, Fix);
      Pos = End;
    }
  }

  // MODEND with the start address.
  B.clear();
  if (!Entry.empty()) {
    int Sym = findSymbol(Obj, Entry);
    if (Sym < 0) {
      Err = "entry point '" + Entry + "' not found";
      return false;
    }
    B += char(0xC1);
    if (!Target(B, Obj.Symbols[Sym], Sym, false))
      return false;
  } else {
    B += char(0);
  }
  W.record(0x8B, B);
  return true;
}

//===----------------------------------------------------------------------===//
// /AT
//===----------------------------------------------------------------------===//

bool ml::writeComImage(const CoffObject &Obj, SmallVectorImpl<char> &Out,
                       std::string &Err) {
  if (Obj.Machine != COFF::IMAGE_FILE_MACHINE_I386) {
    Err = "a .COM image requires 16- or 32-bit code";
    return false;
  }
  // Code first, then initialized data, then uninitialized data.
  std::vector<unsigned> Order;
  for (int Pass = 0; Pass < 3; ++Pass)
    for (size_t I = 0; I < Obj.Sections.size(); ++I) {
      const CoffSection &S = Obj.Sections[I];
      if (isDroppedSection(S))
        continue;
      int Kind = (S.Characteristics & COFF::IMAGE_SCN_CNT_CODE) ? 0
                 : S.isBss()                                    ? 2
                                                                : 1;
      if (Kind == Pass)
        Order.push_back(I);
    }
  std::vector<int64_t> Base(Obj.Sections.size(), -1);
  uint64_t Cur = 0, InitEnd = 0;
  for (unsigned I : Order) {
    const CoffSection &S = Obj.Sections[I];
    Cur = alignTo(Cur, S.alignment());
    Base[I] = Cur;
    Cur += S.Size;
    if (!S.isBss())
      InitEnd = Cur;
  }
  // Uninitialized data takes no file space but must still be addressable.
  if (Cur > 0x10000) {
    Err = "the code and data of a .COM image must fit in 64K";
    return false;
  }
  std::vector<uint8_t> Image(InitEnd, 0);
  for (unsigned I : Order)
    if (!Obj.Sections[I].isBss())
      std::copy(Obj.Sections[I].Data.begin(), Obj.Sections[I].Data.end(),
                Image.begin() + Base[I]);

  auto Address = [&](const CoffSymbol &S, int64_t &A) -> bool {
    if (S.Section > 0) {
      if (Base[S.Section - 1] < 0) {
        Err = "reference to '" + S.Name + "' in a discarded section";
        return false;
      }
      A = Base[S.Section - 1] + S.Value;
      return true;
    }
    if (S.Section == -1) {
      A = S.Value;
      return true;
    }
    Err = "unresolved external symbol '" + S.Name + "' in a .COM image";
    return false;
  };
  for (unsigned I : Order) {
    const CoffSection &S = Obj.Sections[I];
    for (const CoffReloc &R : S.Relocs) {
      int64_t A;
      if (!Address(Obj.Symbols[R.Symbol], A))
        return false;
      uint64_t P = Base[I] + R.Offset;
      unsigned Width = relocWidth(false, R.Type);
      if (R.Type == COFF::IMAGE_REL_I386_SECTION) {
        Err = "segment fixups are not allowed in a .COM image";
        return false;
      }
      if (R.Type != COFF::IMAGE_REL_I386_DIR16 &&
          R.Type != COFF::IMAGE_REL_I386_REL16 &&
          R.Type != COFF::IMAGE_REL_I386_DIR32 &&
          R.Type != COFF::IMAGE_REL_I386_REL32) {
        Err = "relocation type " + std::to_string(R.Type) +
              " is not allowed in a .COM image";
        return false;
      }
      if (P + Width > Image.size()) {
        Err = "relocation outside the image";
        return false;
      }
      uint32_t V = 0;
      for (unsigned K = 0; K < Width; ++K)
        V |= uint32_t(Image[P + K]) << (8 * K);
      V += A;
      if (R.Type == COFF::IMAGE_REL_I386_REL16 ||
          R.Type == COFF::IMAGE_REL_I386_REL32)
        V -= P + Width;
      for (unsigned K = 0; K < Width; ++K)
        Image[P + K] = uint8_t(V >> (8 * K));
    }
  }

  for (const std::string &D : directives(Obj)) {
    StringRef S(D);
    if (S.consume_front_insensitive("/ENTRY:") ||
        S.consume_front_insensitive("-entry:")) {
      int Sym = findSymbol(Obj, S);
      int64_t A;
      if (Sym < 0 || !Address(Obj.Symbols[Sym], A)) {
        Err = "entry point '" + S.str() + "' not found";
        return false;
      }
      if (A != 0x100) {
        Err = "the entry point of a .COM image must be at offset 100h "
              "(start the code with ORG 100h)";
        return false;
      }
    }
  }
  if (Image.size() <= 0x100 ||
      llvm::any_of(ArrayRef<uint8_t>(Image).take_front(0x100),
                   [](uint8_t C) { return C != 0; })) {
    Err = "a .COM image must start with ORG 100h";
    return false;
  }
  if (Image.size() - 0x100 > 0xFF00) {
    Err = "a .COM image cannot exceed 65280 bytes";
    return false;
  }
  Out.append(Image.begin() + 0x100, Image.end());
  return true;
}

//===----------------------------------------------------------------------===//
// /EP
//===----------------------------------------------------------------------===//

void ml::writePreprocessed(raw_ostream &OS,
                           const std::vector<MasmListingRecord> &Records) {
  for (const MasmListingRecord &R : Records)
    if (R.Preprocess)
      OS << R.Text << "\n";
}

//===----------------------------------------------------------------------===//
// /Fl
//===----------------------------------------------------------------------===//

namespace {
class ListingPrinter {
public:
  ListingPrinter(raw_ostream &OS, const ListingOptions &Opts)
      : OS(OS), Opts(Opts), Title(Opts.Title), Subtitle(Opts.Subtitle) {}

  void setTitle(StringRef T) { Title = T.str(); }
  void setSubtitle(StringRef T) { Subtitle = T.str(); }

  void line(StringRef Text) {
    if (Page == 0 || (Opts.PageLength && LinesOnPage >= Opts.PageLength))
      header();
    std::string L = Text.rtrim().str();
    if (Opts.Width && L.size() > Opts.Width)
      L.resize(Opts.Width);
    OS << L << "\n";
    ++LinesOnPage;
  }

  void pageBreak() {
    if (Page)
      LinesOnPage = Opts.PageLength ? Opts.PageLength : ~0u;
    if (!Opts.PageLength)
      header();
  }

private:
  void header() {
    if (Page)
      OS << "\f";
    ++Page;
    OS << "LLVM MASM-compatible assembler listing";
    if (!Opts.Date.empty())
      OS << "    " << Opts.Date;
    OS << "    Page " << Page << "\n";
    OS << Title << "\n" << Subtitle << "\n\n";
    LinesOnPage = 4;
  }

  raw_ostream &OS;
  const ListingOptions &Opts;
  std::string Title, Subtitle;
  unsigned Page = 0;
  unsigned LinesOnPage = 0;
};
} // namespace

void ml::writeListing(raw_ostream &OS, const ListingOptions &Opts,
                      const SourceMgr &SrcMgr,
                      const std::vector<MasmListingRecord> &Records,
                      const CoffObject &Obj) {
  // Where each marker landed.
  struct Place {
    int Section = 0; // 1-based, -1 absolute
    uint32_t Offset = 0;
  };
  std::map<int, Place> Markers;
  for (const CoffSymbol &S : Obj.Symbols) {
    StringRef N = S.Name;
    int Idx;
    if (!S.IsAux && N.consume_front("$$lst$") && !N.getAsInteger(10, Idx))
      Markers[Idx] = {S.Section, S.Value};
  }
  // The bytes of a marker run to the next marker in the same section; of
  // several markers at one offset, the last one owns the bytes.
  std::map<int, std::pair<uint32_t, uint32_t>> Range;
  {
    std::map<int, std::vector<std::pair<uint32_t, int>>> BySection;
    for (auto &[Idx, P] : Markers)
      if (P.Section > 0)
        BySection[P.Section].push_back({P.Offset, Idx});
    for (auto &[Sec, List] : BySection) {
      llvm::sort(List);
      uint32_t SecEnd = Obj.Sections[Sec - 1].Size;
      for (size_t I = 0; I < List.size(); ++I) {
        uint32_t End = I + 1 < List.size() ? List[I + 1].first : SecEnd;
        Range[List[I].second] = {List[I].first, End};
      }
    }
  }
  auto RelocMark = [&](int Sec, uint32_t Begin, uint32_t End) -> StringRef {
    StringRef Mark;
    for (const CoffReloc &R : Obj.Sections[Sec - 1].Relocs)
      if (R.Offset >= Begin && R.Offset < End) {
        const CoffSymbol &T = Obj.Symbols[R.Symbol];
        if (T.Section == 0)
          return "E";
        Mark = "R";
      }
    return Mark;
  };

  ListingPrinter P(OS, Opts);
  auto IsFile = [&](unsigned Buf) {
    return SrcMgr.getMemoryBuffer(Buf)->getBufferIdentifier() !=
           "<instantiation>";
  };
  auto LineText = [&](unsigned Buf, unsigned Line) -> StringRef {
    StringRef B = SrcMgr.getMemoryBuffer(Buf)->getBuffer();
    for (unsigned L = 1; L < Line && !B.empty(); ++L) {
      size_t NL = B.find('\n');
      B = NL == StringRef::npos ? StringRef() : B.drop_front(NL + 1);
    }
    return B.take_until([](char C) { return C == '\n' || C == '\r'; });
  };
  auto LineCount = [&](unsigned Buf) {
    StringRef B = SrcMgr.getMemoryBuffer(Buf)->getBuffer();
    unsigned N = B.count('\n');
    return N + (!B.empty() && !B.ends_with("\n"));
  };
  const unsigned MainBuf = SrcMgr.getMainFileID();
  auto Prefix = [&](unsigned Buf, unsigned Depth,
                    bool Generated = false) -> std::string {
    std::string S;
    if (Generated)
      S = "*";
    else if (Depth)
      S = std::to_string(std::min(Depth, 9u));
    else if (Buf != MainBuf)
      S = "C";
    return S;
  };
  auto Emit = [&](StringRef Offset, StringRef Bytes, StringRef Pfx,
                  StringRef Text) {
    std::string L = formatv("{0,-8}  {1,-26}{2,-2}{3}", Offset, Bytes, Pfx,
                            Text)
                        .str();
    P.line(L);
  };
  auto ByteLines = [&](int Sec, uint32_t Begin, uint32_t End,
                       std::vector<std::pair<std::string, std::string>>
                           &Lines) {
    const CoffSection &S = Obj.Sections[Sec - 1];
    if (End <= Begin)
      return;
    if (S.isBss() || S.Data.empty()) {
      Lines.push_back({formatv("{0:X-8}", Begin).str(),
                       formatv("[ {0} bytes ]", End - Begin).str()});
      return;
    }
    StringRef Mark = RelocMark(Sec, Begin, End);
    uint32_t Shown = End - Begin > 32 ? 16 : End - Begin;
    for (uint32_t Off = Begin; Off < Begin + Shown; Off += 8) {
      std::string Hex;
      for (uint32_t K = Off; K < std::min(Begin + Shown, Off + 8); ++K)
        Hex += formatv("{0:X-2} ", S.Data[K]).str();
      if (Off == Begin && !Mark.empty())
        Hex += Mark.str();
      Lines.push_back({formatv("{0:X-8}", Off).str(), Hex});
    }
    if (Shown < End - Begin)
      Lines.push_back({"", formatv("... {0} bytes", End - Begin).str()});
  };

  DenseMap<unsigned, unsigned> Printed; // buffer -> last printed line
  int LastBuf = -1;
  bool GapVisible = true;
  // Pending visible record whose bytes may grow with hidden expansions.
  struct Pending {
    bool Valid = false;
    unsigned Buf = 0, Line = 0, Depth = 0;
    bool Generated = false;
    int Section = 0;
    uint32_t Begin = 0, End = 0;
    bool HasPlace = false;
    std::string Text;
  } Cur;
  auto FlushCur = [&]() {
    if (!Cur.Valid)
      return;
    std::vector<std::pair<std::string, std::string>> Lines;
    if (Cur.Section > 0)
      ByteLines(Cur.Section, Cur.Begin, Cur.End, Lines);
    std::string Pfx = Prefix(Cur.Buf, Cur.Depth, Cur.Generated);
    if (Lines.empty()) {
      std::string Off =
          Cur.HasPlace ? formatv("{0:X-8}", Cur.Begin).str() : std::string();
      Emit(Off, "", Pfx, Cur.Text);
    } else {
      Emit(Lines[0].first, Lines[0].second, Pfx, Cur.Text);
      for (size_t I = 1; I < Lines.size(); ++I)
        Emit(Lines[I].first, Lines[I].second, "", "");
    }
    Cur.Valid = false;
  };
  auto Gap = [&](unsigned Buf, unsigned UpTo) {
    unsigned &Last = Printed[Buf];
    for (unsigned L = Last + 1; L < UpTo; ++L)
      if (GapVisible) {
        FlushCur();
        Emit("", "", Prefix(Buf, 0), LineText(Buf, L));
      }
    if (UpTo > Last + 1)
      Last = UpTo - 1;
  };

  for (const MasmListingRecord &R : Records) {
    bool File = IsFile(R.BufferID);
    // Finish an include file when returning to the file that included it.
    if (File && LastBuf >= 0 && unsigned(LastBuf) != R.BufferID &&
        IsFile(LastBuf)) {
      SMLoc Parent = SrcMgr.getParentIncludeLoc(LastBuf);
      if (Parent.isValid() &&
          SrcMgr.FindBufferContainingLoc(Parent) == R.BufferID)
        Gap(LastBuf, LineCount(LastBuf) + 1);
    }
    if (File) {
      Gap(R.BufferID, R.Line);
      Printed[R.BufferID] = std::max(Printed[R.BufferID], R.Line);
      LastBuf = R.BufferID;
    }
    if (R.HasTitle)
      P.setTitle(R.Title);
    if (R.HasSubtitle)
      P.setSubtitle(R.Title);

    bool Visible = R.Listed;
    if (R.Ignored && !R.CondDirective)
      Visible &= Opts.FalseConditionals || R.ListIf;
    bool HasBytes = false;
    std::pair<uint32_t, uint32_t> Bytes{0, 0};
    int Sec = 0;
    if (R.Marker >= 0 && Markers.count(R.Marker)) {
      Sec = Markers[R.Marker].Section;
      if (Range.count(R.Marker)) {
        Bytes = Range[R.Marker];
        HasBytes = Bytes.second > Bytes.first;
      }
    }
    if (R.Depth) {
      if (R.Generated)
        Visible &= Opts.Generated;
      else if (!(Opts.AllMacros || R.ListMacro == 2))
        Visible &= R.ListMacro == 1 && HasBytes;
    }
    GapVisible = R.Listed && (!R.Ignored || Opts.FalseConditionals || R.ListIf);

    if (!Visible) {
      // Bytes of hidden expansion lines belong to the line that produced
      // them.
      if (R.Listed && R.Depth && HasBytes && Cur.Valid && Cur.Section == Sec &&
          Cur.End == Bytes.first)
        Cur.End = Bytes.second;
      continue;
    }
    if (R.PageBreak) {
      FlushCur();
      P.pageBreak();
    }
    FlushCur();
    Cur.Valid = true;
    Cur.Buf = R.BufferID;
    Cur.Line = R.Line;
    Cur.Depth = R.Depth;
    Cur.Generated = R.Generated;
    Cur.Section = Sec;
    Cur.Begin = Bytes.first;
    Cur.End = Bytes.second;
    Cur.HasPlace = Sec > 0 && R.Marker >= 0 &&
                   (HasBytes || StringRef(LineText(R.BufferID, R.Line))
                                    .ltrim()
                                    .take_until([](char C) {
                                      return isSpace(C);
                                    })
                                    .ends_with(":"));
    if (Sec == -1 && R.Marker >= 0) {
      Cur.HasPlace = true;
      Cur.Begin = Markers[R.Marker].Offset;
    }
    Cur.Text = LineText(R.BufferID, R.Line).str();
  }
  FlushCur();

  if (!Opts.Symbols)
    return;
  P.pageBreak();
  P.line("Segments and Groups:");
  P.line("");
  P.line(formatv("{0,-32}{1,-10}{2,-8}{3}", "N a m e", "Size", "Align",
                 "Class")
             .str());
  P.line("");
  std::vector<std::string> Rows;
  for (const CoffSection &S : Obj.Sections) {
    if (StringRef(S.Name).starts_with(".debug$") || S.Name == ".drectve" ||
        StringRef(S.Name).starts_with(".masm_at$"))
      continue;
    StringRef Class = (S.Characteristics & COFF::IMAGE_SCN_CNT_CODE) ? "CODE"
                      : S.isBss()                                    ? "BSS"
                      : !(S.Characteristics & COFF::IMAGE_SCN_MEM_WRITE)
                          ? "CONST"
                          : "DATA";
    P.line(formatv("{0,-32}{1:X-8}  {2,-8}{3}", S.Name, S.Size, S.alignment(),
                   Class)
               .str());
  }
  P.line("");
  P.line("Symbols:");
  P.line("");
  P.line(formatv("{0,-32}{1,-10}{2,-10}{3}", "N a m e", "Type", "Value",
                 "Attr")
             .str());
  P.line("");
  struct Row {
    std::string Name, Type, Value, Attr;
  };
  std::vector<Row> Syms;
  for (const CoffSymbol &S : Obj.Symbols) {
    StringRef N = S.Name;
    if (S.IsAux || N.empty() || N.starts_with("$$lst$") || N == "@feat.00" ||
        N.starts_with(".") || S.StorageClass == COFF::IMAGE_SYM_CLASS_FILE ||
        (N.starts_with("@C") && N.size() > 2 &&
         llvm::all_of(N.drop_front(2), isDigit)) ||
        S.StorageClass == COFF::IMAGE_SYM_CLASS_SECTION ||
        (S.StorageClass == COFF::IMAGE_SYM_CLASS_STATIC && S.NumAux))
      continue;
    Row Rw;
    Rw.Name = S.Name;
    bool Public = S.StorageClass == COFF::IMAGE_SYM_CLASS_EXTERNAL;
    if (S.Section == 0) {
      Rw.Type = S.Value ? "Common" : "External";
      Rw.Value = formatv("{0:X-8}", S.Value).str();
      Rw.Attr = "External";
    } else if (S.Section == -1) {
      Rw.Type = "Number";
      Rw.Value = formatv("{0:X-8}", S.Value).str();
      Rw.Attr = Public ? "Public" : "";
    } else if (S.Section > 0) {
      Rw.Type = (S.Type >> 4) == COFF::IMAGE_SYM_DTYPE_FUNCTION ? "Proc"
                                                              : "Label";
      Rw.Value = formatv("{0:X-8}", S.Value).str();
      Rw.Attr = Obj.Sections[S.Section - 1].Name +
                (Public ? std::string("  Public") : std::string());
    } else {
      continue;
    }
    Syms.push_back(Rw);
  }
  llvm::sort(Syms, [](const Row &A, const Row &B) {
    return StringRef(A.Name).compare_insensitive(B.Name) < 0;
  });
  for (const Row &Rw : Syms)
    P.line(formatv("{0,-32}{1,-10}{2,-10}{3}", Rw.Name, Rw.Type, Rw.Value,
                   Rw.Attr)
               .str());
  P.line("");
  P.line("     0 Errors");
}
