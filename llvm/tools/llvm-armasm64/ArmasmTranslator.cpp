//===- ArmasmTranslator.cpp - armasm64 source to MC assembly --------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ArmasmTranslator.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SHA1.h"
#include "llvm/Support/SHA256.h"
#include <map>
#include <memory>
#include <optional>
#include <set>

using namespace llvm;
using namespace llvm::armasm;

namespace {

struct Loc {
  unsigned File = 0;
  unsigned Line = 0;
};

struct SrcLine {
  std::string Text;
  Loc L;
};

struct Value {
  enum KindTy { Int, Bool, Str } Kind = Int;
  int64_t I = 0;
  bool B = false;
  std::string S;
  static Value mkInt(int64_t V) {
    Value R;
    R.Kind = Int;
    R.I = V;
    return R;
  }
  static Value mkBool(bool V) {
    Value R;
    R.Kind = Bool;
    R.B = V;
    return R;
  }
  static Value mkStr(std::string V) {
    Value R;
    R.Kind = Str;
    R.S = std::move(V);
    return R;
  }
};

struct Macro {
  std::string Name;
  std::string LabelParam; // without '$'
  std::vector<std::string> Params;
  std::vector<std::optional<std::string>> Defaults;
  std::vector<SrcLine> Body;
  unsigned File = 0; // the file that defines the macro
};

struct MacroCtx {
  const Macro *M = nullptr;
  Loc CallLoc; // the line that invoked the macro
  StringMap<std::string> Args;
  StringMap<Value> Locals;
};

enum class Flow { Normal, End, MExit, Abort };

// Expression tree for armasm expressions.
struct Expr {
  enum KindTy { Num, Str, Sym, LocalRef, Here, Un, Bin } Kind = Num;
  int64_t N = 0;
  std::string S; // symbol, string, operator or local label reference
  std::unique_ptr<Expr> A, B;
};

bool isIdentStart(char C) { return isAlpha(C) || C == '_'; }
bool isIdentChar(char C) { return isAlnum(C) || C == '_'; }

std::string upper(StringRef S) { return S.upper(); }

// Quote a symbol name for the MC parser when needed.
std::string quoteSym(StringRef Name) {
  bool Plain = !Name.empty() && !isDigit(Name[0]);
  for (char C : Name)
    if (!isAlnum(C) && C != '_' && C != '.' && C != '$')
      Plain = false;
  if (Plain)
    return Name.str();
  std::string R = "\"";
  for (char C : Name) {
    if (C == '"' || C == '\\')
      R += '\\';
    R += C;
  }
  return R + "\"";
}

// Split on top-level commas, honoring strings, |symbols| and brackets.
// A macro argument written as one quoted string is passed without its
// quotes, with doubled quotes inside it reduced to one.
std::string unquoteArg(StringRef A) {
  if (A.size() < 2 || A.front() != '"' || A.back() != '"')
    return A.str();
  std::string R;
  for (size_t I = 1; I + 1 < A.size(); ++I) {
    if (A[I] == '"') {
      if (I + 2 < A.size() && A[I + 1] == '"') {
        R += '"';
        ++I;
        continue;
      }
      return A.str(); // not a single string literal
    }
    R += A[I];
  }
  return R;
}

// Register number for :RCONST:, or -1.
int registerNumber(StringRef Name) {
  std::string L = Name.lower();
  StringRef R = L;
  if (R == "fp")
    return 29;
  if (R == "lr")
    return 30;
  if (R == "sp" || R == "wsp" || R == "xzr" || R == "wzr")
    return 31;
  if (R.size() >= 2 && (R[0] == 'x' || R[0] == 'w' || R[0] == 'r')) {
    unsigned N;
    if (!R.drop_front().getAsInteger(10, N) && N <= 30)
      return N;
  }
  return -1;
}

std::vector<std::string> splitCommas(StringRef S) {
  std::vector<std::string> Out;
  int Depth = 0;
  size_t Start = 0;
  for (size_t I = 0; I < S.size(); ++I) {
    char C = S[I];
    if (C == '"') {
      for (++I; I < S.size(); ++I) {
        if (S[I] == '"') {
          if (I + 1 < S.size() && S[I + 1] == '"') {
            ++I;
            continue;
          }
          break;
        }
      }
    } else if (C == '\'' && I + 2 < S.size() && S[I + 2] == '\'') {
      I += 2;
    } else if (C == '|' && I + 1 < S.size()) {
      size_t E = S.find('|', I + 1);
      // Only a symbol if nothing but name characters sit between the bars.
      if (E != StringRef::npos &&
          S.substr(I + 1, E - I - 1).find_first_of(" \t,") == StringRef::npos)
        I = E;
    } else if (C == '(' || C == '[' || C == '{') {
      ++Depth;
    } else if (C == ')' || C == ']' || C == '}') {
      --Depth;
    } else if (C == ',' && Depth <= 0) {
      Out.push_back(S.substr(Start, I - Start).trim().str());
      Start = I + 1;
    }
  }
  StringRef Last = S.substr(Start).trim();
  if (!Last.empty() || !Out.empty())
    Out.push_back(Last.str());
  return Out;
}

// Operators written :NAME: and their meaning.
struct NamedOp {
  const char *Name;
  bool Unary;
  int Prec;        // binary precedence
  const char *Gas; // GNU operator, or null if only evaluable here
};

const NamedOp NamedOps[] = {
    {"MOD", false, 7, "%"},          {"LEFT", false, 6, nullptr},
    {"RIGHT", false, 6, nullptr},    {"CC", false, 6, nullptr},
    {"SHL", false, 5, "<<"},         {"SHR", false, 5, ">>"},
    {"ROL", false, 5, nullptr},      {"ROR", false, 5, nullptr},
    {"AND", false, 4, "&"},          {"OR", false, 4, "|"},
    {"EOR", false, 4, "^"},          {"LAND", false, 2, "&&"},
    {"LOR", false, 2, "||"},         {"LEOR", false, 2, nullptr},
    {"NOT", true, 0, "~"},           {"LNOT", true, 0, "!"},
    {"DEF", true, 0, nullptr},       {"LEN", true, 0, nullptr},
    {"CHR", true, 0, nullptr},       {"STR", true, 0, nullptr},
    {"UPPERCASE", true, 0, nullptr}, {"LOWERCASE", true, 0, nullptr},
    {"RCONST", true, 0, nullptr},
};

const NamedOp *findNamedOp(StringRef Name) {
  for (const NamedOp &O : NamedOps)
    if (Name.equals_insensitive(O.Name))
      return &O;
  return nullptr;
}

// Parse ":NAME:" at S[I]; returns the operator name length including colons.
size_t matchNamedOp(StringRef S, size_t I, const NamedOp *&Op) {
  if (I >= S.size() || S[I] != ':')
    return 0;
  size_t J = I + 1;
  while (J < S.size() && isAlpha(S[J]))
    ++J;
  if (J == I + 1 || J >= S.size() || S[J] != ':')
    return 0;
  Op = findNamedOp(S.substr(I + 1, J - I - 1));
  return Op ? J - I + 1 : 0;
}

} // namespace

struct Translator::Impl {
  TranslatorOptions Opts;
  DiagFn Report;

  std::vector<std::string> Files;
  std::vector<std::vector<std::string>> FileLines;
  std::string Out;
  unsigned OutFile = ~0u, OutNext = 0;
  // The last DCB/DCW/DCD/DCQ line written, for RELOC.
  size_t LastDataStart = 0, LastDataEnd = std::string::npos;
  std::string LastDataDir;
  unsigned Errors = 0;

  StringMap<Value> Globals;
  std::vector<MacroCtx *> MacroStack;
  StringMap<Macro> Macros;
  StringMap<int64_t> Consts;
  StringSet<> KnownSyms;
  StringSet<> RegAliases; // names given by RN, DN, QN and SN, lower case
  // The EQU constants of a first pass over the source. armasm64 rejects an
  // operand that uses a constant defined further down; with these the error
  // names the constant instead of leaving a reference to an unknown symbol.
  StringMap<int64_t> ForwardConsts;
  StringSet<> UsedNames; // names written to the output as symbols
  StringSet<> Imported;  // names declared with IMPORT or EXTERN
  StringSet<> DefinedLabels;
  // IMPORT sym, WEAK alias: the alias and where it was named. armasm64
  // takes no alias that is a label of this file, even an exported one.
  std::vector<std::pair<std::string, Loc>> WeakAliases;
  std::vector<std::string> WeakSyms; // the weak externals with an alias
  StringMap<Loc> FirstUse;

  void noteUse(StringRef Name) {
    UsedNames.insert(Name);
    FirstUse.try_emplace(Name, Cur);
  }
  StringMap<std::string> OpenedAreas; // area -> .section operands
  StringMap<std::string> AreaStarts;  // area -> label at its start
  std::string CurAreaStart;
  std::set<unsigned> LocalLabels;
  int64_t MapCounter = 0;
  unsigned IncludeDepth = 0;

  // CodeView: the checksum of each file and its .cv_file number once used.
  // Each area with code gets one .cv_func_id and one line table, from its
  // first instruction to the end of its last code range; a range ends at the
  // next AREA or END. Ranges of one area are contiguous in its section.
  std::vector<std::string> FileChecksums;
  std::vector<unsigned> CVFileIds;
  unsigned NextCVFile = 1, NextCVFunc = 0, CVFunc = 0;
  bool CVOpen = false;
  StringMap<unsigned> AreaCVFunc;
  std::vector<unsigned> CVFuncEnds; // per function, the last end label
  // The COMDAT symbol a function's section goes with, empty if none. Its
  // line table then goes in an associative .debug$S section, so the linker
  // drops both together.
  std::vector<std::string> CVFuncComdat;
  std::string CurArea;
  StringMap<std::string> AreaComdats;
  // The last line given a .cv_loc in the open code range, so a line that
  // writes several instructions gets one line table entry.
  unsigned CVLastFile = 0, CVLastLine = 0;
  // Where the line table entry of the next line goes, after an ALIGN.
  size_t PendingCVPos = std::string::npos;

  // Areas with the CODE attribute, and whether the current one is one.
  StringSet<> CodeAreas, DataAreas;
  bool CurCode = false, CurData = false;
  // Symbol types. armasm64 gives the function type to an exported label
  // inside a PROC, to a PROC label only with -g, and to EXPORT sym [FUNC].
  // MC keeps a branch to a symbol of function type as a relocation, as
  // armasm64 does for exported labels and PROC labels, so all of these get
  // the type here, and the driver clears it in the object where armasm64
  // would not set it.
  enum : unsigned { LabelProc = 1, LabelInProc = 2 };
  StringSet<> ExportedSyms;
  StringSet<> FuncAttrSyms;       // EXPORT sym [FUNC]
  StringMap<unsigned> CodeLabels; // label in a code area -> Label* flags
  StringSet<> TypedSyms;
  // The PROC that is open, and the area it is in.
  bool InProc = false;
  std::string ProcArea;

  // CodeView symbol records (-g), as armasm64 writes them: S_GPROC32 and
  // S_END around each PROC, S_LABEL32 for the other labels in code areas,
  // and S_LDATA32 or, when exported, S_GDATA32 for labels in other areas.
  // They are grouped by the COMDAT key of their area, since the records of
  // a COMDAT section go in its associative .debug$S section. A record for a
  // label in another area while a PROC is open goes after the procedures,
  // so it is not taken as part of one.
  struct CVSym {
    enum KindT { Proc, End, Label, Data } Kind;
    std::string Name;
    unsigned ProcId = 0;
    // The CodeView type of a data label, from the directive on its line.
    unsigned Type = 0;
    // The symbol the record points to, when not the one named Name.
    std::string At;
    CVSym(KindT K, std::string N, unsigned P = 0)
        : Kind(K), Name(std::move(N)), ProcId(P) {}
  };
  struct CVGroup {
    std::vector<CVSym> Syms, Deferred;
  };
  std::map<std::string, CVGroup> CVGroups;
  unsigned NextCVProc = 0, NextCVRec = 0;
  int CVProc = -1; // the open procedure, or -1
  std::string CVProcGroup;
  std::vector<bool> CVProcHasEnd;
  // The CodeView type of a label on the statement being processed: the
  // type of the data its directive writes, 0 for none.
  unsigned CVDataType = 0;
  // Lines read so far, counting the lines of macro expansions; armasm64
  // names the record of a local label 1 on that line _lc001_<line>_.
  unsigned CVLineCount = 0;
  unsigned NextCVLocal = 0;
  // A label in a code area gets a temporary twin at the same address, and a
  // symbol in an expression with a subtraction is written as a placeholder
  // that becomes that twin at the end when the label is in the area of the
  // expression. MC keeps a relocation for a difference that starts at a
  // function symbol; armasm64 folds it when both ends are in one section.
  StringMap<std::string> LabelTwins; // label -> .Larmasm_fN
  StringMap<std::string> LabelAreas; // label -> area it is defined in
  struct DiffAlias {
    std::string Name, Area;
  };
  std::vector<DiffAlias> DiffAliases;
  std::map<std::pair<std::string, std::string>, unsigned> DiffAliasIds;
  unsigned DiffDepth = 0;

  // Listing: every processed line, and the label pair around its bytes.
  struct ListEntry {
    Loc L;
    unsigned Depth;
    bool Skipped;
    int Label;
    std::string Text;
  };
  std::vector<ListEntry> Listing;
  int CurListEntry = -1;
  unsigned NextListLabel = 0;
  int PendingListEnd = -1;
  // Where the end label written right after the last data line ends, so a
  // RELOC can still find that line.
  size_t LastDataTrailerEnd = std::string::npos;

