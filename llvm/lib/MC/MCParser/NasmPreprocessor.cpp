//===- NasmPreprocessor.cpp - NASM preprocessor ---------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "NasmPreprocessor.h"
#include "NasmSupport.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SourceMgr.h"
#include <cstdlib>

using namespace llvm;

using Token = NasmPreprocessor::Token;

static constexpr unsigned MaxIncludeDepth = 64;
static constexpr unsigned MaxExpansionDepth = 512;

NasmPreprocessor::NasmPreprocessor(SourceMgr &SM) : SM(SM) {}
NasmPreprocessor::~NasmPreprocessor() = default;

void NasmPreprocessor::error(const Twine &Msg) {
  HadError = true;
  SM.PrintMessage(CurLoc, SourceMgr::DK_Error, Msg);
}

void NasmPreprocessor::warning(const Twine &Msg) {
  SM.PrintMessage(CurLoc, SourceMgr::DK_Warning, Msg);
}

void NasmPreprocessor::note(const Twine &Msg) {
  SM.PrintMessage(CurLoc, SourceMgr::DK_Note, Msg);
}

//===----------------------------------------------------------------------===//
// Tokens
//===----------------------------------------------------------------------===//

static bool isDigitChar(char C) { return C >= '0' && C <= '9'; }
static bool isAlphaChar(char C) {
  return (C >= 'a' && C <= 'z') || (C >= 'A' && C <= 'Z');
}

std::vector<Token> NasmPreprocessor::tokenize(StringRef TextRef) {
  std::string Text = TextRef.str(); // NUL-terminated copy for scanNumber.
  const char *S = Text.c_str();
  size_t N = Text.size(), I = 0;
  std::vector<Token> Toks;
  auto Add = [&](TokKind K, size_t Begin, size_t End) {
    Toks.push_back({K, Text.substr(Begin, End - Begin)});
  };
  while (I < N) {
    char C = S[I];
    size_t B = I;
    if (C == ';')
      break;
    if (C == ' ' || C == '\t' || C == '\r' || C == '\f' || C == '\v') {
      while (I < N && (S[I] == ' ' || S[I] == '\t' || S[I] == '\r' ||
                       S[I] == '\f' || S[I] == '\v'))
        ++I;
      Add(TK_Space, B, I);
      continue;
    }
    if (C == '\'' || C == '"' || C == '`') {
      ++I;
      while (I < N && S[I] != C) {
        if (C == '`' && S[I] == '\\' && I + 1 < N)
          ++I;
        ++I;
      }
      if (I < N)
        ++I;
      Add(TK_String, B, I);
      continue;
    }
    if (isDigitChar(C) || (C == '$' && isDigitChar(S[I + 1]))) {
      bool IsFloat;
      I = nasm::scanNumber(S + I, IsFloat) - S;
      Add(TK_Number, B, I);
      continue;
    }
    if (C == '$' && S[I + 1] != '$' && nasm::isIdentStart(S[I + 1])) {
      ++I;
      while (I < N && nasm::isIdentChar(S[I]))
        ++I;
      Add(TK_Ident, B, I);
      continue;
    }
    if (C == '$') {
      I += S[I + 1] == '$' ? 2 : 1;
      Add(TK_Op, B, I);
      continue;
    }
    if (nasm::isIdentStart(C) && !(C == '?' && !nasm::isIdentChar(S[I + 1])) &&
        !(C == '.' && !nasm::isIdentChar(S[I + 1]))) {
      while (I < N && nasm::isIdentChar(S[I]))
        ++I;
      Add(TK_Ident, B, I);
      continue;
    }
    if (C == '%') {
      char D = S[I + 1];
      if (D == '+') {
        I += 2;
        Add(TK_Percent, B, I);
        continue;
      }
      if (D == '%' && (nasm::isIdentStart(S[I + 2]) || S[I + 2] == '$' ||
                       isDigitChar(S[I + 2]))) {
        I += 2;
        while (I < N && nasm::isIdentChar(S[I]))
          ++I;
        Add(TK_Percent, B, I);
        continue;
      }
      if (D == '%') {
        I += 2;
        Add(TK_Op, B, I);
        continue;
      }
      if (D == '$') {
        ++I;
        while (I < N && S[I] == '$')
          ++I;
        while (I < N && nasm::isIdentChar(S[I]))
          ++I;
        Add(TK_Percent, B, I);
        continue;
      }
      if (isDigitChar(D) || (D == '-' && isDigitChar(S[I + 2]))) {
        I += 2;
        while (I < N && isDigitChar(S[I]))
          ++I;
        Add(TK_Percent, B, I);
        continue;
      }
      if (isAlphaChar(D) || D == '?' || D == '_') {
        I += 2;
        while (I < N && (nasm::isIdentChar(S[I])))
          ++I;
        Add(TK_Percent, B, I);
        continue;
      }
      if (D == '[' || D == '{' || D == '!' || D == '*' || D == ',') {
        I += 2;
        Add(TK_Percent, B, I);
        continue;
      }
      ++I;
      Add(TK_Op, B, I);
      continue;
    }
    static const char *const Ops[] = {"<<<", ">>>", "<=>", "<<", ">>",
                                      "<=",  ">=",  "<>",  "==", "!=",
                                      "&&",  "||",  "^^",  "//"};
    bool Matched = false;
    for (const char *Op : Ops) {
      size_t L = strlen(Op);
      if (Text.compare(I, L, Op) == 0) {
        I += L;
        Add(TK_Op, B, I);
        Matched = true;
        break;
      }
    }
    if (Matched)
      continue;
    ++I;
    Add(TK_Op, B, I);
  }
  return Toks;
}

std::string NasmPreprocessor::join(const std::vector<Token> &Toks, size_t Begin,
                                   size_t End) {
  std::string R;
  for (size_t I = Begin; I < Toks.size() && I < End; ++I)
    R += Toks[I].Text;
  return R;
}

std::vector<Token> NasmPreprocessor::trim(std::vector<Token> Toks) {
  while (!Toks.empty() && Toks.back().Kind == TK_Space)
    Toks.pop_back();
  size_t I = 0;
  while (I < Toks.size() && Toks[I].Kind == TK_Space)
    ++I;
  Toks.erase(Toks.begin(), Toks.begin() + I);
  return Toks;
}

/// Split \p Toks at top-level commas. Braces group an argument and are
/// removed; parentheses nest.
static std::vector<std::vector<Token>> splitArgs(const std::vector<Token> &Toks,
                                                 bool StripBraces = true) {
  std::vector<std::vector<Token>> Args(1);
  int Paren = 0, Brace = 0;
  for (const Token &T : Toks) {
    if (T.Kind == NasmPreprocessor::TK_Op) {
      if (T.Text == "(")
        ++Paren;
      else if (T.Text == ")")
        --Paren;
      else if (T.Text == "{") {
        if (Brace++ == 0 && StripBraces)
          continue;
      } else if (T.Text == "}") {
        if (--Brace == 0 && StripBraces)
          continue;
      } else if (T.Text == "," && Paren == 0 && Brace == 0) {
        Args.emplace_back();
        continue;
      }
    }
    Args.back().push_back(T);
  }
  for (auto &A : Args) {
    while (!A.empty() && A.back().Kind == NasmPreprocessor::TK_Space)
      A.pop_back();
    size_t I = 0;
    while (I < A.size() && A[I].Kind == NasmPreprocessor::TK_Space)
      ++I;
    A.erase(A.begin(), A.begin() + I);
  }
  return Args;
}

/// Remove the braces that group an argument ("{a,b}" is "a,b") and the
/// surrounding whitespace.
static std::vector<Token> stripBraces(const std::vector<Token> &Toks) {
  std::vector<Token> R;
  int Brace = 0;
  for (const Token &T : Toks) {
    if (T.Kind == NasmPreprocessor::TK_Op && T.Text == "{" && Brace++ == 0)
      continue;
    if (T.Kind == NasmPreprocessor::TK_Op && T.Text == "}" && --Brace == 0)
      continue;
    R.push_back(T);
  }
  while (!R.empty() && R.back().Kind == NasmPreprocessor::TK_Space)
    R.pop_back();
  size_t I = 0;
  while (I < R.size() && R[I].Kind == NasmPreprocessor::TK_Space)
    ++I;
  R.erase(R.begin(), R.begin() + I);
  return R;
}

/// Append the tokens of the decimal number \p V.
static void emitNumber(std::vector<Token> &Out, int64_t V) {
  if (V < 0) {
    Out.push_back({NasmPreprocessor::TK_Op, "-"});
    Out.push_back(
        {NasmPreprocessor::TK_Number, std::to_string(0 - uint64_t(V))});
  } else {
    Out.push_back({NasmPreprocessor::TK_Number, std::to_string(V)});
  }
}

static std::string quoteString(StringRef S);

/// \p U in base \p Base (2 to 64), with NASM's 64-symbol digit set.
static std::string formatUnsigned(uint64_t U, unsigned Base) {
  static const char Digits[] =
      "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ@_";
  std::string R;
  do {
    R.insert(R.begin(), Digits[U % Base]);
    U /= Base;
  } while (U);
  return R;
}

/// The %if conditions; each also has a %is() function.
static const char *const CondKinds[] = {
    "",     "def",      "idn",       "idni",   "id",    "num",
    "str",  "token",    "empty",     "env",    "macro", "ctx",
    "file", "defalias", "directive", "usable", "using"};

static bool isCondKind(StringRef K) { return is_contained(CondKinds, K); }

/// The index of the token closing the bracket that opens at \p Open ("("
/// or "%[" for "[" brackets), or In.size() if it is not closed.
static size_t findClose(const std::vector<Token> &In, size_t Open, StringRef L,
                        StringRef R) {
  int Depth = 0, Brace = 0;
  for (size_t K = Open; K < In.size(); ++K) {
    const Token &T = In[K];
    // Braces hide parentheses: %isidn({a,)}).
    if (L == "(" && T.Kind == NasmPreprocessor::TK_Op) {
      if (T.Text == "{")
        ++Brace;
      else if (T.Text == "}" && Brace > 0)
        --Brace;
      if (Brace)
        continue;
    }
    if ((T.Kind == NasmPreprocessor::TK_Op && T.Text == L) ||
        (T.Kind == NasmPreprocessor::TK_Percent && T.Text == "%" + L.str()))
      ++Depth;
    else if (T.Kind == NasmPreprocessor::TK_Op && T.Text == R && --Depth == 0)
      return K;
  }
  return In.size();
}

