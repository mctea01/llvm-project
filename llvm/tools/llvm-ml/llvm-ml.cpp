//===-- llvm-ml.cpp - masm-compatible assembler -----------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A simple driver around MasmParser; based on llvm-mc.
//
//===----------------------------------------------------------------------===//

#include "MLOutput.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/MC/MCAsmBackend.h"
#include "llvm/MC/MCAsmInfo.h"
#include "llvm/MC/MCCodeEmitter.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCInstPrinter.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCObjectFileInfo.h"
#include "llvm/MC/MCObjectWriter.h"
#include "llvm/MC/MCParser/AsmLexer.h"
#include "llvm/MC/MCParser/MCTargetAsmParser.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCStreamer.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCSymbol.h"
#include "llvm/MC/MCTargetOptionsCommandFlags.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Option/Arg.h"
#include "llvm/Option/ArgList.h"
#include "llvm/Option/Option.h"
#include "llvm/Support/Compression.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/FileUtilities.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/FormattedStream.h"
#include "llvm/Support/LLVMDriver.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/ToolOutputFile.h"
#include "llvm/Support/VersionTuple.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/WithColor.h"
#include "llvm/TargetParser/Host.h"
#include <ctime>
#include <optional>

using namespace llvm;
using namespace llvm::opt;

namespace {

enum ID {
  OPT_INVALID = 0, // This is not an option ID.
#define OPTION(...) LLVM_MAKE_OPT_ID(__VA_ARGS__),
#include "Opts.inc"
#undef OPTION
};

#define OPTTABLE_STR_TABLE_CODE
#include "Opts.inc"
#undef OPTTABLE_STR_TABLE_CODE

#define OPTTABLE_PREFIXES_TABLE_CODE
#include "Opts.inc"
#undef OPTTABLE_PREFIXES_TABLE_CODE

static constexpr opt::OptTable::Info InfoTable[] = {
#define OPTION(...) LLVM_CONSTRUCT_OPT_INFO(__VA_ARGS__),
#include "Opts.inc"
#undef OPTION
};

class MLOptTable : public opt::GenericOptTable {
public:
  MLOptTable()
      : opt::GenericOptTable(OptionStrTable, OptionPrefixesTable, InfoTable,
                             /*IgnoreCase=*/false) {}
};
} // namespace

static Triple GetTriple(StringRef ProgName, opt::InputArgList &Args) {
  // Figure out the target triple.
  StringRef DefaultBitness = "32";
  SmallString<255> Program = ProgName;
  sys::path::replace_extension(Program, "");
  if (StringRef(Program).ends_with_insensitive("ml64"))
    DefaultBitness = "64";

  StringRef TripleName =
      StringSwitch<StringRef>(Args.getLastArgValue(OPT_bitness, DefaultBitness))
          .Case("32", "i386-pc-windows")
          .Case("64", "x86_64-pc-windows")
          .Default("");
  return Triple(Triple::normalize(TripleName));
}

static std::unique_ptr<ToolOutputFile> GetOutputStream(StringRef Path) {
  std::error_code EC;
  auto Out = std::make_unique<ToolOutputFile>(Path, EC, sys::fs::OF_None);
  if (EC) {
    WithColor::error() << EC.message() << '\n';
    return nullptr;
  }

  return Out;
}

static int AsLexInput(SourceMgr &SrcMgr, MCAsmInfo &MAI, raw_ostream &OS) {
  AsmLexer Lexer(MAI);
  Lexer.setBuffer(SrcMgr.getMemoryBuffer(SrcMgr.getMainFileID())->getBuffer());
  Lexer.setLexMasmIntegers(true);
  Lexer.useMasmDefaultRadix(true);
  Lexer.setLexMasmHexFloats(true);
  Lexer.setLexMasmStrings(true);

  bool Error = false;
  while (Lexer.Lex().isNot(AsmToken::Eof)) {
    Lexer.getTok().dump(OS);
    OS << "\n";
    if (Lexer.getTok().getKind() == AsmToken::Error)
      Error = true;
  }

  return Error;
}

