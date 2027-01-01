#pragma once

#include "runtime/vm/intrinsics/box_intrinsics.h"

namespace caldril::vm::opcodes {

// spec: VM-EXEC-017(6). This does not poll. The caller first publishes
// the converted cell in the typed destination or the new callee frame.
inline VmCell convertCallCell(const LoadedProgram& program, IMemoryManager& memory,
                              LoadedProgram::Conversion plan, VmCell value, uint32_t pc) {
  if (plan.extract) {
    const auto handle = cellI32(value);
    if (isAbsentHandle(handle)) {
      if (plan.nullable)
        return handle;
      throw TrapException(pc, TrapCode::TypeMismatch, "missing value in an adapted call");
    }
    intrinsics::RuntimeTypeOperations types(program, memory, pc);
    return types.cast(static_cast<int32_t>(plan.type), handle).value;
  }
  HandleError error{};
  const auto handle = boxScalar(program, memory, plan.type, value, error);
  if (!handle)
    throw TrapException(pc, error.code, error.reason);
  return handle;
}

} // namespace caldril::vm::opcodes
