//===- Awk.cpp - The awk utility ------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// POSIX awk, evaluated from its syntax tree.  Characters are bytes.
//
//===----------------------------------------------------------------------===//

#include "Applets.h"
#include "llvm/Support/SaveAndRestore.h"
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <random>

using namespace llvm;

namespace gmake {
namespace {

//===----------------------------------------------------------------------===//
// Syntax
//===----------------------------------------------------------------------===//

enum Tok {
  T_EOF,
  T_NL,
  T_Num,
  T_Str,
  T_Regex,
  T_Name,
  T_Func, // a name with '(' right after it
  T_Builtin,
  T_Key, // a word of the language
  T_Op,
};

struct Token {
  Tok K = T_EOF;
  std::string S;
  double N = 0;
  unsigned Line = 0;
  bool Space = false; // white space before it
};

struct Expr;
using ExprRef = std::unique_ptr<Expr>;
struct Expr {
  enum Kind {
    Num,
    Str,
    Match, // a bare /regex/
    Var,
    Local,
    Index, // Name or slot, Kids
    Field,
    Assign, // Op, Kids[0] = Kids[1]
    Cond,
    And,
    Or,
    In, // Kids[0] is the array, the rest the subscripts
    RegMatch,
    Not,
    Neg,
    Plus,
    Binary,
    Concat,
    PreInc,
    PostInc,
    Group,
    Call,
    Builtin,
    Getline, // Op: "" main, "<" file, "|" command
  } K;
  explicit Expr(Kind K) : K(K) {}
  std::string S;
  double N = 0;
  std::string Op;
  int Slot = -1;
  std::vector<ExprRef> Kids;
};

struct Stmt;
using StmtRef = std::unique_ptr<Stmt>;
struct Stmt {
  enum Kind {
    Block,
    ExprS,
    Print,
    Printf,
    If,
    While,
    Do,
    For,
    ForIn,
    Next,
    NextFile,
    Exit,
    Return,
    Break,
    Continue,
    Delete,
  } K;
  explicit Stmt(Kind K) : K(K) {}
  std::vector<ExprRef> E;
  std::vector<StmtRef> Kids;
  std::string Redir; // > >> |
  ExprRef To;
};

struct Function {
  Strings Params;
  StmtRef Body;
};

struct Rule {
  enum { Always, Begin, End, Pattern, Range } K = Always;
  ExprRef A, B;
  StmtRef Body;
  bool Active = false;
};

const char *const Keywords[] = {
    "BEGIN",  "END",    "function", "func",     "if",    "else",     "while",
    "for",    "do",     "break",    "continue", "next",  "nextfile", "exit",
    "return", "delete", "in",       "getline",  "print", "printf"};
const char *const Builtins[] = {
    "length",  "substr",  "index", "split", "sub",   "gsub",
    "match",   "sprintf", "sin",   "cos",   "atan2", "exp",
    "log",     "sqrt",    "int",   "rand",  "srand", "tolower",
    "toupper", "system",  "close", "fflush"};

class Parser {
public:
  Parser(StringRef S) : S(S) { next(); }

  std::vector<Rule> Rules;
  std::map<std::string, Function> Funcs;
  std::string Err;

  bool parse() {
    skipNL();
    while (!failed() && T.K != T_EOF) {
      item();
      while (T.K == T_NL || isOp(";"))
        next();
    }
    return !failed();
  }

private:
  StringRef S;
  size_t I = 0;
  unsigned Line = 1;
  Token T;
  bool RegexOk = true; // whether '/' starts a regular expression here
  Strings Params;
  unsigned NoIn = 0, NoGt = 0;

  bool failed() const { return !Err.empty(); }
  void error(const Twine &M) {
    if (Err.empty())
      Err = (Twine("syntax error at line ") + Twine(T.Line) + ": " + M).str();
    T.K = T_EOF;
    I = S.size();
  }
  bool isOp(StringRef O) const { return T.K == T_Op && T.S == O; }
  bool isKey(StringRef O) const { return T.K == T_Key && T.S == O; }
  bool accept(StringRef O) {
    if (!isOp(O))
      return false;
    next();
    return true;
  }
  void expect(StringRef O) {
    if (!accept(O))
      error("expected '" + O + "' before '" + T.S + "'");
  }
  void skipNL() {
    while (T.K == T_NL)
      next();
  }

  std::string escapes(StringRef R, char Quote) {
    std::string O;
    for (size_t J = 0; J < R.size(); ++J) {
      if (R[J] != '\\' || J + 1 >= R.size()) {
        O += R[J];
        continue;
      }
      char C = R[++J];
      switch (C) {
      case 'n':
        O += '\n';
        break;
      case 't':
        O += '\t';
        break;
      case 'r':
        O += '\r';
        break;
      case 'a':
        O += '\a';
        break;
      case 'b':
        O += '\b';
        break;
      case 'f':
        O += '\f';
        break;
      case 'v':
        O += '\v';
        break;
      case '\\':
        O += '\\';
        break;
      case '/':
        O += '/';
        break;
      case '"':
        O += '"';
        break;
      case '\n':
        break;
      default:
        if (C == 'x' && J + 1 < R.size() && isHexDigit(R[J + 1])) {
          unsigned V = 0;
          for (int N = 0; N < 2 && J + 1 < R.size() && isHexDigit(R[J + 1]);
               ++N)
            V = V * 16 + hexDigitValue(R[++J]);
          O += static_cast<char>(V);
          break;
        }
        if (C >= '0' && C <= '7') {
          unsigned V = 0;
          size_t E = J + 3;
          for (; J < R.size() && J < E && R[J] >= '0' && R[J] <= '7'; ++J)
            V = V * 8 + (R[J] - '0');
          --J;
          O += static_cast<char>(V);
        } else {
          O += '\\';
          O += C;
        }
      }
    }
    (void)Quote;
    return O;
  }

public:
  static std::string unescape(StringRef R) {
    Parser P("");
    return P.escapes(R, '"');
  }

private:
  void next() {
    Token N;
    for (; I < S.size(); ++I) {
      if (S[I] == ' ' || S[I] == '\t' || S[I] == '\r')
        N.Space = true;
      else if (S[I] == '\\' && I + 1 < S.size() && S[I + 1] == '\n') {
        ++I;
        ++Line;
        N.Space = true;
      } else if (S[I] == '\\' && S.substr(I + 1).starts_with("\r\n")) {
        I += 2;
        ++Line;
        N.Space = true;
      } else if (S[I] == '#') {
        while (I < S.size() && S[I] != '\n')
          ++I;
        --I;
      } else {
        break;
      }
    }
    N.Line = Line;
    if (I >= S.size()) {
      N.S = "end of program";
      T = N;
      return;
    }
    char C = S[I];
    size_t B = I;
    if (C == '\n') {
      ++I;
      ++Line;
      N.K = T_NL;
      N.S = "newline";
    } else if (isDigit(C) ||
               (C == '.' && I + 1 < S.size() && isDigit(S[I + 1]))) {
      std::string Tail = S.substr(I, 64).str();
      char *E;
      N.N = std::strtod(Tail.c_str(), &E);
      I += E - Tail.c_str();
      N.K = T_Num;
      N.S = S.slice(B, I).str();
    } else if (isAlpha(C) || C == '_') {
      while (I < S.size() && (isAlnum(S[I]) || S[I] == '_'))
        ++I;
      N.S = S.slice(B, I).str();
      if (is_contained(Keywords, N.S)) {
        N.K = T_Key;
        if (N.S == "func")
          N.S = "function";
      } else if (is_contained(Builtins, N.S)) {
        N.K = T_Builtin;
      } else {
        N.K = I < S.size() && S[I] == '(' ? T_Func : T_Name;
      }
    } else if (C == '"') {
      for (++I; I < S.size() && S[I] != '"'; ++I) {
        if (S[I] == '\\' && I + 1 < S.size())
          ++I;
        if (S[I] == '\n')
          ++Line;
      }
      N.K = T_Str;
      N.S = escapes(S.slice(B + 1, I), '"');
      ++I;
    } else if (C == '/' && RegexOk) {
      bool Set = false;
      for (++I; I < S.size() && (S[I] != '/' || Set) && S[I] != '\n'; ++I) {
        if (S[I] == '\\' && I + 1 < S.size())
          ++I;
        else if (S[I] == '[' && !Set) {
          Set = true;
          if (I + 1 < S.size() && S[I + 1] == '^')
            ++I;
          if (I + 1 < S.size() && S[I + 1] == ']')
            ++I;
        } else if (S[I] == '[' && Set && I + 1 < S.size() &&
                   StringRef(":.=").contains(S[I + 1])) {
          size_t E = S.find(std::string(1, S[I + 1]) + "]", I + 2);
          if (E != StringRef::npos)
            I = E + 1;
        } else if (S[I] == ']') {
          Set = false;
        }
      }
      N.K = T_Regex;
      N.S = S.slice(B + 1, I).str();
      ++I;
    } else {
      static const char *const Ops[] = {"**=", "&&", "||", "++", "--", "+=",
                                        "-=",  "*=", "/=", "%=", "^=", "**",
                                        "==",  "<=", ">=", "!=", ">>", "!~"};
      N.K = T_Op;
      N.S = std::string(1, C);
      for (const char *O : Ops)
        if (S.substr(I).starts_with(O)) {
          N.S = O;
          break;
        }
      I += N.S.size();
      if (N.S == "**")
        N.S = "^";
      if (N.S == "**=")
        N.S = "^=";
    }
    // After an operand '/' divides.
    RegexOk =
        !(N.K == T_Num || N.K == T_Str || N.K == T_Name || N.K == T_Builtin ||
          N.K == T_Regex || (N.K == T_Key && N.S == "getline") ||
          (N.K == T_Op && (N.S == ")" || N.S == "]" || N.S == "$" ||
                           N.S == "++" || N.S == "--")));
    T = N;
  }

