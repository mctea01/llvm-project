//===- Makefile.cpp - NMAKE description file reader ------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Reads NMAKE description files: macro definitions, description blocks,
// inference rules, dot directives and preprocessing directives, and expands
// macros.
//
//===----------------------------------------------------------------------===//

#include "NMake.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace nmake {

static const char BuiltinRules[] =
    ".SUFFIXES: .exe .obj .asm .c .cc .cpp .cxx .bas .cbl .for .f .f90 .pas "
    ".res .rc\n"
    ".asm.exe:\n\t$(AS) $(AFLAGS) $<\n"
    ".asm.obj:\n\t$(AS) $(AFLAGS) /c $<\n"
    ".c.exe:\n\t$(CC) $(CFLAGS) $<\n"
    ".c.obj:\n\t$(CC) $(CFLAGS) /c $<\n"
    ".cc.exe:\n\t$(CC) $(CFLAGS) $<\n"
    ".cc.obj:\n\t$(CC) $(CFLAGS) /c $<\n"
    ".cpp.exe:\n\t$(CPP) $(CPPFLAGS) $<\n"
    ".cpp.obj:\n\t$(CPP) $(CPPFLAGS) /c $<\n"
    ".cxx.exe:\n\t$(CXX) $(CXXFLAGS) $<\n"
    ".cxx.obj:\n\t$(CXX) $(CXXFLAGS) /c $<\n"
    ".bas.obj:\n\t$(BC) $(BFLAGS) $*.bas;\n"
    ".cbl.exe:\n\t$(COBOL) $(COBFLAGS) $<, $@;\n"
    ".cbl.obj:\n\t$(COBOL) $(COBFLAGS) $<;\n"
    ".for.exe:\n\t$(FOR) $(FFLAGS) $<\n"
    ".for.obj:\n\t$(FOR) /c $(FFLAGS) $<\n"
    ".f.exe:\n\t$(FOR) $(FFLAGS) $<\n"
    ".f.obj:\n\t$(FOR) /c $(FFLAGS) $<\n"
    ".f90.exe:\n\t$(FOR) $(FFLAGS) $<\n"
    ".f90.obj:\n\t$(FOR) /c $(FFLAGS) $<\n"
    ".pas.exe:\n\t$(PASCAL) $(PFLAGS) $<\n"
    ".pas.obj:\n\t$(PASCAL) /c $(PFLAGS) $<\n"
    ".rc.res:\n\t$(RC) $(RFLAGS) /r $<\n";

static bool isSpace(char C) { return C == ' ' || C == '\t'; }

static std::string trim(StringRef S) { return S.trim(" \t\r\n").str(); }

// Find the first top-level occurrence of any character in Chars, skipping
// macro invocations $(...) and quoted strings.
static size_t findTopLevel(StringRef S, StringRef Chars, size_t From = 0) {
  bool InQuote = false;
  int Braces = 0; // {dir;dir} search paths and {path} in inference rules
  for (size_t I = From; I < S.size(); ++I) {
    char C = S[I];
    if (C == '"') {
      InQuote = !InQuote;
      continue;
    }
    if (InQuote)
      continue;
    if (C == '{') {
      ++Braces;
      continue;
    }
    if (C == '}' && Braces > 0) {
      --Braces;
      continue;
    }
    if (Braces > 0)
      continue;
    if (C == '$' && I + 1 < S.size()) {
      if (S[I + 1] == '$') {
        ++I;
        continue;
      }
      if (S[I + 1] == '(') {
        int Depth = 0;
        size_t J = I + 1;
        for (; J < S.size(); ++J) {
          if (S[J] == '(')
            ++Depth;
          else if (S[J] == ')' && --Depth == 0)
            break;
        }
        I = J;
        continue;
      }
      ++I;
      continue;
    }
    if (Chars.contains(C))
      return I;
  }
  return StringRef::npos;
}

// A colon that is part of a drive letter: "c:\x" or "c:/x" at a word start.
static bool isDriveColon(StringRef S, size_t I) {
  if (I == 0 || !isAlpha(S[I - 1]))
    return false;
  if (I >= 2 && !isSpace(S[I - 2]) && S[I - 2] != '"' && S[I - 2] != '{' &&
      S[I - 2] != ';')
    return false;
  return I + 1 < S.size() && (S[I + 1] == '\\' || S[I + 1] == '/');
}

// Remove a comment starting at an unescaped '#' and turn "^#" into '#'.
static std::string stripComment(StringRef S) {
  std::string Out;
  for (size_t I = 0; I < S.size(); ++I) {
    if (S[I] == '^' && I + 1 < S.size()) {
      char N = S[I + 1];
      if (N == '#' || N == '\\' || N == '^' || N == '$' || N == '!' ||
          N == '(' || N == ')' || N == '{' || N == '}' || N == '@' ||
          N == '-' || N == ':' || N == ';' || N == '=') {
        if (N == '$')
          Out += "$$";
        else
          Out += N;
        ++I;
        continue;
      }
    }
    if (S[I] == '#')
      break;
    Out += S[I];
  }
  return Out;
}

// True when the line ends with an unescaped continuation backslash or caret.
// As in Microsoft NMAKE the character must be the very last one: "\ " with
// trailing blanks is a literal backslash (TARGET_DIR = .\output\ ).
static bool continues(StringRef S) {
  S = S.rtrim("\r");
  if (S.empty())
    return false;
  char Last = S.back();
  if (Last != '\\' && Last != '^')
    return false;
  return !S.drop_back().ends_with("^");
}

static std::string joinContinuedLine(const std::string &Cur, StringRef Next,
                                    bool TrimNextLeadingSpace) {
  StringRef TrimCur = StringRef(Cur).rtrim(" \t\r");
  bool Caret = !TrimCur.empty() && TrimCur.back() == '^';
  StringRef Base = TrimCur.drop_back().rtrim(" \t");
  StringRef NextPart = TrimNextLeadingSpace ? Next.ltrim(" \t") : Next;
  if (Caret)
    return Base.str() + NextPart.str();
  return Base.str() + " " + NextPart.str();
}

