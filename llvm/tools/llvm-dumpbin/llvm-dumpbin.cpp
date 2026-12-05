//===- llvm-dumpbin.cpp - DUMPBIN-compatible COFF/PE dumper ---------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Dumps COFF objects, PE images and libraries with the options and output
// layout of Microsoft DUMPBIN, so scripts that parse "dumpbin /exports" or
// "dumpbin /dependents" keep working.
//
//===----------------------------------------------------------------------===//

#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/Magic.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/Object/CVDebugRecord.h"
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
#include "llvm/Object/Archive.h"
#include "llvm/Object/COFF.h"
#include "llvm/Object/COFFImportFile.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
#include <ctime>
#include <map>

using namespace llvm;
using namespace llvm::object;

namespace {

struct Options {
  bool Headers = false, Exports = false, Imports = false, Dependents = false;
  bool Symbols = false, Relocations = false, RawData = false, Disasm = false;
  bool Directives = false, ArchiveMembers = false, LinkerMember = false;
  bool LoadConfig = false, ClrHeader = false, PdbPath = false, Tls = false;
  bool Summary = true, NoLogo = false, DisasmBytes = true, RawNone = false;
  unsigned RawUnit = 1, RawPerLine = 0;
  std::string Section, ImportsDll, Out;
  std::vector<std::string> Files;
};

Options Opt;
raw_ostream *OS = &outs();
std::map<std::string, uint64_t> SummaryMap;
int ExitCode = 0;

raw_ostream &out() { return *OS; }

void warn(const Twine &Msg) {
  errs() << "LLVM-DUMPBIN : warning : " << Msg << "\n";
}

std::string hex(uint64_t V, unsigned Width = 0) {
  return Width ? utohexstr(V, false, Width) : utohexstr(V);
}

std::string pad(StringRef S, unsigned W) {
  return S.size() >= W ? S.str() : std::string(W - S.size(), ' ') + S.str();
}

std::string padRight(StringRef S, unsigned W) {
  return S.size() >= W ? S.str() : S.str() + std::string(W - S.size(), ' ');
}

std::string timeText(uint32_t T) {
  if (T == 0 || T == 0xFFFFFFFF)
    return "";
  std::time_t TT = T;
  char Buf[64];
  if (std::strftime(Buf, sizeof(Buf), "%a %b %d %H:%M:%S %Y",
                    std::localtime(&TT)))
    return Buf;
  return "";
}

StringRef machineName(uint16_t M) {
  switch (M) {
  case COFF::IMAGE_FILE_MACHINE_I386: return "x86";
  case COFF::IMAGE_FILE_MACHINE_AMD64: return "x64";
  case COFF::IMAGE_FILE_MACHINE_ARM64: return "ARM64";
  case COFF::IMAGE_FILE_MACHINE_ARM64EC: return "ARM64EC";
  case COFF::IMAGE_FILE_MACHINE_ARM64X: return "ARM64X";
  case COFF::IMAGE_FILE_MACHINE_ARMNT: return "ARM";
  case COFF::IMAGE_FILE_MACHINE_UNKNOWN: return "Unknown";
  default: return "?";
  }
}

void flagLines(uint32_t V, ArrayRef<std::pair<uint32_t, const char *>> Names,
               unsigned Indent) {
  for (auto &P : Names)
    if (V & P.first)
      out() << std::string(Indent, ' ') << P.second << "\n";
}

const char *SubsystemNames[] = {"Unknown",
                                "Native",
                                "Windows GUI",
                                "Windows CUI",
                                "?",
                                "OS/2 CUI",
                                "?",
                                "POSIX CUI",
                                "Native Win9x driver",
                                "Windows CE GUI",
                                "EFI Application",
                                "EFI Boot Service Driver",
                                "EFI Runtime Driver",
                                "EFI ROM",
                                "Xbox",
                                "?",
                                "Windows Boot Application"};

const char *DirNames[] = {"Export Directory",
                          "Import Directory",
                          "Resource Directory",
                          "Exception Directory",
                          "Certificates Directory",
                          "Base Relocation Directory",
                          "Debug Directory",
                          "Architecture Directory",
                          "Global Pointer Directory",
                          "Thread Storage Directory",
                          "Load Configuration Directory",
                          "Bound Import Directory",
                          "Import Address Table Directory",
                          "Delay Import Directory",
                          "COM Descriptor Directory",
                          "Reserved Directory"};

bool isImage(const COFFObjectFile &O) { return O.getDOSHeader() != nullptr; }

uint64_t imageBase(const COFFObjectFile &O) {
  if (const pe32plus_header *H = O.getPE32PlusHeader())
    return H->ImageBase;
  if (const pe32_header *H = O.getPE32Header())
    return H->ImageBase;
  return 0;
}

uint32_t sectionAlignment(const COFFObjectFile &O) {
  if (const pe32plus_header *H = O.getPE32PlusHeader())
    return H->SectionAlignment;
  if (const pe32_header *H = O.getPE32Header())
    return H->SectionAlignment;
  return 1;
}

std::string sectionName(const COFFObjectFile &O, const coff_section *S) {
  Expected<StringRef> N = O.getSectionName(S);
  if (!N) {
    consumeError(N.takeError());
    return "";
  }
  return N->str();
}

bool sectionSelected(const COFFObjectFile &O, const coff_section *S) {
  return Opt.Section.empty() ||
         StringRef(sectionName(O, S)).equals_insensitive(Opt.Section);
}

void printFileHeader(const COFFObjectFile &O) {
  out() << "FILE HEADER VALUES\n";
  uint16_t M = O.getMachine();
  out() << pad(hex(M), 16) << " machine (" << machineName(M) << ")\n";
  out() << pad(hex(O.getNumberOfSections()), 16) << " number of sections\n";
  uint32_t T = O.getTimeDateStamp();
  out() << pad(hex(T), 16) << " time date stamp";
  std::string TS = timeText(T);
  if (!TS.empty())
    out() << " " << TS;
  out() << "\n";
  out() << pad(hex(O.getPointerToSymbolTable()), 16)
        << " file pointer to symbol table\n";
  out() << pad(hex(O.getRawNumberOfSymbols()), 16) << " number of symbols\n";
  out() << pad(hex(O.getSizeOfOptionalHeader()), 16)
        << " size of optional header\n";
  uint16_t C = O.getCharacteristics();
  out() << pad(hex(C), 16) << " characteristics\n";
  flagLines(C,
            {{COFF::IMAGE_FILE_RELOCS_STRIPPED, "Relocations stripped"},
             {COFF::IMAGE_FILE_EXECUTABLE_IMAGE, "Executable"},
             {COFF::IMAGE_FILE_LINE_NUMS_STRIPPED, "Line numbers stripped"},
             {COFF::IMAGE_FILE_LOCAL_SYMS_STRIPPED, "Symbols stripped"},
             {COFF::IMAGE_FILE_LARGE_ADDRESS_AWARE,
              "Application can handle large (>2GB) addresses"},
             {COFF::IMAGE_FILE_32BIT_MACHINE, "32 bit word machine"},
             {COFF::IMAGE_FILE_DEBUG_STRIPPED, "Debug information stripped"},
             {COFF::IMAGE_FILE_REMOVABLE_RUN_FROM_SWAP,
              "Removable run from swap"},
             {COFF::IMAGE_FILE_NET_RUN_FROM_SWAP, "Net run from swap"},
             {COFF::IMAGE_FILE_SYSTEM, "System"},
             {COFF::IMAGE_FILE_DLL, "DLL"},
             {COFF::IMAGE_FILE_UP_SYSTEM_ONLY, "Uniprocessor only"}},
            19);
  out() << "\n";
}

template <typename HeaderT>
void printOptionalHeader(const COFFObjectFile &O, const HeaderT *H,
                         bool Plus) {
  auto Line = [&](uint64_t V, const Twine &Text) {
    out() << pad(hex(V), 16) << " " << Text << "\n";
  };
  auto Version = [&](unsigned Maj, unsigned Min, const Twine &Text) {
    out() << pad((Twine(Maj) + "." + (Min < 10 ? "0" : "") + Twine(Min)).str(),
                 16)
          << " " << Text << "\n";
  };
  out() << "OPTIONAL HEADER VALUES\n";
  Line(H->Magic, Plus ? "magic # (PE32+)" : "magic # (PE32)");
  Version(H->MajorLinkerVersion, H->MinorLinkerVersion, "linker version");
  Line(H->SizeOfCode, "size of code");
  Line(H->SizeOfInitializedData, "size of initialized data");
  Line(H->SizeOfUninitializedData, "size of uninitialized data");
  uint64_t Base = H->ImageBase;
  unsigned W = Plus ? 16 : 8;
  Line(H->AddressOfEntryPoint,
       "entry point (" + hex(Base + H->AddressOfEntryPoint, W) + ")");
  Line(H->BaseOfCode, "base of code");
  if constexpr (std::is_same_v<HeaderT, pe32_header>)
    Line(H->BaseOfData, "base of data");
  Line(Base, "image base (" + hex(Base, W) + " to " +
                 hex(Base + H->SizeOfImage - 1, W) + ")");
  Line(H->SectionAlignment, "section alignment");
  Line(H->FileAlignment, "file alignment");
  Version(H->MajorOperatingSystemVersion, H->MinorOperatingSystemVersion,
          "operating system version");
  Version(H->MajorImageVersion, H->MinorImageVersion, "image version");
  Version(H->MajorSubsystemVersion, H->MinorSubsystemVersion,
          "subsystem version");
  Line(H->Win32VersionValue, "Win32 version");
  Line(H->SizeOfImage, "size of image");
  Line(H->SizeOfHeaders, "size of headers");
  Line(H->CheckSum, "checksum");
  unsigned Sub = H->Subsystem;
  Line(Sub, Twine("subsystem (") +
                (Sub < std::size(SubsystemNames) ? SubsystemNames[Sub] : "?") +
                ")");
  uint16_t DC = H->DLLCharacteristics;
  Line(DC, "DLL characteristics");
  flagLines(DC,
            {{COFF::IMAGE_DLL_CHARACTERISTICS_HIGH_ENTROPY_VA,
              "High Entropy Virtual Addresses"},
             {COFF::IMAGE_DLL_CHARACTERISTICS_DYNAMIC_BASE, "Dynamic base"},
             {COFF::IMAGE_DLL_CHARACTERISTICS_FORCE_INTEGRITY,
              "Force integrity"},
             {COFF::IMAGE_DLL_CHARACTERISTICS_NX_COMPAT, "NX compatible"},
             {COFF::IMAGE_DLL_CHARACTERISTICS_NO_ISOLATION, "No isolation"},
             {COFF::IMAGE_DLL_CHARACTERISTICS_NO_SEH,
              "No structured exception handler"},
             {COFF::IMAGE_DLL_CHARACTERISTICS_NO_BIND, "Do not bind"},
             {COFF::IMAGE_DLL_CHARACTERISTICS_APPCONTAINER, "AppContainer"},
             {COFF::IMAGE_DLL_CHARACTERISTICS_WDM_DRIVER, "WDM driver"},
             {COFF::IMAGE_DLL_CHARACTERISTICS_GUARD_CF, "Control Flow Guard"},
             {COFF::IMAGE_DLL_CHARACTERISTICS_TERMINAL_SERVER_AWARE,
              "Terminal Server Aware"}},
            19);
  Line(H->SizeOfStackReserve, "size of stack reserve");
  Line(H->SizeOfStackCommit, "size of stack commit");
  Line(H->SizeOfHeapReserve, "size of heap reserve");
  Line(H->SizeOfHeapCommit, "size of heap commit");
  Line(H->LoaderFlags, "loader flags");
  Line(H->NumberOfRvaAndSize, "number of directories");
  for (uint32_t I = 0; I < H->NumberOfRvaAndSize && I < 16; ++I) {
    const data_directory *D = O.getDataDirectory(I);
    if (!D)
      break;
    out() << pad(hex(D->RelativeVirtualAddress), 16) << " ["
          << pad(hex(D->Size), 8) << "] RVA [size] of " << DirNames[I] << "\n";
  }
  out() << "\n";
}

void printSectionHeader(const COFFObjectFile &O, unsigned Index,
                        const coff_section *S) {
  bool Img = isImage(O);
  unsigned W = O.is64() ? 16 : 8;
  uint64_t Base = imageBase(O);
  out() << "SECTION HEADER #" << hex(Index) << "\n";
  out() << pad(sectionName(O, S), 8) << " name\n";
  out() << pad(hex(S->VirtualSize), 8)
        << (Img ? " virtual size\n" : " physical address\n");
  out() << pad(hex(S->VirtualAddress), 8) << " virtual address";
  if (Img && S->VirtualSize)
    out() << " (" << hex(Base + S->VirtualAddress, W) << " to "
          << hex(Base + S->VirtualAddress + S->VirtualSize - 1, W) << ")";
  out() << "\n";
  out() << pad(hex(S->SizeOfRawData), 8) << " size of raw data\n";
  out() << pad(hex(S->PointerToRawData), 8) << " file pointer to raw data";
  if (S->SizeOfRawData && S->PointerToRawData)
    out() << " (" << hex(S->PointerToRawData, 8) << " to "
          << hex(S->PointerToRawData + S->SizeOfRawData - 1, 8) << ")";
  out() << "\n";
  out() << pad(hex(S->PointerToRelocations), 8)
        << " file pointer to relocation table\n";
  out() << pad(hex(S->PointerToLinenumbers), 8)
        << " file pointer to line numbers\n";
  out() << pad(hex(S->NumberOfRelocations), 8) << " number of relocations\n";
  out() << pad(hex(S->NumberOfLinenumbers), 8) << " number of line numbers\n";
  uint32_t C = S->Characteristics;
  out() << pad(hex(C), 8) << " flags\n";
  flagLines(C,
            {{COFF::IMAGE_SCN_CNT_CODE, "Code"},
             {COFF::IMAGE_SCN_CNT_INITIALIZED_DATA, "Initialized Data"},
             {COFF::IMAGE_SCN_CNT_UNINITIALIZED_DATA, "Uninitialized Data"},
             {COFF::IMAGE_SCN_LNK_INFO, "Info"},
             {COFF::IMAGE_SCN_LNK_REMOVE, "Remove"},
             {COFF::IMAGE_SCN_LNK_COMDAT, "Communal; sym= "},
             {COFF::IMAGE_SCN_GPREL, "GP Relative"},
             {COFF::IMAGE_SCN_LNK_NRELOC_OVFL, "Extended relocations"},
             {COFF::IMAGE_SCN_MEM_DISCARDABLE, "Discardable"},
             {COFF::IMAGE_SCN_MEM_NOT_CACHED, "Not Cached"},
             {COFF::IMAGE_SCN_MEM_NOT_PAGED, "Not Paged"},
             {COFF::IMAGE_SCN_MEM_SHARED, "Shared"}},
            9);
  if (!Img) {
    uint32_t A = (C & COFF::IMAGE_SCN_ALIGN_MASK) >> 20;
    if (A)
      out() << "         " << (1u << (A - 1)) << " byte align\n";
    else
      out() << "         (no align specified)\n";
  }
  std::string Access;
  if (C & COFF::IMAGE_SCN_MEM_EXECUTE)
    Access += "Execute ";
  if (C & COFF::IMAGE_SCN_MEM_READ)
    Access += "Read ";
  if (C & COFF::IMAGE_SCN_MEM_WRITE)
    Access += "Write ";
  if (!Access.empty())
    out() << "         " << StringRef(Access).rtrim() << "\n";
  out() << "\n";
}

void printRawData(const COFFObjectFile &O, unsigned Index,
                  const coff_section *S) {
  ArrayRef<uint8_t> Data;
  if (Error E = O.getSectionContents(S, Data)) {
    consumeError(std::move(E));
    return;
  }
  if (Data.empty())
    return;
  bool Img = isImage(O);
  uint64_t Addr = Img ? imageBase(O) + S->VirtualAddress : 0;
  unsigned AW = Img ? (O.is64() ? 16 : 8) : 8;
  unsigned Unit = Opt.RawUnit;
  unsigned PerLine = Opt.RawPerLine ? Opt.RawPerLine * Unit : 16;
  out() << "RAW DATA #" << hex(Index) << "\n";
  for (size_t Off = 0; Off < Data.size(); Off += PerLine) {
    out() << "  " << hex(Addr + Off, AW) << ":";
    size_t End = std::min(Data.size(), Off + PerLine);
    for (size_t I = Off; I < Off + PerLine; I += Unit) {
      if (I >= End) {
        out() << std::string(Unit * 2 + 1, ' ');
        continue;
      }
      unsigned Avail = (unsigned)std::min<size_t>(Unit, End - I);
      uint64_t V = 0;
      for (unsigned K = 0; K < Avail; ++K)
        V |= (uint64_t)Data[I + K] << (8 * K);
      out() << " " << pad(hex(V, Avail * 2), Unit * 2);
    }
    if (Unit == 1) {
      out() << "  ";
      for (size_t I = Off; I < End; ++I)
        out() << (char)(isPrint(Data[I]) ? Data[I] : '.');
    }
    out() << "\n";
  }
  out() << "\n";
}

std::string relocTypeName(const COFFObjectFile &O, uint16_t T) {
  StringRef N = O.getRelocationTypeName(T);
  for (StringRef P : {"IMAGE_REL_AMD64_", "IMAGE_REL_I386_", "IMAGE_REL_ARM64_",
                      "IMAGE_REL_ARM_"})
    if (N.consume_front(P))
      return N.str();
  return N.str();
}

void printRelocations(const COFFObjectFile &O, unsigned Index,
                      const coff_section *S) {
  ArrayRef<coff_relocation> Rels = O.getRelocations(S);
  if (Rels.empty())
    return;
  ArrayRef<uint8_t> Data;
  if (Error E = O.getSectionContents(S, Data))
    consumeError(std::move(E));
  out() << "RELOCATIONS #" << hex(Index) << "\n";
  out() << "                                                Symbol    Symbol\n";
  out() << " Offset    Type              Applied To         Index     Name\n";
  out() << " --------  ----------------  -----------------  --------  ------\n";
  for (const coff_relocation &R : Rels) {
    std::string Type = relocTypeName(O, R.Type);
    unsigned Size = StringRef(Type).contains("64") ? 8
                    : StringRef(Type).starts_with("SECTION") ? 2
                                                              : 4;
    uint64_t Applied = 0;
    uint32_t Off = R.VirtualAddress - S->VirtualAddress;
    if (Off + Size <= Data.size())
      for (unsigned K = 0; K < Size; ++K)
        Applied |= (uint64_t)Data[Off + K] << (8 * K);
    std::string Name;
    if (Expected<COFFSymbolRef> Sym = O.getSymbol(R.SymbolTableIndex)) {
      if (Expected<StringRef> N = O.getSymbolName(*Sym))
        Name = N->str();
      else
        consumeError(N.takeError());
    } else {
      consumeError(Sym.takeError());
    }
    out() << " " << hex(R.VirtualAddress, 8) << "  " << padRight(Type, 16)
          << "  " << pad(hex(Applied, Size * 2), 17) << "  "
          << pad(hex(R.SymbolTableIndex), 8) << "  " << Name << "\n";
  }
  out() << "\n";
}

StringRef storageClassName(uint8_t C) {
  if (C == 0xFF)
    return "End of Function";
  switch (C) {
  case COFF::IMAGE_SYM_CLASS_NULL: return "No Class";
  case COFF::IMAGE_SYM_CLASS_AUTOMATIC: return "Auto";
  case COFF::IMAGE_SYM_CLASS_EXTERNAL: return "External";
  case COFF::IMAGE_SYM_CLASS_STATIC: return "Static";
  case COFF::IMAGE_SYM_CLASS_REGISTER: return "Register";
  case COFF::IMAGE_SYM_CLASS_EXTERNAL_DEF: return "External Def";
  case COFF::IMAGE_SYM_CLASS_LABEL: return "Label";
  case COFF::IMAGE_SYM_CLASS_UNDEFINED_LABEL: return "Undefined Label";
  case COFF::IMAGE_SYM_CLASS_MEMBER_OF_STRUCT: return "Member of Struct";
  case COFF::IMAGE_SYM_CLASS_ARGUMENT: return "Argument";
  case COFF::IMAGE_SYM_CLASS_STRUCT_TAG: return "Struct Tag";
  case COFF::IMAGE_SYM_CLASS_MEMBER_OF_UNION: return "Member of Union";
  case COFF::IMAGE_SYM_CLASS_UNION_TAG: return "Union Tag";
  case COFF::IMAGE_SYM_CLASS_TYPE_DEFINITION: return "Typedef";
  case COFF::IMAGE_SYM_CLASS_UNDEFINED_STATIC: return "Undefined Static";
  case COFF::IMAGE_SYM_CLASS_ENUM_TAG: return "Enum Tag";
  case COFF::IMAGE_SYM_CLASS_MEMBER_OF_ENUM: return "Member of Enum";
  case COFF::IMAGE_SYM_CLASS_REGISTER_PARAM: return "Register Param";
  case COFF::IMAGE_SYM_CLASS_BIT_FIELD: return "Bit Field";
  case COFF::IMAGE_SYM_CLASS_BLOCK: return "Block";
  case COFF::IMAGE_SYM_CLASS_FUNCTION: return "Function";
  case COFF::IMAGE_SYM_CLASS_END_OF_STRUCT: return "End of Struct";
  case COFF::IMAGE_SYM_CLASS_FILE: return "Filename";
  case COFF::IMAGE_SYM_CLASS_SECTION: return "Section";
  case COFF::IMAGE_SYM_CLASS_WEAK_EXTERNAL: return "WeakExternal";
  case COFF::IMAGE_SYM_CLASS_CLR_TOKEN: return "CLR Token";
  default: return "?";
  }
}

void printSymbols(const COFFObjectFile &O) {
  uint32_t N = O.getNumberOfSymbols();
  if (N == 0)
    return;
  static const char *BaseTypes[] = {"notype", "void",   "char",  "short",
                                    "int",    "long",   "float", "double",
                                    "struct", "union",  "enum",  "moe",
                                    "byte",   "word",   "uint",  "dword"};
  out() << "COFF SYMBOL TABLE\n";
  for (uint32_t I = 0; I < N; ++I) {
    Expected<COFFSymbolRef> SymOr = O.getSymbol(I);
    if (!SymOr) {
      consumeError(SymOr.takeError());
      break;
    }
    COFFSymbolRef Sym = *SymOr;
    int32_t Sec = Sym.getSectionNumber();
    std::string SecText = Sec == COFF::IMAGE_SYM_UNDEFINED ? "UNDEF"
                          : Sec == COFF::IMAGE_SYM_ABSOLUTE ? "ABS"
                          : Sec == COFF::IMAGE_SYM_DEBUG    ? "DEBUG"
                                                            : "SECT" + hex(Sec);
    std::string Type = BaseTypes[Sym.getBaseType() & 15];
    if (Sym.getComplexType() == COFF::IMAGE_SYM_DTYPE_FUNCTION)
      Type += " ()";
    else if (Sym.getComplexType() == COFF::IMAGE_SYM_DTYPE_POINTER)
      Type += " *";
    else if (Sym.getComplexType() == COFF::IMAGE_SYM_DTYPE_ARRAY)
      Type += " []";
    std::string Name;
    if (Expected<StringRef> NameOr = O.getSymbolName(Sym))
      Name = NameOr->str();
    else
      consumeError(NameOr.takeError());
    out() << hex(I, 3) << " " << hex(Sym.getValue(), 8) << " "
          << padRight(SecText, 6) << " " << padRight(Type, 12) << " "
          << padRight(storageClassName(Sym.getStorageClass()), 12) << " | "
          << Name << "\n";
    unsigned Aux = Sym.getNumberOfAuxSymbols();
    if (Aux) {
      if (const coff_aux_section_definition *SD =
              Sym.isSectionDefinition() ? Sym.getSectionDefinition()
                                        : nullptr) {
        out() << "    Section length " << pad(hex(SD->Length), 4)
              << ", #relocs " << pad(hex(SD->NumberOfRelocations), 4)
              << ", #linenums " << pad(hex(SD->NumberOfLinenumbers), 4)
              << ", checksum " << pad(hex(SD->CheckSum), 8);
        if (SD->Selection)
          out() << ", selection " << pad(hex(SD->Selection), 4);
        out() << "\n";
      } else if (Sym.isFileRecord()) {
        ArrayRef<uint8_t> AuxData = O.getSymbolAuxData(Sym);
        StringRef F(reinterpret_cast<const char *>(AuxData.data()),
                    AuxData.size());
        out() << "    " << F.take_until([](char C) { return C == 0; }) << "\n";
      } else if (const coff_aux_weak_external *WE = Sym.getWeakExternal()) {
        out() << "    Default index " << pad(hex(WE->TagIndex), 8)
              << " " << (WE->Characteristics == 3 ? "Alias record"
                         : WE->Characteristics == 2 ? "Library search"
                                                    : "No library search")
              << "\n";
      }
      I += Aux;
    }
  }
  out() << "\nString Table Size = 0x" << hex(O.getStringTable().size())
        << " bytes\n\n";
}

void printDirectives(const COFFObjectFile &O) {
  for (const SectionRef &SR : O.sections()) {
    const coff_section *S = O.getCOFFSection(SR);
    if (sectionName(O, S) != ".drectve")
      continue;
    ArrayRef<uint8_t> Data;
    if (Error E = O.getSectionContents(S, Data)) {
      consumeError(std::move(E));
      continue;
    }
    StringRef Text(reinterpret_cast<const char *>(Data.data()), Data.size());
    if (Text.starts_with("\xEF\xBB\xBF"))
      Text = Text.drop_front(3);
    out() << "   Linker Directives\n   -----------------\n";
    SmallVector<StringRef, 16> Parts;
    // Split on spaces that are outside quotes.
    bool InQ = false;
    size_t Start = 0;
    for (size_t I = 0; I <= Text.size(); ++I) {
      if (I < Text.size() && Text[I] == '"')
        InQ = !InQ;
      if (I == Text.size() || (!InQ && (Text[I] == ' ' || Text[I] == 0))) {
        StringRef P = Text.slice(Start, I).trim();
        if (!P.empty())
          Parts.push_back(P);
        Start = I + 1;
      }
    }
    for (StringRef P : Parts)
      out() << "   " << P << "\n";
    out() << "\n";
  }
}

void printExports(const COFFObjectFile &O) {
  const data_directory *D = O.getDataDirectory(COFF::EXPORT_TABLE);
  const export_directory_table_entry *T = O.getExportTable();
  if (!D || !D->Size || !T)
    return;
  uintptr_t P;
  StringRef DllName;
  if (!O.getRvaPtr(T->NameRVA, P))
    DllName = reinterpret_cast<const char *>(P);
  out() << "  Section contains the following exports for " << DllName
        << "\n\n";
  out() << "    " << hex(T->ExportFlags, 8) << " characteristics\n";
  out() << "    " << hex(T->TimeDateStamp, 8) << " time date stamp";
  std::string TS = timeText(T->TimeDateStamp);
  if (!TS.empty())
    out() << " " << TS;
  out() << "\n";
  out() << pad((Twine(T->MajorVersion) + "." +
                (T->MinorVersion < 10 ? "0" : "") + Twine(T->MinorVersion))
                   .str(),
               12)
        << " version\n";
  out() << pad(Twine(T->OrdinalBase).str(), 12) << " ordinal base\n";
  out() << pad(Twine(T->AddressTableEntries).str(), 12)
        << " number of functions\n";
  out() << pad(Twine(T->NumberOfNamePointers).str(), 12)
        << " number of names\n\n";
  out() << "    ordinal hint RVA      name\n\n";

  std::map<uint32_t, std::pair<uint32_t, std::string>> Names;
  uintptr_t NamePtrs = 0, Ordinals = 0, Funcs = 0;
  if (O.getRvaPtr(T->NamePointerRVA, NamePtrs) ||
      O.getRvaPtr(T->OrdinalTableRVA, Ordinals))
    NamePtrs = Ordinals = 0;
  if (NamePtrs && Ordinals)
    for (uint32_t I = 0; I < T->NumberOfNamePointers; ++I) {
      uint32_t NameRVA =
          reinterpret_cast<const support::ulittle32_t *>(NamePtrs)[I];
      uint16_t Ord =
          reinterpret_cast<const support::ulittle16_t *>(Ordinals)[I];
      uintptr_t NP;
      if (O.getRvaPtr(NameRVA, NP))
        continue;
      Names[Ord] = {I, reinterpret_cast<const char *>(NP)};
    }
  if (O.getRvaPtr(T->ExportAddressTableRVA, Funcs))
    return;
  for (uint32_t I = 0; I < T->AddressTableEntries; ++I) {
    uint32_t RVA = reinterpret_cast<const support::ulittle32_t *>(Funcs)[I];
    if (RVA == 0)
      continue;
    auto It = Names.find(I);
    bool Forward = RVA >= D->RelativeVirtualAddress &&
                   RVA < D->RelativeVirtualAddress + D->Size;
    out() << pad(Twine(T->OrdinalBase + I).str(), 11) << " "
          << (It != Names.end() ? pad(hex(It->second.first), 4)
                                : std::string(4, ' '))
          << " " << (Forward ? std::string(8, ' ') : hex(RVA, 8)) << " "
          << (It != Names.end() ? It->second.second : "[NONAME]");
    if (Forward) {
      uintptr_t FP;
      if (!O.getRvaPtr(RVA, FP))
        out() << " (forwarded to " << reinterpret_cast<const char *>(FP)
              << ")";
    }
    out() << "\n";
  }
  out() << "\n";
}

void printImports(const COFFObjectFile &O) {
  uint64_t Base = imageBase(O);
  bool Any = false;
  for (const ImportDirectoryEntryRef &Dir : O.import_directories()) {
    StringRef Name;
    if (Error E = Dir.getName(Name)) {
      consumeError(std::move(E));
      continue;
    }
    if (!Opt.ImportsDll.empty() && !Name.equals_insensitive(Opt.ImportsDll))
      continue;
    if (!Any)
      out() << "  Section contains the following imports:\n\n";
    Any = true;
    const coff_import_directory_table_entry *Ent = nullptr;
    if (Error E = Dir.getImportTableEntry(Ent)) {
      consumeError(std::move(E));
      continue;
    }
    out() << "    " << Name << "\n";
    out() << pad(hex(Base + Ent->ImportAddressTableRVA), 22)
          << " Import Address Table\n";
    out() << pad(hex(Base + Ent->ImportLookupTableRVA), 22)
          << " Import Name Table\n";
    out() << pad(hex(Ent->TimeDateStamp), 22) << " time date stamp\n";
    out() << pad(hex(Ent->ForwarderChain), 22)
          << " Index of first forwarder reference\n\n";
    auto Syms = Ent->ImportLookupTableRVA ? Dir.lookup_table_symbols()
                                          : Dir.imported_symbols();
    for (const ImportedSymbolRef &S : Syms) {
      bool IsOrd = false;
      if (Error E = S.isOrdinal(IsOrd)) {
        consumeError(std::move(E));
        continue;
      }
      if (IsOrd) {
        uint16_t Ord = 0;
        if (Error E = S.getOrdinal(Ord))
          consumeError(std::move(E));
        out() << "                  Ordinal " << pad(Twine(Ord).str(), 5)
              << "\n";
        continue;
      }
      StringRef SN;
      uint16_t Hint = 0;
      if (Error E = S.getSymbolName(SN))
        consumeError(std::move(E));
      if (Error E = S.getOrdinal(Hint))
        consumeError(std::move(E));
      out() << pad(hex(Hint), 29) << " " << SN << "\n";
    }
    out() << "\n";
  }
  bool AnyDelay = false;
  for (const DelayImportDirectoryEntryRef &Dir : O.delay_import_directories()) {
    StringRef Name;
    if (Error E = Dir.getName(Name)) {
      consumeError(std::move(E));
      continue;
    }
    if (!Opt.ImportsDll.empty() && !Name.equals_insensitive(Opt.ImportsDll))
      continue;
    if (!AnyDelay)
      out() << "  Section contains the following delay load imports:\n\n";
    AnyDelay = true;
    const delay_import_directory_table_entry *Ent = nullptr;
    if (Error E = Dir.getDelayImportTable(Ent)) {
      consumeError(std::move(E));
      continue;
    }
    unsigned W = O.is64() ? 16 : 8;
    out() << "    " << Name << "\n";
    out() << "      " << pad(hex(Ent->Attributes, 8), 16)
          << " Characteristics\n";
    out() << "      " << hex(Base + Ent->ModuleHandle, W)
          << " Address of HMODULE\n";
    out() << "      " << hex(Base + Ent->DelayImportAddressTable, W)
          << " Import Address Table\n";
    out() << "      " << hex(Base + Ent->DelayImportNameTable, W)
          << " Import Name Table\n";
    out() << "      " << hex(Ent->BoundDelayImportTable ? Base + Ent->BoundDelayImportTable : 0, W)
          << " Bound Import Name Table\n";
    out() << "      " << hex(Ent->UnloadDelayImportTable ? Base + Ent->UnloadDelayImportTable : 0, W)
          << " Unload Import Name Table\n";
    out() << pad(hex(Ent->TimeStamp), 22) << " time date stamp\n\n";
    int Idx = 0;
    for (const ImportedSymbolRef &S : Dir.imported_symbols()) {
      uint64_t Addr = 0;
      if (Error E = Dir.getImportAddress(Idx++, Addr))
        consumeError(std::move(E));
      bool IsOrd = false;
      if (Error E = S.isOrdinal(IsOrd))
        consumeError(std::move(E));
      out() << "          " << hex(Addr, W);
      if (IsOrd) {
        uint16_t Ord = 0;
        if (Error E = S.getOrdinal(Ord))
          consumeError(std::move(E));
        out() << "  Ordinal " << pad(Twine(Ord).str(), 5) << "\n";
        continue;
      }
      StringRef SN;
      uint16_t Hint = 0;
      if (Error E = S.getSymbolName(SN))
        consumeError(std::move(E));
      if (Error E = S.getOrdinal(Hint))
        consumeError(std::move(E));
      out() << pad(hex(Hint), 14) << " " << SN << "\n";
    }
    out() << "\n";
  }
}

void printDependents(const COFFObjectFile &O) {
  std::vector<std::string> Normal, Delay;
  for (const ImportDirectoryEntryRef &Dir : O.import_directories()) {
    StringRef N;
    if (Error E = Dir.getName(N))
      consumeError(std::move(E));
    else
      Normal.push_back(N.str());
  }
  for (const DelayImportDirectoryEntryRef &Dir : O.delay_import_directories()) {
    StringRef N;
    if (Error E = Dir.getName(N))
      consumeError(std::move(E));
    else
      Delay.push_back(N.str());
  }
  if (!Normal.empty()) {
    out() << "  Image has the following dependencies:\n\n";
    for (const std::string &N : Normal)
      out() << "    " << N << "\n";
    out() << "\n";
  }
  if (!Delay.empty()) {
    out() << "  Image has the following delay load dependencies:\n\n";
    for (const std::string &N : Delay)
      out() << "    " << N << "\n";
    out() << "\n";
  }
}

template <typename T> void printLoadConfigT(const T *LC, unsigned W) {
  auto Line = [&](uint64_t V, StringRef Text, unsigned Width) {
    out() << pad(hex(V, Width ? Width : 0), 20) << " " << Text << "\n";
  };
  out() << "  Section contains the following load config:\n\n";
  Line(LC->Size, "size", 8);
  Line(LC->TimeDateStamp, "time date stamp", 8);
  out() << pad((Twine(LC->MajorVersion) + "." + Twine(LC->MinorVersion)).str(),
               20)
        << " Version\n";
  Line(LC->GlobalFlagsClear, "GlobalFlags Clear", 8);
  Line(LC->GlobalFlagsSet, "GlobalFlags Set", 8);
  Line(LC->CriticalSectionDefaultTimeout, "Critical Section Default Timeout",
       8);
  Line(LC->DeCommitFreeBlockThreshold, "Decommit Free Block Threshold", W);
  Line(LC->DeCommitTotalFreeThreshold, "Decommit Total Free Threshold", W);
  Line(LC->LockPrefixTable, "Lock Prefix Table", W);
  Line(LC->MaximumAllocationSize, "Maximum Allocation Size", W);
  Line(LC->VirtualMemoryThreshold, "Virtual Memory Threshold", W);
  Line(LC->ProcessAffinityMask, "Process Affinity Mask", W);
  Line(LC->ProcessHeapFlags, "Process Heap Flags", 8);
  Line(LC->CSDVersion, "CSD Version", 4);
  Line(LC->DependentLoadFlags, "Dependent Load Tag", 4);
  Line(LC->EditList, "Edit List", W);
  Line(LC->SecurityCookie, "Security Cookie", W);
  Line(LC->SEHandlerTable, "Safe Exception Handler Table", W);
  Line(LC->SEHandlerCount, "Safe Exception Handler Count", 0);
  if (LC->Size > offsetof(T, GuardFlags)) {
    Line(LC->GuardCFCheckFunction, "Guard CF address of check-function pointer",
         W);
    Line(LC->GuardCFCheckDispatch,
         "Guard CF address of dispatch-function pointer", W);
    Line(LC->GuardCFFunctionTable, "Guard CF function table", W);
    Line(LC->GuardCFFunctionCount, "Guard CF function count", 0);
    Line(LC->GuardFlags, "Guard Flags", 8);
  }
  out() << "\n";
}

void printLoadConfig(const COFFObjectFile &O) {
  if (O.is64()) {
    if (const coff_load_configuration64 *LC = O.getLoadConfig64())
      printLoadConfigT(LC, 16);
  } else if (const coff_load_configuration32 *LC = O.getLoadConfig32()) {
    printLoadConfigT(LC, 8);
  }
}

void printTls(const COFFObjectFile &O) {
  auto Print = [&](auto *T, unsigned W) {
    if (!T)
      return;
    out() << "  Section contains the following TLS directory:\n\n";
    out() << "    " << hex(T->StartAddressOfRawData, W)
          << " Start of raw data\n";
    out() << "    " << hex(T->EndAddressOfRawData, W) << " End of raw data\n";
    out() << "    " << hex(T->AddressOfIndex, W) << " Address of index\n";
    out() << "    " << hex(T->AddressOfCallBacks, W)
          << " Address of callbacks\n";
    out() << "    " << pad(hex(T->SizeOfZeroFill), W) << " Size of zero fill\n";
    out() << "    " << pad(hex(T->Characteristics, 8), W)
          << " Characteristics\n\n";
  };
  if (O.is64())
    Print(O.getTLSDirectory64(), 16);
  else
    Print(O.getTLSDirectory32(), 8);
}

void printClrHeader(const COFFObjectFile &O) {
  const data_directory *D = O.getDataDirectory(COFF::CLR_RUNTIME_HEADER);
  if (!D || !D->Size)
    return;
  ArrayRef<uint8_t> B;
  if (Error E = O.getRvaAndSizeAsBytes(D->RelativeVirtualAddress, 72, B)) {
    consumeError(std::move(E));
    return;
  }
  auto U32 = [&](size_t Off) {
    return support::endian::read32le(B.data() + Off);
  };
  auto U16 = [&](size_t Off) {
    return support::endian::read16le(B.data() + Off);
  };
  out() << "  clr Header:\n\n";
  out() << pad(hex(U32(0)), 14) << " cb\n";
  out() << pad((Twine(U16(4)) + "." + (U16(6) < 10 ? "0" : "") +
                Twine(U16(6)))
                   .str(),
               14)
        << " runtime version\n";
  out() << pad(hex(U32(8)), 14) << " [" << pad(hex(U32(12)), 8)
        << "] RVA [size] of MetaData Directory\n";
  out() << pad(hex(U32(16)), 14) << " flags\n";
  out() << pad(hex(U32(20)), 14) << " entry point token\n\n";
}

void printPdbPath(const COFFObjectFile &O) {
  bool First = true;
  for (const debug_directory &D : O.debug_directories()) {
    if (First) {
      out() << "  Debug Directories\n\n"
               "        Time Type        Size      RVA  Pointer\n"
               "    -------- ------- -------- -------- --------\n";
      First = false;
    }
    StringRef Type = D.Type == COFF::IMAGE_DEBUG_TYPE_CODEVIEW ? "cv"
                     : D.Type == COFF::IMAGE_DEBUG_TYPE_REPRO  ? "repro"
                     : D.Type == COFF::IMAGE_DEBUG_TYPE_POGO   ? "coffgrp"
                                                               : "unknown";
    out() << "    " << hex(D.TimeDateStamp, 8) << " " << padRight(Type, 7)
          << " " << pad(hex(D.SizeOfData), 8) << " "
          << hex(D.AddressOfRawData, 8) << " "
          << pad(hex(D.PointerToRawData), 8);
    if (D.Type == COFF::IMAGE_DEBUG_TYPE_CODEVIEW) {
      const codeview::DebugInfo *Info = nullptr;
      StringRef PDB;
      if (Error E = O.getDebugPDBInfo(&D, Info, PDB)) {
        consumeError(std::move(E));
      } else if (Info &&
                 Info->Signature.CVSignature == OMF::Signature::PDB70) {
        out() << "\n    Format: RSDS, {";
        const uint8_t *G = Info->PDB70.Signature;
        auto H = [&](int I) { out() << hex(G[I], 2); };
        H(3), H(2), H(1), H(0);
        out() << "-";
        H(5), H(4);
        out() << "-";
        H(7), H(6);
        out() << "-";
        H(8), H(9);
        out() << "-";
        for (int I = 10; I < 16; ++I)
          H(I);
        out() << "}, " << Info->PDB70.Age << ", " << PDB;
      }
    }
    out() << "\n";
  }
  if (!First)
    out() << "\n";
}

void printDisasm(const COFFObjectFile &O) {
  Triple TT;
  switch (O.getMachine()) {
  case COFF::IMAGE_FILE_MACHINE_AMD64: TT = Triple("x86_64-pc-windows-msvc"); break;
  case COFF::IMAGE_FILE_MACHINE_I386: TT = Triple("i686-pc-windows-msvc"); break;
  case COFF::IMAGE_FILE_MACHINE_ARM64:
  case COFF::IMAGE_FILE_MACHINE_ARM64EC:
  case COFF::IMAGE_FILE_MACHINE_ARM64X:
    TT = Triple("aarch64-pc-windows-msvc");
    break;
  case COFF::IMAGE_FILE_MACHINE_ARMNT: TT = Triple("thumbv7-pc-windows-msvc"); break;
  default:
    warn("disassembly is not supported for machine " + hex(O.getMachine()));
    return;
  }
  std::string Err;
  const Target *T = TargetRegistry::lookupTarget(TT, Err);
  if (!T) {
    warn("disassembly is not supported for " + TT.str() + ": " + Err);
    return;
  }
  std::unique_ptr<MCRegisterInfo> MRI(T->createMCRegInfo(TT));
  MCTargetOptions MCOpts;
  std::unique_ptr<MCAsmInfo> MAI(T->createMCAsmInfo(*MRI, TT, MCOpts));
  std::unique_ptr<MCSubtargetInfo> STI(T->createMCSubtargetInfo(TT, "", ""));
  std::unique_ptr<MCInstrInfo> MII(T->createMCInstrInfo());
  if (!MRI || !MAI || !STI || !MII)
    return;
  MCContext Ctx(TT, *MAI, *MRI, *STI);
  std::unique_ptr<MCDisassembler> DisAsm(T->createMCDisassembler(*STI, Ctx));
  unsigned Variant = TT.isX86() ? 1 : 0; // Intel syntax on x86
  std::unique_ptr<MCInstPrinter> IP(
      T->createMCInstPrinter(TT, Variant, *MAI, *MII, *MRI));
  if (!DisAsm || !IP)
    return;
  IP->setPrintImmHex(true);
  IP->setPrintHexStyle(HexStyle::Asm);
  IP->setPrintBranchImmAsAddress(true);

  bool Img = isImage(O);
  uint64_t Base = Img ? imageBase(O) : 0;
  unsigned AW = Img && O.is64() ? 16 : 8;

  // Labels: COFF symbols, exports and the entry point.
  std::map<std::pair<int, uint64_t>, std::vector<std::string>> Labels;
  for (uint32_t I = 0; I < O.getNumberOfSymbols(); ++I) {
    Expected<COFFSymbolRef> S = O.getSymbol(I);
    if (!S) {
      consumeError(S.takeError());
      break;
    }
    if (S->getSectionNumber() > 0 && !S->isSectionDefinition() &&
        S->getStorageClass() != COFF::IMAGE_SYM_CLASS_FILE) {
      if (Expected<StringRef> N = O.getSymbolName(*S))
        Labels[{S->getSectionNumber(), S->getValue()}].push_back(N->str());
      else
        consumeError(N.takeError());
    }
    I += S->getNumberOfAuxSymbols();
  }

  unsigned Index = 0;
  for (const SectionRef &SR : O.sections()) {
    ++Index;
    const coff_section *S = O.getCOFFSection(SR);
    if (!(S->Characteristics &
          (COFF::IMAGE_SCN_CNT_CODE | COFF::IMAGE_SCN_MEM_EXECUTE)) ||
        !sectionSelected(O, S))
      continue;
    ArrayRef<uint8_t> Data;
    if (Error E = O.getSectionContents(S, Data)) {
      consumeError(std::move(E));
      continue;
    }
    if (Img && S->VirtualSize && S->VirtualSize < Data.size())
      Data = Data.take_front(S->VirtualSize);
    uint64_t SecAddr = Img ? Base + S->VirtualAddress : 0;
    for (uint64_t Off = 0; Off < Data.size();) {
      auto L = Labels.find({(int)Index, Img ? S->VirtualAddress + Off : Off});
      if (L != Labels.end())
        for (const std::string &N : L->second)
          out() << N << ":\n";
      MCInst Inst;
      uint64_t Size = 0;
      uint64_t Addr = SecAddr + Off;
      bool Ok = DisAsm->getInstruction(Inst, Size, Data.slice(Off), Addr,
                                       nulls()) == MCDisassembler::Success;
      if (!Size)
        Size = 1;
      std::string Text;
      if (Ok) {
        raw_string_ostream TS(Text);
        // x86 branch targets are relative to the next instruction.
        IP->printInst(&Inst, TT.isX86() ? Addr + Size : Addr, "", *STI, TS);
      } else {
        Text = "\t???";
      }
      StringRef TR = StringRef(Text).ltrim("\t ");
      StringRef Mn = TR.take_until([](char C) { return C == '\t' || C == ' '; });
      std::string Ops = TR.drop_front(Mn.size()).trim().str();
      for (size_t P; (P = Ops.find(", ")) != std::string::npos;)
        Ops.erase(P + 1, 1);
      std::string Bytes;
      unsigned MaxBytes = 6;
      for (uint64_t I = 0; I < Size && I < MaxBytes; ++I)
        Bytes += hex(Data[Off + I], 2) + " ";
      out() << "  " << hex(Addr, AW) << ": ";
      if (Opt.DisasmBytes)
        out() << padRight(Bytes, MaxBytes * 3);
      out() << (Ops.empty() ? Mn.str() : padRight(Mn, 12) + Ops) << "\n";
      if (Opt.DisasmBytes)
        for (uint64_t I = MaxBytes; I < Size; I += MaxBytes) {
          std::string More;
          for (uint64_t K = I; K < Size && K < I + MaxBytes; ++K)
            More += hex(Data[Off + K], 2) + " ";
          out() << std::string(AW + 4, ' ') << StringRef(More).rtrim() << "\n";
        }
      Off += Size;
    }
    out() << "\n";
  }
}

void dumpObject(const COFFObjectFile &O) {
  bool Img = isImage(O);
  if (Opt.Headers) {
    printFileHeader(O);
    if (const pe32plus_header *H = O.getPE32PlusHeader())
      printOptionalHeader(O, H, true);
    else if (const pe32_header *H = O.getPE32Header())
      printOptionalHeader(O, H, false);
  }
  if (Opt.Directives && !Img)
    printDirectives(O);

  unsigned Index = 0;
  for (const SectionRef &SR : O.sections()) {
    ++Index;
    const coff_section *S = O.getCOFFSection(SR);
    std::string Name = sectionName(O, S);
    uint64_t Size =
        Img ? alignTo(S->VirtualSize, sectionAlignment(O)) : S->SizeOfRawData;
    SummaryMap[Name] += Size;
    if (!sectionSelected(O, S))
      continue;
    if (Opt.Headers)
      printSectionHeader(O, Index, S);
    if (Opt.RawData && !Opt.RawNone)
      printRawData(O, Index, S);
    if (Opt.Relocations)
      printRelocations(O, Index, S);
  }
  if (Opt.Disasm)
    printDisasm(O);
  if (Opt.Symbols)
    printSymbols(O);
  if (Img) {
    if (Opt.PdbPath || Opt.Headers)
      printPdbPath(O);
    if (Opt.Dependents)
      printDependents(O);
    if (Opt.Exports)
      printExports(O);
    if (Opt.Imports)
      printImports(O);
    if (Opt.LoadConfig)
      printLoadConfig(O);
    if (Opt.Tls)
      printTls(O);
    if (Opt.ClrHeader)
      printClrHeader(O);
  }
}

struct ImportMember {
  std::string Dll, Symbol;
  uint16_t OrdinalHint;
  int Type, NameType;
};

std::optional<ImportMember> parseImport(MemoryBufferRef B) {
  if (B.getBufferSize() < sizeof(coff_import_header))
    return std::nullopt;
  // A bigobj object starts with the same signature; identify_magic tells
  // them apart by the bigobj class ID.
  if (identify_magic(B.getBuffer()) != file_magic::coff_import_library)
    return std::nullopt;
  const auto *H = reinterpret_cast<const coff_import_header *>(B.getBufferStart());
  StringRef Rest = B.getBuffer().drop_front(sizeof(coff_import_header));
  ImportMember M;
  M.Symbol = Rest.take_until([](char C) { return C == 0; }).str();
  Rest = Rest.drop_front(std::min(Rest.size(), M.Symbol.size() + 1));
  M.Dll = Rest.take_until([](char C) { return C == 0; }).str();
  M.OrdinalHint = H->OrdinalHint;
  M.Type = H->getType();
  M.NameType = H->getNameType();
  return M;
}

void printImportMember(MemoryBufferRef B, const ImportMember &M) {
  const auto *H = reinterpret_cast<const coff_import_header *>(B.getBufferStart());
  static const char *Types[] = {"code", "data", "const", "?"};
  static const char *NameTypes[] = {"ordinal",   "name",       "no prefix",
                                    "undecorate", "export as", "?",
                                    "?",         "?"};
  out() << "  Version      : " << H->Version << "\n";
  out() << "  Machine      : " << hex(H->Machine) << " ("
        << machineName(H->Machine) << ")\n";
  out() << "  TimeDateStamp: " << hex(H->TimeDateStamp, 8);
  std::string TS = timeText(H->TimeDateStamp);
  if (!TS.empty())
    out() << " " << TS;
  out() << "\n";
  out() << "  SizeOfData   : " << hex(H->SizeOfData, 8) << "\n";
  out() << "  DLL name     : " << M.Dll << "\n";
  out() << "  Symbol name  : " << M.Symbol << "\n";
  out() << "  Type         : " << Types[M.Type & 3] << "\n";
  out() << "  Name type    : " << NameTypes[M.NameType & 7] << "\n";
  out() << "  " << (M.NameType == 0 ? "Ordinal      : " : "Hint         : ")
        << M.OrdinalHint << "\n";
  if (M.NameType != 0) {
    StringRef N = M.Symbol;
    if (M.NameType >= 2 && (N.starts_with("_") || N.starts_with("@") ||
                            N.starts_with("?")))
      N = N.drop_front();
    if (M.NameType == 3)
      N = N.take_until([](char C) { return C == '@'; });
    out() << "  Name         : " << N << "\n";
  }
  out() << "\n";
}

bool perMemberOutput() {
  return Opt.Headers || Opt.Symbols || Opt.Relocations ||
         (Opt.RawData && !Opt.RawNone) || Opt.Disasm || Opt.Directives ||
         Opt.ArchiveMembers;
}

void dumpArchive(const Archive &A) {
  out() << "File Type: LIBRARY\n\n";
  if (Opt.LinkerMember && A.hasSymbolTable()) {
    out() << "Archive member name at 8: /\n";
    size_t N = 0;
    for (const Archive::Symbol &S : A.symbols()) {
      (void)S;
      ++N;
    }
    out() << pad(hex(N), 8) << " public symbols\n\n";
    for (const Archive::Symbol &S : A.symbols()) {
      Expected<Archive::Child> C = S.getMember();
      if (!C) {
        consumeError(C.takeError());
        continue;
      }
      out() << pad(hex(C->getChildOffset()), 8) << " " << S.getName() << "\n";
    }
    out() << "\n";
  }
  std::vector<ImportMember> Exports;
  Error Err = Error::success();
  for (const Archive::Child &C : A.children(Err)) {
    Expected<StringRef> NameOr = C.getName();
    std::string Name = NameOr ? NameOr->str() : "";
    if (!NameOr)
      consumeError(NameOr.takeError());
    Expected<MemoryBufferRef> BufOr = C.getMemoryBufferRef();
    if (!BufOr) {
      consumeError(BufOr.takeError());
      continue;
    }
    std::optional<ImportMember> IM = parseImport(*BufOr);
    if (IM)
      Exports.push_back(*IM);
    if (perMemberOutput()) {
      out() << "Archive member name at " << hex(C.getChildOffset()) << ": "
            << Name << "/\n";
      if (Opt.ArchiveMembers) {
        Expected<sys::TimePoint<std::chrono::seconds>> MT =
            C.getLastModified();
        uint64_t T = MT ? (uint64_t)sys::toTimeT(*MT) : 0;
        if (!MT)
          consumeError(MT.takeError());
        Expected<unsigned> UID = C.getUID(), GID = C.getGID();
        Expected<sys::fs::perms> Mode = C.getAccessMode();
        Expected<uint64_t> Size = C.getRawSize();
        out() << pad(hex(T), 8) << " time/date " << timeText((uint32_t)T)
              << "\n";
        out() << pad(UID ? Twine(*UID).str() : "", 8) << " uid\n";
        out() << pad(GID ? Twine(*GID).str() : "", 8) << " gid\n";
        out() << pad(Mode ? utohexstr((unsigned)*Mode, true) : "", 8)
              << " mode\n";
        out() << pad(Size ? hex(*Size) : "", 8) << " size\n";
        out() << "correct header end\n\n";
        if (!UID)
          consumeError(UID.takeError());
        if (!GID)
          consumeError(GID.takeError());
        if (!Mode)
          consumeError(Mode.takeError());
        if (!Size)
          consumeError(Size.takeError());
      }
    }
    if (IM) {
      if (Opt.Headers)
        printImportMember(*BufOr, *IM);
      continue;
    }
    Expected<std::unique_ptr<Binary>> BinOr = createBinary(*BufOr);
    if (!BinOr) {
      consumeError(BinOr.takeError());
      continue;
    }
    if (auto *O = dyn_cast<COFFObjectFile>(BinOr->get())) {
      dumpObject(*O);
    }
  }
  if (Err)
    warn(toString(std::move(Err)));
  if (Opt.Exports && !Exports.empty()) {
    out() << "     Exports\n\n       ordinal    name\n\n";
    for (const ImportMember &M : Exports)
      out() << "       "
            << (M.NameType == 0 ? pad(Twine(M.OrdinalHint).str(), 7)
                                : std::string(7, ' '))
            << "    " << M.Symbol << "\n";
    out() << "\n";
  }
}

void dumpFile(const std::string &Path) {
  out() << "\nDump of file " << Path << "\n\n";
  ErrorOr<std::unique_ptr<MemoryBuffer>> BufOr =
      MemoryBuffer::getFile(Path, false, false);
  if (!BufOr) {
    errs() << "LLVM-DUMPBIN : fatal error LNK1181: cannot open input file '"
           << Path << "'\n";
    ExitCode = 1;
    return;
  }
  SummaryMap.clear();
  MemoryBufferRef Ref = (*BufOr)->getMemBufferRef();
  if (std::optional<ImportMember> IM = parseImport(Ref)) {
    out() << "File Type: IMPORT LIBRARY MEMBER\n\n";
    printImportMember(Ref, *IM);
    return;
  }
  Expected<std::unique_ptr<Binary>> BinOr = createBinary(Ref);
  if (!BinOr) {
    consumeError(BinOr.takeError());
    warn("invalid format file '" + Path + "'; ignored");
    return;
  }
  if (auto *A = dyn_cast<Archive>(BinOr->get())) {
    dumpArchive(*A);
  } else if (auto *O = dyn_cast<COFFObjectFile>(BinOr->get())) {
    if (isImage(*O))
      out() << "File Type: "
            << ((O->getCharacteristics() & COFF::IMAGE_FILE_DLL)
                    ? "DLL"
                    : "EXECUTABLE IMAGE")
            << "\n\n";
    else
      out() << "File Type: COFF OBJECT\n\n";
    dumpObject(*O);
  } else {
    warn("invalid format file '" + Path + "'; ignored");
    return;
  }
  if (Opt.Summary) {
    out() << "  Summary\n\n";
    for (auto &P : SummaryMap)
      out() << pad(hex(P.second), 12) << " " << P.first << "\n";
  }
}

void printHelp() {
  outs() << "usage: DUMPBIN [options] [files]\n\n"
            "   options:\n\n"
            "      /ALL\n"
            "      /ARCHIVEMEMBERS\n"
            "      /CLRHEADER\n"
            "      /DEPENDENTS\n"
            "      /DIRECTIVES\n"
            "      /DISASM[:{BYTES|NOBYTES}]\n"
            "      /EXPORTS\n"
            "      /HEADERS\n"
            "      /IMPORTS[:filename]\n"
            "      /LINKERMEMBER[:{1|2}]\n"
            "      /LOADCONFIG\n"
            "      /NOLOGO\n"
            "      /OUT:filename\n"
            "      /PDBPATH[:VERBOSE]\n"
            "      /RAWDATA[:{NONE|1|2|4|8}[,#]]\n"
            "      /RELOCATIONS\n"
            "      /SECTION:name\n"
            "      /SUMMARY\n"
            "      /SYMBOLS\n"
            "      /TLS\n";
}

} // namespace

