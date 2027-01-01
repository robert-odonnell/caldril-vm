#pragma once

#include "runtime/vm/opcodes/opcode_handler.h"
#include "runtime/vm/slot_storage.h"

namespace caldril::vm::opcodes {

// spec: VM-LAYOUT-011(5). A read never changes the array's storage.
// Check the receiver even on the miss edge, but box only on a hit.
class ArrayReader : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;

protected:
  // A handle from an erased source can still disagree at a plain
  // site. Compare against the actual array before taking the fast path.
  bool exact(uint16_t reg, uint32_t actual) const {
    return reg < fn.arrayElements.size() && actual && fn.arrayElements[reg] == actual;
  }

  void checkRead(const RuntimeTypeDescriptor& type, uint32_t actual, uint32_t pc) {
    const auto read = type.elementTypeId;
    const auto& caps = ctx.program.typeIsCapability;
    if (!actual || !read || !runtimeTypeDescriptor(ctx.program, actual) ||
        (actual < caps.size() && caps[actual]) || (read < caps.size() && caps[read]))
      trap(pc, TrapCode::TypeMismatch, "array has no readable element type");
    if (read != actual && read != ctx.program.objectTypeId &&
        !classAssignableTo(ctx.program, actual, read))
      trap(pc, TrapCode::TypeMismatch, "array has an incompatible read type");
  }

  void readElement(const IMemoryManager::ArrayView& array, size_t index, uint16_t destination,
                   const RuntimeTypeDescriptor* widening, uint32_t pc) {
    const auto element = array.items->get64(index);
    if (widening && !widening->elementNullable && array.elemIsRef && isAbsentHandle(cellI32(element)))
      trap(pc, TrapCode::TypeMismatch, "absent element in an array read");
    const bool scalar = elementKind(ctx.program, array) == IMemoryManager::ElementKind::Scalar;
    if (registerStorage(fn, destination) == (scalar ? SlotStorage::Scalar : SlotStorage::Reference)) {
      frame.regs[destination] = element;
      return;
    }
    if (!scalar || *array.elementKind != IMemoryManager::ElementKind::Scalar)
      trap(pc, TrapCode::TypeMismatch, "array element and register storage disagree");
    HandleError error{};
    const auto box = boxScalar(ctx.program, ctx.memory, array.elemTypeId, element, error);
    if (!box) trap(pc, error.code, error.reason);
    frame.regs[destination] = static_cast<uint32_t>(box);
    ctx.memory.maybeCollect(ctx.buildRoots);
  }
};

} // namespace caldril::vm::opcodes
