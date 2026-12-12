//===- llvm-armasm64.cpp - armasm64 compatible assembler ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A drop-in replacement for Microsoft's armasm64.exe. Sources written in the
// armasm syntax are translated into GNU assembler syntax, with line markers
// that keep diagnostics and debug info pointing at the original files, and
// then assembled by the regular MC assembler for AArch64 Windows targets.
//
//===----------------------------------------------------------------------===//

#include "ArmasmTranslator.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/MC/MCAsmBackend.h"
#include "llvm/MC/MCAsmInfo.h"
#include "llvm/MC/MCAssembler.h"
#include "llvm/MC/MCCodeEmitter.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCObjectFileInfo.h"
#include "llvm/MC/MCObjectStreamer.h"
#include "llvm/MC/MCObjectWriter.h"
#include "llvm/MC/MCParser/MCAsmParser.h"
#include "llvm/MC/MCParser/MCTargetAsmParser.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCSectionCOFF.h"
#include "llvm/MC/MCStreamer.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCSymbol.h"
#include "llvm/MC/MCSymbolCOFF.h"
#include "llvm/MC/MCTargetOptions.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Object/COFF.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/StringSaver.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/ToolOutputFile.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"
#include <map>
#include <memory>
#include <optional>

using namespace llvm;

namespace {

struct Options {
  std::string Input;
  std::string Output;
  std::string ErrorFile;
  std::vector<std::string> IncludeDirs;
  std::vector<std::string> Predefines;
  bool Arm64EC = false;
  bool Debug = false;
  bool Dwarf = false;        // -gdwarf: DWARF instead of CodeView
  bool ChecksumSHA1 = false; // -gh:SHA1
  bool List = false;
  std::string ListFile;
  std::string SourceLink;
  std::string SourceLinkText; // the file's text, without the final newline
  bool NoLogo = false;
  bool NoWarn = false;
  bool NoEscapes = false;
  bool Help = false;
  bool EmitGnu = false;
  bool EhCont = false;
  bool UndefinedIsError = false;
};

const char *const HelpText =
    "Usage: llvm-armasm64 [options] sourcefile [objectfile]\n"
    "       llvm-armasm64 [options] -o objectfile sourcefile\n"
    "\n"
    "Options:\n"
    "  -errors <file>           Write diagnostics to <file> (also -e)\n"
    "  -g                       Generate CodeView debug information\n"
    "  -gdwarf                  Generate DWARF debug information instead\n"
    "                           (LLVM extension)\n"
    "  -gh:<SHA1|SHA256>        Checksum algorithm for source files in the\n"
    "                           debug information (default SHA256)\n"
    "  -help                    Show this help (also -h, -?)\n"
    "  -i <dir>[;<dir>...]      Add directories to the include search path\n"
    "  -list [file]             Write a listing file (default: <source>.lst)\n"
    "  -machine <ARM64|ARM64EC> Select the target machine\n"
    "  -noesc                   Do not treat backslash as an escape in "
    "strings\n"
    "  -nologo                  Do not print the banner\n"
    "  -nowarn                  Do not print warnings\n"
    "  -o <file>                Name of the object file\n"
    "  -predefine \"<directive>\"\n"
    "                           Run a SETA, SETL or SETS directive first\n"
    "                           (also -pd)\n"
    "  -sourcelink:<file>       Source Link JSON file, written with -g\n"
    "  -via <file>              Read more options from <file>\n"
    "  -emit-gnu-asm            Print the translated GNU syntax and stop\n"
    "                           (LLVM extension)\n"
    "  -guard:ehcont[-]         Mark the object as EH continuation guard\n"
    "                           compatible\n"
    "  -undefined:<warn|error>  Report symbols that are used but neither\n"
    "                           defined nor declared with IMPORT or EXTERN as\n"
    "                           warnings (default) or errors (LLVM extension)\n"
    "\n"
    "Accepted for compatibility: -ignore <n>; ignored with a warning:\n"
    "-funcOverride:<name>, -errorReport:<mode>.\n"
    "\n"
    "Options may start with '/' as well as '-'. Outside Windows, an argument\n"
    "like /usr/include/x is a file name, so write -i and -o there instead of\n"
    "/i and /o. A name after -list is the listing file unless it starts with\n"
    "'-' or ends in .asm, .s, .obj or .o; give a source file without an\n"
    "extension before -list.\n";

class Driver {
public:
  explicit Driver(StringRef ProgName) : ProgName(ProgName) {}

  int run(ArrayRef<const char *> Argv);

private:
  StringRef ProgName;
  Options Opts;
  BumpPtrAllocator Alloc;
  StringSaver Saver{Alloc};
  std::unique_ptr<raw_fd_ostream> ErrFile;
  unsigned Errors = 0;
  unsigned ViaDepth = 0;
  const armasm::Translator *Trans = nullptr;
  std::vector<std::pair<std::string, unsigned>> LineMap;