  Loc Cur; // location of the statement being processed

  Impl(TranslatorOptions O, DiagFn R) : Opts(std::move(O)), Report(R) {}

  // ---- diagnostics -------------------------------------------------------

  void diag(Diagnostic::Kind K, Loc L, const Twine &Msg) {
    Diagnostic D;
    D.K = K;
    if (L.File < Files.size())
      D.File = Files[L.File];
    D.Line = L.Line;
    D.Message = Msg.str();
    if (K == Diagnostic::Error)
      ++Errors;
    Report(D);
  }
  void error(const Twine &Msg) { diag(Diagnostic::Error, Cur, Msg); }
  void warning(const Twine &Msg) { diag(Diagnostic::Warning, Cur, Msg); }

  // ---- output ------------------------------------------------------------

  void emit(const Twine &Text) {
    if (Cur.File != OutFile || Cur.Line != OutNext) {
      Out += "# " + std::to_string(Cur.Line) + " \"" + Files[Cur.File] + "\"\n";
      OutFile = Cur.File;
    }
    Out += Text.str();
    Out += '\n';
    OutNext = Cur.Line + 1;
  }

  // A line written without a marker. The next line gets a fresh marker.
  void emitRaw(const Twine &Text) {
    Out += Text.str();
    Out += '\n';
    OutNext = 0;
  }

  // ---- listing -----------------------------------------------------------

  void listLine(Loc L, bool Skipped) {
    if (!Opts.Listing)
      return;
    Listing.push_back({L, (unsigned)MacroStack.size(), Skipped, -1, ""});
    CurListEntry = Listing.size() - 1;
  }

  // Called right before the first byte of the current line.
  void listMark() {
    if (!Opts.Listing || CurListEntry < 0 || Listing[CurListEntry].Label >= 0)
      return;
    int N = NextListLabel++;
    Listing[CurListEntry].Label = N;
    emitRaw(".Larmasm_lst" + Twine(N) + ":");
    PendingListEnd = N;
  }

  // Called after the last byte of a line, before the next line is handled.
  void listEnd() {
    if (PendingListEnd < 0)
      return;
    bool AfterData = LastDataEnd == Out.size();
    emitRaw(".Larmasm_lste" + Twine(PendingListEnd) + ":");
    PendingListEnd = -1;
    if (AfterData)
      LastDataTrailerEnd = Out.size();
  }

  // ---- CodeView ----------------------------------------------------------

  static std::string cvQuote(StringRef S) {
    std::string R = "\"";
    for (unsigned char C : S) {
      if (C == '"' || C == '\\') {
        R += '\\';
        R += C;
      } else if (C < 0x20 || C == 0x7f) {
        R += '\\';
        R += char('0' + (C >> 6));
        R += char('0' + ((C >> 3) & 7));
        R += char('0' + (C & 7));
      } else {
        R += C;
      }
    }
    return R + "\"";
  }

  // The .cv_file number of a file; Text gets the directive on first use.
  unsigned cvFile(unsigned F, std::string &Text) {
    if (CVFileIds.size() <= F)
      CVFileIds.resize(F + 1, 0);
    if (CVFileIds[F])
      return CVFileIds[F];
    unsigned Id = NextCVFile++;
    CVFileIds[F] = Id;
    SmallString<256> Path(Files[F]);
    sys::fs::make_absolute(Path);
    sys::path::remove_dots(Path, /*remove_dot_dot=*/true);
    std::string Sum = F < FileChecksums.size() ? FileChecksums[F] : "";
    Text += "\t.cv_file\t" + std::to_string(Id) + " " + cvQuote(Path);
    if (!Sum.empty())
      Text += " \"" + Sum + "\" " + (Opts.ChecksumSHA1 ? "2" : "3");
    Text += "\n";
    return Id;
  }

  // Called right before a line writes bytes in a code area. The entry for
  // an ALIGN line goes to the next line that writes bytes, placed before
  // the padding: armasm64 gives no entry to an ALIGN that pads nothing.
  void cvLoc() {
    if (!Opts.CodeView || !CurCode)
      return;
    Loc L = MacroStack.empty() ? Cur : MacroStack.front()->CallLoc;
    if (L.File == 0 || L.File >= Files.size())
      return;
    std::string Text;
    unsigned FileId = cvFile(L.File, Text);
    if (!CVOpen) {
      CVOpen = true;
      auto [It, New] = AreaCVFunc.try_emplace(CurArea, NextCVFunc);
      CVFunc = It->second;
      if (New) {
        ++NextCVFunc;
        CVFuncEnds.push_back(0);
        CVFuncComdat.push_back(AreaComdats.lookup(CurArea));
        Text += "\t.cv_func_id\t" + std::to_string(CVFunc) + "\n";
        Text += ".Larmasm_cvb" + std::to_string(CVFunc) + ":\n";
      }
      CVLastFile = CVLastLine = 0;
    }
    if (FileId != CVLastFile || L.Line != CVLastLine) {
      CVLastFile = FileId;
      CVLastLine = L.Line;
      Text += "\t.cv_loc\t" + std::to_string(CVFunc) + " " +
              std::to_string(FileId) + " " + std::to_string(L.Line) +
              " 0 is_stmt 1\n";
    }
    if (PendingCVPos != std::string::npos) {
      // A line marker follows PendingCVPos, so the inserted lines do not
      // shift the lines of the text after them.
      Out.insert(PendingCVPos, Text);
      PendingCVPos = std::string::npos;
      return;
    }
    if (!Text.empty()) {
      Text.pop_back();
      emit(Text);
    }
  }

  // An ALIGN in a code area: its padding goes with the next line that
  // writes bytes.
  void cvAlign() {
    if (!Opts.CodeView || !CurCode)
      return;
    OutNext = 0; // the next emit() writes a line marker
    PendingCVPos = Out.size();
  }

  // Ends the current code range, before a section switch.
  void cvClose() {
    if (!CVOpen)
      return;
    unsigned K = ++CVFuncEnds[CVFunc];
    emit(".Larmasm_cve" + Twine(CVFunc) + "_" + Twine(K) + ":");
    CVOpen = false;
    CVLastFile = CVLastLine = 0;
    PendingCVPos = std::string::npos;
  }

  void emitCodeViewSection() {
    cvEndProc();
    cvClose();
    SmallString<256> Obj(Opts.ObjectName);
    if (!Obj.empty()) {
      sys::fs::make_absolute(Obj);
      sys::path::remove_dots(Obj, /*remove_dot_dot=*/true);
    }
    // CV_CFL_ARM64 and CV_CFL_ARM64EC; CV_CFL_MASM is language 3.
    unsigned Machine = Opts.Arm64EC ? 0xF8 : 0xF6;
    emit("\t.section\t.debug$S,\"dr\"");
    emit("\t.p2align\t2");
    emit("\t.long\t4");
    emit("\t.long\t241");
    emit("\t.long\t.Larmasm_cvs1-.Larmasm_cvs0");
    emit(".Larmasm_cvs0:");
    emit("\t.short\t.Larmasm_cvo1-.Larmasm_cvo0");
    emit(".Larmasm_cvo0:");
    emit("\t.short\t4353"); // S_OBJNAME
    emit("\t.long\t0");
    emit("\t.asciz\t" + cvQuote(Obj));
    emit("\t.p2align\t2");
    emit(".Larmasm_cvo1:");
    emit("\t.short\t.Larmasm_cvc1-.Larmasm_cvc0");
    emit(".Larmasm_cvc0:");
    emit("\t.short\t4412"); // S_COMPILE3
    // Language 3 (MASM); flag 0x200 is NoDbgInfo.
    emit("\t.long\t" + Twine(Opts.CodeView ? 3 : 0x203));
    emit("\t.short\t" + Twine(Machine));
    for (int I = 0; I < 2; ++I) {
      emit("\t.short\t" + Twine(LLVM_VERSION_MAJOR));
      emit("\t.short\t" + Twine(LLVM_VERSION_MINOR));
      emit("\t.short\t" + Twine(LLVM_VERSION_PATCH));
      emit("\t.short\t0");
    }
    emit("\t.asciz\t\"LLVM armasm64-compatible assembler " LLVM_VERSION_STRING
         "\"");
    emit("\t.p2align\t2");
    emit(".Larmasm_cvc1:");
    if (Opts.CodeView)
      emitCVSyms("", /*Wrap=*/false);
    if (Opts.CodeView && !Opts.SourceLink.empty()) {
      // S_SOURCELINK points to the LF_STRING_ID 0x1002 in .debug$T.
      emit(cvRecord(0x117E, "\t.long\t4098\n"));
    }
    emit(".Larmasm_cvs1:");
    emit("\t.p2align\t2");
    if (!Opts.CodeView)
      return;
    auto lineTable = [&](unsigned F) {
      emit("\t.cv_linetable\t" + Twine(F) + ", .Larmasm_cvb" + Twine(F) +
           ", .Larmasm_cve" + Twine(F) + "_" + Twine(CVFuncEnds[F]));
    };
    for (unsigned F = 0; F < NextCVFunc; ++F)
      if (CVFuncComdat[F].empty())
        lineTable(F);
    if (NextCVFile > 1) {
      emit("\t.cv_filechecksums");
      emit("\t.cv_stringtable");
    }
    std::set<std::string> Keys;
    for (unsigned F = 0; F < NextCVFunc; ++F)
      Keys.insert(CVFuncComdat[F]);
    for (const auto &G : CVGroups)
      Keys.insert(G.first);
    for (const std::string &K : Keys) {
      if (K.empty())
        continue;
      emit("\t.section\t.debug$S,\"dr\",associative," + quoteSym(K));
      emit("\t.p2align\t2");
      emit("\t.long\t4");
      emitCVSyms(K, /*Wrap=*/true);
      for (unsigned F = 0; F < NextCVFunc; ++F)
        if (CVFuncComdat[F] == K)
          lineTable(F);
    }
    // The type of every procedure: LF_ARGLIST with no arguments (0x1000)
    // and LF_PROCEDURE returning void with the near C convention (0x1001).
    // armasm64 writes them with -g even when there is no PROC.
    emit("\t.section\t.debug$T,\"dr\"");
    emit("\t.p2align\t2");
    emit("\t.long\t4");
    emit("\t.short\t6");
    emit("\t.short\t4609"); // LF_ARGLIST
    emit("\t.long\t0");
    emit("\t.short\t14");
    emit("\t.short\t4104"); // LF_PROCEDURE
    emit("\t.long\t3");     // T_VOID
    emit("\t.byte\t0");
    emit("\t.byte\t0");
    emit("\t.short\t0");
    emit("\t.long\t4096");
    if (Opts.SourceLink.empty())
      return;
    // LF_STRING_ID 0x1002 with the Source Link text, not padded.
    emit("\t.short\t" + Twine(Opts.SourceLink.size() + 7));
    emit("\t.short\t5637"); // LF_STRING_ID
    emit("\t.long\t0");
    emit("\t.asciz\t" + cvQuote(Opts.SourceLink));
  }

  void emitLabel(StringRef Label, bool Proc = false) {
    if (Label.empty())
      return;
    if (isDigit(Label[0])) {
      size_t E = 0;
      while (E < Label.size() && isDigit(Label[E]))
        ++E;
      unsigned N = 0;
      Label.substr(0, E).getAsInteger(10, N);
      LocalLabels.insert(N);
      emit(Label.substr(0, E) + ":");
      if (Opts.CodeView) {
        std::string At = ".Larmasm_lc" + std::to_string(NextCVLocal++);
        emit(At + ":");
        char Buf[32];
        snprintf(Buf, sizeof(Buf), "_lc%03u_%06u_", N % 1000,
                 CVLineCount % 1000000);
        cvSymbol(Buf, false, At);
      }
      return;
    }
    KnownSyms.insert(Label);
    DefinedLabels.insert(Label);
    emit(quoteSym(Label) + ":");
    if (CurCode) {
      std::string Twin = ".Larmasm_f" + std::to_string(LabelTwins.size());
      if (LabelTwins.try_emplace(Label, Twin).second)
        emit(Twin + ":");
      LabelAreas[Label] = CurArea;
      unsigned Flags = Proc                              ? LabelProc
                       : (InProc && ProcArea == CurArea) ? LabelInProc
                                                         : 0;
      CodeLabels.try_emplace(Label, Flags);
      maybeType(Label);
    }
    cvSymbol(Label, Proc);
  }

  // Notes the CodeView record for a label just defined. At names the
  // symbol at its address when that is not Label.
  void cvSymbol(StringRef Label, bool Proc, StringRef At = "") {
    if (!Opts.CodeView)
      return;
    std::string Group = AreaComdats.lookup(CurArea);
    CVGroup &G = CVGroups[Group];
    if (Proc && CurCode) {
      cvEndProc();
      CVProc = NextCVProc++;
      CVProcGroup = Group;
      CVProcHasEnd.push_back(false);
      G.Syms.push_back({CVSym::Proc, Label.str(), unsigned(CVProc)});
      return;
    }
    // armasm64 writes no record for a label in a |.pdata| area.
    if (!CurCode && StringRef(CurArea).starts_with(".pdata{"))
      return;
    CVSym S{CurCode ? CVSym::Label : CVSym::Data, Label.str()};
    S.Type = CVDataType;
    S.At = At.str();
    if (CVProc >= 0 && (!InProc || ProcArea != CurArea))
      G.Deferred.push_back(S);
    else
      G.Syms.push_back(S);
  }