static int AssembleInput(StringRef ProgName, const Target *TheTarget,
                         SourceMgr &SrcMgr, MCContext &Ctx, MCStreamer &Str,
                         MCAsmInfo &MAI, MCSubtargetInfo &STI,
                         MCInstrInfo &MCII, MCTargetOptions &MCOptions,
                         const opt::ArgList &InputArgs,
                         ArrayRef<std::string> ExtraOptions,
                         std::vector<MasmListingRecord> *Records) {
  struct tm TM;
  time_t Timestamp;
  if (InputArgs.hasArg(OPT_timestamp)) {
    StringRef TimestampStr = InputArgs.getLastArgValue(OPT_timestamp);
    int64_t IntTimestamp;
    if (TimestampStr.getAsInteger(10, IntTimestamp)) {
      WithColor::error(errs(), ProgName)
          << "invalid timestamp '" << TimestampStr
          << "'; must be expressed in seconds since the UNIX epoch.\n";
      return 1;
    }
    Timestamp = IntTimestamp;
  } else {
    Timestamp = time(nullptr);
  }
  if (InputArgs.hasArg(OPT_utc)) {
    // Not thread-safe.
    TM = *gmtime(&Timestamp);
  } else {
    // Not thread-safe.
    TM = *localtime(&Timestamp);
  }

  std::unique_ptr<MCAsmParser> Parser(
      createMCMasmParser(SrcMgr, Ctx, Str, MAI, TM, 0));
  std::unique_ptr<MCTargetAsmParser> TAP(
      TheTarget->createMCAsmParser(STI, *Parser, MCII));

  if (!TAP) {
    WithColor::error(errs(), ProgName)
        << "this target does not support assembly parsing.\n";
    return 1;
  }

  Parser->setShowParsedOperands(InputArgs.hasArg(OPT_show_inst_operands));
  Parser->setTargetParser(*TAP);
  Parser->getLexer().setLexMasmIntegers(true);
  Parser->getLexer().useMasmDefaultRadix(true);
  Parser->getLexer().setLexMasmHexFloats(true);
  Parser->getLexer().setLexMasmStrings(true);

  auto Defines = InputArgs.getAllArgValues(OPT_define);
  for (StringRef Define : Defines) {
    const auto NameValue = Define.split('=');
    StringRef Name = NameValue.first, Value = NameValue.second;
    if (Parser->defineMacro(Name, Value)) {
      WithColor::error(errs(), ProgName)
          << "can't define macro '" << Name << "' = '" << Value << "'\n";
      return 1;
    }
  }

  // Command-line equivalents of OPTION directives.
  std::vector<std::string> Options;
  if (const opt::Arg *A = InputArgs.getLastArg(OPT_preserve_identifier_case,
                                               OPT_uppercase_identifiers,
                                               OPT_preserve_extern_case)) {
    Options.push_back(A->getOption().matches(OPT_preserve_identifier_case)
                          ? "casemap:none"
                      : A->getOption().matches(OPT_uppercase_identifiers)
                          ? "casemap:all"
                          : "casemap:notpublic");
  }
  if (const opt::Arg *A = InputArgs.getLastArg(
          OPT_pascal_conventions, OPT_c_conventions, OPT_stdcall_conventions)) {
    Options.push_back(
        A->getOption().matches(OPT_pascal_conventions) ? "language:pascal"
        : A->getOption().matches(OPT_c_conventions)    ? "language:c"
                                                       : "language:stdcall");
  }
  if (const opt::Arg *A = InputArgs.getLastArg(OPT_structure_packing)) {
    StringRef N = A->getValue();
    unsigned Align = 0;
    if (N.empty())
      Align = 8;
    else if (N.getAsInteger(10, Align) || Align == 0 || Align > 16 ||
             (Align & (Align - 1))) {
      WithColor::error(errs(), ProgName)
          << "invalid /Zp alignment '" << N << "'; expected 1, 2, 4, 8 or 16\n";
      return 1;
    }
    Options.push_back("fieldalign:" + std::to_string(Align));
  }
  if (InputArgs.hasArg(OPT_export_all_symbols))
    Options.push_back("allpublic");
  if (InputArgs.hasArg(OPT_codeview_info))
    Options.push_back("codeview");
  else if (InputArgs.hasArg(OPT_line_number_info))
    Options.push_back("codeview-lines");
  Options.insert(Options.end(), ExtraOptions.begin(), ExtraOptions.end());
  for (const std::string &O : Options) {
    if (Parser->addCommandLineOption(O)) {
      WithColor::error(errs(), ProgName)
          << "can't apply option '" << O << "'\n";
      return 1;
    }
  }

  int Res = Parser->Run(/*NoInitialTextSection=*/true);
  // OMF output marks every segment USE32.
  if (!Res && llvm::is_contained(ExtraOptions, "omf") &&
      TAP->usedMasm16BitCode()) {
    WithColor::error(errs(), ProgName)
        << "/omf supports only 32-bit segments\n";
    Res = 1;
  }
  if (Records)
    if (const std::vector<MasmListingRecord> *L = Parser->getListing())
      *Records = *L;

  return Res;
}

