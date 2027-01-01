// Entry Function Validation - Header
//
// Validates that a function has a valid signature for use as an isolate
// entry point. Isolate entry functions must have specific signatures
// to ensure clean message-passing semantics.
//
// Valid signatures:
// - fn(bytes) -> bytes   (standard worker pattern)
// - fn() -> void         (long-running isolate, communicates via ports)

#pragma once
#include "runtime/vm/module_image.h"
#include <string>

namespace caldril::vm {

// EntrySignatureKind: What kind of entry signature a function has
enum class EntrySignatureKind {
  Invalid,        // Not a valid entry function
  BytesToBytes,   // fn(bytes) -> bytes
  VoidToVoid      // fn() -> void
};

// EntryValidationResult: Result of validating an entry function
struct EntryValidationResult {
  bool valid = false;
  EntrySignatureKind kind = EntrySignatureKind::Invalid;
  std::string error;  // Error message if invalid
  
  static EntryValidationResult ok(EntrySignatureKind k) {
    return {true, k, {}};
  }
  
  static EntryValidationResult fail(std::string msg) {
    return {false, EntrySignatureKind::Invalid, std::move(msg)};
  }
};

// Validate that a function can be used as an isolate entry point
//
// Checks:
// - Function exists
// - Argument count is 0 or 1
// - If 1 arg: arg type is bytes (Array)
// - Return type is bytes (Array) or void
//
// Parameters:
//   fn: The function to validate
//
// Returns:
//   EntryValidationResult with validity and signature kind
EntryValidationResult validateEntryFunction(const VmFunction& fn);

// Validate entry function by ID within a module
//
// Parameters:
//   module: The module containing the function
//   funcId: The function ID to validate
//
// Returns:
//   EntryValidationResult with validity and signature kind
EntryValidationResult validateEntryFunction(const ModuleImage& module, uint32_t funcId);

// Validate entry function by ID within a program (searches all modules)
//
// Parameters:
//   program: The loaded program
//   moduleIdx: The module index
//   funcId: The function ID within that module
//
// Returns:
//   EntryValidationResult with validity and signature kind
EntryValidationResult validateEntryFunction(
    const LoadedProgram& program, 
    uint16_t moduleIdx, 
    uint32_t funcId);

}  // namespace caldril::vm