  // Closes the open procedure. Its end label is written here when the
  // current area is the procedure's, else the procedure gets size 0.
  void cvEndProc() {
    if (CVProc < 0)
      return;
    if (InProc && ProcArea == CurArea) {
      emit(".Larmasm_pe" + Twine(CVProc) + ":");
      CVProcHasEnd[CVProc] = true;
    }
    CVGroups[CVProcGroup].Syms.push_back({CVSym::End, "", unsigned(CVProc)});
    CVProc = -1;
  }

  // One symbol record: its length, kind and fields, padded to 4 bytes.
  std::string cvRecord(unsigned Kind, const std::string &Body) {
    std::string N = std::to_string(NextCVRec++);
    std::string B = ".Larmasm_cvr" + N + "b", E = ".Larmasm_cvr" + N + "e";
    return "\t.short\t" + E + "-" + B + "\n" + B + ":\n\t.short\t" +
           std::to_string(Kind) + "\n" + Body + "\t.p2align\t2\n" + E + ":\n";
  }

  std::string cvSymText(const CVSym &S) {
    std::string Sym = S.At.empty() ? quoteSym(S.Name) : S.At;
    std::string Loc = "\t.secrel32\t" + Sym + "\n\t.secidx\t" + Sym + "\n";
    switch (S.Kind) {
    case CVSym::Proc: {
      std::string Size = "0";
      if (CVProcHasEnd[S.ProcId])
        Size = ".Larmasm_pe" + std::to_string(S.ProcId) + "-" +
               LabelTwins.lookup(S.Name);
      // S_GPROC32, or S_LPROC32 when not exported: parent, end and next
      // are 0 in an object file; the debug range is the whole procedure;
      // type 0x1001 is the LF_PROCEDURE in .debug$T.
      return cvRecord(ExportedSyms.contains(S.Name) ? 0x1110 : 0x110F,
                      "\t.long\t0\n\t.long\t0\n\t.long\t0\n"
                      "\t.long\t" +
                          Size + "\n\t.long\t0\n\t.long\t" + Size +
                          "\n\t.long\t4097\n" + Loc + "\t.byte\t0\n\t.asciz\t" +
                          cvQuote(S.Name) + "\n");
    }
    case CVSym::End:
      return cvRecord(0x0006, "");
    case CVSym::Label:
      return cvRecord(0x1105,
                      Loc + "\t.byte\t0\n\t.asciz\t" + cvQuote(S.Name) + "\n");
    case CVSym::Data:
      return cvRecord(ExportedSyms.contains(S.Name) ? 0x110D : 0x110C,
                      "\t.long\t" + std::to_string(S.Type) + "\n" + Loc +
                          "\t.asciz\t" + cvQuote(S.Name) + "\n");
    }
    return "";
  }

  // The records of one group, inside a DEBUG_S_SYMBOLS subsection when
  // Wrap is set.
  void emitCVSyms(const std::string &Key, bool Wrap) {
    auto It = CVGroups.find(Key);
    if (It == CVGroups.end())
      return;
    std::string Text;
    for (const CVSym &S : It->second.Syms)
      Text += cvSymText(S);
    for (const CVSym &S : It->second.Deferred)
      Text += cvSymText(S);
    if (Text.empty())
      return;
    Text.pop_back();
    if (!Wrap) {
      emit(Text);
      return;
    }
    std::string N = std::to_string(NextCVRec++);
    emit("\t.long\t241");
    emit("\t.long\t.Larmasm_cvg" + N + "e-.Larmasm_cvg" + N + "b");
    emit(".Larmasm_cvg" + N + "b:");
    emit(Text);
    emit(".Larmasm_cvg" + N + "e:");
  }

  // Give a label the function type for MC; see TypedSyms.
  void maybeType(StringRef Name) {
    if (TypedSyms.contains(Name))
      return;
    auto It = CodeLabels.find(Name);
    if (It == CodeLabels.end())
      return;
    if (!(It->second & LabelProc) && !ExportedSyms.contains(Name))
      return;
    TypedSyms.insert(Name);
    emitFunctionType(quoteSym(Name));
  }

  // The placeholder to write for a symbol inside a difference.
  std::string diffSymbol(StringRef Name) {
    auto [It, New] = DiffAliasIds.try_emplace(
        std::make_pair(Name.str(), CurArea), DiffAliases.size());
    if (New)
      DiffAliases.push_back({Name.str(), CurArea});
    return ".Larmasm_d" + std::to_string(It->second);
  }

  // Replace each placeholder for a symbol in a difference by the label's
  // twin when the label is in the area of the expression, and by the symbol
  // itself otherwise.
  void replaceDiffSymbols() {
    if (DiffAliases.empty())
      return;
    std::vector<std::string> Rep;
    for (const DiffAlias &D : DiffAliases) {
      auto Twin = LabelTwins.find(D.Name);
      if (Twin != LabelTwins.end() && LabelAreas.lookup(D.Name) == D.Area)
        Rep.push_back(Twin->second);
      else
        Rep.push_back(quoteSym(D.Name));
    }
    static constexpr StringLiteral Prefix(".Larmasm_d");
    std::string R;
    R.reserve(Out.size());
    StringRef S = Out;
    while (true) {
      size_t P = S.find(Prefix);
      if (P == StringRef::npos)
        break;
      size_t E = P + Prefix.size();
      while (E < S.size() && isDigit(S[E]))
        ++E;
      unsigned N = 0;
      R += S.substr(0, P);
      if (!S.slice(P + Prefix.size(), E).getAsInteger(10, N) && N < Rep.size())
        R += Rep[N];
      else
        R += S.slice(P, E);
      S = S.substr(E);
    }
    R += S;
    Out = std::move(R);
  }

  // ---- files -------------------------------------------------------------

  unsigned addFile(StringRef Name, StringRef Contents) {
    Files.push_back(Name.str());
    if (Opts.CodeView) {
      ArrayRef<uint8_t> Bytes(
          reinterpret_cast<const uint8_t *>(Contents.data()), Contents.size());
      FileChecksums.resize(Files.size());
      if (Opts.ChecksumSHA1) {
        auto H = SHA1::hash(Bytes);
        FileChecksums.back() = toHex(ArrayRef<uint8_t>(H), /*LowerCase=*/false);
      } else {
        auto H = SHA256::hash(Bytes);
        FileChecksums.back() = toHex(ArrayRef<uint8_t>(H), /*LowerCase=*/false);
      }
    }
    std::vector<std::string> Lines;
    if (Contents.starts_with("\xEF\xBB\xBF"))
      Contents = Contents.drop_front(3);
    SmallVector<StringRef, 0> Parts;
    Contents.split(Parts, '\n');
    if (!Parts.empty() && Parts.back().empty())
      Parts.pop_back();
    for (StringRef P : Parts)
      Lines.push_back(P.rtrim("\r").str());
    FileLines.push_back(std::move(Lines));
    return Files.size() - 1;
  }

  std::vector<SrcLine> linesOf(unsigned F) {
    std::vector<SrcLine> R;
    for (unsigned I = 0; I < FileLines[F].size(); ++I)
      R.push_back({FileLines[F][I], Loc{F, I + 1}});
    return R;
  }

  std::optional<std::string> resolveFile(StringRef Name) {
    if (sys::path::is_absolute(Name))
      return sys::fs::exists(Name) ? std::optional<std::string>(Name.str())
                                   : std::nullopt;
    SmallVector<std::string, 8> Dirs;
    if (Cur.File < Files.size())
      Dirs.push_back(sys::path::parent_path(Files[Cur.File]).str());
    for (const std::string &D : Opts.IncludeDirs)
      Dirs.push_back(D);
    Dirs.push_back("");
    for (const std::string &D : Dirs) {
      SmallString<256> P(D);
      sys::path::append(P, Name);
      if (sys::fs::is_regular_file(P))
        return std::string(P);
    }
    return std::nullopt;
  }

  // ---- variables ---------------------------------------------------------

  Value *findVar(StringRef Name) {
    if (!MacroStack.empty()) {
      auto It = MacroStack.back()->Locals.find(Name);
      if (It != MacroStack.back()->Locals.end())
        return &It->second;
    }
    auto It = Globals.find(Name);
    return It == Globals.end() ? nullptr : &It->second;
  }

  static std::string valueText(const Value &V) {
    switch (V.Kind) {
    case Value::Int:
      return std::to_string(V.I);
    case Value::Bool:
      return V.B ? "{TRUE}" : "{FALSE}";
    case Value::Str:
      return V.S;
    }
    return "";
  }

  // An arithmetic variable substitutes as hexadecimal digits, 8 when the
  // value fits in 32 bits and 16 otherwise, as armasm64 writes them.
  static std::string substText(int64_t V) {
    bool Fits = V >= INT32_MIN && V <= int64_t(UINT32_MAX);
    std::string R = utohexstr(Fits ? uint64_t(uint32_t(V)) : uint64_t(V));
    return std::string((Fits ? 8 : 16) - R.size(), '0') + R;
  }

  // Replace $name and $name. with macro arguments and variable values.
  std::string substitute(StringRef S) {
    if (S.find('$') == StringRef::npos)
      return S.str();
    std::string R;
    for (size_t I = 0; I < S.size(); ++I) {
      if (S[I] != '$') {
        R += S[I];
        continue;
      }
      if (I + 1 < S.size() && S[I + 1] == '$') {
        R += '$';
        ++I;
        continue;
      }
      size_t J = I + 1;
      while (J < S.size() && isIdentChar(S[J]))
        ++J;
      StringRef Name = S.substr(I + 1, J - I - 1);
      std::optional<std::string> Rep;
      if (!Name.empty()) {
        if (!MacroStack.empty()) {
          auto It = MacroStack.back()->Args.find(Name);
          if (It != MacroStack.back()->Args.end())
            Rep = It->second;
        }
        if (!Rep)
          if (Value *V = findVar(Name))
            Rep = V->Kind == Value::Int ? substText(V->I) : valueText(*V);
      }
      if (!Rep) {
        R += '$';
        continue;
      }
      R += *Rep;
      if (J < S.size() && S[J] == '.')
        ++J;
      I = J - 1;
    }
    return R;
  }

  // ---- lexical helpers ---------------------------------------------------

  static StringRef stripComment(StringRef S) {
    for (size_t I = 0; I < S.size(); ++I) {
      char C = S[I];
      if (C == '"') {
        for (++I; I < S.size(); ++I)
          if (S[I] == '"') {
            if (I + 1 < S.size() && S[I + 1] == '"') {
              ++I;
              continue;
            }
            break;
          }
      } else if (C == '\'' && I + 2 < S.size() && S[I + 2] == '\'') {
        I += 2;
      } else if (C == ';') {
        return S.substr(0, I);
      }
    }
    return S;
  }

  struct Stmt {
    std::string Label, Op, Rest;
  };

  static Stmt split(StringRef S) {
    Stmt R;
    S = S.rtrim();
    size_t I = 0;
    auto readField = [&]() {
      size_t B = I;
      if (I < S.size() && S[I] == '|') {
        size_t E = S.find('|', I + 1);
        I = E == StringRef::npos ? S.size() : E + 1;
      }
      while (I < S.size() && !isSpace(S[I]))
        ++I;
      return S.substr(B, I - B);
    };
    if (!S.empty() && !isSpace(S[0])) {
      StringRef L = readField();
      if (L.size() >= 2 && L.front() == '|' && L.back() == '|')
        L = L.drop_front().drop_back();
      R.Label = L.str();
    }
    while (I < S.size() && isSpace(S[I]))
      ++I;
    R.Op = readField().str();
    R.Rest = S.substr(I).trim().str();
    // A directive may be written right against its operands, as in
    // "ASSERT(x)".
    if (size_t P = R.Op.find('(');
        P != std::string::npos && P > 0 && R.Op[0] != '|') {
      R.Rest = R.Op.substr(P) + (R.Rest.empty() ? "" : " " + R.Rest);
      R.Op.resize(P);
    }
    return R;
  }

  static int64_t parseNumber(StringRef T, bool &Ok) {
    Ok = true;
    uint64_t V = 0;
    if (T.starts_with_insensitive("0x")) {
      Ok = !T.drop_front(2).getAsInteger(16, V);
    } else if (T.starts_with_insensitive("0b")) {
      Ok = !T.drop_front(2).getAsInteger(2, V);
    } else if (size_t U = T.find('_'); U != StringRef::npos) {
      unsigned Base = 0;
      Ok = !T.substr(0, U).getAsInteger(10, Base) && Base >= 2 && Base <= 9 &&
           !T.substr(U + 1).getAsInteger(Base, V);
    } else {
      Ok = !T.getAsInteger(10, V);
    }
    return static_cast<int64_t>(V);
  }

  // ---- expressions -------------------------------------------------------

  struct ExprParser {
    Impl &T;
    StringRef S;
    size_t I = 0;
    std::string Err;

    ExprParser(Impl &T, StringRef S) : T(T), S(S) {}

    void skip() {
      while (I < S.size() && isSpace(S[I]))
        ++I;
    }
    bool fail(const Twine &M) {
      if (Err.empty())
        Err = M.str();
      return false;
    }

    std::unique_ptr<Expr> parse() {
      auto E = parseBin(0);
      skip();
      if (E && I != S.size()) {
        fail("unexpected '" + S.substr(I).str() + "' in expression");
        return nullptr;
      }
      return E;
    }

