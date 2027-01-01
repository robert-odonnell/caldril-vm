#pragma once

#include "intrinsic_handler.h"
#include "caldril/services.h"
#include "runtime/vm/floating_point.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/services/world_service.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/byte_arrays.h"
#include <chrono>
#include <string>
#include <utility>

namespace caldril::vm::intrinsics {

// The executing isolate's ambient capability for a world service
// (VM-CAP-001). The value names a binding in this isolate's authority table,
// like any other capability.
class GrantLookupHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    const auto service = serviceKindFromInt(v.arg(0));
    if (!service)
      trap(TrapCode::InvalidCallArgs, "grant lookup: unknown service");
    const auto cap = v.isolate.ambientCapability(*service);
    if (cap == 0) {
      trap(TrapCode::GrantMissing,
           "grant lookup: isolate holds no " + serviceKindName(*service) +
               " grant");
    }
    if (!v.setResult(cap))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

// @service_bind checks a service binding against the contract the host
// actually registered for that kind (CONTRACT-SERVICE-004). A generated
// client carries the identity and version of the contract it was built from;
// the registration carries what the host implements.
//
// This is the whole defence against a client and a service built from
// different versions of a contract. The machine no longer holds an operation
// table to cross-check a host against, so nothing else would notice: an
// operation number that moved would simply reach the wrong operation. The
// check runs once, where a client is made, rather than on every request.
class ServiceBindHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    const auto capability = v.arg(0);
    const auto* entry = v.isolate.authority().resolve(capability);
    if (!entry || entry->target.kind != CapabilityKind::Service)
      trap(TrapCode::InvalidCapability, "service bind: not a service binding");

    const auto service = entry->target.service;
    const auto registration =
        v.host.services ? v.host.services->find(service) : nullptr;
    // With nothing registered there is no contract to disagree with. Binding
    // succeeds and the request reports the absent service
    // (CONTRACT-SERVICE-003), which is the more useful complaint.
    if (registration) {
      const auto& contract = registration->contract();
      const auto id = static_cast<uint32_t>(v.arg(1));
      const auto version = static_cast<uint32_t>(v.arg(2));
      if (contract.id() != id) {
        trap(TrapCode::ServiceContractMismatch,
             "service bind: the " + serviceKindName(service) +
                 " service answers a different contract");
      }
      // An older client against a newer service is admitted: fields and
      // operations are only ever appended, so every message it sends and
      // every response it reads still means what it meant.
      if (version > contract.version()) {
        trap(TrapCode::ServiceContractMismatch,
             "service bind: the " + serviceKindName(service) + " client wants version " +
                 std::to_string(version) + " and the service answers version " +
                 std::to_string(contract.version()));
      }
    }

