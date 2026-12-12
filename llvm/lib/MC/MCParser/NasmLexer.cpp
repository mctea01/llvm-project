//===- NasmLexer.cpp - NASM dialect support for AsmLexer ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Tokenizer for the NASM dialect. NASM differs from GNU as in comments (';'),
// numeric constants (10h, 17q, 0b101, $0FF, 1_000), strings ('ab' is a string,
// `...` has C escapes), identifiers ('$' escapes a keyword, '?', '#', '@' and
// '~' are identifier characters) and a few operators (//, %%, <<<, >>>).
//
//===----------------------------------------------------------------------===//

#include "NasmSupport.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/MC/MCParser/AsmLexer.h"
#include "llvm/Support/ConvertUTF.h"

using namespace llvm;

static int radixOf(char C) {
  switch (C | 0x20) {
  case 'x':
  case 'h':
    return 16;
  case 'd':
  case 't':
    return 10;
  case 'q':
  case 'o':
    return 8;
  case 'b':
  case 'y':
    return 2;
  default:
    return 0;
  }
}

static int digitValue(char C) {
  if (C >= '0' && C <= '9')
    return C - '0';
  C |= 0x20;
  if (C >= 'a' && C <= 'z')
    return C - 'a' + 10;
  return 99;
}

static bool allDigits(StringRef S, unsigned Radix) {
  if (S.empty())
    return false;
  for (char C : S)
    if (digitValue(C) >= (int)Radix)
      return false;
  return true;
}

static bool isDecDigit(char C) { return C >= '0' && C <= '9'; }

const char *nasm::scanNumber(const char *P, bool &IsFloat) {
  IsFloat = false;
  const char *Start = P;
  if (*P == '$')
    ++P;
  while (isDecDigit(*P) || (*P >= 'a' && *P <= 'z') ||
         (*P >= 'A' && *P <= 'Z') || *P == '_')
    ++P;
  StringRef Run(Start, P - Start);
  bool HexPrefix =
      Run.size() > 1 && Run[0] == '0' &&
      (Run[1] == 'x' || Run[1] == 'X' || Run[1] == 'h' || Run[1] == 'H');
  // Hexadecimal exponent without a fraction: 0x1p0, 0x1p+1, $1p2.
  if (HexPrefix || *Start == '$') {
    StringRef Digits = Run.drop_front(*Start == '$' ? 1 : 2);
    size_t E = Digits.find_first_of("pP");
    auto IsHex = [](StringRef S) {
      return !S.empty() && S.find_if([](char C) {
        return !isHexDigit(C) && C != '_';
      }) == StringRef::npos;
    };
    auto IsDecRun = [](StringRef S) {
      return S.find_if([](char C) { return !isDecDigit(C) && C != '_'; }) ==
             StringRef::npos;
    };
    if (*P != '.' && E != StringRef::npos && IsHex(Digits.take_front(E)) &&
        IsDecRun(Digits.drop_front(E + 1))) {
      if (E + 1 < Digits.size()) {
        IsFloat = true;
      } else if ((*P == '+' || *P == '-') && isDecDigit(P[1])) {
        P += 2;
        while (isDecDigit(*P) || *P == '_')
          ++P;
        IsFloat = true;
      }
      return P;
    }
  }
  if (*Start == '$')
    return P;
  // A '.' after the digits makes this a floating-point constant.
  if (*P == '.' && !Run.contains_insensitive('e') && !HexPrefix &&
      Run.find_if([](char C) { return !isDecDigit(C) && C != '_'; }) ==
          StringRef::npos) {
    ++P;
    IsFloat = true;
  } else if (*P == '.' && HexPrefix) {
    ++P;
    IsFloat = true;
  }
  if (IsFloat) {
    while (isDecDigit(*P) || (*P >= 'a' && *P <= 'z') ||
           (*P >= 'A' && *P <= 'Z') || *P == '_')
      ++P;
    char Last = P[-1] | 0x20;
    if ((Last == 'e' || Last == 'p') && (*P == '+' || *P == '-') &&
        isDecDigit(P[1])) {
      P += 2;
      while (isDecDigit(*P) || *P == '_')
        ++P;
    }
    return P;
  }
  // Exponent without a fraction: 1e10, 1e+10.
  size_t E = Run.find_first_of("eE");
  auto IsDec = [](StringRef S) {
    return !S.empty() && isDecDigit(S[0]) && S.find_if([](char C) {
      return !isDecDigit(C) && C != '_';
    }) == StringRef::npos;
  };
  if (E != StringRef::npos && E > 0 && !HexPrefix && IsDec(Run.substr(0, E))) {
    StringRef Exp = Run.substr(E + 1);
    if (Exp.empty() && (*P == '+' || *P == '-') && isDecDigit(P[1])) {
      P += 2;
      while (isDecDigit(*P) || *P == '_')
        ++P;
      IsFloat = true;
    } else if (IsDec(Exp)) {
      IsFloat = true;
    }
  }
  return P;
}