static std::string quoteString(StringRef S) {
  // Plain quotes cannot hold control characters, which would also split the
  // line; those strings use backquotes with escapes.
  bool Ctrl = any_of(S, [](char C) {
    return static_cast<unsigned char>(C) < 0x20 || C == 0x7f;
  });
  if (!Ctrl && !S.contains('\''))
    return "'" + S.str() + "'";
  if (!Ctrl && !S.contains('"'))
    return "\"" + S.str() + "\"";
  std::string R = "`";
  for (char C : S) {
    unsigned char U = static_cast<unsigned char>(C);
    if (C == '`' || C == '\\') {
      R += '\\';
      R += C;
    } else if (U < 0x20 || U == 0x7f) {
      static const char Hex[] = "0123456789abcdef";
      R += "\\x";
      R += Hex[U >> 4];
      R += Hex[U & 15];
    } else {
      R += C;
    }
  }
  return R + "`";
}

/// Canonical name for NASM 2.15 "__?NAME?__" spellings of standard macros.
static std::string canonicalName(StringRef Name) {
  if (Name.size() > 6 && Name.starts_with("__?") && Name.ends_with("?__"))
    return ("__" + Name.drop_front(3).drop_back(3) + "__").str();
  return Name.str();
}

//===----------------------------------------------------------------------===//
// Sources
//===----------------------------------------------------------------------===//

bool NasmPreprocessor::loadFile(unsigned BufferID, StringRef Name) {
  if (Sources.size() >= MaxIncludeDepth) {
    error("%include nested too deeply");
    return true;
  }
  auto Src = std::make_unique<Source>();
  Src->FileName = Name.str();
  StringRef Buf = SM.getMemoryBuffer(BufferID)->getBuffer();
  const char *P = Buf.begin(), *E = Buf.end();
  while (P < E) {
    const char *LineStart = P;
    std::string Text;
    while (true) {
      const char *Q = P;
      while (Q < E && *Q != '\n')
        ++Q;
      StringRef L(P, Q - P);
      L.consume_back("\r");
      P = Q < E ? Q + 1 : Q;
      // A backslash at the end of a line continues it on the next line.
      StringRef T = L.rtrim(" \t");
      if (T.ends_with("\\") && P < E) {
        Text += T.drop_back().str();
        continue;
      }
      Text += L.str();
      break;
    }
    Src->Lines.push_back({std::move(Text), SMLoc::getFromPointer(LineStart)});
  }
  Sources.push_back(std::move(Src));
  return false;
}

std::string NasmPreprocessor::findIncludeFile(StringRef Name,
                                              bool Angle) const {
  SmallVector<std::string, 8> Candidates;
  if (!Angle)
    Candidates.push_back(Name.str());
  for (const std::string &Dir : SM.getIncludeDirs()) {
    // NASM include paths are prefixes; accept them with or without a slash.
    if (!Dir.empty() && (Dir.back() == '/' || Dir.back() == '\\'))
      Candidates.push_back(Dir + Name.str());
    else {
      SmallString<256> P(Dir);
      sys::path::append(P, Name);
      Candidates.push_back(std::string(P));
    }
  }
  // Fall back to the directory of the including file.
  for (auto It = Sources.rbegin(); It != Sources.rend(); ++It) {
    if ((*It)->IsRep)
      continue;
    SmallString<256> P(sys::path::parent_path((*It)->FileName));
    sys::path::append(P, Name);
    Candidates.push_back(std::string(P));
    break;
  }
  if (Angle)
    Candidates.push_back(Name.str());
  for (const std::string &C : Candidates)
    if (sys::fs::is_regular_file(C))
      return C;
  return std::string();
}

bool NasmPreprocessor::includeFile(StringRef Name, bool Angle) {
  std::string C = findIncludeFile(Name, Angle);
  if (!C.empty()) {
    if (auto BufOrErr = MemoryBuffer::getFile(C, /*IsText=*/true)) {
      unsigned ID = SM.AddNewSourceBuffer(std::move(*BufOrErr), CurLoc);
      if (!is_contained(IncludedFiles, C))
        IncludedFiles.push_back(C);
      return loadFile(ID, C);
    }
  }
  error("unable to open include file `" + Name + "'");
  return true;
}

bool NasmPreprocessor::nextLine(Line &L) {
  while (!Sources.empty()) {
    Source &S = *Sources.back();
    if (S.Pos < S.Lines.size()) {
      L = S.Lines[S.Pos++];
      return true;
    }
    if (S.IsRep && S.RepLeft > 1) {
      --S.RepLeft;
      S.Pos = 0;
      continue;
    }
    Sources.pop_back();
  }
  return false;
}

//===----------------------------------------------------------------------===//
// Single-line macros
//===----------------------------------------------------------------------===//

const NasmPreprocessor::SLMacro *
NasmPreprocessor::findMacro(StringRef NameRef, int NArgs,
                            const std::vector<const SLMacro *> &Active) const {
  std::string Name = canonicalName(resolveAlias(NameRef));
  auto Pick = [&](const std::vector<SLMacro> &Defs,
                  bool CaseInsensitiveOnly) -> const SLMacro * {
    for (const SLMacro &M : Defs) {
      if (CaseInsensitiveOnly && !M.CaseInsensitive)
        continue;
      if (M.NParams == NArgs && !M.Greedy && !is_contained(Active, &M))
        return &M;
    }
    // A greedy macro takes any number of arguments from one less than its
    // parameter count up.
    for (const SLMacro &M : Defs) {
      if (CaseInsensitiveOnly && !M.CaseInsensitive)
        continue;
      if (M.Greedy && NArgs >= M.NParams - 1 && NArgs >= 0 &&
          !is_contained(Active, &M))
        return &M;
    }
    return nullptr;
  };
  auto It = Macros.find(Name);
  if (It != Macros.end())
    if (const SLMacro *M = Pick(It->second, false))
      return M;
  auto IIt = IMacros.find(StringRef(Name).lower());
  if (IIt != IMacros.end())
    if (const SLMacro *M = Pick(IIt->second, true))
      return M;
  return nullptr;
}

std::string NasmPreprocessor::resolveAlias(StringRef NameRef) const {
  std::string Name = NameRef.str();
  if (!AliasesEnabled)
    return Name;
  for (unsigned I = 0; I < 32; ++I) {
    auto It = Aliases.find(Name);
    if (It == Aliases.end()) {
      It = IAliases.find(StringRef(Name).lower());
      if (It == IAliases.end())
        break;
    }
    Name = It->second;
  }
  return Name;
}

bool NasmPreprocessor::isAlias(StringRef Name) const {
  return Aliases.count(Name) || IAliases.count(Name.lower());
}

bool NasmPreprocessor::isDefined(StringRef NameRef) const {
  if (isFunction(NameRef))
    return true;
  std::string Name = canonicalName(resolveAlias(NameRef));
  if (Name == "__FILE__" || Name == "__LINE__")
    return true;
  auto It = Macros.find(Name);
  if (It != Macros.end() && !It->second.empty())
    return true;
  auto IIt = IMacros.find(StringRef(Name).lower());
  return IIt != IMacros.end() && !IIt->second.empty();
}

void NasmPreprocessor::addMacro(StringRef NameRef, SLMacro M) {
  std::string Name = canonicalName(resolveAlias(NameRef));
  auto Replace = [&](std::vector<SLMacro> &Defs) {
    llvm::erase_if(Defs,
                   [&](const SLMacro &D) { return D.NParams == M.NParams; });
  };
  // A case-sensitive definition only shadows the matching spelling of an
  // insensitive macro, which stays available for the other spellings. An
  // insensitive definition replaces the same-arity ones in every spelling.
  if (M.CaseInsensitive) {
    for (auto &E : Macros)
      if (E.getKey().equals_insensitive(Name))
        Replace(E.second);
    std::vector<SLMacro> &Defs = IMacros[StringRef(Name).lower()];
    Replace(Defs);
    Defs.push_back(std::move(M));
  } else {
    std::vector<SLMacro> &Defs = Macros[Name];
    Replace(Defs);
    Defs.push_back(std::move(M));
  }
}

void NasmPreprocessor::removeMacro(StringRef NameRef) {
  std::string Name = canonicalName(resolveAlias(NameRef));
  Macros.erase(Name);
  auto IIt = IMacros.find(StringRef(Name).lower());
  if (IIt != IMacros.end())
    IIt->second.clear();
}

void NasmPreprocessor::define(StringRef Name, StringRef Value) {
  SLMacro M;
  M.Body = trim(tokenize(Value));
  addMacro(Name, std::move(M));
}

void NasmPreprocessor::defineFromCommandLine(StringRef Def) {
  auto [Name, Value] = Def.split('=');
  define(Name.trim(), Value);
}

void NasmPreprocessor::undefineFromCommandLine(StringRef Name) {
  removeMacro(Name.trim());
}

bool NasmPreprocessor::paste(std::vector<Token> &Toks) {
  bool Changed = false;
  for (size_t I = 0; I < Toks.size(); ++I) {
    if (Toks[I].Kind != TK_Percent || Toks[I].Text != "%+")
      continue;
    size_t P = I, Q = I + 1;
    while (P > 0 && Toks[P - 1].Kind == TK_Space)
      --P;
    while (Q < Toks.size() && Toks[Q].Kind == TK_Space)
      ++Q;
    if (P == 0 || Q == Toks.size()) {
      // Nothing to paste on one side: drop the operator.
      Toks.erase(Toks.begin() + P, Toks.begin() + Q);
      I = P;
      Changed = true;
      continue;
    }
    std::string Merged = Toks[P - 1].Text + Toks[Q].Text;
    std::vector<Token> New = tokenize(Merged);
    Toks.erase(Toks.begin() + P - 1, Toks.begin() + Q + 1);
    Toks.insert(Toks.begin() + P - 1, New.begin(), New.end());
    I = P - 1;
    Changed = true;
  }
  return Changed;
}

// An expansion ending in a macro name can call it with the argument list
// that follows: "%define A B" then "A(1)" invokes "B(1)". If Body ends in an
// identifier and In[Last+1...] starts with a balanced "(...)", that list is
// appended to Body. Returns the index of the last token of In consumed.
static size_t appendTrailingCall(std::vector<Token> &Body,
                                 const std::vector<Token> &In, size_t Last) {
  size_t L = Body.size();
  while (L > 0 && Body[L - 1].Kind == NasmPreprocessor::TK_Space)
    --L;
  size_t J = Last + 1;
  while (J < In.size() && In[J].Kind == NasmPreprocessor::TK_Space)
    ++J;
  if (L == 0 || Body[L - 1].Kind != NasmPreprocessor::TK_Ident ||
      J >= In.size() || In[J].Kind != NasmPreprocessor::TK_Op ||
      In[J].Text != "(")
    return Last;
  int Depth = 0;
  for (size_t K = J; K < In.size(); ++K) {
    if (In[K].Kind != NasmPreprocessor::TK_Op)
      continue;
    if (In[K].Text == "(") {
      ++Depth;
    } else if (In[K].Text == ")" && --Depth == 0) {
      Body.insert(Body.end(), In.begin() + Last + 1, In.begin() + K + 1);
      return K;
    }
  }
  return Last;
}

