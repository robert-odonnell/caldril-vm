// Isolate Error Propagation - Implementation
//
// Utilities for capturing and propagating errors across isolate boundaries.

#include "runtime/vm/isolate/error_propagation.h"
#include "runtime/vm/vm_traps.h"

namespace caldril::vm {

IsolateExit captureIsolateTrap(const VmExecResult& result) {
  IsolateExit exit;
  exit.ok = false;
  exit.code = result.code;
  exit.codeName = result.codeName;
  exit.trapMessage = result.codeName.empty() ? std::string(trapCodeName(result.code)) : result.codeName;
  if (!result.trapMsg.empty())
    exit.trapMessage += ": " + result.trapMsg;
  return exit;
}

IsolateExit captureIsolateSuccess(ByteVec resultBytes) {
  IsolateExit exit;
  exit.ok = true;
  exit.result = std::move(resultBytes);
  return exit;
}

// VM-DIAG-008(1), VM-ISO-006(3)
std::string makeJoinTrapMessage(const IsolateExit& exit, IsolateId isolateId) {
  return "Joined isolate " + std::to_string(isolateId) + " trapped: " + exit.trapMessage;
}

}  // namespace caldril::vm