bool nasm::parseInteger(StringRef Text, APInt &Value) {
  std::string S;
  for (char C : Text)
    if (C != '_')
      S += C;
  StringRef R(S);
  unsigned Radix = 10;
  if (R.consume_front("$")) {
    Radix = 16;
  } else if (R.size() > 2 && R[0] == '0' && radixOf(R[1]) &&
             allDigits(R.substr(2), radixOf(R[1]))) {
    Radix = radixOf(R[1]);
    R = R.drop_front(2);
  } else if (R.size() > 1 && radixOf(R.back()) &&
             allDigits(R.drop_back(), radixOf(R.back()))) {
    Radix = radixOf(R.back());
    R = R.drop_back();
  }
  if (!allDigits(R, Radix))
    return true;
  APInt V(128, 0);
  for (char C : R) {
    V *= APInt(128, Radix);
    V += APInt(128, digitValue(C));
  }
  Value = V.trunc(64);
  return false;
}

static void appendUTF8(std::string &Out, uint32_t CP) {
  char Buf[8];
  char *Ptr = Buf;
  if (ConvertCodePointToUTF8(CP, Ptr))
    Out.append(Buf, Ptr);
}

bool nasm::unquoteString(StringRef Quoted, std::string &Out, std::string &Err) {
  Out.clear();
  if (Quoted.size() < 2 || Quoted.front() != Quoted.back()) {
    Err = "unterminated string";
    return true;
  }
  char Q = Quoted.front();
  StringRef Body = Quoted.drop_front().drop_back();
  if (Q != '`') {
    Out = Body.str();
    return false;
  }
  for (size_t I = 0; I < Body.size(); ++I) {
    char C = Body[I];
    if (C != '\\' || I + 1 == Body.size()) {
      Out += C;
      continue;
    }
    C = Body[++I];
    switch (C) {
    case '\'':
    case '"':
    case '`':
    case '\\':
    case '?':
      Out += C;
      break;
    case 'a':
      Out += '\a';
      break;
    case 'b':
      Out += '\b';
      break;
    case 't':
      Out += '\t';
      break;
    case 'n':
      Out += '\n';
      break;
    case 'v':
      Out += '\v';
      break;
    case 'f':
      Out += '\f';
      break;
    case 'r':
      Out += '\r';
      break;
    case 'e':
      Out += '\x1b';
      break;
    case 'x':
    case 'o':
    case 'd':
    case 'u':
    case 'U': {
      // Numeric escapes; NASM 3.02 accepts "{digits}" of any length.
      unsigned Base = C == 'o' ? 8 : C == 'd' ? 10 : 16;
      unsigned Max = C == 'x' ? 2 : C == 'u' ? 4 : C == 'U' ? 8 : 3;
      uint64_t V = 0;
      unsigned N = 0;
      if (I + 1 < Body.size() && Body[I + 1] == '{') {
        size_t J = I + 2;
        while (J < Body.size() && digitValue(Body[J]) < (int)Base)
          V = V * Base + digitValue(Body[J++]);
        if (J < Body.size() && Body[J] == '}') {
          I = J;
          N = 1;
        }
      }
      if (!N)
        while (N < Max && I + 1 < Body.size() &&
               digitValue(Body[I + 1]) < (int)Base) {
          V = V * Base + digitValue(Body[++I]);
          ++N;
        }
      if (!N && C != 'x') {
        // "\o8" is not an escape: keep the letter.
        Out += C;
        break;
      }
      if (C == 'u' || C == 'U')
        appendUTF8(Out, V);
      else
        Out += char(V);
      break;
    }
    case '^':
      // "\^X" is the control character for X, and "\^?" is DEL.
      if (I + 1 < Body.size()) {
        char X = Body[++I];
        Out += X == '?' ? char(0x7f) : char(X & 0x1f);
      } else {
        Out += C;
      }
      break;
    default:
      if (C >= '0' && C <= '7') {
        unsigned V = C - '0', N = 1;
        while (N < 3 && I + 1 < Body.size() && Body[I + 1] >= '0' &&
               Body[I + 1] <= '7') {
          V = V * 8 + (Body[++I] - '0');
          ++N;
        }
        Out += char(V);
      } else {
        Out += C;
      }
      break;
    }
  }
  return false;
}

