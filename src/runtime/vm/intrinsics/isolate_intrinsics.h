#pragma once

#include "intrinsic_handler.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/isolate/authority_table.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/isolate_types.h"
#include "runtime/vm/isolate/port_ops.h"
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/isolate/entry_validation.h"
#include "runtime/vm/isolate/error_propagation.h"
#include "runtime/vm/byte_arrays.h"
#include "runtime/vm/vm_traps.h"

namespace caldril::vm::intrinsics {

// Helper: Convert an array<u8> handle to ByteVec
static bool arrayToByteVec(IMemoryManager& memory, const LoadedProgram& program,
                           int32_t handle, ByteVec& out, HandleError& err) {
  IMemoryManager::ArrayView arr{};
  if (!getArrayView(&memory, handle, arr, err)) {
    return false;
  }
  if (arr.items) out.reserve(memory.allocationBudget(), arr.items->size());
  if (!readByteArray(arr, program, out.bytes)) {
    err.code = TrapCode::InvalidArray;
    err.reason = "payload is not a byte array";
    return false;
  }
  return true;
}

// Helper: Convert ByteVec to an array<u8> handle
static int32_t byteVecToArray(IMemoryManager& memory, const LoadedProgram& program,
                               const ByteVec& bytes) {
  return allocByteArray(memory, program, bytes.bytes);
}

// Upper bound on one mailbox's queue; grants and budgets narrow it further.
inline constexpr int32_t kMaxMailboxCapacity = 1 << 16;

// Base for Cap<Mailbox> operations: every value is resolved against the
// executing isolate's authority table, so bits that name no binding here
// (stale, foreign, or forged) trap instead of reaching a route.
class MailboxHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

protected:
  // spec: VM-VAL-006(1)
  CapabilityEntry resolveMailbox(
      int32_t value, uint32_t requiredRights, const char* operation) {
    const CapabilityEntry* entry = v.isolate.authority().resolve(value);
    if (!entry || entry->target.kind != CapabilityKind::Mailbox)
      trap(TrapCode::InvalidCapability,
           std::string(operation) +
               ": value is not a mailbox capability of this isolate");
    if ((entry->rights & requiredRights) != requiredRights)
      trap(TrapCode::InvalidCapability,
           std::string(operation) + ": mailbox capability lacks the required right");
    return *entry;
  }

  // Attenuation and message attachments act on a mailbox binding or an
  // isolate handle (VM-PORT-008, CONTRACT-DELEGATE-002). A world-service
  // binding is narrowed by a spawn manifest and delegated at spawn only.
  CapabilityEntry resolveMailboxOrIsolate(int32_t value, const char* operation) {
    const CapabilityEntry* entry = v.isolate.authority().resolve(value);
    if (!entry || (entry->target.kind != CapabilityKind::Mailbox &&
                   entry->target.kind != CapabilityKind::Isolate))
      trap(TrapCode::InvalidCapability,
           std::string(operation) +
               ": value is not a mailbox capability or an isolate handle of this isolate");
    return *entry;
  }

  // Receive acts on the owner's PortTable; delegation never carries that
  // right, so an owned route is the only one that can reach here.
  PortId requireOwnedOpenRoute(const CapabilityEntry& entry, const char* operation) {
    if (portIsolate(entry.target.route) != v.isolate.id() ||
        !v.isolate.ports().isOpen(entry.target.route))
      trap(TrapCode::InvalidHandle, std::string(operation) + ": mailbox is closed");
    return entry.target.route;
  }

  // Mint the message's delegated capabilities into this isolate's table and
  // hold them on the fiber until Port.receiveMessage takes them.
  void acceptAttachedCaps(const Message& msg) {
    c.fiber.receivedCaps.clear();
    c.fiber.receivedCaps.reserve(msg.caps.size());
    for (const auto& entry : msg.caps) {
      metering::visitGraphNode();
      const auto minted = v.isolate.authority().mint(entry.target, entry.rights);
      if (!minted)
        trap(TrapCode::BudgetExhausted, "authority table is full");
      c.fiber.receivedCaps.push_back(*minted);
    }
  }