  void item() {
    if (isKey("function")) {
      next();
      if (T.K != T_Name && T.K != T_Func)
        return error("function name expected");
      std::string N = T.S;
      next();
      expect("(");
      Function F;
      while (T.K == T_Name) {
        F.Params.push_back(T.S);
        next();
        if (!accept(","))
          break;
        skipNL();
      }
      expect(")");
      skipNL();
      Params = F.Params;
      F.Body = block();
      Params.clear();
      Funcs[N] = std::move(F);
      return;
    }
    Rule R;
    if (isKey("BEGIN") || isKey("END")) {
      R.K = isKey("BEGIN") ? Rule::Begin : Rule::End;
      next();
    } else if (!isOp("{")) {
      R.K = Rule::Pattern;
      R.A = expr();
      if (accept(",")) {
        skipNL();
        R.K = Rule::Range;
        R.B = expr();
      }
    }
    if (isOp("{"))
      R.Body = block();
    else if (R.K == Rule::Begin || R.K == Rule::End)
      error("an action is required");
    Rules.push_back(std::move(R));
  }

  StmtRef block() {
    auto B = std::make_unique<Stmt>(Stmt::Block);
    expect("{");
    while (true) {
      while (T.K == T_NL || isOp(";"))
        next();
      if (failed() || isOp("}"))
        break;
      if (T.K == T_EOF) {
        error("missing '}'");
        break;
      }
      B->Kids.push_back(statement());
    }
    expect("}");
    return B;
  }

  void endStatement() {
    if (T.K == T_NL || isOp(";"))
      next();
    else if (!isOp("}") && T.K != T_EOF)
      error("unexpected '" + T.S + "'");
  }

  StmtRef body() {
    skipNL();
    if (accept(";"))
      return std::make_unique<Stmt>(Stmt::Block);
    return statement();
  }

  unsigned Level = 0;

  StmtRef statement() {
    SaveAndRestore<unsigned> Down(Level, Level + 1);
    if (Level > 10000)
      error("nested too deeply");
    if (isOp("{"))
      return block();
    if (T.K == T_Key) {
      std::string K = T.S;
      if (K == "if") {
        next();
        auto N = std::make_unique<Stmt>(Stmt::If);
        expect("(");
        N->E.push_back(expr());
        expect(")");
        N->Kids.push_back(body());
        // An else may follow newlines and a ';'.
        size_t SI = I;
        unsigned SL = Line;
        Token ST = T;
        bool SR = RegexOk;
        while (T.K == T_NL || isOp(";"))
          next();
        if (isKey("else")) {
          next();
          N->Kids.push_back(body());
        } else {
          I = SI;
          Line = SL;
          T = ST;
          RegexOk = SR;
        }
        return N;
      }
      if (K == "while") {
        next();
        auto N = std::make_unique<Stmt>(Stmt::While);
        expect("(");
        N->E.push_back(expr());
        expect(")");
        N->Kids.push_back(body());
        return N;
      }
      if (K == "do") {
        next();
        auto N = std::make_unique<Stmt>(Stmt::Do);
        N->Kids.push_back(body());
        while (T.K == T_NL || isOp(";"))
          next();
        if (!isKey("while")) {
          error("expected 'while'");
          return N;
        }
        next();
        expect("(");
        N->E.push_back(expr());
        expect(")");
        endStatement();
        return N;
      }
      if (K == "for") {
        next();
        expect("(");
        // for (name in array)
        if (T.K == T_Name) {
          size_t SI = I;
          unsigned SL = Line;
          Token ST = T;
          bool SR = RegexOk;
          auto V = variable();
          if (isKey("in")) {
            next();
            if (T.K == T_Name) {
              auto N = std::make_unique<Stmt>(Stmt::ForIn);
              N->E.push_back(std::move(V));
              N->E.push_back(variable());
              if (accept(")")) {
                N->Kids.push_back(body());
                return N;
              }
            }
          }
          I = SI;
          Line = SL;
          T = ST;
          RegexOk = SR;
        }
        auto N = std::make_unique<Stmt>(Stmt::For);
        N->Kids.resize(3);
        N->E.resize(1);
        if (!isOp(";"))
          N->Kids[0] = simple();
        expect(";");
        skipNL();
        if (!isOp(";"))
          N->E[0] = expr();
        expect(";");
        skipNL();
        if (!isOp(")"))
          N->Kids[1] = simple();
        expect(")");
        N->Kids[2] = body();
        return N;
      }
      static const std::pair<const char *, Stmt::Kind> Plain[] = {
          {"next", Stmt::Next},
          {"nextfile", Stmt::NextFile},
          {"break", Stmt::Break},
          {"continue", Stmt::Continue}};
      for (auto &P : Plain)
        if (K == P.first) {
          next();
          endStatement();
          return std::make_unique<Stmt>(P.second);
        }
      if (K == "exit" || K == "return") {
        next();
        auto N =
            std::make_unique<Stmt>(K == "exit" ? Stmt::Exit : Stmt::Return);
        if (T.K != T_NL && T.K != T_EOF && !isOp(";") && !isOp("}"))
          N->E.push_back(expr());
        endStatement();
        return N;
      }
    }
    StmtRef N = simple();
    endStatement();
    return N;
  }

  StmtRef simple() {
    if (isKey("delete")) {
      next();
      auto N = std::make_unique<Stmt>(Stmt::Delete);
      N->E.push_back(primary());
      return N;
    }
    if (isKey("print") || isKey("printf")) {
      auto N =
          std::make_unique<Stmt>(isKey("print") ? Stmt::Print : Stmt::Printf);
      next();
      if (T.K != T_NL && T.K != T_EOF && !isOp(";") && !isOp("}") &&
          !isOp(">") && !isOp(">>") && !isOp("|")) {
        ++NoGt;
        // "print (a, b) > file": the parentheses hold the list.
        ExprRef E = expr(/*List=*/true);
        if (E && E->K == Expr::Group && E->Kids.size() > 1)
          N->E = std::move(E->Kids);
        else
          N->E.push_back(std::move(E));
        while (accept(",")) {
          skipNL();
          N->E.push_back(expr());
        }
        --NoGt;
      }
      if (isOp(">") || isOp(">>") || isOp("|")) {
        N->Redir = T.S;
        next();
        ++NoGt;
        N->To = concat();
        --NoGt;
      }
      return N;
    }
    auto N = std::make_unique<Stmt>(Stmt::ExprS);
    N->E.push_back(expr());
    return N;
  }

  ExprRef make(Expr::Kind K, ExprRef A = nullptr, ExprRef B = nullptr) {
    auto E = std::make_unique<Expr>(K);
    if (A)
      E->Kids.push_back(std::move(A));
    if (B)
      E->Kids.push_back(std::move(B));
    return E;
  }

  static bool isLvalue(const Expr &E) {
    return E.K == Expr::Var || E.K == Expr::Local || E.K == Expr::Index ||
           E.K == Expr::Field;
  }

  ExprRef expr(bool List = false) {
    ExprRef L = ternary(List);
    if (failed() || !L)
      return make(Expr::Num);
    static const char *const Ops[] = {"=", "+=", "-=", "*=", "/=", "%=", "^="};
    if (T.K == T_Op && is_contained(Ops, T.S)) {
      // "a && b = c": the assignment belongs to the last operand.
      Expr *Host = nullptr;
      if (!isLvalue(*L)) {
        Expr *H = L.get();
        while (!H->Kids.empty() && H->K != Expr::Group &&
               !isLvalue(*H->Kids.back()))
          H = H->Kids.back().get();
        if (H->Kids.empty() || H->K == Expr::Group) {
          error("assignment to something that is not a variable");
          return L;
        }
        Host = H;
      }
      std::string Op = T.S;
      next();
      skipNL();
      ExprRef R = expr();
      ExprRef &Target = Host ? Host->Kids.back() : L;
      ExprRef A = make(Expr::Assign, std::move(Target), std::move(R));
      A->Op = Op.substr(0, Op.size() - 1);
      Target = std::move(A);
    }
    return L;
  }

  ExprRef ternary(bool List) {
    ExprRef C = orExpr(List);
    if (!isOp("?"))
      return C;
    next();
    skipNL();
    ExprRef A = expr();
    skipNL();
    expect(":");
    skipNL();
    ExprRef B = expr();
    ExprRef E = make(Expr::Cond, std::move(C), std::move(A));
    E->Kids.push_back(std::move(B));
    return E;
  }

