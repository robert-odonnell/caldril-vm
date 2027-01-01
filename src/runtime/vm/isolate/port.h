// Port System - Header
//
// Ports are the communication endpoints for cross-isolate messaging.
// Each isolate owns a set of ports; messages are delivered to port inboxes.
//
// Design:
// - PortState: Single port with an owner-thread inbox queue
// - PortTable: Per-isolate registry of ports
// - Fiber parking/reservations are scheduler state, not duplicated here

#pragma once
#include "isolate_types.h"
#include <cstdint>
#include <deque>
#include <unordered_map>

namespace caldril::vm {

// PortState: A single port's state within an isolate
//
// Contains the inbox queue after messages have reached the owner thread.
struct PortState {
  PortId id = kInvalidPortId;      // Full port ID (includes isolate ID)
  
  std::deque<Message> inbox;       // Messages waiting to be received
  
  // Check if there are messages available
  bool hasMessages() const { return !inbox.empty(); }
  
  // Pop a message from the inbox (caller must check hasMessages first)
  Message popMessage() {
    Message msg = std::move(inbox.front());
    inbox.pop_front();
    return msg;
  }
};

// PortTable: Per-isolate registry of ports
//
// Manages creation, lookup, and lifecycle of ports owned by one isolate.
// Not thread-safe - only accessed from the owning isolate's thread.
class PortTable {
public:
  PortTable() = default;
  
  // Set the isolate ID (must be called before creating ports)
  void setIsolate(IsolateId iso) { isolateId_ = iso; }
  
  // Get the isolate ID
  IsolateId isolateId() const { return isolateId_; }
  
  // Create a new port, returns its globally unique PortId
  PortId create() {
    uint32_t local = ++nextLocal_;
    PortId id = makePortId(isolateId_, local);
    ports_[local].id = id;
    return id;
  }
  
  // Get port state by PortId (returns nullptr if not found or wrong isolate)
  PortState* get(PortId id) {
    if (portIsolate(id) != isolateId_) {
      return nullptr;  // Port belongs to different isolate
    }
    auto it = ports_.find(portLocal(id));
    if (it == ports_.end()) {
      return nullptr;
    }
    return &it->second;
  }
  
  // Get port state by PortId (const version)
  const PortState* get(PortId id) const {
    if (portIsolate(id) != isolateId_) {
      return nullptr;
    }
    auto it = ports_.find(portLocal(id));
    if (it == ports_.end()) {
      return nullptr;
    }
    return &it->second;
  }
  
  // Remove a port entirely
  void remove(PortId id) {
    if (portIsolate(id) == isolateId_) {
      ports_.erase(portLocal(id));
    }
  }
  
  void clear() { ports_.clear(); }

  // Get number of ports
  size_t size() const { return ports_.size(); }
  
  // Check if port exists and is open
  bool isOpen(PortId id) const {
    return get(id) != nullptr;
  }

private:
  IsolateId isolateId_ = kInvalidIsolateId;
  uint32_t nextLocal_ = 0;
  std::unordered_map<uint32_t, PortState> ports_;
};

}  // namespace caldril::vm
