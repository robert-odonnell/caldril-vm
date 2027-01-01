#pragma once

#include <bit>
#include <limits>

#include "runtime/vm/opcodes/array_read.h"
#include "runtime/vm/slot_storage.h"

namespace caldril::vm::opcodes {

class ArrayAccessHandler : public ArrayReader {
public:
  using ArrayReader::ArrayReader;

  // spec: VM-EXEC-010(1), VM-EXEC-010(2)
  Step execute(const DecodedInst& inst, uint32_t pc) override {
    const bool set = inst.op == Op::ARR_SET_I32 || inst.op == Op::ARR_SET_F64;
    const bool length = inst.op == Op::ARR_LEN_F64;
    const auto arrayReg = set ? inst.a : inst.b;
    validateReg(inst.a, pc);
    validateReg(inst.b, pc);
    if (!length)
      validateReg(inst.c, pc);
    const auto handle = cellI32(frame.regs[arrayReg]);
    HandleError error{};
    if (length) {
      IMemoryManager::ArrayView array{};
      if (!getArrayView(&ctx.memory, handle, array, error))
        trap(pc, error.code, error.reason);
      frame.regs[inst.a] = std::bit_cast<VmCell>(static_cast<double>(array.items->size()));
      return Step::Continue;
    }

    const auto indexReg = set ? inst.b : inst.c;
    int32_t indexValue = cellI32(frame.regs[indexReg]);
    if (inst.op == Op::ARR_GET_F64 || inst.op == Op::ARR_SET_F64) {
      const auto number = std::bit_cast<double>(frame.regs[indexReg]);
      const bool inRange = number >= 0 && number <= std::numeric_limits<int32_t>::max();
      const auto whole = inRange ? static_cast<int32_t>(number) : -1;
      indexValue = static_cast<double>(whole) == number ? whole : -1;
    }
    // The actual array controls both the bounds and the storage interpretation,
    // including when a value reached this operation through an erased reference.
    auto indexOf = [&](const auto& array) {
      std::size_t index = 0;
      if (!parseArrayIndex(indexValue, array.items->size(), index, error))
        trap(pc, error.code, error.reason);
      return index;
    };
    auto agrees = [&](const auto& array, uint16_t valueReg) {
      const bool scalar = elementKind(ctx.program, array) == IMemoryManager::ElementKind::Scalar;
      return registerStorage(fn, valueReg) == (scalar ? SlotStorage::Scalar : SlotStorage::Reference);
    };
    auto disagree = [&] { trap(pc, TrapCode::TypeMismatch, "array element and register storage disagree"); };
    if (set) {
      IMemoryManager::ArrayViewMut array{};
      if (!getArrayViewMut(&ctx.memory, handle, array, error))
        trap(pc, error.code, error.reason);
      // spec: VM-LAYOUT-011(5). A widening is never evidence for a write.
      if (!exact(arrayReg, array.elemTypeId)) {
        const auto* type = runtimeTypeDescriptor(ctx.program, operandType(arrayReg));
        if (type && type->kind == RuntimeTypeKind::Array && type->elementTypeId != array.elemTypeId)
          trap(pc, TrapCode::TypeMismatch, "cannot store through a widened array");
      }
      const auto index = indexOf(array);
      if (!agrees(array, inst.c))
        disagree();
      if (*array.elementKind == IMemoryManager::ElementKind::Scalar)
        array.items->set64(index, frame.regs[inst.c]);
      else if (!storeArrayElement(ctx.program, ctx.memory, array, index, frame.regs[inst.c], error))
        trap(pc, error.code, error.reason);
    } else {
      IMemoryManager::ArrayView array{};
      if (!getArrayView(&ctx.memory, handle, array, error))
        trap(pc, error.code, error.reason);
      const auto index = indexOf(array);
      const auto* type = exact(arrayReg, array.elemTypeId) ? nullptr :
          runtimeTypeDescriptor(ctx.program, operandType(arrayReg));
      const bool widened = type && type->kind == RuntimeTypeKind::Array && type->elementTypeId != array.elemTypeId;
      if (widened) checkRead(*type, array.elemTypeId, pc);
      readElement(array, index, inst.a, widened ? type : nullptr, pc);
    }
    return Step::Continue;
  }
};

} // namespace caldril::vm::opcodes