void Makefile::setMacro(const std::string &Name, const std::string &Value,
                        int Level) {
  auto It = Macros.find(Name);
  if (It != Macros.end() && It->second.Level > Level)
    return;
  Macros[Name] = Macro{Value, Level};
}

void Makefile::undefMacro(const std::string &Name) {
  // !UNDEF removes the macro whatever defined it, including the command line.
  Macros.erase(Name);
}

const Macro *Makefile::getMacro(StringRef Name) const {
  auto It = Macros.find(Name);
  return It == Macros.end() ? nullptr : &It->second;
}

static std::string joinWords(const std::vector<std::string> &V) {
  std::string S;
  for (const std::string &W : V) {
    if (!S.empty())
      S += ' ';
    S += W;
  }
  return S;
}

std::string Makefile::lookup(StringRef Name, const FileMacros *FM,
                             unsigned Depth) const {
  // File-name macros, optionally with a D, F, B or R modifier.
  StringRef Base = Name;
  char Mod = 0;
  if (Name.size() >= 2 && StringRef("DFBR").contains(Name.back()) &&
      (Name.drop_back() == "@" || Name.drop_back() == "*" ||
       Name.drop_back() == "**" || Name.drop_back() == "?" ||
       Name.drop_back() == "<")) {
    Mod = Name.back();
    Base = Name.drop_back();
  }
  if (Base == "@" || Base == "*" || Base == "**" || Base == "?" ||
      Base == "<") {
    if (!FM)
      return "";
    std::vector<std::string> Items;
    if (Base == "@")
      Items.push_back(FM->Target);
    else if (Base == "*")
      Items.push_back(fileModifier(FM->Target, 'R'));
    else if (Base == "**")
      Items = FM->All;
    else if (Base == "?")
      Items = FM->Newer;
    else
      Items = FM->Inferred;
    if (Mod)
      for (std::string &S : Items)
        S = fileModifier(S, Mod);
    return joinWords(Items);
  }
  const Macro *M = getMacro(Name);
  if (!M)
    return "";
  if (Depth > 64)
    fatal("", 1001, "macro '" + Name.str() + "' is infinitely recursive");
  return expand(M->Value, FM, Depth + 1);
}

std::string Makefile::expand(StringRef S, const FileMacros *FM,
                             unsigned Depth) const {
  std::string Out;
  Out.reserve(S.size());
  for (size_t I = 0; I < S.size(); ++I) {
    char C = S[I];
    if (C != '$' || I + 1 >= S.size()) {
      Out += C;
      continue;
    }
    char N = S[I + 1];
    if (N == '$') {
      Out += '$';
      ++I;
      continue;
    }
    if (N == '(') {
      int Level = 0;
      size_t J = I + 1;
      for (; J < S.size(); ++J) {
        if (S[J] == '(')
          ++Level;
        else if (S[J] == ')' && --Level == 0)
          break;
      }
      if (J >= S.size())
        fatal("", 1000, "syntax error : ')' missing in macro invocation");
      StringRef Inner = S.slice(I + 2, J);
      size_t Colon = findTopLevel(Inner, ":");
      std::string Name = Inner.substr(0, Colon).str();
      if (StringRef(Name).contains('$'))
        Name = expand(Name, FM, Depth + 1);
      std::string Value = lookup(Name, FM, Depth);
      if (Colon != StringRef::npos) {
        StringRef Subst = Inner.substr(Colon + 1);
        size_t Eq = Subst.find('=');
        if (Eq == StringRef::npos)
          fatal("", 1000, "syntax error : '=' missing in macro substitution");
        std::string From = Subst.substr(0, Eq).str();
        std::string To = Subst.substr(Eq + 1).str();
        if (!From.empty()) {
          std::string R;
          size_t P = 0;
          while (true) {
            size_t Q = Value.find(From, P);
            if (Q == std::string::npos) {
              R += Value.substr(P);
              break;
            }
            R += Value.substr(P, Q - P);
            R += To;
            P = Q + From.size();
          }
          Value = R;
        }
      }
      Out += Value;
      I = J;
      continue;
    }
    if (N == '*' && I + 2 < S.size() && S[I + 2] == '*') {
      Out += lookup("**", FM, Depth);
      I += 2;
      continue;
    }
    if (isSpace(N) || N == '\n') {
      Out += '$';
      continue;
    }
    Out += lookup(StringRef(&S.data()[I + 1], 1), FM, Depth);
    ++I;
  }
  return Out;
}

Target *Makefile::findTarget(StringRef Name) const {
  auto It = Targets.find(targetKey(Name));
  return It == Targets.end() ? nullptr : It->second.get();
}

Target &Makefile::getTarget(StringRef Name) {
  std::unique_ptr<Target> &T = Targets[targetKey(Name)];
  if (!T) {
    T = std::make_unique<Target>();
    T->Name = unquote(Name);
  }
  return *T;
}

int Makefile::suffixRank(StringRef Ext) const {
  for (size_t I = 0; I < Suffixes.size(); ++I)
    if (StringRef(Suffixes[I]).equals_insensitive(Ext))
      return (int)I;
  return -1;
}

static std::string joinPath(StringRef Dir, StringRef File) {
  if (Dir.empty() || Dir == ".")
    return File.str();
  if (Dir.ends_with("\\") || Dir.ends_with("/"))
    return (Dir + File).str();
#ifdef _WIN32
  return (Dir + "\\" + File).str();
#else
  return (Dir + "/" + File).str();
#endif
}

