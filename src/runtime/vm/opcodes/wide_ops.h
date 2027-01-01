#pragma once

// 64-bit values (i64, f64) in whole register cells.
// An i64 is the cell's two's-complement value; an f64 is the cell's IEEE 754
// binary64 bit pattern. In a heap object a 64-bit field spans two consecutive
// 32-bit slots, low half first.

#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>

#include "runtime/vm/f64_math.h"
#include "runtime/vm/opcodes/opcode_handler.h"

namespace caldril::vm::opcodes {

namespace detail {

inline double f64FromBits(VmCell bits) noexcept {
  return std::bit_cast<double>(bits);
}

// Every NaN an operation produces is stored as the one quiet NaN.
inline VmCell f64ToBits(double value) noexcept {
  if (std::isnan(value))
    return static_cast<VmCell>(0x7FF8000000000000LL);
  return std::bit_cast<VmCell>(value);
}

// Float to integer conversions truncate toward zero and saturate at the
// target's bounds; NaN converts to zero.
template <typename Integer, typename Float>
Integer saturatingTruncate(Float value) noexcept {
  if (std::isnan(value))
    return 0;
  constexpr auto lowest = static_cast<Float>(std::numeric_limits<Integer>::min());
  // 2^N exactly: the first value past the maximum for a signed N+1-bit type.
  constexpr auto limit = -lowest;
  if (value >= limit)
    return std::numeric_limits<Integer>::max();
  if (value <= lowest)
    return std::numeric_limits<Integer>::min();
  return static_cast<Integer>(value);
}

} // namespace detail

// Register-only operations over whole cells.

class Binary64OpHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;

  Step execute(const DecodedInst& inst, uint32_t pc) override {
    validateReg(inst.a, pc, "invalid dest reg");
    validateReg(inst.b, pc, "invalid src reg");
    validateReg(inst.c, pc, "invalid src reg");
    frame.regs[inst.a] = compute(frame.regs[inst.b], frame.regs[inst.c], pc);
    return Step::Continue;
  }

protected:
  virtual VmCell compute(VmCell lhs, VmCell rhs, uint32_t pc) = 0;
};

class Unary64OpHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;

  Step execute(const DecodedInst& inst, uint32_t pc) override {
    validateReg(inst.a, pc, "invalid dest reg");
    validateReg(inst.b, pc, "invalid src reg");
    frame.regs[inst.a] = compute(frame.regs[inst.b], pc);
    return Step::Continue;
  }

protected:
  virtual VmCell compute(VmCell value, uint32_t pc) = 0;
};

class F64ConstHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;

  Step execute(const DecodedInst& inst, uint32_t pc) override {
    validateReg(inst.a, pc, "invalid dest reg");
    frame.regs[inst.a] = detail::f64ToBits(detail::f64FromBits(inst.imm64));
    return Step::Continue;
  }
};

class F64RemainderOpHandler : public Binary64OpHandler {
public:
  using Binary64OpHandler::Binary64OpHandler;

protected:
  VmCell compute(VmCell lhs, VmCell rhs, uint32_t) override {
    return detail::f64ToBits(f64math::remainder(detail::f64FromBits(lhs), detail::f64FromBits(rhs)));
  }
};

// f64: IEEE 754 binary64, round to nearest even, never traps; NaN is
// unordered in comparisons.

#define RILL_F64_ARITHMETIC(NAME, OPERATOR)                                    \
  class NAME : public Binary64OpHandler {                                      \
  public:                                                                      \
    using Binary64OpHandler::Binary64OpHandler;                                \
  protected:                                                                   \
    VmCell compute(VmCell lhs, VmCell rhs, uint32_t) override {                \
      return detail::f64ToBits(                                                \
          detail::f64FromBits(lhs) OPERATOR detail::f64FromBits(rhs));         \
    }                                                                          \
  };

RILL_F64_ARITHMETIC(F64AddHandler, +)
RILL_F64_ARITHMETIC(F64SubHandler, -)
RILL_F64_ARITHMETIC(F64MulHandler, *)
RILL_F64_ARITHMETIC(F64DivHandler, /)
#undef RILL_F64_ARITHMETIC

#define RILL_F64_COMPARE(NAME, OPERATOR)                                       \
  class NAME : public Binary64OpHandler {                                      \
  public:                                                                      \
    using Binary64OpHandler::Binary64OpHandler;                                \
  protected:                                                                   \
    VmCell compute(VmCell lhs, VmCell rhs, uint32_t) override {                \
      return detail::f64FromBits(lhs) OPERATOR detail::f64FromBits(rhs) ? 1    \
                                                                         : 0;  \
    }                                                                          \
  };