  raw_ostream &diagStream() { return ErrFile ? *ErrFile : errs(); }

  void message(StringRef Kind, StringRef File, unsigned Line,
               const Twine &Msg) {
    if (Kind == "warning" && Opts.NoWarn)
      return;
    if (Kind == "error")
      ++Errors;
    raw_ostream &OS = diagStream();
    if (!File.empty()) {
      OS << File;
      if (Line)
        OS << "(" << Line << ")";
      OS << " : ";
    } else {
      OS << ProgName << ": ";
    }
    OS << Kind << ": " << Msg << "\n";
    if (Trans && Line)
      if (const std::string *Src = Trans->getSourceLine(File, Line))
        OS << " " << *Src << "\n";
    OS.flush();
  }

  void error(const Twine &Msg) { message("error", "", 0, Msg); }
  void warning(const Twine &Msg) { message("warning", "", 0, Msg); }

  bool parseArgs(ArrayRef<const char *> Argv);
  // Takes the source and object file names from PositionalArgs.
  bool takePositional();
  std::vector<std::string> PositionalArgs;
  void checkUndefined(const MCContext &Ctx, const armasm::Translator &T);
  void clearFunctionTypes(SmallVectorImpl<char> &ObjBuf,
                          const armasm::Translator &T);
  bool writeListing(MCContext &Ctx, const MCAssembler &Asm, StringRef ObjData,
                    const armasm::Translator &T);
  bool assemble(StringRef Source);
};

// Options that take a value. Keys are lower case, without the leading - or /.
enum class OptKind {
  None,
  Output,
  Include,
  Predefine,
  Via,
  Errors,
  Machine,
  Debug,
  DebugDwarf,
  Help,
  NoLogo,
  NoWarn,
  NoEsc,
  Ignore,
  List,
  IgnoredGlued, // -gh:..., -guard:..., -sourcelink:..., ...
  Arm32Only,
  EmitGnu,
};

struct OptDesc {
  const char *Name;
  OptKind Kind;
  bool TakesValue; // value may follow as the next argument
};

const OptDesc OptTable[] = {
    {"o", OptKind::Output, true},
    {"i", OptKind::Include, true},
    {"predefine", OptKind::Predefine, true},
    {"pd", OptKind::Predefine, true},
    {"via", OptKind::Via, true},
    {"errors", OptKind::Errors, true},
    {"e", OptKind::Errors, true},
    {"machine", OptKind::Machine, true},
    {"g", OptKind::Debug, false},
    {"gdwarf", OptKind::DebugDwarf, false},
    {"help", OptKind::Help, false},
    {"h", OptKind::Help, false},
    {"?", OptKind::Help, false},
    {"nologo", OptKind::NoLogo, false},
    {"nowarn", OptKind::NoWarn, false},
    {"now", OptKind::NoWarn, false},
    {"noesc", OptKind::NoEsc, false},
    {"noe", OptKind::NoEsc, false},
    {"ignore", OptKind::Ignore, true},
    {"list", OptKind::List, false},
    {"16", OptKind::Arm32Only, false},
    {"32", OptKind::Arm32Only, false},
    {"coff_thumb2_only", OptKind::Arm32Only, false},
    {"oldit", OptKind::Arm32Only, false},
    {"interwork", OptKind::Arm32Only, false},
    {"apcs", OptKind::Arm32Only, true},
    {"emit-gnu-asm", OptKind::EmitGnu, false},
};

const char *const GluedPrefixes[] = {
    "guard:", "funcoverride:", "errorreport:", "machine:"};

const OptDesc *findOpt(StringRef Name) {
  for (const OptDesc &D : OptTable)
    if (Name.equals_insensitive(D.Name))
      return &D;
  return nullptr;
}

} // namespace