const InferenceRule *Makefile::findRule(StringRef TargetName,
                                        std::string *Source,
                                        int MaxRank) const {
  std::string Name = unquote(TargetName);
  std::string Ext = extensionOf(Name);
  if (Ext.empty())
    return nullptr;
  std::string Dir = sys::path::parent_path(Name).str();
  std::string Stem = sys::path::stem(Name).str();
  const InferenceRule *Best = nullptr;
  int BestRank = 0;
  bool BestHasPath = false;
  std::string BestSource;
  // Later definitions come first, so a makefile rule beats a predefined or
  // TOOLS.INI one for the same suffixes, and a rule with {paths} beats one
  // without at the same suffix priority.
  for (auto It = Rules.rbegin(); It != Rules.rend(); ++It) {
    const InferenceRule &R = *It;
    bool HasPath = !R.FromPath.empty() || !R.ToPath.empty();
    if (!StringRef(R.ToExt).equals_insensitive(Ext))
      continue;
    if (!R.ToPath.empty() && !equalsPath(Dir, R.ToPath))
      continue;
    int Rank = suffixRank(R.FromExt);
    // Only the source suffix has to be in .SUFFIXES, and no explicit
    // dependent may have a higher priority than it.
    if (Rank < 0 || Rank > MaxRank)
      continue;
    if (Best &&
        (Rank > BestRank || (Rank == BestRank && (BestHasPath || !HasPath))))
      continue;
    std::string Src =
        joinPath(R.FromPath.empty() ? (R.ToPath.empty() ? Dir : std::string())
                                    : R.FromPath,
                 Stem + R.FromExt);
    Target *T = findTarget(Src);
    if (!fileExists(Src) && !(T && !T->Blocks.empty()))
      continue;
    Best = &R;
    BestRank = Rank;
    BestHasPath = HasPath;
    BestSource = Src;
  }
  if (Best && Source)
    *Source = BestSource;
  return Best;
}

void Makefile::definePredefined() {
  // $(MAKE) is used as a command name, so it must survive a path with spaces.
  std::string Make = Opts.ProgramPath;
  if (Make.find_first_of(" \t") != std::string::npos)
    Make = "\"" + Make + "\"";
  setMacro("MAKE", Make, LevelCommand);
  SmallString<256> Cwd;
  sys::fs::current_path(Cwd);
  setMacro("MAKEDIR", std::string(Cwd), LevelCommand);
  setMacro("MAKEFLAGS", Opts.makeFlags(), LevelCommand);
  if (Opts.NoPredefined)
    return;
#if defined(_M_X64) || defined(__x86_64__)
  setMacro("AS", "ml64", LevelPredefined);
#elif defined(_M_ARM64) || defined(__aarch64__)
  setMacro("AS", "armasm64", LevelPredefined);
#else
  setMacro("AS", "ml", LevelPredefined);
#endif
  setMacro("BC", "bc", LevelPredefined);
  setMacro("CC", "cl", LevelPredefined);
  setMacro("COBOL", "cobol", LevelPredefined);
  setMacro("CPP", "cl", LevelPredefined);
  setMacro("CXX", "cl", LevelPredefined);
  setMacro("FOR", "fl", LevelPredefined);
  setMacro("PASCAL", "pl", LevelPredefined);
  setMacro("RC", "rc", LevelPredefined);
  DefLevel = LevelPredefined;
  readText(BuiltinRules, "<builtin>");
  DefLevel = LevelMakefile;
}

void Makefile::importEnvironment() {
  int Level = Opts.EnvOverrides ? LevelEnvOverride : LevelEnvironment;
  for (const std::string &E : environmentStrings()) {
    size_t Eq = E.find('=', 1);
    if (Eq == std::string::npos || E[0] == '=')
      continue;
    std::string Name = StringRef(E).substr(0, Eq).upper();
    if (Name == "MAKEFLAGS")
      continue;
    std::string Value;
    for (char C : StringRef(E).substr(Eq + 1)) {
      if (C == '$')
        Value += '$';
      Value += C;
    }
    EnvNames.insert(Name);
    setMacro(Name, Value, Level);
  }
}

void Makefile::defineCommandLine() {
  for (auto &P : Opts.CmdMacros)
    setMacro(P.first, P.second, LevelCommand);
}

void Makefile::readToolsIni() {
  if (Opts.NoPredefined)
    return;
  std::string Path = "TOOLS.INI";
  if (!fileExists(Path)) {
    std::optional<std::string> Init = sys::Process::GetEnv("INIT");
    if (!Init)
      return;
    Path = joinPath(*Init, "TOOLS.INI");
    if (!fileExists(Path))
      return;
  }
  auto Buf = MemoryBuffer::getFile(Path);
  if (!Buf)
    return;
  SmallVector<StringRef, 0> Lines;
  (*Buf)->getBuffer().split(Lines, '\n');
  std::string Section;
  bool In = false;
  for (StringRef L : Lines) {
    StringRef T = L.trim();
    if (T.starts_with("[")) {
      In = false;
      for (StringRef W : split(T.trim("[]"), ' '))
        if (W.equals_insensitive("NMAKE"))
          In = true;
      continue;
    }
    if (In)
      Section += (L.rtrim("\r") + "\n").str();
  }
  if (Section.empty())
    return;
  DefLevel = LevelToolsIni;
  readText(Section, Path);
  DefLevel = LevelMakefile;
}

void Makefile::readFile(const std::string &Path) {
  auto Buf = MemoryBuffer::getFile(Path, /*IsText=*/true);
  if (!Buf)
    fatal("", 1052, "file '" + Path + "' not found");
  if (Opts.ShowIncludes && !FileStack.empty())
    outs() << "Including file " << Path << "\n";
  FileStack.push_back(Path);
  StringRef Text = (*Buf)->getBuffer();
  if (Text.starts_with("\xEF\xBB\xBF"))
    Text = Text.drop_front(3);
  readText(Text, Path);
  FileStack.pop_back();
}

