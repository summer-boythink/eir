#pragma once

#include <memory>
#include <string>

#include "ast.h"

namespace llvm {
class Module;
}

namespace eir {

class CodeGenerator {
 public:
  CodeGenerator(Program& program, std::string entryModule);
  ~CodeGenerator();

  // The returned module is owned by the generator; keep the generator alive
  // until emission/optimization is done.
  llvm::Module* generate();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace eir