RILL_F64_COMPARE(F64EqHandler, ==)
RILL_F64_COMPARE(F64NeHandler, !=)
RILL_F64_COMPARE(F64LtHandler, <)
RILL_F64_COMPARE(F64LeHandler, <=)
RILL_F64_COMPARE(F64GtHandler, >)
RILL_F64_COMPARE(F64GeHandler, >=)
#undef RILL_F64_COMPARE

class F64NegHandler : public Unary64OpHandler {
public:
  using Unary64OpHandler::Unary64OpHandler;
protected:
  VmCell compute(VmCell value, uint32_t) override {
    return detail::f64ToBits(-detail::f64FromBits(value));
  }
};

// Conversions. An i32 is a cell's low half; u8 is zero-extended there, so
// I32_TO_F64 also converts u8.

#define RILL_CONVERSION(NAME, EXPRESSION)                                      \
  class NAME : public Unary64OpHandler {                                       \
  public:                                                                      \
    using Unary64OpHandler::Unary64OpHandler;                                  \
  protected:                                                                   \
    VmCell compute(VmCell value, uint32_t) override { return EXPRESSION; }     \
  };

RILL_CONVERSION(I32ToF64Handler,
                detail::f64ToBits(static_cast<double>(cellI32(value))))
RILL_CONVERSION(I64ToF64Handler,
                detail::f64ToBits(static_cast<double>(value)))
RILL_CONVERSION(F64ToI32Handler,
                (detail::saturatingTruncate<int32_t, double>(detail::f64FromBits(value))))
#undef RILL_CONVERSION

// 64-bit field access: the field's two consecutive slots.

namespace detail {

// A 64-bit field's two slots must both be scalar: storing integer bits into
// a reference or capability slot would forge authority or a handle. The one
// exception is a type-parameter field instantiated at i64 or f64,
// whose low slot is a generic reference slot that the GC,
// promotion, and transfer read by that exact scalar type.
inline bool wideFieldSlotsAreScalar(const LoadedProgram& program,
                                    uint32_t typeId,
                                    uint16_t fieldIndex) {
  const VmModule::VmClassLayout* layout = nullptr;
  HandleError error{};
  if (!getFieldLayout(program, typeId, layout, error))
    return false;
  if (static_cast<std::size_t>(fieldIndex) + 1 >= layout->fieldCount)
    return false;
  for (uint16_t slot = fieldIndex; slot <= fieldIndex + 1; ++slot) {
    if (layout->isCapabilityField(slot))
      return false;
    if (slot < layout->fieldIsRef.size() && layout->fieldIsRef[slot] != 0) {
      const auto exactTypeId = slot == fieldIndex
          ? objectFieldExactType(program, typeId, fieldIndex)
          : 0;
      if (exactTypeId == 0 ||
          (exactTypeId != program.i64TypeId && exactTypeId != program.f64TypeId)) {
        return false;
      }
    }
  }
  return true;
}

// A type-parameter field holds a whole cell over two slots.
// The low slot follows the type argument, so it is a reference slot for a
// reference argument; the high slot is always scalar, and neither slot is a
// capability.
inline bool wideGenericFieldSlots(const LoadedProgram& program,
                                  uint32_t typeId,
                                  uint16_t fieldIndex,
                                  const VmModule::VmClassLayout*& layout) {
  HandleError error{};
  if (!getFieldLayout(program, typeId, layout, error))
    return false;
  const auto high = static_cast<std::size_t>(fieldIndex) + 1;
  if (high >= layout->fieldCount ||
      (high < layout->fieldIsRef.size() && layout->fieldIsRef[high] != 0)) {
    return false;
  }
  return !layout->isCapabilityField(fieldIndex) && !layout->isCapabilityField(static_cast<uint16_t>(high));
}

} // namespace detail

class LdFieldWideHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;

  Step execute(const DecodedInst& inst, uint32_t instPc) override {
    if (inst.a >= frame.regs.size() || inst.b >= frame.regs.size())
      trap(instPc, TrapCode::InvalidReg, "invalid field reg");
    HandleError err{};
    IMemoryManager::ObjectView obj;
    std::size_t slot = 0;
    if (!resolveObjectFieldSlot(ctx.program, &ctx.memory, cellI32(frame.regs[inst.b]),
                                inst.c, obj, slot, err)) {
      trap(instPc, err.code, err.reason);
    }
    const VmModule::VmClassLayout* layout = nullptr;
    if (slot + 1 >= obj.fields->size() ||
        !detail::wideGenericFieldSlots(ctx.program, obj.typeId, inst.c, layout)) {
      trap(instPc, TrapCode::TypeMismatch, "field is not a type-parameter field");
    }
    // spec: VM-VER-017(6). Never interpret a missing result or the
    // bits in a different specialization as this task's result.
    if (obj.taskBound && (!obj.resultWritten || !operandType(inst.a) ||
        objectFieldExactType(ctx.program, obj.typeId, inst.c) != operandType(inst.a)))
      trap(instPc, TrapCode::TypeMismatch, "invalid task result read");
    VmCell value = 0;
    std::memcpy(&value, obj.fields->data() + slot, sizeof(value));
    frame.regs[inst.a] = value;
    return Step::Continue;
  }
};