bool Driver::parseArgs(ArrayRef<const char *> Argv) {
  // File names from -via files take their place in the command line.
  std::vector<std::string> &Positional = PositionalArgs;
  for (size_t I = 0; I < Argv.size(); ++I) {
    StringRef A = Argv[I];
    if (A.empty())
      continue;
    bool Dash = A[0] == '-';
    bool Slash = A[0] == '/';
    // Outside Windows, /path/to/file is a file name, not an option, even
    // where it starts like one (/opt, /include).
    if (Slash && !Triple(sys::getProcessTriple()).isOSWindows() &&
        (A.drop_front().contains('/') || sys::fs::exists(A))) {
      Positional.push_back(A.str());
      continue;
    }
    if (!Dash && !Slash) {
      Positional.push_back(A.str());
      continue;
    }
    StringRef Body = A.drop_front();
    StringRef Name = Body, Glued;
    const OptDesc *D = findOpt(Name);
    if (!D) {
      // -machine:ARM64 and similar spellings with a colon.
      size_t Colon = Body.find(':');
      if (Colon != StringRef::npos && findOpt(Body.substr(0, Colon)) &&
          findOpt(Body.substr(0, Colon))->TakesValue) {
        D = findOpt(Body.substr(0, Colon));
        Glued = Body.substr(Colon + 1);
      }
    }
    if (!D) {
      // Single-letter options with the value glued on: -ifoo, -ofoo.obj
      if (Body.size() > 1 &&
          (toLower(Body[0]) == 'o' || toLower(Body[0]) == 'i')) {
        D = findOpt(Body.substr(0, 1));
        Glued = Body.drop_front();
        // -interwork and the like are not -i with a directory glued on.
        // The value may be a list separated by ';'.
        if (D->Kind == OptKind::Include) {
          SmallVector<StringRef, 4> Dirs;
          Glued.split(Dirs, ';', -1, false);
          for (StringRef Dir : Dirs)
            if (!Dir.trim().empty() && !sys::fs::is_directory(Dir.trim()))
              warning("include directory '" + Dir.trim() + "' from '" + A +
                      "' does not exist");
        }
      }
    }
    if (!D && Body.starts_with_insensitive("undefined:")) {
      StringRef Mode = Body.substr(strlen("undefined:"));
      if (Mode.equals_insensitive("error")) {
        Opts.UndefinedIsError = true;
      } else if (Mode.equals_insensitive("warn")) {
        Opts.UndefinedIsError = false;
      } else {
        error("unsupported value in '" + A +
              "'; use -undefined:warn or "
              "-undefined:error");
        return false;
      }
      continue;
    }
    if (!D && Body.starts_with_insensitive("gh:")) {
      StringRef Alg = Body.substr(3);
      if (Alg.equals_insensitive("sha1")) {
        Opts.ChecksumSHA1 = true;
      } else if (Alg.equals_insensitive("sha256")) {
        Opts.ChecksumSHA1 = false;
      } else {
        error("unsupported checksum algorithm in '" + A +
              "'; use -gh:SHA1 or -gh:SHA256");
        return false;
      }
      continue;
    }
    if (!D && Body.starts_with_insensitive("sourcelink:")) {
      Opts.SourceLink = Body.substr(strlen("sourcelink:")).str();
      if (Opts.SourceLink.empty()) {
        error("option '" + A + "' needs a file name");
        return false;
      }
      continue;
    }
    if (!D && Body.equals_insensitive("guard:ehcont")) {
      Opts.EhCont = true;
      continue;
    }
    if (!D && Body.equals_insensitive("guard:ehcont-")) {
      Opts.EhCont = false;
      continue;
    }
    if (!D) {
      bool Ignored = false;
      for (const char *P : GluedPrefixes) {
        if (Body.starts_with_insensitive(P)) {
          Ignored = true;
          if (StringRef(P) == "machine:") {
            D = findOpt("machine");
            Glued = Body.substr(strlen(P));
          }
          break;
        }
      }
      if (Ignored && !D) {
        warning("option '" + A + "' is not supported and is ignored");
        continue;
      }
    }
    if (!D) {
      // A path starting with '/' on non-Windows hosts.
      if (Slash) {
        Positional.push_back(A.str());
        continue;
      }
      error("unknown option '" + A + "'");
      return false;
    }
    std::string Value;
    if (D->TakesValue) {
      if (!Glued.empty()) {
        Value = Glued.str();
      } else if (I + 1 < Argv.size()) {
        Value = Argv[++I];
      } else {
        error("option '" + A + "' needs a value");
        return false;
      }
    }
    switch (D->Kind) {
    case OptKind::Output:
      Opts.Output = Value;
      break;
    case OptKind::Include: {
      SmallVector<StringRef, 4> Dirs;
      StringRef(Value).split(Dirs, ';', -1, false);
      for (StringRef Dir : Dirs)
        if (!Dir.trim().empty())
          Opts.IncludeDirs.push_back(Dir.trim().str());
      break;
    }
    case OptKind::Predefine:
      Opts.Predefines.push_back(Value);
      break;
    case OptKind::Via: {
      if (++ViaDepth > 16) {
        error("-via files nested too deeply");
        return false;
      }
      auto Buf = MemoryBuffer::getFile(Value, /*IsText=*/true);
      if (!Buf) {
        error("cannot read via file '" + Value +
              "': " + Buf.getError().message());
        return false;
      }
      SmallVector<const char *, 16> More;
      StringRef Text = (*Buf)->getBuffer();
      if (Text.starts_with("\xEF\xBB\xBF"))
        Text = Text.drop_front(3);
      cl::TokenizeWindowsCommandLine(Text, Saver, More);
      if (!parseArgs(More))
        return false;
      --ViaDepth;
      break;
    }
    case OptKind::Errors:
      Opts.ErrorFile = Value;
      break;
    case OptKind::Machine:
      if (StringRef(Value).equals_insensitive("arm64"))
        Opts.Arm64EC = false;
      else if (StringRef(Value).equals_insensitive("arm64ec"))
        Opts.Arm64EC = true;
      else {
        error("unsupported machine '" + Value + "'; use ARM64 or ARM64EC");
        return false;
      }
      break;
    case OptKind::Debug:
      Opts.Debug = true;
      Opts.Dwarf = false;
      break;
    case OptKind::DebugDwarf:
      Opts.Debug = true;
      Opts.Dwarf = true;
      break;
    case OptKind::Help:
      Opts.Help = true;
      break;
    case OptKind::NoLogo:
      Opts.NoLogo = true;
      break;
    case OptKind::NoWarn:
      Opts.NoWarn = true;
      break;
    case OptKind::NoEsc:
      Opts.NoEscapes = true;
      break;
    case OptKind::Ignore:
      break;
    case OptKind::List:
      // An optional listing file name may follow: any name that is not an
      // option and not the source or object file.
      Opts.List = true;
      if (I + 1 < Argv.size()) {
        StringRef Next = Argv[I + 1];
        StringRef Ext = sys::path::extension(Next);
        if (!Next.empty() && Next[0] != '-' &&
            !(Next[0] == '/' &&
              Triple(sys::getProcessTriple()).isOSWindows()) &&
            !Ext.equals_insensitive(".asm") && !Ext.equals_insensitive(".s") &&
            !Ext.equals_insensitive(".obj") && !Ext.equals_insensitive(".o"))
          Opts.ListFile = Argv[++I];
      }
      break;
    case OptKind::IgnoredGlued:
      break;
    case OptKind::Arm32Only:
      error("option '" + A + "' is only supported by the 32-bit armasm");
      return false;
    case OptKind::EmitGnu:
      Opts.EmitGnu = true;
      break;
    case OptKind::None:
      break;
    }
  }
  return true;
}

