#pragma once

#include <bit>
#include <limits>

#include "runtime/vm/opcodes/array_read.h"
#include "runtime/vm/slot_storage.h"
#include "runtime/vm/utf16_text.h"

namespace caldril::vm::opcodes {

// spec: OPCODE-010(1), RMOD-SECTIONS-012(2)
class CheckHandler : public ArrayReader {
public:
  using ArrayReader::ArrayReader;

  Step execute(const DecodedInst& inst, uint32_t pc) override {
    validateReg(inst.a, pc);
    if (fn.regTypes.size() != fn.regCount)
      trap(pc, TrapCode::TypeMismatch, "checked operation needs a typed frame");
    if ((inst.op == Op::GUARD || inst.op == Op::ELEM_AT || inst.op == Op::SET_OR_APPEND) &&
        (inst.uimm >= currentModule.sites.size() || !currentModule.sites[inst.uimm].valid(currentModule.stringPool) ||
         (inst.op != Op::GUARD && currentModule.sites[inst.uimm].unpositioned)))
      trap(pc, TrapCode::TypeMismatch, "invalid check site");
    if (inst.op == Op::GUARD) {
      if (!cellI32(frame.regs[inst.a]))
        failSite(inst, pc);
    } else if (inst.op == Op::I32_TEST) {
      // spec: OPCODE-010(8). Test the complete word, including its sign bit.
      validateReg(inst.b, pc);
      frame.regs[inst.a] = (static_cast<uint32_t>(cellI32(frame.regs[inst.b])) & inst.uimm) != 0;
    } else if (inst.op == Op::BR_TABLE) {
      const auto key = static_cast<uint32_t>(cellI32(frame.regs[inst.a]));
      // The last BR is the default. The verifier checked the whole run.
      frame.pc = inst.nextPc + 5 * std::min(key, inst.uimm);
    } else {
      validateReg(inst.b, pc);
      validateReg(inst.c, pc);
      if (inst.op == Op::TRY_UNIT || inst.op == Op::UNIT_CODE)
        unit(inst, pc);
      else
        element(inst, pc);
    }
    return Step::Continue;
  }

private:
  [[noreturn]] void failSite(const DecodedInst& inst, uint32_t pc) {
    const auto& site = currentModule.sites.at(inst.uimm);
    const auto& strings = currentModule.stringPool;
    if (site.unpositioned) trap(pc, site.code, strings.at(site.reason));
    trap(pc, site.code, strings.at(site.file) + ":" + std::to_string(site.line) + ":" +
         std::to_string(site.column) + ": " + strings.at(site.reason));
  }

  int32_t key(uint16_t reg, bool truncate = false) const {
    if (fn.regTypes[reg] == VmValueType::I32)
      return cellI32(frame.regs[reg]);
    const auto number = std::bit_cast<double>(frame.regs[reg]);
    if (truncate && (number != number || (number > -1 && number < 1)))
      return 0;
    if (!(number >= 0 && number < 2147483648.0))
      return -1;
    const auto whole = static_cast<int32_t>(number);
    return truncate || number == whole ? whole : -1;
  }

  void miss(const DecodedInst& inst) {
    frame.regs[inst.a] = 0;
    frame.pc = static_cast<uint32_t>(static_cast<int64_t>(inst.nextPc) + inst.imm);
  }

  // spec: INTRINSIC-STRING-021(1)
  void unit(const DecodedInst& inst, uint32_t pc) {
    HandleError error{};
    utf16::Text text;
    if (!getStringUnits(&ctx.memory, cellI32(frame.regs[inst.b]), text, error))
      trap(pc, error.code, error.reason);
    if (text.facts.shape == utf8::TextShape::IllFormed ||
        text.bytes.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max()))
      trap(pc, TrapCode::InvalidString, utf16::kNotText);
    const auto result = utf16::unitAt(text, key(inst.c, inst.op == Op::UNIT_CODE));
    if (inst.op == Op::UNIT_CODE) {
      const double number = result.ok ? result.value : std::numeric_limits<double>::quiet_NaN();
      frame.regs[inst.a] = std::bit_cast<VmCell>(number);
    } else if (!result.ok) {
      miss(inst);
    } else {
      std::string bytes;
      utf16::append(bytes, result.value);
      frame.regs[inst.a] = ctx.memory.allocString(bytes);
      ctx.memory.maybeCollect(ctx.buildRoots);
    }
  }

  // spec: VM-LAYOUT-009(5), VM-VER-014(9)
  void element(const DecodedInst& inst, uint32_t pc) {
    const bool set = inst.op == Op::SET_OR_APPEND;
    const auto reg = set ? inst.a : inst.b;
    const auto handle = cellI32(frame.regs[reg]);
    HandleError error{};
    IMemoryManager::ArrayView array{};
    if (!getArrayView(&ctx.memory, handle, array, error))
      trap(pc, error.code, error.reason);
    const RuntimeTypeDescriptor* widened = nullptr;
    if (!exact(reg, array.elemTypeId)) {
      const auto* type = runtimeTypeDescriptor(ctx.program, operandType(reg));
      if (!type || !type->elementTypeId || (set && type->elementTypeId != array.elemTypeId))
        trap(pc, TrapCode::TypeMismatch, "array has the wrong element type");
      if (type->elementTypeId != array.elemTypeId) {
        checkRead(*type, array.elemTypeId, pc);
        widened = type;
      }
    }
    const bool scalar = elementKind(ctx.program, array) == IMemoryManager::ElementKind::Scalar;
    if (!widened && registerStorage(fn, set ? inst.c : inst.a) != (scalar ? SlotStorage::Scalar : SlotStorage::Reference))
      trap(pc, TrapCode::TypeMismatch, "array element and register storage disagree");
    const auto index = static_cast<size_t>(key(set ? inst.b : inst.c));
    const auto size = array.items->size();
    if (index >= size && !(set && index == size)) {
      if (inst.op != Op::TRY_ELEM)
        failSite(inst, pc);
      return miss(inst);
    }
    if (!set) {
      readElement(array, index, inst.a, widened, pc);
      return;
    }

    IMemoryManager::ArrayViewMut target{};
    if (!getArrayViewMut(&ctx.memory, handle, target, error))
      trap(pc, error.code, error.reason);
    const auto value = frame.regs[inst.c];
    if (elementKind(ctx.program, target) != IMemoryManager::ElementKind::Scalar &&
        (!checkArrayElementClass(ctx.program, ctx.memory, target.elemTypeId, cellI32(value), error) ||
         !checkReferenceWrite(&ctx.memory, cellI32(value), target.elemIsRef, error, &ctx.program, target.elemTypeId)))
      trap(pc, error.code, error.reason);
    if (index == size) {
      uint32_t slot = 0;
      if (!parseArrayHandle(handle, slot, error) || !ctx.memory.appendElement(slot, value))
        failSite(inst, pc);
      ctx.memory.maybeCollect(ctx.buildRoots);
    } else {
      target.items->set64(index, value);
    }
  }
};

} // namespace caldril::vm::opcodes
