#pragma once

#include "runtime/vm/opcodes/array_read.h"
#include "runtime/vm/intrinsics/box_intrinsics.h"

namespace caldril::vm::opcodes {

// Constant Operations

class I32ConstHandler : public ConstHandler {
public:
  using ConstHandler::ConstHandler;
protected:
  int32_t getValue(const DecodedInst& inst, uint32_t) override {
    return inst.imm;
  }
};

class BoolConstHandler : public ConstHandler {
public:
  using ConstHandler::ConstHandler;
protected:
  int32_t getValue(const DecodedInst& inst, uint32_t) override {
    return inst.imm8 ? 1 : 0;
  }
};

class ConstTidHandler : public ConstHandler {
public:
  using ConstHandler::ConstHandler;
protected:
  int32_t getValue(const DecodedInst& inst, uint32_t) override {
    return static_cast<int32_t>(inst.uimm);
  }
};

class TypedCastHandler : public ArrayReader {
public:
  using ArrayReader::ArrayReader;

  // A cast to a type parameter whose argument is object: a union's carrier, so
  // the value is already of the type. It stays what it is, where a cast to the
  // type object itself refuses a boxed scalar and unwraps an interface value.
  bool keepsCarrier(const DecodedInst& inst) const {
    return inst.a < fn.regRoles.size() && fn.regRoles[inst.a] == RmodValueSlotRole::GenericAbi &&
        runtimeTypeKind(ctx.program, inst.uimm) == RuntimeTypeKind::Object;
  }

  // spec: VM-EXEC-010(1), VM-EXEC-010(2)
  Step execute(const DecodedInst& inst, uint32_t pc) override {
    validateReg(inst.a, pc);
    validateReg(inst.b, pc);
    const auto source = cellI32(frame.regs[inst.b]);
    if (inst.op == Op::CAST_NONNULL && isAbsentHandle(source)) {
      if (inst.messageIndex >= currentModule.stringPool.size())
        trap(pc, TrapCode::InvalidString, "invalid cast message");
      const auto& message = currentModule.stringPool[inst.messageIndex];
      fiber.discardPendingThrow();
      metering::copyBytes(message.size());
      trap(pc, TrapCode::NullDeref, message);
    }
    // spec: VM-LAYOUT-011(5). Nothing is copied or retyped in
    // the heap. An erased read uses the array's own storage.
    if (inst.op == Op::ARRAY_VIEW && runtimeTypeKind(ctx.program, inst.uimm) == RuntimeTypeKind::Array) {
      IMemoryManager::ArrayView array{};
      HandleError error{};
      if (!getArrayView(&ctx.memory, source, array, error))
        trap(pc, error.code, error.reason);
      checkRead(*runtimeTypeDescriptor(ctx.program, inst.uimm), array.elemTypeId, pc);
      frame.regs[inst.a] = source;
      return Step::Continue;
    }
    if (inst.op != Op::TYPE_TEST && keepsCarrier(inst)) {
      frame.regs[inst.a] = source;
      return Step::Continue;
    }
    intrinsics::RuntimeTypeOperations types(ctx.program, ctx.memory, pc);
    const auto target = static_cast<int32_t>(inst.uimm);
    if (inst.op == Op::TYPE_TEST) {
      frame.regs[inst.a] = types.test(target, source);
      return Step::Continue;
    }
    // spec: VM-GC-003(2)
    const auto result = types.cast(target, source);
    frame.regs[inst.a] = result.value;
    if (result.allocated)
      ctx.memory.maybeCollect(ctx.buildRoots);
    return Step::Continue;
  }
};

class StringConstHandler : public ConstHandler {
public:
  using ConstHandler::ConstHandler;
protected:
  int32_t getValue(const DecodedInst& inst, uint32_t pc) override {
    const auto sid = inst.uimm;
    if (sid >= currentModule.stringPool.size())
      trap(pc, TrapCode::InvalidString, "invalid string constant");
    // VM-GC-003(1), VM-VAL-003(3): only the immutable bytes are shared.
    // The alias keeps the image alive even in a detached heap snapshot.
    const auto& value = currentModule.stringPool[sid];
    const auto& images = ctx.program.ownedImages;
    // The Release crossover is 16 bytes, just beyond libstdc++ inline storage.
    const bool share = value.size() >= 16 && images && frame.moduleIndex < images->size() &&
                       &(*images)[frame.moduleIndex] == &currentModule;
    const auto handle = share
        ? ctx.memory.allocStringLiteral(std::shared_ptr<const std::string>(images, &value))
        : ctx.memory.allocString(value);
    if (ctx.memory.collectionDue()) {
      auto roots = ctx.buildRoots();
      roots.retainedReferences.push_back(handle);
      ctx.memory.maybeCollect(roots);
    }
    return handle;
  }
};

} // namespace caldril::vm::opcodes
