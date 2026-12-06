#include "parser.h"

#include <cstdint>
#include <limits>
#include <utility>

#include "error.h"

namespace eir {

Parser::Parser(std::vector<Token> tokens) : tokens_(std::move(tokens)) {}

const Token& Parser::peek(size_t ahead) const {
  size_t idx = pos_ + ahead;
  if (idx >= tokens_.size()) return tokens_.back();
  return tokens_[idx];
}

bool Parser::atEnd() const { return current().kind == TokenKind::End; }

bool Parser::checkSymbol(const char* s) const { return current().is(s); }

bool Parser::checkKeyword(const char* s) const {
  return current().isKeyword(s);
}

bool Parser::acceptSymbol(const char* s) {
  if (!checkSymbol(s)) return false;
  ++pos_;
  return true;
}

bool Parser::acceptKeyword(const char* s) {
  if (!checkKeyword(s)) return false;
  ++pos_;
  return true;
}

const Token& Parser::expectSymbol(const char* s) {
  if (!checkSymbol(s)) {
    error(std::string("expected '") + s + "', found '" + current().text + "'");
  }
  return tokens_[pos_++];
}

const Token& Parser::expectKeyword(const char* s) {
  if (!checkKeyword(s)) {
    error(std::string("expected '") + s + "', found '" + current().text + "'");
  }
  return tokens_[pos_++];
}

const Token& Parser::expectAtom() {
  if (current().kind != TokenKind::Atom) {
    error("expected an atom, found '" + current().text + "'");
  }
  return tokens_[pos_++];
}

const Token& Parser::expectVar() {
  if (current().kind != TokenKind::Var) {
    error("expected a variable, found '" + current().text + "'");
  }
  return tokens_[pos_++];
}

const Token& Parser::expectInt() {
  if (current().kind != TokenKind::Int) {
    error("expected an integer, found '" + current().text + "'");
  }
  return tokens_[pos_++];
}

[[noreturn]] void Parser::error(const std::string& message) const {
  errorAt(current(), message);
}

[[noreturn]] void Parser::errorAt(const Token& token,
                                  const std::string& message) const {
  throw EirError(message, token.line, token.column);
}

Module Parser::parseModule() {
  Module module;
  while (!atEnd()) {
    if (acceptSymbol("-")) {
      parseAttribute(module);
    } else {
      Function fn = parseFunction();
      module.functions.push_back(std::move(fn));
    }
  }
  if (module.name.empty()) {
    throw EirError("missing -module(Name) attribute", 1, 1);
  }
  return module;
}

void Parser::parseAttribute(Module& module) {
  const Token& name = expectAtom();
  if (name.text == "module") {
    if (!module.name.empty()) {
      errorAt(name, "duplicate -module attribute");
    }
    expectSymbol("(");
    const Token& mod = expectAtom();
    expectSymbol(")");
    expectSymbol(".");
    module.name = mod.text;
    return;
  }
  if (name.text == "export") {
    expectSymbol("(");
    expectSymbol("[");
    if (!checkSymbol("]")) {
      for (;;) {
        const Token& fn = expectAtom();
        expectSymbol("/");
        const Token& arity = expectInt();
        if (arity.intValue < 0 || arity.intValue > 255) {
          errorAt(arity, "function arity out of range");
        }
        module.exports.emplace_back(fn.text, static_cast<int>(arity.intValue));
        if (!acceptSymbol(",")) break;
      }
    }
    expectSymbol("]");
    expectSymbol(")");
    expectSymbol(".");
    return;
  }

  // Unknown attribute: skip its argument list and terminating period.
  int depth = 0;
  while (!atEnd()) {
    const Token& t = current();
    if (t.is("(") || t.is("[") || t.is("{")) {
      ++depth;
    } else if (t.is(")") || t.is("]") || t.is("}")) {
      --depth;
    } else if (t.is(".") && depth == 0) {
      ++pos_;
      return;
    }
    ++pos_;
  }
  errorAt(name, "unterminated attribute");
}

Function Parser::parseFunction() {
  Function function;

  for (;;) {
    const Token& clauseName = expectAtom();
    if (function.name.empty()) {
      function.name = clauseName.text;
      function.line = clauseName.line;
    } else if (clauseName.text != function.name) {
      errorAt(clauseName, "function clauses must all have the name '" +
                              function.name + "'");
    }

    FunctionClause clause;
    clause.line = clauseName.line;
    expectSymbol("(");
    if (!checkSymbol(")")) {
      for (;;) {
        clause.patterns.push_back(parsePattern());
        if (!acceptSymbol(",")) break;
      }
    }
    expectSymbol(")");

    if (acceptKeyword("when")) {
      clause.guard = parseExpr();
    }
    expectSymbol("->");
    clause.body = parseBody();

    if (function.clauses.empty()) {
      function.arity = static_cast<int>(clause.patterns.size());
    } else if (static_cast<int>(clause.patterns.size()) != function.arity) {
      errorAt(clauseName, "clause has arity " +
                              std::to_string(clause.patterns.size()) +
                              ", expected " +
                              std::to_string(function.arity));
    }
    function.clauses.push_back(std::move(clause));

    if (acceptSymbol(";")) continue;
    expectSymbol(".");
    break;
  }
  return function;
}

std::vector<PatternPtr> Parser::parsePatternList(const char* closing) {
  std::vector<PatternPtr> patterns;
  if (!checkSymbol(closing)) {
    for (;;) {
      patterns.push_back(parsePattern());
      if (!acceptSymbol(",")) break;
    }
  }
  return patterns;
}

std::vector<ExprPtr> Parser::parseBody() {
  std::vector<ExprPtr> body;
  if (checkSymbol(";") || checkSymbol(".") || checkKeyword("end")) {
    error("empty expression body");
  }
  body.push_back(parseExpr());
  while (acceptSymbol(",")) {
    body.push_back(parseExpr());
  }
  return body;
}

ExprPtr Parser::parseExpr() { return parseMatch(); }

ExprPtr Parser::parseMatch() {
  ExprPtr lhs = parseSend();
  if (acceptSymbol("=")) {
    int line = lhs->line;
    PatternPtr pattern = exprToPattern(std::move(lhs));
    ExprPtr rhs = parseMatch();
    ExprPtr node = std::make_unique<Expr>(Expr::Kind::Match, line);
    node->pattern = std::move(pattern);
    node->rhs = std::move(rhs);
    return node;
  }
  return lhs;
}

ExprPtr Parser::parseSend() {
  ExprPtr lhs = parseOrElse();
  while (acceptSymbol("!")) {
    ExprPtr rhs = parseOrElse();
    ExprPtr node = std::make_unique<Expr>(Expr::Kind::Binary, lhs->line);
    node->text = "!";
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    lhs = std::move(node);
  }
  return lhs;
}

ExprPtr Parser::parseOrElse() {
  ExprPtr lhs = parseAndAlso();
  while (acceptKeyword("orelse")) {
    ExprPtr rhs = parseAndAlso();
    ExprPtr node = std::make_unique<Expr>(Expr::Kind::Binary, lhs->line);
    node->text = "orelse";
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    lhs = std::move(node);
  }
  return lhs;
}

ExprPtr Parser::parseAndAlso() {
  ExprPtr lhs = parseCompare();
  while (acceptKeyword("andalso")) {
    ExprPtr rhs = parseCompare();
    ExprPtr node = std::make_unique<Expr>(Expr::Kind::Binary, lhs->line);
    node->text = "andalso";
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    lhs = std::move(node);
  }
  return lhs;
}

ExprPtr Parser::parseCompare() {
  ExprPtr lhs = parseAdd();
  for (;;) {
    std::string op;
    if (checkSymbol("==") || checkSymbol("/=") || checkSymbol("<") ||
        checkSymbol("=<") || checkSymbol(">") || checkSymbol(">=")) {
      op = current().text;
      ++pos_;
    } else {
      break;
    }
    ExprPtr rhs = parseAdd();
    ExprPtr node = std::make_unique<Expr>(Expr::Kind::Binary, lhs->line);
    node->text = op;
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    lhs = std::move(node);
  }
  return lhs;
}

ExprPtr Parser::parseAdd() {
  ExprPtr lhs = parseMul();
  while (checkSymbol("+") || checkSymbol("-")) {
    std::string op = current().text;
    ++pos_;
    ExprPtr rhs = parseMul();
    ExprPtr node = std::make_unique<Expr>(Expr::Kind::Binary, lhs->line);
    node->text = op;
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    lhs = std::move(node);
  }
  return lhs;
}

ExprPtr Parser::parseMul() {
  ExprPtr lhs = parseUnary();
  for (;;) {
    std::string op;
    if (checkSymbol("*") || checkSymbol("/")) {
      op = current().text;
      ++pos_;
    } else if (checkKeyword("div") || checkKeyword("rem")) {
      op = current().text;
      ++pos_;
    } else {
      break;
    }
    ExprPtr rhs = parseUnary();
    ExprPtr node = std::make_unique<Expr>(Expr::Kind::Binary, lhs->line);
    node->text = op;
    node->lhs = std::move(lhs);
    node->rhs = std::move(rhs);
    lhs = std::move(node);
  }
  return lhs;
}

ExprPtr Parser::parseUnary() {
  if (acceptSymbol("-")) {
    ExprPtr operand = parseUnary();
    ExprPtr node = std::make_unique<Expr>(Expr::Kind::Unary, operand->line + 0);
    node->text = "-";
    node->lhs = std::move(operand);
    return node;
  }
  if (acceptSymbol("+")) {
    return parseUnary();
  }
  if (acceptKeyword("not")) {
    ExprPtr operand = parseUnary();
    ExprPtr node = std::make_unique<Expr>(Expr::Kind::Unary, operand->line);
    node->text = "not";
    node->lhs = std::move(operand);
    return node;
  }
  return parsePostfix();
}

ExprPtr Parser::parsePostfix() {
  ExprPtr expr = parsePrimary();
  for (;;) {
    if (checkSymbol(":")) {
      if (expr->kind != Expr::Kind::Atom) {
        errorAt(current(), "remote call target must be a module atom");
      }
      ++pos_;  // ':'
      const Token& remote = expectAtom();
      std::vector<ExprPtr> args = parseCallArgs();
      ExprPtr node = std::make_unique<Expr>(Expr::Kind::Call, expr->line);
      node->moduleName = expr->text;
      node->remoteName = remote.text;
      node->elems = std::move(args);
      expr = std::move(node);
      continue;
    }
    if (checkSymbol("(")) {
      std::vector<ExprPtr> args = parseCallArgs();
      ExprPtr node = std::make_unique<Expr>(Expr::Kind::Call, expr->line);
      node->callee = std::move(expr);
      node->elems = std::move(args);
      expr = std::move(node);
      continue;
    }
    break;
  }
  return expr;
}

ExprPtr Parser::parsePrimary() {
  const Token& token = current();
  switch (token.kind) {
    case TokenKind::Int: {
      ++pos_;
      auto node = std::make_unique<Expr>(Expr::Kind::Int, token.line);
      node->intValue = token.intValue;
      return node;
    }
    case TokenKind::Float: {
      ++pos_;
      auto node = std::make_unique<Expr>(Expr::Kind::Float, token.line);
      node->floatValue = token.floatValue;
      return node;
    }
    case TokenKind::String: {
      ++pos_;
      auto node = std::make_unique<Expr>(Expr::Kind::String, token.line);
      node->text = token.text;
      return node;
    }
    case TokenKind::Var: {
      ++pos_;
      auto node = std::make_unique<Expr>(Expr::Kind::Var, token.line);
      node->text = token.text;
      return node;
    }
    case TokenKind::Atom: {
      if (token.text == "case") return parseCase();
      if (token.text == "receive") return parseReceive();
      if (token.text == "fun") return parseFun();
      if (token.text == "begin") return parseBlock();
      if (token.text == "if") {
        errorAt(token, "'if' expressions are not implemented; use 'case true'");
      }
      if (token.text == "after") {
        errorAt(token, "unexpected 'after'");
      }
      if (token.text == "end") {
        errorAt(token, "unexpected 'end'");
      }
      ++pos_;
      auto node = std::make_unique<Expr>(Expr::Kind::Atom, token.line);
      node->text = token.text;
      return node;
    }
    case TokenKind::Symbol: {
      if (token.is("(")) {
        ++pos_;
        ExprPtr inner = parseExpr();
        expectSymbol(")");
        return inner;
      }
      if (token.is("{")) return parseTuple();
      if (token.is("[")) return parseList();
      break;
    }
    case TokenKind::End:
      break;
  }
  errorAt(token, "expected an expression, found '" + token.text + "'");
}

std::vector<ExprPtr> Parser::parseCallArgs() {
  expectSymbol("(");
  std::vector<ExprPtr> args;
  if (!checkSymbol(")")) {
    for (;;) {
      args.push_back(parseExpr());
      if (!acceptSymbol(",")) break;
    }
  }
  expectSymbol(")");
  return args;
}

ExprPtr Parser::parseTuple() {
  const Token& open = expectSymbol("{");
  auto node = std::make_unique<Expr>(Expr::Kind::Tuple, open.line);
  if (!checkSymbol("}")) {
    for (;;) {
      node->elems.push_back(parseExpr());
      if (!acceptSymbol(",")) break;
    }
  }
  expectSymbol("}");
  return node;
}

ExprPtr Parser::parseList() {
  const Token& open = expectSymbol("[");
  auto node = std::make_unique<Expr>(Expr::Kind::List, open.line);
  if (!checkSymbol("]")) {
    for (;;) {
      node->elems.push_back(parseExpr());
      if (!acceptSymbol(",")) break;
    }
    if (acceptSymbol("|")) {
      node->listTail = parseExpr();
    }
  }
  expectSymbol("]");
  return node;
}

ExprPtr Parser::parseCase() {
  const Token& kw = expectKeyword("case");
  auto node = std::make_unique<Expr>(Expr::Kind::Case, kw.line);
  node->subject = parseExpr();
  expectKeyword("of");

  for (;;) {
    if (checkKeyword("end")) {
      if (node->clauses.empty()) error("case expression has no clauses");
      break;
    }
    CaseClause clause;
    clause.line = current().line;
    clause.pattern = parsePattern();
    if (acceptKeyword("when")) clause.guard = parseExpr();
    expectSymbol("->");
    clause.body = parseBody();
    node->clauses.push_back(std::move(clause));
    if (acceptSymbol(";")) continue;
    break;
  }
  expectKeyword("end");
  return node;
}

ExprPtr Parser::parseReceive() {
  const Token& kw = expectKeyword("receive");
  auto node = std::make_unique<Expr>(Expr::Kind::Receive, kw.line);

  for (;;) {
    if (checkKeyword("end")) {
      if (node->clauses.empty()) error("receive expression has no clauses");
      break;
    }
    if (checkKeyword("after")) {
      errorAt(current(), "receive ... after is not implemented yet");
    }
    CaseClause clause;
    clause.line = current().line;
    clause.pattern = parsePattern();
    if (acceptKeyword("when")) clause.guard = parseExpr();
    expectSymbol("->");
    clause.body = parseBody();
    node->clauses.push_back(std::move(clause));
    if (acceptSymbol(";")) continue;
    break;
  }
  expectKeyword("end");
  return node;
}

ExprPtr Parser::parseFun() {
  const Token& kw = expectKeyword("fun");
  if (current().kind == TokenKind::Atom && peek(1).is("/")) {
    return parseFunRef();
  }

  auto node = std::make_unique<Expr>(Expr::Kind::Fun, kw.line);
  expectSymbol("(");
  if (!checkSymbol(")")) {
    for (;;) {
      const Token& param = expectVar();
      if (param.text == "_") {
        errorAt(param, "wildcard is not allowed as a fun parameter; use a name");
      }
      node->params.push_back(param.text);
      if (!acceptSymbol(",")) break;
    }
  }
  expectSymbol(")");
  expectSymbol("->");
  node->body = parseBody();
  expectKeyword("end");
  return node;
}

ExprPtr Parser::parseFunRef() {
  const Token& name = expectAtom();
  expectSymbol("/");
  const Token& arity = expectInt();
  if (arity.intValue < 0 || arity.intValue > 255) {
    errorAt(arity, "fun arity out of range");
  }
  auto node = std::make_unique<Expr>(Expr::Kind::FunRef, name.line);
  node->funName = name.text;
  node->funArity = static_cast<int>(arity.intValue);
  return node;
}

ExprPtr Parser::parseBlock() {
  const Token& kw = expectKeyword("begin");
  auto node = std::make_unique<Expr>(Expr::Kind::Block, kw.line);
  node->elems = parseBody();
  expectKeyword("end");
  return node;
}

PatternPtr Parser::parsePattern() {
  const Token& token = current();
  if (acceptSymbol("-")) {
    const Token& number = current();
    if (number.kind == TokenKind::Int) {
      ++pos_;
      auto pat = std::make_unique<Pattern>(Pattern::Kind::Int, token.line);
      pat->intValue = -number.intValue;
      return pat;
    }
    if (number.kind == TokenKind::Float) {
      ++pos_;
      auto pat = std::make_unique<Pattern>(Pattern::Kind::Float, token.line);
      pat->floatValue = -number.floatValue;
      return pat;
    }
    errorAt(number, "expected a number after '-' in a pattern");
  }

  switch (token.kind) {
    case TokenKind::Var: {
      ++pos_;
      if (token.text == "_") {
        return std::make_unique<Pattern>(Pattern::Kind::Wildcard, token.line);
      }
      auto pat = std::make_unique<Pattern>(Pattern::Kind::Var, token.line);
      pat->text = token.text;
      return pat;
    }
    case TokenKind::Atom: {
      ++pos_;
      auto pat = std::make_unique<Pattern>(Pattern::Kind::Atom, token.line);
      pat->text = token.text;
      return pat;
    }
    case TokenKind::Int: {
      ++pos_;
      auto pat = std::make_unique<Pattern>(Pattern::Kind::Int, token.line);
      pat->intValue = token.intValue;
      return pat;
    }
    case TokenKind::Float: {
      ++pos_;
      auto pat = std::make_unique<Pattern>(Pattern::Kind::Float, token.line);
      pat->floatValue = token.floatValue;
      return pat;
    }
    case TokenKind::String: {
      ++pos_;
      auto pat = std::make_unique<Pattern>(Pattern::Kind::List, token.line);
      for (unsigned char c : token.text) {
        auto elem = std::make_unique<Pattern>(Pattern::Kind::Int, token.line);
        elem->intValue = static_cast<int64_t>(c);
        pat->elems.push_back(std::move(elem));
      }
      return pat;
    }
    case TokenKind::Symbol: {
      if (token.is("(")) {
        ++pos_;
        PatternPtr inner = parsePattern();
        expectSymbol(")");
        return inner;
      }
      if (token.is("{")) {
        ++pos_;
        auto pat = std::make_unique<Pattern>(Pattern::Kind::Tuple, token.line);
        if (!checkSymbol("}")) {
          for (;;) {
            pat->elems.push_back(parsePattern());
            if (!acceptSymbol(",")) break;
          }
        }
        expectSymbol("}");
        return pat;
      }
      if (token.is("[")) {
        ++pos_;
        auto pat = std::make_unique<Pattern>(Pattern::Kind::List, token.line);
        if (!checkSymbol("]")) {
          for (;;) {
            pat->elems.push_back(parsePattern());
            if (!acceptSymbol(",")) break;
          }
          if (acceptSymbol("|")) pat->tail = parsePattern();
        }
        expectSymbol("]");
        return pat;
      }
      break;
    }
    case TokenKind::End:
      break;
  }
  errorAt(token, "expected a pattern, found '" + token.text + "'");
}

PatternPtr Parser::exprToPattern(ExprPtr expr) {
  if (!expr) throw EirError("invalid pattern", 1, 1);
  int line = expr->line;
  switch (expr->kind) {
    case Expr::Kind::Var: {
      auto pat = std::make_unique<Pattern>(Pattern::Kind::Var, line);
      pat->text = expr->text;
      if (expr->text == "_") pat->kind = Pattern::Kind::Wildcard;
      return pat;
    }
    case Expr::Kind::Atom: {
      auto pat = std::make_unique<Pattern>(Pattern::Kind::Atom, line);
      pat->text = expr->text;
      return pat;
    }
    case Expr::Kind::Int: {
      auto pat = std::make_unique<Pattern>(Pattern::Kind::Int, line);
      pat->intValue = expr->intValue;
      return pat;
    }
    case Expr::Kind::Float: {
      auto pat = std::make_unique<Pattern>(Pattern::Kind::Float, line);
      pat->floatValue = expr->floatValue;
      return pat;
    }
    case Expr::Kind::Tuple: {
      auto pat = std::make_unique<Pattern>(Pattern::Kind::Tuple, line);
      for (auto& elem : expr->elems) {
        pat->elems.push_back(exprToPattern(std::move(elem)));
      }
      return pat;
    }
    case Expr::Kind::List: {
      auto pat = std::make_unique<Pattern>(Pattern::Kind::List, line);
      for (auto& elem : expr->elems) {
        pat->elems.push_back(exprToPattern(std::move(elem)));
      }
      if (expr->listTail) {
        pat->tail = exprToPattern(std::move(expr->listTail));
      }
      return pat;
    }
    case Expr::Kind::String: {
      auto pat = std::make_unique<Pattern>(Pattern::Kind::List, line);
      for (unsigned char c : expr->text) {
        auto elem = std::make_unique<Pattern>(Pattern::Kind::Int, line);
        elem->intValue = static_cast<int64_t>(c);
        pat->elems.push_back(std::move(elem));
      }
      return pat;
    }
    case Expr::Kind::Unary: {
      if (expr->text == "-" && expr->lhs && expr->lhs->kind == Expr::Kind::Int) {
        auto pat = std::make_unique<Pattern>(Pattern::Kind::Int, line);
        pat->intValue = -expr->lhs->intValue;
        return pat;
      }
      if (expr->text == "-" && expr->lhs && expr->lhs->kind == Expr::Kind::Float) {
        auto pat = std::make_unique<Pattern>(Pattern::Kind::Float, line);
        pat->floatValue = -expr->lhs->floatValue;
        return pat;
      }
      break;
    }
    default:
      break;
  }
  throw EirError("expression cannot be used as a pattern", line, 1);
}

}  // namespace eir