bool Driver::takePositional() {
  std::vector<std::string> &Positional = PositionalArgs;
  if (!Positional.empty()) {
    Opts.Input = Positional[0];
    if (Positional.size() > 1) {
      if (!Opts.Output.empty() && Opts.Output != Positional[1]) {
        error("output file given twice");
        return false;
      }
      Opts.Output = Positional[1];
    }
    if (Positional.size() > 2) {
      error("too many file names on the command line");
      return false;
    }
  }
  return true;
}

// armasm64 wants every external symbol declared with IMPORT or EXTERN; MC
// quietly treats any undefined name as external, which hides typos until
// link time. Report them here, in source order.
void Driver::checkUndefined(const MCContext &Ctx, const armasm::Translator &T) {
  struct Use {
    std::string Name, File;
    unsigned Line;
  };
  std::vector<Use> Uses;
  for (const auto &E : Ctx.getSymbols()) {
    const MCSymbol *S = E.second.Symbol;
    if (!S || S->isTemporary() || S->isVariable() || S->isCommon() ||
        !S->isUndefined())
      continue;
    StringRef Name = S->getName();
    if (Name.starts_with("@") || T.isImported(Name))
      continue;
    Use U{Name.str(), "", 0};
    T.getFirstUse(Name, U.File, U.Line);
    Uses.push_back(std::move(U));
  }
  llvm::sort(Uses, [](const Use &A, const Use &B) {
    return std::tie(A.File, A.Line, A.Name) < std::tie(B.File, B.Line, B.Name);
  });
  for (const Use &U : Uses)
    message(Opts.UndefinedIsError ? "error" : "warning", U.File, U.Line,
            "symbol '" + U.Name +
                "' is not defined and not declared with IMPORT or EXTERN");
}

static std::string hexText(uint64_t V, unsigned Digits) {
  std::string R = utohexstr(V, /*LowerCase=*/false);
  if (R.size() < Digits)
    R.insert(0, Digits - R.size(), '0');
  return R;
}

// Writes the listing file: every source line in the order it was assembled,
// with the offset and bytes it produced. The bytes come from the finished
// object, so relocated fields read as the linker will see them before it
// applies the relocations.
// Write type 0 for the symbols that have the function type only to keep
// branches to them as relocations; see Translator::dropsFunctionType.
void Driver::clearFunctionTypes(SmallVectorImpl<char> &ObjBuf,
                                const armasm::Translator &T) {
  StringRef Data(ObjBuf.data(), ObjBuf.size());
  auto ObjOrErr = object::COFFObjectFile::create(MemoryBufferRef(Data, ""));
  if (!ObjOrErr) {
    consumeError(ObjOrErr.takeError());
    return;
  }
  object::COFFObjectFile &Obj = **ObjOrErr;
  size_t EntSize = Obj.getSymbolTableEntrySize();
  // The type field follows the name, value and section number.
  size_t TypeOff = EntSize == sizeof(object::coff_symbol32) ? 16 : 14;
  uint32_t N = Obj.getNumberOfSymbols();
  for (uint32_t I = 0; I < N; ++I) {
    Expected<object::COFFSymbolRef> Sym = Obj.getSymbol(I);
    if (!Sym) {
      consumeError(Sym.takeError());
      return;
    }
    I += Sym->getNumberOfAuxSymbols();
    if (!Sym->isFunctionDefinition() &&
        Sym->getComplexType() != COFF::IMAGE_SYM_DTYPE_FUNCTION)
      continue;
    Expected<StringRef> Name = Obj.getSymbolName(*Sym);
    if (!Name) {
      consumeError(Name.takeError());
      continue;
    }
    if (!T.dropsFunctionType(*Name))
      continue;
    size_t Off = reinterpret_cast<const char *>(Sym->getRawPtr()) -
                 Data.data() + TypeOff;
    support::endian::write16le(ObjBuf.data() + Off, 0);
  }
}

