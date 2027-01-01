// Port Operations - Header
//
// Port payload operations shared by the isolate intrinsic handlers.
//
// Key Design:
// - Receiving never blocks the isolate OS thread
// - Only the owner scheduler reads a PortTable inbox
// - Cross-isolate sends route through the execution-scoped registry

#pragma once
#include "isolate_types.h"
#include "port.h"
#include <optional>

namespace caldril::vm {

class IsolateRegistry;

// Send a message to a port
// The message is routed through the isolate registry to the destination
//
// Parameters:
//   destPort: Destination port ID
//   payload: The bytes to send
//
// Returns:
//   true if message was queued, false if destination not found
bool portSend(
    IsolateRegistry& isolates,
    PortId destPort,
    ByteVec payload,
    std::vector<CapabilityEntry> caps = {},
    std::shared_ptr<MemoryCharge> capsCharge = nullptr);

}  // namespace caldril::vm
