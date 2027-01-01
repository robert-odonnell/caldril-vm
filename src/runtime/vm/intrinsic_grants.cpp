#include "runtime/vm/intrinsic_grants.h"

#include <map>

#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_decode.h"

namespace caldril::vm {

std::vector<RequiredGrant> requiredIntrinsicGrants(const ModuleImage& module) {
  std::map<uint8_t, uint32_t> rights;
  for (const auto& function : module.functions) {
    uint32_t pc = 0;
    while (pc < function.code.size()) {
      DecodedInst inst{};
      DecodeError error = DecodeError::None;
      if (!decodeInst(function.code, pc, inst, error))
        break;
      if (inst.op != Op::CALL_INTRINSIC)
        continue;
      if (const auto grant = intrinsicFixedGrant(inst.a))
        rights[static_cast<uint8_t>(grant->service)] |= grant->rights;
    }
  }
  std::vector<RequiredGrant> grants;
  grants.reserve(rights.size());
  for (const auto& [service, mask] : rights)
    grants.push_back({static_cast<ServiceKind>(service), mask});
  return grants;
}

} // namespace caldril::vm
