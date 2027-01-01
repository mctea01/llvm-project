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
#include "llvm/Support/SaveAndRestore.h"

using namespace llvm;

namespace gmake {

bool isName(StringRef S) {
  if (S.empty() || isDigit(S[0]))
    return false;
  return llvm::all_of(S, [](char C) { return isAlnum(C) || C == '_'; });
}

static size_t skipDouble(StringRef S, size_t I);
static size_t skipExpansion(StringRef S, size_t I, bool InDouble);

/// The position after the quoted string or expansion at I (unterminated: npos).
size_t skipQuoted(StringRef S, size_t I) {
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
      I = S[I] == '$' ? skipExpansion(S, I, true) : skipQuoted(S, I);
      if (I == StringRef::npos)
        return I;
    } else {
      ++I;
    }
  }
  return StringRef::npos;
}

/// The delimiter of a here-document, with its quotes removed; Quoted: there
/// were some, so the body is not expanded.
static std::string delimiter(StringRef W, bool &Quoted) {
  std::string D;
  for (size_t I = 0; I < W.size(); ++I) {
    if (W[I] != '\'' && W[I] != '"' && W[I] != '\\') {
      D += W[I];
      continue;
    }
    Quoted = true;
    if (W[I] == '\\' && I + 1 < W.size())
      D += W[++I];
  }
  return D;
}

/// L is the line that ends a here-document; its own end may be that of Windows,
/// where the delimiter has lost it as a blank.
static bool isEnd(StringRef L, StringRef Delimiter) {
  return L.consume_front(Delimiter) && (L.empty() || L == "\r");
}

