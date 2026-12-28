//===- ShellParser.cpp - POSIX shell grammar ------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// XCU 2.3 and 2.10.  Words keep their quotes; they are expanded when the
// command runs.
//
//===----------------------------------------------------------------------===//

#include "Shell.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"

using namespace llvm;

namespace gmake {

bool isName(StringRef S) {
  if (S.empty() || isDigit(S[0]))
    return false;
  return llvm::all_of(S, [](char C) { return isAlnum(C) || C == '_'; });
}

static size_t skipDouble(StringRef S, size_t I);

/// The position after the quoted string or expansion at I (unterminated: npos).
static size_t skipQuoted(StringRef S, size_t I) {
  switch (S[I]) {
  case '\\':
    return I + 1 < S.size() ? I + 2 : I + 1;
  case '\'': {
    size_t E = S.find('\'', I + 1);
    return E == StringRef::npos ? E : E + 1;
  }
  case '"':
    return skipDouble(S, I);
  case '`':
  case '$':
    return skipExpansion(S, I);
  }
  return I + 1;
}

static size_t skipDouble(StringRef S, size_t I) {
  for (++I; I < S.size();) {
    if (S[I] == '"')
      return I + 1;
    if (S[I] == '\\' || S[I] == '`' || S[I] == '$') {
      I = skipQuoted(S, I);
      if (I == StringRef::npos)
        return I;
    } else {
      ++I;
    }
  }
  return StringRef::npos;
}

/// $( ... ): scans tokens far enough to find the closing parenthesis, taking
/// quotes, comments, nested parentheses and case patterns into account.
static size_t skipCommand(StringRef S, size_t I) {
  unsigned Depth = 1, Cases = 0;
  bool WordStart = true;
  while (I < S.size()) {
    char C = S[I];
    if (C == '#' && WordStart) {
      while (I < S.size() && S[I] != '\n')
        ++I;
      continue;
    }
    if (WordStart && isAlpha(C)) {
      size_t E = I;
      while (E < S.size() && (isAlnum(S[E]) || S[E] == '_'))
        ++E;
      StringRef W = S.slice(I, E);
      if (W == "case")
        ++Cases;
      else if (W == "esac" && Cases)
        --Cases;
      I = E;
      WordStart = false;
      continue;
    }
    if (C == '\'' || C == '"' || C == '\\' || C == '`' || C == '$') {
      I = skipQuoted(S, I);
      if (I == StringRef::npos)
        return I;
      WordStart = false;
      continue;
    }
    ++I;
    WordStart = isSpace(C) || StringRef(";&|()").contains(C);
    if (C == '(')
      ++Depth;
    else if (C == ')') {
      if (Depth == 1 && Cases)
        continue; // the end of a pattern
      if (--Depth == 0)
        return I;
    }
  }
  return StringRef::npos;
}

size_t skipExpansion(StringRef S, size_t I) {
  if (S[I] == '`') {
    for (++I; I < S.size(); ++I) {
      if (S[I] == '\\')
        ++I;
      else if (S[I] == '`')
        return I + 1;
    }
    return StringRef::npos;
  }
  // '$'
  if (I + 1 >= S.size())
    return I + 1;
  char C = S[I + 1];
  if (C == '(') {
    if (S.substr(I + 2).starts_with("(")) {
      // $((...)), unless it turns out to be $( (...) ).
      unsigned Depth = 0;
      for (size_t J = I + 3; J < S.size(); ++J) {
        if (S[J] == '(')
          ++Depth;
        else if (S[J] == ')') {
          if (Depth) {
            --Depth;
          } else {
            if (S.substr(J + 1).starts_with(")"))
              return J + 2;
            break;
          }
        }
      }
    }
    return skipCommand(S, I + 2);
  }
  if (C == '{') {
    for (I += 2; I < S.size();) {
      if (S[I] == '}')
        return I + 1;
      if (S[I] == '\'' || S[I] == '"' || S[I] == '\\' || S[I] == '`' ||
          S[I] == '$') {
        I = skipQuoted(S, I);
        if (I == StringRef::npos)
          return I;
      } else {
        ++I;
      }
    }
    return StringRef::npos;
  }
  if (isAlpha(C) || C == '_') {
    I += 2;
    while (I < S.size() && (isAlnum(S[I]) || S[I] == '_'))
      ++I;
    return I;
  }
  if (isDigit(C) || StringRef("@*#?-$!").contains(C))
    return I + 2;
  return I + 1;
}

namespace {

struct Token {
  enum Kind { End, Newline, WordTok, Op } K = End;
  std::string Text;
  int IONumber = -1;
};

class Parser {
public:
  Parser(StringRef S) : S(S) { next(); }

