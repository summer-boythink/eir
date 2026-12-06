#pragma once

#include <cstdint>

extern "C" {

// Registers a writable exported-function slot. Called automatically by the
// generated eir_register_exports() before eir_boot().
int eir_register_export(const char* module, const char* function, int32_t arity,
                        void** slot);

// Atomically replaces the implementation behind an exported slot. The new
// implementation must use the ABI: uint64_t fn(uint64_t arg0, ...).
// Returns 0 on success, 1 if the export is unknown, 2 for invalid arguments.
int eir_hot_swap(const char* module, const char* function, int32_t arity,
                 void* implementation);

uint64_t eir_export_count();

}  // extern "C"