/// $( ... ): scans tokens far enough to find the closing parenthesis, taking
/// quotes, comments, nested parentheses, case patterns and here-documents into
/// account.
static size_t skipCommand(StringRef S, size_t I) {
  unsigned Depth = 1, Cases = 0;
  bool WordStart = true;
  SmallVector<std::pair<std::string, bool>, 1> HereDocs; // true for <<-
  while (I < S.size()) {
    char C = S[I];
    if (C == '<' && S.substr(I).starts_with("<<") &&
        !S.substr(I).starts_with("<<<")) {
      I += 2;
      bool Strip = S.substr(I).starts_with("-"), Quoted = false;
      I = S.find_first_not_of(" \t", I + Strip);
      size_t B = I;
      while (I < S.size() && !isSpace(S[I]) &&
             !StringRef(";&|()<>").contains(S[I]))
        I = skipQuoted(S, I);
      if (I == StringRef::npos)
        return I;
      HereDocs.push_back({delimiter(S.slice(B, I), Quoted), Strip});
      WordStart = false;
      continue;
    }
    if (C == '\n' && !HereDocs.empty()) {
      ++I;
      for (const auto &[End, Strip] : HereDocs)
        for (bool Done = false; !Done;) {
          size_t B = I, E = S.find('\n', I);
          if (I >= S.size())
            return StringRef::npos;
          StringRef L = S.slice(B, E);
          if (Strip)
            L = L.ltrim('\t');
          Done = isEnd(L, End);
          I = E == StringRef::npos ? S.size() : E + 1;
          // The parenthesis may come right after it.
          if (!Done && L.consume_front(End) && L.starts_with(")")) {
            Done = true;
            I = L.data() - S.data();
          }
        }
      HereDocs.clear();
      WordStart = true;
      continue;
    }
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
  return skipExpansion(S, I, false);
}
size_t skipQuotedExpansion(StringRef S, size_t I) {
  return skipExpansion(S, I, true);
}

/// InDouble: within double quotes or a here-document, where an apostrophe is
/// an ordinary character.
static size_t skipExpansion(StringRef S, size_t I, bool InDouble) {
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
    I += 2;
    // The pattern of ${x%'a'} has quotes of its own in any case.
    size_t E = I;
    while (E < S.size() && (isAlnum(S[E]) || S[E] == '_'))
      ++E;
    if (E > I && E < S.size() && (S[E] == '%' || S[E] == '#'))
      InDouble = false;
    while (I < S.size()) {
      if (S[I] == '}')
        return I + 1;
      if (S[I] == '\'' && InDouble) {
        ++I;
        continue;
      }
      if (S[I] == '$') {
        I = skipExpansion(S, I, InDouble);
        if (I == StringRef::npos)
          return I;
        continue;
      }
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

/// A word like {a,b} or {1..3}, which bash expands.
bool hasBraces(StringRef W) {
  unsigned Depth = 0;
  bool Separator = false;
  for (size_t I = 0; I < W.size();) {
    if (W[I] == '\\' || W[I] == '\'' || W[I] == '"' || W[I] == '`' ||
        W[I] == '$') {
      size_t E = skipQuoted(W, I);
      if (E == StringRef::npos)
        return false;
      I = E;
      continue;
    }
    if (W[I] == '{')
      ++Depth;
    else if (W[I] == '}' && Depth && --Depth == 0 && Separator)
      return true;
    else if (Depth && (W[I] == ',' || W.substr(I).starts_with("..")))
      Separator = true;
    ++I;
  }
  return false;
}
} // namespace

class ShellParser::Impl {
public:
  Impl(StringRef S, bool Bash,
       const std::map<std::string, std::string> *Aliases)
      : S(S), Bash(Bash), Aliases(Aliases) {}

  /// The text comes line by line from More.
  Impl(std::function<bool(std::string &)> More, bool Bash,
       const std::map<std::string, std::string> *Aliases)
      : Bash(Bash), More(std::move(More)), Aliases(Aliases) {}

  NodeRef next(std::string *Err) {
    if (More && I >= S.size()) {
      Texts.clear();
      S = "";
      I = 0;
    }
    next();
    newlines();
    if (T.K == Token::End && Error.empty())
      return nullptr;
    auto L = std::make_shared<Node>(Node::List);
    L->Line = Line;
    while (Error.empty() && T.K != Token::Newline && T.K != Token::End)
      item(*L);
    if (Error.empty())
      return L;
    *Err = Error;
    return nullptr;
  }

private:
  StringRef S;
  size_t I = 0;
  unsigned Line = 1;
  Token T;
  std::string Error;
  bool Bash;
  std::function<bool(std::string &)> More;
  struct Pending {
    Node *N;
    size_t Index;
    std::string Delimiter;
    bool Strip;
  };
  std::vector<Pending> HereDocs;

  // Aliases that are being expanded, with how much text follows them.
  const std::map<std::string, std::string> *Aliases;
  std::vector<std::pair<std::string, size_t>> Expanding;
  std::vector<std::unique_ptr<std::string>> Texts;

  /// Adds the next line to the text; false if there is none.
  bool more() {
    std::string L;
    if (!More || !More(L))
      return false;
    Expanding.clear(); // none reaches beyond its line
    if (Texts.empty())
      Texts.push_back(std::make_unique<std::string>());
    *Texts.back() += L;
    S = *Texts.back();
    return true;
  }

  /// Puts the text of an alias in the place of the word; true if it is one.
  /// *Next says if the word after it may be one as well.
  bool alias(bool *Next = nullptr) {
    if (!Aliases || Aliases->empty() || T.K != Token::WordTok)
      return false;
    auto It = Aliases->find(T.Text);
    if (It == Aliases->end())
      return false;
    size_t Rest = S.size() - I;
    llvm::erase_if(Expanding, [&](const auto &E) { return Rest < E.second; });
    for (const auto &E : Expanding)
      if (E.first == T.Text)
        return false;
    Expanding.push_back({T.Text, Rest});
    if (Next)
      *Next = !It->second.empty() && isSpace(It->second.back());
    Texts.push_back(
        std::make_unique<std::string>(It->second + S.substr(I).str()));
    S = *Texts.back();
    I = 0;
    next();
    return true;
  }
  void unsupported(const Twine &What) {
    fail("syntax error: the built-in shell has no " + What +
         "; it needs a real bash");
  }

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
      while (I < S.size() || more()) {
        size_t E = S.find('\n', I);
        StringRef L = S.slice(I, E);
        I = E == StringRef::npos ? S.size() : E + 1;
        ++Line;
        if (P.Strip)
          L = L.ltrim('\t');
        if (isEnd(L, P.Delimiter)) {
          Done = true;
          break;
        }
        Body += L;
        Body += '\n';
      }
      (void)Done;
      P.N->Redirs[P.Index].Body = std::move(Body);
    }
    HereDocs.clear();
  }

  void next() {
    T = Token();
    while (I < S.size() || more()) {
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
    if (S.substr(I).starts_with("<<<"))
      return unsupported("here-strings (<<<)");
    if (Bash && S.substr(I).starts_with("&>"))
      return unsupported("'&>'");
    for (const char *O : {"<<-", "&&", "||", ";;", ";&", "<<", ">>", "<&", ">&",
                          "<>", ">|", ";", "&", "|", "(", ")", "<", ">"})
      if (S.substr(I).starts_with(O)) {
        T.K = Token::Op;
        T.Text = O;
        I += T.Text.size();
        return;
      }
    std::string Raw;
    while (I < S.size() || more()) {
      char C = S[I];
      if (isSpace(C) || StringRef(";&|()<>").contains(C))
        break;
      if (C == '\\' && S.substr(I + 1).starts_with("\n")) {
        I += 2;
        ++Line;
        continue;
      }
      size_t E = skipQuoted(S, I);
      while (E == StringRef::npos) {
        // It can only end in a line that holds what ends it.
        char End = C != '$' ? C : S.substr(I + 1).starts_with("{") ? '}' : ')';
        size_t From = S.size();
        while (more() && S.find(End, From) == StringRef::npos)
          ;
        if (From == S.size())
          break;
        E = skipQuoted(S, I);
      }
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
    if (Bash) {
      StringRef W = Raw;
      if (W.contains("$'") || W.contains("$\"")) {
        // Only where it starts a quote.
        for (size_t K = 0; K < W.size();) {
          if (W[K] == '$' && K + 1 < W.size() &&
              (W[K + 1] == '\'' || W[K + 1] == '"'))
            return unsupported("$'...' and $\"...\"");
          K = skipQuoted(W, K);
        }
      }
      if (hasBraces(W))
        return unsupported("brace expansion (" + Raw + ")");
    }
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

  /// One command with what ends it.
  void item(Node &L) {
    L.Kids.push_back(andOr());
    bool BG = false;
    if (isOp("&")) {
      BG = true;
      next();
    } else if (isOp(";")) {
      next();
    } else if (T.K != Token::Newline && (T.K != Token::End && !InList)) {
      unexpected();
    } else if (T.K != Token::Newline && !atListEnd()) {
      unexpected();
    }
    L.Background.push_back(BG);
  }
  unsigned InList = 0, Level = 0;

  NodeRef list() {
    auto L = std::make_shared<Node>(Node::List);
    L->Line = Line;
    ++InList;
    newlines();
    while (Error.empty() && !atListEnd()) {
      item(*L);
      newlines();
    }
    --InList;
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
    R.Clobber = T.Text == ">|";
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
    bool Quoted = false;
    std::string D = delimiter(T.Text, Quoted);
    R.Expand = !Quoted;
    // The body is read at the next newline, which next() may reach already.
    N.Redirs.push_back(R);
    HereDocs.push_back({&N, N.Redirs.size() - 1, D, Strip});
    next();
    return true;
  }

  void redirections(Node &N) {
    while (Error.empty() && redirection(N))
      ;
  }

  NodeRef command() {
    SaveAndRestore<unsigned> Down(Level, Level + 1);
    if (Level > 2000) {
      fail("commands are nested too deeply");
      return std::make_shared<Node>(Node::Simple);
    }
    bool More = false;
    while (Error.empty() && alias(&More))
      ;
    CheckNext = More;
    if (Bash && isOp("(") && S.substr(I).starts_with("("))
      unsupported("'(('");
    if (Bash && (isWord("[[") || isWord("function") || isWord("select") ||
                 isWord("coproc")))
      unsupported("'" + T.Text + "'");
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
    if (atListEnd()) {
      unexpected();
      return std::make_shared<Node>(Node::Simple);
    }
    return simple();
  }

  bool CheckNext = false;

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
      if (CheckNext && !N->Words.empty()) {
        CheckNext = false;
        while (Error.empty() && alias(&CheckNext))
          ;
        if (T.K != Token::WordTok)
          continue;
      }
      if (Bash && N->Words.empty()) {
        // name+=value, name[index]=value
        StringRef W = T.Text;
        StringRef Rest =
            W.drop_while([](char C) { return isAlnum(C) || C == '_'; });
        if (isName(W.drop_back(Rest.size())) &&
            (Rest.starts_with("+=") ||
             (Rest.starts_with("[") && Rest.contains("]=")))) {
          unsupported("arrays and '+='");
          break;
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

ShellParser::ShellParser(StringRef Text, bool Bash,
                         const std::map<std::string, std::string> *Aliases)
    : I(std::make_unique<Impl>(Text, Bash, Aliases)) {}
ShellParser::ShellParser(std::function<bool(std::string &)> More, bool Bash,
                         const std::map<std::string, std::string> *Aliases)
    : I(std::make_unique<Impl>(std::move(More), Bash, Aliases)) {}
ShellParser::~ShellParser() = default;
NodeRef ShellParser::next(std::string *Err) { return I->next(Err); }

} // namespace gmake