uint64_t nasm::charConstantValue(StringRef Bytes) {
  uint64_t V = 0;
  for (size_t I = 0; I < Bytes.size() && I < 8; ++I)
    V |= uint64_t(uint8_t(Bytes[I])) << (8 * I);
  return V;
}

bool nasm::normalizeFloat(StringRef Text, std::string &Out) {
  Out.clear();
  for (char C : Text)
    if (C != '_')
      Out += C;
  StringRef S(Out);
  if (S.size() > 2 && S[0] == '0' && (S[1] == 'h' || S[1] == 'H'))
    Out[1] = 'x';
  else if (S.size() > 1 && S[0] == '$') // $1p2 is hexadecimal.
    Out = "0x" + Out.substr(1);
  if (StringRef(Out).ends_with(".")) // "1." is a valid NASM float.
    Out += '0';
  // A hexadecimal float may omit the exponent: 0x1.8 is 1.5.
  if (StringRef(Out).starts_with_insensitive("0x") &&
      StringRef(Out).find_first_of("pP") == StringRef::npos)
    Out += "p0";
  return true;
}

AsmToken AsmLexer::LexNasmToken() {
  TokStart = CurPtr;
  int CurChar = getNextChar();
  bool WasAtStartOfStatement = IsAtStartOfStatement;
  IsAtStartOfLine = false;
  IsAtStartOfStatement = false;

  auto Tok = [&](AsmToken::TokenKind K) {
    return AsmToken(K, StringRef(TokStart, CurPtr - TokStart));
  };

  switch (CurChar) {
  case EOF:
    if (!WasAtStartOfStatement && EndStatementAtEOF) {
      IsAtStartOfLine = IsAtStartOfStatement = true;
      return AsmToken(AsmToken::EndOfStatement, StringRef(TokStart, 0));
    }
    IsAtStartOfLine = IsAtStartOfStatement = true;
    return AsmToken(AsmToken::Eof, StringRef(TokStart, 0));
  case 0:
  case ' ':
  case '\t':
    IsAtStartOfStatement = WasAtStartOfStatement;
    while (*CurPtr == ' ' || *CurPtr == '\t')
      ++CurPtr;
    if (SkipSpace)
      return LexNasmToken();
    return Tok(AsmToken::Space);
  case '\r':
    if (CurPtr != CurBuf.end() && *CurPtr == '\n')
      ++CurPtr;
    [[fallthrough]];
  case '\n':
    IsAtStartOfLine = IsAtStartOfStatement = true;
    return Tok(AsmToken::EndOfStatement);
  case ';': {
    const char *CommentStart = CurPtr;
    while (CurPtr != CurBuf.end() && *CurPtr != '\n' && *CurPtr != '\r')
      ++CurPtr;
    if (CommentConsumer)
      CommentConsumer->HandleComment(
          SMLoc::getFromPointer(CommentStart),
          StringRef(CommentStart, CurPtr - CommentStart));
    if (CurPtr != CurBuf.end() && *CurPtr == '\r')
      ++CurPtr;
    if (CurPtr != CurBuf.end() && *CurPtr == '\n')
      ++CurPtr;
    IsAtStartOfLine = IsAtStartOfStatement = true;
    return Tok(AsmToken::EndOfStatement);
  }
  case '\'':
  case '"':
  case '`': {
    char Q = CurChar;
    while (CurPtr != CurBuf.end() && *CurPtr != Q && *CurPtr != '\n') {
      if (Q == '`' && *CurPtr == '\\' && CurPtr + 1 != CurBuf.end())
        ++CurPtr;
      ++CurPtr;
    }
    if (CurPtr == CurBuf.end() || *CurPtr != Q)
      return ReturnError(TokStart, "unterminated string");
    ++CurPtr;
    return Tok(AsmToken::String);
  }
  case '$':
    if (isDecDigit(*CurPtr) && NasmDollarHex)
      break; // Hexadecimal number, handled below.
    if (*CurPtr == '$') {
      ++CurPtr;
      return Tok(AsmToken::Dollar);
    }
    if (nasm::isIdentStart(*CurPtr) || *CurPtr == '$' || isDecDigit(*CurPtr)) {
      // "$name" is the identifier "name", even if "name" is a keyword or a
      // register; with [DOLLARHEX OFF], "$3" is the identifier "3". Keep the
      // "$" so that keyword and register matching fail; the parser drops it
      // when it names the symbol.
      while (nasm::isIdentChar(*CurPtr))
        ++CurPtr;
      return Tok(AsmToken::Identifier);
    }
    return Tok(AsmToken::Dollar);
  case '%':
    if (*CurPtr == '%')
      ++CurPtr;
    return Tok(AsmToken::Percent);
  case '/':
    if (*CurPtr == '/')
      ++CurPtr;
    return Tok(AsmToken::Slash);
  case '<':
    if (CurPtr[0] == '<') {
      CurPtr += CurPtr[1] == '<' ? 2 : 1;
      return Tok(AsmToken::LessLess);
    }
    if (CurPtr[0] == '=') {
      ++CurPtr;
      return Tok(AsmToken::LessEqual);
    }
    if (CurPtr[0] == '>') {
      ++CurPtr;
      return Tok(AsmToken::LessGreater);
    }
    return Tok(AsmToken::Less);
  case '>':
    if (CurPtr[0] == '>') {
      CurPtr += CurPtr[1] == '>' ? 2 : 1;
      return Tok(AsmToken::GreaterGreater);
    }
    if (CurPtr[0] == '=') {
      ++CurPtr;
      return Tok(AsmToken::GreaterEqual);
    }
    return Tok(AsmToken::Greater);
  case '=':
    if (*CurPtr == '=') {
      ++CurPtr;
      return Tok(AsmToken::EqualEqual);
    }
    return Tok(AsmToken::Equal);
  case '!':
    if (*CurPtr == '=') {
      ++CurPtr;
      return Tok(AsmToken::ExclaimEqual);
    }
    return Tok(AsmToken::Exclaim);
  case '&':
    if (*CurPtr == '&') {
      ++CurPtr;
      return Tok(AsmToken::AmpAmp);
    }
    return Tok(AsmToken::Amp);
  case '|':
    if (*CurPtr == '|') {
      ++CurPtr;
      return Tok(AsmToken::PipePipe);
    }
    return Tok(AsmToken::Pipe);
  case '^':
    if (*CurPtr == '^')
      ++CurPtr;
    return Tok(AsmToken::Caret);
  case ':':
    return Tok(AsmToken::Colon);
  case '+':
    return Tok(AsmToken::Plus);
  case '-':
    return Tok(AsmToken::Minus);
  case '~':
    return Tok(AsmToken::Tilde);
  case '*':
    return Tok(AsmToken::Star);
  case ',':
    return Tok(AsmToken::Comma);
  case '(':
    return Tok(AsmToken::LParen);
  case ')':
    return Tok(AsmToken::RParen);
  case '[':
    return Tok(AsmToken::LBrac);
  case ']':
    return Tok(AsmToken::RBrac);
  case '{':
    return Tok(AsmToken::LCurly);
  case '}':
    return Tok(AsmToken::RCurly);
  case '\\':
    return Tok(AsmToken::BackSlash);
  case '#':
    return Tok(AsmToken::Hash);
  default:
    break;
  }

  if (isDecDigit(CurChar) || CurChar == '$') {
    bool IsFloat;
    CurPtr = nasm::scanNumber(TokStart, IsFloat);
    StringRef Text(TokStart, CurPtr - TokStart);
    if (IsFloat)
      return AsmToken(AsmToken::Real, Text);
    APInt Value;
    // AVX-512 broadcast "{1to16}": lex the "1" alone.
    if (Text.size() > 3 && Text.starts_with("1to") &&
        Text.drop_front(3).find_first_not_of("0123456789") == StringRef::npos) {
      CurPtr = TokStart + 1;
      return AsmToken(AsmToken::Integer, Text.take_front(1), APInt(64, 1));
    }
    if (nasm::parseInteger(Text, Value))
      return ReturnError(TokStart,
                         "invalid numeric constant '" + Text.str() + "'");
    return AsmToken(AsmToken::Integer, Text, Value);
  }

  if (CurChar == '?' && !nasm::isIdentChar(*CurPtr))
    return Tok(AsmToken::Question);
  if (CurChar == '.' && !nasm::isIdentChar(*CurPtr))
    return Tok(AsmToken::Dot);
  if (nasm::isIdentStart(CurChar)) {
    while (nasm::isIdentChar(*CurPtr))
      ++CurPtr;
    return Tok(AsmToken::Identifier);
  }
  return ReturnError(TokStart, "invalid character in input");
}