bool NasmPreprocessor::expand(const std::vector<Token> &In,
                              std::vector<Token> &Out,
                              std::vector<const SLMacro *> &Active) {
  if (++ExpansionDepth > MaxExpansionDepth) {
    --ExpansionDepth;
    error("macro expansion nested too deeply");
    return true;
  }
  for (size_t I = 0; I < In.size(); ++I) {
    const Token &T = In[I];
    if (T.Kind == TK_Percent) {
      std::string L = StringRef(T.Text).lower();
      // Preprocessor function: "%name(args)".
      if (I + 1 < In.size() && In[I + 1].Kind == TK_Op &&
          In[I + 1].Text == "(" && isFunction(L)) {
        size_t K = findClose(In, I + 1, "(", ")");
        if (K == In.size()) {
          error("`" + T.Text + "': expected `)'");
          --ExpansionDepth;
          return true;
        }
        std::vector<Token> Inner(In.begin() + I + 2, In.begin() + K);
        if (expandFunction(L, Inner, Out, Active)) {
          --ExpansionDepth;
          return true;
        }
        I = K;
        continue;
      }
      // "%[...]": expand the contents, then join them with the adjacent
      // tokens, as in Foo%[__BITS__].
      if (T.Text == "%[") {
        size_t K = findClose(In, I, "[", "]");
        if (K == In.size()) {
          error("`%[': expected `]'");
          --ExpansionDepth;
          return true;
        }
        std::vector<Token> Inner(In.begin() + I + 1, In.begin() + K), E;
        if (expand(Inner, E, Active)) {
          --ExpansionDepth;
          return true;
        }
        std::string Text = join(trim(E));
        auto Joins = [](const Token &X) {
          return X.Kind == TK_Ident || X.Kind == TK_Number;
        };
        std::string Before;
        if (!Out.empty() && Joins(Out.back())) {
          Before = Out.back().Text;
          Out.pop_back();
        }
        std::string After;
        if (K + 1 < In.size() && Joins(In[K + 1]))
          After = In[++K].Text;
        std::vector<Token> Merged = tokenize(Before + Text + After), R;
        if (expand(Merged, R, Active)) {
          --ExpansionDepth;
          return true;
        }
        Out.insert(Out.end(), R.begin(), R.end());
        I = K;
        continue;
      }
      // "%!NAME" or "%!'NAME'": the value of an environment variable.
      if (T.Text == "%!" && I + 1 < In.size() &&
          (In[I + 1].Kind == TK_Ident || In[I + 1].Kind == TK_String)) {
        std::string Name = In[I + 1].Text, E;
        if (In[I + 1].Kind == TK_String)
          nasm::unquoteString(In[I + 1].Text, Name, E);
        if (const char *V = std::getenv(Name.c_str())) {
          std::vector<Token> VT = tokenize(V);
          Out.insert(Out.end(), VT.begin(), VT.end());
        } else {
          warning("environment variable `" + Name + "' does not exist");
        }
        ++I;
        continue;
      }
    }
    if (T.Kind != TK_Ident) {
      Out.push_back(T);
      continue;
    }
    std::string Name = canonicalName(T.Text);
    if (Name == "__LINE__") {
      Out.push_back(
          {TK_Number, std::to_string(SM.getLineAndColumn(CurLoc).first)});
      continue;
    }
    if (Name == "__FILE__") {
      unsigned Buf = SM.FindBufferContainingLoc(CurLoc);
      StringRef File =
          Buf ? SM.getMemoryBuffer(Buf)->getBufferIdentifier() : StringRef();
      Out.push_back({TK_String, quoteString(File)});
      continue;
    }
    // Function-like invocation.
    size_t J = I + 1;
    while (J < In.size() && In[J].Kind == TK_Space)
      ++J;
    if (J < In.size() && In[J].Kind == TK_Op && In[J].Text == "(") {
      int Depth = 0;
      size_t K = J;
      for (; K < In.size(); ++K) {
        if (In[K].Kind != TK_Op)
          continue;
        if (In[K].Text == "(")
          ++Depth;
        else if (In[K].Text == ")" && --Depth == 0)
          break;
      }
      if (K < In.size()) {
        std::vector<Token> Inner(In.begin() + J + 1, In.begin() + K);
        std::vector<std::vector<Token>> Args;
        if (!trim(Inner).empty())
          Args = splitArgs(Inner, /*StripBraces=*/false);
        const SLMacro *M = findMacro(T.Text, Args.size(), Active);
        // "F()" also calls a one-parameter macro with an empty argument.
        if (!M && Args.empty() && (M = findMacro(T.Text, 1, Active)))
          Args.emplace_back();
        if (M) {
          if (substituteArgs(*M, Args, Active)) {
            --ExpansionDepth;
            return true;
          }
          std::vector<Token> Body;
          for (const Token &B : M->Body) {
            auto PIt =
                B.Kind == TK_Ident ? find(M->Params, B.Text) : M->Params.end();
            if (PIt != M->Params.end()) {
              const auto &A = Args[PIt - M->Params.begin()];
              Body.insert(Body.end(), A.begin(), A.end());
            } else {
              Body.push_back(B);
            }
          }
          paste(Body);
          size_t Next = appendTrailingCall(Body, In, K);
          Active.push_back(M);
          bool Err = expand(Body, Out, Active);
          Active.pop_back();
          if (Err) {
            --ExpansionDepth;
            return true;
          }
          I = Next;
          continue;
        }
      }
    }
    if (const SLMacro *M = findMacro(T.Text, -1, Active)) {
      std::vector<Token> Body = M->Body;
      paste(Body);
      size_t Next = appendTrailingCall(Body, In, I);
      Active.push_back(M);
      bool Err = expand(Body, Out, Active);
      Active.pop_back();
      if (Err) {
        --ExpansionDepth;
        return true;
      }
      I = Next;
      continue;
    }
    Out.push_back(T);
  }
  --ExpansionDepth;
  return false;
}

bool NasmPreprocessor::substituteArgs(const SLMacro &M,
                                      std::vector<std::vector<Token>> &Args,
                                      std::vector<const SLMacro *> &Active) {
  // A greedy last parameter takes the remaining arguments, commas included.
  if (M.Greedy) {
    size_t Last = M.NParams - 1;
    if (Args.size() <= Last) {
      Args.resize(Last + 1);
    } else {
      for (size_t I = Last + 1; I < Args.size(); ++I) {
        Args[Last].push_back({TK_Op, ","});
        Args[Last].insert(Args[Last].end(), Args[I].begin(), Args[I].end());
      }
      Args.resize(Last + 1);
    }
  }
  for (size_t I = 0; I < Args.size(); ++I) {
    unsigned F = I < M.PFlags.size() ? M.PFlags[I] : 0;
    std::vector<Token> A = F & PF_NoStrip ? Args[I] : stripBraces(Args[I]);
    // Arguments are expanded before substitution so that pasting sees their
    // final spelling.
    std::vector<Token> E;
    if (expand(A, E, Active))
      return true;
    if (F & PF_Eval) {
      int64_t V;
      if (evaluate(E, V))
        return true;
      E.clear();
      char R = I < M.PRadix.size() ? M.PRadix[I] : 0;
      bool Unsigned = F & PF_Unsigned;
      if (!R) {
        if (Unsigned)
          E.push_back({TK_Number, std::to_string(uint64_t(V))});
        else
          emitNumber(E, V);
      } else {
        unsigned Base = StringSwitch<unsigned>(StringRef(&R, 1).lower())
                            .Cases({"b", "y"}, 2)
                            .Cases({"o", "q"}, 8)
                            .Cases({"d", "t"}, 10)
                            .Default(16);
        bool Neg = !Unsigned && V < 0;
        uint64_t U = Neg ? 0 - uint64_t(V) : uint64_t(V);
        std::string Digits = formatUnsigned(U, Base);
        if (R == 'X')
          Digits = StringRef(Digits).upper();
        if (Neg)
          E.push_back({TK_Op, "-"});
        E.push_back({TK_Number, std::string("0") + R + Digits});
      }
    } else if (F & (PF_Str | PF_StrCond)) {
      std::vector<Token> X = F & PF_NoStrip ? E : trim(E);
      if (!(F & PF_StrCond) || X.size() != 1 || X[0].Kind != TK_String)
        X = {{TK_String, quoteString(join(X))}};
      E = std::move(X);
    }
    Args[I] = std::move(E);
  }
  return false;
}

/// Resolve "%,": a comma unless only whitespace follows it, up to the end
/// or the next "%,".
static void resolveCondComma(std::vector<Token> &Toks, bool TopOnly = false) {
  int Depth = 0;
  for (size_t I = 0; I < Toks.size(); ++I) {
    // A "%," inside the parentheses of a call belongs to that call.
    if (Toks[I].Kind == NasmPreprocessor::TK_Op) {
      if (Toks[I].Text == "(")
        ++Depth;
      else if (Toks[I].Text == ")")
        --Depth;
    }
    if ((TopOnly && Depth != 0) ||
        Toks[I].Kind != NasmPreprocessor::TK_Percent || Toks[I].Text != "%,")
      continue;
    size_t J = I + 1;
    while (J < Toks.size() && Toks[J].Kind == NasmPreprocessor::TK_Space)
      ++J;
    bool Empty = J == Toks.size() ||
                 (Toks[J].Kind == NasmPreprocessor::TK_Percent &&
                  Toks[J].Text == "%,") ||
                 (Toks[J].Kind == NasmPreprocessor::TK_Op &&
                  (Toks[J].Text == ")" || Toks[J].Text == ","));
    if (Empty) {
      Toks.erase(Toks.begin() + I);
      --I;
    } else {
      Toks[I] = {NasmPreprocessor::TK_Op, ","};
    }
  }
}

bool NasmPreprocessor::expandLine(std::vector<Token> &Toks) {
  for (unsigned Iter = 0; Iter < 16; ++Iter) {
    std::vector<Token> Out;
    std::vector<const SLMacro *> Active;
    if (expand(Toks, Out, Active))
      return true;
    bool Pasted = paste(Out);
    Toks = std::move(Out);
    if (!Pasted)
      break;
  }
  resolveCondComma(Toks);
  return false;
}

//===----------------------------------------------------------------------===//
// Expressions
//===----------------------------------------------------------------------===//

namespace {
class PPExprParser {
  std::vector<const Token *> Toks;
  size_t Pos = 0;
  std::string &Err;
  const StringMap<int64_t> *Equs;

public:
  PPExprParser(const std::vector<Token> &In, std::string &Err,
               const StringMap<int64_t> *Equs = nullptr)
      : Err(Err), Equs(Equs) {
    for (const Token &T : In)
      if (T.Kind != NasmPreprocessor::TK_Space)
        Toks.push_back(&T);
  }