    // Returns the operator text and precedence of a binary operator at I.
    bool peekBinary(std::string &Op, int &Prec, size_t &Len) {
      skip();
      if (I >= S.size())
        return false;
      const NamedOp *N = nullptr;
      if (size_t L = matchNamedOp(S, I, N)) {
        if (N->Unary)
          return false;
        Op = upper(N->Name);
        Prec = N->Prec;
        Len = L;
        return true;
      }
      static const struct {
        const char *T;
        int P;
      } Ops[] = {{"<<", 5}, {">>", 5}, {"<=", 3}, {">=", 3}, {"<>", 3},
                 {"/=", 3}, {"!=", 3}, {"==", 3}, {"&&", 2}, {"||", 2},
                 {"*", 7},  {"/", 7},  {"%", 7},  {"+", 4},  {"-", 4},
                 {"&", 4},  {"|", 4},  {"^", 4},  {"=", 3},  {"<", 3},
                 {">", 3}};
      for (auto &O : Ops) {
        if (S.substr(I).starts_with(O.T)) {
          Op = O.T;
          Prec = O.P;
          Len = strlen(O.T);
          return true;
        }
      }
      return false;
    }

    std::unique_ptr<Expr> parseBin(int MinPrec) {
      auto L = parseUnary();
      if (!L)
        return nullptr;
      while (true) {
        std::string Op;
        int Prec;
        size_t Len;
        if (!peekBinary(Op, Prec, Len) || Prec < MinPrec)
          break;
        I += Len;
        auto R = parseBin(Prec + 1);
        if (!R)
          return nullptr;
        auto N = std::make_unique<Expr>();
        N->Kind = Expr::Bin;
        N->S = Op;
        N->A = std::move(L);
        N->B = std::move(R);
        L = std::move(N);
      }
      return L;
    }

    std::unique_ptr<Expr> mkUn(StringRef Op, std::unique_ptr<Expr> A) {
      auto N = std::make_unique<Expr>();
      N->Kind = Expr::Un;
      N->S = Op.str();
      N->A = std::move(A);
      return N;
    }

    std::unique_ptr<Expr> parseUnary() {
      skip();
      if (I >= S.size()) {
        fail("expression expected");
        return nullptr;
      }
      char C = S[I];
      const NamedOp *N = nullptr;
      if (size_t L = matchNamedOp(S, I, N)) {
        if (!N->Unary) {
          fail("unexpected operator");
          return nullptr;
        }
        I += L;
        std::string Name = upper(N->Name);
        if (Name == "DEF") {
          skip();
          std::string Sym = readSymbolName();
          if (Sym.empty()) {
            fail(":DEF: needs a symbol name");
            return nullptr;
          }
          auto E = std::make_unique<Expr>();
          E->Kind = Expr::Num;
          E->N = T.isDefined(Sym);
          E->S = "BOOL";
          return E;
        }
        if (Name == "RCONST") {
          skip();
          std::string Reg = readSymbolName();
          int N = registerNumber(Reg);
          if (N < 0) {
            fail(":RCONST: needs a register name");
            return nullptr;
          }
          auto E = std::make_unique<Expr>();
          E->Kind = Expr::Num;
          E->N = N;
          return E;
        }
        auto A = parseUnary();
        return A ? mkUn(Name, std::move(A)) : nullptr;
      }
      if (C == '+' || C == '-' || C == '~' || C == '!') {
        ++I;
        auto A = parseUnary();
        return A ? mkUn(std::string(1, C), std::move(A)) : nullptr;
      }
      return parsePrimary();
    }

    std::string readSymbolName() {
      if (I < S.size() && S[I] == '|') {
        size_t E = S.find('|', I + 1);
        if (E == StringRef::npos)
          return "";
        std::string R = S.substr(I + 1, E - I - 1).str();
        I = E + 1;
        return R;
      }
      size_t B = I;
      if (I < S.size() && isIdentStart(S[I]))
        while (I < S.size() && isIdentChar(S[I]))
          ++I;
      return S.substr(B, I - B).str();
    }

    std::unique_ptr<Expr> parsePrimary() {
      auto E = std::make_unique<Expr>();
      char C = S[I];
      if (C == '(') {
        ++I;
        auto In = parseBin(0);
        skip();
        if (!In)
          return nullptr;
        if (I >= S.size() || S[I] != ')') {
          fail("missing ')'");
          return nullptr;
        }
        ++I;
        return In;
      }
      if (C == '"') {
        std::string V;
        for (++I; I < S.size(); ++I) {
          if (S[I] == '"') {
            if (I + 1 < S.size() && S[I + 1] == '"') {
              V += '"';
              ++I;
              continue;
            }
            break;
          }
          V += S[I];
        }
        if (I >= S.size()) {
          fail("unterminated string");
          return nullptr;
        }
        ++I;
        E->Kind = Expr::Str;
        E->S = V;
        return E;
      }
      if (C == '\'' && I + 2 < S.size() && S[I + 2] == '\'') {
        E->N = (unsigned char)S[I + 1];
        I += 3;
        return E;
      }
      if (C == '&' && I + 1 < S.size() && isHexDigit(S[I + 1])) {
        size_t B = ++I;
        while (I < S.size() && isHexDigit(S[I]))
          ++I;
        uint64_t V = 0;
        S.substr(B, I - B).getAsInteger(16, V);
        E->N = static_cast<int64_t>(V);
        return E;
      }
      if (isDigit(C)) {
        size_t B = I;
        while (I < S.size() && (isAlnum(S[I]) || S[I] == '_'))
          ++I;
        bool Ok;
        E->N = parseNumber(S.substr(B, I - B), Ok);
        if (!Ok) {
          fail("invalid number '" + S.substr(B, I - B).str() + "'");
          return nullptr;
        }
        return E;
      }
      if (C == '{') {
        size_t End = S.find('}', I);
        if (End == StringRef::npos) {
          fail("missing '}'");
          return nullptr;
        }
        std::string Name = upper(S.substr(I + 1, End - I - 1));
        I = End + 1;
        if (Name == "PC") {
          E->Kind = Expr::Here;
          return E;
        }
        if (Name == "TRUE" || Name == "FALSE") {
          E->N = Name == "TRUE";
          E->S = "BOOL";
          return E;
        }
        if (Name == "CONFIG") {
          E->N = 64;
          return E;
        }
        if (Name == "ENDIAN") {
          E->Kind = Expr::Str;
          E->S = "little";
          return E;
        }
        fail("unsupported built-in variable {" + Name + "}");
        return nullptr;
      }
      if (C == '.' && (I + 1 >= S.size() || !isIdentChar(S[I + 1]))) {
        ++I;
        E->Kind = Expr::Here;
        return E;
      }
      if (C == '@') {
        ++I;
        E->N = T.MapCounter;
        return E;
      }
      if (C == '%') {
        size_t B = ++I;
        while (I < S.size() && isAlnum(S[I]))
          ++I;
        std::string Ref;
        if (!T.localRef(S.substr(B, I - B), Ref)) {
          fail("invalid local label reference");
          return nullptr;
        }
        E->Kind = Expr::LocalRef;
        E->S = Ref;
        return E;
      }
      if (C == '|' || isIdentStart(C)) {
        std::string Name = readSymbolName();
        if (Name.empty()) {
          fail("invalid symbol");
          return nullptr;
        }
        E->Kind = Expr::Sym;
        E->S = Name;
        return E;
      }
      fail(std::string("unexpected '") + C + "' in expression");
      return nullptr;
    }
  };

  bool isDefined(StringRef Name) {
    return findVar(Name) || KnownSyms.count(Name) || Consts.count(Name) ||
           Macros.count(Name);
  }

  // "%F1", "%BA2", "%3" -> "1f" / "2b" / "3b" or "3f".
  bool localRef(StringRef R, std::string &Out) {
    char Dir = 0;
    if (!R.empty() && (toUpper(R[0]) == 'F' || toUpper(R[0]) == 'B')) {
      Dir = toUpper(R[0]);
      R = R.drop_front();
    }
    if (!R.empty() && (toUpper(R[0]) == 'A' || toUpper(R[0]) == 'T'))
      R = R.drop_front();
    size_t E = 0;
    while (E < R.size() && isDigit(R[E]))
      ++E;
    if (E == 0)
      return false;
    unsigned N = 0;
    R.substr(0, E).getAsInteger(10, N);
    if (!Dir)
      Dir = LocalLabels.count(N) ? 'B' : 'F';
    Out = std::to_string(N) + (Dir == 'B' ? "b" : "f");
    return true;
  }

  // Evaluate at translation time. Returns nullopt for relocatable values.
  std::optional<Value> eval(const Expr &E, std::string &Err) {
    switch (E.Kind) {
    case Expr::Num:
      return E.S == "BOOL" ? Value::mkBool(E.N) : Value::mkInt(E.N);
    case Expr::Str:
      return Value::mkStr(E.S);
    case Expr::Sym: {
      if (Value *V = findVar(E.S))
        return *V;
      auto It = Consts.find(E.S);
      if (It != Consts.end())
        return Value::mkInt(It->second);
      return std::nullopt;
    }
    case Expr::LocalRef:
    case Expr::Here:
      return std::nullopt;
    case Expr::Un: {
      auto A = eval(*E.A, Err);
      if (!A)
        return std::nullopt;
      const std::string &Op = E.S;
      if (Op == "LEN" || Op == "UPPERCASE" || Op == "LOWERCASE") {
        if (A->Kind != Value::Str) {
          Err = ":" + Op + ": needs a string";
          return std::nullopt;
        }
        if (Op == "LEN")
          return Value::mkInt(A->S.size());
        return Value::mkStr(Op == "UPPERCASE" ? StringRef(A->S).upper()
                                              : StringRef(A->S).lower());
      }
      if (Op == "CHR") {
        if (A->Kind != Value::Int) {
          Err = ":CHR: needs a number";
          return std::nullopt;
        }
        return Value::mkStr(std::string(1, char(A->I)));
      }
      if (Op == "STR") {
        if (A->Kind == Value::Bool)
          return Value::mkStr(A->B ? "T" : "F");
        if (A->Kind != Value::Int) {
          Err = ":STR: needs a number";
          return std::nullopt;
        }
        return Value::mkStr(utohexstr(uint32_t(A->I), false, 8));
      }
      if (Op == "!" || Op == "LNOT") {
        return Value::mkBool(!truth(*A));
      }
      if (A->Kind == Value::Str && A->S.size() == 1)
        A = Value::mkInt((unsigned char)A->S[0]);
      if (A->Kind != Value::Int) {
        Err = "operator '" + Op + "' needs a number";
        return std::nullopt;
      }
      if (Op == "-")
        return Value::mkInt(int64_t(0 - uint64_t(A->I)));
      if (Op == "+")
        return A;
      return Value::mkInt(~A->I); // "~" and NOT
    }
    case Expr::Bin: {
      auto A = eval(*E.A, Err);
      auto B = eval(*E.B, Err);
      if (!A || !B)
        return std::nullopt;
      return binop(E.S, *A, *B, Err);
    }
    }
    return std::nullopt;
  }

  static bool truth(const Value &V) {
    if (V.Kind == Value::Bool)
      return V.B;
    if (V.Kind == Value::Int)
      return V.I != 0;
    return !V.S.empty();
  }

  std::optional<Value> binop(StringRef Op, Value A, Value B, std::string &Err) {
    if (Op == "LAND" || Op == "&&")
      return Value::mkBool(truth(A) && truth(B));
    if (Op == "LOR" || Op == "||")
      return Value::mkBool(truth(A) || truth(B));
    if (Op == "LEOR")
      return Value::mkBool(truth(A) != truth(B));
    bool Rel = Op == "=" || Op == "==" || Op == "<>" || Op == "/=" ||
               Op == "!=" || Op == "<" || Op == ">" || Op == "<=" || Op == ">=";
    if (Op == "CC") {
      if (A.Kind != Value::Str || B.Kind != Value::Str) {
        Err = ":CC: needs strings";
        return std::nullopt;
      }
      return Value::mkStr(A.S + B.S);
    }
    if (Op == "LEFT" || Op == "RIGHT") {
      if (A.Kind != Value::Str || B.Kind != Value::Int) {
        Err = ":" + Op.str() + ": needs a string and a number";
        return std::nullopt;
      }
      size_t N = std::min<size_t>(std::max<int64_t>(B.I, 0), A.S.size());
      return Value::mkStr(Op == "LEFT" ? A.S.substr(0, N)
                                       : A.S.substr(A.S.size() - N));
    }
    if (Rel && A.Kind == Value::Str && B.Kind == Value::Str) {
      int C = StringRef(A.S).compare(B.S);
      return Value::mkBool(relation(Op, C));
    }
    if (Rel && A.Kind == Value::Bool && B.Kind == Value::Bool &&
        (Op == "=" || Op == "==" || Op == "<>" || Op == "/=" || Op == "!="))
      return Value::mkBool((A.B == B.B) == (Op == "=" || Op == "=="));
    for (Value *V : {&A, &B})
      if (V->Kind == Value::Str && V->S.size() == 1)
        *V = Value::mkInt((unsigned char)V->S[0]);
    if (A.Kind != Value::Int || B.Kind != Value::Int) {
      Err = "operator '" + Op.str() + "' needs numbers";
      return std::nullopt;
    }
    int64_t X = A.I, Y = B.I;
    uint64_t UX = X;
    if (Rel)
      return Value::mkBool(relation(Op, X < Y ? -1 : X > Y ? 1 : 0));
    // 64-bit arithmetic wraps around, as in armasm64.
    uint64_t UY = Y;
    if (Op == "+")
      return Value::mkInt(int64_t(UX + UY));
    if (Op == "-")
      return Value::mkInt(int64_t(UX - UY));
    if (Op == "*")
      return Value::mkInt(int64_t(UX * UY));
    if (Op == "/" || Op == "%" || Op == "MOD") {
      if (Y == 0) {
        Err = "division by zero";
        return std::nullopt;
      }
      if (Y == -1) // INT64_MIN / -1 overflows
        return Value::mkInt(Op == "/" ? int64_t(0 - UX) : 0);
      return Value::mkInt(Op == "/" ? X / Y : X % Y);
    }
    if (Op == "&" || Op == "AND")
      return Value::mkInt(X & Y);
    if (Op == "|" || Op == "OR")
      return Value::mkInt(X | Y);
    if (Op == "^" || Op == "EOR")
      return Value::mkInt(X ^ Y);
    unsigned Sh = Y & 63;
    if (Op == "<<" || Op == "SHL")
      return Value::mkInt(Y >= 64 ? 0 : int64_t(UX << Sh));
    if (Op == ">>" || Op == "SHR")
      return Value::mkInt(Y >= 64 ? 0 : int64_t(UX >> Sh));
    if (Op == "ROL")
      return Value::mkInt(int64_t((UX << Sh) | (Sh ? UX >> (64 - Sh) : 0)));
    if (Op == "ROR")
      return Value::mkInt(int64_t((UX >> Sh) | (Sh ? UX << (64 - Sh) : 0)));
    Err = "unknown operator '" + Op.str() + "'";
    return std::nullopt;
  }