bool Driver::writeListing(MCContext &Ctx, const MCAssembler &Asm,
                          StringRef ObjData, const armasm::Translator &T) {
  struct SecData {
    ArrayRef<uint8_t> Bytes;
    bool Code = false;
    bool Virtual = false;
  };
  std::map<std::pair<std::string, std::string>, SecData> Sections;
  auto ObjOrErr = object::ObjectFile::createCOFFObjectFile(
      MemoryBufferRef(ObjData, Opts.Output));
  if (!ObjOrErr) {
    error("cannot read the object back for the listing: " +
          toString(ObjOrErr.takeError()));
    return false;
  }
  const object::COFFObjectFile &Obj = **ObjOrErr;
  unsigned NumSec = Obj.getNumberOfSections();
  // The COMDAT key of a section is the first symbol after its section
  // symbol that is defined in it.
  // An associative section goes by the key of the section it is associated
  // with, as MC names it.
  std::vector<std::string> Keys(NumSec + 1);
  std::vector<bool> HaveKey(NumSec + 1, false);
  std::vector<unsigned> AssocOf(NumSec + 1, 0);
  for (uint32_t I = 0, N = Obj.getNumberOfSymbols(); I < N; ++I) {
    Expected<object::COFFSymbolRef> Sym = Obj.getSymbol(I);
    if (!Sym) {
      consumeError(Sym.takeError());
      break;
    }
    int32_t SecNum = Sym->getSectionNumber();
    if (Sym->isSectionDefinition() && SecNum > 0 &&
        (unsigned)SecNum <= NumSec && Sym->getNumberOfAuxSymbols()) {
      const object::coff_aux_section_definition *Def = nullptr;
      if (Error E = Obj.getAuxSymbol(I + 1, Def))
        consumeError(std::move(E));
      else if (Def && Def->Selection == COFF::IMAGE_COMDAT_SELECT_ASSOCIATIVE)
        AssocOf[SecNum] = Def->getNumber(Obj.getSymbolTableEntrySize() ==
                                         sizeof(object::coff_symbol32));
    }
    if (SecNum > 0 && (unsigned)SecNum <= NumSec && !HaveKey[SecNum] &&
        !Sym->isSectionDefinition()) {
      if (Expected<StringRef> Name = Obj.getSymbolName(*Sym)) {
        Keys[SecNum] = Name->str();
        HaveKey[SecNum] = true;
      } else {
        consumeError(Name.takeError());
      }
    }
    I += Sym->getNumberOfAuxSymbols();
  }
  for (unsigned I = 1; I <= NumSec; ++I)
    if (AssocOf[I] && AssocOf[I] <= NumSec)
      Keys[I] = Keys[AssocOf[I]];
  for (unsigned I = 1; I <= NumSec; ++I) {
    Expected<const object::coff_section *> Sec = Obj.getSection(I);
    if (!Sec) {
      consumeError(Sec.takeError());
      continue;
    }
    Expected<StringRef> Name = Obj.getSectionName(*Sec);
    if (!Name) {
      consumeError(Name.takeError());
      continue;
    }
    SecData D;
    uint32_t Ch = (*Sec)->Characteristics;
    D.Code = Ch & COFF::IMAGE_SCN_CNT_CODE;
    D.Virtual = Ch & COFF::IMAGE_SCN_CNT_UNINITIALIZED_DATA;
    if (!D.Virtual)
      if (Error E = Obj.getSectionContents(*Sec, D.Bytes))
        consumeError(std::move(E));
    std::string Key = (Ch & COFF::IMAGE_SCN_LNK_COMDAT) ? Keys[I] : "";
    Sections[{Name->str(), Key}] = D;
  }

  std::error_code EC;
  raw_fd_ostream OS(Opts.ListFile, EC, sys::fs::OF_Text);
  if (EC) {
    error("cannot open listing file '" + Opts.ListFile + "': " + EC.message());
    return false;
  }
  OS << "LLVM armasm64-compatible assembler listing\n"
     << "Source: " << Opts.Input << "\n"
     << "Object: " << Opts.Output << "\n";
  std::string PrevFile = "\x01", PrevSec = "\x01";
  const unsigned MaxRows = 16;
  for (const armasm::ListingLine &L : T.getListing()) {
    if (L.File != PrevFile) {
      OS << "\n; " << L.File << "\n";
      PrevFile = L.File;
    }
    const std::string *Src = T.getSourceLine(L.File, L.Line);
    StringRef Text = !StringRef(L.Text).trim().empty() ? StringRef(L.Text)
                     : Src                             ? StringRef(*Src)
                                                       : StringRef();
    char Flag = L.MacroDepth ? '+' : L.Skipped ? '-' : ' ';
    std::vector<std::string> Rows; // offset and code column of each row
    if (L.Label >= 0) {
      MCSymbol *Begin = Ctx.lookupSymbol(".Larmasm_lst" + Twine(L.Label));
      MCSymbol *End = Ctx.lookupSymbol(".Larmasm_lste" + Twine(L.Label));
      uint64_t B = 0, E = 0;
      if (Begin && End && Begin->isInSection() && End->isInSection() &&
          &Begin->getSection() == &End->getSection() &&
          Asm.getSymbolOffset(*Begin, B) && Asm.getSymbolOffset(*End, E) &&
          E >= B) {
        const auto &MS =
            static_cast<const MCSectionCOFF &>(Begin->getSection());
        std::string Key =
            MS.getCOMDATSymbol() ? MS.getCOMDATSymbol()->getName().str() : "";
        std::string SecName =
            MS.getName().str() + (Key.empty() ? "" : " (COMDAT " + Key + ")");
        if (SecName != PrevSec) {
          OS << "                          ; section " << SecName << "\n";
          PrevSec = SecName;
        }
        auto It = Sections.find({MS.getName().str(), Key});
        const SecData *D = It == Sections.end() ? nullptr : &It->second;
        uint64_t Size = E - B;
        if (!D || D->Virtual || B + Size > D->Bytes.size()) {
          Rows.push_back(hexText(B, 8) +
                         (Size ? " (" + utostr(Size) + " bytes)" : ""));
        } else {
          for (uint64_t Off = B; Off < B + Size && Rows.size() < MaxRows;) {
            std::string Code;
            uint64_t N = std::min<uint64_t>(4, B + Size - Off);
            if (D->Code && N == 4) {
              uint32_t W = support::endian::read32le(&D->Bytes[Off]);
              Code = hexText(W, 8);
            } else {
              for (uint64_t K = 0; K < N; ++K) {
                if (K)
                  Code += ' ';
                Code += hexText(D->Bytes[Off + K], 2);
              }
            }
            Rows.push_back(hexText(Off, 8) + " " + Code);
            Off += N;
            if (Rows.size() == MaxRows && Off < B + Size)
              Rows.push_back("         ... " + utostr(B + Size - Off) +
                             " more bytes");
          }
        }
      }
    }
    std::string First = Rows.empty() ? "" : Rows[0];
    OS << format("%5u", L.Line) << Flag << ' ' << left_justify(First, 21)
       << Text << "\n";
    for (size_t R = 1; R < Rows.size(); ++R)
      OS << "       " << Rows[R] << "\n";
  }
  return true;
}

