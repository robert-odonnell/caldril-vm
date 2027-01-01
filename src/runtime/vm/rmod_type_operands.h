#pragma once

#include <span>
#include <unordered_map>
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_decode.h"

namespace caldril::vm {

// The type is operand 1 of CONST_TID and NEW_OBJ, and operand 2 of each typed
// operation.
inline uint8_t typeOperandOrdinal(Op op) { return isTypedCast(op) ? 2 : 1; }
inline uint32_t typeOperandOffset(Op op) { return isTypedCast(op) ? 5u : 3u; }
constexpr bool hasTypeOperand(Op op) {
  return op == Op::CONST_TID || op == Op::NEW_OBJ || isTypedCast(op);
}

// spec: VM-VER-007(3) — a type number in a module means nothing to the program
// that links it, so an allocation and a typed operation need a patch to the
// exact type. `linkedNumbers`: an image built in process, whose NEW_OBJ may hold
// the program's own number.
inline bool validateRmodTypeOperands(std::span<const DecodedInst> instructions,
                                     std::span<const RmodBodyPatchSite> patches,
                                     std::size_t stringCount, std::string* error,
                                     bool linkedNumbers = false) {
  auto reject = [&](const char* reason) {
    if (error) *error = reason;
    return false;
  };
  std::unordered_map<uint32_t, const RmodBodyPatchSite*> sites;
  for (const auto& patch : patches) {
    if (patch.kind == RmodBodyPatchKind::ConstTid &&
        !sites.emplace(patch.destination.instructionOffset, &patch).second)
      return reject("vm.load: duplicate rmod ConstTid patch site");
  }
  for (const auto& inst : instructions) {
    if (!hasTypeOperand(inst.op))
      continue;
    const bool exact = inst.op != Op::CONST_TID;
    const auto site = sites.find(inst.startPc);
    if (site == sites.end()) {
      if (exact && !(linkedNumbers && inst.op == Op::NEW_OBJ))
        return reject("vm.load: typed operation requires an exact type patch");
      continue;
    }
    const auto& patch = *site->second;
    if (patch.destination.operandOrdinal != typeOperandOrdinal(inst.op))
      return reject("vm.load: ConstTid patch does not target a type operand");
    if (exact && (inst.uimm != UINT32_MAX || patch.typeIdPurpose != RmodRuntimeTypeIdPurpose::ExactType))
      return reject("vm.load: typed operation requires an exact type placeholder");
    if (inst.op == Op::CAST_NONNULL && inst.messageIndex >= stringCount)
      return reject("vm.load: CAST_NONNULL message index out of range");
    sites.erase(site);
  }
  return sites.empty() || reject("vm.load: ConstTid patch does not target a type instruction");
}

} // namespace caldril::vm
