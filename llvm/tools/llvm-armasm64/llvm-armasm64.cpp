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
#include "llvm/MC/MCCodeEmitter.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCObjectFileInfo.h"
#include "llvm/MC/MCObjectWriter.h"
#include "llvm/MC/MCParser/MCAsmParser.h"
#include "llvm/MC/MCParser/MCTargetAsmParser.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCStreamer.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCSymbol.h"
#include "llvm/MC/MCTargetOptions.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/StringSaver.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/ToolOutputFile.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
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
    "  -errors <file>          Write diagnostics to <file> (also -e)\n"
    "  -g                      Generate debug information (DWARF)\n"
    "  -help                   Show this help (also -h, -?)\n"
    "  -i <dir>[;<dir>...]     Add directories to the include search path\n"
    "  -machine <ARM64|ARM64EC> Select the target machine\n"
    "  -noesc                  Do not treat backslash as an escape in "
    "strings\n"
    "  -nologo                 Do not print the banner\n"
    "  -nowarn                 Do not print warnings\n"
    "  -o <file>               Name of the object file\n"
    "  -predefine \"<directive>\" Run a SETA, SETL or SETS directive first "
    "(also -pd)\n"
    "  -via <file>             Read more options from <file>\n"
    "  -emit-gnu-asm           Print the translated GNU syntax and stop "
    "(LLVM extension)\n"
    "\n"
    "  -guard:ehcont[-]        Mark the object as EH continuation guard "
    "compatible\n"
    "  -undefined:<warn|error> Report symbols that are used but neither "
    "defined\n"
    "                          nor declared with IMPORT or EXTERN as "
    "warnings\n"
    "                          (default) or errors (LLVM extension)\n"
    "\n"
    "Accepted for compatibility (ignored with a warning): -gh:<alg>,\n"
    "-ignore <n>, -list [file], -sourcelink:<file>, -funcOverride:<name>,\n"
    "-errorReport:<mode>.\n";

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
  void checkUndefined(const MCContext &Ctx, const armasm::Translator &T);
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
    {"emit-gnu-asm", OptKind::EmitGnu, false},
};

const char *const GluedPrefixes[] = {
    "gh:",           "guard:",       "sourcelink:",
    "funcoverride:", "errorreport:", "machine:"};

const OptDesc *findOpt(StringRef Name) {
  for (const OptDesc &D : OptTable)
    if (Name.equals_insensitive(D.Name))
      return &D;
  return nullptr;
}

} // namespace

bool Driver::parseArgs(ArrayRef<const char *> Argv) {
  std::vector<std::string> Positional;
  for (size_t I = 0; I < Argv.size(); ++I) {
    StringRef A = Argv[I];
    if (A.empty())
      continue;
    bool Dash = A[0] == '-';
    bool Slash = A[0] == '/';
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
      // An optional listing file name may follow.
      if (I + 1 < Argv.size() && Argv[I + 1][0] != '-' &&
          StringRef(Argv[I + 1]).ends_with_insensitive(".lst"))
        ++I;
      warning("listing files are not supported; -list is ignored");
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
  if (!Positional.empty()) {
    if (!Opts.Input.empty()) {
      Positional.insert(Positional.begin(), Opts.Input);
    }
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

bool Driver::assemble(StringRef Source) {
  // Translate armasm syntax into GNU syntax.
  armasm::TranslatorOptions TO;
  TO.IncludeDirs = Opts.IncludeDirs;
  TO.Predefines = Opts.Predefines;
  TO.NoEscapes = Opts.NoEscapes;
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
  std::unique_ptr<MCSubtargetInfo> STI(
      TheTarget->createMCSubtargetInfo(TheTriple, "", ""));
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
  if (Opts.Debug) {
    Ctx.setGenDwarfForAssembly(true);
    Ctx.setDwarfVersion(4);
    Ctx.setGenDwarfRootFile(Opts.Input, Source);
  }

  std::error_code EC;
  auto Out =
      std::make_unique<ToolOutputFile>(Opts.Output, EC, sys::fs::OF_None);
  if (EC) {
    error("cannot open '" + Opts.Output + "': " + EC.message());
    return false;
  }

  MCCodeEmitter *CE = TheTarget->createMCCodeEmitter(*MCII, Ctx);
  MCAsmBackend *MAB = TheTarget->createMCAsmBackend(*STI, *MRI, MCOptions);
  std::unique_ptr<MCStreamer> Str(TheTarget->createMCObjectStreamer(
      TheTriple, Ctx, std::unique_ptr<MCAsmBackend>(MAB),
      MAB->createObjectWriter(Out->os()), std::unique_ptr<MCCodeEmitter>(CE),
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
  bool Failed = Parser->Run(/*NoInitialTextSection=*/!Opts.Debug);
  if (Failed || Errors)
    return false;
  checkUndefined(Ctx, T);
  if (Errors)
    return false;
  Out->keep();
  return true;
}

int Driver::run(ArrayRef<const char *> Argv) {
  if (!parseArgs(Argv))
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