void Makefile::readText(StringRef Text, const std::string &Name) {
  SmallVector<StringRef, 0> Lines;
  Text.split(Lines, '\n');
  size_t CondDepth = Conds.size();
  for (size_t I = 0; I < Lines.size(); ++I) {
    std::string Where = Name + "(" + std::to_string(I + 1) + ")";
    StringRef Raw = Lines[I].rtrim("\r");

    if (Raw.starts_with("!")) {
      std::string Line = Raw.str();
      while (continues(Line) && I + 1 < Lines.size()) {
        Line = joinContinuedLine(Line, Lines[++I].rtrim("\r"), false);
      }
      directive(StringRef(Line).drop_front(), Where);
      continue;
    }
    if (!active())
      continue;
    if (Raw.trim().empty() || Raw.starts_with("#"))
      continue;

    if (isSpace(Raw[0]) && (!CurBlocks.empty() || CurRule >= 0)) {
      std::string Line = Raw.ltrim(" \t").str();
      while (continues(Line) && I + 1 < Lines.size() &&
             !StringRef(Line).contains("<<")) {
        Line = joinContinuedLine(Line, Lines[++I].rtrim("\r"), true);
      }
      // Each "<<" opens an inline file whose text follows the command.
      std::vector<InlineFile> Inlines;
      size_t Pos = 0;
      while ((Pos = Line.find("<<", Pos)) != std::string::npos) {
        InlineFile F;
        size_t E = inlineNameEnd(Line, Pos + 2);
        F.Name = unquote(Line.substr(Pos + 2, E - Pos - 2));
        bool Closed = false;
        while (I + 1 < Lines.size()) {
          StringRef L = Lines[++I].rtrim("\r");
          if (L.starts_with("<<")) {
            StringRef Rest = L.drop_front(2).trim();
            F.Keep = Rest.starts_with_insensitive("KEEP");
            Closed = true;
            break;
          }
          F.Lines.push_back(L.str());
        }
        if (!Closed)
          fatal(Where, 1007, "inline file not terminated");
        Inlines.push_back(std::move(F));
        Pos = E;
      }
      addCommand(Line, std::move(Inlines), Where);
      continue;
    }

    endBlock();
    std::string Line = Raw.str();
    while (continues(Line) && I + 1 < Lines.size()) {
      Line = joinContinuedLine(Line, Lines[++I].rtrim("\r"), false);
    }
    std::string Clean = stripComment(Line);
    StringRef L = StringRef(Clean).trim(" \t");
    if (L.empty())
      continue;

    size_t Sep = findTopLevel(L, "=:");
    while (Sep != StringRef::npos && L[Sep] == ':' && isDriveColon(L, Sep))
      Sep = findTopLevel(L, "=:", Sep + 1);
    if (Sep == StringRef::npos) {
      // CMake's NMake generator emits "include file" without '!'.
      // Prefer assignments and rules so INCLUDE = ... and include: still work.
      if (L.size() > 7 && L.starts_with_insensitive("include") &&
          isSpace(L[7])) {
        directive(Line, Where);
        continue;
      }
      fatal(Where, 1034, "syntax error : separator missing");
    }
    if (L[Sep] == '=')
      macroDefinition(L, Sep, Where);
    else
      dependencyLine(L, Sep, Where);
  }
  if (Conds.size() > CondDepth)
    fatal(Name, 1023, "syntax error : missing !ENDIF");
  endBlock();
}

void Makefile::macroDefinition(StringRef Line, size_t Eq,
                               const std::string &Where) {
  std::string Name = trim(Line.substr(0, Eq));
  if (StringRef(Name).contains('$'))
    Name = trim(expand(Name));
  if (Name.empty())
    fatal(Where, 1036, "syntax error : too many names to left of '='");
  for (char C : Name)
    if (isSpace(C))
      fatal(Where, 1036, "syntax error : too many names to left of '='");
  std::string Value = trim(Line.substr(Eq + 1));
  // A one-character name may be used without parentheses; spell $X as $(X)
  // so the self-reference below sees it.
  if (Name.size() == 1) {
    std::string V;
    for (size_t I = 0; I < Value.size(); ++I) {
      if (Value[I] == '$' && I + 1 < Value.size()) {
        if (Value[I + 1] == '$') {
          V += "$$";
          ++I;
          continue;
        }
        if (Value[I + 1] == Name[0]) {
          V += "$(" + Name + ")";
          ++I;
          continue;
        }
      }
      V += Value[I];
    }
    Value = V;
  }
  // A macro that refers to itself takes its previous value.
  std::string Self = "$(" + Name;
  size_t P = 0;
  while ((P = Value.find(Self, P)) != std::string::npos) {
    size_t E = P + Self.size();
    if (E < Value.size() && (Value[E] == ')' || Value[E] == ':')) {
      if (P > 0 && Value[P - 1] == '$' &&
          (P < 2 || Value[P - 2] != '$')) {
        P = E;
        continue;
      }
      int Depth = 0;
      size_t Close = P + 1;
      for (; Close < Value.size(); ++Close) {
        if (Value[Close] == '(')
          ++Depth;
        else if (Value[Close] == ')' && --Depth == 0)
          break;
      }
      if (Close >= Value.size())
        break;
      std::string Exp = expand(Value.substr(P, Close - P + 1));
      std::string Esc;
      for (char C : Exp) {
        if (C == '$')
          Esc += '$';
        Esc += C;
      }
      Value = Value.substr(0, P) + Esc + Value.substr(Close + 1);
      P += Esc.size();
      continue;
    }
    P = E;
  }
  setMacro(Name, Value, DefLevel);
}