  bool atEnd() const { return Pos == Toks.size(); }
  bool isOp(StringRef Op) const {
    return Pos < Toks.size() && Toks[Pos]->Kind == NasmPreprocessor::TK_Op &&
           Toks[Pos]->Text == Op;
  }
  bool fail(const Twine &Msg) {
    if (Err.empty())
      Err = Msg.str();
    return true;
  }

  bool parse(int64_t &V) {
    if (parseTernary(V))
      return true;
    if (!atEnd())
      return fail("unexpected `" + Toks[Pos]->Text + "' in expression");
    return false;
  }

  bool parseTernary(int64_t &V) {
    if (parseBinary(0, V))
      return true;
    if (!isOp("?"))
      return false;
    ++Pos;
    int64_t A, B;
    if (parseTernary(A))
      return true;
    if (!isOp(":"))
      return fail("expected `:' in conditional expression");
    ++Pos;
    if (parseTernary(B))
      return true;
    V = V ? A : B;
    return false;
  }

  static int precedence(StringRef Op) {
    return StringSwitch<int>(Op)
        .Case("||", 1)
        .Case("^^", 2)
        .Case("&&", 3)
        .Cases({"=", "==", "!=", "<>", "<", "<=", ">", ">=", "<=>"}, 4)
        .Case("|", 5)
        .Case("^", 6)
        .Case("&", 7)
        .Cases({"<<", ">>", "<<<", ">>>"}, 8)
        .Cases({"+", "-"}, 9)
        .Cases({"*", "/", "//", "%", "%%"}, 10)
        .Default(0);
  }

  bool parseBinary(int MinPrec, int64_t &L) {
    if (parseUnary(L))
      return true;
    while (Pos < Toks.size() && Toks[Pos]->Kind == NasmPreprocessor::TK_Op) {
      StringRef Op = Toks[Pos]->Text;
      int Prec = precedence(Op);
      if (Prec == 0 || Prec <= MinPrec)
        break;
      ++Pos;
      int64_t R;
      if (parseBinary(Prec, R))
        return true;
      uint64_t UL = L, UR = R;
      if (Op == "||")
        L = (L || R);
      else if (Op == "^^")
        L = (!L != !R);
      else if (Op == "&&")
        L = (L && R);
      else if (Op == "=" || Op == "==")
        L = L == R;
      else if (Op == "!=" || Op == "<>")
        L = L != R;
      else if (Op == "<")
        L = L < R;
      else if (Op == "<=")
        L = L <= R;
      else if (Op == ">")
        L = L > R;
      else if (Op == ">=")
        L = L >= R;
      else if (Op == "<=>")
        L = L < R ? -1 : (L > R ? 1 : 0);
      else if (Op == "|")
        L = L | R;
      else if (Op == "^")
        L = L ^ R;
      else if (Op == "&")
        L = L & R;
      else if (Op == "<<" || Op == "<<<")
        L = UR >= 64 ? 0 : int64_t(UL << UR);
      else if (Op == ">>")
        L = UR >= 64 ? 0 : int64_t(UL >> UR);
      else if (Op == ">>>")
        L = UR >= 64 ? (L < 0 ? -1 : 0) : (L >> R);
      else if (Op == "+")
        L = int64_t(UL + UR);
      else if (Op == "-")
        L = int64_t(UL - UR);
      else if (Op == "*")
        L = int64_t(UL * UR);
      else {
        if (R == 0)
          return fail("division by zero");
        if (Op == "/")
          L = int64_t(UL / UR);
        else if (Op == "//")
          L = (L == INT64_MIN && R == -1) ? L : L / R;
        else if (Op == "%")
          L = int64_t(UL % UR);
        else
          L = (R == -1) ? 0 : L % R;
      }
    }
    return false;
  }

  bool parseUnary(int64_t &V) {
    if (atEnd())
      return fail("expression expected");
    const Token &T = *Toks[Pos];
    if (T.Kind == NasmPreprocessor::TK_Op) {
      if (T.Text == "-" || T.Text == "+" || T.Text == "~" || T.Text == "!") {
        ++Pos;
        if (parseUnary(V))
          return true;
        if (T.Text == "-")
          V = int64_t(0 - uint64_t(V));
        else if (T.Text == "~")
          V = ~V;
        else if (T.Text == "!")
          V = !V;
        return false;
      }
      if (T.Text == "(") {
        ++Pos;
        if (parseTernary(V))
          return true;
        if (!isOp(")"))
          return fail("expected `)'");
        ++Pos;
        return false;
      }
      return fail("unexpected `" + T.Text + "' in expression");
    }
    ++Pos;
    if (T.Kind == NasmPreprocessor::TK_Number) {
      APInt Val;
      if (nasm::parseInteger(T.Text, Val))
        return fail("invalid numeric constant `" + T.Text + "'");
      V = Val.getSExtValue();
      return false;
    }
    if (T.Kind == NasmPreprocessor::TK_String) {
      std::string S, E;
      if (nasm::unquoteString(T.Text, S, E))
        return fail(E);
      V = nasm::charConstantValue(S);
      return false;
    }
    if (T.Kind == NasmPreprocessor::TK_Ident) {
      if (Equs) {
        auto It = Equs->find(T.Text);
        if (It != Equs->end()) {
          V = It->second;
          return false;
        }
      }
      return fail("symbol `" + T.Text + "' is not a preprocessor constant");
    }
    return fail("unexpected `" + T.Text + "' in expression");
  }
};
} // namespace

bool NasmPreprocessor::evaluate(const std::vector<Token> &Toks,
                                int64_t &Value) {
  std::string Err;
  PPExprParser P(Toks, Err, &EquValues);
  if (P.parse(Value)) {
    error(Err);
    return true;
  }
  return false;
}

void NasmPreprocessor::recordEqu(const std::vector<Token> &LineToks) {
  // "NAME equ EXPR" or "NAME: equ EXPR" with a constant EXPR.
  std::vector<Token> Toks;
  for (const Token &T : LineToks)
    if (T.Kind != TK_Space)
      Toks.push_back(T);
  if (Toks.size() < 3 || Toks[0].Kind != TK_Ident)
    return;
  size_t I = 1;
  if (Toks[I].Kind == TK_Op && Toks[I].Text == ":")
    ++I;
  if (I >= Toks.size() || Toks[I].Kind != TK_Ident ||
      !StringRef(Toks[I].Text).equals_insensitive("equ"))
    return;
  std::vector<Token> Expr(Toks.begin() + I + 1, Toks.end());
  std::string Err;
  PPExprParser P(Expr, Err, &EquValues);
  int64_t V;
  if (!P.parse(V))
    EquValues[Toks[0].Text] = V;
}

static std::vector<std::string> significant(const std::vector<Token> &Toks) {
  std::vector<std::string> R;
  for (const Token &T : Toks)
    if (T.Kind != NasmPreprocessor::TK_Space)
      R.push_back(T.Text);
  return R;
}

/// Get a single string operand (after expansion), unquoted.
static bool getStringArg(const std::vector<Token> &Arg, std::string &Out) {
  std::vector<std::string> Sig = significant(Arg);
  if (Sig.size() != 1 || Sig[0].empty() ||
      (Sig[0][0] != '\'' && Sig[0][0] != '"' && Sig[0][0] != '`'))
    return true;
  std::string Err;
  return nasm::unquoteString(Sig[0], Out, Err);
}

bool NasmPreprocessor::evaluateCondition(StringRef Kind,
                                         std::vector<Token> Args, bool &Res) {
  Args = trim(Args);
  if (Kind == "def") {
    for (const Token &T : Args) {
      if (T.Kind == TK_Space || (T.Kind == TK_Op && T.Text == ","))
        continue;
      if (T.Kind != TK_Ident && T.Kind != TK_Percent) {
        error("`%ifdef' expects macro identifiers");
        return true;
      }
      if (isDefined(T.Text)) {
        Res = true;
        return false;
      }
    }
    Res = false;
    return false;
  }
  if (Kind == "env") {
    std::string Name = join(Args);
    if (!Args.empty() && Args[0].Kind == TK_String) {
      std::string E;
      nasm::unquoteString(Args[0].Text, Name, E);
    }
    Res = std::getenv(Name.c_str()) != nullptr;
    return false;
  }
  if (Kind == "defalias") {
    Res = false;
    for (const Token &T : Args)
      if ((T.Kind == TK_Ident || T.Kind == TK_Percent) && isAlias(T.Text))
        Res = true;
    return false;
  }
  if (Kind == "directive") {
    // A quoted name is not expanded either way.
    std::string Name = join(Args), E;
    if (Args.size() == 1 && Args[0].Kind == TK_String)
      nasm::unquoteString(Args[0].Text, Name, E);
    Res = isDirective(Name);
    return false;
  }
  // No standard macro packages are provided.
  if (Kind == "macro" || Kind == "ctx" || Kind == "usable" || Kind == "using") {
    Res = false;
    return false;
  }
  if (expandLine(Args))
    return true;
  Args = trim(Args);
  std::vector<std::string> Sig = significant(Args);
  if (Kind == "") {
    int64_t V;
    if (evaluate(Args, V))
      return true;
    Res = V != 0;
  } else if (Kind == "idn" || Kind == "idni") {
    auto Parts = splitArgs(Args, /*StripBraces=*/false);
    if (Parts.size() != 2) {
      error("`%ifidn' expects two comma-separated arguments");
      return true;
    }
    // Strings compare by contents, whatever their quotes.
    auto Spell = [](const std::vector<Token> &Toks) {
      std::vector<std::string> R;
      for (const Token &T : Toks) {
        if (T.Kind == TK_Space)
          continue;
        std::string S, E;
        if (T.Kind == TK_String && !nasm::unquoteString(T.Text, S, E))
          R.push_back("\x01" + S);
        else
          R.push_back(T.Text);
      }
      return R;
    };
    std::vector<std::string> A = Spell(Parts[0]), B = Spell(Parts[1]);
    if (Kind == "idni") {
      for (auto &S : A)
        S = StringRef(S).lower();
      for (auto &S : B)
        S = StringRef(S).lower();
    }
    Res = A == B;
  } else if (Kind == "id") {
    Res = !Args.empty() && Args[0].Kind == TK_Ident;
  } else if (Kind == "num") {
    // Leading signs are part of a number ("%ifnum -1").
    size_t I = 0;
    while (I < Args.size() && (Args[I].Kind == TK_Space ||
                               (Args[I].Kind == TK_Op &&
                                (Args[I].Text == "-" || Args[I].Text == "+"))))
      ++I;
    // Floating-point constants are not numbers here.
    bool IsFloat = false;
    if (I < Args.size() && Args[I].Kind == TK_Number)
      nasm::scanNumber(Args[I].Text.c_str(), IsFloat);
    Res = I < Args.size() && Args[I].Kind == TK_Number && !IsFloat;
  } else if (Kind == "str") {
    Res = !Args.empty() && Args[0].Kind == TK_String;
  } else if (Kind == "token") {
    Res = Sig.size() == 1;
  } else if (Kind == "empty") {
    Res = Sig.empty();
  } else if (Kind == "file") {
    std::string S;
    if (getStringArg(Args, S)) {
      error("`%iffile' expects a quoted file name");
      return true;
    }
    Res = sys::fs::exists(S) && !sys::fs::is_directory(S);
  } else {
    error("unknown conditional `%if" + Kind + "'");
    return true;
  }
  return false;
}