  ExprRef orExpr(bool List) {
    ExprRef L = andExpr(List);
    while (isOp("||")) {
      next();
      skipNL();
      L = make(Expr::Or, std::move(L), andExpr(false));
    }
    return L;
  }
  ExprRef andExpr(bool List) {
    ExprRef L = inExpr(List);
    while (isOp("&&")) {
      next();
      skipNL();
      L = make(Expr::And, std::move(L), inExpr(false));
    }
    return L;
  }
  ExprRef inExpr(bool List) {
    ExprRef L = matchExpr(List);
    while (isKey("in") && !NoIn) {
      next();
      ExprRef E = make(Expr::In);
      E->Kids.push_back(variable());
      if (L->K == Expr::Group)
        for (ExprRef &K : L->Kids)
          E->Kids.push_back(std::move(K));
      else
        E->Kids.push_back(std::move(L));
      L = std::move(E);
    }
    return L;
  }
  ExprRef matchExpr(bool List) {
    ExprRef L = compare(List);
    while (isOp("~") || isOp("!~")) {
      std::string Op = T.S;
      next();
      ExprRef R = compare(false);
      L = make(Expr::RegMatch, std::move(L), std::move(R));
      L->Op = Op;
    }
    return L;
  }
  ExprRef compare(bool List) {
    ExprRef L = concat(List);
    static const char *const Ops[] = {"<", "<=", "==", "!=", ">", ">="};
    while (true) {
      if (T.K == T_Op && is_contained(Ops, T.S) && !(NoGt && T.S == ">")) {
        std::string Op = T.S;
        next();
        L = make(Expr::Binary, std::move(L), concat());
        L->Op = Op;
        continue;
      }
      // command | getline
      if (isOp("|")) {
        size_t SI = I;
        unsigned SL = Line;
        Token ST = T;
        bool SR = RegexOk;
        next();
        if (isKey("getline")) {
          next();
          ExprRef E = make(Expr::Getline, std::move(L));
          E->Op = "|";
          if (T.K == T_Name || isOp("$"))
            E->Kids.push_back(unary());
          L = std::move(E);
          continue;
        }
        I = SI;
        Line = SL;
        T = ST;
        RegexOk = SR;
      }
      return L;
    }
  }
  bool startsOperand() const {
    if (T.K == T_Num || T.K == T_Str || T.K == T_Name || T.K == T_Func ||
        T.K == T_Builtin || T.K == T_Regex)
      return true;
    return isOp("$") || isOp("!") || isOp("(") || isOp("-") || isOp("+") ||
           isOp("++") || isOp("--");
  }
  ExprRef concat(bool List = false) {
    ExprRef L = additive(List);
    while (!failed() && startsOperand() && !isOp("+") && !isOp("-"))
      L = make(Expr::Concat, std::move(L), additive(false));
    return L;
  }
  ExprRef additive(bool List) {
    ExprRef L = multiplicative(List);
    while (isOp("+") || isOp("-")) {
      std::string Op = T.S;
      next();
      L = make(Expr::Binary, std::move(L), multiplicative(false));
      L->Op = Op;
    }
    return L;
  }
  ExprRef multiplicative(bool List) {
    ExprRef L = unary(List);
    while (isOp("*") || isOp("/") || isOp("%")) {
      std::string Op = T.S;
      next();
      L = make(Expr::Binary, std::move(L), unary());
      L->Op = Op;
    }
    return L;
  }
  ExprRef unary(bool List = false) {
    if (isOp("!") || isOp("-") || isOp("+")) {
      Expr::Kind K = isOp("!") ? Expr::Not : isOp("-") ? Expr::Neg : Expr::Plus;
      next();
      return make(K, unary());
    }
    return power(List);
  }
  ExprRef power(bool List) {
    SaveAndRestore<unsigned> Down(Level, Level + 1);
    if (Level > 10000) {
      error("nested too deeply");
      return make(Expr::Num);
    }
    ExprRef L = postfix(List);
    if (!isOp("^"))
      return L;
    next();
    // Right associative; the exponent may have a sign.
    ExprRef R = isOp("-") || isOp("+") || isOp("!") ? unary() : power(false);
    L = make(Expr::Binary, std::move(L), std::move(R));
    L->Op = "^";
    return L;
  }
  ExprRef postfix(bool List) {
    ExprRef L = primary(List);
    if (L && isLvalue(*L) && (isOp("++") || isOp("--"))) {
      double D = isOp("++") ? 1 : -1;
      next();
      L = make(Expr::PostInc, std::move(L));
      L->N = D;
    }
    return L;
  }
  ExprRef variable() {
    if (T.K != T_Name) {
      error("variable expected before '" + T.S + "'");
      return make(Expr::Num);
    }
    auto P = llvm::find(Params, T.S);
    ExprRef E = make(P == Params.end() ? Expr::Var : Expr::Local);
    E->S = T.S;
    if (P != Params.end())
      E->Slot = P - Params.begin();
    next();
    return E;
  }

  ExprRef primary(bool List = false) {
    (void)List;
    if (failed())
      return make(Expr::Num);
    ExprRef E;
    switch (T.K) {
    case T_Num:
      E = make(Expr::Num);
      E->N = T.N;
      next();
      return E;
    case T_Str:
      E = make(Expr::Str);
      E->S = T.S;
      next();
      return E;
    case T_Regex:
      E = make(Expr::Match);
      E->S = T.S;
      next();
      return E;
    case T_Name: {
      E = variable();
      if (accept("[")) {
        E->Op = E->K == Expr::Local ? "local" : "";
        E->K = Expr::Index;
        subscripts(*E, "]");
      }
      return E;
    }
    case T_Func:
      E = make(Expr::Call);
      E->S = T.S;
      next();
      expect("(");
      subscripts(*E, ")");
      return E;
    case T_Builtin:
      E = make(Expr::Builtin);
      E->S = T.S;
      next();
      if (accept("("))
        subscripts(*E, ")");
      else if (E->S != "length")
        error("'(' expected after " + E->S);
      return E;
    case T_Key:
      if (T.S == "getline") {
        next();
        E = make(Expr::Getline);
        E->Kids.push_back(nullptr);
        if (T.K == T_Name || isOp("$"))
          E->Kids.push_back(unary());
        if (accept("<")) {
          E->Op = "<";
          E->Kids[0] = postfix(false);
        }
        return E;
      }
      break;
    case T_Op:
      if (accept("$")) {
        ExprRef N = isOp("++") || isOp("--") || isOp("-") ? unary() : primary();
        return make(Expr::Field, std::move(N));
      }
      if (isOp("++") || isOp("--")) {
        double D = isOp("++") ? 1 : -1;
        next();
        ExprRef V = primary();
        if (!isLvalue(*V))
          error("a variable is required after ++ or --");
        E = make(Expr::PreInc, std::move(V));
        E->N = D;
        return E;
      }
      if (accept("(")) {
        unsigned In = NoIn, Gt = NoGt;
        NoIn = NoGt = 0;
        E = make(Expr::Group);
        subscripts(*E, ")");
        NoIn = In;
        NoGt = Gt;
        return E;
      }
      break;
    default:
      break;
    }
    error("unexpected '" + T.S + "'");
    return make(Expr::Num);
  }

  /// A list up to Close; the opening bracket has been read.
  void subscripts(Expr &E, StringRef Close) {
    unsigned Gt = NoGt;
    NoGt = 0;
    skipNL();
    while (!failed() && !isOp(Close)) {
      E.Kids.push_back(expr());
      skipNL();
      if (!accept(","))
        break;
      skipNL();
    }
    NoGt = Gt;
    expect(Close);
  }
};

//===----------------------------------------------------------------------===//
// Values
//===----------------------------------------------------------------------===//

struct Value {
  std::string S;
  double N = 0;
  enum { Unset, Number, String, Input } K = Unset; // Input: may be a number

  Value() = default;
  Value(double N) : N(N), K(Number) {}
  Value(std::string S) : S(std::move(S)), K(String) {}
};

/// The number at the start of S; *All when nothing but space follows.
double leadingNumber(StringRef S, bool *All = nullptr) {
  size_t I = 0;
  while (I < S.size() && isSpace(S[I]))
    ++I;
  size_t B = I;
  if (I < S.size() && (S[I] == '+' || S[I] == '-'))
    ++I;
  size_t D = 0;
  while (I < S.size() && isDigit(S[I]))
    ++I, ++D;
  if (I < S.size() && S[I] == '.') {
    ++I;
    while (I < S.size() && isDigit(S[I]))
      ++I, ++D;
  }
  if (!D) {
    if (All)
      *All = false;
    return 0;
  }
  if (I < S.size() && (S[I] == 'e' || S[I] == 'E')) {
    size_t J = I + 1;
    if (J < S.size() && (S[J] == '+' || S[J] == '-'))
      ++J;
    if (J < S.size() && isDigit(S[J])) {
      while (J < S.size() && isDigit(S[J]))
        ++J;
      I = J;
    }
  }
  if (All)
    *All = S.substr(I).trim().empty();
  return std::strtod(S.slice(B, I).str().c_str(), nullptr);
}

using Array = std::map<std::string, Value>;

/// A variable of a function: a value, or an array of the caller or its own.
struct Cell {
  Value V;
  std::shared_ptr<Array> A;
};

/// A command that runs while its output is read.
struct Producer {
  llvm::thread T;
  int RC = 0;
};

/// Input that comes as it is asked for.
struct Stream {
  FileRef In; // null once there is no more
  std::string Data;
  size_t Pos = 0;
  std::unique_ptr<Producer> Command;