// ml without /c links its output. To stay compatible with existing uses of
// llvm-ml, a link only happens when a linking option is given.
static bool wantsLink(const opt::InputArgList &Args) {
  if (Args.hasArg(OPT_assemble_only))
    return false;
  return Args.hasArg(OPT_executable_file, OPT_stacksize, OPT_linker_map_file,
                     OPT_alternate_linker, OPT_link);
}

static int linkOutput(StringRef ProgName, const opt::InputArgList &Args,
                      StringRef ObjectFile, StringRef InputFilename,
                      StringRef Argv0) {
  std::string Linker = Args.getLastArgValue(OPT_alternate_linker).str();
  if (Linker.empty()) {
    // Prefer the lld-link installed next to llvm-ml.
    std::string Exe = sys::fs::getMainExecutable(
        Argv0.data(), reinterpret_cast<void *>(&wantsLink));
    if (!Exe.empty()) {
      if (ErrorOr<std::string> P =
              sys::findProgramByName("lld-link", {sys::path::parent_path(Exe)}))
        Linker = *P;
    }
    if (Linker.empty()) {
      ErrorOr<std::string> P = sys::findProgramByName("lld-link");
      if (!P) {
        WithColor::error(errs(), ProgName)
            << "unable to find lld-link; use /Bl to name a linker\n";
        return 1;
      }
      Linker = *P;
    }
  } else if (!sys::fs::exists(Linker)) {
    ErrorOr<std::string> P = sys::findProgramByName(Linker);
    if (!P) {
      WithColor::error(errs(), ProgName)
          << "unable to find linker '" << Linker << "'\n";
      return 1;
    }
    Linker = *P;
  }

  std::vector<std::string> LinkArgs = {Linker, "/nologo"};
  SmallString<256> ExeName;
  if (const opt::Arg *A = Args.getLastArg(OPT_executable_file)) {
    ExeName = A->getValue();
  } else {
    ExeName = sys::path::filename(InputFilename);
    sys::path::replace_extension(ExeName, "exe");
  }
  LinkArgs.push_back(("/OUT:" + ExeName).str());
  if (const opt::Arg *A = Args.getLastArg(OPT_stacksize)) {
    StringRef Hex = A->getValue();
    Hex.consume_front_insensitive("0x");
    uint64_t Size;
    if (Hex.getAsInteger(16, Size)) {
      WithColor::error(errs(), ProgName)
          << "invalid /F stack size '" << A->getValue() << "'\n";
      return 1;
    }
    LinkArgs.push_back("/STACK:" + std::to_string(Size));
  }
  if (const opt::Arg *A = Args.getLastArg(OPT_linker_map_file)) {
    StringRef Map = A->getValue();
    LinkArgs.push_back(Map.empty() ? std::string("/MAP")
                                   : ("/MAP:" + Map).str());
  }
  LinkArgs.push_back(ObjectFile.str());
  for (const opt::Arg *A : Args.filtered(OPT_link))
    for (const char *V : A->getValues())
      LinkArgs.push_back(V);

  SmallVector<StringRef, 16> Refs(LinkArgs.begin(), LinkArgs.end());
  std::string ErrMsg;
  int RC = sys::ExecuteAndWait(Linker, Refs, std::nullopt, {}, 0, 0, &ErrMsg);
  if (RC < 0) {
    WithColor::error(errs(), ProgName)
        << "unable to run '" << Linker << "': " << ErrMsg << "\n";
    return 1;
  }
  return RC;
}

// Return the subdirectory of Dir with the highest version-like name.
static std::string latestVersionDir(StringRef Dir) {
  std::string Best;
  VersionTuple BestVersion;
  std::error_code EC;
  for (sys::fs::directory_iterator It(Dir, EC), End; It != End && !EC;
       It.increment(EC)) {
    StringRef Name = sys::path::filename(It->path());
    VersionTuple V;
    if (V.tryParse(Name))
      continue;
    if (Best.empty() || V > BestVersion) {
      Best = It->path();
      BestVersion = V;
    }
  }
  return Best;
}

