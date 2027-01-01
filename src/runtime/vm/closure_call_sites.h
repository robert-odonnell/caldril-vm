// Closure calls and their site signatures.
//
// A CALL_CLOSURE encodes an argument count only, and stages its closure and
// its result in Transport registers. Its body's indirect-call evidence names,
// for every site, the function type it calls through (kind Closure, slot
// 0, that function type's signature); a site without it is refused at load
// (VM-LOAD-015(1), mandatory since the owner's item 64 of note 14):
// - the reader records each such site, so the verifier lets its result
//   register be typed (VM-VER-015(7)) and refuses a CALL_CLOSURE it has no
//   site for (VM-VER-008(2));
// - the loader resolves each site per body, closed bodies through the
//   module's type mapping and template bodies per instantiation, and holds
//   the site's signature and typed registers to that function type
//   (VM-VER-019, in register_moves.cpp);
// - execution holds the closure the call receives to it: its exposed function
//   type must be callable through the site's (VM-EXEC-017);
//   a closure that takes fewer parameters is passed the first ones, and a
//   site whose result is void or never discards the closure's.
// One C++ implementation serves native and WASM.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "runtime/vm/interface_call_sites.h"
#include "runtime/vm/module_image.h"

namespace caldril::vm {

// The pc of every Closure record, sorted, with nothing resolved yet.
void recordClosureSitePcs(const std::vector<RmodIndirectCallEvidence>& evidence,
                          std::vector<VmFunction::ClosureSite>& sites);

// Resolves every Closure record of one body: its function type and its
// signature's types. False when a type does not resolve (the resolver has
// set the error).
bool resolveClosureCallSites(const std::vector<RmodIndirectCallEvidence>& evidence,
                             const InterfaceSiteTypeResolver& resolveType,
                             const InterfaceSiteNullabilityResolver& resolveNullability,
                             std::vector<VmFunction::ClosureSite>& sites);

// Whether a closure whose exposed function type is `exposed` is callable
// through function type `site` (VM-EXEC-017), and so a value
// of it for a type test, a cast (VM-LAYOUT-010(5)) and a
// promotion witness: the same type, or a pair the loader found callable
// (VM-VER-017(3)).
inline bool closureCallAgrees(const LoadedProgram& program, uint32_t site, uint32_t exposed) {
  if (exposed == 0)
    return false;
  if (exposed == site)
    return true;
  const auto key = (static_cast<uint64_t>(site) << 32) | exposed;
  const auto& pairs = program.closureCallAgreements;
  std::size_t low = 0;
  std::size_t high = pairs.size();
  while (low < high) {
    const auto middle = low + (high - low) / 2;
    if (pairs[middle] < key)
      low = middle + 1;
    else
      high = middle;
  }
  return low < pairs.size() && pairs[low] == key;
}

// The trap message for a closure the site's function type could not be.
inline std::string closureCallMismatch(const LoadedProgram& program, uint32_t site,
                                       uint32_t exposed) {
  auto name = [&](uint32_t type) {
    const auto* descriptor = runtimeTypeDescriptor(program, type);
    return descriptor != nullptr && !descriptor->displayName.empty()
        ? descriptor->displayName
        : "t#" + std::to_string(type);
  };
  return exposed == 0
      ? "call_closure's site signature " + name(site) + " calls an object that is no closure"
      : "call_closure's site signature " + name(site) + " cannot call a closure of " +
            name(exposed);
}

}  // namespace caldril::vm
