// Isolate Types - Header
//
// Core types for the VM isolate system. Isolates provide true parallelism
// via separate VM instances on OS threads with message-passing communication.
//
// Key Invariants:
// - No shared heap. Object handles are isolate-local.
// - No cross-isolate references. Messages contain only value data (bytes).
// - Each isolate owns its scheduler. Fibers are cooperative within isolate only.
// - Communication is explicit via Ports.

#pragma once
#include "common/base/trap_code.h"
#include "runtime/vm/grants.h"
#include "runtime/vm/memory/allocation_budget.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace caldril::vm {

// ============================================================================
// Identifiers
// ============================================================================

// IsolateId: Identifies a running isolate
// - 0 = invalid/null
// - 1+ = valid isolate IDs
using IsolateId = uint32_t;

constexpr IsolateId kInvalidIsolateId = 0;
// The root is the first isolate in an execution's registry.
constexpr IsolateId kRootIsolateId = 1;

// PortId: Globally unique port identifier
// Encodes (IsolateId, local port index) as a single u64.
// High 32 bits = IsolateId, Low 32 bits = local port index
using PortId = uint64_t;

constexpr PortId kInvalidPortId = 0;

// Create a PortId from isolate ID and local index
inline constexpr PortId makePortId(IsolateId iso, uint32_t local) {
  return (static_cast<uint64_t>(iso) << 32) | static_cast<uint64_t>(local);
}

// Extract isolate ID from a PortId
inline constexpr IsolateId portIsolate(PortId p) {
  return static_cast<IsolateId>(p >> 32);
}

// Extract local port index from a PortId
inline constexpr uint32_t portLocal(PortId p) {
  return static_cast<uint32_t>(p & 0xFFFFFFFFu);
}

// A route identifier names a live endpoint only when both halves are set.
// Route identifiers are VM-internal; Caldril code holds capabilities instead.
inline constexpr bool isValidPortId(PortId port) {
  return portIsolate(port) != kInvalidIsolateId && portLocal(port) != 0;
}

// ============================================================================
// Capability Types
// ============================================================================

// Rights carried by a capability binding. Wider rights are never minted from
// narrower ones; attenuation and delegation only clear bits.
namespace cap_rights {
inline constexpr uint32_t kSend = 1u << 0;
inline constexpr uint32_t kReceive = 1u << 1;
inline constexpr uint32_t kDelegate = 1u << 2;
inline constexpr uint32_t kClose = 1u << 3;
inline constexpr uint32_t kMailboxAll = kSend | kReceive | kDelegate | kClose;
// Supervision rights over one isolate (VM-ISO-010). They share the bit
// space with the mailbox and service rights; delegate means the same thing.
inline constexpr uint32_t kJoin = 1u << 7;
inline constexpr uint32_t kCancel = 1u << 8;
inline constexpr uint32_t kIsolateAll = kJoin | kCancel | kDelegate;
}  // namespace cap_rights

enum class CapabilityKind : uint8_t {
  Mailbox = 1,  // Endpoint route owned by some isolate
  Service = 2,  // Ambient world-service grant (route unused)
  Isolate = 3,  // Supervision of one spawned isolate (route unused)
};

struct CapabilityTarget {
  CapabilityKind kind = CapabilityKind::Mailbox;
  PortId route = kInvalidPortId;
  ServiceKind service = ServiceKind::None;
  // The supervised isolate of an Isolate binding. It is VM-internal: Caldril
  // code holds the binding, never this identifier.
  IsolateId isolate = kInvalidIsolateId;

  bool operator==(const CapabilityTarget&) const = default;

  static CapabilityTarget supervised(IsolateId id) {
    return CapabilityTarget{CapabilityKind::Isolate, kInvalidPortId, ServiceKind::None, id};
  }
};

struct CapabilityEntry {
  CapabilityTarget target;
  uint32_t rights = 0;
};

// ============================================================================
// Message Types
// ============================================================================

// Message kind: what type of payload the message carries
enum class MsgKind : uint8_t {
  Bytes = 1,     // Raw byte payload
  Transfer = 2,  // Move-only buffer (zero-copy transfer, future)
  Control = 3,   // Control message (cancel, shutdown, etc.)
  Bootstrap = 4 // VM-owned isolate closure bootstrap payload
};

// Control message codes
enum class ControlCode : uint32_t {
  None = 0,
  Cancel = 1,      // Request cooperative cancellation
  Shutdown = 2,    // Request graceful shutdown
};

// ByteVec: Owned byte buffer for messages
struct ByteVec {
  // Declared before the vector so copies reserve before allocating their bytes.
  std::shared_ptr<MemoryCharge> charge;
  std::vector<uint8_t> bytes;