  Stream() = default;
  Stream(Stream &&) = default;
  ~Stream() {
    if (In && !Command && Pos < Data.size())
      unreadFD(In->fd(), Data.size() - Pos);
    finish();
  }
  /// The exit status of the command. One that still writes gets an error, for
  /// nobody reads that.
  int finish() {
    if (!Command)
      return 0;
    In.reset();
    if (Command->T.joinable())
      Command->T.join();
    return Command->RC;
  }
};

//===----------------------------------------------------------------------===//
// Evaluation
//===----------------------------------------------------------------------===//

class Awk {
public:
  Awk(ShellState &S, Parser &P) : S(S), P(P) {}

  ShellState &S;
  Parser &P;
  std::map<std::string, Cell> Globals;
  Strings Args;
  int Status = 0;

  int run();
  void setVar(const std::string &N, Value V) {
    // $0 has the OFS of the time when a field was changed.
    if (N == "OFS")
      record();
    Cell &C = Globals[N];
    C.V = std::move(V);
    if (N == "NF")
      rebuild(static_cast<int>(num(C.V)));
    else if (N == "FS")
      FS = str(C.V);
  }
  static Value input(StringRef T) {
    Value V;
    V.S = T.str();
    V.K = Value::Input;
    return V;
  }

private:
  enum Flow { Normal, Next, NextFile, Exit, Return, Break, Continue };

  std::string Fs(const char *N) { return str(Globals[N].V); }
  std::string FS = " ";
  std::string RecordFS = " "; // FS when the record was read
  bool Paragraph = false;     // and whether RS was empty
  std::string Record;
  Strings Fields;                // $1...
  std::map<int, Value> Assigned; // what a program put into them
  bool Split = true, Joined = true;
  std::vector<std::vector<Cell>> Frames;
  Value Result;
  bool Fatal = false;
  size_t ArgIndex = 1;
  std::unique_ptr<Stream> Main;
  bool UsedFile = false;
  std::map<std::string, Stream> Readers;                  // files and commands
  std::map<std::string, std::unique_ptr<Writer>> Writers; // files
  /// A command that gets output: it starts when there is enough for it, or when
  /// the program says so.
  struct Consumer {
    std::string Text;
    FileRef To;
    Producer Command;
  };
  std::map<std::string, Consumer> Pipes;
  std::map<std::string, std::shared_ptr<PosixRegex>> Compiled;
  const bool Bytes = byteLocale(S);
  std::string Out;
  std::mt19937 Random{0};
  double Seed = 0;

  void die(const Twine &M) {
    if (Fatal)
      return;
    flush();
    S.fail("awk", M.str());
    Fatal = true;
    Status = 2;
  }
  /// After a fatal error, "exit" or "next" nothing more is evaluated.
  bool stopped() const { return Fatal || Exiting || Pending != Normal; }
  Flow stop() const { return Fatal || Exiting ? Exit : Pending; }
  void flush() {
    if (!Out.empty())
      S.out(Out);
    Out.clear();
    Exiting |= S.Broken; // head has seen enough
  }

  //===--- Conversions ---===//
  static double num(const Value &V) {
    return V.K == Value::Number  ? V.N
           : V.K == Value::Unset ? 0
                                 : leadingNumber(V.S);
  }
  std::string number(double N, const char *Fmt) {
    // Whole numbers are written out.
    if (std::isfinite(N) && N == std::floor(N)) {
      if (std::fabs(N) < 1e16)
        return std::to_string(static_cast<long long>(N));
      char Buf[320];
      std::snprintf(Buf, sizeof(Buf), "%.0f", N);
      return Buf;
    }
    std::string F = Fmt ? Fs(Fmt) : "%.6g";
    if (F.empty())
      F = "%.6g";
    return format(F, {Value(N)});
  }
  std::string str(const Value &V, const char *Fmt = "CONVFMT") {
    return V.K == Value::Number ? number(V.N, Fmt) : V.S;
  }
  static bool numeric(const Value &V) {
    if (V.K == Value::Number || V.K == Value::Unset)
      return true;
    bool All = false;
    if (V.K == Value::Input)
      leadingNumber(V.S, &All);
    return All;
  }
  bool truth(const Value &V) {
    if (V.K == Value::String || (V.K == Value::Input && !numeric(V)))
      return !V.S.empty();
    return num(V) != 0;
  }

  //===--- Regular expressions ---===//
  PosixRegex &regex(const std::string &T) {
    auto &R = Compiled[T];
    if (R)
      return *R;
    const unsigned Flags = PosixRegex::Extended | PosixRegex::Escapes |
                           PosixRegex::AwkBrackets |
                           (Bytes ? unsigned(PosixRegex::Bytes) : 0u);
    std::string Err;
    R = PosixRegex::compile(T, Flags, &Err);
    if (!R) {
      die("bad regular expression /" + T + "/: " + Err);
      R = PosixRegex::compile("", Flags, &Err);
    }
    return *R;
  }
  std::string regexText(Expr &E) {
    return E.K == Expr::Match ? E.S : str(eval(E));
  }

  //===--- Records and fields ---===//
  void splitRecord() {
    if (Split)
      return;
    Split = true;
    Fields = splitText(Record, RecordFS, false, Paragraph);
    Globals["NF"].V = Value(static_cast<double>(Fields.size()));
  }
  /// Lines: a newline separates as well.
  Strings splitText(StringRef T, const std::string &Sep, bool IsRegex,
                    bool Lines = false) {
    Strings R;
    if (T.empty())
      return R;
    if (Sep == " " && !IsRegex) {
      for (size_t I = 0; I < T.size();) {
        while (I < T.size() && isSpace(T[I]))
          ++I;
        size_t B = I;
        while (I < T.size() && !isSpace(T[I]))
          ++I;
        if (I > B)
          R.push_back(T.slice(B, I).str());
      }
      return R;
    }
    if (Sep.empty()) {
      for (size_t I = 0; I < T.size();) {
        size_t B = I;
        if (Bytes)
          ++I;
        else
          decodeChar(T, I);
        R.push_back(T.slice(B, I).str());
      }
      return R;
    }
    if (Sep.size() == 1 && !IsRegex) {
      size_t B = 0;
      for (size_t I = 0; I <= T.size(); ++I)
        if (I == T.size() || T[I] == Sep[0] || (Lines && T[I] == '\n')) {
          R.push_back(T.slice(B, I).str());
          B = I + 1;
        }
      return R;
    }
    PosixRegex &X = regex(Lines ? "(" + Sep + ")|\n" : Sep);
    size_t B = 0, I = 0;
    SmallVector<StringRef, 4> M;
    while (I < T.size() && X.match(T, I, &M)) {
      size_t At = M[0].data() - T.data();
      if (M[0].empty()) {
        I = At;
        if (I < T.size())
          decodeChar(T, I);
        continue;
      }
      R.push_back(T.slice(B, At).str());
      B = I = At + M[0].size();
    }
    R.push_back(T.substr(B).str());
    return R;
  }
  void setRecord(std::string T) {
    Assigned.clear();
    Record = std::move(T);
    RecordFS = FS;
    Paragraph = Fs("RS").empty();
    Split = false;
    Joined = true;
  }
  const std::string &record() {
    if (!Joined) {
      Record = llvm::join(Fields, Fs("OFS"));
      Joined = true;
    }
    return Record;
  }
  void rebuild(int N) {
    // NF was assigned.
    double Keep = N;
    splitRecord();
    Globals["NF"].V = Value(Keep);
    Fields.resize(std::max(N, 0));
    Assigned.erase(Assigned.upper_bound(std::max(N, 0)), Assigned.end());
    Assigned.erase(0);
    Joined = false;
  }
  Value field(int N) {
    if (N < 0) {
      die("attempt to access field " + Twine(N));
      return Value();
    }
    if (auto It = Assigned.find(N); It != Assigned.end())
      return It->second;
    if (N == 0)
      return input(record());
    splitRecord();
    return static_cast<size_t>(N) <= Fields.size() ? input(Fields[N - 1])
                                                   : Value();
  }
  void setField(int N, const Value &V) {
    if (N == 0) {
      setRecord(str(V));
      Assigned[0] = V;
      return;
    }
    if (N < 0)
      return die("attempt to access field " + Twine(N));
    splitRecord();
    if (static_cast<size_t>(N) > Fields.size()) {
      Fields.resize(N);
      Globals["NF"].V = Value(static_cast<double>(N));
    }
    Fields[N - 1] = str(V);
    // It stays the string or the number that it was given.
    Assigned.erase(0);
    Assigned[N] = V;
    Joined = false;
  }