  NodeRef parse(std::string *Err) {
    NodeRef N = list(/*Top=*/true);
    if (Error.empty() && T.K != Token::End)
      unexpected();
    if (!Error.empty()) {
      *Err = Error;
      return nullptr;
    }
    return N;
  }

private:
  StringRef S;
  size_t I = 0;
  unsigned Line = 1;
  Token T;
  std::string Error;
  struct Pending {
    Redirect *R;
    std::string Delimiter;
    bool Strip;
  };
  std::vector<Pending> HereDocs;

  void fail(const Twine &M) {
    if (Error.empty())
      Error = ("line " + Twine(Line) + ": " + M).str();
    T.K = Token::End;
    I = S.size();
  }
  void unexpected() {
    if (T.K == Token::End)
      fail("syntax error: unexpected end of file");
    else
      fail("syntax error near unexpected token `" +
           (T.K == Token::Newline ? std::string("newline") : T.Text) + "'");
  }

  void readHereDocs() {
    for (Pending &P : HereDocs) {
      std::string Body;
      bool Done = false;
      while (I < S.size()) {
        size_t E = S.find('\n', I);
        StringRef L = S.slice(I, E);
        I = E == StringRef::npos ? S.size() : E + 1;
        ++Line;
        if (P.Strip)
          L = L.ltrim('\t');
        if (L == P.Delimiter) {
          Done = true;
          break;
        }
        Body += L;
        Body += '\n';
      }
      (void)Done;
      P.R->Body = std::move(Body);
    }
    HereDocs.clear();
  }

  void next() {
    T = Token();
    while (I < S.size()) {
      if (S[I] == ' ' || S[I] == '\t' || S[I] == '\r')
        ++I;
      else if (S[I] == '\\' && S.substr(I + 1).starts_with("\n")) {
        I += 2;
        ++Line;
      } else if (S[I] == '#') {
        while (I < S.size() && S[I] != '\n')
          ++I;
      } else {
        break;
      }
    }
    if (I >= S.size())
      return;
    if (S[I] == '\n') {
      ++I;
      ++Line;
      T.K = Token::Newline;
      if (!HereDocs.empty())
        readHereDocs();
      return;
    }
    for (const char *O : {"<<-", "&&", "||", ";;", ";&", "<<", ">>", "<&", ">&",
                          "<>", ">|", ";", "&", "|", "(", ")", "<", ">"})
      if (S.substr(I).starts_with(O)) {
        T.K = Token::Op;
        T.Text = O;
        I += T.Text.size();
        return;
      }
    size_t Start = I;
    std::string Raw;
    while (I < S.size()) {
      char C = S[I];
      if (isSpace(C) || StringRef(";&|()<>").contains(C))
        break;
      if (C == '\\' && S.substr(I + 1).starts_with("\n")) {
        I += 2;
        ++Line;
        continue;
      }
      size_t E = skipQuoted(S, I);
      if (E == StringRef::npos) {
        fail(C == '\'' || C == '"' || C == '`'
                 ? Twine("syntax error: unterminated quoted string")
                 : Twine("syntax error: unterminated expansion"));
        return;
      }
      Line += S.slice(I, E).count('\n');
      Raw += S.slice(I, E);
      I = E;
    }
    if (I < S.size() && (S[I] == '<' || S[I] == '>') &&
        llvm::all_of(Raw, isDigit) && !Raw.empty() && Raw.size() < 4) {
      int N = 0;
      StringRef(Raw).getAsInteger(10, N);
      next();
      T.IONumber = N;
      return;
    }
    (void)Start;
    T.K = Token::WordTok;
    T.Text = std::move(Raw);
  }

  bool isOp(StringRef O) const { return T.K == Token::Op && T.Text == O; }
  bool isWord(StringRef W) const {
    return T.K == Token::WordTok && T.Text == W;
  }
  void newlines() {
    while (T.K == Token::Newline)
      next();
  }
  void expectWord(StringRef W) {
    if (isWord(W))
      next();
    else
      unexpected();
  }

