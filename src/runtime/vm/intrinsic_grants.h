#pragma once

#include <cstdint>
#include <vector>

#include "runtime/vm/grants.h"

namespace caldril::vm {

struct ModuleImage;

// One service a module's intrinsic calls need, and the rights they need of it.
struct RequiredGrant {
  ServiceKind service{ServiceKind::None};
  uint32_t rights = 0;
};

// The fixed grants a module's CALL_INTRINSIC instructions require, as the
// intrinsic table declares them (caldril-contracts/intrinsics.json;
// INTRINSIC-004(4)): the union over every call in every function, one entry
// per service, in service order. It is reported at load so that a host can
// refuse a program before it runs; the machine itself does not refuse a
// module for it, and a call without its grant traps GrantMissing
// (INTRINSIC-004(3)). An instruction that does not decode ends its function's
// scan: the verifier refuses such a module.
std::vector<RequiredGrant> requiredIntrinsicGrants(const ModuleImage& module);

} // namespace caldril::vm