// Stores a type-parameter field. A 64-bit type argument fills both slots; any
// other argument is a 32-bit value in the low slot, which takes the ordinary
// reference write barrier, and the high slot is cleared.
class StFieldWideHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;

  Step execute(const DecodedInst& inst, uint32_t instPc) override {
    if (inst.a >= frame.regs.size() || inst.c >= frame.regs.size())
      trap(instPc, TrapCode::InvalidReg, "invalid field reg");
    HandleError err{};
    IMemoryManager::ObjectViewMut obj;
    std::size_t slot = 0;
    if (!resolveObjectFieldSlotMut(ctx.program, &ctx.memory, cellI32(frame.regs[inst.a]),
                                   inst.b, obj, slot, err)) {
      trap(instPc, err.code, err.reason);
    }
    const VmModule::VmClassLayout* layout = nullptr;
    if (slot + 1 >= obj.fields->size() ||
        !detail::wideGenericFieldSlots(ctx.program, obj.typeId, inst.b, layout)) {
      trap(instPc, TrapCode::TypeMismatch, "field is not a type-parameter field");
    }
    const auto exactTypeId = objectFieldExactType(ctx.program, obj.typeId, inst.b);
    if (obj.taskResultWritten && (*obj.taskResultWritten || !exactTypeId ||
        exactTypeId != operandType(inst.c)))
      trap(instPc, TrapCode::TypeMismatch, "invalid task result write");
    const VmCell value = frame.regs[inst.c];
    if (exactTypeId != 0 &&
        (exactTypeId == ctx.program.i64TypeId || exactTypeId == ctx.program.f64TypeId)) {
      std::memcpy(obj.fields->data() + slot, &value, sizeof(value));
      if (obj.taskResultWritten) *obj.taskResultWritten = true;
      return Step::Continue;
    }
    const bool fieldIsRef = inst.b < layout->fieldIsRef.size() && layout->fieldIsRef[inst.b] != 0;
    if (!checkReferenceWrite(&ctx.memory,
                           cellI32(value), fieldIsRef, err, &ctx.program, exactTypeId)) {
      trap(instPc, err.code, err.reason);
    }
    (*obj.fields)[slot] = cellI32(value);
    (*obj.fields)[slot + 1] = 0;
    if (obj.taskResultWritten) *obj.taskResultWritten = true;
    return Step::Continue;
  }
};

class LdField64Handler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;

  Step execute(const DecodedInst& inst, uint32_t instPc) override {
    if (inst.a >= frame.regs.size() || inst.b >= frame.regs.size())
      trap(instPc, TrapCode::InvalidReg, "invalid field reg");
    HandleError err{};
    IMemoryManager::ObjectView obj;
    std::size_t slot = 0;
    if (!resolveObjectFieldSlot(ctx.program, &ctx.memory, cellI32(frame.regs[inst.b]),
                                inst.c, obj, slot, err)) {
      trap(instPc, err.code, err.reason);
    }
    if (slot + 1 >= obj.fields->size() ||
        !detail::wideFieldSlotsAreScalar(ctx.program, obj.typeId, inst.c)) {
      trap(instPc, TrapCode::TypeMismatch, "field is not a 64-bit value field");
    }
    VmCell value = 0;
    std::memcpy(&value, obj.fields->data() + slot, sizeof(value));
    frame.regs[inst.a] = value;
    return Step::Continue;
  }
};

class StField64Handler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;

  Step execute(const DecodedInst& inst, uint32_t instPc) override {
    if (inst.a >= frame.regs.size() || inst.c >= frame.regs.size())
      trap(instPc, TrapCode::InvalidReg, "invalid field reg");
    HandleError err{};
    IMemoryManager::ObjectViewMut obj;
    std::size_t slot = 0;
    if (!resolveObjectFieldSlotMut(ctx.program, &ctx.memory, cellI32(frame.regs[inst.a]),
                                   inst.b, obj, slot, err)) {
      trap(instPc, err.code, err.reason);
    }
    if (slot + 1 >= obj.fields->size() ||
        !detail::wideFieldSlotsAreScalar(ctx.program, obj.typeId, inst.b)) {
      trap(instPc, TrapCode::TypeMismatch, "field is not a 64-bit value field");
    }
    const VmCell value = frame.regs[inst.c];
    std::memcpy(obj.fields->data() + slot, &value, sizeof(value));
    return Step::Continue;
  }
};

} // namespace caldril::vm::opcodes
