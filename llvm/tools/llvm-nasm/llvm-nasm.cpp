//===- llvm-nasm.cpp - NASM- and YASM-compatible assembler driver ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A drop-in for the nasm and yasm command lines on top of LLVM's NASM
// parser. Run as nasm (or llvm-nasm) it takes NASM 3.02's options; run as
// yasm it takes YASM 1.3.0's. Object formats are produced by the MC object
// writers (elf32, elf64, elfx32, win32, win64, macho32, macho64); the flat
// binary formats (bin, ith, srec) are assembled into an ELF64 object that
// FlatBinary.cpp lays out as NASM does.
//
//===----------------------------------------------------------------------===//

#include "FlatBinary.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Config/llvm-config.h"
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
#include "llvm/MC/MCTargetOptions.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/StringSaver.h"
#include "llvm/Support/ToolOutputFile.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
#include <optional>

using namespace llvm;

extern "C" void LLVMInitializeX86TargetInfo();
extern "C" void LLVMInitializeX86TargetMC();
extern "C" void LLVMInitializeX86AsmParser();

namespace {

struct Config {
  bool Yasm = false;
  std::string ProgName; // Message prefix: "nasm", "yasm" or "llvm-nasm".
  std::string Argv0;
  std::string Format = "bin";
  std::string Machine;         // yasm -m
  std::string Parser = "nasm"; // yasm -p
  std::string Preproc;         // yasm -r
  std::string Input, Output;
  bool HaveOutput = false;
  std::vector<std::string> IncludeDirs;
  std::vector<std::string> ParserOptions;
  bool Preprocess = false;
  bool KeepAll = false;
  // Dependencies (-M...).
  bool DepOnly = false, DepWithAssembly = false, DepPhony = false;
  bool DepWmake = false;
  std::optional<std::string> DepFile;
  std::optional<std::string> DepTarget;
  // Messages.
  bool VCStyle = false, NoWarnings = false, Werror = false;
  // The NASM warning classes that llvm-nasm reports, with NASM's older name
  // for some. As in NASM, whether a class is on and whether it is an error
  // are kept apart: -w+error=number-overflow does not turn on a class that
  // -w-number-overflow turned off.
  struct WarnClass {
    const char *Name;
    const char *Alias;
    bool On = true;
    bool Error = false;
  };
  WarnClass Classes[10] = {{"implicit-abs-deprecated", nullptr},
                           {"number-overflow", nullptr},
                           {"other", nullptr},
                           {"prefix-hint-dropped", nullptr},
                           {"prefix-hle", "hle"},
                           {"prefix-invalid", nullptr},
                           {"prefix-lock-error", "lock"},
                           {"prefix-lock-xchg", nullptr},
                           {"prefix-opsize", nullptr},
                           {"prefix-seg", nullptr}};
  WarnClass *findClass(StringRef Name) {
    for (WarnClass &W : Classes)
      if (Name == W.Name)
        return &W;
    return nullptr;
  }
  // Apply F to the classes that a -w name selects: the class, its older
  // name, a group such as "prefix" or "prefix-lock", or "all".
  template <typename Fn> void forClasses(StringRef Name, Fn F) {
    for (WarnClass &W : Classes) {
      StringRef N = W.Name;
      if (Name == "all" || N == Name || (W.Alias && Name == W.Alias) ||
          (N.starts_with(Name) && N.substr(Name.size()).starts_with("-")))
        F(W);
    }
  }
  bool MsgStdout = false;
  std::string MsgFile;
  bool HadOptionError = false;
};

// The diagnostics, in the assembler's own style:
//   gnu: "file:line: error: message"   vc: "file(line) : error: message"
struct Messages {
  raw_ostream *OS = &errs();
  std::unique_ptr<raw_fd_ostream> File;
  const Config *C = nullptr;
  unsigned Errors = 0, Warnings = 0;

  // The NASM warning class of a message, which NASM names after it.
  static StringRef classOf(StringRef Msg) {
    if (Msg.ends_with("exceeds bounds"))
      return "number-overflow";
    if (Msg == "instruction has redundant prefixes")
      return "other";
    if (Msg.ends_with(" invalid with this instruction") ||
        Msg.ends_with(" with this instruction requires lock"))
      return "prefix-hle";
    if (Msg == "instruction is not lockable")
      return "prefix-lock-error";
    if (Msg == "superfluous LOCK prefix on XCHG instruction")
      return "prefix-lock-xchg";
    if (Msg == "implicit DEFAULT ABS is deprecated")
      return "implicit-abs-deprecated";
    if (Msg == "invalid branch hint prefix dropped")
      return "prefix-hint-dropped";
    if (Msg.starts_with("invalid prefix ") &&
        Msg.ends_with(" for instruction, result may be unexpected"))
      return "prefix-invalid";
    if (Msg.starts_with("invalid operand size prefix "))
      return "prefix-opsize";
    if (Msg.ends_with(" segment override will be ignored in 64-bit mode"))
      return "prefix-seg";
    return {};
  }

  // Whether the last message other than a note was left out; its notes
  // are left out too.
  bool Dropped = false;