//===----------------------------------------------------------------------===//
// Preprocessor functions
//===----------------------------------------------------------------------===//

static const char *const FunctionNames[] = {
    "abs",  "b2hs",   "chr",    "cond",       "count",    "depend", "env",
    "eval", "find",   "findi",  "hex",        "hs2b",     "limit",  "map",
    "null", "num",    "ord",    "pathsearch", "realpath", "sel",    "selbits",
    "str",  "strcat", "strlen", "substr",     "tok"};

bool NasmPreprocessor::isFunction(StringRef NameRef) const {
  std::string L = NameRef.lower();
  StringRef N(L);
  if (!N.consume_front("%"))
    return false;
  if (is_contained(FunctionNames, N))
    return true;
  if (!N.consume_front("is"))
    return false;
  return isCondKind(N) || (N.starts_with("n") && isCondKind(N.drop_front()));
}

unsigned NasmPreprocessor::currentBits() const {
  std::vector<const SLMacro *> None;
  unsigned Bits = 16;
  if (const SLMacro *M = findMacro("__BITS__", -1, None))
    StringRef(join(M->Body)).trim().getAsInteger(10, Bits);
  return Bits;
}

bool NasmPreprocessor::isDirective(StringRef NameRef) const {
  std::string L = NameRef.trim().lower();
  StringRef N(L);
  if (N.consume_front("%")) {
    StringRef K = N;
    if (K.consume_front("if") || K.consume_front("elif"))
      return isCondKind(K) ||
             (K.starts_with("n") && isCondKind(K.drop_front()));
    static const char *const PP[] = {
        "define",     "idefine",    "xdefine",     "ixdefine", "undef",
        "assign",     "iassign",    "defstr",      "idefstr",  "deftok",
        "ideftok",    "strlen",     "istrlen",     "strcat",   "istrcat",
        "substr",     "isubstr",    "include",     "require",  "rep",
        "endrep",     "exitrep",    "error",       "fatal",    "warning",
        "note",       "clear",      "line",        "pragma",   "use",
        "depend",     "pathsearch", "ipathsearch", "defalias", "idefalias",
        "undefalias", "aliases",    "null",        "else",     "endif"};
    return is_contained(PP, N);
  }
  // Assembler directives and pseudo-instructions; STRUC, ALIGN, TIMES and
  // the like are standard macros or prefixes in NASM and do not count.
  static const char *const Asm[] = {
      "section", "segment", "global",   "extern",   "common",    "static",
      "bits",    "default", "cpu",      "absolute", "sectalign", "warning",
      "list",    "float",   "required", "db",       "dw",        "dd",
      "dq",      "dt",      "do",       "dy",       "dz",        "resb",
      "resw",    "resd",    "resq",     "rest",     "reso",      "resy",
      "resz",    "incbin",  "equ",      "dollarhex"};
  if (is_contained(Asm, N))
    return true;
  // ORG and MAP only exist in the flat binary format.
  std::vector<const SLMacro *> None;
  if (N == "org" || N == "map")
    if (const SLMacro *M = findMacro("__OUTPUT_FORMAT__", -1, None))
      return StringRef(join(M->Body)).trim() == "bin";
  return false;
}

