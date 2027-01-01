#pragma once

#include "runtime/vm/miss_edges.h"

namespace caldril::vm {

// spec: VM-VER-014(9), VM-VER-010(5). Even a template that is never
// requested must prove all its checked operands before specialization.
inline bool validTemplateChecks(const ModuleImage& module, const RmodTemplateFunctionBody& body,
                                const std::vector<DecodedInst>& instructions) {
  using Type = RmodBuiltInType;
  const auto& regs = body.frame.registers;
  auto closed = [&](uint16_t index) -> const RmodTypeRecord* {
    if (index >= regs.size() || regs[index].role != RmodValueSlotRole::Ordinary)
      return nullptr;
    const auto& ref = regs[index].semanticType;
    if (ref.kind != RmodTypeReferenceKind::Closed || ref.closedType.typeIndex >= module.rmodTypes.size())
      return nullptr;
    return &module.rmodTypes[ref.closedType.typeIndex];
  };
  auto exact = [&](uint16_t reg, Type type) {
    const auto* entry = closed(reg);
    return entry && entry->kind == RmodTypeKind::BuiltIn && entry->builtInKind == type &&
           regs[reg].semanticType.closedType.nullability != RmodNullability::Nullable;
  };

  MissEdges misses;
  for (const auto& inst : instructions) {
    const auto op = inst.op;
    // spec: OPCODE-010(8). Check storage too, even before projection.
    if (op == Op::I32_TEST &&
        (!exact(inst.a, Type::Boolean) || regs[inst.a].kind != RmodCompilerValueKind::Bool ||
         !exact(inst.b, Type::Int32) || regs[inst.b].kind != RmodCompilerValueKind::I32))
      return false;
    if (op == Op::BR_TABLE) {
      if (!exact(inst.a, Type::Int32) || !inst.uimm || inst.uimm > 65535 ||
          (body.code.size() - inst.nextPc) / 5 <= inst.uimm)
        return false;
      for (uint32_t i = 0; i <= inst.uimm; ++i)
        if (body.code[inst.nextPc + 5 * i] != static_cast<uint8_t>(Op::BR))
          return false;
      continue;
    }
    if (op == Op::GUARD || op == Op::ELEM_AT || op == Op::SET_OR_APPEND) {
      if (inst.uimm >= module.sites.size() ||
          (op == Op::GUARD ? !exact(inst.a, Type::Boolean) : (module.sites[inst.uimm].unpositioned || module.sites[inst.uimm].code != TrapCode::InvalidArray)))
        return false;
    }
    if (op == Op::TRY_UNIT || op == Op::TRY_ELEM) {
      if (inst.a == inst.b || inst.a == inst.c || inst.nextPc >= body.code.size())
        return false;
      misses.add(inst);
    }
    if (op != Op::TRY_ELEM && op != Op::ELEM_AT && op != Op::SET_OR_APPEND &&
        op != Op::TRY_UNIT && op != Op::UNIT_CODE)
      continue;
    const auto set = op == Op::SET_OR_APPEND;
    const auto key = set ? inst.b : inst.c;
    if (!exact(key, Type::Float64) && (op == Op::UNIT_CODE || !exact(key, Type::Int32)))
      return false;
    if (op == Op::TRY_UNIT || op == Op::UNIT_CODE) {
      if (!exact(inst.b, Type::String) || !exact(inst.a, op == Op::TRY_UNIT ? Type::String : Type::Float64))
        return false;
      continue;
    }
    const auto array = set ? inst.a : inst.b;
    const auto value = set ? inst.c : inst.a;
    const auto* type = closed(array);
    if (!type || type->kind != RmodTypeKind::Array || !closed(value) ||
        regs[array].semanticType.closedType.nullability == RmodNullability::Nullable ||
        regs[value].semanticType.closedType.typeIndex != type->element.typeIndex ||
        regs[value].semanticType.closedType.nullability != type->element.nullability ||
        regs[value].kind == RmodCompilerValueKind::Capability || regs[value].kind == RmodCompilerValueKind::TypeWitness)
      return false;
  }
  return misses.valid(body);
}

} // namespace caldril::vm