std::string Makefile::resolveDependent(StringRef Tok) const {
  if (!Tok.starts_with("{"))
    return unquote(Tok);
  size_t Close = Tok.find('}');
  if (Close == StringRef::npos)
    return unquote(Tok);
  std::string Name = unquote(Tok.substr(Close + 1));
  if (fileExists(Name))
    return Name;
  SmallVector<StringRef, 4> Paths;
  Tok.slice(1, Close).split(Paths, ';', -1, false);
  for (StringRef P : Paths) {
    std::string C = joinPath(P.trim(), Name);
    if (fileExists(C))
      return C;
  }
  return Name;
}

static bool isSpecialName(StringRef N) {
  return N.equals_insensitive(".SUFFIXES") ||
         N.equals_insensitive(".IGNORE") || N.equals_insensitive(".SILENT") ||
         N.equals_insensitive(".PRECIOUS");
}

void Makefile::specialTarget(StringRef Name,
                             const std::vector<std::string> &Deps,
                             const std::string &Where) {
  if (Name.equals_insensitive(".SUFFIXES")) {
    if (Deps.empty())
      Suffixes.clear();
    for (const std::string &D : Deps)
      if (suffixRank(D) < 0)
        Suffixes.push_back(D);
  } else if (Name.equals_insensitive(".IGNORE")) {
    if (Deps.empty())
      IgnoreAll = true;
    else
      warning(Where, 4006, "dependents of .IGNORE are ignored");
    IgnoreAll = true;
  } else if (Name.equals_insensitive(".SILENT")) {
    SilentAll = true;
  } else {
    for (const std::string &D : Deps)
      Precious.insert(targetKey(D));
  }
}

// Parse "{frompath}.from{topath}.to" and return true if it is a rule.
static bool parseRuleName(StringRef S, std::string &FromPath,
                          std::string &FromExt, std::string &ToPath,
                          std::string &ToExt) {
  auto Path = [&](std::string &Out) {
    if (!S.starts_with("{"))
      return true;
    size_t C = S.find('}');
    if (C == StringRef::npos)
      return false;
    Out = S.slice(1, C).trim().str();
    S = S.drop_front(C + 1);
    return true;
  };
  auto Ext = [&](std::string &Out) {
    if (!S.starts_with("."))
      return false;
    size_t E = 1;
    while (E < S.size() && S[E] != '.' && S[E] != '{' && S[E] != '}' &&
           S[E] != '\\' && S[E] != '/' && !isSpace(S[E]))
      ++E;
    if (E == 1)
      return false;
    Out = S.substr(0, E).str();
    S = S.drop_front(E);
    return true;
  };
  return Path(FromPath) && Ext(FromExt) && Path(ToPath) && Ext(ToExt) &&
         S.empty();
}

bool Makefile::inferenceRuleLine(StringRef Left, bool Batch, StringRef Cmd,
                                 const std::string &Where) {
  InferenceRule R;
  if (!parseRuleName(Left, R.FromPath, R.FromExt, R.ToPath, R.ToExt))
    return false;
  if (R.FromPath == ".")
    R.FromPath.clear();
  if (R.ToPath == ".")
    R.ToPath.clear();
  R.Batch = Batch;
  // A redefinition replaces the old rule and, like any later definition,
  // takes precedence over rules defined before it, so it moves to the end.
  for (size_t I = 0; I < Rules.size(); ++I) {
    InferenceRule &O = Rules[I];
    if (StringRef(O.FromExt).equals_insensitive(R.FromExt) &&
        StringRef(O.ToExt).equals_insensitive(R.ToExt) &&
        equalsPath(O.FromPath, R.FromPath) && equalsPath(O.ToPath, R.ToPath)) {
      Rules.erase(Rules.begin() + I);
      break;
    }
  }
  int Index = (int)Rules.size();
  Rules.push_back(std::move(R));
  CurRule = Index;
  if (!Cmd.trim().empty())
    addCommand(Cmd.trim(), {}, Where);
  return true;
}

static bool globMatch(StringRef Pat, StringRef Name) {
  size_t P = 0, N = 0, Star = StringRef::npos, Mark = 0;
  auto Eq = [](char A, char B) {
#ifdef _WIN32
    return toLower(A) == toLower(B);
#else
    return A == B;
#endif
  };
  while (N < Name.size()) {
    if (P < Pat.size() && (Pat[P] == '?' || Eq(Pat[P], Name[N]))) {
      ++P;
      ++N;
    } else if (P < Pat.size() && Pat[P] == '*') {
      Star = P++;
      Mark = N;
    } else if (Star != StringRef::npos) {
      P = Star + 1;
      N = ++Mark;
    } else {
      return false;
    }
  }
  while (P < Pat.size() && Pat[P] == '*')
    ++P;
  return P == Pat.size();
}

// NMAKE expands * and ? in dependents to the matching file names. A pattern
// that matches nothing stays as written.
static std::vector<std::string> expandWildcards(const std::string &Word) {
  bool Quoted = Word.size() >= 2 && Word.front() == '"' && Word.back() == '"';
  std::string Plain = unquote(Word);
  StringRef W(Plain);
  size_t Slash = W.find_last_of("\\/");
  StringRef DirPart = Slash == StringRef::npos ? "" : W.take_front(Slash + 1);
  StringRef Pat = Slash == StringRef::npos ? W : W.drop_front(Slash + 1);
  if (Pat.find_first_of("*?") == StringRef::npos ||
      DirPart.find_first_of("*?") != StringRef::npos)
    return {Word};
  std::vector<std::string> Out;
  std::error_code EC;
  std::string Dir = DirPart.empty() ? "." : DirPart.str();
  for (sys::fs::directory_iterator I(Dir, EC), E; I != E && !EC;
       I.increment(EC)) {
    StringRef Name = sys::path::filename(I->path());
    if (Name.starts_with(".") && !Pat.starts_with("."))
      continue;
    if (I->type() == sys::fs::file_type::directory_file)
      continue;
    if (globMatch(Pat, Name)) {
      std::string Match = DirPart.str() + Name.str();
      Out.push_back(Quoted ? "\"" + Match + "\"" : Match);
    }
  }
  if (Out.empty())
    return {Word};
  llvm::sort(Out);
  return Out;
}