  /// Reads more of the input; false at its end.
  bool fill(Stream &St) {
    if (!St.In)
      return false;
    flush();
    St.Data.erase(0, St.Pos);
    St.Pos = 0;
    char Buf[32768];
    long N = readFD(St.In->fd(), Buf, sizeof(Buf));
    if (N <= 0) {
      St.In.reset();
      return false;
    }
    St.Data.append(Buf, N);
    return true;
  }
  bool readRecord(Stream &St, std::string &R) {
    const std::string RS = Fs("RS");
    auto Rest = [&] { return StringRef(St.Data).substr(St.Pos); };
    // Paragraphs: blank lines in front count for nothing.
    if (RS.empty())
      do
        St.Pos += Rest().find_first_not_of('\n') == StringRef::npos
                      ? Rest().size()
                      : Rest().find_first_not_of('\n');
      while (Rest().empty() && fill(St));
    if (Rest().empty() && !fill(St))
      return false;
    size_t E, L = 1, From = 0;
    for (;; From = Rest().size(), fill(St)) {
      StringRef D = Rest();
      if (RS.empty()) {
        E = D.find("\n\n", From ? From - 1 : 0);
        L = 2;
      } else if (RS.size() == 1) {
        E = D.find(RS[0], From);
      } else {
        SmallVector<StringRef, 4> M;
        E = StringRef::npos;
        if (regex(RS).match(D, 0, &M) && !M[0].empty()) {
          E = M[0].data() - D.data();
          L = M[0].size();
          // It may go on in what is not read yet.
          if (E + L == D.size() && St.In)
            E = StringRef::npos;
        }
      }
      if (E != StringRef::npos || !St.In)
        break;
    }
    R = Rest().take_front(E).str();
    St.Pos += E == StringRef::npos ? Rest().size() : E + L;
    if (RS.empty() && E == StringRef::npos && StringRef(R).ends_with("\n"))
      R.pop_back();
#ifdef _WIN32
    // Text files may have Windows line ends.
    if (RS == "\n" && StringRef(R).ends_with("\r"))
      R.pop_back();
#endif
    return true;
  }

  bool openNext() {
    while (true) {
      std::string N;
      Array &V = *arrayOf("ARGV");
      double C = num(Globals["ARGC"].V);
      if (ArgIndex >= C) {
        if (UsedFile)
          return false;
        N = "-";
      } else {
        auto It = V.find(std::to_string(ArgIndex++));
        if (It == V.end())
          continue;
        N = str(It->second);
        if (N.empty())
          continue;
        size_t Eq = N.find('=');
        if (Eq != std::string::npos && isName(StringRef(N).take_front(Eq))) {
          setVar(N.substr(0, Eq), input(Parser::unescape(N.substr(Eq + 1))));
          continue;
        }
      }
      UsedFile = true;
      auto St = std::make_unique<Stream>();
      std::string Err;
      St->In = openInput(S, N, &Err);
      if (!St->In && N != "-") {
        flush();
        S.fail("awk", N + ": " + Err);
        Status = 2;
        continue;
      }
      Globals["FILENAME"].V = input(N);
      Globals["FNR"].V = Value(0.0);
      Main = std::move(St);
      return true;
    }
  }
  bool mainRecord(std::string &R) {
    while (true) {
      if (!Main && !openNext())
        return false;
      bool Got = readRecord(*Main, R);
      if (std::error_code EC = takeReadError()) {
        die("error reading input file " + str(Globals["FILENAME"].V) + ": " +
            EC.message());
        return false;
      }
      if (Got) {
        Globals["NR"].V = Value(num(Globals["NR"].V) + 1);
        Globals["FNR"].V = Value(num(Globals["FNR"].V) + 1);
        return true;
      }
      Main.reset();
    }
  }

  //===--- Variables ---===//
  std::shared_ptr<Array> &arrayOf(const std::string &N) {
    auto &A = Globals[N].A;
    if (!A)
      A = std::make_shared<Array>();
    return A;
  }
  Array &array(const Expr &E) {
    bool Local = E.K == Expr::Local || (E.K == Expr::Index && E.Op == "local");
    if (!Local)
      return *arrayOf(E.S);
    auto &A = Frames.back()[E.Slot].A;
    if (!A)
      A = std::make_shared<Array>();
    return *A;
  }
  std::string subscript(Expr &E, size_t From) {
    std::string K;
    for (size_t I = From; I < E.Kids.size(); ++I) {
      if (I > From)
        K += Fs("SUBSEP");
      K += str(eval(*E.Kids[I]));
    }
    return K;
  }
  // Where an assignment goes.  Its subscript or field number is evaluated once,
  // also when the old value is read first.
  struct Place {
    std::string Key;
    int Field = 0;
  };
  Place place(Expr &E) {
    Place P;
    if (E.K == Expr::Index)
      P.Key = subscript(E, 0);
    else if (E.K == Expr::Field)
      P.Field = static_cast<int>(num(eval(*E.Kids[0])));
    return P;
  }
  Value load(Expr &E) { return load(E, place(E)); }
  Value load(Expr &E, const Place &P) {
    switch (E.K) {
    case Expr::Var:
      if (E.S == "NF")
        splitRecord();
      return Globals[E.S].V;
    case Expr::Local:
      return Frames.back()[E.Slot].V;
    case Expr::Index:
      return array(E)[P.Key];
    case Expr::Field:
      return field(P.Field);
    default:
      return Value();
    }
  }
  void store(Expr &E, Value V) { store(E, place(E), std::move(V)); }
  void store(Expr &E, const Place &P, Value V) {
    if (stopped())
      return;
    switch (E.K) {
    case Expr::Var:
      setVar(E.S, std::move(V));
      break;
    case Expr::Local:
      Frames.back()[E.Slot].V = std::move(V);
      break;
    case Expr::Index:
      array(E)[P.Key] = std::move(V);
      break;
    case Expr::Field:
      setField(P.Field, V);
      break;
    default:
      die("assignment to something that is not a variable");
    }
  }

  //===--- Input and output ---===//
  /// What a command gets as its files, after all output so far.
  void commandFiles(FileRef (&FDs)[3]) {
    flush();
    for (auto &W : Writers)
      W.second->flush();
    for (int I = 0; I < 3; ++I) {
      auto It = S.FDs.find(I);
      if (It != S.FDs.end())
        FDs[I] = It->second;
    }
  }
  int runCommand(const std::string &Cmd) {
    feedAll();
    FileRef FDs[3];
    commandFiles(FDs);
    return runShellScript(Cmd, S.Cwd, S.envStrings(), FDs);
  }
  void run(const std::string &Cmd, FileRef (&FDs)[3], Producer &P) {
    P.T = llvm::thread([Cmd, &RC = P.RC, Cwd = S.Cwd, Env = S.envStrings(),
                        In = std::move(FDs[0]), Out = std::move(FDs[1]),
                        Err = std::move(FDs[2])]() mutable {
      FileRef FDs[3] = {std::move(In), std::move(Out), std::move(Err)};
      RC = runShellScript(Cmd, Cwd, Env, FDs);
    });
  }
  /// Gives a command what there is for it; false if it takes no more.
  bool feed(const std::string &Cmd, Consumer &C) {
    if (!C.Command.T.joinable()) {
      FileRef FDs[3];
      commandFiles(FDs);
      if (!makePipe(FDs[0], C.To)) {
        die("can't redirect to " + Cmd);
        return false;
      }
      run(Cmd, FDs, C.Command);
    }
    bool Ok = writeFD(C.To->fd(), C.Text);
    C.Text.clear();
    return Ok;
  }
  void feedAll() {
    for (auto &C : Pipes)
      feed(C.first, C.second);
  }
  /// Starts a command whose output is read.
  Stream startCommand(const std::string &Cmd) {
    feedAll();
    FileRef FDs[3];
    commandFiles(FDs);
    Stream St;
    makePipe(St.In, FDs[1]);
    St.Command = std::make_unique<Producer>();
    run(Cmd, FDs, *St.Command);
    return St;
  }
  void write(const std::string &Redir, const std::string &To,
             const std::string &Text) {
    if (Redir.empty() || To == "/dev/stdout") {
      Out += Text;
      if (Out.size() > 65536)
        flush();
      return;
    }
    if (Redir == "|") {
      Consumer &C = Pipes[To];
      C.Text += Text;
      // Who writes without an end must not go on.
      if (C.Text.size() > 65536 && !feed(To, C))
        die("can't write to \"" + To + "\": broken pipe");
      return;
    }
    if (To == "/dev/stderr") {
      flush();
      S.err(Text);
      return;
    }
    auto &W = Writers[To];
    if (!W) {
      std::string Err;
      FileRef F =
          S.open(To, Redir == ">" ? OpenMode::Write : OpenMode::Append, &Err);
      if (!F) {
        Writers.erase(To);
        return die("can't redirect to " + To + ": " + Err);
      }
      W = std::make_unique<Writer>(F);
    }
    W->put(Text);
    checkWriter(To, *W);
  }
  void checkWriter(const std::string &N, Writer &W) {
    if (W.Error && W.Error != std::errc::broken_pipe)
      die("can't write to " + N + ": " + W.Error.message());
  }
  /// N is a copy, for it may be the key of what goes away.
  int close(const std::string N) {
    int RC = -1;
    auto Rd = Readers.find(N);
    if (Rd != Readers.end()) {
      RC = Rd->second.finish();
      Readers.erase(Rd);
    }
    auto W = Writers.find(N);
    if (W != Writers.end()) {
      W->second->flush();
      checkWriter(N, *W->second);
      RC = W->second->Error ? -1 : 0;
      Writers.erase(W);
    }
    auto It = Pipes.find(N);
    if (It != Pipes.end()) {
      flush();
      feed(N, It->second);
      It->second.To.reset();
      if (It->second.Command.T.joinable())
        It->second.Command.T.join();
      RC = It->second.Command.RC;
      Pipes.erase(It);
    }
    return RC;
  }
  /// N: a file or command, or all if it is empty.
  int flushOutput(const std::string &N) {
    if (N.empty() || N == "/dev/stdout")
      flush();
    if (N.empty())
      feedAll();
    for (auto &W : Writers)
      if (N.empty() || W.first == N) {
        W.second->flush();
        checkWriter(W.first, *W.second);
      }
    auto It = Pipes.find(N);
    if (It != Pipes.end())
      feed(N, It->second);
    return N.empty() || Writers.count(N) || It != Pipes.end() ||
                   N == "/dev/stdout" || N == "/dev/stderr"
               ? 0
               : -1;
  }

