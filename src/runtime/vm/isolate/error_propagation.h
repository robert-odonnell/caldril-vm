// Isolate Error Propagation - Header
//
// Utilities for capturing and propagating errors across isolate boundaries.
// When an isolate traps, the error information is serialized into IsolateExit
// so it can be reported to the joining isolate.
//

#pragma once
#include "isolate_types.h"
#include "runtime/vm/vm_exec.h"
#include <string>

namespace caldril::vm {

// VM-DIAG-008(1): only the trap code, name and message cross the isolate boundary.
IsolateExit captureIsolateTrap(const VmExecResult& result);
IsolateExit captureIsolateSuccess(ByteVec resultBytes);
std::string makeJoinTrapMessage(const IsolateExit& exit, IsolateId isolateId);

}  // namespace caldril::vm