void Makefile::dependencyLine(StringRef Line, size_t Sep,
                              const std::string &Where) {
  bool Double = Sep + 1 < Line.size() && Line[Sep + 1] == ':';
  StringRef Left = Line.substr(0, Sep);
  StringRef Right = Line.substr(Sep + (Double ? 2 : 1));
  StringRef Cmd;
  size_t Semi = findTopLevel(Right, ";");
  if (Semi != StringRef::npos) {
    Cmd = Right.substr(Semi + 1);
    Right = Right.substr(0, Semi);
  }
  std::string LeftExp = trim(expand(Left));
  std::vector<std::string> TargetNames = splitWords(LeftExp);
  if (TargetNames.empty())
    fatal(Where, 1037, "syntax error : missing target name before ':'");

  // "$$@" in a dependency line names the current target.
  std::string RightRaw = Right.str();
  for (size_t P = 0; (P = RightRaw.find("$$@", P)) != std::string::npos;)
    RightRaw.replace(P, 3, "\x01");
  std::string RightExp = expand(RightRaw);

  if (TargetNames.size() == 1 && trim(RightExp).empty() &&
      inferenceRuleLine(TargetNames[0], Double, Cmd, Where))
    return;

  for (const std::string &TName : TargetNames) {
    std::string Deps = RightExp;
    for (size_t P = 0; (P = Deps.find('\x01', P)) != std::string::npos;)
      Deps.replace(P, 1, unquote(TName));
    std::vector<std::string> DepList;
    for (const std::string &W : splitWords(Deps))
      for (const std::string &X : expandWildcards(W))
        DepList.push_back(resolveDependent(X));
    if (isSpecialName(TName)) {
      specialTarget(TName, DepList, Where);
      continue;
    }
    Target &T = getTarget(TName);
    if (!T.Blocks.empty() && T.DoubleColon != Double)
      fatal(Where, 1020, "cannot have : and :: dependents for same target");
    T.DoubleColon = Double;
    Block B;
    B.Deps = std::move(DepList);
    B.Where = Where;
    T.Blocks.push_back(std::move(B));
    CurBlocks.push_back({&T, T.Blocks.size() - 1});
    if (FirstTarget.empty() && DefLevel == LevelMakefile &&
        (!StringRef(TName).starts_with(".") ||
         StringRef(TName).find_first_of("\\/") != StringRef::npos))
      FirstTarget = T.Name;
  }
  if (!Cmd.trim().empty())
    addCommand(Cmd.trim(), {}, Where);
}

void Makefile::addCommand(StringRef Text, std::vector<InlineFile> Inlines,
                          const std::string &Where) {
  Command C{Text.str(), std::move(Inlines)};
  if (CurRule >= 0) {
    Rules[CurRule].Commands.push_back(std::move(C));
    return;
  }
  if (CurBlocks.empty())
    fatal(Where, 1033, "syntax error : command not expected");
  for (auto &P : CurBlocks)
    P.first->Blocks[P.second].Commands.push_back(C);
}

void Makefile::endBlock() {
  CurBlocks.clear();
  CurRule = -1;
}

std::string Makefile::findInclude(StringRef Name, bool Angle) const {
  if (!Angle) {
    if (fileExists(Name))
      return Name.str();
    if (!FileStack.empty()) {
      std::string C = joinPath(sys::path::parent_path(FileStack.back()), Name);
      if (fileExists(C))
        return C;
    }
  }
  std::string Inc = lookup("INCLUDE", nullptr, 0);
  SmallVector<StringRef, 8> Dirs;
  StringRef(Inc).split(Dirs, ';', -1, false);
  for (StringRef D : Dirs) {
    std::string C = joinPath(D.trim(), Name);
    if (fileExists(C))
      return C;
  }
  return "";
}

