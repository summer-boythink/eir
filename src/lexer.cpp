#include "lexer.h"

#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <string>

#include "error.h"

namespace eir {

Lexer::Lexer(std::string source) : source_(std::move(source)) {}

char Lexer::peek(size_t ahead) const {
  if (pos_ + ahead >= source_.size()) return '\0';
  return source_[pos_ + ahead];
}

char Lexer::advance() {
  char c = source_[pos_++];
  if (c == '\n') {
    ++line_;
    column_ = 1;
  } else {
    ++column_;
  }
  return c;
}

bool Lexer::match(char c) {
  if (peek() == c) {
    advance();
    return true;
  }
  return false;
}

Token Lexer::make(TokenKind kind, int startLine, int startColumn) {
  Token t;
  t.kind = kind;
  t.line = startLine;
  t.column = startColumn;
  return t;
}

void Lexer::skipSpaceAndComments() {
  for (;;) {
    while (!atEnd() && std::isspace(static_cast<unsigned char>(peek()))) {
      advance();
    }
    if (!atEnd() && peek() == '%') {
      while (!atEnd() && peek() != '\n') advance();
      continue;
    }
    break;
  }
}

std::string Lexer::decodeEscapes(char quote) {
  std::string out;
  while (!atEnd()) {
    char c = advance();
    if (c == quote) return out;
    if (c != '\\') {
      out.push_back(c);
      continue;
    }
    if (atEnd()) break;
    char e = advance();
    switch (e) {
      case 'n': out.push_back('\n'); break;
      case 't': out.push_back('\t'); break;
      case 'r': out.push_back('\r'); break;
      case '0': out.push_back('\0'); break;
      case '\\': out.push_back('\\'); break;
      case '"': out.push_back('"'); break;
      case '\'': out.push_back('\''); break;
      case 'x': {
        int value = 0;
        int digits = 0;
        while (digits < 2) {
          char h = peek();
          int d;
          if (h >= '0' && h <= '9') d = h - '0';
          else if (h >= 'a' && h <= 'f') d = h - 'a' + 10;
          else if (h >= 'A' && h <= 'F') d = h - 'A' + 10;
          else break;
          value = value * 16 + d;
          advance();
          ++digits;
        }
        if (digits == 0) {
          throw EirError("invalid \\x escape", line_, column_);
        }
        out.push_back(static_cast<char>(value));
        break;
      }
      default:
        // Erlang ignores the backslash for unknown escapes; we keep it.
        out.push_back(e);
        break;
    }
  }
  throw EirError("unterminated quoted literal", line_, column_);
}

Token Lexer::lexNumber() {
  int startLine = line_;
  int startColumn = column_;
  size_t start = pos_;

  while (!atEnd() && std::isdigit(static_cast<unsigned char>(peek()))) advance();

  bool isFloat = false;
  if (peek() == '.' && std::isdigit(static_cast<unsigned char>(peek(1)))) {
    isFloat = true;
    advance();  // '.'
    while (!atEnd() && std::isdigit(static_cast<unsigned char>(peek()))) advance();
  }

  // Exponent: 1e10, 1.5e-3. Only consume if it is well formed.
  if (peek() == 'e' || peek() == 'E') {
    size_t p = pos_ + 1;
    if (p < source_.size() && (source_[p] == '+' || source_[p] == '-')) ++p;
    if (p < source_.size() &&
        std::isdigit(static_cast<unsigned char>(source_[p]))) {
      isFloat = true;
      advance();  // e/E
      if (peek() == '+' || peek() == '-') advance();
      while (!atEnd() && std::isdigit(static_cast<unsigned char>(peek()))) advance();
    }
  }

  std::string text = source_.substr(start, pos_ - start);
  Token token = make(isFloat ? TokenKind::Float : TokenKind::Int, startLine,
                     startColumn);
  token.text = text;

  if (isFloat) {
    errno = 0;
    char* end = nullptr;
    token.floatValue = std::strtod(text.c_str(), &end);
    if (errno == ERANGE || end == text.c_str() || *end != '\0') {
      throw EirError("invalid floating point literal '" + text + "'", startLine,
                     startColumn);
    }
  } else {
    errno = 0;
    char* end = nullptr;
    token.intValue = std::strtoll(text.c_str(), &end, 10);
    if (errno == ERANGE || end == text.c_str() || *end != '\0') {
      throw EirError("integer literal out of range: '" + text + "'", startLine,
                     startColumn);
    }
  }
  return token;
}

Token Lexer::lexIdentifier() {
  int startLine = line_;
  int startColumn = column_;
  size_t start = pos_;
  bool isVar = std::isupper(static_cast<unsigned char>(peek())) || peek() == '_';
  advance();
  while (!atEnd()) {
    char c = peek();
    if (std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '@') {
      advance();
    } else {
      break;
    }
  }
  Token token = make(isVar ? TokenKind::Var : TokenKind::Atom, startLine,
                     startColumn);
  token.text = source_.substr(start, pos_ - start);
  return token;
}

Token Lexer::lexQuotedAtom() {
  int startLine = line_;
  int startColumn = column_;
  advance();  // opening quote
  Token token = make(TokenKind::Atom, startLine, startColumn);
  token.text = decodeEscapes('\'');
  return token;
}

Token Lexer::lexString() {
  int startLine = line_;
  int startColumn = column_;
  advance();  // opening quote
  Token token = make(TokenKind::String, startLine, startColumn);
  token.text = decodeEscapes('"');
  return token;
}

std::vector<Token> Lexer::tokenize() {
  std::vector<Token> tokens;
  for (;;) {
    skipSpaceAndComments();
    int startLine = line_;
    int startColumn = column_;
    if (atEnd()) {
      tokens.push_back(make(TokenKind::End, startLine, startColumn));
      break;
    }

    char c = peek();
    if (std::isdigit(static_cast<unsigned char>(c))) {
      tokens.push_back(lexNumber());
      continue;
    }
    if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
      tokens.push_back(lexIdentifier());
      continue;
    }
    if (c == '\'') {
      tokens.push_back(lexQuotedAtom());
      continue;
    }
    if (c == '"') {
      tokens.push_back(lexString());
      continue;
    }

    // Multi-character symbols first.
    if (c == '-' && peek(1) == '>') {
      advance();
      advance();
      Token t = make(TokenKind::Symbol, startLine, startColumn);
      t.text = "->";
      tokens.push_back(t);
      continue;
    }
    if (c == '=' && peek(1) == '<') {
      advance();
      advance();
      Token t = make(TokenKind::Symbol, startLine, startColumn);
      t.text = "=<";
      tokens.push_back(t);
      continue;
    }
    if (c == '<' && peek(1) == '=') {
      advance();
      advance();
      Token t = make(TokenKind::Symbol, startLine, startColumn);
      t.text = "=<";
      tokens.push_back(t);
      continue;
    }
    if (c == '>' && peek(1) == '=') {
      advance();
      advance();
      Token t = make(TokenKind::Symbol, startLine, startColumn);
      t.text = ">=";
      tokens.push_back(t);
      continue;
    }
    if (c == '=' && peek(1) == '=') {
      advance();
      advance();
      Token t = make(TokenKind::Symbol, startLine, startColumn);
      t.text = "==";
      tokens.push_back(t);
      continue;
    }
    if (c == '/' && peek(1) == '=') {
      advance();
      advance();
      Token t = make(TokenKind::Symbol, startLine, startColumn);
      t.text = "/=";
      tokens.push_back(t);
      continue;
    }

    static const std::string singles = "(){}[],;.!-=<>+-*/|:";
    if (singles.find(c) != std::string::npos) {
      advance();
      Token t = make(TokenKind::Symbol, startLine, startColumn);
      t.text = std::string(1, c);
      tokens.push_back(t);
      continue;
    }

    throw EirError(std::string("unexpected character '") + c + "'", startLine,
                   startColumn);
  }
  return tokens;
}

}  // namespace eir