bool Driver::assemble(StringRef Source) {
  // Translate armasm syntax into GNU syntax.
  armasm::TranslatorOptions TO;
  TO.IncludeDirs = Opts.IncludeDirs;
  TO.Predefines = Opts.Predefines;
  TO.NoEscapes = Opts.NoEscapes;
  TO.CodeView = Opts.Debug && !Opts.Dwarf && !Opts.EmitGnu;
  TO.CodeViewObjInfo = !Opts.Debug && !Opts.EmitGnu;
  TO.ChecksumSHA1 = Opts.ChecksumSHA1;
  TO.ObjectName = Opts.Output;
  TO.Arm64EC = Opts.Arm64EC;
  TO.Listing = Opts.List && !Opts.EmitGnu;
  TO.SourceLink = Opts.SourceLinkText;
  armasm::Translator T(TO, [&](const armasm::Diagnostic &D) {
    StringRef Kind = D.K == armasm::Diagnostic::Error     ? "error"
                     : D.K == armasm::Diagnostic::Warning ? "warning"
                                                          : "note";
    message(Kind, D.File, D.Line, D.Message);
  });
  Trans = &T;
  std::string Translated;
  T.run(Opts.Input, Source, Translated);
  if (Errors)
    return false;
  if (Opts.EmitGnu) {
    outs() << Translated;
    return true;
  }

  Triple TheTriple(Opts.Arm64EC ? "arm64ec-pc-windows-msvc"
                                : "aarch64-pc-windows-msvc");
  std::string Err;
  const Target *TheTarget = TargetRegistry::lookupTarget(TheTriple, Err);
  if (!TheTarget) {
    error("AArch64 target is not available: " + Err);
    return false;
  }

  SourceMgr SrcMgr;
  SrcMgr.setVirtualFileSystem(vfs::getRealFileSystem());
  SrcMgr.setIncludeDirs(Opts.IncludeDirs);
  SrcMgr.AddNewSourceBuffer(
      MemoryBuffer::getMemBufferCopy(Translated, Opts.Input), SMLoc());
  // Map each line of the translated text back to its source line, using the
  // line markers the translator wrote.
  LineMap.clear();
  {
    std::string File = Opts.Input;
    unsigned Next = 1;
    SmallVector<StringRef, 0> Lines;
    StringRef(Translated).split(Lines, '\n');
    for (StringRef L : Lines) {
      unsigned N = 0;
      if (L.starts_with("# ")) {
        StringRef Rest = L.drop_front(2);
        StringRef Num = Rest.take_while(isDigit);
        Rest = Rest.drop_front(Num.size());
        if (!Num.getAsInteger(10, N) && Rest.starts_with(" \"") &&
            Rest.ends_with("\"")) {
          File = Rest.drop_front(2).drop_back().str();
          Next = N;
          LineMap.push_back({File, 0});
          continue;
        }
      }
      LineMap.push_back({File, Next++});
    }
  }
  auto Handle = [this](const SMDiagnostic &D) {
    StringRef Kind = D.getKind() == SourceMgr::DK_Error     ? "error"
                     : D.getKind() == SourceMgr::DK_Warning ? "warning"
                                                            : "note";
    std::string File = D.getFilename().str();
    unsigned Line = D.getLineNo() > 0 ? D.getLineNo() : 0;
    if (File == Opts.Input && Line && Line <= LineMap.size()) {
      File = LineMap[Line - 1].first;
      Line = LineMap[Line - 1].second;
    }
    message(Kind, File, Line, D.getMessage());
  };
  SrcMgr.setDiagHandler(
      [](const SMDiagnostic &D, void *Ctx) {
        (*static_cast<decltype(Handle) *>(Ctx))(D);
      },
      &Handle);

  MCTargetOptions MCOptions;
  std::unique_ptr<MCRegisterInfo> MRI(TheTarget->createMCRegInfo(TheTriple));
  std::unique_ptr<MCAsmInfo> MAI(
      TheTarget->createMCAsmInfo(*MRI, TheTriple, MCOptions));
  std::unique_ptr<MCInstrInfo> MCII(TheTarget->createMCInstrInfo());
  // Every architecture extension (LSE, CRC, AES, SHA, dot product, FP16,
  // RCPC, SVE and the rest): armasm64 has no option to pick them, and source
  // written for it uses them freely.
  std::unique_ptr<MCSubtargetInfo> STI(
      TheTarget->createMCSubtargetInfo(TheTriple, "", "+all"));
  if (!MRI || !MAI || !MCII || !STI) {
    error("unable to create the AArch64 target description");
    return false;
  }

  MCContext Ctx(TheTriple, *MAI, *MRI, *STI, &SrcMgr);
  std::unique_ptr<MCObjectFileInfo> MOFI(
      TheTarget->createMCObjectFileInfo(Ctx, /*PIC=*/false));
  Ctx.setObjectFileInfo(MOFI.get());
  SmallString<128> CWD;
  if (!sys::fs::current_path(CWD))
    Ctx.setCompilationDir(CWD);
  Ctx.setMainFileName(Opts.Input);
  Ctx.setDiagnosticHandler(
      [&Handle](const SMDiagnostic &D, bool, const SourceMgr &,
                std::vector<const MDNode *> &) { Handle(D); });
  bool Dwarf = Opts.Debug && Opts.Dwarf;
  if (Dwarf) {
    Ctx.setGenDwarfForAssembly(true);
    Ctx.setDwarfVersion(4);
    Ctx.setGenDwarfRootFile(Opts.Input, Source);
  }

  // The object is written to memory first so the listing can read it back.
  SmallString<0> ObjBuf;
  raw_svector_ostream ObjOS(ObjBuf);

  MCCodeEmitter *CE = TheTarget->createMCCodeEmitter(*MCII, Ctx);
  MCAsmBackend *MAB = TheTarget->createMCAsmBackend(*STI, *MRI, MCOptions);
  std::unique_ptr<MCStreamer> Str(TheTarget->createMCObjectStreamer(
      TheTriple, Ctx, std::unique_ptr<MCAsmBackend>(MAB),
      MAB->createObjectWriter(ObjOS), std::unique_ptr<MCCodeEmitter>(CE),
      *STI));

  // @feat.00 is a static absolute symbol read by the linker, as compilers
  // emit it. Hand-written assembly has no EH continuation targets, so with
  // -guard:ehcont the object can say it is compatible.
  MCSymbol *Feat00 = Ctx.getOrCreateSymbol("@feat.00");
  Str->beginCOFFSymbolDef(Feat00);
  Str->emitCOFFSymbolStorageClass(COFF::IMAGE_SYM_CLASS_STATIC);
  Str->emitCOFFSymbolType(COFF::IMAGE_SYM_DTYPE_NULL);
  Str->endCOFFSymbolDef();
  int64_t Feat00Flags = Opts.EhCont ? COFF::Feat00Flags::GuardEHCont : 0;
  Str->emitAssignment(Feat00, MCConstantExpr::create(Feat00Flags, Ctx));

  std::unique_ptr<MCAsmParser> Parser(
      createMCAsmParser(SrcMgr, Ctx, *Str, *MAI));
  std::unique_ptr<MCTargetAsmParser> TAP(
      TheTarget->createMCAsmParser(*STI, *Parser, *MCII));
  if (!TAP) {
    error("the AArch64 target cannot parse assembly");
    return false;
  }
  Parser->setTargetParser(*TAP);
  // armasm64 keeps a reference to a weak external with an alias on the weak
  // symbol. MC does that for an alias that is marked a weak external, as
  // .weakref makes on ELF; COFF assembly has no such directive.
  for (const std::string &W : T.weakAliasSymbols())
    static_cast<MCSymbolCOFF *>(Ctx.getOrCreateSymbol(W))
        ->setIsWeakExternal(true);
  bool Failed = Parser->Run(/*NoInitialTextSection=*/!Dwarf);
  if (Failed || Errors)
    return false;
  checkUndefined(Ctx, T);
  if (Errors)
    return false;

  clearFunctionTypes(ObjBuf, T);

  std::error_code EC;
  ToolOutputFile Out(Opts.Output, EC, sys::fs::OF_None);
  if (EC) {
    error("cannot open '" + Opts.Output + "': " + EC.message());
    return false;
  }
  Out.os() << ObjBuf;
  Out.os().flush();
  if (Out.os().has_error()) {
    error("cannot write '" + Opts.Output + "'");
    Out.os().clear_error();
    return false;
  }
  if (Opts.List) {
    auto &OStr = static_cast<MCObjectStreamer &>(*Str);
    if (!writeListing(Ctx, OStr.getAssembler(), ObjBuf, T))
      return false;
  }
  Out.keep();
  return true;
}