void Makefile::directive(StringRef Line, const std::string &Where) {
  Line = Line.ltrim(" \t");
  size_t E = 0;
  while (E < Line.size() && isAlpha(Line[E]))
    ++E;
  std::string Kw = Line.substr(0, E).upper();
  StringRef Rest = Line.substr(E).trim(" \t");

  auto IsIf = [](StringRef K) {
    return K == "IF" || K == "IFDEF" || K == "IFNDEF";
  };
  auto EvalIf = [&](StringRef K, StringRef Arg) -> bool {
    std::string A = stripComment(Arg);
    if (K == "IF")
      return evalCondition(A, Where) != 0;
    std::string Name = trim(expand(A));
    bool Def = getMacro(Name) != nullptr;
    return K == "IFDEF" ? Def : !Def;
  };

  if (IsIf(Kw)) {
    bool ParentOn = active();
    bool C = ParentOn && EvalIf(Kw, Rest);
    Conds.push_back({C, C, ParentOn});
    return;
  }
  if (Kw == "ELSE" || Kw == "ELSEIF" || Kw == "ELSEIFDEF" ||
      Kw == "ELSEIFNDEF") {
    if (Conds.empty())
      fatal(Where, 1018, "unexpected !" + Kw);
    CondState &S = Conds.back();
    std::string Sub;
    StringRef Arg = Rest;
    if (Kw == "ELSE") {
      size_t W = 0;
      while (W < Rest.size() && isAlpha(Rest[W]))
        ++W;
      std::string Next = Rest.substr(0, W).upper();
      if (IsIf(Next)) {
        Sub = Next;
        Arg = Rest.substr(W).trim(" \t");
      }
    } else {
      Sub = Kw.substr(4);
    }
    if (Sub.empty()) {
      S.Active = S.ParentOn && !S.Taken;
      S.Taken = true;
      return;
    }
    if (!S.ParentOn || S.Taken) {
      S.Active = false;
      return;
    }
    S.Active = EvalIf(Sub, Arg);
    S.Taken = S.Active;
    return;
  }
  if (Kw == "ENDIF") {
    if (Conds.empty())
      fatal(Where, 1018, "unexpected !ENDIF");
    Conds.pop_back();
    return;
  }
  if (!active())
    return;

  endBlock();
  if (Kw == "MESSAGE") {
    outs() << expand(Rest) << "\n";
    outs().flush();
  } else if (Kw == "ERROR") {
    fatal(Where, 1050, expand(Rest));
  } else if (Kw == "UNDEF") {
    undefMacro(trim(expand(stripComment(Rest))));
  } else if (Kw == "INCLUDE") {
    std::string Arg = trim(expand(stripComment(Rest)));
    bool Angle = false;
    if (Arg.size() >= 2 && Arg.front() == '<' && Arg.back() == '>') {
      Angle = true;
      Arg = trim(Arg.substr(1, Arg.size() - 2));
    }
    Arg = unquote(Arg);
    std::string Path = findInclude(Arg, Angle);
    if (Path.empty())
      fatal(Where, 1052, "file '" + Arg + "' not found");
    readFile(Path);
  } else if (Kw == "CMDSWITCHES") {
    bool On = true;
    for (char C : stripComment(Rest)) {
      if (C == '+')
        On = true;
      else if (C == '-')
        On = false;
      else if (C == 'D' || C == 'd')
        Opts.ShowTimes = On;
      else if (C == 'I' || C == 'i')
        Opts.IgnoreErrors = On;
      else if (C == 'N' || C == 'n')
        Opts.DryRun = On;
      else if (C == 'S' || C == 's')
        Opts.Silent = On;
      else if (!isSpace(C))
        warning(Where, 4007, std::string("invalid option '") + C +
                                 "' for !CMDSWITCHES");
    }
    setMacro("MAKEFLAGS", Opts.makeFlags(), LevelCommand);
  } else {
    fatal(Where, 1009, "invalid directive '!" + Kw + "'");
  }
}

// Expression evaluation for !IF and !ELSEIF.
namespace {
struct Value {
  bool IsString = false;
  long long Num = 0;
  std::string Str;
  std::string text() const { return IsString ? Str : std::to_string(Num); }
};

class ExprParser {
public:
  ExprParser(const Makefile &M, StringRef S, const std::string &W)
      : MF(M), Src(S), Where(W) {}

  Value parse() {
    Value V = orExpr();
    skip();
    if (Pos < Src.size())
      fatal(Where, 1083, "syntax error in expression near '" +
                             Src.substr(Pos).str() + "'");
    return V;
  }

private:
  const Makefile &MF;
  StringRef Src;
  size_t Pos = 0;
  const std::string &Where;

