#pragma once

#include <stdexcept>
#include <string>

namespace eir {

// All user-facing compiler errors carry a source position and are rendered
// as: file:line:column: error: message
struct EirError : std::runtime_error {
  int line;
  int column;
  std::string file;

  EirError(std::string message, int ln = 0, int col = 0)
      : std::runtime_error(std::move(message)), line(ln), column(col) {}
};

}  // namespace eir
