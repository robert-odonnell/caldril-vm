// Port Operations - Implementation
//
// Fiber-aware port operations for send/receive within an isolate.

#include "runtime/vm/isolate/port_ops.h"
#include "runtime/vm/isolate/registry.h"

namespace caldril::vm {

bool portSend(
    IsolateRegistry& isolates,
    PortId destPort,
    ByteVec payload,
    std::vector<CapabilityEntry> caps,
    std::shared_ptr<MemoryCharge> capsCharge) {
  Message msg = Message::makeBytes(
      destPort, std::move(payload), std::move(caps), std::move(capsCharge));
  return isolates.post(std::move(msg));
}

}  // namespace caldril::vm