bool NasmPreprocessor::expandFunction(StringRef Name,
                                      const std::vector<Token> &Inner,
                                      std::vector<Token> &Out,
                                      std::vector<const SLMacro *> &Active) {
  StringRef F = Name.drop_front();
  // "%[...]" in the arguments is expanded before they are split, so that
  // %count(%[list]) counts the elements of list.
  std::vector<Token> Raw;
  for (size_t I = 0; I < Inner.size(); ++I) {
    if (Inner[I].Kind != TK_Percent || Inner[I].Text != "%[") {
      Raw.push_back(Inner[I]);
      continue;
    }
    size_t K = findClose(Inner, I, "[", "]");
    std::vector<Token> X(Inner.begin() + I,
                         Inner.begin() + std::min(K + 1, Inner.size())),
        E;
    if (expand(X, E, Active))
      return true;
    Raw.insert(Raw.end(), E.begin(), E.end());
    I = K;
  }
  resolveCondComma(Raw, /*TopOnly=*/true);
  bool NoArgs = trim(Raw).empty();
  std::vector<std::vector<Token>> Args = splitArgs(Raw);
  for (auto &A : Args)
    A = trim(A);

  auto Ex = [&](const std::vector<Token> &A, std::vector<Token> &R) {
    R.clear();
    if (expand(A, R, Active))
      return true;
    R = trim(R);
    return false;
  };
  auto Eval = [&](const std::vector<Token> &A, int64_t &V) {
    std::vector<Token> R;
    return Ex(A, R) || evaluate(R, V);
  };
  // A string argument; an unquoted one stands for its own text.
  auto Str = [&](const std::vector<Token> &A, std::string &S) {
    std::vector<Token> R;
    if (Ex(A, R))
      return true;
    std::string E;
    if (R.size() == 1 && R[0].Kind == TK_String &&
        !nasm::unquoteString(R[0].Text, S, E))
      return false;
    S = join(R);
    return false;
  };
  auto PushStr = [&](StringRef S) {
    Out.push_back({TK_String, quoteString(S)});
  };
  auto Has = [&](size_t I) { return I < Args.size() && !Args[I].empty(); };
  auto Need = [&](size_t N) {
    if (Args.size() >= N && !(N > 0 && NoArgs))
      return false;
    error("`" + Name + "()' expects at least " + Twine(N) + " argument" +
          (N == 1 ? "" : "s"));
    return true;
  };
  auto Slice = [&](StringRef S, int64_t Start, int64_t Len) {
    int64_t Size = S.size();
    int64_t B = std::clamp<int64_t>(Start - 1, 0, Size);
    int64_t E = Len < 0 ? Size + Len + 1 : B + Len;
    E = std::clamp<int64_t>(E, B, Size);
    return S.substr(B, E - B);
  };

  if (F.starts_with("is")) {
    StringRef Kind = F.drop_front(2);
    bool Negate = false;
    if (!isCondKind(Kind)) {
      Negate = true;
      Kind = Kind.drop_front();
    }
    // The whole argument may be braced to hide its commas and parentheses.
    std::vector<Token> A = trim(Raw);
    if (!A.empty() && A[0].Kind == TK_Op && A[0].Text == "{" &&
        findClose(A, 0, "{", "}") == A.size() - 1)
      A = std::vector<Token>(A.begin() + 1, A.end() - 1);
    bool Res = false;
    if (evaluateCondition(Kind, A, Res))
      return true;
    Out.push_back({TK_Number, (Res ^ Negate) ? "1" : "0"});
    return false;
  }
  if (F == "null")
    return false;
  if (F == "count") {
    Out.push_back({TK_Number, std::to_string(Args.size())});
    return false;
  }
  if (F == "abs") {
    int64_t V;
    if (Need(1) || Eval(Args[0], V))
      return true;
    Out.push_back(
        {TK_Number, std::to_string(V < 0 ? 0 - uint64_t(V) : uint64_t(V))});
    return false;
  }
  if (F == "eval" || F == "hex") {
    if (Need(1))
      return true;
    for (size_t I = 0; I < Args.size(); ++I) {
      int64_t V;
      if (Eval(Args[I], V))
        return true;
      if (I)
        Out.push_back({TK_Op, ","});
      if (F == "hex")
        Out.push_back({TK_Number, "0x" + formatUnsigned(V, 16)});
      else
        emitNumber(Out, V);
    }
    return false;
  }
  if (F == "chr") {
    std::string S;
    if (!NoArgs)
      for (auto &A : Args) {
        int64_t V;
        if (Eval(A, V))
          return true;
        S += char(V & 0xff);
      }
    PushStr(S);
    return false;
  }
  if (F == "cond" || F == "sel" || F == "selbits") {
    size_t Idx;
    if (F == "selbits") {
      if (Need(1))
        return true;
      unsigned Bits = currentBits();
      Idx = std::min<size_t>(Bits == 64   ? 2
                             : Bits == 32 ? 1
                                          : 0,
                             Args.size() - 1);
    } else {
      int64_t V;
      if (Need(F == "cond" ? 2 : 1) || Eval(Args[0], V))
        return true;
      if (F == "cond") {
        Idx = V ? 1 : 2;
      } else {
        if (V < 1 || uint64_t(V) >= Args.size()) {
          warning("%sel(" + Twine(V) + ") exceeds the number of arguments");
          return false;
        }
        Idx = V;
      }
    }
    // The arguments not selected are never expanded.
    if (Idx < Args.size()) {
      std::vector<Token> R;
      if (Ex(Args[Idx], R))
        return true;
      Out.insert(Out.end(), R.begin(), R.end());
    }
    return false;
  }
  if (F == "find" || F == "findi") {
    if (Need(1))
      return true;
    auto Spell = [&](const std::vector<Token> &A, std::string &S) {
      if (Str(A, S))
        return true;
      if (F == "findi")
        S = StringRef(S).lower();
      return false;
    };
    std::string Key;
    if (Spell(Args[0], Key))
      return true;
    size_t Found = 0;
    for (size_t I = 1; I < Args.size() && !Found; ++I) {
      std::string S;
      if (Spell(Args[I], S))
        return true;
      if (S == Key)
        Found = I;
    }
    Out.push_back({TK_Number, std::to_string(Found)});
    return false;
  }
  if (F == "env") {
    std::string N;
    if (Need(1) || Str(Args[0], N))
      return true;
    if (const char *V = std::getenv(N.c_str())) {
      PushStr(V);
    } else if (Args.size() > 1) {
      std::vector<Token> Rest = Args[1], R;
      for (size_t I = 2; I < Args.size(); ++I) {
        Rest.push_back({TK_Op, ","});
        Rest.insert(Rest.end(), Args[I].begin(), Args[I].end());
      }
      if (Ex(Rest, R))
        return true;
      Out.insert(Out.end(), R.begin(), R.end());
    } else {
      PushStr("");
    }
    return false;
  }
  if (F == "str") {
    std::vector<Token> R;
    if (Ex(stripBraces(Raw), R))
      return true;
    PushStr(join(R));
    return false;
  }
  if (F == "strcat") {
    // An argument that expands to a list adds each of its elements.
    std::string R;
    if (!NoArgs)
      for (auto &A : Args) {
        std::vector<Token> E;
        if (Ex(A, E))
          return true;
        for (auto &P : splitArgs(E)) {
          P = trim(P);
          std::string S, Err;
          if (P.size() != 1 || P[0].Kind != TK_String ||
              nasm::unquoteString(P[0].Text, S, Err))
            S = join(P);
          R += S;
        }
      }
    PushStr(R);
    return false;
  }
  if (F == "tok") {
    std::string S;
    std::vector<Token> R;
    if (Need(1) || Str(Args[0], S) || Ex(trim(tokenize(S)), R))
      return true;
    Out.insert(Out.end(), R.begin(), R.end());
    return false;
  }
  if (F == "strlen" || F == "depend" || F == "pathsearch" || F == "realpath") {
    std::string S;
    if (Need(1) || Str(Args[0], S))
      return true;
    if (F == "strlen") {
      Out.push_back({TK_Number, std::to_string(S.size())});
    } else if (F == "depend") {
      if (!is_contained(IncludedFiles, S))
        IncludedFiles.push_back(S);
      PushStr(S);
    } else if (F == "pathsearch") {
      std::string P = findIncludeFile(S, /*Angle=*/false);
      PushStr(P.empty() ? S : P);
    } else {
      SmallString<256> P;
      PushStr(sys::fs::real_path(S, P) ? StringRef(S) : StringRef(P));
    }
    return false;
  }
  if (F == "substr" || F == "ord") {
    std::string S;
    int64_t Start = 1, Len = F == "ord" ? 1 : -1;
    if (Need(F == "ord" ? 1 : 2) || Str(Args[0], S) ||
        (Has(1) && Eval(Args[1], Start)) || (Has(2) && Eval(Args[2], Len)))
      return true;
    StringRef Sub = Slice(S, Start, Len);
    if (F == "substr") {
      PushStr(Sub);
      return false;
    }
    for (size_t I = 0; I < Sub.size(); ++I) {
      if (I)
        Out.push_back({TK_Op, ","});
      Out.push_back(
          {TK_Number, std::to_string(static_cast<unsigned char>(Sub[I]))});
    }
    return false;
  }
  if (F == "num") {
    int64_t V, Digits = -1, Base = 10;
    if (Need(1) || Eval(Args[0], V) || (Has(1) && Eval(Args[1], Digits)) ||
        (Has(2) && Eval(Args[2], Base)))
      return true;
    std::string Prefix;
    if (Base < 0) {
      Prefix = StringSwitch<std::string>(std::to_string(Base))
                   .Case("-2", "0b")
                   .Case("-8", "0q")
                   .Case("-10", "0d")
                   .Case("-16", "0x")
                   .Default("");
      if (Prefix.empty()) {
        error("`%num()': invalid base " + Twine(Base));
        return true;
      }
      Base = -Base;
    }
    if (Base < 2 || Base > 64) {
      error("`%num()': invalid base " + Twine(Base));
      return true;
    }
    std::string D = formatUnsigned(V, Base);
    if (Digits > 0) {
      if (D.size() < size_t(Digits))
        D.insert(0, Digits - D.size(), '0');
      else
        D = D.substr(D.size() - Digits);
    }
    PushStr(Prefix + D);
    return false;
  }
  if (F == "b2hs") {
    std::string S, Sep;
    if (Need(1) || Str(Args[0], S) || (Has(1) && Str(Args[1], Sep)))
      return true;
    static const char Hex[] = "0123456789abcdef";
    std::string R;
    for (size_t I = 0; I < S.size(); ++I) {
      if (I)
        R += Sep;
      unsigned char C = S[I];
      R += Hex[C >> 4];
      R += Hex[C & 15];
    }
    PushStr(R);
    return false;
  }
  if (F == "hs2b") {
    std::string R;
    for (auto &A : Args) {
      std::string S;
      if (!A.empty() && Str(A, S))
        return true;
      // A separator, or the end of a string, ends a byte.
      int Nibbles = 0;
      unsigned Byte = 0;
      for (char C : S) {
        if (isHexDigit(C)) {
          Byte = Byte << 4 | hexDigitValue(C);
          if (++Nibbles == 2) {
            R += char(Byte);
            Nibbles = 0;
            Byte = 0;
          }
        } else if (Nibbles) {
          R += char(Byte);
          Nibbles = 0;
          Byte = 0;
        }
      }
      if (Nibbles)
        R += char(Byte);
    }
    PushStr(R);
    return false;
  }
  if (F == "limit") {
    std::string N, Which = "current";
    if (Need(1) || Str(Args[0], N) || (Has(1) && Str(Args[1], Which)))
      return true;
    // NASM's execution limits; the preprocessor does not change them.
    const uint64_t Unlimited = (uint64_t(1) << 62) - 1;
    N = StringRef(N).lower();
    uint64_t Def = StringSwitch<uint64_t>(N)
                       .Cases({"", "unlimited", "passes"}, Unlimited)
                       .Case("stalled-passes", 1000)
                       .Case("macro-levels", 10000)
                       .Case("macro-tokens", 10000000)
                       .Case("mmacros", 100000)
                       .Case("rep", 1000000)
                       .Case("eval", 8192)
                       .Case("lines", 2000000000)
                       .Case("params", 16383)
                       .Default(0);
    uint64_t V = Def;
    if (Def && StringRef(Which).equals_insensitive("maximum"))
      V = N == "params" ? 1073741823 : Unlimited;
    Out.push_back({TK_Number, std::to_string(V)});
    return false;
  }
  if (F == "map") {
    if (Need(1))
      return true;
    // "name[:(fixed args)][:group]".
    const std::vector<Token> &Spec = Args[0];
    if (Spec.empty() || Spec[0].Kind != TK_Ident) {
      error("`%map()' expects a macro name");
      return true;
    }
    std::vector<Token> Fixed;
    bool HasFixed = false;
    int64_t Group = 1;
    size_t P = 1;
    auto SkipSpace = [&] {
      while (P < Spec.size() && Spec[P].Kind == TK_Space)
        ++P;
    };
    auto IsColon = [&] {
      SkipSpace();
      return P < Spec.size() && Spec[P].Kind == TK_Op && Spec[P].Text == ":";
    };
    if (IsColon()) {
      ++P;
      SkipSpace();
      if (P < Spec.size() && Spec[P].Kind == TK_Op && Spec[P].Text == "(") {
        size_t K = findClose(Spec, P, "(", ")");
        if (K == Spec.size()) {
          error("`%map()': expected `)'");
          return true;
        }
        Fixed.assign(Spec.begin() + P + 1, Spec.begin() + K);
        HasFixed = true;
        P = K + 1;
      }
      if (IsColon()) {
        ++P;
        std::vector<Token> G(Spec.begin() + P, Spec.end());
        P = Spec.size();
        if (!trim(G).empty() && Eval(G, Group))
          return true;
        if (Group < 1) {
          error("`%map()': invalid group size");
          return true;
        }
      }
    }
    SkipSpace();
    if (P != Spec.size()) {
      error("`%map()': invalid macro specification");
      return true;
    }
    for (size_t I = 1; I < Args.size(); I += Group) {
      std::vector<Token> Call = {Spec[0], {TK_Op, "("}};
      bool First = true;
      if (HasFixed) {
        Call.insert(Call.end(), Fixed.begin(), Fixed.end());
        First = false;
      }
      for (size_t J = I; J < I + Group && J < Args.size(); ++J) {
        if (!First)
          Call.push_back({TK_Op, ","});
        First = false;
        Call.insert(Call.end(), Args[J].begin(), Args[J].end());
      }
      Call.push_back({TK_Op, ")"});
      std::vector<Token> R;
      if (Ex(Call, R))
        return true;
      if (I > 1)
        Out.push_back({TK_Op, ","});
      Out.insert(Out.end(), R.begin(), R.end());
    }
    return false;
  }
  error("unknown preprocessor function `" + Name + "'");
  return true;
}

//===----------------------------------------------------------------------===//
// Directives
//===----------------------------------------------------------------------===//

bool NasmPreprocessor::parseDefine(std::vector<Token> Args,
                                   bool CaseInsensitive, bool ExpandNow) {
  Args = trim(Args);
  if (Args.empty() ||
      (Args[0].Kind != TK_Ident && Args[0].Kind != TK_Percent)) {
    error("`%define' expects a macro identifier");
    return true;
  }
  SLMacro M;
  M.CaseInsensitive = CaseInsensitive;
  std::string Name = Args[0].Text;
  size_t I = 1;
  if (I < Args.size() && Args[I].Kind == TK_Op && Args[I].Text == "(") {
    size_t K = findClose(Args, I, "(", ")");
    if (K == Args.size()) {
      error("`%define': expected `)'");
      return true;
    }
    // Each parameter: [=|&|&&|!]... NAME [/radix-and-sign] [+]. A name may
    // be empty, and "()" is one unnamed parameter.
    std::vector<Token> List(Args.begin() + I + 1, Args.begin() + K);
    std::vector<std::vector<Token>> Parts = splitArgs(List, false);
    M.NParams = 0;
    for (size_t PI = 0; PI < Parts.size(); ++PI) {
      std::vector<Token> P = trim(Parts[PI]);
      unsigned Flags = 0;
      char Radix = 0;
      size_t J = 0;
      auto Skip = [&] {
        while (J < P.size() && P[J].Kind == TK_Space)
          ++J;
      };
      for (Skip(); J < P.size() && P[J].Kind == TK_Op; Skip()) {
        if (P[J].Text == "=")
          Flags |= PF_Eval;
        else if (P[J].Text == "&")
          Flags |= PF_Str;
        else if (P[J].Text == "&&")
          Flags |= PF_StrCond;
        else if (P[J].Text == "!")
          Flags |= PF_NoStrip;
        else
          break;
        ++J;
      }
      std::string PName;
      if (J < P.size() && P[J].Kind == TK_Ident)
        PName = P[J++].Text;
      Skip();
      if (J < P.size() && P[J].Kind == TK_Op && P[J].Text == "/") {
        ++J;
        if (J >= P.size() || P[J].Kind != TK_Ident) {
          error("`%define': expected a radix or sign after `/'");
          return true;
        }
        for (char C : P[J].Text) {
          char L = C | 0x20;
          if (L == 'u')
            Flags |= PF_Unsigned;
          else if (L == 's')
            Flags &= ~PF_Unsigned;
          else if (StringRef("byoqdthx").contains(L))
            Radix = C;
          else {
            error("`%define': invalid radix or sign `" + P[J].Text + "'");
            return true;
          }
        }
        ++J;
        Skip();
      }
      if (J < P.size() && P[J].Kind == TK_Op && P[J].Text == "+") {
        if (PI + 1 != Parts.size()) {
          error("`%define': only the last parameter can be greedy");
          return true;
        }
        M.Greedy = true;
        ++J;
        Skip();
      }
      if (J != P.size()) {
        error("`%define': parameter identifier expected");
        return true;
      }
      M.Params.push_back(PName);
      M.PFlags.push_back(Flags);
      M.PRadix.push_back(Radix);
      ++M.NParams;
    }
    I = K + 1;
  }
  M.Body = trim(std::vector<Token>(Args.begin() + I, Args.end()));
  if (ExpandNow) {
    // Parameters are substituted at invocation, so hide them from the
    // definition-time expansion behind reserved-looking identifiers.
    const std::string Mark = "..@xdefine@param";
    for (Token &T : M.Body) {
      auto PIt = T.Kind == TK_Ident ? find(M.Params, T.Text) : M.Params.end();
      if (PIt != M.Params.end())
        T.Text = Mark + std::to_string(PIt - M.Params.begin()) + "@";
    }
    if (expandLine(M.Body))
      return true;
    // Put the names back, also inside tokens that "%+" pasted together.
    for (Token &T : M.Body) {
      size_t P;
      while ((P = T.Text.find(Mark)) != std::string::npos) {
        size_t E = T.Text.find('@', P + Mark.size());
        if (E == std::string::npos)
          break;
        unsigned Idx = std::stoul(T.Text.substr(P + Mark.size()));
        T.Text.replace(P, E - P + 1, M.Params[Idx]);
      }
    }
  }
  addMacro(Name, std::move(M));
  return false;
}