  ByteVec(const ByteVec& other)
      : charge(other.charge ? std::make_shared<MemoryCharge>(
            other.charge->budget, other.bytes.size()) : nullptr), bytes(other.bytes) {}
  ByteVec& operator=(const ByteVec& other) {
    if (this != &other) *this = ByteVec(other);
    return *this;
  }
  ByteVec(ByteVec&&) noexcept = default;
  ByteVec& operator=(ByteVec&&) noexcept = default;
  void reserve(std::shared_ptr<AllocationBudget> budget, uint64_t size) {
    if (!charge) {
      charge = std::make_shared<MemoryCharge>(std::move(budget), size);
      return;
    }
    charge->budget->checkSingle(size);
    if (size > charge->bytes) charge->budget->charge(size - charge->bytes);
    else charge->budget->release(charge->bytes - size);
    charge->bytes = size;
  }

  ByteVec() = default;
  explicit ByteVec(std::vector<uint8_t> b) : bytes(std::move(b)) {}
  explicit ByteVec(const uint8_t* data, size_t size)
      : bytes(data, data + size) {}

  bool empty() const { return bytes.empty(); }
  size_t size() const { return bytes.size(); }
  const uint8_t* data() const { return bytes.data(); }
  uint8_t* data() { return bytes.data(); }
};

// TransferBuf: Move-only buffer for zero-copy transfer (future optimization)
// After transfer, sender's handle becomes invalid.
struct TransferBuf {
  std::unique_ptr<uint8_t[]> data;
  uint32_t size = 0;

  TransferBuf() = default;
  TransferBuf(std::unique_ptr<uint8_t[]> d, uint32_t s)
      : data(std::move(d)), size(s) {}

  TransferBuf(TransferBuf&&) = default;
  TransferBuf& operator=(TransferBuf&&) = default;
  TransferBuf(const TransferBuf&) = delete;
  TransferBuf& operator=(const TransferBuf&) = delete;

  bool empty() const { return size == 0; }
};

// Logical bytes one delegated capability charges while it travels with a
// message (its target, route and rights), independent of host layout.
inline constexpr uint64_t kCapabilityAttachmentChargeBytes = 16;

// Message: Envelope for cross-isolate communication
//
// Messages are self-contained with no heap pointers. They flow from
// sender isolate to destination isolate's inbound queue.
struct Message {
  PortId dest = kInvalidPortId;  // Destination port
  MsgKind kind = MsgKind::Bytes;

  // Payload (only one is active based on kind)
  ByteVec bytes;          // For MsgKind::Bytes
  TransferBuf transfer;   // For MsgKind::Transfer

  // Capabilities delegated with a Bytes message. They travel as trusted VM
  // metadata beside the payload and are minted into the receiver's authority
  // table on receipt; payload bytes never carry authority.
  std::vector<CapabilityEntry> caps;
  // The reservation for caps (kCapabilityAttachmentChargeBytes each). It is
  // taken before the attachment storage is built and is released with the
  // message: on rejection, after receipt, or when a closed port drops it.
  std::shared_ptr<MemoryCharge> capsCharge;

  // Control message fields (for MsgKind::Control)
  ControlCode controlCode = ControlCode::None;
  int32_t controlArg0 = 0;
  int32_t controlArg1 = 0;

  Message() = default;

  // Construct a bytes message
  static Message makeBytes(
      PortId dest, ByteVec payload, std::vector<CapabilityEntry> caps = {},
      std::shared_ptr<MemoryCharge> capsCharge = nullptr) {
    Message m;
    m.dest = dest;
    m.kind = MsgKind::Bytes;
    m.bytes = std::move(payload);
    m.caps = std::move(caps);
    m.capsCharge = std::move(capsCharge);
    return m;
  }

  static Message makeBootstrap(PortId dest, ByteVec payload) {
    Message m;
    m.dest = dest;
    m.kind = MsgKind::Bootstrap;
    m.bytes = std::move(payload);
    return m;
  }

  // Construct a control message
  static Message makeControl(PortId dest, ControlCode code,
                             int32_t arg0 = 0, int32_t arg1 = 0) {
    Message m;
    m.dest = dest;
    m.kind = MsgKind::Control;
    m.controlCode = code;
    m.controlArg0 = arg0;
    m.controlArg1 = arg1;
    return m;
  }

  // Move-only
  Message(Message&&) = default;
  Message& operator=(Message&&) = default;
  Message(const Message&) = delete;
  Message& operator=(const Message&) = delete;
};

// ============================================================================
// Isolate Exit Status
// ============================================================================

// IsolateExit: Result of an isolate's execution
struct IsolateExit {
  bool ok = true;              // True if completed normally
  TrapCode code = TrapCode::None; // Structured remote termination reason
  // A program code's display name when code is ProgramCode (// VM-ISO-006(3)). No payload crosses an isolate (VM-ISO-001).
  std::string codeName;
  ByteVec result;              // Return value bytes (if ok)
  std::string trapMessage;     // Trap message (if !ok)
  int64_t unitsUsed = -1;      // Snapshot of this isolate's own allowance, if any
};

}  // namespace caldril::vm