int main(int argc, char **argv) {
  InitLLVM X(argc, argv);
  InitializeAllTargetInfos();
  InitializeAllTargetMCs();
  InitializeAllDisassemblers();

  bool Any = false;
  for (int I = 1; I < argc; ++I) {
    StringRef A = argv[I];
    // On POSIX hosts an absolute path also starts with '/'.
    bool IsPath = A.starts_with("/") && A.drop_front().contains('/') &&
                  sys::fs::exists(A);
    if (!IsPath && A.size() > 1 && (A[0] == '/' || A[0] == '-')) {
      StringRef Body = A.drop_front();
      auto [Name, Arg] = Body.split(':');
      std::string N = Name.upper();
      bool HasArg = Body.contains(':');
      if (N == "ALL") {
        Opt.Headers = Opt.Exports = Opt.Imports = Opt.Symbols =
            Opt.Relocations = Opt.RawData = Opt.Directives =
                Opt.ArchiveMembers = Opt.LinkerMember = Opt.LoadConfig =
                    Opt.ClrHeader = Opt.PdbPath = Opt.Tls = true;
        Any = true;
      } else if (N == "HEADERS") {
        Opt.Headers = Any = true;
      } else if (N == "EXPORTS") {
        Opt.Exports = Any = true;
      } else if (N == "IMPORTS") {
        Opt.Imports = Any = true;
        if (HasArg)
          Opt.ImportsDll = Arg.str();
      } else if (N == "DEPENDENTS") {
        Opt.Dependents = Any = true;
      } else if (N == "SYMBOLS") {
        Opt.Symbols = Any = true;
      } else if (N == "RELOCATIONS") {
        Opt.Relocations = Any = true;
      } else if (N == "RAWDATA") {
        Opt.RawData = Any = true;
        if (HasArg) {
          auto [U, Per] = Arg.split(',');
          if (U.equals_insensitive("NONE"))
            Opt.RawNone = true;
          else if (!U.empty() && (U.getAsInteger(10, Opt.RawUnit) ||
                                  !(Opt.RawUnit == 1 || Opt.RawUnit == 2 ||
                                    Opt.RawUnit == 4 || Opt.RawUnit == 8))) {
            errs() << "LLVM-DUMPBIN : fatal error : invalid /RAWDATA unit\n";
            return 1;
          }
          if (!Per.empty() && Per.getAsInteger(10, Opt.RawPerLine)) {
            errs() << "LLVM-DUMPBIN : fatal error : invalid /RAWDATA count\n";
            return 1;
          }
        }
      } else if (N == "DISASM") {
        Opt.Disasm = Any = true;
        if (HasArg)
          Opt.DisasmBytes = !Arg.equals_insensitive("NOBYTES");
      } else if (N == "DIRECTIVES") {
        Opt.Directives = Any = true;
      } else if (N == "ARCHIVEMEMBERS") {
        Opt.ArchiveMembers = Any = true;
      } else if (N == "LINKERMEMBER") {
        Opt.LinkerMember = Any = true;
      } else if (N == "LOADCONFIG") {
        Opt.LoadConfig = Any = true;
      } else if (N == "CLRHEADER") {
        Opt.ClrHeader = Any = true;
      } else if (N == "PDBPATH") {
        Opt.PdbPath = Any = true;
      } else if (N == "TLS") {
        Opt.Tls = Any = true;
      } else if (N == "SUMMARY") {
        Any = true;
      } else if (N == "SECTION") {
        Opt.Section = Arg.str();
      } else if (N == "OUT") {
        Opt.Out = Arg.str();
      } else if (N == "NOLOGO") {
        Opt.NoLogo = true;
      } else if (N == "?" || N == "HELP") {
        printHelp();
        return 0;
      } else if (N == "ERRORREPORT" || N == "NOPDB" || N == "PDATA" ||
                 N == "UNWINDINFO" || N == "FPO" || N == "LINENUMBERS" ||
                 N == "MAP" || N == "RANGE") {
        errs() << "LLVM-DUMPBIN : warning : option '" << A
               << "' is not supported; ignored\n";
      } else {
        errs() << "LLVM-DUMPBIN : warning LNK4044: unrecognized option '" << A
               << "'; ignored\n";
      }
      continue;
    }
    Opt.Files.push_back(A.str());
  }
  (void)Any;
  if (Opt.Files.empty()) {
    printHelp();
    return 0;
  }

  std::unique_ptr<raw_fd_ostream> OutFile;
  if (!Opt.Out.empty()) {
    std::error_code EC;
    OutFile = std::make_unique<raw_fd_ostream>(Opt.Out, EC, sys::fs::OF_Text);
    if (EC) {
      errs() << "LLVM-DUMPBIN : fatal error : cannot open '" << Opt.Out
             << "': " << EC.message() << "\n";
      return 1;
    }
    OS = OutFile.get();
  }
  if (!Opt.NoLogo)
    out() << "LLVM DUMPBIN-compatible COFF/PE Dumper, version "
          << LLVM_VERSION_STRING << "\n";
  for (const std::string &F : Opt.Files)
    dumpFile(F);
  out().flush();
  return ExitCode;
}