  static bool relation(StringRef Op, int C) {
    if (Op == "=" || Op == "==")
      return C == 0;
    if (Op == "<>" || Op == "/=" || Op == "!=")
      return C != 0;
    if (Op == "<")
      return C < 0;
    if (Op == ">")
      return C > 0;
    if (Op == "<=")
      return C <= 0;
    return C >= 0;
  }

  // Print an expression for the MC parser, folding what is constant.
  std::optional<std::string> print(const Expr &E, std::string &Err) {
    std::string EvalErr;
    if (auto V = eval(E, EvalErr)) {
      if (V->Kind == Value::Int)
        return std::to_string(V->I);
      if (V->Kind == Value::Bool)
        return std::string(V->B ? "1" : "0");
      if (V->S.size() == 1)
        return std::to_string((unsigned char)V->S[0]);
      Err = "string used where a number is expected";
      return std::nullopt;
    }
    if (!EvalErr.empty()) {
      Err = EvalErr;
      return std::nullopt;
    }
    switch (E.Kind) {
    case Expr::Sym:
      noteUse(E.S);
      if (DiffDepth)
        return diffSymbol(E.S);
      return quoteSym(E.S);
    case Expr::LocalRef:
      return E.S;
    case Expr::Here:
      return std::string(".");
    case Expr::Un: {
      auto A = print(*E.A, Err);
      if (!A)
        return std::nullopt;
      std::string Op = E.S == "NOT" ? "~" : E.S == "LNOT" ? "!" : E.S;
      if (Op != "-" && Op != "+" && Op != "~" && Op != "!") {
        Err = ":" + E.S + ": needs a constant operand";
        return std::nullopt;
      }
      return "(" + Op + *A + ")";
    }
    case Expr::Bin: {
      bool Diff = E.S == "-";
      DiffDepth += Diff;
      auto A = print(*E.A, Err);
      auto B = print(*E.B, Err);
      DiffDepth -= Diff;
      if (!A || !B)
        return std::nullopt;
      std::string Op = E.S;
      if (const NamedOp *N = findNamedOp(Op)) {
        if (!N->Gas) {
          Err = ":" + Op + ": needs constant operands";
          return std::nullopt;
        }
        Op = N->Gas;
      } else if (Op == "=") {
        Op = "==";
      } else if (Op == "<>" || Op == "/=") {
        Op = "!=";
      }
      return "(" + *A + " " + Op + " " + *B + ")";
    }
    default:
      Err = "invalid expression";
      return std::nullopt;
    }
  }

  std::unique_ptr<Expr> parseExpr(StringRef S, std::string &Err) {
    ExprParser P(*this, S);
    auto E = P.parse();
    if (!E)
      Err = P.Err.empty() ? "invalid expression" : P.Err;
    return E;
  }

  // Evaluate an expression that must be known now.
  std::optional<Value> evalNow(StringRef S) {
    std::string Err;
    auto E = parseExpr(S, Err);
    if (!E) {
      error(Err);
      return std::nullopt;
    }
    auto V = eval(*E, Err);
    if (!V) {
      error(Err.empty() ? "expression '" + S.str() + "' is not a constant"
                        : Err);
      return std::nullopt;
    }
    return V;
  }

  std::optional<int64_t> evalInt(StringRef S) {
    auto V = evalNow(S);
    if (!V)
      return std::nullopt;
    if (V->Kind == Value::Str && V->S.size() == 1)
      return (unsigned char)V->S[0];
    if (V->Kind == Value::Bool)
      return V->B;
    if (V->Kind != Value::Int) {
      error("expression '" + S.str() + "' is not a number");
      return std::nullopt;
    }
    return V->I;
  }

  // Expression for the MC parser; falls back to operand rewriting.
  std::string exprText(StringRef S) {
    std::string Err;
    auto E = parseExpr(S, Err);
    if (!E)
      return rewriteOperands(S);
    Err.clear();
    if (auto R = print(*E, Err))
      return *R;
    error(Err.empty() ? "invalid expression '" + S.str() + "'" : Err);
    return "0";
  }

  // ---- instruction operands ----------------------------------------------

  // Rewrite armasm-only tokens inside instruction operands.
  std::string rewriteOperands(StringRef S) {
    std::string R;
    bool Operand = true; // an operand may start here
    for (size_t I = 0; I < S.size();) {
      char C = S[I];
      if (C == '"') {
        size_t B = I;
        for (++I; I < S.size(); ++I)
          if (S[I] == '"')
            break;
        R += S.substr(B, I + 1 - B);
        ++I;
        Operand = false;
        continue;
      }
      if (C == '\'' && I + 2 < S.size() && S[I + 2] == '\'') {
        R += std::to_string((unsigned char)S[I + 1]);
        I += 3;
        Operand = false;
        continue;
      }
      if (C == '|' && Operand) {
        size_t E = S.find('|', I + 1);
        if (E != StringRef::npos) {
          R += quoteSym(S.substr(I + 1, E - I - 1));
          I = E + 1;
          Operand = false;
          continue;
        }
      }
      if (C == '{') {
        size_t E = S.find('}', I);
        if (E != StringRef::npos) {
          std::string Name = upper(S.substr(I + 1, E - I - 1));
          const char *Rep = StringSwitch<const char *>(Name)
                                .Case("PC", ".")
                                .Case("TRUE", "1")
                                .Case("FALSE", "0")
                                .Case("CONFIG", "64")
                                .Default(nullptr);
          if (Rep) {
            R += Rep;
            I = E + 1;
            Operand = false;
            continue;
          }
        }
      }
      if (C == ':') {
        const NamedOp *N = nullptr;
        if (size_t L = matchNamedOp(S, I, N)) {
          std::string Name = upper(N->Name);
          I += L;
          if (Name == "DEF") {
            while (I < S.size() && isSpace(S[I]))
              ++I;
            ExprParser P(*this, S);
            P.I = I;
            std::string Sym = P.readSymbolName();
            I = P.I;
            R += isDefined(Sym) ? "1" : "0";
            Operand = false;
          } else if (Name == "RCONST") {
            while (I < S.size() && isSpace(S[I]))
              ++I;
            ExprParser P(*this, S);
            P.I = I;
            std::string Reg = P.readSymbolName();
            I = P.I;
            int N = registerNumber(Reg);
            if (N < 0)
              error(":RCONST: needs a register name");
            R += std::to_string(N < 0 ? 0 : N);
            Operand = false;
          } else if (N->Gas) {
            R += std::string(" ") + N->Gas + " ";
            Operand = true;
          } else {
            error(":" + Name + ": is not supported in instruction operands");
          }
          continue;
        }
      }
      if (C == '&' && Operand && I + 1 < S.size() && isHexDigit(S[I + 1])) {
        size_t B = ++I;
        while (I < S.size() && isHexDigit(S[I]))
          ++I;
        R += "0x" + S.substr(B, I - B).str();
        Operand = false;
        continue;
      }
      if (C == '%' && Operand) {
        size_t B = I + 1, E = B;
        while (E < S.size() && isAlnum(S[E]))
          ++E;
        std::string Ref;
        if (localRef(S.substr(B, E - B), Ref)) {
          R += Ref;
          I = E;
          Operand = false;
          continue;
        }
      }
      if (isDigit(C) && Operand) {
        size_t B = I;
        while (I < S.size() && (isAlnum(S[I]) || S[I] == '_'))
          ++I;
        StringRef Tok = S.substr(B, I - B);
        bool Ok;
        if (Tok.contains('_') && !Tok.starts_with_insensitive("0x")) {
          int64_t V = parseNumber(Tok, Ok);
          R += Ok ? std::to_string(V) : Tok.str();
        } else {
          R += Tok;
        }
        Operand = false;
        continue;
      }
      if (isIdentStart(C)) {
        size_t B = I;
        while (I < S.size() && isIdentChar(S[I]))
          ++I;
        StringRef Tok = S.substr(B, I - B);
        bool AfterColon = B > 0 && S[B - 1] == ':';
        bool AfterDot = B > 0 && S[B - 1] == '.';
        Value *V = AfterColon || AfterDot ? nullptr : findVar(Tok);
        auto C = AfterColon || AfterDot ? Consts.end() : Consts.find(Tok);
        auto FC = AfterColon || AfterDot || C != Consts.end()
                      ? ForwardConsts.end()
                      : ForwardConsts.find(Tok);
        if (V && V->Kind != Value::Str) {
          R += V->Kind == Value::Int ? std::to_string(V->I)
                                     : std::string(V->B ? "1" : "0");
        } else if (C != Consts.end()) {
          R += std::to_string(C->second);
        } else if (FC != ForwardConsts.end()) {
          // armasm64 rejects a constant that is used before its EQU (A2061,
          // A2248), so report it. The value is still used, so no reference
          // to an undefined symbol follows from it.
          error("'" + Tok + "' is used before its EQU definition");
          R += std::to_string(FC->second);
        } else {
          noteUse(Tok);
          R += Tok;
        }
        Operand = false;
        continue;
      }
      R += C;
      ++I;
      if (StringRef(",#([{+-*/<>=!&|^~").contains(C))
        Operand = true;
      else if (!isSpace(C))
        Operand = false;
    }
    return R;
  }

  // ---- directives --------------------------------------------------------

  std::string stringLiteral(StringRef Body) {
    std::string R = "\"";
    for (char C : Body) {
      if (C == '"' || (C == '\\' && Opts.NoEscapes))
        R += '\\';
      R += C;
    }
    return R + "\"";
  }

  // Data definition with an implicit alignment (0 for none).
  void doData(const Stmt &St, StringRef Dir, unsigned Align, bool Bytes) {
    cvLoc();
    if (Align > 1)
      emit("\t.balign\t" + Twine(Align));
    emitLabel(St.Label);
    listMark();
    std::vector<std::string> Items = splitCommas(St.Rest);
    if (Items.empty())
      warning("no data values");
    std::string Pending;
    auto flush = [&]() {
      if (!Pending.empty()) {
        emit("\t" + Dir + "\t" + Pending);
        LastDataEnd = Out.size();
        LastDataTrailerEnd = std::string::npos;
        LastDataStart = Out.rfind('\n', Out.size() - 2) + 1;
        LastDataDir = Dir.str();
      }
      Pending.clear();
    };
    for (const std::string &It : Items) {
      StringRef Item = It;
      if (Bytes && Item.size() >= 2 && Item.front() == '"' &&
          Item.back() == '"') {
        flush();
        std::string Body;
        for (size_t I = 1; I + 1 < Item.size(); ++I) {
          Body += Item[I];
          if (Item[I] == '"' && Item[I + 1] == '"')
            ++I;
        }
        emit("\t.ascii\t" + stringLiteral(Body));
        continue;
      }
      if (Bytes) {
        // An expression with a string value, such as :CC: or :LEFT:.
        std::string Err;
        if (auto E = parseExpr(Item, Err)) {
          if (auto V = eval(*E, Err);
              V && V->Kind == Value::Str && V->S.size() != 1) {
            flush();
            emit("\t.ascii\t" + stringLiteral(V->S));
            continue;
          }
        }
      }
      if (!Pending.empty())
        Pending += ", ";
      Pending += exprText(Item);
    }
    flush();
  }

  // True if the text is a register: a general, FP or SIMD register, an SVE
  // vector or predicate register, with or without an arrangement suffix such
  // as .4s, or a name given to a register by RN, DN, QN or SN.
  bool isRegisterName(StringRef T) const {
    StringRef Base = T.split('.').first;
    if (registerNumber(Base) >= 0 || RegAliases.contains(Base.lower()))
      return true;
    std::string L = Base.lower();
    StringRef R = L;
    if (R.size() > 1 && StringRef("bhsdqvzp").contains(R[0])) {
      unsigned N;
      if (!R.drop_front().getAsInteger(10, N) && N < (R[0] == 'p' ? 16 : 32))
        return true;
    }
    return false;
  }

  // True if the operand text names a symbol rather than a register or a
  // number.
  bool isSymbolOperand(StringRef T) const {
    T = T.trim();
    if (T.empty())
      return false;
    if (T.front() == '"')
      return true;
    if (!isIdentStart(T.front()))
      return false;
    for (char C : T)
      if (!isIdentChar(C) && C != '.' && C != '$')
        return false;
    return !isRegisterName(T);
  }