bool NasmPreprocessor::handleDirective(const std::vector<Token> &LineToks,
                                       std::string &Out,
                                       std::vector<SMLoc> &LineMap) {
  std::vector<Token> Toks = trim(LineToks);
  std::string Dir = StringRef(Toks[0].Text).lower();
  std::vector<Token> Args(Toks.begin() + 1, Toks.end());
  Args = trim(Args);
  StringRef D(Dir);

  // Conditional assembly is processed even inside inactive blocks.
  StringRef CondKind;
  bool IsIf = false, IsElif = false;
  if (D.starts_with("%if")) {
    IsIf = true;
    CondKind = D.drop_front(3);
  } else if (D.starts_with("%elif")) {
    IsElif = true;
    CondKind = D.drop_front(5);
  }
  if (IsIf || IsElif) {
    bool Negate = false;
    if (!isCondKind(CondKind) && CondKind.starts_with("n") &&
        isCondKind(CondKind.drop_front())) {
      Negate = true;
      CondKind = CondKind.drop_front();
    }
    if (!isCondKind(CondKind)) {
      // An unknown conditional still opens a block for %endif balancing;
      // no branch of it is assembled.
      if (IsIf && isActive())
        error("unknown preprocessor directive `" + Toks[0].Text + "'");
      if (IsIf) {
        Conds.push_back({false, true, false, isActive()});
      } else if (!Conds.empty()) {
        Conds.back().Active = false;
        Conds.back().Done = true;
      }
      return true;
    }
    if (IsIf) {
      if (!isActive()) {
        Conds.push_back({false, true, false, false});
        return true;
      }
      bool Res = false;
      if (evaluateCondition(CondKind, Args, Res))
        Res = false;
      Res ^= Negate;
      Conds.push_back({Res, Res, false, true});
      return true;
    }
    if (Conds.empty()) {
      error("`" + Toks[0].Text + "': no matching `%if'");
      return true;
    }
    CondState &C = Conds.back();
    if (C.SeenElse)
      warning("`%elif' after `%else'");
    if (!C.ParentActive)
      return true;
    if (C.Done) {
      C.Active = false;
      return true;
    }
    bool Res = false;
    if (evaluateCondition(CondKind, Args, Res))
      Res = false;
    Res ^= Negate;
    C.Active = Res;
    C.Done = Res;
    return true;
  }
  if (D == "%else") {
    if (Conds.empty()) {
      error("`%else': no matching `%if'");
      return true;
    }
    CondState &C = Conds.back();
    if (C.SeenElse)
      warning("`%else' after `%else'");
    C.SeenElse = true;
    if (C.ParentActive) {
      C.Active = !C.Done;
      C.Done = true;
    }
    return true;
  }
  if (D == "%endif") {
    if (Conds.empty()) {
      error("`%endif': no matching `%if'");
      return true;
    }
    Conds.pop_back();
    return true;
  }

  if (!isActive())
    return true;

  if (D == "%define" || D == "%idefine" || D == "%xdefine" ||
      D == "%ixdefine") {
    parseDefine(Args, D[1] == 'i', D.contains("xdefine"));
    return true;
  }
  if (D == "%undef") {
    if (Args.empty() ||
        (Args[0].Kind != TK_Ident && Args[0].Kind != TK_Percent))
      error("`%undef' expects a macro identifier");
    else
      removeMacro(Args[0].Text);
    return true;
  }
  if (D == "%defalias" || D == "%idefalias") {
    std::vector<std::string> Sig = significant(Args);
    if (Sig.size() != 2) {
      error("`" + Toks[0].Text + "' expects an alias name and a macro name");
      return true;
    }
    if (D == "%idefalias")
      IAliases[StringRef(Sig[0]).lower()] = Sig[1];
    else
      Aliases[Sig[0]] = Sig[1];
    return true;
  }
  if (D == "%undefalias") {
    std::vector<std::string> Sig = significant(Args);
    if (Sig.size() != 1) {
      error("`%undefalias' expects an alias name");
      return true;
    }
    Aliases.erase(Sig[0]);
    IAliases.erase(StringRef(Sig[0]).lower());
    return true;
  }
  if (D == "%aliases") {
    std::string V = StringRef(join(Args)).trim().lower();
    if (V == "on" || V == "off")
      AliasesEnabled = V == "on";
    else
      error("`%aliases' expects `on' or `off'");
    return true;
  }
  if (D == "%null")
    return true;
  if (D == "%pathsearch" || D == "%ipathsearch" || D == "%depend") {
    bool IsDepend = D == "%depend";
    std::string Name;
    std::vector<Token> Rest = Args;
    if (!IsDepend) {
      if (Args.empty() || Args[0].Kind != TK_Ident) {
        error("`" + Toks[0].Text + "' expects a macro identifier");
        return true;
      }
      Name = Args[0].Text;
      Rest.erase(Rest.begin());
    }
    if (expandLine(Rest))
      return true;
    std::string File;
    std::vector<std::string> Sig = significant(Rest);
    if (getStringArg(Rest, File)) {
      if (Sig.size() != 1) {
        error("`" + Toks[0].Text + "' expects a file name");
        return true;
      }
      File = Sig[0];
    }
    if (IsDepend) {
      if (!is_contained(IncludedFiles, File))
        IncludedFiles.push_back(File);
      return true;
    }
    std::string P = findIncludeFile(File, /*Angle=*/false);
    SLMacro M;
    M.CaseInsensitive = D == "%ipathsearch";
    M.Body.push_back({TK_String, quoteString(P.empty() ? File : P)});
    addMacro(Name, std::move(M));
    return true;
  }
  if (D == "%assign" || D == "%iassign") {
    if (Args.empty() || Args[0].Kind != TK_Ident) {
      error("`%assign' expects a macro identifier");
      return true;
    }
    std::vector<Token> Expr(Args.begin() + 1, Args.end());
    int64_t V;
    if (expandLine(Expr) || evaluate(Expr, V))
      return true;
    SLMacro M;
    M.CaseInsensitive = D == "%iassign";
    M.Body.push_back({TK_Number, std::to_string(V)});
    if (V < 0) {
      M.Body.insert(M.Body.begin(), {TK_Op, "-"});
      M.Body.back().Text = std::to_string(0 - uint64_t(V));
    }
    addMacro(Args[0].Text, std::move(M));
    return true;
  }
  if (D == "%defstr" || D == "%idefstr" || D == "%deftok" || D == "%ideftok" ||
      D == "%strlen" || D == "%istrlen" || D == "%strcat" || D == "%istrcat" ||
      D == "%substr" || D == "%isubstr") {
    if (Args.empty() || Args[0].Kind != TK_Ident) {
      error("`" + Toks[0].Text + "' expects a macro identifier");
      return true;
    }
    std::string Name = Args[0].Text;
    std::vector<Token> Rest =
        trim(std::vector<Token>(Args.begin() + 1, Args.end()));
    if (expandLine(Rest))
      return true;
    SLMacro M;
    M.CaseInsensitive = D[1] == 'i';
    StringRef Op = D.drop_front(M.CaseInsensitive ? 2 : 1);
    if (Op == "defstr") {
      M.Body.push_back({TK_String, quoteString(join(trim(Rest)))});
    } else if (Op == "deftok") {
      std::string S;
      if (getStringArg(Rest, S)) {
        error("`%deftok' requires a string");
        return true;
      }
      M.Body = trim(tokenize(S));
    } else if (Op == "strlen") {
      std::string S;
      if (getStringArg(Rest, S)) {
        error("`%strlen' requires a string");
        return true;
      }
      M.Body.push_back({TK_Number, std::to_string(S.size())});
    } else if (Op == "strcat") {
      std::string R;
      for (auto &A : splitArgs(Rest)) {
        std::string S;
        if (getStringArg(A, S)) {
          error("`%strcat' requires strings");
          return true;
        }
        R += S;
      }
      M.Body.push_back({TK_String, quoteString(R)});
    } else { // substr
      // "%substr NAME STRING START[,LEN]": the string is the first token.
      std::vector<Token> R = trim(Rest);
      std::vector<std::vector<Token>> Parts;
      if (!R.empty()) {
        Parts.push_back({R[0]});
        std::vector<Token> Tail(R.begin() + 1, R.end());
        if (!Tail.empty() && Tail[0].Kind == TK_Op && Tail[0].Text == ",")
          Tail.erase(Tail.begin());
        for (auto &P : splitArgs(trim(Tail)))
          Parts.push_back(P);
      }
      std::string S;
      int64_t Start = 0, Len = 1;
      if (Parts.size() < 2 || Parts.size() > 3 || getStringArg(Parts[0], S) ||
          evaluate(Parts[1], Start) ||
          (Parts.size() == 3 && evaluate(Parts[2], Len))) {
        error("`%substr' expects a string, a start and an optional length");
        return true;
      }
      int64_t Size = S.size();
      // Starts below 1 count as 1 before a positive length is applied.
      int64_t B = std::clamp<int64_t>(Start - 1, 0, Size);
      int64_t E = Len < 0 ? Size + Len + 1 : B + Len;
      E = std::clamp<int64_t>(E, B, Size);
      M.Body.push_back({TK_String, quoteString(S.substr(B, E - B))});
    }
    addMacro(Name, std::move(M));
    return true;
  }
  if (D == "%include" || D == "%require") {
    if (expandLine(Args))
      return true;
    Args = trim(Args);
    std::string File;
    bool Angle = false;
    if (Args.size() == 1 && Args[0].Kind == TK_String) {
      std::string E;
      nasm::unquoteString(Args[0].Text, File, E);
    } else if (!Args.empty() && Args[0].Text == "<" &&
               Args.back().Text == ">") {
      File = join(Args, 1, Args.size() - 1);
      Angle = true;
    } else {
      error("`%include' expects a file name");
      return true;
    }
    if (D == "%require" && is_contained(IncludedFiles, File))
      return true;
    includeFile(File, Angle);
    return true;
  }
  if (D == "%rep") {
    std::vector<Token> Expr = Args;
    int64_t Count = 0;
    if (!Expr.empty() && Expr[0].Kind == TK_Ident &&
        StringRef(Expr[0].Text).equals_insensitive(".nolist"))
      Expr.erase(Expr.begin());
    if (expandLine(Expr) || evaluate(Expr, Count))
      Count = 0;
    if (Sources.empty())
      return true;
    Source &Cur = *Sources.back();
    auto Rep = std::make_unique<Source>();
    Rep->IsRep = true;
    unsigned Depth = 1;
    while (true) {
      if (Cur.Pos >= Cur.Lines.size()) {
        error("expected `%endrep' before end of file");
        return true;
      }
      Line L = Cur.Lines[Cur.Pos++];
      std::vector<Token> LT = trim(tokenize(L.Text));
      if (!LT.empty() && LT[0].Kind == TK_Percent) {
        std::string Name = StringRef(LT[0].Text).lower();
        if (Name == "%rep")
          ++Depth;
        else if (Name == "%endrep" && --Depth == 0)
          break;
      }
      Rep->Lines.push_back(std::move(L));
    }
    if (Count < 0) {
      error("negative `%rep' count");
      return true;
    }
    if (Count == 0 || Rep->Lines.empty())
      return true;
    Rep->RepLeft = Count;
    Rep->CondDepth = Conds.size();
    Rep->FileName = Cur.FileName;
    Sources.push_back(std::move(Rep));
    return true;
  }
  if (D == "%endrep") {
    error("`%endrep': no matching `%rep'");
    return true;
  }
  if (D == "%exitrep") {
    while (!Sources.empty()) {
      bool WasRep = Sources.back()->IsRep;
      size_t Depth = Sources.back()->CondDepth;
      Sources.pop_back();
      if (WasRep) {
        // Leave the conditionals opened inside the %rep body.
        if (Conds.size() > Depth)
          Conds.resize(Depth);
        return true;
      }
    }
    error("`%exitrep' not within `%rep' block");
    return true;
  }
  if (D == "%error" || D == "%fatal" || D == "%warning") {
    if (expandLine(Args))
      return true;
    Args = trim(Args);
    std::string Msg = join(Args);
    if (Args.size() == 1 && Args[0].Kind == TK_String) {
      std::string E;
      nasm::unquoteString(Args[0].Text, Msg, E);
    }
    if (D == "%warning")
      warning(Msg);
    else
      error(Msg);
    if (D == "%fatal")
      Sources.clear();
    return true;
  }
  if (D == "%clear") {
    // "%clear [global|context|all] [define|defalias|alldefine|macro|all]".
    std::vector<std::string> Sig = significant(Args);
    bool Defines = Sig.empty(), Alias = Sig.empty();
    for (const std::string &W : Sig) {
      std::string L = StringRef(W).lower();
      if (L == "define" || L == "alldefine" || L == "all")
        Defines = true;
      if (L == "defalias" || L == "alldefine" || L == "all")
        Alias = true;
    }
    if (!Defines && !Alias && all_of(Sig, [](const std::string &W) {
          std::string L = StringRef(W).lower();
          return L == "global" || L == "context";
        }))
      Defines = Alias = true;
    if (Defines) {
      Macros.clear();
      IMacros.clear();
    }
    if (Alias) {
      Aliases.clear();
      IAliases.clear();
    }
    return true;
  }
  if (D == "%pragma") {
    // Pragmas go to the assembler as "[pragma ...]"; it handles the ones it
    // knows and ignores the others, as NASM does.
    if (isActive()) {
      Out += "[pragma " + StringRef(join(Toks, 1)).trim().str() + "]\n";
      LineMap.push_back(CurLoc);
    }
    return true;
  }
  if (D == "%line" || D == "%use" || D == "%warning" || D == "%note")
    return true;
  if (D == "%macro" || D == "%imacro" || D == "%rmacro" || D == "%irmacro" ||
      D == "%endmacro" || D == "%unmacro" || D == "%push" || D == "%pop" ||
      D == "%repl" || D == "%rotate" || D == "%local" || D == "%arg" ||
      D == "%stacksize") {
    error("`" + Toks[0].Text + "' is not supported yet");
    return true;
  }
  error("unknown preprocessor directive `" + Toks[0].Text + "'");
  return true;
}