    if (!v.setResult(capability))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

// The admission, parking, and completion steps every world-service request
// shares (CONTRACT-WORLD-SERVICES). Admission validates authority and cost
// before anything becomes live; an admitted request parks the fiber until its
// single terminal outcome, and a parked continuation collects
// it. A subclass decides how a response or a result error surfaces.
class ServiceRequestCore : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

protected:
  virtual Step onResponse(const std::vector<uint8_t>& response) = 0;
  virtual Step onError(int32_t code) = 0;

public:
  Step complete() {
    if (c.fiber.serviceCall)
      return resume(false); // Only a request that has ended resumes, so this never parks.
    const auto outcome = *c.fiber.serviceEnded;
    c.fiber.serviceEnded.reset();
    return onError(outcome == ServiceOutcome::DeadlineExceeded
                       ? service_result::kDeadlineExceeded
                       : service_result::kCancelled);
  }

protected:
  // Admit a request made through `entry` and park until it completes.
  Step issue(
      const CapabilityEntry& entry, uint32_t op, std::vector<uint8_t> bytes,
      int32_t deadlineMs) {
    const auto service = entry.target.service;
    // The admission table is the registration's, not a compiled-in one,
    // so the service is located first. A kind with nothing
    // registered can no longer report an unknown operation, because nothing
    // declares which operations exist; it reports the absent service instead.
    const auto registration =
        v.host.services ? v.host.services->find(service) : nullptr;
    if (!registration || registration->terminated())
      trap(TrapCode::PeerTerminated,
           "service request: no " + serviceKindName(service) +
               " service is running");

    const auto* contract = registration->contract().find(op);
    if (!contract)
      trap(TrapCode::InvalidCallArgs,
           "service request: unknown " + serviceKindName(service) +
               " operation " + std::to_string(op));
    if ((entry.rights & contract->anyOfRights) == 0)
      trap(TrapCode::GrantMissing,
           "service request: the " + serviceKindName(service) +
               " binding lacks the operation's right");

    ServiceRequest request;
    request.service = service;
    request.op = op;
    request.rights = entry.rights;
    request.client = v.isolate.id();
    request.bytes = std::move(bytes);
    if (deadlineMs < 0)
      trap(TrapCode::InvalidCallArgs, "service request: negative deadline");
    if (deadlineMs > 0)
      request.deadline = std::chrono::steady_clock::now() +
                         std::chrono::milliseconds(deadlineMs);

    // A further shutdown request ends what cleanup still asks for (HOST-NATIVE-004(2)).
    if (v.isolate.isCancelRequested() && v.isolates && v.isolates->cleanupRequestsEnded())
      return onError(service_result::kCancelled);

    // Admission: rejected work never becomes live (CONTRACT-SERVICE-003).
    if (!v.isolate.chargeBudget(BudgetResource::InflightRequests, 1))
      return onError(service_result::kBudgetExhausted);
    if (!registration->admit()) {
      v.isolate.releaseBudget(BudgetResource::InflightRequests, 1);
      return onError(service_result::kBusy);
    }

    const auto deadline = request.deadline;
    const bool holds = !contract->waits;
    auto state = std::make_shared<ServiceCallState>(
        registration, std::move(request), v.isolate.schedulerSignalHandle());
    state->budgetCharged = true;
    c.fiber.serviceCall = state;
    c.fiber.serviceDeadline = deadline;
    // The stepped host journals a request only after the scheduler parks its caller.
    if (v.host.deferServices) {
      state->deferred = true;
      return resume(holds);
    }
    try {
      metering::Meter::Scope hostWork(nullptr);
      HostRounding hostRounding;
      registration->service().onRequest(std::make_shared<ServiceCall>(state));
    } catch (...) {
      // A service that throws has failed this request as a peer.
      state->complete(ServiceOutcome::PeerTerminated, 0, {});
    }
    return resume(holds);
  }

private:
  // A request holds its fiber's turn while it is parked, unless its contract
  // says it waits (VM-FIBER-013(1), CONTRACT-SERVICE-004(15)).
  Step resume(bool holds) {
    auto& state = c.fiber.serviceCall;
    if (state->completed())
      return finish();
    if (c.fiber.serviceDeadline &&
        std::chrono::steady_clock::now() >= *c.fiber.serviceDeadline) {
      endServiceCall(v.isolate, c.fiber);
      return onError(service_result::kDeadlineExceeded);
    }
    c.fiber.status = FiberStatus::Blocked;
    c.fiber.blockedPc = c.instPc;
    c.fiber.parkedOperation = ParkedOperation{c.instPc, ParkedServiceRequest{}};
    c.fiber.waitKind = FiberWaitKind::Service;
    c.fiber.holdsTurn = holds;
    ++c.fiber.waitGeneration;
    c.driveResult.stop = FiberStop::Blocked;
    return Step::Stop;
  }

  Step finish() {
    auto state = std::move(c.fiber.serviceCall);
    c.fiber.serviceDeadline.reset();
    auto completion = state->take();
    metering::visitGraphNode();
    if (state->budgetCharged)
      v.isolate.releaseBudget(BudgetResource::InflightRequests, 1);
    switch (completion.outcome) {
      case ServiceOutcome::Response:
        return onResponse(completion.response);
      case ServiceOutcome::ServiceError:
        return onError(completion.error);
      case ServiceOutcome::Cancelled:
        return onError(service_result::kCancelled);
      case ServiceOutcome::DeadlineExceeded:
        return onError(service_result::kDeadlineExceeded);
      case ServiceOutcome::PeerTerminated:
        break;
    }
    trap(TrapCode::PeerTerminated,
         "service request: the " +
             std::string(serviceKindName(state->request().service)) +
             " service ended without answering");
  }
};

