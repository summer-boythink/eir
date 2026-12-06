#include "eir_hotswap.h"

#include <cstdint>

namespace {

uint64_t addOne(uint64_t x) { return x + 1; }
uint64_t addTwo(uint64_t x) { return x + 2; }

using UnaryFn = uint64_t (*)(uint64_t);

}  // namespace

int main() {
  void* slot = reinterpret_cast<void*>(&addOne);
  if (eir_register_export("test_mod", "inc", 1, &slot) != 0) return 1;
  if (eir_export_count() != 1) return 2;
  if (reinterpret_cast<UnaryFn>(slot)(10) != 11) return 3;

  if (eir_hot_swap("test_mod", "inc", 1, reinterpret_cast<void*>(&addTwo)) !=
      0) {
    return 4;
  }
  if (reinterpret_cast<UnaryFn>(slot)(10) != 12) return 5;

  if (eir_hot_swap("test_mod", "missing", 1,
                   reinterpret_cast<void*>(&addTwo)) != 1) {
    return 6;
  }
  return 0;
}