// When a Windows sysroot created by "xwin splat --use-winsysroot-style" sits
// at <bindir>/../sysroot/msvc, search its MSVC and Windows SDK headers (which
// include the SDK's .inc files) after /I and INCLUDE. Nothing is added when
// the directory does not exist.
static void addSysrootIncludeDirs(const char *Argv0,
                                  std::vector<std::string> &IncludeDirs) {
  std::string Exe = sys::fs::getMainExecutable(
      Argv0, (void *)(intptr_t)&addSysrootIncludeDirs);
  if (Exe.empty())
    return;
  SmallString<256> Root(sys::path::parent_path(sys::path::parent_path(Exe)));
  sys::path::append(Root, "sysroot", "msvc");
  if (!sys::fs::is_directory(Root))
    return;
  auto AddIfDir = [&](const Twine &Path) {
    std::string P = Path.str();
    if (sys::fs::is_directory(P) && !is_contained(IncludeDirs, P))
      IncludeDirs.push_back(P);
  };
  SmallString<256> VC(Root);
  sys::path::append(VC, "VC", "Tools", "MSVC");
  std::string VCVer = latestVersionDir(VC);
  if (!VCVer.empty()) {
    SmallString<256> P(VCVer);
    sys::path::append(P, "include");
    AddIfDir(P);
  }
  SmallString<256> SDK(Root);
  sys::path::append(SDK, "Windows Kits", "10", "Include");
  std::string SDKVer = latestVersionDir(SDK);
  if (!SDKVer.empty()) {
    for (const char *Sub : {"shared", "um", "ucrt", "winrt"}) {
      SmallString<256> P(SDKVer);
      sys::path::append(P, Sub);
      AddIfDir(P);
    }
  }
}