  void setMessageResult(const Message& msg) {
    metering::visitGraphNode();
    // A message taken is charged as it is delivered.
    acceptAttachedCaps(msg);
    const int32_t arrHandle =
        byteVecToArray(v.memory, v.program, msg.bytes);
    if (!v.setResult(arrHandle))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
  }
};

class MailboxCreateHandler : public MailboxHandler {
public:
  using MailboxHandler::MailboxHandler;

  // spec: VM-PORT-007(1), VM-PORT-007(3), VM-PORT-007(4)
  Step execute() override {
    const int32_t capacity = v.arg(0);
    if (capacity < 1 || capacity > kMaxMailboxCapacity)
      trap(TrapCode::InvalidCallArgs, "mailbox capacity must be in 1..65536");
    bool budgetExhausted = false;
    const PortId portId = v.isolate.createMailboxPort(
        static_cast<uint32_t>(capacity), budgetExhausted);
    if (budgetExhausted)
      trap(TrapCode::BudgetExhausted, "mailbox create: queue-capacity budget exhausted");
    if (portId == kInvalidPortId)
      trap(TrapCode::InvalidHandle, "failed to create mailbox");
    if (!v.isolates || !v.isolates->publishPort(portId)) {
      v.isolate.destroyPort(portId);
      trap(TrapCode::InvalidHandle, "failed to publish mailbox");
    }
    const auto cap = v.isolate.authority().mint(
        CapabilityTarget{CapabilityKind::Mailbox, portId}, cap_rights::kMailboxAll);
    if (!cap) {
      v.isolates->unpublishPort(portId);
      v.isolate.destroyPort(portId);
      trap(TrapCode::BudgetExhausted, "authority table is full");
    }
    metering::allocated();
    if (!v.setResult(*cap))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class MailboxSendHandler : public MailboxHandler {
public:
  using MailboxHandler::MailboxHandler;

  Step execute() override {
    const auto entry = resolveMailbox(v.arg(0), cap_rights::kSend, "mailbox send");
    HandleError err{};
    ByteVec payload;
    if (!arrayToByteVec(v.memory, v.program, v.arg(1), payload, err))
      trap(err.code, err.reason);

    // A closed, exited, or full destination rejects without parking.
    const bool sent = v.isolates &&
        portSend(*v.isolates, entry.target.route, std::move(payload));
    if (!v.setResult(sent ? 1 : 0))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class MailboxReceiveHandler : public MailboxHandler {
public:
  using MailboxHandler::MailboxHandler;

  Step execute() override {
    const auto entry =
        resolveMailbox(v.arg(0), cap_rights::kReceive, "mailbox receive");
    v.isolate.processInbound();
    return receive(requireOwnedOpenRoute(entry, "mailbox receive"));
  }

  Step complete(PortId port) {
    v.isolate.processInbound();
    if (!v.isolate.ports().isOpen(port))
      trap(TrapCode::InvalidHandle, "mailbox receive: mailbox is closed");
    return receive(port);
  }

private:
  Step receive(PortId port) {
    if (const auto msg = v.isolate.takeMessage(port)) {
      c.fiber.reservedPortMessage = kInvalidPortId;
      setMessageResult(*msg);
      return Step::Continue;
    }

    // The scheduler resumes the receive when the mailbox has a message or closes.
    c.fiber.status = FiberStatus::Blocked;
    c.fiber.blockedPc = c.instPc;
    c.fiber.blockedOnPort = port;
    c.fiber.parkedOperation = ParkedOperation{c.instPc, PortReceiveCompletion{port}};
    c.fiber.waitKind = FiberWaitKind::Port;
    ++c.fiber.waitGeneration;
    c.driveResult.stop = FiberStop::Blocked;
    return Step::Stop;
  }
};

class MailboxCloseHandler : public MailboxHandler {
public:
  using MailboxHandler::MailboxHandler;

  Step execute() override {
    const auto entry = resolveMailbox(v.arg(0), cap_rights::kClose, "mailbox close");
    const PortId port = entry.target.route;
    if (portIsolate(port) != v.isolate.id())
      trap(TrapCode::InvalidCapability,
           "mailbox close: route is not owned by this isolate");
    // Unpublishing first is the acceptance boundary: once it returns, no
    // sender can enqueue, and destroying the port drops what was queued.
    if (v.isolates)
      v.isolates->unpublishPort(port);
    v.isolate.destroyPort(port);
    return Step::Continue;
  }
};

class MailboxSendWithHandler : public MailboxHandler {
public:
  using MailboxHandler::MailboxHandler;

  Step execute() override {
    const auto entry = resolveMailbox(v.arg(0), cap_rights::kSend, "mailbox send-with");
    HandleError err{};
    ByteVec payload;
    if (!arrayToByteVec(v.memory, v.program, v.arg(1), payload, err))
      trap(err.code, err.reason);

    IMemoryManager::ArrayView attached{};
    if (!getArrayView(&v.memory, v.arg(2), attached, err))
      trap(err.code, err.reason);
    if (attached.elemTypeId >= v.program.typeIsCapability.size() ||
        v.program.typeIsCapability[attached.elemTypeId] == 0)
      trap(TrapCode::TypeMismatch, "mailbox send-with: attachments are not capabilities");

    // Reserve the attachments' storage before building it; the charge then
    // travels with the message like its payload's.
    std::shared_ptr<MemoryCharge> capsCharge;
    if (attached.items->size() != 0)
      capsCharge = std::make_shared<MemoryCharge>(
          v.memory.allocationBudget(),
          static_cast<uint64_t>(attached.items->size()) * kCapabilityAttachmentChargeBytes);

    // Every attachment is validated before anything is sent, so a failure
    // delegates nothing.
    std::vector<CapabilityEntry> caps;
    caps.reserve(attached.items->size());
    for (const auto value : *attached.items) {
      metering::visitGraphNode();
      const auto delegated =
          resolveMailboxOrIsolate(value, "mailbox send-with attachment");
      if ((delegated.rights & cap_rights::kDelegate) == 0)
        trap(TrapCode::CapabilityWidening,
             "mailbox send-with: attachment does not carry the delegate right");
      caps.push_back(CapabilityEntry{
          delegated.target,
          delegated.rights & ~(cap_rights::kReceive | cap_rights::kClose)});
    }

    // A rejected send drops the attachments with the message.
    const bool sent = v.isolates &&
        portSend(*v.isolates, entry.target.route, std::move(payload),
                 std::move(caps), std::move(capsCharge));
    if (!v.setResult(sent ? 1 : 0))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class MailboxTakeCapsHandler : public MailboxHandler {
public:
  using MailboxHandler::MailboxHandler;

  Step execute() override {
    // Compiler-supplied exact witness for Cap<Mailbox>, the element type.
    const auto elementType = static_cast<uint32_t>(v.arg(0));
    if (elementType >= v.program.typeIsCapability.size() ||
        v.program.typeIsCapability[elementType] == 0)
      trap(TrapCode::TypeMismatch, "mailbox take-caps: witness is not a capability type");
    std::vector<int32_t> items = std::move(c.fiber.receivedCaps);
    c.fiber.receivedCaps.clear();
    const int32_t array = v.memory.allocArray(
        elementType, false, ArrayStorage(std::move(items)));
    if (array == 0)
      trap(TrapCode::InvalidArray, "mailbox take-caps: allocation failed");
    if (!v.setResult(array))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }
};

class MailboxAttenuateHandler : public MailboxHandler {
public:
  using MailboxHandler::MailboxHandler;

  Step execute() override {
    const auto entry = resolveMailboxOrIsolate(v.arg(0), "attenuate");
    const auto requested = static_cast<uint32_t>(v.arg(1));
    if ((requested & ~entry.rights) != 0)
      trap(TrapCode::CapabilityWidening,
           "attenuate: requested rights exceed the held capability");
    const auto cap = v.isolate.authority().mint(entry.target, requested);
    if (!cap)
      trap(TrapCode::BudgetExhausted, "authority table is full");
    if (!v.setResult(*cap))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

// Base for isolate supervision. An isolate handle is a binding in the
// executing isolate's authority table (VM-ISO-010): spawn minted
// it there, or a delegation re-minted it there. Bits that name no such
// binding (a guessed identifier, another isolate's value, a mailbox or
// service capability) trap exactly as a forged mailbox capability does,
// before the registry is consulted.
class IsolateHandleHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

protected:
  // spec: VM-ISO-008(2)
  std::shared_ptr<Isolate> resolveIsolate(
      int32_t value, uint32_t requiredRights, const char* operation) {
    const CapabilityEntry* entry = v.isolate.authority().resolve(value);
    if (!entry || entry->target.kind != CapabilityKind::Isolate)
      trap(TrapCode::InvalidCapability,
           std::string(operation) +
               ": value is not an isolate handle of this isolate");
    if ((entry->rights & requiredRights) != requiredRights)
      trap(TrapCode::InvalidCapability,
           std::string(operation) + ": isolate handle lacks the required right");
    if (!v.isolates)
      trap(TrapCode::InvalidHandle, "isolate registry is unavailable");
    auto isolate = v.isolates->get(entry->target.isolate);
    if (!isolate || !isolate->isStarted())
      trap(TrapCode::InvalidHandle, "isolate not found");
    return isolate;
  }
};

class IsolateJoinHandler : public IsolateHandleHandler {
public:
  using IsolateHandleHandler::IsolateHandleHandler;

  Step execute() override {
    const bool outcome = v.args.id == static_cast<uint16_t>(IntrinsicId::IsolateOutcome);
    return join(*resolveIsolate(v.arg(0), cap_rights::kJoin,
                                outcome ? "isolate outcome" : "isolate join"), outcome);
  }

  Step complete(IsolateId child, bool outcome) {
    const auto isolate = v.isolates->get(child);
    if (!isolate || !isolate->isStarted())
      trap(TrapCode::InvalidHandle, "isolate not found");
    return join(*isolate, outcome);
  }

private:
  Step join(Isolate& iso, bool outcome) {
    const IsolateId isoId = iso.id();
    if (outcome)
      outcomeBuffers();

    // Check if already done
    if (!iso.isDone()) {
      c.fiber.status = FiberStatus::Blocked;
      c.fiber.blockedPc = c.instPc;
      c.fiber.blockedOnIsolate = isoId;
      c.fiber.parkedOperation = ParkedOperation{c.instPc, IsolateJoinCompletion{isoId, outcome}};
      c.fiber.waitKind = FiberWaitKind::IsolateJoin;
      ++c.fiber.waitGeneration;
      c.driveResult.stop = FiberStop::Blocked;
      return Step::Stop;
    }

    // spec: HOST-STEP-003(6)
    if (iso.spawner() == v.isolate.id())
      iso.refundStepShare();

    // Get exit status
    metering::visitGraphNode();
    const IsolateExit& exit = iso.exit();

    if (outcome)
      writeOutcome(exit, isoId);
    else if (!exit.ok) {
      // VM-ISO-006(3), CONTRACT-HOST-015(4): the code crosses as a hard trap,
      // and a program code retains its name without being resolved here.
      const auto code = exit.code == TrapCode::None ? TrapCode::AssertFail : exit.code;
      throw TrapException(c.instPc, code, makeJoinTrapMessage(exit, isoId), exit.codeName, isoId);
    }
    
    // Convert result bytes to array, charged as it is delivered (R5).
    const int32_t arrHandle = exit.ok
        ? byteVecToArray(v.memory, v.program, exit.result)
        : allocByteArray(v.memory, v.program, {});
    if (!v.setResult(arrHandle))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    
    // The execution supervisor retains completed children until scope teardown
    // so repeated/concurrent joins observe the same immutable result.
    c.fiber.blockedOnIsolate = kInvalidIsolateId;
    
    return Step::Continue;
  }

  struct OutcomeBuffers {
    IMemoryManager::ArrayViewMut code, details;
  };

  // spec: VM-ISO-006(4) — both buffers are checked before the wait, and again
  // before the first write, so a refused buffer leaves the other unchanged.
  OutcomeBuffers outcomeBuffers() {
    HandleError error{};
    OutcomeBuffers buffers{};
    if (!getArrayViewMut(&v.memory, v.arg(1), buffers.code, error) ||
        !getArrayViewMut(&v.memory, v.arg(2), buffers.details, error))
      trap(error.code, error.reason);
    if (buffers.code.elemTypeId != v.program.i32TypeId ||
        (buffers.code.items->size() != 1 && buffers.code.items->size() != 3 &&
         buffers.code.items->size() != 4))
      trap(TrapCode::InvalidCallArgs, "invalid isolate outcome code buffer");
    if (buffers.details.elemTypeId != v.program.stringTypeId || buffers.details.items->size() != 2)
      trap(TrapCode::InvalidCallArgs, "invalid isolate outcome buffers");
    return buffers;
  }

  // spec: VM-ISO-006(4)
  void writeOutcome(const IsolateExit& exit, IsolateId child) {
    HandleError error{};
    auto [code, details] = outcomeBuffers();
    // A one-cell buffer is the original intrinsic layout. The extended
    // layout carries the low and high words of unitsUsed after the trap code.
    // A fourth cell asks for the child to be linked to the caller's next THROW.
    if (code.items->size() >= 3) {
      const auto units = static_cast<uint64_t>(exit.unitsUsed);
      code.items->set64(1, static_cast<uint32_t>(units));
      code.items->set64(2, static_cast<uint32_t>(units >> 32));
    }
    if (code.items->size() == 4)
      code.items->set64(3, exit.ok ? 0 : 1);
    if (exit.ok) {
      code.items->set64(0, 0);
      return;
    }

    const auto trapCode = exit.code == TrapCode::None ? TrapCode::AssertFail : exit.code;
    const std::string_view name = exit.codeName.empty()
        ? std::string_view{trapCodeName(trapCode)} : std::string_view{exit.codeName};
    const auto nameHandle = v.memory.allocString(name);
    // The message the child raised: the exit's text also has the name, which is given beside it,
    // and where the trap was, which goes to the host (VM-ISO-006(3)).
    std::string_view text = exit.trapMessage;
    if (text.starts_with(name) && text.substr(name.size()).starts_with(": "))
      text.remove_prefix(name.size() + 2);
    const auto messageHandle = v.memory.allocString(extractTrapMessage(text));
    if (!storeArrayElement(v.program, v.memory, details, 0,
                           nameHandle, error) ||
        !storeArrayElement(v.program, v.memory, details, 1,
                           messageHandle, error))
      trap(error.code, error.reason);
    code.items->set64(0, static_cast<uint32_t>(trapCode));
    // CONTRACT-HOST-015(4)
    if (code.items->size() == 4)
      c.fiber.pendingThrowJoined = child;
  }
};

class IsolateCancelHandler : public IsolateHandleHandler {
public:
  using IsolateHandleHandler::IsolateHandleHandler;

  // spec: VM-ISO-007(1)
  Step execute() override {
    resolveIsolate(v.arg(0), cap_rights::kCancel, "isolate cancel")->requestCancel();
    return Step::Continue;
  }
};

} // namespace caldril::vm::intrinsics