  //===--- printf ---===//
  static constexpr int MaxWidth = 1 << 28;
  /// What fits into a long long.
  static double clamp(double V) {
    return std::isnan(V) ? 0 : std::min(std::max(V, -9.2e18), 9.2e18);
  }
  std::string format(const std::string &F, const std::vector<Value> &A) {
    std::string R;
    size_t Next = 0;
    auto Arg = [&]() { return Next < A.size() ? A[Next++] : Value(); };
    for (size_t I = 0; I < F.size(); ++I) {
      if (F[I] != '%') {
        R += F[I];
        continue;
      }
      if (I + 1 < F.size() && F[I + 1] == '%') {
        R += '%';
        ++I;
        continue;
      }
      std::string Spec = "%";
      size_t J = I + 1;
      auto Number = [&] {
        int N = 0;
        if (J < F.size() && F[J] == '*') {
          N = static_cast<int>(clamp(num(Arg())));
          ++J;
        }
        while (J < F.size() && isDigit(F[J]))
          N = std::min(N * 10 + (F[J++] - '0'), MaxWidth);
        N = std::min(std::max(N, -MaxWidth), MaxWidth);
        return N;
      };
      // "'" separates thousands in some languages, but not in this one.
      for (; J < F.size() && StringRef("-+ #0'").contains(F[J]); ++J)
        if (F[J] != '\'')
          Spec += F[J];
      int Width = Number(), Prec = -1;
      if (Width)
        Spec += std::to_string(Width);
      if (J < F.size() && F[J] == '.') {
        ++J;
        Prec = Number();
        if (Prec >= 0)
          Spec += "." + std::to_string(Prec);
      }
      while (J < F.size() && StringRef("hlLqjzt").contains(F[J]))
        ++J;
      if (J >= F.size()) {
        R += F.substr(I);
        break;
      }
      char C = F[J];
      auto Put = [&](auto V) {
        int N = std::snprintf(nullptr, 0, Spec.c_str(), V);
        if (N <= 0)
          return;
        std::string B(N + 1, 0);
        std::snprintf(&B[0], N + 1, Spec.c_str(), V);
        B.pop_back();
        R += B;
      };
      // Width and precision count characters.
      auto Text = [&](StringRef T) {
        if (Prec >= 0)
          T = textSlice(T, 0, Prec, Bytes);
        size_t N = textLength(T, Bytes), W = std::abs(Width);
        std::string Fill(W > N ? W - N : 0, ' ');
        bool Left = Width < 0 || StringRef(Spec).contains('-');
        R += Left ? T.str() + Fill : Fill + T.str();
      };
      switch (C) {
      case 'd':
      case 'i':
      case 'o':
      case 'x':
      case 'X':
      case 'u': {
        double V = num(Arg());
        if (clamp(V) == V) {
          Spec += "ll";
          Spec += C;
          Put(static_cast<long long>(V));
        } else {
          // Too large for an integer, or no number at all.
          Spec.erase(std::find(Spec.begin(), Spec.end(), '.'), Spec.end());
          Spec += std::isfinite(V) ? ".0f" : "f";
          Put(V);
        }
        break;
      }
      case 'e':
      case 'E':
      case 'f':
      case 'F':
      case 'g':
      case 'G':
      case 'a':
      case 'A':
        Spec += C;
        Put(num(Arg()));
        break;
      case 'c': {
        Value V = Arg();
        std::string T;
        // Input that looks like a number is one.
        double Code = clamp(num(V));
        if (V.K == Value::String || !numeric(V))
          T = textSlice(V.S, 0, 1, Bytes).str();
        else if (Bytes)
          T = static_cast<char>(static_cast<int>(Code));
        else
          encodeChar(static_cast<unsigned>(Code), T);
        if (T.empty())
          T = std::string(1, '\0');
        Prec = -1;
        Text(T);
        break;
      }
      case 's':
        Text(str(Arg()));
        break;
      default:
        R += F.substr(I, J + 1 - I);
      }
      I = J;
    }
    return R;
  }

  //===--- Expressions ---===//
  int compare(const Value &A, const Value &B) {
    if (numeric(A) && numeric(B)) {
      double X = num(A), Y = num(B);
      return X < Y ? -1 : X > Y;
    }
    return StringRef(str(A)).compare(str(B));
  }
  double arith(StringRef Op, double A, double B) {
    if (Op == "+")
      return A + B;
    if (Op == "-")
      return A - B;
    if (Op == "*")
      return A * B;
    if (Op == "^")
      return std::pow(A, B);
    if (B == 0) {
      die("division by zero");
      return 0;
    }
    return Op == "/" ? A / B : std::fmod(A, B);
  }

  unsigned Depth = 0;

  Value eval(Expr &E) {
    if (stopped())
      return Value();
    SaveAndRestore<unsigned> Level(Depth, Depth + 1);
    if (Depth > 100000) {
      die("expressions go too deep; does a function call itself for ever?");
      return Value();
    }
    switch (E.K) {
    case Expr::Num:
      return Value(E.N);
    case Expr::Str:
      return Value(E.S);
    case Expr::Match:
      return Value(regex(E.S).match(record()) ? 1.0 : 0.0);
    case Expr::Var:
    case Expr::Local:
    case Expr::Index:
    case Expr::Field:
      return load(E);
    case Expr::Group: {
      if (E.Kids.size() == 1)
        return eval(*E.Kids[0]);
      return Value(subscript(E, 0));
    }
    case Expr::Assign: {
      Value V = eval(*E.Kids[1]);
      Place To = place(*E.Kids[0]);
      if (!E.Op.empty())
        V = Value(arith(E.Op, num(load(*E.Kids[0], To)), num(V)));
      store(*E.Kids[0], To, V);
      return V;
    }
    case Expr::Cond:
      return eval(*E.Kids[truth(eval(*E.Kids[0])) ? 1 : 2]);
    case Expr::And:
      return Value(truth(eval(*E.Kids[0])) && truth(eval(*E.Kids[1])) ? 1.0
                                                                      : 0.0);
    case Expr::Or:
      return Value(truth(eval(*E.Kids[0])) || truth(eval(*E.Kids[1])) ? 1.0
                                                                      : 0.0);
    case Expr::In: {
      std::string K = subscript(E, 1);
      return Value(array(*E.Kids[0]).count(K) ? 1.0 : 0.0);
    }
    case Expr::RegMatch: {
      std::string T = str(eval(*E.Kids[0]));
      bool M = regex(regexText(*E.Kids[1])).match(T);
      return Value(M == (E.Op == "~") ? 1.0 : 0.0);
    }
    case Expr::Not:
      return Value(truth(eval(*E.Kids[0])) ? 0.0 : 1.0);
    case Expr::Neg:
      return Value(-num(eval(*E.Kids[0])));
    case Expr::Plus:
      return Value(num(eval(*E.Kids[0])));
    case Expr::Binary: {
      Value A = eval(*E.Kids[0]), B = eval(*E.Kids[1]);
      StringRef Op = E.Op;
      if (Op == "<" || Op == ">" || Op == "<=" || Op == ">=" || Op == "==" ||
          Op == "!=") {
        int C = compare(A, B);
        bool R = Op == "<"    ? C < 0
                 : Op == ">"  ? C > 0
                 : Op == "<=" ? C <= 0
                 : Op == ">=" ? C >= 0
                 : Op == "==" ? C == 0
                              : C != 0;
        return Value(R ? 1.0 : 0.0);
      }
      return Value(arith(Op, num(A), num(B)));
    }
    case Expr::Concat: {
      std::string A = str(eval(*E.Kids[0]));
      return Value(A + str(eval(*E.Kids[1])));
    }
    case Expr::PreInc: {
      Place To = place(*E.Kids[0]);
      Value V(num(load(*E.Kids[0], To)) + E.N);
      store(*E.Kids[0], To, V);
      return V;
    }
    case Expr::PostInc: {
      Place To = place(*E.Kids[0]);
      double Old = num(load(*E.Kids[0], To));
      store(*E.Kids[0], To, Value(Old + E.N));
      return Value(Old);
    }
    case Expr::Getline:
      return getline(E);
    case Expr::Call:
      return call(E);
    case Expr::Builtin:
      return builtin(E);
    }
    return Value();
  }