  // armasm64 takes a bare symbol as the low 12 bits of its address in the
  // offset of a load or store and in the immediate of an ADD, the halves of
  // an ADRP pair. GNU syntax spells that :lo12:.
  std::string addPageOffsets(StringRef Op, const std::string &Ops) const {
    std::string L = StringRef(Op).lower();
    StringRef M = L;
    if (M == "add" || M == "adds") {
      std::vector<std::string> A = splitCommas(Ops);
      if (A.size() == 3 && isSymbolOperand(A[2]))
        return A[0] + ", " + A[1] + ", #:lo12:" + StringRef(A[2]).trim().str();
      return Ops;
    }
    if (!(M.starts_with("ld") || M.starts_with("st") || M == "prfm"))
      return Ops;
    size_t B = Ops.find('[');
    size_t E = Ops.find(']', B);
    if (B == std::string::npos || E == std::string::npos)
      return Ops;
    StringRef Inside = StringRef(Ops).slice(B + 1, E);
    size_t C = Inside.find(',');
    if (C == StringRef::npos || !isSymbolOperand(Inside.substr(C + 1)))
      return Ops;
    return Ops.substr(0, B + 1 + C + 1) +
           " :lo12:" + Inside.substr(C + 1).trim().str() + Ops.substr(E);
  }

  // RELOC n: change the relocation of the value that the data directive just
  // before it wrote.
  void doReloc(const Stmt &St) {
    std::vector<std::string> Parts = splitCommas(St.Rest);
    if (Parts.empty() || Parts[0].empty()) {
      error("RELOC needs a relocation type");
      return;
    }
    if (Parts.size() > 1) {
      error("RELOC with a symbol is not supported");
      return;
    }
    std::string Err;
    std::optional<Value> V;
    if (auto E = parseExpr(Parts[0], Err))
      V = eval(*E, Err);
    if (!V || V->Kind != Value::Int) {
      error("RELOC type must be a constant" + (Err.empty() ? "" : ": " + Err));
      return;
    }
    // The listing may have closed the data line with a label; keep it after
    // the rewritten lines.
    std::string Trailer;
    if (LastDataEnd != Out.size()) {
      if (LastDataEnd == std::string::npos ||
          LastDataTrailerEnd != Out.size()) {
        error("RELOC must follow a DCD, DCDU, DCW or DCWU directive");
        return;
      }
      Trailer = Out.substr(LastDataEnd);
    }
    // IMAGE_REL_ARM64_* types that a data directive can carry.
    const char *NewDir = nullptr;
    bool Word = LastDataDir == ".word", Half = LastDataDir == ".hword";
    switch (V->I) {
    case 1: // ADDR32
      if (Word)
        return;
      break;
    case 2: // ADDR32NB
      if (Word)
        NewDir = ".rva";
      break;
    case 8: // SECREL
      if (Word)
        NewDir = ".secrel32";
      break;
    case 0xD: // SECTION
      if (Half)
        NewDir = ".secidx";
      break;
    case 0xE: // ADDR64
      if (LastDataDir == ".xword")
        return;
      break;
    }
    if (!NewDir) {
      error("RELOC " + Twine(V->I) + " is not supported after " +
            (Word                      ? "DCD"
             : Half                    ? "DCW"
             : LastDataDir == ".xword" ? "DCQ"
                                       : "DCB"));
      return;
    }
    // Split the last value off the line and give it the new directive.
    std::string Line =
        Out.substr(LastDataStart, LastDataEnd - LastDataStart - 1);
    size_t Tab = Line.find('\t', 1);
    StringRef Values = StringRef(Line).substr(Tab + 1);
    std::string Tail;
    // Values are joined with ", "; one of them may itself contain ", " only
    // inside parentheses, so find the last top-level separator.
    int Depth = 0;
    size_t Comma = StringRef::npos;
    for (size_t I = 0; I < Values.size(); ++I) {
      if (Values[I] == '(')
        ++Depth;
      else if (Values[I] == ')')
        --Depth;
      else if (Depth == 0 && Values[I] == ',' && I + 1 < Values.size() &&
               Values[I + 1] == ' ')
        Comma = I;
    }
    Out.resize(LastDataStart);
    if (Comma != StringRef::npos) {
      Out += "\t" + LastDataDir + "\t" + Values.substr(0, Comma).str() + "\n";
      Tail = Values.substr(Comma + 2).str();
    } else {
      Tail = Values.str();
    }
    Out += std::string("\t") + NewDir + "\t" + Tail + "\n";
    Out += Trailer;
    // The line count changed, so the next line needs a new marker.
    OutNext = 0;
    LastDataEnd = std::string::npos;
    LastDataTrailerEnd = std::string::npos;
  }

  // Split an AREA name such as |.text|{|Func|} into the section name and
  // the COMDAT key symbol.
  bool parseAreaName(StringRef In, std::string &Name, std::string &Key) {
    In = In.trim();
    StringRef Rest;
    if (In.starts_with("|")) {
      size_t E = In.find('|', 1);
      if (E == StringRef::npos)
        return false;
      Name = In.slice(1, E).str();
      Rest = In.substr(E + 1).trim();
    } else {
      size_t B = In.find('{');
      Name = In.substr(0, B).trim().str();
      Rest = B == StringRef::npos ? StringRef() : In.substr(B);
    }
    Key.clear();
    if (Rest.empty())
      return !Name.empty();
    if (!Rest.starts_with("{") || !Rest.ends_with("}"))
      return false;
    StringRef K = Rest.drop_front().drop_back().trim();
    if (K.size() >= 2 && K.front() == '|' && K.back() == '|')
      K = K.drop_front().drop_back();
    Key = K.str();
    return !Name.empty() && !Key.empty();
  }

  void doArea(const Stmt &St) {
    std::vector<std::string> Parts = splitCommas(St.Rest);
    if (Parts.empty() || Parts[0].empty()) {
      error("AREA needs a name");
      return;
    }
    std::string Name, Key, Assoc;
    if (!parseAreaName(Parts[0], Name, Key)) {
      error("invalid AREA name '" + Parts[0] + "'");
      return;
    }
    std::string Id = Name + "{" + Key + "}";
    emitLabel(St.Label);
    // An area opened before keeps its attributes when it is named again
    // without any.
    auto Prev = OpenedAreas.find(Id);
    if (Parts.size() == 1 && Prev != OpenedAreas.end()) {
      emit("\t.section\t" + Prev->second);
      CurAreaStart = AreaStarts[Id];
      CurArea = Id;
      CurCode = CodeAreas.contains(Id);
      CurData = DataAreas.contains(Id);
      LocalLabels.clear();
      return;
    }
    bool Code = false, Data = false, RO = false, RW = false, NoInit = false;
    std::optional<int64_t> Align;
    for (size_t I = 1; I < Parts.size(); ++I) {
      StringRef A = StringRef(Parts[I]).trim();
      std::string U = upper(A);
      if (U == "CODE")
        Code = true;
      else if (U == "DATA")
        Data = true;
      else if (U == "READONLY")
        RO = true;
      else if (U == "READWRITE")
        RW = true;
      else if (U == "NOINIT")
        NoInit = true;
      else if (U == "CODEALIGN")
        ; // MC pads code sections with NOPs already.
      else if (StringRef(U).starts_with("ALIGN")) {
        size_t Eq = A.find('=');
        if (Eq == StringRef::npos) {
          error("ALIGN attribute needs '=value'");
          continue;
        }
        Align = evalInt(A.substr(Eq + 1).trim());
        // COFF sections align to at most 8192 bytes.
        if (Align && (*Align < 0 || *Align > 13)) {
          error("AREA ALIGN must be between 0 and 13");
          Align.reset();
        }
      } else if (StringRef(U).starts_with("ASSOC")) {
        size_t Eq = A.find('=');
        std::string AName, AKey;
        if (Eq == StringRef::npos ||
            !parseAreaName(A.substr(Eq + 1), AName, AKey) || AKey.empty())
          error("ASSOC attribute needs '=area{symbol}'");
        else
          Assoc = AKey;
      } else if (U == "THUMB" || U == "ARM") {
        error("AREA attribute " + U + " is not supported by armasm64");
      } else {
        warning("AREA attribute '" + A + "' is ignored");
      }
    }
    if (Code && Data)
      error("AREA cannot be both CODE and DATA");
    if (!Assoc.empty() && Key.empty())
      error("ASSOC needs an area name with a COMDAT symbol");
    std::string Flags;
    if (Code)
      Flags = RW ? "xrw" : "xr";
    else if (NoInit)
      Flags = "bw";
    else
      Flags = RO && !RW ? "dr" : "dw";
    std::string Operands = quoteSym(Name) + ",\"" + Flags + "\"";
    AreaComdats[Id] = !Assoc.empty() ? Assoc : Key;
    if (!Assoc.empty())
      Operands += ",associative," + quoteSym(Assoc);
    else if (!Key.empty())
      Operands += ",one_only," + quoteSym(Key);
    emit("\t.section\t" + Operands);
    if (Code)
      CodeAreas.insert(Id);
    else
      CodeAreas.erase(Id);
    CurCode = Code;
    if (Data)
      DataAreas.insert(Id);
    else
      DataAreas.erase(Id);
    CurData = Data;
    bool First = Prev == OpenedAreas.end();
    OpenedAreas[Id] = Operands;
    CurArea = Id;
    if (!First)
      CurAreaStart = AreaStarts[Id];
    if (First) {
      std::string Start = ".Larmasm_area" + std::to_string(AreaStarts.size());
      AreaStarts[Id] = Start;
      CurAreaStart = Start;
      emit(Start + ":");
      // Without ALIGN, armasm64 aligns an area to 8 bytes.
      emit("\t.p2align\t" + Twine(Align.value_or(3)));
    } else if (Align)
      emit("\t.p2align\t" + Twine(*Align));
    LocalLabels.clear();
  }

  // EXPORT / GLOBAL: sym{[attrs]}{, sym{[attrs]}}
  void doExport(const Stmt &St) {
    emitLabel(St.Label);
    for (const std::string &ItS : splitCommas(St.Rest)) {
      StringRef It = ItS;
      StringRef Attrs;
      size_t Br = It.find('[');
      if (Br != StringRef::npos) {
        size_t E = It.rfind(']');
        Attrs = It.slice(Br + 1, E);
        It = It.substr(0, Br).trim();
      }
      if (It.size() >= 2 && It.front() == '|' && It.back() == '|')
        It = It.drop_front().drop_back();
      if (It.empty()) {
        error("EXPORT needs a symbol name");
        continue;
      }
      bool Func = false;
      SmallVector<StringRef, 4> AL;
      Attrs.split(AL, ',', -1, false);
      for (StringRef A : AL) {
        std::string U = upper(A.trim());
        if (U == "WEAK")
          error("WEAK attribute does not pertain to a relocatable module; "
                "use IMPORT sym, WEAK alias for a weak reference");
        else if (U == "FUNC")
          Func = true;
        else if (U == "DATA")
          ;
        else
          warning("EXPORT attribute '" + A.trim() + "' is ignored");
      }
      noteUse(It);
      std::string Q = quoteSym(It);
      emit("\t.globl\t" + Q);
      ExportedSyms.insert(It);
      if (Func)
        FuncAttrSyms.insert(It);
      if (Func && TypedSyms.insert(It).second)
        emitFunctionType(Q);
      else
        maybeType(It);
    }
  }

  void emitFunctionType(const std::string &Q) {
    emit("\t.def\t" + Q);
    emit("\t.type\t32");
    emit("\t.endef");
  }

  // IMPORT / EXTERN: sym{[WEAK]}{, WEAK alias{, TYPE t}}
  void doImport(const Stmt &St, bool Import) {
    emitLabel(St.Label);
    std::vector<std::string> Parts = splitCommas(St.Rest);
    if (Parts.empty() || Parts[0].empty()) {
      error("IMPORT needs a symbol name");
      return;
    }
    StringRef Sym = Parts[0];
    bool Weak = false;
    size_t Br = Sym.find('[');
    if (Br != StringRef::npos) {
      std::string A = upper(Sym.slice(Br + 1, Sym.rfind(']')).trim());
      warning("[" + A +
              "] attribute does not pertain to a relocatable "
              "module; ignored");
      Sym = Sym.substr(0, Br).trim();
    }
    if (Sym.size() >= 2 && Sym.front() == '|' && Sym.back() == '|')
      Sym = Sym.drop_front().drop_back();
    std::string Alias;
    for (size_t I = 1; I < Parts.size(); ++I) {
      StringRef P = Parts[I];
      std::string U = upper(P);
      if (StringRef(U).starts_with("WEAK")) {
        Weak = true;
        StringRef A = P.drop_front(4).trim();
        if (A.size() >= 2 && A.front() == '|' && A.back() == '|')
          A = A.drop_front().drop_back();
        Alias = A.str();
      } else if (StringRef(U).starts_with("TYPE")) {
        auto T = evalInt(P.drop_front(4).trim());
        if (T && *T != 3)
          warning("IMPORT TYPE " + Twine(*T) +
                  " is not supported; the weak external searches for the "
                  "alias (TYPE 3)");
      } else {
        error("unexpected '" + P + "' in IMPORT");
      }
    }
    KnownSyms.insert(Sym);
    Imported.insert(Sym);
    std::string Q = quoteSym(Sym);
    if (Weak) {
      emit("\t.weak\t" + Q);
      if (!Alias.empty()) {
        // The driver marks Sym so that references stay on it, as in
        // armasm64, rather than being folded into the alias.
        emit("\t.set\t" + Q + ", " + quoteSym(Alias));
        WeakAliases.push_back({Alias, Cur});
        WeakSyms.push_back(Sym.str());
      }
    } else if (Import) {
      emit("\t.globl\t" + Q);
    }
  }

