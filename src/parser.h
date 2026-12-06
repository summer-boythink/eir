#pragma once

#include <vector>

#include "ast.h"
#include "lexer.h"

namespace eir {

class Parser {
 public:
  explicit Parser(std::vector<Token> tokens);

  Module parseModule();

 private:
  const Token& peek(size_t ahead = 0) const;
  const Token& current() const { return peek(0); }
  bool atEnd() const;
  bool checkSymbol(const char* s) const;
  bool checkKeyword(const char* s) const;
  bool acceptSymbol(const char* s);
  bool acceptKeyword(const char* s);
  const Token& expectSymbol(const char* s);
  const Token& expectKeyword(const char* s);
  const Token& expectAtom();
  const Token& expectVar();
  const Token& expectInt();

  [[noreturn]] void error(const std::string& message) const;
  [[noreturn]] void errorAt(const Token& token, const std::string& message) const;

  // Top level.
  void parseAttribute(Module& module);
  Function parseFunction();
  FunctionClause parseFunctionClause();
  std::vector<PatternPtr> parsePatternList(const char* closing);

  // Expressions.
  ExprPtr parseExpr();
  ExprPtr parseMatch();
  ExprPtr parseSend();
  ExprPtr parseOrElse();
  ExprPtr parseAndAlso();
  ExprPtr parseCompare();
  ExprPtr parseAdd();
  ExprPtr parseMul();
  ExprPtr parseUnary();
  ExprPtr parsePostfix();
  ExprPtr parsePrimary();
  ExprPtr parseTuple();
  ExprPtr parseList();
  ExprPtr parseCase();
  ExprPtr parseReceive();
  ExprPtr parseFun();
  ExprPtr parseFunRef();
  ExprPtr parseBlock();
  std::vector<ExprPtr> parseCallArgs();
  std::vector<ExprPtr> parseBody();

  // Patterns.
  PatternPtr parsePattern();
  PatternPtr exprToPattern(ExprPtr expr);

  std::vector<Token> tokens_;
  size_t pos_ = 0;
};

}  // namespace eir
