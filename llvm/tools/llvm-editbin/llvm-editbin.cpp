//===- llvm-editbin.cpp - EDITBIN-compatible PE/COFF header editor --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Edits header fields of PE images and COFF objects in place, with the
// options of Microsoft EDITBIN: subsystem, stack and heap sizes, DLL
// characteristics, versions, section names and attributes, and the image
// checksum.
//
//===----------------------------------------------------------------------===//

#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/FileOutputBuffer.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include <optional>

using namespace llvm;
using namespace llvm::support::endian;

namespace {

struct SectionEdit {
  std::string Name, NewName;
  uint32_t Set = 0, Clear = 0;
  uint32_t Align = 0; // log2 + 1, 0 = unchanged
};

struct Options {
  std::optional<uint16_t> Subsystem;
  std::optional<std::pair<uint16_t, uint16_t>> SubsystemVersion, OSVersion,
      ImageVersion;
  std::optional<uint64_t> StackReserve, StackCommit, HeapReserve, HeapCommit;
  uint16_t DllSet = 0, DllClear = 0, FileSet = 0, FileClear = 0;
  bool Release = false, NoLogo = false;
  std::vector<SectionEdit> Sections;
  std::vector<std::string> Files;
};

Options Opt;

[[noreturn]] void fatal(const Twine &Msg) {
  errs() << "LLVM-EDITBIN : fatal error : " << Msg << "\n";
  exit(1);
}

void warn(const Twine &Msg) {
  errs() << "LLVM-EDITBIN : warning : " << Msg << "\n";
}

uint64_t number(StringRef S, StringRef Opt) {
  uint64_t V;
  if (S.trim().getAsInteger(0, V))
    fatal("invalid number '" + S + "' for /" + Opt);
  return V;
}

std::pair<uint16_t, uint16_t> version(StringRef S, StringRef Opt) {
  auto [Maj, Min] = S.split('.');
  uint16_t A, B = 0;
  if (Maj.getAsInteger(10, A) || (!Min.empty() && Min.getAsInteger(10, B)))
    fatal("invalid version '" + S + "' for /" + Opt);
  return {A, B};
}

void flag(uint16_t Bit, bool On, uint16_t &Set, uint16_t &Clear) {
  if (On) {
    Set |= Bit;
    Clear &= ~Bit;
  } else {
    Clear |= Bit;
    Set &= ~Bit;
  }
}

void parseSection(StringRef Arg) {
  SectionEdit E;
  auto [NamePart, Attr] = Arg.split(',');
  auto [Name, NewName] = NamePart.split('=');
  E.Name = Name.str();
  E.NewName = NewName.str();
  if (E.Name.empty())
    fatal("/SECTION requires a section name");
  bool Neg = false;
  for (size_t I = 0; I < Attr.size(); ++I) {
    char C = toLower(Attr[I]);
    if (C == '!') {
      Neg = true;
      continue;
    }
    if (C == 'a') {
      StringRef Rest = Attr.substr(I + 1);
      size_t N = 0;
      while (N < Rest.size() && (isDigit(Rest[N]) || Rest[N] == 'x' ||
                                 Rest[N] == 'X'))
        ++N;
      StringRef V = Rest.take_front(N);
      if (V.equals_insensitive("x")) {
        E.Align = 0xFF; // no alignment
      } else {
        unsigned A;
        if (V.getAsInteger(10, A) || A == 0 || A > 8192 || (A & (A - 1)))
          fatal("invalid alignment in /SECTION:" + Arg);
        E.Align = Log2_32(A) + 1;
      }
      I += N;
      continue;
    }
    uint32_t Bit = StringSwitch<uint32_t>(StringRef(&C, 1))
                       .Case("c", COFF::IMAGE_SCN_CNT_CODE)
                       .Case("d", COFF::IMAGE_SCN_MEM_DISCARDABLE)
                       .Case("e", COFF::IMAGE_SCN_MEM_EXECUTE)
                       .Case("i", COFF::IMAGE_SCN_CNT_INITIALIZED_DATA)
                       .Case("k", COFF::IMAGE_SCN_MEM_NOT_CACHED)
                       .Case("m", COFF::IMAGE_SCN_LNK_REMOVE)
                       .Case("o", COFF::IMAGE_SCN_LNK_INFO)
                       .Case("p", COFF::IMAGE_SCN_MEM_NOT_PAGED)
                       .Case("r", COFF::IMAGE_SCN_MEM_READ)
                       .Case("s", COFF::IMAGE_SCN_MEM_SHARED)
                       .Case("u", COFF::IMAGE_SCN_CNT_UNINITIALIZED_DATA)
                       .Case("w", COFF::IMAGE_SCN_MEM_WRITE)
                       .Default(0);
    if (!Bit)
      fatal("invalid attribute '" + Twine(Attr[I]) + "' in /SECTION:" + Arg);
    // 'k' (cached) and 'p' (paged) are the inverse of their header bits.
    bool On = (C == 'k' || C == 'p') ? Neg : !Neg;
    if (On) {
      E.Set |= Bit;
      E.Clear &= ~Bit;
    } else {
      E.Clear |= Bit;
      E.Set &= ~Bit;
    }
    Neg = false;
  }
  Opt.Sections.push_back(E);
}

uint16_t subsystemValue(StringRef S) {
  return StringSwitch<uint16_t>(S.upper())
      .Case("CONSOLE", COFF::IMAGE_SUBSYSTEM_WINDOWS_CUI)
      .Case("WINDOWS", COFF::IMAGE_SUBSYSTEM_WINDOWS_GUI)
      .Case("NATIVE", COFF::IMAGE_SUBSYSTEM_NATIVE)
      .Case("POSIX", COFF::IMAGE_SUBSYSTEM_POSIX_CUI)
      .Case("WINDOWSCE", COFF::IMAGE_SUBSYSTEM_WINDOWS_CE_GUI)
      .Case("EFI_APPLICATION", COFF::IMAGE_SUBSYSTEM_EFI_APPLICATION)
      .Case("EFI_BOOT_SERVICE_DRIVER",
            COFF::IMAGE_SUBSYSTEM_EFI_BOOT_SERVICE_DRIVER)
      .Case("EFI_ROM", COFF::IMAGE_SUBSYSTEM_EFI_ROM)
      .Case("EFI_RUNTIME_DRIVER", COFF::IMAGE_SUBSYSTEM_EFI_RUNTIME_DRIVER)
      .Case("BOOT_APPLICATION", COFF::IMAGE_SUBSYSTEM_WINDOWS_BOOT_APPLICATION)
      .Default(0xFFFF);
}

void parseOption(StringRef A) {
  StringRef Body = A.drop_front();
  auto [NameRef, Arg] = Body.split(':');
  std::string Name = NameRef.upper();
  bool HasArg = Body.contains(':');
  bool No = HasArg && Arg.equals_insensitive("NO");
  auto Dll = [&](uint16_t Bit) { flag(Bit, !No, Opt.DllSet, Opt.DllClear); };
  if (Name == "SUBSYSTEM") {
    auto [Sub, Ver] = Arg.split(',');
    uint16_t V = subsystemValue(Sub);
    if (V == 0xFFFF)
      fatal("invalid subsystem '" + Sub + "'");
    Opt.Subsystem = V;
    if (!Ver.empty())
      Opt.SubsystemVersion = version(Ver, "SUBSYSTEM");
  } else if (Name == "STACK" || Name == "HEAP") {
    auto [R, C] = Arg.split(',');
    bool Stack = Name == "STACK";
    if (!R.empty())
      (Stack ? Opt.StackReserve : Opt.HeapReserve) = number(R, Name);
    if (!C.empty())
      (Stack ? Opt.StackCommit : Opt.HeapCommit) = number(C, Name);
  } else if (Name == "LARGEADDRESSAWARE") {
    flag(COFF::IMAGE_FILE_LARGE_ADDRESS_AWARE, !No, Opt.FileSet,
         Opt.FileClear);
  } else if (Name == "SWAPRUN") {
    if (Arg.equals_insensitive("NET"))
      flag(COFF::IMAGE_FILE_NET_RUN_FROM_SWAP, true, Opt.FileSet,
           Opt.FileClear);
    else if (Arg.equals_insensitive("CD"))
      flag(COFF::IMAGE_FILE_REMOVABLE_RUN_FROM_SWAP, true, Opt.FileSet,
           Opt.FileClear);
    else
      fatal("invalid /SWAPRUN argument '" + Arg + "'");
  } else if (Name == "DYNAMICBASE") {
    Dll(COFF::IMAGE_DLL_CHARACTERISTICS_DYNAMIC_BASE);
  } else if (Name == "NXCOMPAT") {
    Dll(COFF::IMAGE_DLL_CHARACTERISTICS_NX_COMPAT);
  } else if (Name == "HIGHENTROPYVA") {
    Dll(COFF::IMAGE_DLL_CHARACTERISTICS_HIGH_ENTROPY_VA);
  } else if (Name == "TSAWARE") {
    Dll(COFF::IMAGE_DLL_CHARACTERISTICS_TERMINAL_SERVER_AWARE);
  } else if (Name == "APPCONTAINER") {
    Dll(COFF::IMAGE_DLL_CHARACTERISTICS_APPCONTAINER);
  } else if (Name == "INTEGRITYCHECK") {
    Dll(COFF::IMAGE_DLL_CHARACTERISTICS_FORCE_INTEGRITY);
  } else if (Name == "GUARD") {
    if (!Arg.equals_insensitive("CF") && !No)
      fatal("invalid /GUARD argument '" + Arg + "'");
    flag(COFF::IMAGE_DLL_CHARACTERISTICS_GUARD_CF, !No, Opt.DllSet,
         Opt.DllClear);
  } else if (Name == "ALLOWISOLATION") {
    flag(COFF::IMAGE_DLL_CHARACTERISTICS_NO_ISOLATION, No, Opt.DllSet,
         Opt.DllClear);
  } else if (Name == "ALLOWBIND") {
    flag(COFF::IMAGE_DLL_CHARACTERISTICS_NO_BIND, No, Opt.DllSet,
         Opt.DllClear);
  } else if (Name == "OSVERSION") {
    Opt.OSVersion = version(Arg, Name);
  } else if (Name == "VERSION") {
    Opt.ImageVersion = version(Arg, Name);
  } else if (Name == "SECTION") {
    parseSection(Arg);
  } else if (Name == "RELEASE") {
    Opt.Release = true;
  } else if (Name == "NOLOGO") {
    Opt.NoLogo = true;
  } else if (Name == "ERRORREPORT") {
  } else if (Name == "BIND" || Name == "REBASE") {
    warn("option '" + A + "' is not supported; ignored");
  } else if (Name == "?" || Name == "HELP") {
    outs() << "usage: EDITBIN [options] [files]\n\n"
              "   options:\n\n"
              "      /ALLOWBIND[:NO]\n"
              "      /ALLOWISOLATION[:NO]\n"
              "      /APPCONTAINER[:NO]\n"
              "      /DYNAMICBASE[:NO]\n"
              "      /GUARD:{CF|NO}\n"
              "      /HEAP:reserve[,commit]\n"
              "      /HIGHENTROPYVA[:NO]\n"
              "      /INTEGRITYCHECK[:NO]\n"
              "      /LARGEADDRESSAWARE[:NO]\n"
              "      /NOLOGO\n"
              "      /NXCOMPAT[:NO]\n"
              "      /OSVERSION:#[.#]\n"
              "      /RELEASE\n"
              "      /SECTION:name[=newname][,[[!]{CDEIKLMNOPRSUW}][A{1|2|4|"
              "8|16|32|64|128|256|512|1024|2048|4096|8192|X}]]\n"
              "      /STACK:reserve[,commit]\n"
              "      /SUBSYSTEM:{BOOT_APPLICATION|CONSOLE|EFI_APPLICATION|\n"
              "                  EFI_BOOT_SERVICE_DRIVER|EFI_ROM|"
              "EFI_RUNTIME_DRIVER|\n"
              "                  NATIVE|POSIX|WINDOWS|WINDOWSCE}[,#[.##]]\n"
              "      /SWAPRUN:{CD|NET}\n"
              "      /TSAWARE[:NO]\n"
              "      /VERSION:#[.#]\n";
    exit(0);
  } else {
    warn("unrecognized option '" + A + "'; ignored");
  }
}

uint32_t peChecksum(ArrayRef<uint8_t> Data, size_t ChecksumOff) {
  uint64_t Sum = 0;
  size_t N = Data.size();
  for (size_t I = 0; I + 1 < N; I += 2) {
    if (I == ChecksumOff || I == ChecksumOff + 2)
      continue;
    Sum += read16le(Data.data() + I);
    Sum = (Sum & 0xFFFF) + (Sum >> 16);
  }
  if (N & 1) {
    Sum += Data[N - 1];
    Sum = (Sum & 0xFFFF) + (Sum >> 16);
  }
  Sum = (Sum & 0xFFFF) + (Sum >> 16);
  return (uint32_t)(Sum + N);
}

bool editFile(const std::string &Path) {
  ErrorOr<std::unique_ptr<MemoryBuffer>> BufOr =
      MemoryBuffer::getFile(Path, false, false);
  if (!BufOr) {
    errs() << "LLVM-EDITBIN : fatal error LNK1181: cannot open input file '"
           << Path << "'\n";
    return false;
  }
  std::vector<uint8_t> D((*BufOr)->getBufferStart(),
                         (*BufOr)->getBufferEnd());
  auto Need = [&](size_t Off, size_t Len) {
    if (Off + Len > D.size()) {
      errs() << "LLVM-EDITBIN : fatal error LNK1106: invalid file or disk "
                "full: '"
             << Path << "'\n";
      return false;
    }
    return true;
  };

  size_t CoffOff = 0;
  bool Image = false;
  if (D.size() >= 0x40 && D[0] == 'M' && D[1] == 'Z') {
    uint32_t PEOff = read32le(D.data() + 0x3C);
    if (!Need(PEOff, 24) || memcmp(D.data() + PEOff, "PE\0\0", 4) != 0) {
      errs() << "LLVM-EDITBIN : fatal error LNK1107: invalid or corrupt file: '"
             << Path << "'\n";
      return false;
    }
    CoffOff = PEOff + 4;
    Image = true;
  } else if (!Need(0, 20)) {
    return false;
  }
  // An object built with /bigobj has a 56-byte header with a 32-bit section
  // count and no characteristics field.
  bool BigObj =
      !Image && D.size() >= sizeof(COFF::BigObjHeader) &&
      read16le(D.data()) == COFF::IMAGE_FILE_MACHINE_UNKNOWN &&
      read16le(D.data() + 2) == 0xFFFF &&
      read16le(D.data() + 4) >= COFF::BigObjHeader::MinBigObjectVersion &&
      memcmp(D.data() + 12, COFF::BigObjMagic, sizeof(COFF::BigObjMagic)) == 0;
  uint8_t *Coff = D.data() + CoffOff;
  uint32_t NumSections = BigObj ? read32le(Coff + 44) : read16le(Coff + 2);
  uint16_t OptSize = BigObj ? 0 : read16le(Coff + 16);
  size_t OptOff = CoffOff + 20;
  size_t SecOff = BigObj ? sizeof(COFF::BigObjHeader) : OptOff + OptSize;
  if (!Need(SecOff, (size_t)NumSections * 40))
    return false;

  bool NeedsImage = Opt.Subsystem || Opt.SubsystemVersion || Opt.OSVersion ||
                    Opt.ImageVersion || Opt.StackReserve || Opt.StackCommit ||
                    Opt.HeapReserve || Opt.HeapCommit || Opt.DllSet ||
                    Opt.DllClear || Opt.Release;
  if (NeedsImage && (!Image || OptSize < 96)) {
    errs() << "LLVM-EDITBIN : fatal error : '" << Path
           << "' is not a PE image; only /SECTION applies to objects\n";
    return false;
  }

  if (BigObj) {
    if (Opt.FileSet || Opt.FileClear)
      warn("'" + Path +
           "' is a bigobj object, which has no characteristics "
           "field; file header options ignored");
  } else {
    uint16_t Ch = read16le(Coff + 18);
    write16le(Coff + 18, (Ch | Opt.FileSet) & ~Opt.FileClear);
  }

  if (Image && OptSize >= 96) {
    uint8_t *O = D.data() + OptOff;
    uint16_t Magic = read16le(O);
    bool Plus = Magic == COFF::PE32Header::PE32_PLUS;
    if (!Plus && Magic != COFF::PE32Header::PE32) {
      errs() << "LLVM-EDITBIN : fatal error LNK1107: invalid or corrupt file: '"
             << Path << "'\n";
      return false;
    }
    if (Opt.OSVersion) {
      write16le(O + 40, Opt.OSVersion->first);
      write16le(O + 42, Opt.OSVersion->second);
    }
    if (Opt.ImageVersion) {
      write16le(O + 44, Opt.ImageVersion->first);
      write16le(O + 46, Opt.ImageVersion->second);
    }
    if (Opt.SubsystemVersion) {
      write16le(O + 48, Opt.SubsystemVersion->first);
      write16le(O + 50, Opt.SubsystemVersion->second);
    }
    if (Opt.Subsystem)
      write16le(O + 68, *Opt.Subsystem);
    uint16_t DC = read16le(O + 70);
    write16le(O + 70, (DC | Opt.DllSet) & ~Opt.DllClear);
    auto Size = [&](size_t Off32, size_t Off64, std::optional<uint64_t> V) {
      if (!V)
        return;
      if (Plus) {
        write64le(O + Off64, *V);
      } else {
        if (*V > 0xFFFFFFFF)
          fatal("size 0x" + utohexstr(*V) + " does not fit a PE32 image");
        write32le(O + Off32, (uint32_t)*V);
      }
    };
    Size(72, 72, Opt.StackReserve);
    Size(76, 80, Opt.StackCommit);
    Size(80, 88, Opt.HeapReserve);
    Size(84, 96, Opt.HeapCommit);
  }

  for (const SectionEdit &E : Opt.Sections) {
    bool Found = false;
    for (unsigned I = 0; I < NumSections; ++I) {
      uint8_t *S = D.data() + SecOff + I * 40;
      StringRef N(reinterpret_cast<char *>(S), 8);
      N = N.take_until([](char C) { return C == 0; });
      // Object files keep names longer than 8 bytes in the string table,
      // referenced as "/offset".
      uint32_t StrOff;
      if (!Image && N.size() > 1 && N[0] == '/' &&
          !N.drop_front().getAsInteger(10, StrOff)) {
        uint32_t SymPtr = read32le(Coff + (BigObj ? 48 : 8));
        uint32_t NumSyms = read32le(Coff + (BigObj ? 52 : 12));
        uint64_t Table = SymPtr + (uint64_t)NumSyms * (BigObj ? 20 : 18);
        if (Table + StrOff < D.size()) {
          StringRef Rest(reinterpret_cast<char *>(D.data() + Table + StrOff),
                         D.size() - Table - StrOff);
          N = Rest.take_until([](char C) { return C == 0; });
        }
      }
      if (N != E.Name)
        continue;
      Found = true;
      if (!E.NewName.empty()) {
        if (E.NewName.size() > 8)
          fatal("section name '" + E.NewName + "' is longer than 8 characters");
        memset(S, 0, 8);
        memcpy(S, E.NewName.data(), E.NewName.size());
      }
      uint32_t C = read32le(S + 36);
      C = (C | E.Set) & ~E.Clear;
      if (E.Align) {
        if (Image)
          warn("alignment applies to objects only; ignored for " + E.Name);
        else {
          C &= ~COFF::IMAGE_SCN_ALIGN_MASK;
          if (E.Align != 0xFF)
            C |= E.Align << 20;
        }
      }
      write32le(S + 36, C);
    }
    if (!Found)
      warn("section '" + E.Name + "' not found in '" + Path + "'");
  }

  if (Image) {
    size_t CkOff = OptOff + 64;
    if (Opt.Release || read32le(D.data() + CkOff) != 0) {
      write32le(D.data() + CkOff, 0);
      write32le(D.data() + CkOff, peChecksum(D, CkOff));
    }
  }

  BufOr->reset();
  // FileOutputBuffer replaces the file with a new one; keep the original mode.
  ErrorOr<sys::fs::perms> Perms = sys::fs::getPermissions(Path);
  Expected<std::unique_ptr<FileOutputBuffer>> OutOr =
      FileOutputBuffer::create(Path, D.size());
  if (!OutOr) {
    errs() << "LLVM-EDITBIN : fatal error LNK1104: cannot open file '" << Path
           << "': " << toString(OutOr.takeError()) << "\n";
    return false;
  }
  memcpy((*OutOr)->getBufferStart(), D.data(), D.size());
  if (Error E = (*OutOr)->commit()) {
    errs() << "LLVM-EDITBIN : fatal error LNK1104: cannot write '" << Path
           << "': " << toString(std::move(E)) << "\n";
    return false;
  }
  if (Perms) {
    if (std::error_code EC = sys::fs::setPermissions(Path, *Perms))
      warn("cannot restore permissions of '" + Path + "': " + EC.message());
  }
  return true;
}

} // namespace

int main(int argc, char **argv) {
  InitLLVM X(argc, argv);
  for (int I = 1; I < argc; ++I) {
    StringRef A = argv[I];
    // On POSIX hosts an absolute path also starts with '/'.
    bool IsPath = A.starts_with("/") && A.drop_front().contains('/') &&
                  sys::fs::exists(A);
    if (!IsPath && A.size() > 1 && (A[0] == '/' || A[0] == '-'))
      parseOption(A);
    else
      Opt.Files.push_back(A.str());
  }
  if (!Opt.NoLogo)
    outs() << "LLVM EDITBIN-compatible PE/COFF Editor, version "
           << LLVM_VERSION_STRING << "\n";
  if (Opt.Files.empty())
    return 0;
  int RC = 0;
  for (const std::string &F : Opt.Files)
    if (!editFile(F))
      RC = 1;
  return RC;
}