  Value getline(Expr &E) {
    std::string R;
    Expr *To = E.Kids.size() > 1 ? E.Kids[1].get() : nullptr;
    Place At = To ? place(*To) : Place(); // also when there is no more input
    if (stopped())
      return Value();
    if (E.Op.empty()) {
      if (!mainRecord(R))
        return Value(0.0);
    } else {
      std::string N = str(eval(*E.Kids[0]));
      if (stopped())
        return Value();
      auto It = Readers.find(N);
      if (It == Readers.end()) {
        if (E.Op == "|") {
          It = Readers.emplace(N, startCommand(N)).first;
        } else {
          Stream St;
          std::string Err;
          if (St.In = openInput(S, N, &Err); !St.In)
            return Value(-1.0);
          It = Readers.emplace(N, std::move(St)).first;
        }
      }
      bool Got = readRecord(It->second, R);
      if (takeReadError())
        return Value(-1.0);
      if (!Got)
        return Value(0.0);
    }
    if (To)
      store(*To, At, input(R));
    else
      setRecord(std::move(R));
    return Value(1.0);
  }

  Value call(Expr &E) {
    auto It = P.Funcs.find(E.S);
    if (It == P.Funcs.end()) {
      die("function " + E.S + " is not defined");
      return Value();
    }
    Function &F = It->second;
    if (Frames.size() > 5000) {
      die("function calls are nested too deeply");
      return Value();
    }
    if (E.Kids.size() > F.Params.size()) {
      die("function " + E.S + " called with too many arguments");
      return Value();
    }
    std::vector<Cell> Frame(F.Params.size());
    std::vector<std::pair<size_t, Expr *>> Maybe;
    for (size_t I = 0; I < E.Kids.size(); ++I) {
      Expr &A = *E.Kids[I];
      if (A.K == Expr::Var || A.K == Expr::Local) {
        // An array goes by reference, also one that does not exist yet.
        Cell &C = A.K == Expr::Var ? Globals[A.S] : Frames.back()[A.Slot];
        if (A.K == Expr::Var && A.S == "NF")
          splitRecord();
        Frame[I].V = C.V;
        if (!C.A && C.V.K == Value::Unset)
          C.A = std::make_shared<Array>();
        Frame[I].A = C.A;
      } else {
        Frame[I].V = eval(A);
      }
    }
    if (stopped())
      return Value();
    Frames.push_back(std::move(Frame));
    Result = Value();
    Flow R = exec(*F.Body);
    Frames.pop_back();
    if (R == Exit)
      Exiting = true;
    else if (R == Next || R == NextFile)
      Pending = R;
    Value V = std::move(Result);
    Result = Value();
    return V;
  }
  bool Exiting = false;
  Flow Pending = Normal; // "next" or "nextfile" in a function

  Value substitute(Expr &E, bool Global) {
    if (E.Kids.size() < 2) {
      die(E.S + ": not enough arguments");
      return Value();
    }
    std::string Re = regexText(*E.Kids[0]);
    std::string With = str(eval(*E.Kids[1]));
    Expr *To = E.Kids.size() > 2 ? E.Kids[2].get() : nullptr;
    if (stopped())
      return Value();
    bool Assignable = To && (To->K == Expr::Var || To->K == Expr::Local ||
                             To->K == Expr::Index || To->K == Expr::Field);
    Place At = Assignable ? place(*To) : Place();
    std::string T = !To          ? record()
                    : Assignable ? str(load(*To, At))
                                 : str(eval(*To));
    PosixRegex &X = regex(Re);
    std::string R;
    StringRef In = T;
    size_t Pos = 0, Copied = 0, LastEnd = StringRef::npos;
    unsigned Count = 0;
    SmallVector<StringRef, 4> M;
    while (!Fatal && Pos <= In.size() && X.match(In, Pos, &M)) {
      size_t B = M[0].data() - In.data(), End = B + M[0].size();
      // No empty match right after the last one.
      if (B != End || B != LastEnd) {
        ++Count;
        R += In.slice(Copied, B);
        Copied = End;
        for (size_t J = 0; J < With.size(); ++J) {
          if (With[J] == '\\' && J + 1 < With.size() &&
              (With[J + 1] == '&' || With[J + 1] == '\\'))
            R += With[++J];
          else if (With[J] == '&')
            R += M[0];
          else
            R += With[J];
        }
        if (!Global)
          break;
      }
      LastEnd = Pos = End;
      if (B == End) {
        if (Pos >= In.size())
          break;
        decodeChar(In, Pos);
      }
    }
    R += In.substr(Copied);
    if (Count) {
      if (!To)
        setRecord(R);
      else
        store(*To, At, Value(R));
    }
    return Value(static_cast<double>(Count));
  }

  double length(StringRef T) const {
    return static_cast<double>(textLength(T, Bytes));
  }
  Value builtin(Expr &E) {
    StringRef N = E.S;
    if (N == "sub" || N == "gsub")
      return substitute(E, N == "gsub");
    if (N == "length") {
      if (E.Kids.empty())
        return Value(length(record()));
      Expr &A = *E.Kids[0];
      if (A.K == Expr::Var || A.K == Expr::Local) {
        Cell &C = A.K == Expr::Var ? Globals[A.S] : Frames.back()[A.Slot];
        if (C.A && C.V.K == Value::Unset)
          return Value(static_cast<double>(C.A->size()));
      }
      return Value(length(str(eval(A))));
    }
    if (N == "split") {
      if (E.Kids.size() < 2) {
        die("split: not enough arguments");
        return Value();
      }
      std::string T = str(eval(*E.Kids[0]));
      bool IsRegex = E.Kids.size() > 2 && E.Kids[2]->K == Expr::Match;
      std::string Sep = E.Kids.size() > 2 ? regexText(*E.Kids[2]) : FS;
      if (stopped())
        return Value();
      Strings F = splitText(T, Sep, IsRegex);
      Array &A = array(*E.Kids[1]);
      A.clear();
      for (size_t I = 0; I < F.size(); ++I)
        A[std::to_string(I + 1)] = input(F[I]);
      return Value(static_cast<double>(F.size()));
    }
    if (N == "match") {
      if (E.Kids.size() < 2) {
        die("match: not enough arguments");
        return Value();
      }
      std::string T = str(eval(*E.Kids[0]));
      SmallVector<StringRef, 4> M;
      double Start = 0, Len = -1;
      StringRef TR = T;
      if (regex(regexText(*E.Kids[1])).match(TR, 0, &M)) {
        Start = length(TR.take_front(M[0].data() - TR.data())) + 1;
        Len = length(M[0]);
      }
      Globals["RSTART"].V = Value(Start);
      Globals["RLENGTH"].V = Value(Len);
      return Value(Start);
    }
    std::vector<Value> A;
    for (ExprRef &K : E.Kids)
      A.push_back(eval(*K));
    if (stopped())
      return Value();
    auto Arg = [&](size_t I) { return I < A.size() ? A[I] : Value(); };
    if (N == "substr") {
      std::string T = str(Arg(0));
      // A start before the text is its start, with the whole length.
      double B = std::max(std::trunc(num(Arg(1))), 1.0);
      double End = A.size() > 2 ? B + std::trunc(num(Arg(2)))
                                : static_cast<double>(T.size()) + 1;
      End = std::min(End, static_cast<double>(T.size()) + 1);
      if (!(End > B))
        return Value(std::string());
      return Value(textSlice(T, static_cast<size_t>(B) - 1,
                             static_cast<size_t>(End - B), Bytes)
                       .str());
    }
    if (N == "index") {
      std::string T = str(Arg(0));
      size_t I = T.find(str(Arg(1)));
      return Value(I == std::string::npos
                       ? 0.0
                       : length(StringRef(T).take_front(I)) + 1);
    }
    if (N == "sprintf") {
      std::string F = str(Arg(0));
      if (!A.empty())
        A.erase(A.begin());
      return Value(format(F, A));
    }
    if (N == "tolower" || N == "toupper") {
      std::string T = str(Arg(0)), R;
      if (Bytes)
        return Value(N == "tolower" ? StringRef(T).lower()
                                    : StringRef(T).upper());
      for (size_t I = 0; I < T.size();) {
        unsigned C = decodeChar(T, I);
        encodeChar(N == "tolower" ? lowerChar(C) : upperChar(C), R);
      }
      return Value(std::move(R));
    }
    if (N == "int")
      return Value(std::trunc(num(Arg(0))));
    if (N == "sin")
      return Value(std::sin(num(Arg(0))));
    if (N == "cos")
      return Value(std::cos(num(Arg(0))));
    if (N == "atan2")
      return Value(std::atan2(num(Arg(0)), num(Arg(1))));
    if (N == "exp")
      return Value(std::exp(num(Arg(0))));
    if (N == "log")
      return Value(std::log(num(Arg(0))));
    if (N == "sqrt")
      return Value(std::sqrt(num(Arg(0))));
    if (N == "rand")
      return Value(Random() / 4294967296.0);
    if (N == "srand") {
      double Old = Seed;
      Seed = A.empty()
                 ? static_cast<double>(
                       std::chrono::duration_cast<std::chrono::seconds>(
                           std::chrono::system_clock::now().time_since_epoch())
                           .count())
                 : num(A[0]);
      Random.seed(static_cast<unsigned>(static_cast<long long>(Seed)));
      return Value(Old);
    }
    if (N == "system")
      return Value(static_cast<double>(runCommand(str(Arg(0)))));
    if (N == "close")
      return Value(static_cast<double>(close(str(Arg(0)))));
    if (N == "fflush")
      return Value(static_cast<double>(flushOutput(str(Arg(0)))));
    return Value(0.0);
  }