int Driver::run(ArrayRef<const char *> Argv) {
  if (!parseArgs(Argv) || !takePositional())
    return 1;
  if (!Opts.ErrorFile.empty()) {
    std::error_code EC;
    ErrFile = std::make_unique<raw_fd_ostream>(Opts.ErrorFile, EC,
                                               sys::fs::OF_TextWithCRLF);
    if (EC) {
      ErrFile.reset();
      error("cannot open error file '" + Opts.ErrorFile + "': " + EC.message());
      return 1;
    }
  }
  if (!Opts.NoLogo)
    outs() << "LLVM armasm64-compatible assembler\n";
  if (Opts.Help) {
    outs() << HelpText;
    return 0;
  }
  if (Opts.Input.empty()) {
    error("no source file given");
    outs() << HelpText;
    return 1;
  }
  if (Opts.Output.empty()) {
    SmallString<128> Obj(sys::path::filename(Opts.Input));
    sys::path::replace_extension(Obj, ".obj");
    Opts.Output = std::string(Obj);
  }
  if (Opts.List && Opts.ListFile.empty()) {
    SmallString<128> Lst(sys::path::filename(Opts.Input));
    sys::path::replace_extension(Lst, ".lst");
    Opts.ListFile = std::string(Lst);
  }
  if (!Opts.SourceLink.empty()) {
    // With -g the text goes in .debug$T as armasm64 writes it, without the
    // line break at the end of the file.
    auto SL = MemoryBuffer::getFile(Opts.SourceLink, /*IsText=*/true);
    if (!SL) {
      error("cannot read Source Link file '" + Opts.SourceLink +
            "': " + SL.getError().message());
      return 1;
    }
    Opts.SourceLinkText = (*SL)->getBuffer().rtrim("\r\n").str();
  }
  auto Buf = MemoryBuffer::getFileOrSTDIN(Opts.Input, /*IsText=*/false,
                                          /*RequiresNullTerminator=*/false);
  if (!Buf) {
    error("cannot open source file '" + Opts.Input +
          "': " + Buf.getError().message());
    return 1;
  }
  return assemble((*Buf)->getBuffer()) ? 0 : 1;
}

int main(int argc, char **argv) {
  InitLLVM X(argc, argv);
  InitializeAllTargetInfos();
  InitializeAllTargetMCs();
  InitializeAllAsmParsers();
  Driver D(sys::path::stem(argv[0]));
  return D.run(ArrayRef<const char *>(argv + 1, argv + argc));
}