  bool declareVar(StringRef Name, char Kind, bool Local) {
    if (Name.empty() || !isIdentStart(Name[0])) {
      error("invalid variable name '" + Name + "'");
      return false;
    }
    Value V = Kind == 'A'   ? Value::mkInt(0)
              : Kind == 'L' ? Value::mkBool(false)
                            : Value::mkStr("");
    if (Local) {
      if (MacroStack.empty()) {
        error("LCL" + Twine(Kind) + " is only allowed inside a macro");
        return false;
      }
      MacroStack.back()->Locals[Name] = V;
    } else {
      Globals[Name] = V;
    }
    return true;
  }

  void doSet(const Stmt &St, char Kind, bool Declare) {
    if (St.Label.empty()) {
      error("SET" + Twine(Kind) + " needs a variable name in the label field");
      return;
    }
    if (Declare && !findVar(St.Label))
      declareVar(St.Label, Kind, false);
    Value *V = findVar(St.Label);
    if (!V) {
      error("variable '" + St.Label + "' is not declared");
      return;
    }
    auto R = evalNow(St.Rest);
    if (!R)
      return;
    char Have = V->Kind == Value::Int    ? 'A'
                : V->Kind == Value::Bool ? 'L'
                                         : 'S';
    if (Have != Kind) {
      error("SET" + Twine(Kind) + " used on a " +
            (Have == 'A'   ? "numeric"
             : Have == 'L' ? "logical"
                           : "string") +
            " variable");
      return;
    }
    if (Kind == 'A') {
      if (R->Kind == Value::Bool)
        R = Value::mkInt(R->B);
      if (R->Kind == Value::Str && R->S.size() == 1)
        R = Value::mkInt((unsigned char)R->S[0]);
      if (R->Kind != Value::Int) {
        error("SETA needs a numeric value");
        return;
      }
    } else if (Kind == 'L') {
      if (R->Kind != Value::Bool) {
        error("SETL needs a logical value");
        return;
      }
    } else if (R->Kind != Value::Str) {
      if (R->Kind == Value::Int)
        R = Value::mkStr(std::to_string(R->I));
      else {
        error("SETS needs a string value");
        return;
      }
    }
    *V = *R;
  }

  Flow doInclude(StringRef Arg) {
    StringRef Name = Arg.trim();
    if (Name.size() >= 2 && Name.front() == '"' && Name.back() == '"')
      Name = Name.drop_front().drop_back();
    auto Path = resolveFile(Name);
    if (!Path) {
      error("cannot find include file '" + Name + "'");
      return Flow::Normal;
    }
    if (IncludeDepth >= 64) {
      error("includes nested too deeply");
      return Flow::Abort;
    }
    auto Buf = MemoryBuffer::getFile(*Path, /*IsText=*/false,
                                     /*RequiresNullTerminator=*/false);
    if (!Buf) {
      error("cannot read '" + *Path + "': " + Buf.getError().message());
      return Flow::Normal;
    }
    unsigned F = addFile(*Path, (*Buf)->getBuffer());
    Loc Saved = Cur;
    ++IncludeDepth;
    Flow R = process(linesOf(F), /*InMacro=*/false);
    --IncludeDepth;
    if (R == Flow::Normal) {
      // armasm64 needs END at the end of a GET file.
      Loc L = {F, unsigned(FileLines[F].size())};
      diag(Diagnostic::Error, L,
           "unexpected end of file in an include file; it must end with END");
    }
    Cur = Saved;
    return R == Flow::Abort ? Flow::Abort : Flow::Normal;
  }

  Flow expandMacro(const Macro &M, const Stmt &St) {
    if (MacroStack.size() >= 256) {
      error("macros nested too deeply");
      return Flow::Abort;
    }
    MacroCtx Ctx;
    Ctx.M = &M;
    Ctx.CallLoc = Cur;
    if (!M.LabelParam.empty())
      Ctx.Args[M.LabelParam] = St.Label;
    else
      emitLabel(St.Label);
    std::vector<std::string> Args = splitCommas(St.Rest);
    if (Args.size() > M.Params.size())
      error("too many arguments to macro '" + M.Name + "'");
    for (size_t I = 0; I < M.Params.size(); ++I) {
      std::string A = I < Args.size() ? Args[I] : "";
      if (A.empty() || A == "|")
        A = M.Defaults[I].value_or("");
      Ctx.Args[M.Params[I]] = unquoteArg(A);
    }
    if (Opts.CodeView && M.File && Cur.File && M.File != Cur.File) {
      // armasm64 lists a GET file in the checksum table once a macro that it
      // defines is expanded, even when the file writes no instructions.
      std::string Text;
      cvFile(Cur.File, Text);
      cvFile(M.File, Text);
      if (!Text.empty()) {
        Text.pop_back();
        emit(Text);
      }
    }
    MacroStack.push_back(&Ctx);
    Loc Saved = Cur;
    Flow R = process(M.Body, /*InMacro=*/true);
    Cur = Saved;
    MacroStack.pop_back();
    if (R == Flow::MExit)
      R = Flow::Normal;
    return R;
  }

  bool defineMacro(ArrayRef<SrcLine> Lines, size_t &I) {
    Loc Start = Cur;
    if (I + 1 >= Lines.size()) {
      error("MACRO without a prototype line");
      return false;
    }
    ++I;
    Cur = Lines[I].L;
    Stmt Proto = split(stripComment(Lines[I].Text));
    Macro M;
    M.Name = Proto.Op;
    M.File = Start.File;
    if (M.Name.empty()) {
      error("macro prototype needs a name");
      return false;
    }
    if (!Proto.Label.empty()) {
      if (Proto.Label[0] != '$') {
        error("macro label parameter must start with '$'");
        return false;
      }
      M.LabelParam = Proto.Label.substr(1);
    }
    for (const std::string &P : splitCommas(Proto.Rest)) {
      StringRef Param = P;
      if (Param.empty())
        continue;
      if (Param[0] != '$') {
        error("macro parameter '" + Param + "' must start with '$'");
        return false;
      }
      Param = Param.drop_front();
      size_t Eq = Param.find('=');
      if (Eq != StringRef::npos) {
        M.Params.push_back(Param.substr(0, Eq).trim().str());
        M.Defaults.push_back(Param.substr(Eq + 1).trim().str());
      } else {
        M.Params.push_back(Param.trim().str());
        M.Defaults.push_back(std::nullopt);
      }
    }
    unsigned Depth = 1;
    for (++I; I < Lines.size(); ++I) {
      std::string Op = upper(split(stripComment(Lines[I].Text)).Op);
      if (Op == "MACRO")
        ++Depth;
      else if (Op == "MEND" && --Depth == 0)
        break;
      M.Body.push_back(Lines[I]);
    }
    if (Depth) {
      Cur = Start;
      error("MACRO without MEND");
      return false;
    }
    Macros[M.Name] = std::move(M);
    return true;
  }

  // ---- statement dispatch -------------------------------------------------

  struct Cond {
    bool ParentActive, Active, Taken;
    Loc Start;
  };

  Flow process(ArrayRef<SrcLine> Lines, bool InMacro) {
    std::vector<Cond> Conds;
    auto active = [&]() { return Conds.empty() || Conds.back().Active; };
    // Lines read past by a MACRO definition still appear in the listing.
    auto listSkipped = [&](size_t From, size_t To, bool Skipped) {
      for (size_t K = From; K <= To && K < Lines.size(); ++K)
        listLine(Lines[K].L, Skipped);
    };
    for (size_t I = 0; I < Lines.size(); ++I) {
      listEnd();
      ++CVLineCount;
      Cur = Lines[I].L;
      StringRef Raw = stripComment(Lines[I].Text);
      bool Act = active();
      listLine(Cur, !Act);
      std::string Text = Act ? substitute(Raw) : Raw.str();
      if (Opts.Listing && Act && !MacroStack.empty())
        Listing.back().Text = Text;
      Stmt St = split(Text);
      std::string Op = upper(St.Op);

      if (Op == "IF" || Op == "[") {
        Cond C{Act, false, true, Cur};
        if (Act) {
          auto V = evalNow(St.Rest);
          C.Active = V && truth(*V);
          C.Taken = C.Active; // a number is true when it is not 0
        }
        Conds.push_back(C);
        continue;
      }
      if (Op == "ELSE" || Op == "|" || Op == "ELIF") {
        if (Conds.empty()) {
          error(St.Op + " without IF");
          continue;
        }
        Cond &C = Conds.back();
        if (Op == "ELIF" && C.ParentActive && !C.Taken) {
          // The line was read while the previous branch was inactive, so
          // it has not been substituted yet.
          auto V = evalNow(split(substitute(Raw)).Rest);
          C.Active = V && truth(*V);
          C.Taken = C.Active;
        } else {
          C.Active = C.ParentActive && !C.Taken;
          C.Taken = true;
        }
        continue;
      }
      if (Op == "ENDIF" || Op == "]") {
        if (Conds.empty())
          error(St.Op + " without IF");
        else
          Conds.pop_back();
        continue;
      }
      if (!Act) {
        // Skip macro definitions whole so their IFs do not count here.
        if (Op == "MACRO") {
          size_t First = I + 1;
          unsigned Depth = 1;
          for (++I; I < Lines.size() && Depth; ++I) {
            std::string O = upper(split(stripComment(Lines[I].Text)).Op);
            if (O == "MACRO")
              ++Depth;
            else if (O == "MEND")
              --Depth;
          }
          --I;
          CVLineCount += I - (First - 1);
          listSkipped(First, I, /*Skipped=*/true);
        }
        continue;
      }
      if (Op == "WHILE") {
        size_t J = I + 1;
        unsigned Depth = 1;
        for (; J < Lines.size(); ++J) {
          std::string O = upper(split(stripComment(Lines[J].Text)).Op);
          if (O == "WHILE")
            ++Depth;
          else if (O == "WEND" && --Depth == 0)
            break;
        }
        if (Depth) {
          error("WHILE without WEND");
          return Flow::Abort;
        }
        ArrayRef<SrcLine> Body = Lines.slice(I + 1, J - I - 1);
        Loc WLoc = Cur;
        StringRef CondRaw = Raw;
        // armasm64 counts the WHILE line each time it tests it, the body
        // lines on each pass and the WEND line after each pass and at the
        // end.
        for (unsigned N = 0;; ++N) {
          Cur = WLoc;
          if (N > 0)
            ++CVLineCount;
          if (N >= 1000000) {
            error("WHILE loop does not terminate");
            return Flow::Abort;
          }
          auto V = evalNow(split(substitute(CondRaw)).Rest);
          if (!V || !truth(*V))
            break;
          Flow R = process(Body, InMacro);
          if (R != Flow::Normal)
            return R;
          ++CVLineCount;
        }
        ++CVLineCount;
        I = J;
        continue;
      }
      if (Op == "WEND") {
        error("WEND without WHILE");
        continue;
      }
      if (Op == "MACRO") {
        size_t First = I + 1;
        if (!defineMacro(Lines, I))
          return Flow::Abort;
        CVLineCount += I - (First - 1);
        listSkipped(First, I, /*Skipped=*/false);
        continue;
      }
      if (Op == "MEND") {
        error("MEND without MACRO");
        continue;
      }
      if (Op == "MEXIT") {
        if (!InMacro) {
          error("MEXIT outside a macro");
          continue;
        }
        return Flow::MExit;
      }
      Flow R = statement(St, Op);
      if (R == Flow::End || R == Flow::Abort || R == Flow::MExit) {
        listEnd();
        if (R == Flow::End && !Conds.empty())
          Conds.clear();
        return R;
      }
    }
    listEnd();
    if (!Conds.empty()) {
      Cur = Conds.back().Start;
      error("IF without ENDIF");
    }
    return Flow::Normal;
  }

  // The CodeView type armasm64 gives a label on a data directive.
  static unsigned cvTypeOf(StringRef Op) {
    if (Op == "DCB")
      return 0x20; // T_UCHAR
    if (Op == "DCW" || Op == "DCWU")
      return 0x73; // T_UINT2
    if (Op == "DCD" || Op == "DCDU")
      return 0x75; // T_UINT4
    if (Op == "DCQ" || Op == "DCQU")
      return 0x77; // T_UINT8
    if (Op == "DCFS" || Op == "DCFSU")
      return 0x40; // T_REAL32
    if (Op == "DCFD" || Op == "DCFDU")
      return 0x41; // T_REAL64
    return 0;
  }

