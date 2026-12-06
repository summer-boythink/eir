#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace eir {

enum class TokenKind {
  End,
  Atom,    // lowercase identifier or 'quoted atom'
  Var,     // Uppercase identifier or _
  Int,
  Float,
  String,
  Symbol
};

struct Token {
  TokenKind kind = TokenKind::End;
  std::string text;
  int64_t intValue = 0;
  double floatValue = 0.0;
  int line = 1;
  int column = 1;

  bool is(const char* s) const { return kind == TokenKind::Symbol && text == s; }
  bool isKeyword(const char* s) const {
    return kind == TokenKind::Atom && text == s;
  }
};

class Lexer {
 public:
  explicit Lexer(std::string source);

  std::vector<Token> tokenize();

 private:
  char peek(size_t ahead = 0) const;
  char advance();
  bool match(char c);
  bool atEnd() const { return pos_ >= source_.size(); }
  void skipSpaceAndComments();
  Token make(TokenKind kind, int startLine, int startColumn);

  Token lexNumber();
  Token lexIdentifier();
  Token lexQuotedAtom();
  Token lexString();

  std::string decodeEscapes(char quote);

  std::string source_;
  size_t pos_ = 0;
  int line_ = 1;
  int column_ = 1;
};

}  // namespace eir