  void skip() {
    while (Pos < Src.size() && isSpace(Src[Pos]))
      ++Pos;
  }
  bool eat(StringRef Op) {
    skip();
    if (!Src.substr(Pos).starts_with(Op))
      return false;
    // Do not take "<" from "<<" or "&" from "&&".
    if (Op.size() == 1 && Pos + 1 < Src.size()) {
      char N = Src[Pos + 1];
      if ((Op == "<" && (N == '<' || N == '=')) ||
          (Op == ">" && (N == '>' || N == '=')) || (Op == "&" && N == '&') ||
          (Op == "|" && N == '|') || (Op == "!" && N == '='))
        return false;
    }
    Pos += Op.size();
    return true;
  }
  static long long num(const Value &V, const std::string &W) {
    if (V.IsString)
      fatal(W, 1084, "string operand '" + V.Str + "' used in arithmetic");
    return V.Num;
  }
  Value make(long long N) {
    Value V;
    V.Num = N;
    return V;
  }
  Value orExpr() {
    Value L = andExpr();
    while (eat("||")) {
      Value R = andExpr();
      L = make(num(L, Where) || num(R, Where));
    }
    return L;
  }
  Value andExpr() {
    Value L = bitOr();
    while (eat("&&")) {
      Value R = bitOr();
      L = make(num(L, Where) && num(R, Where));
    }
    return L;
  }
  Value bitOr() {
    Value L = bitXor();
    while (eat("|")) {
      Value R = bitXor();
      L = make(num(L, Where) | num(R, Where));
    }
    return L;
  }
  Value bitXor() {
    Value L = bitAnd();
    while (eat("^")) {
      Value R = bitAnd();
      L = make(num(L, Where) ^ num(R, Where));
    }
    return L;
  }
  Value bitAnd() {
    Value L = equality();
    while (eat("&")) {
      Value R = equality();
      L = make(num(L, Where) & num(R, Where));
    }
    return L;
  }
  Value equality() {
    Value L = relational();
    while (true) {
      bool Eq;
      if (eat("=="))
        Eq = true;
      else if (eat("!="))
        Eq = false;
      else
        return L;
      Value R = relational();
      bool Same = (L.IsString || R.IsString) ? L.text() == R.text()
                                             : L.Num == R.Num;
      L = make(Eq ? Same : !Same);
    }
  }
  Value relational() {
    Value L = shift();
    while (true) {
      int Op;
      if (eat("<="))
        Op = 0;
      else if (eat(">="))
        Op = 1;
      else if (eat("<"))
        Op = 2;
      else if (eat(">"))
        Op = 3;
      else
        return L;
      Value R = shift();
      long long A = num(L, Where), B = num(R, Where);
      L = make(Op == 0 ? A <= B : Op == 1 ? A >= B : Op == 2 ? A < B : A > B);
    }
  }
  Value shift() {
    Value L = additive();
    while (true) {
      bool Left;
      if (eat("<<"))
        Left = true;
      else if (eat(">>"))
        Left = false;
      else
        return L;
      Value R = additive();
      L = make(Left ? num(L, Where) << num(R, Where)
                    : num(L, Where) >> num(R, Where));
    }
  }
  Value additive() {
    Value L = multiplicative();
    while (true) {
      bool Add;
      if (eat("+"))
        Add = true;
      else if (eat("-"))
        Add = false;
      else
        return L;
      Value R = multiplicative();
      L = make(Add ? num(L, Where) + num(R, Where)
                   : num(L, Where) - num(R, Where));
    }
  }
  Value multiplicative() {
    Value L = unary();
    while (true) {
      char Op;
      if (eat("*"))
        Op = '*';
      else if (eat("/"))
        Op = '/';
      else if (eat("%"))
        Op = '%';
      else
        return L;
      Value R = unary();
      long long A = num(L, Where), B = num(R, Where);
      if (Op != '*' && B == 0)
        fatal(Where, 1085, "division by zero in expression");
      L = make(Op == '*' ? A * B : Op == '/' ? A / B : A % B);
    }
  }
  Value unary() {
    if (eat("!"))
      return make(!num(unary(), Where));
    if (eat("-"))
      return make(-num(unary(), Where));
    if (eat("~"))
      return make(~num(unary(), Where));
    return primary();
  }
  // Text inside balanced parentheses after a keyword.
  std::string parenArg() {
    skip();
    if (Pos >= Src.size() || Src[Pos] != '(')
      fatal(Where, 1083, "'(' expected in expression");
    int Depth = 0;
    size_t Start = Pos + 1;
    for (; Pos < Src.size(); ++Pos) {
      if (Src[Pos] == '(')
        ++Depth;
      else if (Src[Pos] == ')' && --Depth == 0)
        break;
    }
    if (Pos >= Src.size())
      fatal(Where, 1083, "')' missing in expression");
    std::string A = Src.slice(Start, Pos).trim().str();
    ++Pos;
    return A;
  }
  Value primary() {
    skip();
    if (Pos >= Src.size())
      fatal(Where, 1083, "operand missing in expression");
    char C = Src[Pos];
    if (C == '(') {
      ++Pos;
      Value V = orExpr();
      if (!eat(")"))
        fatal(Where, 1083, "')' missing in expression");
      return V;
    }
    if (C == '"') {
      size_t E = Src.find('"', Pos + 1);
      if (E == StringRef::npos)
        fatal(Where, 1083, "closing '\"' missing in expression");
      Value V;
      V.IsString = true;
      V.Str = Src.slice(Pos + 1, E).str();
      Pos = E + 1;
      return V;
    }
    if (C == '[') {
      size_t E = Src.find(']', Pos);
      if (E == StringRef::npos)
        fatal(Where, 1083, "']' missing in expression");
      std::string Cmd = Src.slice(Pos + 1, E).trim().str();
      Pos = E + 1;
      outs().flush();
      int RC = runShell(Cmd, "", {}, "");
      return make(RC);
    }
    if (isDigit(C)) {
      size_t E = Pos;
      while (E < Src.size() && isAlnum(Src[E]))
        ++E;
      StringRef T = Src.slice(Pos, E);
      unsigned long long N;
      if (getAsUnsignedInteger(T, 0, N))
        fatal(Where, 1083, "invalid number '" + T.str() + "'");
      Pos = E;
      return make((long long)N);
    }
    size_t E = Pos;
    while (E < Src.size() && (isAlnum(Src[E]) || Src[E] == '_'))
      ++E;
    std::string Word = Src.slice(Pos, E).upper();
    if (Word == "DEFINED") {
      Pos = E;
      return make(MF.getMacro(parenArg()) != nullptr);
    }
    // Microsoft NMAKE also accepts EXISTS, which SQLite's Makefile.msc uses.
    if (Word == "EXIST" || Word == "EXISTS") {
      Pos = E;
      return make(fileExists(unquote(parenArg())));
    }
    // A bare word is a string operand.
    E = Pos;
    while (E < Src.size() && !isSpace(Src[E]) &&
           !StringRef("=!<>&|^()+*%~").contains(Src[E]))
      ++E;
    if (E == Pos)
      fatal(Where, 1083, "syntax error in expression near '" +
                             Src.substr(Pos).str() + "'");
    Value V;
    V.IsString = true;
    V.Str = Src.slice(Pos, E).str();
    Pos = E;
    return V;
  }
};
} // namespace

long long Makefile::evalCondition(StringRef Expr, const std::string &Where) {
  std::string S = expand(Expr);
  if (StringRef(S).trim().empty())
    fatal(Where, 1083, "missing expression");
  Value V = ExprParser(*this, S, Where).parse();
  if (V.IsString)
    return V.Str.empty() ? 0 : 1;
  return V.Num;
}

void Makefile::dump() const {
  outs() << "MACROS:\n\n";
  for (const auto &E : Macros)
    outs() << "\t" << E.getKey() << " = " << E.getValue().Value << "\n";
  outs() << "\nINFERENCE RULES:\n\n";
  for (const InferenceRule &R : Rules) {
    outs() << "{" << R.FromPath << "}" << R.FromExt << "{" << R.ToPath << "}"
           << R.ToExt << (R.Batch ? "::" : ":") << "\n";
    for (const Command &C : R.Commands)
      outs() << "\t\t" << C.Text << "\n";
  }
  outs() << "\n.SUFFIXES:";
  for (const std::string &S : Suffixes)
    outs() << " " << S;
  outs() << "\n\nTARGETS:\n\n";
  for (const auto &E : Targets) {
    const Target &T = *E.second;
    for (const Block &B : T.Blocks) {
      outs() << T.Name << (T.DoubleColon ? "::" : ":");
      for (const std::string &D : B.Deps)
        outs() << " " << D;
      outs() << "\n";
      for (const Command &C : B.Commands)
        outs() << "\t\t" << C.Text << "\n";
    }
  }
  outs().flush();
}

} // namespace nmake