  Flow statement(const Stmt &St, const std::string &Op) {
    CVDataType = cvTypeOf(Op);
    if (Op.empty()) {
      emitLabel(St.Label);
      return Flow::Normal;
    }
    if (Op == "AREA") {
      cvClose();
      doArea(St);
    } else if (Op == "EXPORT" || Op == "GLOBAL") {
      doExport(St);
    } else if (Op == "IMPORT" || Op == "EXTERN") {
      doImport(St, Op == "IMPORT");
    } else if (Op == "PROC" || Op == "FUNCTION") {
      if (St.Label.empty()) {
        error(Op + " needs a label");
        return Flow::Normal;
      }
      if (!CurCode && Opts.CodeView && !isDigit(St.Label[0])) {
        // Outside a code area there is no twin; type it as before.
        emitLabel(St.Label);
        emitFunctionType(quoteSym(St.Label));
      } else {
        emitLabel(St.Label, /*Proc=*/true);
        InProc = CurCode;
        ProcArea = CurArea;
      }
    } else if (Op == "ENDP" || Op == "ENDFUNC") {
      emitLabel(St.Label);
      cvEndProc();
      InProc = false;
    } else if (Op == "DCB") {
      doData(St, ".byte", 0, true);
    } else if (Op == "DCW" || Op == "DCWU") {
      doData(St, ".hword", Op == "DCW" ? 2 : 0, false);
    } else if (Op == "DCD" || Op == "DCDU") {
      doData(St, ".word", Op == "DCD" ? 4 : 0, false);
    } else if (Op == "DCQ" || Op == "DCQU") {
      doData(St, ".xword", Op == "DCQ" ? 4 : 0, false);
    } else if (Op == "DCI") {
      doData(St, ".inst", 4, false);
    } else if (Op == "DCFS" || Op == "DCFSU" || Op == "DCFD" || Op == "DCFDU") {
      bool Single = Op.substr(0, 4) == "DCFS";
      cvLoc();
      if (Op.size() == 4)
        emit("\t.balign\t4");
      emitLabel(St.Label);
      listMark();
      emit(Twine("\t") + (Single ? ".single" : ".double") + "\t" + St.Rest);
    } else if (Op == "SPACE" || Op == "%") {
      emitLabel(St.Label);
      cvLoc();
      listMark();
      emit("\t.zero\t" + exprText(St.Rest));
    } else if (Op == "FILL") {
      std::vector<std::string> A = splitCommas(St.Rest);
      auto N = A.empty() ? std::nullopt : evalInt(A[0]);
      int64_t V = 0, Size = 1;
      if (A.size() > 1)
        V = evalInt(A[1]).value_or(0);
      if (A.size() > 2)
        Size = evalInt(A[2]).value_or(1);
      if (!N)
        return Flow::Normal;
      if (Size != 1 && Size != 2 && Size != 4) {
        error("FILL value size must be 1, 2 or 4");
        return Flow::Normal;
      }
      if (*N % Size) {
        error("FILL size is not a multiple of the value size");
        return Flow::Normal;
      }
      emitLabel(St.Label);
      cvLoc();
      listMark();
      emit("\t.fill\t" + Twine(*N / Size) + ", " + Twine(Size) + ", " +
           Twine(V));
    } else if (Op == "ALIGN") {
      std::vector<std::string> A = splitCommas(St.Rest);
      int64_t N = 4;
      if (!A.empty() && !A[0].empty())
        if (auto V = evalInt(A[0]))
          N = *V;
      if (N <= 0 || !isPowerOf2_64(N)) {
        error("ALIGN value must be a power of two");
        return Flow::Normal;
      }
      if (N > 8192) {
        error("ALIGN value must be at most 8192, the largest COFF section "
              "alignment");
        return Flow::Normal;
      }
      int64_t Offset = 0;
      if (A.size() > 1 && !A[1].empty())
        Offset = evalInt(A[1]).value_or(0);
      cvAlign();
      listMark();
      if (Offset % N) {
        // Pad until the location is Offset bytes past a multiple of N,
        // measured from the start of the area. The .p2align with a limit of
        // one byte only raises the section alignment.
        if (CurAreaStart.empty()) {
          error("ALIGN with an offset needs an AREA");
          return Flow::Normal;
        }
        int64_t Fill = A.size() > 2 ? evalInt(A[2]).value_or(0) : 0;
        emit("\t.p2align\t" + Twine(Log2_64(N)) + ", 0, 1");
        emit("\t.skip\t((" + Twine(((Offset % N) + N) % N) + " - (. - " +
             CurAreaStart + ")) & " + Twine(N - 1) + "), " + Twine(Fill));
      } else if (A.size() > 2)
        emit("\t.balign\t" + Twine(N) + ", " + exprText(A[2]));
      else
        emit("\t.balign\t" + Twine(N));
      emitLabel(St.Label);
    } else if (Op == "EQU" || Op == "*") {
      if (St.Label.empty()) {
        error("EQU needs a name in the label field");
        return Flow::Normal;
      }
      std::vector<std::string> A = splitCommas(St.Rest);
      StringRef ExprS = A.empty() ? StringRef() : StringRef(A[0]);
      std::string Err;
      bool Folded = false;
      if (auto E = parseExpr(ExprS, Err)) {
        std::string EvErr;
        if (auto V = eval(*E, EvErr)) {
          if (V->Kind == Value::Bool)
            V = Value::mkInt(V->B);
          if (V->Kind == Value::Int) {
            Consts[St.Label] = V->I;
            Folded = true;
          }
        }
      }
      KnownSyms.insert(St.Label);
      // A constant known now is substituted where it is used, so it needs no
      // symbol unless something already referred to it by name.
      if (!Folded || UsedNames.count(St.Label))
        emit("\t.set\t" + quoteSym(St.Label) + ", " + exprText(ExprS));
    } else if (Op == "RN" || Op == "DN" || Op == "QN" || Op == "SN") {
      if (St.Label.empty()) {
        error(Op + " needs a name in the label field");
        return Flow::Normal;
      }
      KnownSyms.insert(St.Label);
      RegAliases.insert(StringRef(St.Label).lower());
      emit(St.Label + " .req " + St.Rest);
    } else if (Op == "LTORG") {
      emitLabel(St.Label);
      emit("\t.ltorg");
    } else if (Op == "END") {
      emitLabel(St.Label);
      cvClose();
      return Flow::End;
    } else if (Op == "INFO" || Op == "ASSERT") {
      std::vector<std::string> A = splitCommas(St.Rest);
      if (Op == "ASSERT") {
        auto V = A.empty() ? std::nullopt : evalNow(A[0]);
        if (V && !truth(*V))
          error("assertion failed: " + St.Rest);
      } else {
        auto N = A.empty() ? std::nullopt : evalInt(A[0]);
        std::string Msg;
        if (A.size() > 1)
          if (auto V = evalNow(A[1]))
            Msg = V->Kind == Value::Str ? V->S : valueText(*V);
        if (N)
          diag(*N ? Diagnostic::Error : Diagnostic::Note, Cur, Msg);
      }
    } else if (Op == "GBLA" || Op == "GBLL" || Op == "GBLS" || Op == "LCLA" ||
               Op == "LCLL" || Op == "LCLS") {
      declareVar(St.Rest, Op[3], Op[0] == 'L');
    } else if (Op == "SETA" || Op == "SETL" || Op == "SETS") {
      doSet(St, Op[3], /*Declare=*/false);
    } else if (Op == "INCLUDE" || Op == "GET") {
      emitLabel(St.Label);
      return doInclude(St.Rest);
    } else if (Op == "INCBIN") {
      StringRef Name = StringRef(St.Rest).trim();
      if (Name.size() >= 2 && Name.front() == '"' && Name.back() == '"')
        Name = Name.drop_front().drop_back();
      auto Path = resolveFile(Name);
      if (!Path) {
        error("cannot find file '" + Name + "'");
        return Flow::Normal;
      }
      emitLabel(St.Label);
      listMark();
      std::string Q;
      for (char C : *Path) {
        if (C == '\\' || C == '"')
          Q += '\\';
        Q += C;
      }
      emit("\t.incbin\t\"" + Q + "\"");
    } else if (Op == "ROUT") {
      LocalLabels.clear();
      emitLabel(St.Label);
    } else if (Op == "MAP" || Op == "^") {
      std::vector<std::string> A = splitCommas(St.Rest);
      if (auto V = A.empty() ? std::nullopt : evalInt(A[0]))
        MapCounter = *V;
    } else if (Op == "FIELD" || Op == "#") {
      if (!St.Label.empty()) {
        Consts[St.Label] = MapCounter;
        KnownSyms.insert(St.Label);
        if (UsedNames.count(St.Label))
          emit("\t.set\t" + quoteSym(St.Label) + ", " + Twine(MapCounter));
      }
      if (!St.Rest.empty())
        if (auto V = evalInt(St.Rest))
          MapCounter += *V;
    } else if (Op == "COMMON") {
      std::vector<std::string> A = splitCommas(St.Rest);
      if (A.empty() || A[0].empty()) {
        error("COMMON needs a symbol name");
        return Flow::Normal;
      }
      StringRef Sym = A[0];
      if (Sym.size() >= 2 && Sym.front() == '|' && Sym.back() == '|')
        Sym = Sym.drop_front().drop_back();
      if (A.size() > 2)
        warning("COMMON alignment is ignored");
      emit("\t.comm\t" + quoteSym(Sym) + ", " +
           (A.size() > 1 ? exprText(A[1]) : std::string("0")));
    } else if (Op == "KEEP" || Op == "OPT" || Op == "TTL" || Op == "SUBT" ||
               Op == "A64") {
      emitLabel(St.Label);
    } else if (Op == "PRESERVE8" || Op == "REQUIRE8" || Op == "REQUIRE" ||
               Op == "ENTRY") {
      warning(Op + " is not supported by armasm64 and is ignored");
      emitLabel(St.Label);
    } else if (Op == "THUMB" || Op == "ARM" || Op == "CODE16" ||
               Op == "CODE32" || Op == "THUMBX" || Op == "ATTR" ||
               Op == "FRAME" || Op == "EXPORTAS" || Op == "DCDO" ||
               Op == "NOFP" || Op == "CN" || Op == "CP" || Op == "ALIAS") {
      error(St.Op + " is not supported by armasm64");
    } else if (Op == "RELOC") {
      emitLabel(St.Label);
      doReloc(St);
    } else if (auto It = Macros.find(St.Op); It != Macros.end()) {
      // The body may define a macro of the same name, which would free the
      // one being expanded, so expand a copy.
      Macro Copy = It->second;
      return expandMacro(Copy, St);
    } else {
      emitLabel(St.Label);
      std::string Ops = addPageOffsets(St.Op, rewriteOperands(St.Rest));
      cvLoc();
      listMark();
      emit("\t" + St.Op + (Ops.empty() ? "" : "\t" + Ops));
    }
    return Flow::Normal;
  }

  bool run(StringRef FileName, StringRef Contents, std::string &Result) {
    Files.push_back("<command line>");
    FileLines.push_back({});
    for (const std::string &D : Opts.Predefines) {
      Cur = Loc{0, 0};
      Stmt St = split(D);
      std::string Op = upper(St.Op);
      if (St.Label.empty() || (Op != "SETA" && Op != "SETL" && Op != "SETS")) {
        error("-predefine needs \"NAME SETA|SETL|SETS value\", got '" + D +
              "'");
        continue;
      }
      doSet(St, Op[3], /*Declare=*/true);
    }
    unsigned F = addFile(FileName, Contents);
    process(linesOf(F), /*InMacro=*/false);
    listEnd();
    cvClose();
    for (const auto &[Alias, L] : WeakAliases)
      if (DefinedLabels.contains(Alias)) {
        Cur = L;
        error("multiple symbol definition or incompatibility; weak alias "
              "must be external ('" +
              Alias + "' is defined in this file; IMPORT it instead)");
      }
    if (Errors == 0)
      replaceDiffSymbols();
    if ((Opts.CodeView || Opts.CodeViewObjInfo) && Errors == 0)
      emitCodeViewSection();
    Result = std::move(Out);
    return Errors == 0;
  }
};

Translator::Translator(TranslatorOptions Opts, DiagFn Report)
    : P(std::make_unique<Impl>(std::move(Opts), std::move(Report))) {}

Translator::~Translator() = default;

bool Translator::run(StringRef FileName, StringRef Contents, std::string &Out) {
  // A first pass, with no diagnostics and no output, finds the EQU
  // constants, so that a use before the definition can be reported.
  TranslatorOptions First = P->Opts;
  First.CodeView = First.CodeViewObjInfo = First.Listing = false;
  Impl Pass1(std::move(First), [](const Diagnostic &) {});
  std::string Ignored;
  Pass1.run(FileName, Contents, Ignored);
  P->ForwardConsts = std::move(Pass1.Consts);
  return P->run(FileName, Contents, Out);
}

const std::vector<std::string> &Translator::weakAliasSymbols() const {
  return P->WeakSyms;
}

bool Translator::isImported(StringRef Name) const {
  return P->Imported.count(Name);
}

bool Translator::getFirstUse(StringRef Name, std::string &File,
                             unsigned &Line) const {
  auto It = P->FirstUse.find(Name);
  if (It == P->FirstUse.end() || It->second.File >= P->Files.size())
    return false;
  File = P->Files[It->second.File];
  Line = It->second.Line;
  return true;
}

std::vector<ListingLine> Translator::getListing() const {
  std::vector<ListingLine> R;
  for (const Impl::ListEntry &E : P->Listing) {
    ListingLine L;
    if (E.L.File < P->Files.size())
      L.File = P->Files[E.L.File];
    L.Line = E.L.Line;
    L.MacroDepth = E.Depth;
    L.Skipped = E.Skipped;
    L.Label = E.Label;
    L.Text = E.Text;
    R.push_back(std::move(L));
  }
  return R;
}

bool Translator::dropsFunctionType(StringRef Name) const {
  auto It = P->CodeLabels.find(Name);
  if (It == P->CodeLabels.end() || P->FuncAttrSyms.contains(Name))
    return false;
  if (It->second & Impl::LabelProc)
    return !P->Opts.CodeView;
  return !((It->second & Impl::LabelInProc) && P->ExportedSyms.contains(Name));
}

const std::string *Translator::getSourceLine(StringRef File,
                                             unsigned Line) const {
  for (size_t I = 0; I < P->Files.size(); ++I)
    if (P->Files[I] == File && Line >= 1 && Line <= P->FileLines[I].size())
      return &P->FileLines[I][Line - 1];
  return nullptr;
}