// @service_request(cap, op, request, deadlineMs): the outcome surfaces as a
// result, ok carrying the response bytes.
class ServiceRequestHandler final : public ServiceRequestCore {
public:
  using ServiceRequestCore::ServiceRequestCore;

  Step execute() override {
    const CapabilityEntry* entry = v.isolate.authority().resolve(v.arg(0));
    if (!entry || entry->target.kind != CapabilityKind::Service)
      trap(TrapCode::InvalidCapability,
           "service request: value is not a service capability of this isolate");
    return issue(*entry, static_cast<uint32_t>(v.arg(1)),
                 readRequestBytes(v.arg(2)), v.arg(3));
  }

protected:
  Step onResponse(const std::vector<uint8_t>& response) override {
    return setResponse(response);
  }

  Step onError(int32_t code) override {
    return setError(code);
  }

private:
  std::vector<uint8_t> readRequestBytes(int32_t handle) {
    IMemoryManager::ArrayView array{};
    HandleError error{};
    if (!getArrayView(&v.memory, handle, array, error) || !array.items)
      trap(TrapCode::InvalidArray, "service request: request is not a byte array");
    std::vector<uint8_t> bytes;
    if (!readByteArray(array, v.program, bytes))
      trap(TrapCode::InvalidArray, "service request: request is not a byte array");
    return bytes;
  }

  IMemoryManager::ObjectViewMut allocResult() {
    const auto& layout = v.program.resultLayout;
    if (!layout.isValid)
      trap(TrapCode::InvalidIntrinsic, "result layout missing");
    const auto handle =
        v.memory.allocObject(kResultTypeId, layout.totalSlots());
    if (!v.setResult(handle))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    HandleError error{};
    uint32_t index = 0;
    if (!parseObjectHandle(handle, index, error))
      trap(error.code, error.reason);
    IMemoryManager::ObjectViewMut result{};
    if (!v.memory.tryGetObjectMut(index, result) || !result.fields ||
        result.fields->size() < layout.totalSlots()) {
      trap(TrapCode::InvalidHandle, "invalid result object");
    }
    return result;
  }

  Step setResponse(const std::vector<uint8_t>& response) {
    // The response is charged as it is delivered.
    // Allocation never collects, so the payload survives until the result
    // object holds it; collection runs only once both are linked.
    const auto payload =
        allocByteArray(v.memory, v.program, response);
    auto result = allocResult();
    const auto& layout = v.program.resultLayout;
    (*result.fields)[layout.payloadSlot(ResultLayout::FlagsSlot)] =
        ResultLayout::OkMask | ResultLayout::PayloadRefMask;
    (*result.fields)[layout.payloadSlot(ResultLayout::PayloadSlot)] = payload;
    (*result.fields)[layout.payloadSlot(ResultLayout::ErrSlot)] = 0;
    (*result.fields)[layout.payloadSlot(ResultLayout::TypeIdSlot)] = 0;
    (*result.fields)[layout.payloadSlot(ResultLayout::PayloadHighSlot)] = 0;
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }

  Step setError(int32_t code) {
    auto result = allocResult();
    const auto& layout = v.program.resultLayout;
    (*result.fields)[layout.payloadSlot(ResultLayout::FlagsSlot)] = 0;
    (*result.fields)[layout.payloadSlot(ResultLayout::PayloadSlot)] = 0;
    (*result.fields)[layout.payloadSlot(ResultLayout::ErrSlot)] = code;
    (*result.fields)[layout.payloadSlot(ResultLayout::TypeIdSlot)] = 0;
    (*result.fields)[layout.payloadSlot(ResultLayout::PayloadHighSlot)] = 0;
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }
};

} // namespace caldril::vm::intrinsics
