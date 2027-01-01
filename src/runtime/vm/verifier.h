// VM Bytecode Verifier
//
// This file provides the bytecode verification interface. The verifier performs
// static analysis on bytecode to ensure it's safe to execute, checking for:
//
// - Valid opcode usage and operand types
// - Register and local variable bounds
// - Branch target validity
// - Type consistency for operations
//
// Verification should be performed on all bytecode before execution to prevent
// runtime crashes and ensure VM safety guarantees.

#pragma once

#include <string>
#include "runtime/vm/module_image.h"

namespace caldril::vm {

struct LoadDetails;

// spec: VM-VER-010(6), VM-VER-015(1). Bounded observations from the
// verifier itself. No tracing storage is needed by a normal module load.
struct VerificationNotes {
  struct Check { uint32_t pc; uint16_t reg; std::string expected; };
  std::vector<Check> checks;
  std::vector<uint32_t> accepted;
  bool truncated = false;
  void note(uint32_t pc, uint16_t reg, const char* expected) {
    if (checks.size() < 65536) checks.push_back({pc, reg, expected});
    else truncated = true;
  }
};
bool explainFunction(const ModuleImage& module, const VmFunction& fn,
                     std::string* error, VerificationNotes& notes);

// Verify a module image's bytecode for safety and correctness
//
// Parameters:
//   module: The module image to verify
//   outError: If verification fails, receives a descriptive error message
//
// Returns:
//   true if the module is valid and safe to execute
//   false if verification failed (outError contains the reason)
//
// The verifier checks:
// - All functions have valid bytecode
// - Registers and locals are within bounds
// - Branch targets point to valid instructions
// - String IDs reference valid strings
// - Function calls reference valid functions
// - Type-specific operations have correct operand types
bool verify(const ModuleImage& module, std::string* outError);

// Verify a single function's bytecode in the context of a module image.
bool verifyFunction(const ModuleImage& module, const VmFunction& fn, std::string* outError,
                    LoadDetails* details = nullptr);

} // namespace caldril::vm
