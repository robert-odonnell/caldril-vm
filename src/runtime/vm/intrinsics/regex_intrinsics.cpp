#include "regex_intrinsics.h"

#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/regex.h"

namespace caldril::vm::intrinsics {

utf16::Text RegexHandler::units(int32_t handle) {
  HandleError error{};
  utf16::Text text;
  if (!getStringUnits(&v.memory, handle, text, error)) trap(error.code, error.reason);
  if (text.facts.shape == utf8::TextShape::IllFormed) trap(TrapCode::InvalidString, utf16::kNotText);
  return text;
}

// INTRINSIC-012(1): only patterns are accepted here. Compiled programs never
// cross the intrinsic boundary, and an invalid program cannot reach a matcher.
Step RegexHandler::execute() {
  HandleError error{};
  std::string_view pattern, flags;
  if (!getStringView(&v.memory, v.arg(0), pattern, error) ||
      !getStringView(&v.memory, v.arg(1), flags, error))
    trap(error.code, error.reason);
  const auto budget = v.memory.allocationBudget();
  const auto id = static_cast<IntrinsicId>(v.args.id);
  // INTRINSIC-014: the pattern can hold halves of pairs, so its shape is looked at first.
  const bool byUnits = id == IntrinsicId::RegexUnitCheck || id == IntrinsicId::RegexUnitMatch;
  if (byUnits) pattern = units(v.arg(0)).bytes;
  const auto compiled = v.memory.regexCache().get(pattern, flags, budget, byUnits ? regex::Reading::Units : regex::Reading::CodePoints);
  if (id == IntrinsicId::RegexCheck || id == IntrinsicId::RegexUnitCheck) {
    const auto word = (static_cast<uint64_t>(compiled.error.position) << 32) |
                      static_cast<uint32_t>(compiled.error.code);
    if (!v.setResult64(word)) trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
  if (!compiled.program) trap(TrapCode::TypeMismatch, "invalid regular expression");
  std::string_view text;
  if (!byUnits && !getStringView(&v.memory, v.arg(2), text, error)) trap(error.code, error.reason);
  const auto mode = v.arg(4);
  if (mode < 0 || mode > static_cast<int32_t>(regex::Mode::AllWhole))
    trap(TrapCode::TypeMismatch, "invalid regex match mode");
  auto matches = byUnits ? regex::matchUnits(*compiled.program, units(v.arg(2)), v.arg(3), static_cast<regex::Mode>(mode), budget)
                         : regex::match(*compiled.program, text, v.arg(3), static_cast<regex::Mode>(mode), budget);
  int32_t result = 0;
  if (!matches.cells.empty()) {
    AllocationScope scope(budget.get());
    ArrayStorage storage(8, matches.cells.size());
    metering::copyBytes(matches.cells.size() * 8);
    for (std::size_t i = 0; i < matches.cells.size(); ++i) storage.set64(i, std::bit_cast<int64_t>(static_cast<double>(matches.cells[i])));
    result = v.memory.allocArray(v.program.f64TypeId, false, std::move(storage));
  }
  if (!v.setResult(result)) trap(TrapCode::InvalidReg, "invalid reg r0");
  if (result != 0) v.memory.maybeCollect(v.buildRoots);
  return Step::Continue;
}
} // namespace caldril::vm::intrinsics