  bool atListEnd() const {
    if (T.K == Token::End || isOp(")") || isOp(";;") || isOp(";&"))
      return true;
    if (T.K != Token::WordTok)
      return false;
    return StringSwitch<bool>(T.Text)
        .Cases({"then", "else", "elif", "fi", "do", "done", "esac", "}"}, true)
        .Default(false);
  }

  NodeRef list(bool Top = false) {
    auto L = std::make_shared<Node>(Node::List);
    L->Line = Line;
    newlines();
    while (Error.empty() && !atListEnd()) {
      L->Kids.push_back(andOr());
      bool BG = false;
      if (isOp("&")) {
        BG = true;
        next();
      } else if (isOp(";")) {
        next();
      } else if (T.K != Token::Newline && !atListEnd()) {
        unexpected();
      }
      L->Background.push_back(BG);
      newlines();
    }
    return L;
  }

  NodeRef body() {
    NodeRef L = list();
    if (Error.empty() && L->Kids.empty())
      unexpected();
    return L;
  }

  NodeRef andOr() {
    NodeRef L = pipeline();
    while (Error.empty() && (isOp("&&") || isOp("||"))) {
      auto N = std::make_shared<Node>(isOp("&&") ? Node::And : Node::Or);
      next();
      newlines();
      N->Kids = {L, pipeline()};
      L = N;
    }
    return L;
  }

  NodeRef pipeline() {
    bool Negate = false;
    while (isWord("!")) {
      Negate = !Negate;
      next();
    }
    NodeRef C = command();
    if (!Negate && !isOp("|"))
      return C;
    auto P = std::make_shared<Node>(Node::Pipeline);
    P->Negate = Negate;
    P->Kids.push_back(C);
    while (Error.empty() && isOp("|")) {
      next();
      newlines();
      P->Kids.push_back(command());
    }
    return P;
  }

  bool redirection(Node &N) {
    if (T.K != Token::Op)
      return false;
    int Kind = StringSwitch<int>(T.Text)
                   .Case("<", Redirect::In)
                   .Cases({">", ">|"}, Redirect::Out)
                   .Case(">>", Redirect::Append)
                   .Case("<>", Redirect::InOut)
                   .Case("<&", Redirect::DupIn)
                   .Case(">&", Redirect::DupOut)
                   .Cases({"<<", "<<-"}, Redirect::HereDoc)
                   .Default(-1);
    if (Kind < 0)
      return false;
    Redirect R;
    R.K = static_cast<Redirect::Kind>(Kind);
    bool Strip = T.Text == "<<-";
    R.FD = T.IONumber >= 0 ? T.IONumber
           : (R.K == Redirect::Out || R.K == Redirect::Append ||
              R.K == Redirect::DupOut)
               ? 1
               : 0;
    next();
    if (T.K != Token::WordTok) {
      unexpected();
      return true;
    }
    R.Target.Raw = T.Text;
    if (R.K != Redirect::HereDoc) {
      N.Redirs.push_back(R);
      next();
      return true;
    }
    std::string D;
    for (size_t J = 0; J < T.Text.size(); ++J) {
      char C = T.Text[J];
      if (C == '\'' || C == '"') {
        R.Expand = false;
      } else if (C == '\\') {
        R.Expand = false;
        if (J + 1 < T.Text.size())
          D += T.Text[++J];
      } else {
        D += C;
      }
    }
    // The body is read at the next newline, which next() may reach already:
    // reserve first so that the pointer stays valid.
    N.Redirs.reserve(64);
    N.Redirs.push_back(R);
    HereDocs.push_back({&N.Redirs.back(), D, Strip});
    next();
    return true;
  }

  void redirections(Node &N) {
    while (Error.empty() && redirection(N))
      ;
  }

  NodeRef command() {
    if (T.K == Token::Op && T.Text == "(") {
      next();
      auto N = std::make_shared<Node>(Node::Subshell);
      N->Kids.push_back(body());
      if (!isOp(")"))
        unexpected();
      else
        next();
      redirections(*N);
      return N;
    }
    if (T.K == Token::WordTok) {
      if (NodeRef N = compound()) {
        redirections(*N);
        return N;
      }
    }
    return simple();
  }

