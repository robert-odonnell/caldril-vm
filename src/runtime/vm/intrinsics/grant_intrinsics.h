#pragma once

#include "intrinsic_handler.h"
#include "runtime/vm/grants.h"
#include "runtime/vm/isolate/isolate.h"

namespace caldril::vm::intrinsics {

// Reports the rights of the executing isolate's ambient grant for a service,
// or zero. It names no authority itself, so it never traps.
class GrantRightsHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    const auto service = serviceKindFromInt(v.arg(0));
    const auto rights = service ? v.isolate.ambientRights(*service) : 0u;
    if (!v.setResult(static_cast<int32_t>(rights)))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

} // namespace caldril::vm::intrinsics