  //===--- Statements ---===//
  Flow exec(Stmt &N) {
    if (stopped())
      return stop();
    switch (N.K) {
    case Stmt::Block:
      for (StmtRef &K : N.Kids)
        if (Flow F = exec(*K))
          return F;
      break;
    case Stmt::ExprS:
      eval(*N.E[0]);
      break;
    case Stmt::Print: {
      std::string T;
      if (N.E.empty())
        T = record();
      for (size_t I = 0; I < N.E.size(); ++I) {
        if (I)
          T += Fs("OFS");
        T += str(eval(*N.E[I]), "OFMT");
      }
      T += Fs("ORS");
      std::string To = N.To ? str(eval(*N.To)) : "";
      if (!stopped())
        write(N.Redir, To, T);
      break;
    }
    case Stmt::Printf: {
      std::vector<Value> A;
      for (ExprRef &E : N.E)
        A.push_back(eval(*E));
      if (A.empty()) {
        die("printf: no format");
        break;
      }
      std::string F = str(A[0]);
      A.erase(A.begin());
      std::string To = N.To ? str(eval(*N.To)) : "";
      std::string T = format(F, A);
      if (!stopped())
        write(N.Redir, To, T);
      break;
    }
    case Stmt::If:
      // exec() does nothing when the condition ended it all.
      if (truth(eval(*N.E[0])))
        return exec(*N.Kids[0]);
      if (N.Kids.size() > 1)
        return exec(*N.Kids[1]);
      break;
    case Stmt::While:
    case Stmt::Do:
    case Stmt::For: {
      if (N.K == Stmt::For && N.Kids[0])
        exec(*N.Kids[0]);
      Stmt &Body = *N.Kids[N.K == Stmt::For ? 2 : 0];
      bool First = N.K == Stmt::Do;
      while (!stopped()) {
        if (!First && N.E[0] && !truth(eval(*N.E[0])))
          break;
        First = false;
        Flow F = exec(Body);
        if (F == Break)
          break;
        if (F != Normal && F != Continue)
          return F;
        if (N.K == Stmt::For && N.Kids[1])
          exec(*N.Kids[1]);
      }
      break;
    }
    case Stmt::ForIn: {
      Strings Keys;
      for (auto &K : array(*N.E[1]))
        Keys.push_back(K.first);
      // Numbers in order, as most programs expect.
      llvm::stable_sort(Keys, [](const std::string &A, const std::string &B) {
        long long X, Y;
        bool XN = !StringRef(A).getAsInteger(10, X),
             YN = !StringRef(B).getAsInteger(10, Y);
        if (XN && YN)
          return X < Y;
        return XN != YN ? XN : A < B;
      });
      for (const std::string &K : Keys) {
        if (!array(*N.E[1]).count(K))
          continue;
        store(*N.E[0], Value(K)); // a string, also when it is a number
        Flow F = exec(*N.Kids[0]);
        if (F == Break)
          break;
        if (F != Normal && F != Continue)
          return F;
      }
      break;
    }
    case Stmt::Next:
      return Next;
    case Stmt::NextFile:
      return NextFile;
    case Stmt::Break:
      return Break;
    case Stmt::Continue:
      return Continue;
    case Stmt::Exit:
      if (!N.E.empty()) {
        int Code = static_cast<int>(num(eval(*N.E[0])));
        if (stopped())
          break;
        Status = Code;
      }
      return Exit;
    case Stmt::Return:
      Result = N.E.empty() ? Value() : eval(*N.E[0]);
      if (stopped())
        break;
      return Return;
    case Stmt::Delete: {
      Expr &E = *N.E[0];
      if (E.K == Expr::Index) {
        std::string K = subscript(E, 0);
        if (!stopped())
          array(E).erase(K);
      } else
        array(E).clear();
      break;
    }
    }
    return stop();
  }

  /// False when the program ends.
  bool rules(int Kind) {
    for (Rule &R : P.Rules) {
      if (stopped())
        break;
      if (Kind != Rule::Always && R.K != Kind)
        continue;
      if (Kind == Rule::Always) {
        if (R.K == Rule::Begin || R.K == Rule::End)
          continue;
        if (R.K == Rule::Pattern && !truth(eval(*R.A)))
          continue;
        if (R.K == Rule::Range) {
          if (!R.Active && !truth(eval(*R.A)))
            continue;
          R.Active = !truth(eval(*R.B));
        }
      }
      if (stopped())
        break;
      if (!R.Body) {
        write("", "", record() + Fs("ORS"));
        continue;
      }
      switch (exec(*R.Body)) {
      case Exit:
        return false;
      case Next:
        Pending = Normal;
        return true;
      case NextFile:
        Pending = Normal;
        Main.reset();
        return true;
      default:
        break;
      }
    }
    Flow F = stop();
    Pending = Normal;
    if (F == NextFile)
      Main.reset();
    return F != Exit;
  }
};

int Awk::run() {
  static const std::pair<const char *, const char *> Defaults[] = {
      {"FS", " "},        {"OFS", " "},        {"ORS", "\n"},   {"RS", "\n"},
      {"SUBSEP", "\x1c"}, {"CONVFMT", "%.6g"}, {"OFMT", "%.6g"}};
  for (auto &D : Defaults)
    if (!Globals.count(D.first))
      Globals[D.first].V = Value(std::string(D.second));
  FS = Fs("FS");
  for (const char *N : {"NR", "FNR", "NF", "RSTART"})
    if (!Globals.count(N)) // -v NR=10
      Globals[N].V = Value(0.0);
  Globals["RLENGTH"].V = Value(-1.0);
  Globals["ARGC"].V = Value(static_cast<double>(Args.size()));
  for (size_t I = 0; I < Args.size(); ++I)
    (*arrayOf("ARGV"))[std::to_string(I)] = input(Args[I]);
  for (const std::string &E : S.envStrings()) {
    auto [N, V] = StringRef(E).split('=');
    (*arrayOf("ENVIRON"))[N.str()] = input(V);
  }
  bool Go = rules(Rule::Begin);
  bool Main = false, End = false;
  for (const Rule &R : P.Rules) {
    End |= R.K == Rule::End;
    Main |= R.K != Rule::Begin && R.K != Rule::End;
  }
  if (Go && (Main || End)) {
    std::string R;
    while (Go && mainRecord(R)) {
      setRecord(std::move(R));
      R.clear();
      Go = rules(Rule::Always);
    }
  }
  // "exit" still runs the END actions.
  if (!Fatal) {
    Exiting = false;
    rules(Rule::End);
  }
  flush();
  while (!Pipes.empty())
    close(Pipes.begin()->first);
  while (!Writers.empty())
    close(Writers.begin()->first);
  return Status;
}

} // namespace

static int awk(ShellState &S, const Strings &Args) {
  std::string Program;
  bool Have = false;
  std::vector<std::pair<std::string, std::string>> Vars;
  size_t I = 1;
  for (; I < Args.size(); ++I) {
    StringRef A = Args[I];
    if (A == "--") {
      ++I;
      break;
    }
    if (A.size() < 2 || A[0] != '-')
      break;
    char C = A[1];
    StringRef V = A.substr(2);
    if (!StringRef("Ffv").contains(C))
      return S.fail("awk", "unknown option " + A.str(), 2);
    if (V.empty()) {
      if (++I >= Args.size())
        return S.fail("awk", "option " + A.str() + " requires an argument", 2);
      V = Args[I];
    }
    if (C == 'F') {
      Vars.push_back({"FS", Parser::unescape(V)});
    } else if (C == 'v') {
      auto [N, X] = V.split('=');
      if (!isName(N))
        return S.fail("awk", "invalid assignment " + V.str(), 2);
      Vars.push_back({N.str(), Parser::unescape(X)});
    } else {
      std::string Err;
      if (!slurp(S, V, Program, &Err))
        return S.fail("awk", V.str() + ": " + Err, 2);
      Program += '\n';
      Have = true;
    }
  }
  if (!Have) {
    if (I >= Args.size())
      return S.fail("awk",
                    "usage: awk [-F fs] [-v var=value] 'program' | -f "
                    "file [file...]",
                    2);
    Program = Args[I++];
  }
  Parser P(Program);
  if (!P.parse())
    return S.fail("awk", P.Err, 2);
  Awk A(S, P);
  for (auto &V : Vars)
    A.Globals[V.first].V = Awk::input(V.second);
  A.Args = {"awk"};
  A.Args.insert(A.Args.end(), Args.begin() + I, Args.end());
  return A.run() & 0xff;
}

int doAwk(ShellState &S, const Strings &Args) {
  return runOnLargeStack([&] { return awk(S, Args); });
}

} // namespace gmake
