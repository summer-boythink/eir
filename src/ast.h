#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace eir {

struct Pattern;
using PatternPtr = std::unique_ptr<Pattern>;

struct Expr;
using ExprPtr = std::unique_ptr<Expr>;

// A pattern is what appears on the left of "=", in a function head,
// in a case clause, or in a receive clause.
struct Pattern {
  enum class Kind { Var, Wildcard, Int, Float, Atom, Tuple, List };

  Kind kind = Kind::Wildcard;
  int line = 0;
  std::string text;             // variable name or atom name
  int64_t intValue = 0;
  double floatValue = 0.0;
  std::vector<PatternPtr> elems;
  PatternPtr tail;              // [a, b | Tail]

  Pattern() = default;
  explicit Pattern(Kind k, int ln = 0) : kind(k), line(ln) {}
};

struct CaseClause {
  PatternPtr pattern;
  ExprPtr guard;
  std::vector<ExprPtr> body;
  int line = 0;
};

struct Expr {
  enum class Kind {
    Int,
    Float,
    Atom,
    String,
    Var,
    Tuple,
    List,
    Call,
    Fun,      // fun(Args) -> Body end
    FunRef,   // fun name/arity
    Case,
    Receive,
    Match,    // Pattern = Expr
    Unary,
    Binary,
    Block     // begin E1, E2 end
  };

  Kind kind;
  int line = 0;
  int64_t intValue = 0;
  double floatValue = 0.0;
  std::string text;             // atom/var/string text, operator

  std::vector<ExprPtr> elems;   // tuple/list elements, call args, block body
  ExprPtr callee;               // call target
  ExprPtr lhs;                  // unary operand / binary lhs
  ExprPtr rhs;                  // binary rhs / match value
  ExprPtr listTail;             // list tail
  ExprPtr subject;              // case subject

  PatternPtr pattern;           // match lhs
  std::vector<std::string> params;
  std::vector<ExprPtr> body;    // fun body
  std::vector<CaseClause> clauses;

  std::string funName;          // FunRef
  int funArity = 0;

  std::string moduleName;       // remote call: module:function(...)
  std::string remoteName;

  explicit Expr(Kind k, int ln = 0) : kind(k), line(ln) {}
};

struct FunctionClause {
  std::vector<PatternPtr> patterns;
  ExprPtr guard;
  std::vector<ExprPtr> body;
  int line = 0;
};

struct Function {
  std::string name;
  int arity = 0;
  int line = 0;
  std::vector<FunctionClause> clauses;
};

struct Module {
  std::string name;
  std::string sourceFile;
  std::vector<std::pair<std::string, int>> exports;
  std::vector<Function> functions;

  const Function* findFunction(const std::string& name, int arity) const {
    for (const auto& f : functions) {
      if (f.name == name && f.arity == arity) return &f;
    }
    return nullptr;
  }

  bool exportsFunction(const std::string& name, int arity) const {
    for (const auto& e : exports) {
      if (e.first == name && e.second == arity) return true;
    }
    return false;
  }
};

struct Program {
  std::vector<Module> modules;

  const Module* findModule(const std::string& name) const {
    for (const auto& m : modules) {
      if (m.name == name) return &m;
    }
    return nullptr;
  }
};

}  // namespace eir