int llvm_ml_main(int Argc, char **Argv, const llvm::ToolContext &) {
  StringRef ProgName = sys::path::filename(Argv[0]);

  // Initialize targets and assembly printers/parsers.
  llvm::InitializeAllTargetInfos();
  llvm::InitializeAllTargetMCs();
  llvm::InitializeAllAsmParsers();
  llvm::InitializeAllDisassemblers();

  MLOptTable T;
  unsigned MissingArgIndex, MissingArgCount;
  ArrayRef<const char *> ArgsArr = ArrayRef(Argv + 1, Argc - 1);
  opt::InputArgList InputArgs =
      T.ParseArgs(ArgsArr, MissingArgIndex, MissingArgCount);

  std::string InputFilename;
  for (auto *Arg : InputArgs.filtered(OPT_INPUT)) {
    std::string ArgString = Arg->getAsString(InputArgs);
    bool IsFile = false;
    std::error_code IsFileEC =
        llvm::sys::fs::is_regular_file(ArgString, IsFile);
    if (ArgString == "-" || IsFile) {
      if (!InputFilename.empty()) {
        WithColor::warning(errs(), ProgName)
            << "does not support multiple assembly files in one command; "
            << "ignoring '" << InputFilename << "'\n";
      }
      InputFilename = ArgString;
    } else {
      std::string Diag;
      raw_string_ostream OS(Diag);
      OS << ArgString << ": " << IsFileEC.message();

      std::string Nearest;
      if (T.findNearest(ArgString, Nearest) < 2)
        OS << ", did you mean '" << Nearest << "'?";

      WithColor::error(errs(), ProgName) << OS.str() << '\n';
      exit(1);
    }
  }
  for (auto *Arg : InputArgs.filtered(OPT_assembly_file)) {
    if (!InputFilename.empty()) {
      WithColor::warning(errs(), ProgName)
          << "does not support multiple assembly files in one command; "
          << "ignoring '" << InputFilename << "'\n";
    }
    InputFilename = Arg->getValue();
  }

  for (auto *Arg : InputArgs.filtered(OPT_unsupported_Group)) {
    WithColor::warning(errs(), ProgName)
        << "ignoring unsupported '" << Arg->getOption().getName()
        << "' option\n";
  }

  if (InputArgs.hasArg(OPT_debug)) {
    DebugFlag = true;
  }
  for (auto *Arg : InputArgs.filtered(OPT_debug_only)) {
    setCurrentDebugTypes(Arg->getValues().data(), Arg->getNumValues());
  }

  if (InputArgs.hasArg(OPT_help)) {
    std::string Usage = llvm::formatv("{0} [ /options ] file", ProgName).str();
    T.printHelp(outs(), Usage.c_str(), "LLVM MASM Assembler",
                /*ShowHidden=*/false);
    return 0;
  } else if (InputFilename.empty()) {
    outs() << "USAGE: " << ProgName << " [ /options ] file\n"
           << "Run \"" << ProgName << " /?\" or \"" << ProgName
           << " /help\" for more info.\n";
    return 0;
  }

  MCTargetOptions MCOptions;
  MCOptions.AssemblyLanguage = "masm";
  MCOptions.MCFatalWarnings = InputArgs.hasArg(OPT_fatal_warnings);
  // /w is /W0 /WX; /W0 disables warnings.
  if (InputArgs.hasArg(OPT_no_warnings) ||
      InputArgs.getLastArgValue(OPT_warning_level) == "0")
    MCOptions.MCNoWarn = true;
  MCOptions.MCSaveTempLabels = InputArgs.hasArg(OPT_save_temp_labels);
  MCOptions.ShowMCInst = InputArgs.hasArg(OPT_show_inst);
  MCOptions.AsmVerbose = true;

  Triple TheTriple = GetTriple(ProgName, InputArgs);
  std::string Error;
  const Target *TheTarget = TargetRegistry::lookupTarget("", TheTriple, Error);
  if (!TheTarget) {
    WithColor::error(errs(), ProgName) << Error;
    return 1;
  }
  bool SafeSEH = InputArgs.hasArg(OPT_safeseh);
  if (SafeSEH && !(TheTriple.isArch32Bit() && TheTriple.isX86())) {
    WithColor::warning()
        << "/safeseh applies only to 32-bit X86 platforms; ignoring.\n";
    SafeSEH = false;
  }

  bool UnwindV3 = InputArgs.hasArg(OPT_unwindv3);
  if (UnwindV3 && !TheTriple.isArch64Bit()) {
    WithColor::warning()
        << "/unwindv3 applies only to 64-bit X86 platforms; ignoring\n";
    UnwindV3 = false;
  }

  ErrorOr<std::unique_ptr<MemoryBuffer>> BufferPtr =
      MemoryBuffer::getFileOrSTDIN(InputFilename);
  if (std::error_code EC = BufferPtr.getError()) {
    WithColor::error(errs(), ProgName)
        << InputFilename << ": " << EC.message() << '\n';
    return 1;
  }
  std::unique_ptr<MemoryBuffer> Input = std::move(*BufferPtr);

  // Record the location of the include directories so that the lexer can find
  // included files later.
  std::vector<std::string> IncludeDirs =
      InputArgs.getAllArgValues(OPT_include_path);
  if (!InputArgs.hasArg(OPT_ignore_include_envvar)) {
    if (std::optional<std::string> IncludeEnvVar =
            llvm::sys::Process::GetEnv("INCLUDE")) {
      SmallVector<StringRef, 8> Dirs;
      StringRef(*IncludeEnvVar)
          .split(Dirs, ";", /*MaxSplit=*/-1, /*KeepEmpty=*/false);
      IncludeDirs.reserve(IncludeDirs.size() + Dirs.size());
      for (StringRef Dir : Dirs)
        IncludeDirs.push_back(Dir.str());
    }
  }
  if (!InputArgs.hasArg(OPT_ignore_include_envvar))
    addSysrootIncludeDirs(Argv[0], IncludeDirs);

  std::unique_ptr<MCInstrInfo> MCII(TheTarget->createMCInstrInfo());
  assert(MCII && "Unable to create instruction info!");

  // Assemble the input once into OS. Listings and preprocessed output come
  // from extra runs, so everything is set up afresh for each run.
  auto Assemble = [&](SourceMgr &SrcMgr, StringRef FileType,
                      raw_pwrite_stream &OS, ArrayRef<std::string> Extra,
                      std::vector<MasmListingRecord> *Records,
                      bool Quiet) -> int {
    SrcMgr.AddNewSourceBuffer(MemoryBuffer::getMemBufferCopy(
                                  Input->getBuffer(),
                                  Input->getBufferIdentifier()),
                              SMLoc());
    SrcMgr.setIncludeDirs(IncludeDirs);
    SrcMgr.setVirtualFileSystem(vfs::getRealFileSystem());
    if (Quiet)
      SrcMgr.setDiagHandler([](const SMDiagnostic &, void *) {});

    std::unique_ptr<MCRegisterInfo> MRI(
        TheTarget->createMCRegInfo(TheTriple));
    assert(MRI && "Unable to create target register info!");
    std::unique_ptr<MCAsmInfo> MAI(
        TheTarget->createMCAsmInfo(*MRI, TheTriple, MCOptions));
    assert(MAI && "Unable to create target asm info!");
    MAI->setPreserveAsmComments(InputArgs.hasArg(OPT_preserve_comments));
    std::unique_ptr<MCSubtargetInfo> STI(TheTarget->createMCSubtargetInfo(
        TheTriple, /*CPU=*/"", /*Features=*/""));
    if (!STI) {
      WithColor::error(errs(), ProgName)
          << "unable to create subtarget info\n";
      return 1;
    }

    // FIXME: This is not pretty. MCContext has a ptr to MCObjectFileInfo and
    // MCObjectFileInfo needs a MCContext reference in order to initialize
    // itself.
    MCContext Ctx(TheTriple, *MAI, *MRI, *STI, &SrcMgr);
    std::unique_ptr<MCObjectFileInfo> MOFI(TheTarget->createMCObjectFileInfo(
        Ctx, /*PIC=*/false, /*LargeCodeModel=*/true));
    Ctx.setObjectFileInfo(MOFI.get());

    // Set compilation information.
    SmallString<128> CWD;
    if (!sys::fs::current_path(CWD))
      Ctx.setCompilationDir(CWD);
    Ctx.setMainFileName(InputFilename);

    std::unique_ptr<MCStreamer> Str;
    if (FileType == "s") {
      const bool OutputATTAsm = InputArgs.hasArg(OPT_output_att_asm);
      const unsigned OutputAsmVariant = OutputATTAsm ? 0U  // ATT dialect
                                                     : 1U; // Intel dialect
      std::unique_ptr<MCInstPrinter> IP(TheTarget->createMCInstPrinter(
          TheTriple, OutputAsmVariant, *MAI, *MCII, *MRI));
      if (!IP) {
        WithColor::error()
            << "unable to create instruction printer for target triple '"
            << TheTriple.normalize() << "' with "
            << (OutputATTAsm ? "ATT" : "Intel") << " assembly variant.\n";
        return 1;
      }
      // Set the display preference for hex vs. decimal immediates.
      IP->setPrintImmHex(InputArgs.hasArg(OPT_print_imm_hex));
      // Set up the AsmStreamer.
      std::unique_ptr<MCCodeEmitter> CE;
      if (InputArgs.hasArg(OPT_show_encoding))
        CE.reset(TheTarget->createMCCodeEmitter(*MCII, Ctx));
      std::unique_ptr<MCAsmBackend> MAB(
          TheTarget->createMCAsmBackend(*STI, *MRI, MCOptions));
      auto FOut = std::make_unique<formatted_raw_ostream>(OS);
      Str.reset(TheTarget->createAsmStreamer(Ctx, std::move(FOut),
                                             std::move(IP), std::move(CE),
                                             std::move(MAB)));
    } else if (FileType == "null") {
      Str.reset(TheTarget->createNullStreamer(Ctx));
    } else {
      MCCodeEmitter *CE = TheTarget->createMCCodeEmitter(*MCII, Ctx);
      MCAsmBackend *MAB = TheTarget->createMCAsmBackend(*STI, *MRI, MCOptions);
      Str.reset(TheTarget->createMCObjectStreamer(
          TheTriple, Ctx, std::unique_ptr<MCAsmBackend>(MAB),
          MAB->createObjectWriter(OS), std::unique_ptr<MCCodeEmitter>(CE),
          *STI));
    }

    if (TheTriple.isOSBinFormatCOFF()) {
      // Emit an absolute @feat.00 symbol. This is a features bitfield read by
      // link.exe.
      int64_t Feat00Flags = 0x2;
      if (SafeSEH) {
        // According to the PE-COFF spec, the LSB of this value marks the
        // object for "registered SEH".  This means that all SEH handler entry
        // points must be registered in .sxdata.  Use of any unregistered
        // handlers will cause the process to terminate immediately.
        Feat00Flags |= 0x1;
      }
      MCSymbol *Feat00Sym = Ctx.getOrCreateSymbol("@feat.00");
      Feat00Sym->setRedefinable(true);
      Str->emitSymbolAttribute(Feat00Sym, MCSA_Global);
      Str->emitAssignment(Feat00Sym, MCConstantExpr::create(Feat00Flags, Ctx));
    }

    if (UnwindV3)
      Str->setDefaultWinCFIUnwindVersion(3);

    if (InputArgs.hasArg(OPT_as_lex))
      return AsLexInput(SrcMgr, *MAI, OS);
    return AssembleInput(ProgName, TheTarget, SrcMgr, Ctx, *Str, *MAI, *STI,
                         *MCII, MCOptions, InputArgs, Extra, Records);
  };

  // /EP: write the preprocessed source to standard output.
  if (InputArgs.hasArg(OPT_output_preprocessed)) {
    SourceMgr SrcMgr;
    SmallString<0> Sink;
    raw_svector_ostream SinkOS(Sink);
    std::vector<MasmListingRecord> Records;
    int Res = Assemble(SrcMgr, "s", SinkOS, {"preprocess"}, &Records,
                       /*Quiet=*/false);
    ml::writePreprocessed(outs(), Records);
    return Res;
  }

  StringRef FileType = InputArgs.getLastArgValue(OPT_filetype, "obj");
  bool OMF = InputArgs.hasArg(OPT_omf_object_file);
  bool Tiny = InputArgs.hasArg(OPT_tiny_model_support);
  unsigned NameLimit = 0;
  if (const opt::Arg *A = InputArgs.getLastArg(OPT_extern_name_limit)) {
    if (StringRef(A->getValue()).getAsInteger(10, NameLimit) ||
        NameLimit == 0) {
      WithColor::error(errs(), ProgName)
          << "invalid /H value '" << A->getValue() << "'\n";
      return 1;
    }
  }
  if (OMF && !TheTriple.isArch32Bit()) {
    WithColor::error(errs(), ProgName)
        << "/omf is only available for 32-bit code\n";
    return 1;
  }
  if (Tiny && !TheTriple.isArch32Bit()) {
    WithColor::error(errs(), ProgName)
        << "/AT is only available for 16- and 32-bit code\n";
    return 1;
  }
  if (InputArgs.hasArg(OPT_fp_emulator_fixups) && !TheTriple.isArch32Bit()) {
    WithColor::warning(errs(), ProgName)
        << "/FPi applies only to 16-bit code; ignoring\n";
  }

  SmallString<255> DefaultOutputFilename;
  if (InputArgs.hasArg(OPT_as_lex)) {
    DefaultOutputFilename = "-";
  } else {
    DefaultOutputFilename = InputFilename;
    sys::path::replace_extension(DefaultOutputFilename, FileType);
  }
  const StringRef OutputFilename =
      InputArgs.getLastArgValue(OPT_output_file, DefaultOutputFilename);
  std::unique_ptr<ToolOutputFile> Out = GetOutputStream(OutputFilename);
  if (!Out)
    return 1;

  std::vector<std::string> Extra;
  if (Tiny)
    Extra.push_back("tiny");
  if (InputArgs.hasArg(OPT_fp_emulator_fixups))
    Extra.push_back("fpi");
  if (OMF)
    Extra.push_back("omf");

  int Res = 1;
  SmallString<0> ObjBuf;
  {
    SourceMgr SrcMgr;
    if (FileType == "obj") {
      raw_svector_ostream ObjOS(ObjBuf);
      Res = Assemble(SrcMgr, FileType, ObjOS, Extra, nullptr,
                     /*Quiet=*/false);
    } else {
      Res = Assemble(SrcMgr, FileType, Out->os(), Extra, nullptr,
                     /*Quiet=*/false);
    }
  }
  if (Res != 0)
    return Res;

  // The COFF object, before any conversion, for listings and .COM images.
  SmallString<0> CoffBuf;
  if (FileType == "obj") {
    std::string Err;
    if (NameLimit && !ml::truncateExternalNames(ObjBuf, NameLimit, Err)) {
      WithColor::error(errs(), ProgName) << Err << "\n";
      return 1;
    }
    CoffBuf = ObjBuf;
    if (OMF) {
      ml::CoffObject Obj;
      SmallString<0> OMFBuf;
      if (!Obj.parse(ObjBuf, Err) ||
          !ml::convertToOMF(Obj, sys::path::filename(InputFilename), OMFBuf,
                            Err)) {
        WithColor::error(errs(), ProgName) << Err << "\n";
        return 1;
      }
      ObjBuf = std::move(OMFBuf);
    }
    Out->os() << ObjBuf;
  } else if (OMF || NameLimit) {
    WithColor::warning(errs(), ProgName)
        << "/omf and /H apply only to object output; ignoring\n";
  }
  Out->keep();

  // /Fl: assemble again with listing markers.
  if (const opt::Arg *A = InputArgs.getLastArg(OPT_listing_file)) {
    SmallString<255> ListName(A->getValue());
    if (ListName.empty()) {
      ListName = sys::path::filename(InputFilename);
      sys::path::replace_extension(ListName, "lst");
    }
    SourceMgr SrcMgr;
    SmallString<0> ListObj;
    raw_svector_ostream ListOS(ListObj);
    std::vector<std::string> ListExtra = Extra;
    ListExtra.push_back("listing");
    std::vector<MasmListingRecord> Records;
    if (Assemble(SrcMgr, "obj", ListOS, ListExtra, &Records,
                 /*Quiet=*/true) != 0) {
      WithColor::error(errs(), ProgName) << "unable to create the listing\n";
      return 1;
    }
    ml::CoffObject Obj;
    std::string Err;
    if (!Obj.parse(ListObj, Err)) {
      WithColor::error(errs(), ProgName) << Err << "\n";
      return 1;
    }
    ml::ListingOptions LO;
    LO.Title = InputArgs.getLastArgValue(OPT_listing_title).str();
    LO.Subtitle = InputArgs.getLastArgValue(OPT_listing_subtitle).str();
    StringRef(InputArgs.getLastArgValue(OPT_listing_page_length))
        .getAsInteger(10, LO.PageLength);
    StringRef(InputArgs.getLastArgValue(OPT_listing_width))
        .getAsInteger(10, LO.Width);
    LO.Symbols = !InputArgs.hasArg(OPT_listing_without_symbols);
    bool All = InputArgs.hasArg(OPT_full_listing);
    LO.FalseConditionals = All || InputArgs.hasArg(OPT_listing_false_conditionals);
    LO.Generated = All || InputArgs.hasArg(OPT_generated_listing);
    LO.AllMacros = All;
    time_t Now = time(nullptr);
    StringRef TS = InputArgs.getLastArgValue(OPT_timestamp);
    int64_t T;
    if (!TS.empty() && !TS.getAsInteger(10, T))
      Now = T;
    struct tm TM = InputArgs.hasArg(OPT_utc) ? *gmtime(&Now) : *localtime(&Now);
    char Date[32];
    strftime(Date, sizeof(Date), "%m/%d/%y %H:%M:%S", &TM);
    LO.Date = Date;
    std::unique_ptr<ToolOutputFile> ListOut = GetOutputStream(ListName);
    if (!ListOut)
      return 1;
    ml::writeListing(ListOut->os(), LO, SrcMgr, Records, Obj);
    ListOut->keep();
  }

  if (FileType != "obj" || InputArgs.hasArg(OPT_assemble_only))
    return 0;

  // /AT: link the tiny-model object into a .COM image.
  if (Tiny) {
    SmallString<255> ComName;
    if (const opt::Arg *A = InputArgs.getLastArg(OPT_executable_file)) {
      ComName = A->getValue();
    } else {
      ComName = sys::path::filename(InputFilename);
      sys::path::replace_extension(ComName, "com");
    }
    ml::CoffObject Obj;
    std::string Err;
    SmallString<0> Image;
    if (!Obj.parse(CoffBuf, Err) || !ml::writeComImage(Obj, Image, Err)) {
      WithColor::error(errs(), ProgName) << Err << "\n";
      return 1;
    }
    std::unique_ptr<ToolOutputFile> ComOut = GetOutputStream(ComName);
    if (!ComOut)
      return 1;
    ComOut->os() << Image;
    ComOut->keep();
    return 0;
  }

  if (wantsLink(InputArgs)) {
    if (OMF) {
      WithColor::error(errs(), ProgName)
          << "an OMF object cannot be linked with lld-link; use /c\n";
      return 1;
    }
    std::string ObjectFile = OutputFilename.str();
    Out.reset();
    return linkOutput(ProgName, InputArgs, ObjectFile, InputFilename, Argv[0]);
  }
  return 0;
}
