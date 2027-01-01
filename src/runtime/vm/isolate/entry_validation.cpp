// Entry Function Validation - Implementation
//
// Validates isolate entry function signatures.

#include "runtime/vm/isolate/entry_validation.h"

namespace caldril::vm {

EntryValidationResult validateEntryFunction(const VmFunction& fn) {
  // Check argument count: must be 0 or 1
  if (fn.argCount > 1) {
    return EntryValidationResult::fail(
        "Entry function must have 0 or 1 arguments, got " + 
        std::to_string(fn.argCount));
  }
  
  // For fn() -> void pattern
  if (fn.argCount == 0) {
    // A long-running isolate returns nothing; a returned value is not read.
    return EntryValidationResult::ok(EntrySignatureKind::VoidToVoid);
  }
  
  // For fn(bytes) -> bytes pattern (argCount == 1)
  // Check that the argument is a bytes/array type
  if (!fn.regTypes.empty() && fn.regTypes.size() > 1) {
    // regTypes[0] is return value, regTypes[1] is first arg
    VmValueType argType = fn.regTypes[1];
    if (argType != VmValueType::Array && argType != VmValueType::Handle) {
      return EntryValidationResult::fail(
          "Entry function argument must be bytes (Array), got type " +
          std::to_string(static_cast<int>(argType)));
    }
  }
  // If no type info, assume it's valid (bytecode was generated correctly)
  
  // Check return type
  if (!fn.regTypes.empty()) {
    VmValueType retType = fn.regTypes[0];
    if (retType != VmValueType::Array && retType != VmValueType::Handle) {
      return EntryValidationResult::fail(
          "Entry function must return bytes (Array), got type " +
          std::to_string(static_cast<int>(retType)));
    }
  }
  
  return EntryValidationResult::ok(EntrySignatureKind::BytesToBytes);
}

EntryValidationResult validateEntryFunction(const ModuleImage& module, uint32_t funcId) {
  if (funcId >= module.functions.size()) {
    return EntryValidationResult::fail(
        "Function ID " + std::to_string(funcId) + " out of range (module has " +
        std::to_string(module.functions.size()) + " functions)");
  }
  
  return validateEntryFunction(module.functions[funcId]);
}

EntryValidationResult validateEntryFunction(
    const LoadedProgram& program, 
    uint16_t moduleIdx, 
    uint32_t funcId) {
  
  if (moduleIdx >= program.modules.size()) {
    return EntryValidationResult::fail(
        "Module index " + std::to_string(moduleIdx) + " out of range");
  }
  
  const auto& loadedModule = program.modules[moduleIdx];
  if (!loadedModule.image) {
    return EntryValidationResult::fail("Module image is null");
  }
  return validateEntryFunction(*loadedModule.image, funcId);
}

}  // namespace caldril::vm