  void print(const SMDiagnostic &D) {
    SourceMgr::DiagKind K = D.getKind();
    if (K == SourceMgr::DK_Note) {
      if (Dropped)
        return;
    } else {
      Dropped = true;
    }
    StringRef Class;
    Config::WarnClass *W = nullptr;
    if (K == SourceMgr::DK_Warning && !C->Yasm) {
      Class = classOf(D.getMessage());
      W = Class.empty() ? nullptr : const_cast<Config *>(C)->findClass(Class);
      if (W && !W->On)
        return;
    }
    if (K == SourceMgr::DK_Warning) {
      if (C->NoWarnings)
        return;
      if (W ? W->Error : C->Werror)
        K = SourceMgr::DK_Error;
    }
    if (K != SourceMgr::DK_Note)
      Dropped = false;
    if (K == SourceMgr::DK_Error)
      ++Errors;
    else if (K == SourceMgr::DK_Warning)
      ++Warnings;
    const char *Kind = K == SourceMgr::DK_Error     ? "error"
                       : K == SourceMgr::DK_Warning ? "warning"
                                                    : "note";
    raw_ostream &O = *OS;
    if (D.getLineNo() > 0 && !D.getFilename().empty()) {
      if (C->VCStyle)
        O << D.getFilename() << '(' << D.getLineNo() << ") : ";
      else
        O << D.getFilename() << ':' << D.getLineNo() << ": ";
    } else {
      O << C->ProgName << ": ";
    }
    // NASM's lines of the macro calls of a message have no kind.
    if (!(K == SourceMgr::DK_Note && !C->Yasm &&
          D.getMessage().starts_with("... from macro ")))
      O << Kind << ": ";
    O << D.getMessage();
    if (!Class.empty())
      O << (K == SourceMgr::DK_Error ? " [-w+error=" : " [-w+") << Class << ']';
    O << '\n';
  }
};

void handleDiag(const SMDiagnostic &D, void *Ctx) {
  static_cast<Messages *>(Ctx)->print(D);
}

std::string lowerStem(StringRef Argv0) {
  return sys::path::stem(Argv0).lower();
}

void printNasmUsage(const Config &C, raw_ostream &OS) {
  OS << "Usage: " << C.Argv0
     << " [-@ response_file] [options...] [--] filename\n"
        "   For additional help:\n"
        "       "
     << C.Argv0 << " -h [run|topics|all|-option]\n";
}

void printNasmHelp(const Config &C) {
  outs() << "Usage: " << C.Argv0
         << " [-@ response_file] [options...] [--] filename\n"
            "  Options:\n"
            "    -v (or --v)    print the NASM version number and exit\n"
            "    -@ file        response file; one command line option per "
            "line\n"
            "    -h             list command line options and exit (also "
            "--help)\n"
            "    -o outfile     write output to outfile\n"
            "    --keep-all     output files will not be removed even if an "
            "error happens\n"
            "    -Xformat       specify error reporting format (gnu or vc)\n"
            "    -s             redirect messages to stdout\n"
            "    -Zfile         redirect messages to file\n"
            "    -M...          generate Makefile dependencies (-M, -MG, -MF "
            "file, -MD file,\n"
            "                   -MT target, -MQ target, -MP, -MW)\n"
            "    -f format      select output file format (see -hf)\n"
            "    -E (or -e)     preprocess only (writes output to stdout by "
            "default)\n"
            "    -Ipath         add a pathname to the include file path\n"
            "    -Pfile         pre-include a file (also --include)\n"
            "    -Dmacro[=str]  pre-define a macro\n"
            "    -Umacro        undefine a macro\n"
            "    -w[+-]error    promote all warnings to errors (also "
            "-Werror)\n"
            "    -w[+-]x, -w[+-]error=x\n"
            "                   enable, disable or promote warning class x "
            "(also -Wx,\n"
            "                   -Wno-x, -Werror=x); llvm-nasm reports the "
            "classes\n"
            "                   implicit-abs-deprecated, number-overflow, "
            "other,\n"
            "                   prefix-hint-dropped, prefix-hle, "
            "prefix-invalid,\n"
            "                   prefix-lock-error, prefix-lock-xchg, "
            "prefix-opsize\n"
            "                   and prefix-seg\n"
            "    --pragma str   pre-executes a specific %pragma\n"
            "    --before str   add line (usually a preprocessor statement) "
            "before the input\n"
            "    --bits nn      set bits to nn (equivalent to --before "
            "\"BITS nn\")\n"
            "  Accepted and ignored: -O..., -w for other classes, -L..., -g, "
            "-F, -l,\n"
            "    -t, -a, --no-line, --reproducible, --limit-* (except "
            "--limit-rep\n"
            "    and --limit-macro-tokens), --info, --debug\n"
            "  llvm-nasm writes object files with LLVM's object writers; "
            "the formats\n"
            "  aout, aoutb, as86, coff, obj, obj2, ieee and dbg are not "
            "supported.\n";
}

void printFormats() {
  outs() << "    -f format      select output file format\n"
            "       bin                  Flat raw binary (MS-DOS, embedded, "
            "...) [default]\n"
            "       ith                  Intel Hex encoded flat binary\n"
            "       srec                 Motorola S-records encoded flat "
            "binary\n"
            "       elf32                ELF32 (i386) (Linux, most Unix "
            "variants)\n"
            "       elf64                ELF64 (x86-64) (Linux, most Unix "
            "variants)\n"
            "       elfx32               ELFx32 (ELF32 for x86-64) (Linux)\n"
            "       win32                Microsoft extended COFF for Win32 "
            "(i386)\n"
            "       win64                Microsoft extended COFF for Win64 "
            "(x86-64)\n"
            "       macho32              Mach-O i386 (Mach, including MacOS "
            "X and variants)\n"
            "       macho64              Mach-O x86-64 (Mach, including "
            "MacOS X and variants)\n"
            "       elf                  Alias for \"elf32\"\n"
            "       macho                Alias for \"macho32\"\n"
            "       win                  Alias for \"win32\"\n";
}

// NASM's filename_set_extension: replace the extension, or the file name
// after the last separator when there is no extension.
std::string setExtension(StringRef In, StringRef Ext) {
  size_t Base = In.size();
  for (size_t I = In.size(); I-- > 0;) {
    char Ch = In[I];
    if (Ch == '.') {
      Base = I;
      break;
    }
    if (Ch == '/'
#ifdef _WIN32
        || Ch == '\\' || Ch == ':'
#endif
    ) {
      Base = I + 1;
      break;
    }
  }
  return (In.take_front(Base) + Ext).str();
}

// NASM's quote_for_pmake.
std::string quoteForMake(StringRef S) {
  std::string R;
  unsigned NBS = 0;
  for (char Ch : S) {
    switch (Ch) {
    case ' ':
    case '\t':
      R.append(NBS, '\\');
      R += '\\';
      R += Ch;
      NBS = 0;
      break;
    case '$':
      R += "$$";
      NBS = 0;
      break;
    case '#':
      R += "\\#";
      NBS = 0;
      break;
    case '\\':
      R += Ch;
      ++NBS;
      break;
    default:
      R += Ch;
      NBS = 0;
      break;
    }
  }
  R.append(NBS, '\\');
  return R;
}

//===----------------------------------------------------------------------===//
// Command lines
//===----------------------------------------------------------------------===//

void optionError(Config &C, const Twine &Msg) {
  errs() << C.ProgName << ": error: " << Msg << '\n';
  C.HadOptionError = true;
}

void setInput(Config &C, StringRef File) {
  if (!C.Input.empty()) {
    if (C.Yasm) {
      errs() << C.ProgName << ": warning: can open only one input file, "
             << "only the last file will be processed\n";
      C.Input = File.str();
      return;
    }
    optionError(C, "more than one input file specified");
    return;
  }
  C.Input = File.str();
}

void addPreInclude(Config &C, StringRef File) {
  C.ParserOptions.push_back(("--before=%include \"" + File + "\"").str());
}

// NASM 3.02's options. Returns false to stop (after -v or -h).
bool parseNasmArgs(ArrayRef<std::string> Args, Config &C, bool &Exit) {
  bool StopOptions = false;
  for (size_t I = 0; I < Args.size(); ++I) {
    StringRef A = Args[I];
    auto Param = [&](size_t Skip) -> std::optional<std::string> {
      if (A.size() > Skip)
        return A.drop_front(Skip).str();
      if (I + 1 < Args.size())
        return Args[++I];
      optionError(C, "option `" + A + "' requires an argument");
      return std::nullopt;
    };
    if (StopOptions || A.size() < 2 || A[0] != '-') {
      setInput(C, A);
      continue;
    }
    if (A == "--") {
      StopOptions = true;
      continue;
    }
    if (A.starts_with("--")) {
      StringRef L = A.drop_front(2);
      StringRef Name = L.split('=').first, Val = L.split('=').second;
      bool HasVal = L.contains('=');
      auto LongParam = [&]() -> std::optional<std::string> {
        if (HasVal)
          return Val.str();
        if (I + 1 < Args.size())
          return Args[++I];
        optionError(C, "option `--" + Name + "' requires an argument");
        return std::nullopt;
      };
      if (Name == "v" || Name == "version") {
        outs() << "NASM version 3.02 compatible (llvm-nasm, "
                  "LLVM " LLVM_VERSION_STRING ")\n";
        Exit = true;
        return true;
      }
      if (Name == "help") {
        printNasmHelp(C);
        Exit = true;
        return true;
      }
      if (Name == "keep-all") {
        C.KeepAll = true;
      } else if (Name == "before") {
        if (auto P = LongParam())
          C.ParserOptions.push_back("--before=" + *P);
      } else if (Name == "pragma") {
        if (auto P = LongParam())
          C.ParserOptions.push_back("--before=%pragma " + *P);
      } else if (Name == "bits") {
        if (auto P = LongParam())
          C.ParserOptions.push_back("--before=BITS " + *P);
      } else if (Name == "include") {
        if (auto P = LongParam())
          addPreInclude(C, *P);
      } else if (Name == "prefix" || Name == "postfix" || Name == "gprefix" ||
                 Name == "gpostfix" || Name == "lprefix" ||
                 Name == "lpostfix") {
        LongParam();
        optionError(C, "option `--" + Name + "' is not supported by llvm-nasm");
      } else if (Name.starts_with("limit-")) {
        // The %rep and macro-tokens limits are kept; NASM's others are not.
        if (auto P = LongParam();
            P && (Name == "limit-rep" || Name == "limit-macro-tokens"))
          C.ParserOptions.push_back(
              ("--before=%pragma limit " + Name.substr(6) + " " + *P).str());
      } else if (Name == "no-line" || Name == "reproducible" ||
                 Name == "info" || Name == "debug") {
        // Nothing to do.
      } else {
        optionError(C, "unrecognised option `" + A + "'");
      }
      continue;
    }
    char Opt = A[1];
    switch (Opt) {
    case 's':
      C.MsgStdout = true;
      break;
    case 'o':
      if (auto P = Param(2)) {
        C.Output = *P;
        C.HaveOutput = true;
      }
      break;
    case 'f':
      if (auto P = Param(2))
        C.Format = StringRef(*P).lower();
      break;
    case 'p':
    case 'P':
      if (auto P = Param(2))
        addPreInclude(C, *P);
      break;
    case 'd':
    case 'D':
      if (auto P = Param(2))
        C.ParserOptions.push_back("-D" + *P);
      break;
    case 'u':
    case 'U':
      if (auto P = Param(2))
        C.ParserOptions.push_back("-U" + *P);
      break;
    case 'i':
    case 'I':
      if (auto P = Param(2))
        C.IncludeDirs.push_back(*P);
      break;
    case 'l':
    case 'F':
      if (Param(2))
        errs() << C.ProgName << ": warning: option `-" << Opt
               << "' is not supported by llvm-nasm and is ignored\n";
      break;
    case 'X':
      if (auto P = Param(2)) {
        if (*P == "vc")
          C.VCStyle = true;
        else if (*P == "gnu")
          C.VCStyle = false;
        else
          optionError(C, "unrecognized error reporting format `" + *P + "'");
      }
      break;
    case 'Z':
      if (auto P = Param(2))
        C.MsgFile = *P;
      break;
    case 'E':
    case 'e':
      C.Preprocess = true;
      break;
    case 'a':
    case 't':
    case 'O':
    case 'L':
      break;
    case 'g':
      errs() << C.ProgName << ": warning: debug information (-g) is not "
             << "supported by llvm-nasm and is ignored\n";
      break;
    case 'w':
    case 'W': {
      StringRef W = A.drop_front(2);
      // Applied in order, as NASM does. -w+error makes every class an error,
      // and a later -w-error=number-overflow takes that back for one class.
      // NASM takes the -W spellings (no-, error=, a bare name) after -w too.
      // Names of classes that llvm-nasm does not report are ignored.
      auto SetError = [&](bool E) {
        return [E](Config::WarnClass &X) { X.Error = E; };
      };
      auto SetOn = [&](bool On) {
        return [On](Config::WarnClass &X) { X.On = On; };
      };
      if (W == "+error" || W == "error") {
        C.Werror = true;
        C.forClasses("all", SetError(true));
      } else if (W == "-error" || W == "no-error") {
        C.Werror = false;
        C.forClasses("all", SetError(false));
      } else if (W.consume_front("+error=") || W.consume_front("error=")) {
        C.forClasses(W, SetError(true));
      } else if (W.consume_front("-error=") || W.consume_front("no-error=")) {
        C.forClasses(W, SetError(false));
      } else if (W.consume_front("-") || W.consume_front("no-")) {
        C.forClasses(W, SetOn(false));
      } else {
        W.consume_front("+");
        C.forClasses(W, SetOn(true));
      }
      break;
    }
    case 'v':
      outs() << "NASM version 3.02 compatible (llvm-nasm, "
                "LLVM " LLVM_VERSION_STRING ")\n";
      Exit = true;
      return true;
    case 'h':
      if (A == "-hf" || (I + 1 < Args.size() && Args[I + 1] == "-f"))
        printFormats();
      else
        printNasmHelp(C);
      Exit = true;
      return true;
    case 'M': {
      StringRef M = A.drop_front(2);
      if (M.empty() || M == "G") {
        C.DepOnly = true;
      } else if (M == "P") {
        C.DepPhony = true;
      } else if (M == "W") {
        C.DepWmake = true;
      } else if (M == "D") {
        C.DepWithAssembly = true;
        if (I + 1 < Args.size() && !StringRef(Args[I + 1]).starts_with("-"))
          C.DepFile = Args[++I];
      } else if (M == "F" || M == "T" || M == "Q") {
        if (I + 1 >= Args.size()) {
          optionError(C, "option `" + A + "' requires an argument");
          break;
        }
        std::string P = Args[++I];
        if (M == "F")
          C.DepFile = P;
        else if (M == "T")
          C.DepTarget = P;
        else
          C.DepTarget = quoteForMake(P);
      } else {
        optionError(C, "unknown dependency option `" + A + "'");
      }
      break;
    }
    default:
      optionError(C, "unrecognised option `" + A + "'");
      break;
    }
  }
  return true;
}

// YASM 1.3.0's options.
bool parseYasmArgs(ArrayRef<std::string> Args, Config &C, bool &Exit) {
  for (size_t I = 0; I < Args.size(); ++I) {
    StringRef A = Args[I];
    auto Param = [&](size_t Skip) -> std::optional<std::string> {
      if (A.size() > Skip)
        return A.drop_front(Skip).str();
      if (I + 1 < Args.size())
        return Args[++I];
      errs() << C.ProgName << ": error: option `" << A
             << "' needs an argument\n";
      C.HadOptionError = true;
      return std::nullopt;
    };
    if (A.size() < 2 || A[0] != '-') {
      setInput(C, A);
      continue;
    }
    if (A.starts_with("--")) {
      StringRef Name = A.drop_front(2).split('=').first;
      StringRef Val = A.drop_front(2).split('=').second;
      bool HasVal = A.contains('=');
      auto LongParam = [&]() -> std::optional<std::string> {
        if (HasVal)
          return Val.str();
        errs() << C.ProgName << ": error: option `--" << Name
               << "' needs an argument\n";
        C.HadOptionError = true;
        return std::nullopt;
      };
      if (Name == "version") {
        outs() << "yasm 1.3.0 compatible (llvm-nasm, LLVM " LLVM_VERSION_STRING
                  ")\n";
        Exit = true;
        return true;
      }
      if (Name == "help") {
        outs() << "usage: yasm [option]* file\n"
                  "llvm-nasm in YASM mode accepts YASM 1.3.0's options:\n"
                  "  -f/--oformat, -o/--objfile, -p/--parser (nasm, gas), "
                  "-r/--preproc\n"
                  "  (nasm, raw; cpp with -p gas), -m/--machine (x86, amd64, "
                  "x32), -a/--arch,\n"
                  "  -i/-I, -P, -d/-D, -u/-U, -e/--preproc-only, -M, -w, -W, "
                  "-E file, -s, -X.\n";
        Exit = true;
        return true;
      }
      if (Name == "license") {
        outs() << "llvm-nasm is part of LLVM, under the Apache License v2.0 "
                  "with LLVM Exceptions.\n";
        Exit = true;
        return true;
      }
      std::optional<std::string> V;
      if (Name == "oformat") {
        if ((V = LongParam()))
          C.Format = StringRef(*V).lower();
      } else if (Name == "objfile") {
        if ((V = LongParam())) {
          C.Output = *V;
          C.HaveOutput = true;
        }
      } else if (Name == "parser") {
        if ((V = LongParam()))
          C.Parser = StringRef(*V).lower();
      } else if (Name == "preproc") {
        if ((V = LongParam()))
          C.Preproc = StringRef(*V).lower();
      } else if (Name == "machine") {
        if ((V = LongParam()))
          C.Machine = StringRef(*V).lower();
      } else if (Name == "arch") {
        if ((V = LongParam()) && StringRef(*V).lower() != "x86") {
          errs() << C.ProgName << ": FATAL: unrecognized architecture `" << *V
                 << "'\n";
          C.HadOptionError = true;
        }
      } else if (Name == "preproc-only") {
        C.Preprocess = true;
      } else if (Name == "force-strict") {
        // Sized operands are kept as written either way.
      } else if (Name == "dformat" || Name == "lformat" || Name == "list" ||
                 Name == "mapfile") {
        LongParam();
        errs() << C.ProgName << ": warning: option `--" << Name
               << "' is not supported and is ignored\n";
      } else if (Name == "prefix" || Name == "suffix" || Name == "postfix") {
        LongParam();
        errs() << C.ProgName << ": error: option `--" << Name
               << "' is not supported\n";
        C.HadOptionError = true;
      } else {
        errs() << C.ProgName << ": warning: unrecognized option `" << A
               << "'\n";
      }
      continue;
    }
    char Opt = A[1];
    std::optional<std::string> P;
    switch (Opt) {
    case 'f':
      if ((P = Param(2)))
        C.Format = StringRef(*P).lower();
      break;
    case 'o':
      if ((P = Param(2))) {
        C.Output = *P;
        C.HaveOutput = true;
      }
      break;
    case 'p':
      if ((P = Param(2)))
        C.Parser = StringRef(*P).lower();
      break;
    case 'r':
      if ((P = Param(2)))
        C.Preproc = StringRef(*P).lower();
      break;
    case 'm':
      if ((P = Param(2)))
        C.Machine = StringRef(*P).lower();
      break;
    case 'a':
      if ((P = Param(2)) && StringRef(*P).lower() != "x86") {
        errs() << C.ProgName << ": FATAL: unrecognized architecture `" << *P
               << "'\n";
        C.HadOptionError = true;
      }
      break;
    case 'g':
    case 'L':
    case 'l':
      if (Param(2))
        errs() << C.ProgName << ": warning: option `-" << Opt
               << "' is not supported and is ignored\n";
      break;
    case 'i':
    case 'I':
      if ((P = Param(2)))
        C.IncludeDirs.push_back(*P);
      break;
    case 'P':
      if ((P = Param(2)))
        addPreInclude(C, *P);
      break;
    case 'd':
    case 'D':
      if ((P = Param(2)))
        C.ParserOptions.push_back("-D" + *P);
      break;
    case 'u':
    case 'U':
      if ((P = Param(2)))
        C.ParserOptions.push_back("-U" + *P);
      break;
    case 'e':
      C.Preprocess = true;
      break;
    case 'M':
      C.DepOnly = true;
      break;
    case 'w':
      C.NoWarnings = true;
      break;
    case 'W':
      if (A == "-Werror")
        C.Werror = true;
      else if (A == "-Wno-error")
        C.Werror = false;
      break;
    case 'E':
      if ((P = Param(2)))
        C.MsgFile = *P;
      break;
    case 's':
      C.MsgStdout = true;
      break;
    case 'X':
      if ((P = Param(2))) {
        if (*P == "vc")
          C.VCStyle = true;
        else if (*P == "gnu")
          C.VCStyle = false;
        else
          errs() << C.ProgName << ": warning: unrecognized message style `"
                 << *P << "'\n";
      }
      break;
    case 'N':
      break;
    case 'h':
      outs() << "usage: yasm [option]* file\n";
      Exit = true;
      return true;
    default:
      errs() << C.ProgName << ": warning: unrecognized option `" << A << "'\n";
      break;
    }
  }
  return true;
}

// The response file of nasm -@: one option per line; an option and its
// argument may share the line.
bool expandResponseFiles(Config &C, std::vector<std::string> &Args) {
  std::vector<std::string> Out;
  for (size_t I = 0; I < Args.size(); ++I) {
    StringRef A = Args[I];
    if (C.Yasm || !A.starts_with("-@")) {
      Out.push_back(Args[I]);
      continue;
    }
    std::string File = A.size() > 2
                           ? A.drop_front(2).str()
                           : (I + 1 < Args.size() ? Args[++I] : std::string());
    auto Buf = MemoryBuffer::getFile(File, /*IsText=*/true);
    if (!Buf) {
      errs() << C.ProgName << ": fatal: unable to open response file `" << File
             << "'\n";
      return false;
    }
    SmallVector<StringRef, 16> Lines;
    (*Buf)->getBuffer().split(Lines, '\n', -1, false);
    for (StringRef L : Lines) {
      L = L.trim();
      if (L.empty())
        continue;
      // "-f elf64" holds an option and its argument.
      auto [First, Rest] = L.split(' ');
      Rest = Rest.trim();
      Out.push_back(First.str());
      if (!Rest.empty())
        Out.push_back(Rest.str());
    }
  }
  Args = std::move(Out);
  return true;
}

//===----------------------------------------------------------------------===//
// Output formats
//===----------------------------------------------------------------------===//

struct FormatInfo {
  std::string Triple;
  std::string Extension;
  bool Flat = false;
  bool Supported = true;
};

std::optional<FormatInfo> lookupNasmFormat(StringRef F) {
  FormatInfo I;
  if (F == "bin" || F == "ith" || F == "srec") {
    I.Triple = "x86_64-unknown-linux-gnu";
    I.Flat = true;
    I.Extension = F == "bin" ? "" : (F == "ith" ? ".ith" : ".srec");
  } else if (F == "elf" || F == "elf32") {
    I.Triple = "i386-pc-linux-gnu";
    I.Extension = ".o";
  } else if (F == "elf64") {
    I.Triple = "x86_64-pc-linux-gnu";
    I.Extension = ".o";
  } else if (F == "elfx32") {
    I.Triple = "x86_64-pc-linux-gnux32";
    I.Extension = ".o";
  } else if (F == "win" || F == "win32") {
    I.Triple = "i386-pc-windows-msvc";
    I.Extension = ".obj";
  } else if (F == "win64") {
    I.Triple = "x86_64-pc-windows-msvc";
    I.Extension = ".obj";
  } else if (F == "macho" || F == "macho32") {
    I.Triple = "i386-apple-darwin";
    I.Extension = ".o";
  } else if (F == "macho64") {
    I.Triple = "x86_64-apple-darwin";
    I.Extension = ".o";
  } else if (F == "aout" || F == "aoutb" || F == "coff" || F == "as86" ||
             F == "obj" || F == "omf" || F == "obj2" || F == "omf2" ||
             F == "os2" || F == "ieee" || F == "dbg") {
    I.Supported = false;
  } else {
    return std::nullopt;
  }
  return I;
}

// YASM's formats, with -m amd64 (or x32) selecting the 64-bit (or x32)
// variant of elf and macho.
std::optional<FormatInfo> lookupYasmFormat(StringRef F, StringRef Machine) {
  bool AMD64 = Machine == "amd64";
  bool X32 = Machine == "x32";
  if (F == "elf")
    F = X32 ? "elfx32" : (AMD64 ? "elf64" : "elf32");
  else if (F == "macho")
    F = AMD64 ? "macho64" : "macho32";
  else if (F == "x64")
    F = "win64";
  if (F == "dosexe" || F == "rdf" || F == "xdf") {
    FormatInfo I;
    I.Supported = false;
    return I;
  }
  if (F == "ith" || F == "srec" || F == "win" || F == "aout" || F == "aoutb" ||
      F == "as86" || F == "obj" || F == "omf" || F == "ieee")
    return std::nullopt;
  return lookupNasmFormat(F);
}

//===----------------------------------------------------------------------===//
// Assembling
//===----------------------------------------------------------------------===//

// Runs YASM's "cpp" preprocessor (an external C preprocessor) and returns
// its output.
std::unique_ptr<MemoryBuffer> runCpp(const Config &C, Messages &Msg) {
  std::vector<std::string> Cmd;
  std::string Prog;
  if (auto P = sys::findProgramByName("cpp")) {
    Prog = *P;
  } else {
    // Look for clang next to this program, then on the PATH.
    SmallString<256> Dir(sys::path::parent_path(
        sys::fs::getMainExecutable(C.Argv0.c_str(), (void *)&runCpp)));
    for (StringRef Name : {"clang-cpp", "clang"}) {
      if (auto P = sys::findProgramByName(Name, {Dir})) {
        Prog = *P;
        break;
      }
      if (auto P = sys::findProgramByName(Name)) {
        Prog = *P;
        break;
      }
    }
    if (!Prog.empty())
      Cmd = {"-E", "-x", "assembler-with-cpp"};
  }
  if (Prog.empty()) {
    errs() << C.ProgName << ": FATAL: could not find a C preprocessor (cpp "
           << "or clang) for `-r cpp'\n";
    return nullptr;
  }
  for (const std::string &D : C.IncludeDirs)
    Cmd.push_back("-I" + D);
  for (const std::string &O : C.ParserOptions)
    if (StringRef(O).starts_with("-D") || StringRef(O).starts_with("-U"))
      Cmd.push_back(O);
  Cmd.push_back(C.Input);
  SmallString<128> Tmp;
  if (sys::fs::createTemporaryFile("llvm-nasm-cpp", "s", Tmp)) {
    errs() << C.ProgName << ": FATAL: unable to create a temporary file\n";
    return nullptr;
  }
  std::vector<StringRef> Argv{Prog};
  for (const std::string &A : Cmd)
    Argv.push_back(A);
  std::optional<StringRef> Redirects[] = {std::nullopt, StringRef(Tmp),
                                          std::nullopt};
  std::string ErrMsg;
  int RC =
      sys::ExecuteAndWait(Prog, Argv, std::nullopt, Redirects, 0, 0, &ErrMsg);
  auto Buf = MemoryBuffer::getFile(Tmp, /*IsText=*/true);
  sys::fs::remove(Tmp);
  if (RC != 0 || !Buf) {
    errs() << C.ProgName << ": FATAL: C preprocessor failed"
           << (ErrMsg.empty() ? "" : ": " + ErrMsg) << '\n';
    return nullptr;
  }
  return MemoryBuffer::getMemBufferCopy((*Buf)->getBuffer(), C.Input);
}

struct Assembly {
  SmallString<0> Object;
  std::vector<std::string> Dependencies;
};

bool assemble(const Config &C, const FormatInfo &F, Messages &Msg,
              Assembly &Result) {
  std::unique_ptr<MemoryBuffer> Input;
  bool UseCpp = C.Yasm && C.Preproc == "cpp";
  if (UseCpp) {
    Input = runCpp(C, Msg);
    if (!Input)
      return false;
  } else {
    auto BufOrErr = MemoryBuffer::getFileOrSTDIN(C.Input, /*IsText=*/true);
    if (!BufOrErr) {
      if (C.Yasm)
        errs() << C.ProgName << ": FATAL: Could not open input file\n";
      else
        errs() << C.ProgName << ": fatal: unable to open input file `"
               << C.Input << "' " << BufOrErr.getError().message() << '\n';
      return false;
    }
    Input = std::move(*BufOrErr);
  }

  // yasm -e with the GAS parser prints the input as the GAS preprocessor
  // leaves it (after cpp, if -r cpp).
  if (C.Yasm && C.Preprocess && C.Parser != "nasm") {
    outs() << Input->getBuffer();
    return true;
  }

  Triple TT(Triple::normalize(F.Triple));
  std::string Err;
  const Target *T = TargetRegistry::lookupTarget(TT, Err);
  if (!T) {
    errs() << C.ProgName << ": fatal: " << Err << '\n';
    return false;
  }
  MCTargetOptions MCOptions;
  MCOptions.X86RelaxRelocations = false;
  MCOptions.NasmELFSymbols = !C.Yasm;
  std::unique_ptr<MCRegisterInfo> MRI(T->createMCRegInfo(TT));
  std::unique_ptr<MCAsmInfo> MAI(T->createMCAsmInfo(*MRI, TT, MCOptions));
  std::unique_ptr<MCSubtargetInfo> STI(T->createMCSubtargetInfo(TT, "", ""));
  std::unique_ptr<MCInstrInfo> MCII(T->createMCInstrInfo());
  if (!MRI || !MAI || !STI || !MCII) {
    errs() << C.ProgName << ": fatal: unable to set up the X86 target\n";
    return false;
  }

  SourceMgr SrcMgr;
  SrcMgr.setDiagHandler(handleDiag, &Msg);
  SrcMgr.AddNewSourceBuffer(std::move(Input), SMLoc());
  SrcMgr.setIncludeDirs(C.IncludeDirs);
  SrcMgr.setVirtualFileSystem(vfs::getRealFileSystem());

  MCContext Ctx(TT, *MAI, *MRI, *STI, &SrcMgr);
  std::unique_ptr<MCObjectFileInfo> MOFI(
      T->createMCObjectFileInfo(Ctx, /*PIC=*/false));
  Ctx.setObjectFileInfo(MOFI.get());
  Ctx.setDiagnosticHandler(
      [&Msg](const SMDiagnostic &D, bool, const SourceMgr &,
             std::vector<const MDNode *> &) { Msg.print(D); });

  raw_svector_ostream OS(Result.Object);
  MCCodeEmitter *CE = T->createMCCodeEmitter(*MCII, Ctx);
  MCAsmBackend *MAB = T->createMCAsmBackend(*STI, *MRI, MCOptions);
  std::unique_ptr<MCStreamer> Str(T->createMCObjectStreamer(
      TT, Ctx, std::unique_ptr<MCAsmBackend>(MAB), MAB->createObjectWriter(OS),
      std::unique_ptr<MCCodeEmitter>(CE), *STI));

  bool GasParser = C.Yasm && (C.Parser == "gas" || C.Parser == "gnu");
  std::unique_ptr<MCAsmParser> Parser(
      GasParser ? llvm::createMCAsmParser(SrcMgr, Ctx, *Str, *MAI)
                : createMCNasmParser(SrcMgr, Ctx, *Str, *MAI));
  std::unique_ptr<MCTargetAsmParser> TAP(
      T->createMCAsmParser(*STI, *Parser, *MCII));
  if (!TAP) {
    errs() << C.ProgName << ": fatal: unable to set up the X86 parser\n";
    return false;
  }
  Parser->setTargetParser(*TAP);
  if (!GasParser) {
    for (const std::string &O : C.ParserOptions)
      Parser->addCommandLineOption(O);
    if (C.Yasm)
      Parser->addCommandLineOption("--yasm=" + C.Format);
    else
      Parser->addCommandLineOption("--format=" + C.Format);
    if (F.Flat && C.Yasm)
      Parser->addCommandLineOption("--format=" + C.Format);
    if (C.DepOnly) {
#ifdef _WIN32
      Parser->addCommandLineOption("--preprocess-output=NUL");
#else
      Parser->addCommandLineOption("--preprocess-output=/dev/null");
#endif
    } else if (C.Preprocess) {
      Parser->addCommandLineOption("--preprocess-output=" +
                                   (C.HaveOutput ? C.Output : std::string()));
    }
  }

  bool Failed = Parser->Run(/*NoInitialTextSection=*/false);
  Failed |= Msg.Errors != 0 || Ctx.hadError();

  // The files read: the input, the included files and the incbin files.
  StringSet<> Seen;
  for (unsigned I = 1, E = SrcMgr.getNumBuffers(); I <= E; ++I) {
    StringRef Name = SrcMgr.getMemoryBuffer(I)->getBufferIdentifier();
    if (Name.empty() || Name == "<stdin>" || !Seen.insert(Name).second)
      continue;
    Result.Dependencies.push_back(Name.str());
  }
  return !Failed;
}

void writeDependencies(const Config &C, const Assembly &A) {
  std::string Target;
  if (C.DepTarget)
    Target = *C.DepTarget;
  else
    Target = quoteForMake(C.Output);
  std::unique_ptr<raw_fd_ostream> File;
  raw_ostream *OS = &outs();
  if (C.DepFile && *C.DepFile != "-") {
    std::error_code EC;
    File = std::make_unique<raw_fd_ostream>(*C.DepFile, EC, sys::fs::OF_Text);
    if (EC) {
      errs() << C.ProgName << ": error: unable to write dependency file `"
             << *C.DepFile << "'\n";
      return;
    }
    OS = File.get();
  }
  if (C.Yasm) {
    *OS << Target << ':';
    for (const std::string &D : A.Dependencies)
      *OS << ' ' << D;
    *OS << '\n';
    return;
  }
  const char *Wrap = C.DepWmake ? " &\n " : " \\\n ";
  const char *Null = C.DepWmake ? "\t%null\n" : "";
  *OS << Target << " :";
  size_t LinePos = Target.size() + 2;
  for (const std::string &D : A.Dependencies) {
    std::string Q = quoteForMake(D);
    if (LinePos + Q.size() > 62 && LinePos > 1) {
      *OS << Wrap;
      LinePos = 1;
    }
    *OS << ' ' << Q;
    LinePos += Q.size() + 1;
  }
  *OS << "\n\n";
  if (C.DepPhony)
    for (const std::string &D : A.Dependencies)
      *OS << quoteForMake(D) << " :\n" << Null << '\n';
}

} // namespace