  NodeRef doGroup() {
    newlines();
    expectWord("do");
    NodeRef B = body();
    expectWord("done");
    return B;
  }

  NodeRef compound() {
    StringRef W = T.Text;
    if (W == "{") {
      next();
      auto N = std::make_shared<Node>(Node::Group);
      N->Kids.push_back(body());
      expectWord("}");
      return N;
    }
    if (W == "if") {
      auto N = std::make_shared<Node>(Node::If);
      next();
      N->Kids.push_back(body());
      expectWord("then");
      N->Kids.push_back(body());
      while (Error.empty()) {
        if (isWord("elif")) {
          next();
          N->Kids.push_back(body());
          expectWord("then");
          N->Kids.push_back(body());
          continue;
        }
        if (isWord("else")) {
          next();
          N->HasElse = true;
          N->Kids.push_back(body());
        }
        break;
      }
      expectWord("fi");
      return N;
    }
    if (W == "while" || W == "until") {
      auto N = std::make_shared<Node>(W == "while" ? Node::While : Node::Until);
      next();
      N->Kids.push_back(body());
      N->Kids.push_back(doGroup());
      return N;
    }
    if (W == "for") {
      auto N = std::make_shared<Node>(Node::For);
      next();
      if (T.K != Token::WordTok || !isName(T.Text)) {
        unexpected();
        return N;
      }
      N->Name = T.Text;
      next();
      newlines();
      if (isWord("in")) {
        N->HasIn = true;
        next();
        while (T.K == Token::WordTok) {
          N->Words.push_back({T.Text});
          next();
        }
        if (isOp(";"))
          next();
        else if (T.K != Token::Newline)
          unexpected();
      } else if (isOp(";")) {
        next();
      }
      N->Kids.push_back(doGroup());
      return N;
    }
    if (W == "case") {
      auto N = std::make_shared<Node>(Node::Case);
      next();
      if (T.K != Token::WordTok) {
        unexpected();
        return N;
      }
      N->Words.push_back({T.Text});
      next();
      newlines();
      expectWord("in");
      newlines();
      while (Error.empty() && !isWord("esac")) {
        CaseItem Item;
        if (isOp("("))
          next();
        while (Error.empty()) {
          if (T.K != Token::WordTok) {
            unexpected();
            break;
          }
          Item.Patterns.push_back({T.Text});
          next();
          if (!isOp("|"))
            break;
          next();
        }
        if (!isOp(")")) {
          unexpected();
          break;
        }
        next();
        Item.Body = list();
        if (isOp(";;") || isOp(";&")) {
          Item.FallThrough = isOp(";&");
          next();
        } else if (!isWord("esac")) {
          unexpected();
        }
        N->Items.push_back(std::move(Item));
        newlines();
      }
      expectWord("esac");
      return N;
    }
    return nullptr;
  }

  NodeRef simple() {
    auto N = std::make_shared<Node>(Node::Simple);
    N->Line = Line;
    while (Error.empty()) {
      if (T.K == Token::Op) {
        if (redirection(*N))
          continue;
        if (T.Text == "(" && N->Words.size() == 1 && N->Assigns.empty() &&
            isName(N->Words[0].Raw)) {
          next();
          if (!isOp(")")) {
            unexpected();
            break;
          }
          next();
          newlines();
          auto F = std::make_shared<Node>(Node::Function);
          F->Name = N->Words[0].Raw;
          F->Kids.push_back(command());
          return F;
        }
        break;
      }
      if (T.K != Token::WordTok)
        break;
      if (N->Words.empty()) {
        size_t Eq = T.Text.find('=');
        if (Eq != std::string::npos &&
            isName(StringRef(T.Text).take_front(Eq))) {
          N->Assigns.push_back({T.Text.substr(0, Eq), {T.Text.substr(Eq + 1)}});
          next();
          continue;
        }
      }
      N->Words.push_back({T.Text});
      next();
    }
    if (N->Words.empty() && N->Assigns.empty() && N->Redirs.empty())
      unexpected();
    return N;
  }
};

} // namespace

NodeRef parseShell(StringRef Text, std::string *Err) {
  return Parser(Text).parse(Err);
}

} // namespace gmake
