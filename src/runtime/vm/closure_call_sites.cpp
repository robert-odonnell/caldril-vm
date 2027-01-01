// Closure calls with a site signature.
// See the header.

#include "runtime/vm/closure_call_sites.h"

#include <algorithm>
#include <optional>

namespace caldril::vm {

namespace {

void sortByPc(std::vector<VmFunction::ClosureSite>& sites) {
  std::sort(sites.begin(), sites.end(),
            [](const VmFunction::ClosureSite& left, const VmFunction::ClosureSite& right) {
              return left.pc < right.pc;
            });
}

}  // namespace

// spec: VM-VER-019
void recordClosureSitePcs(const std::vector<RmodIndirectCallEvidence>& evidence,
                          std::vector<VmFunction::ClosureSite>& sites) {
  sites.clear();
  for (const auto& record : evidence) {
    if (record.kind != RmodIndirectCallDispatchKind::Closure)
      continue;
    VmFunction::ClosureSite site;
    site.pc = record.instructionOffset;
    sites.push_back(std::move(site));
  }
  sortByPc(sites);
}

// spec: VM-VER-019
bool resolveClosureCallSites(const std::vector<RmodIndirectCallEvidence>& evidence,
                             const InterfaceSiteTypeResolver& resolveType,
                             const InterfaceSiteNullabilityResolver& resolveNullability,
                             std::vector<VmFunction::ClosureSite>& sites) {
  sites.clear();
  auto slot = [&](const RmodTypeReference& reference) -> std::optional<VmFunction::SlotType> {
    const auto type = resolveType(reference);
    if (!type)
      return std::nullopt;
    return VmFunction::SlotType{*type,
                                resolveNullability(reference) == RmodNullability::Nullable};
  };
  for (const auto& record : evidence) {
    if (record.kind != RmodIndirectCallDispatchKind::Closure)
      continue;
    VmFunction::ClosureSite site;
    site.pc = record.instructionOffset;
    if (record.signature.parameters.size() >= UINT16_MAX)
      return false;
    site.argumentCount = static_cast<uint16_t>(record.signature.parameters.size() + 1);
    const auto function = resolveType(record.dispatchType);
    if (!function)
      return false;
    site.functionTypeId = *function;
    for (const auto& parameter : record.signature.parameters) {
      const auto resolved = slot(parameter.type);
      if (!resolved)
        return false;
      site.parameters.push_back(*resolved);
      site.parameterPassings.push_back(static_cast<uint8_t>(parameter.passing));
    }
    const auto result = slot(record.signature.returnType);
    if (!result)
      return false;
    site.result = *result;
    sites.push_back(std::move(site));
  }
  sortByPc(sites);
  return true;
}

}  // namespace caldril::vm