int main(int argc, char **argv) {
  InitLLVM X(argc, argv);
  Config C;
  C.Argv0 = argv[0];
  std::string Stem = lowerStem(argv[0]);
  std::vector<std::string> Args(argv + 1, argv + argc);
  // "--yasm-cli" (first) runs the YASM command line under any name.
  if (!Args.empty() && Args[0] == "--yasm-cli") {
    C.Yasm = true;
    Args.erase(Args.begin());
  } else {
    C.Yasm = StringRef(Stem).ends_with("yasm");
  }
  C.ProgName = Stem;
  if (C.Yasm && C.ProgName == "llvm-nasm")
    C.ProgName = "yasm";

  // NASMENV holds options read before the command line's.
  if (!C.Yasm) {
    if (std::optional<std::string> Env = sys::Process::GetEnv("NASMENV")) {
      SmallVector<StringRef, 8> Words;
      SplitString(*Env, Words);
      std::vector<std::string> EnvArgs(Words.begin(), Words.end());
      Args.insert(Args.begin(), EnvArgs.begin(), EnvArgs.end());
    }
  }
  if (!expandResponseFiles(C, Args))
    return 1;

  bool Exit = false;
  if (C.Yasm)
    parseYasmArgs(Args, C, Exit);
  else
    parseNasmArgs(Args, C, Exit);
  if (Exit)
    return 0;

  if (C.Input.empty()) {
    if (C.Yasm) {
      errs() << C.ProgName << ": No input files specified\n";
    } else {
      errs() << C.ProgName << ": fatal: no input file specified\n";
      printNasmUsage(C, errs());
    }
    return 1;
  }

  std::optional<FormatInfo> F = C.Yasm ? lookupYasmFormat(C.Format, C.Machine)
                                       : lookupNasmFormat(C.Format);
  if (!F) {
    if (C.Yasm) {
      errs() << C.ProgName << ": FATAL: unrecognized object format `"
             << C.Format << "'\n";
    } else {
      errs() << C.ProgName << ": fatal: unrecognised output format `"
             << C.Format << "' - use -hf for a list\n";
      printNasmUsage(C, errs());
    }
    return 1;
  }
  if (!F->Supported) {
    errs() << C.ProgName << ": fatal: output format `" << C.Format
           << "' is not supported by llvm-nasm\n";
    return 1;
  }
  if (C.Yasm) {
    if (!C.Machine.empty() && C.Machine != "x86" && C.Machine != "amd64" &&
        C.Machine != "x32") {
      errs() << C.ProgName << ": FATAL: `" << C.Machine
             << "' is not a valid machine for architecture `x86'\n";
      return 1;
    }
    if (C.Parser == "tasm") {
      errs() << C.ProgName << ": FATAL: parser `tasm' is not supported by "
             << "llvm-nasm\n";
      return 1;
    }
    if (C.Parser != "nasm" && C.Parser != "gas" && C.Parser != "gnu") {
      errs() << C.ProgName << ": FATAL: unrecognized parser `" << C.Parser
             << "'\n";
      return 1;
    }
    bool Gas = C.Parser != "nasm";
    if (C.Preproc.empty())
      C.Preproc = Gas ? "gas" : "nasm";
    bool OK =
        Gas ? (C.Preproc == "gas" || C.Preproc == "raw" || C.Preproc == "cpp")
            : (C.Preproc == "nasm" || C.Preproc == "raw");
    if (!OK) {
      errs() << C.ProgName << ": FATAL: `" << C.Preproc
             << "' is not a valid preprocessor for parser `" << C.Parser
             << "'\n";
      return 1;
    }
    if (Gas && F->Flat && !C.Preprocess && !C.DepOnly) {
      errs() << C.ProgName << ": FATAL: the bin format needs the nasm parser "
             << "in llvm-nasm\n";
      return 1;
    }
  }
  if (C.HadOptionError)
    return 1;

  // The default output name.
  if (!C.HaveOutput) {
    C.Output = setExtension(C.Input, F->Extension);
    if (C.Output == C.Input) {
      C.Output = C.Yasm ? "yasm.out" : "nasm.out";
      if (!C.Preprocess && !C.DepOnly)
        errs() << C.ProgName << ": warning: default output file same as "
               << "input, using `" << C.Output << "' for output\n";
    }
  }
  if (C.HaveOutput && !C.Preprocess && !C.DepOnly && C.Output == C.Input) {
    errs() << C.Input << ": fatal: will not overwrite input file\n";
    return 1;
  }
  if (C.DepWithAssembly && !C.DepFile)
    C.DepFile = C.Output + ".d";

  LLVMInitializeX86TargetInfo();
  LLVMInitializeX86TargetMC();
  LLVMInitializeX86AsmParser();

  Messages Msg;
  Msg.C = &C;
  if (!C.MsgFile.empty()) {
    std::error_code EC;
    Msg.File =
        std::make_unique<raw_fd_ostream>(C.MsgFile, EC, sys::fs::OF_Text);
    if (EC) {
      errs() << C.ProgName << ": fatal: unable to open error file `"
             << C.MsgFile << "'\n";
      return 1;
    }
    Msg.OS = Msg.File.get();
  } else if (C.MsgStdout) {
    Msg.OS = &outs();
  }

  Assembly A;
  bool OK = assemble(C, *F, Msg, A);
  if (C.DepOnly) {
    if (OK)
      writeDependencies(C, A);
    return OK ? 0 : 1;
  }
  if (C.Preprocess)
    return OK ? 0 : 1;

  // A flat binary goes straight to the file, so a large gap between
  // sections is not held in memory.
  bool Flat = OK && F->Flat;
  if (OK || C.KeepAll) {
    std::error_code EC;
    sys::fs::OpenFlags Flags =
        (F->Flat && C.Format != "bin") ? sys::fs::OF_Text : sys::fs::OF_None;
    ToolOutputFile Out(C.Output, EC, Flags);
    if (EC) {
      errs() << C.ProgName << ": fatal: unable to open output file `"
             << C.Output << "'\n";
      return 1;
    }
    if (Flat) {
      nasm::FlatBinaryOptions FO;
      FO.Format = C.Format;
      FO.InputName = C.Input;
      FO.OutputName = C.Output;
      FO.ProgName = C.ProgName;
      OK = nasm::writeFlatBinary(A.Object, FO, Out.os(), *Msg.OS);
    } else if (!F->Flat) {
      Out.os() << A.Object;
    }
    // A full disk shows up only here, as a stream error.
    Out.os().flush();
    if (std::error_code WE = Out.os().error()) {
      // One message is enough if the writer has already failed.
      if (OK)
        *Msg.OS << C.ProgName
                << ": fatal: unable to write output: " << WE.message() << '\n';
      Out.os().clear_error();
      OK = false;
    }
    if (OK || C.KeepAll)
      Out.keep();
  }
  if (!OK && !C.KeepAll) {
    // NASM removes the output of a failed run.
    sys::fs::remove(C.Output);
  }
  if (OK && C.DepWithAssembly)
    writeDependencies(C, A);
  return OK ? 0 : 1;
}