void NasmPreprocessor::trackStandardMacros(const std::vector<Token> &LineToks) {
  std::vector<Token> Toks = trim(LineToks);
  // The primitive "[bits 16]" form also changes __BITS__ (but "[section]"
  // leaves __SECT__ alone).
  if (Toks.size() > 2 && Toks.front().Kind == TK_Op &&
      Toks.front().Text == "[" && Toks.back().Kind == TK_Op &&
      Toks.back().Text == "]") {
    std::vector<Token> Inner =
        trim(std::vector<Token>(Toks.begin() + 1, Toks.end() - 1));
    if (!Inner.empty() && Inner[0].Kind == TK_Ident &&
        StringRef(Inner[0].Text).equals_insensitive("bits"))
      define("__BITS__", StringRef(join(Inner, 1)).trim());
    if (!Inner.empty() && Inner[0].Kind == TK_Ident &&
        StringRef(Inner[0].Text).equals_insensitive("dollarhex"))
      DollarHex = !StringRef(join(Inner, 1)).trim().equals_insensitive("off");
    if (!Inner.empty() && Inner[0].Kind == TK_Ident &&
        StringRef(Inner[0].Text).equals_insensitive("default"))
      trackDefault(Inner);
    if (!Inner.empty() && Inner[0].Kind == TK_Ident &&
        StringRef(Inner[0].Text).equals_insensitive("float"))
      trackFloat(Inner);
    return;
  }
  if (Toks.empty() || Toks[0].Kind != TK_Ident)
    return;
  std::string First = StringRef(Toks[0].Text).lower();
  std::string Rest = StringRef(join(Toks, 1)).trim().str();
  if (First == "section" || First == "segment")
    define("__SECT__", "[section " + Rest + "]");
  else if (First == "bits")
    define("__BITS__", Rest);
  else if (First == "use16" || First == "use32" || First == "use64")
    define("__BITS__", StringRef(First).drop_front(3));
  else if (First == "default")
    trackDefault(Toks);
  else if (First == "float")
    trackFloat(Toks);
}

void NasmPreprocessor::trackFloat(const std::vector<Token> &Toks) {
  std::vector<std::string> Sig = significant(Toks);
  for (size_t I = 1; I < Sig.size(); ++I) {
    std::string W = StringRef(Sig[I]).lower();
    if (W == "daz" || W == "nodaz") {
      FloatDaz = W;
    } else if (W == "near" || W == "up" || W == "down" || W == "zero") {
      FloatRound = W;
    } else if (W == "default") {
      FloatDaz = "nodaz";
      FloatRound = "near";
    }
  }
  define("__FLOAT_DAZ__", FloatDaz);
  define("__FLOAT_ROUND__", FloatRound);
  define("__FLOAT__", FloatDaz + "," + FloatRound);
}

void NasmPreprocessor::trackDefault(const std::vector<Token> &Toks) {
  std::vector<std::string> Sig = significant(Toks);
  for (size_t I = 1; I < Sig.size(); ++I) {
    std::string W = StringRef(Sig[I]).lower();
    std::string *Target = &DefRel;
    if ((W == "fs" || W == "gs") && I + 2 < Sig.size() && Sig[I + 1] == ":") {
      Target = W == "fs" ? &DefFS : &DefGS;
      I += 2;
      W = StringRef(Sig[I]).lower();
    }
    if (W == "rel" || W == "abs")
      *Target = W;
    else if (W == "bnd" || W == "nobnd")
      DefBnd = W;
  }
  define("__DEFAULT__",
         DefRel + ",fs:" + DefFS + ",gs:" + DefGS + "," + DefBnd);
}

bool NasmPreprocessor::run(unsigned MainBuffer, std::string &Out,
                           std::vector<SMLoc> &LineMap) {
  StringRef Name = SM.getMemoryBuffer(MainBuffer)->getBufferIdentifier();
  CurLoc =
      SMLoc::getFromPointer(SM.getMemoryBuffer(MainBuffer)->getBufferStart());
  if (loadFile(MainBuffer, Name))
    return true;
  Line L;
  while (nextLine(L)) {
    CurLoc = L.Loc;
    std::vector<Token> Toks = tokenize(L.Text);
    size_t F = 0;
    while (F < Toks.size() && Toks[F].Kind == TK_Space)
      ++F;
    bool FunctionCall = F + 1 < Toks.size() && Toks[F + 1].Kind == TK_Op &&
                        Toks[F + 1].Text == "(" && isFunction(Toks[F].Text);
    if (F < Toks.size() && Toks[F].Kind == TK_Percent &&
        Toks[F].Text.size() > 1 && isAlphaChar(Toks[F].Text[1]) &&
        !FunctionCall) {
      handleDirective(Toks, Out, LineMap);
      continue;
    }
    if (!isActive())
      continue;
    if (expandLine(Toks))
      continue;
    {
      // Macro parameters and macro-local labels outside a macro.
      bool Bad = false;
      for (const Token &T : Toks) {
        StringRef X(T.Text);
        if (T.Kind == TK_Percent &&
            (X.starts_with("%%") ||
             (X.size() > 1 && (isDigitChar(X[1]) || X[1] == '-')))) {
          error("`" + X + "': not in a macro call");
          Bad = true;
          break;
        }
      }
      if (Bad)
        continue;
    }
    trackStandardMacros(Toks);
    recordEqu(Toks);
    if (DollarHex && any_of(Toks, [](const Token &T) {
          return T.Kind == TK_Number && T.Text.size() > 1 && T.Text[0] == '$';
        }))
      warning("$ prefix for hexadecimal is deprecated");
    std::string Text = join(Toks);
    if (StringRef(Text).trim().empty())
      continue;
    Out += Text;
    Out += '\n';
    LineMap.push_back(L.Loc);
  }
  if (!Conds.empty()) {
    error("expected `%endif' before end of file");
    Conds.clear();
  }
  return HadError;
}
