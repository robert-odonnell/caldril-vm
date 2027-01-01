#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/services/reserved_contracts.h"
#include "runtime/vm/services/world_service.h"
#include "support/bytecode_builder.h"

namespace caldril::vm::test {

// A world service driven by a test. Requests are recorded; the optional
// handler answers them, and without one they stay pending until the test
// completes them.
class ScriptedService final : public WorldService {
public:
  std::function<void(std::shared_ptr<ServiceCall>)> handler;

  void onRequest(std::shared_ptr<ServiceCall> call) override {
    std::function<void(std::shared_ptr<ServiceCall>)> answer;
    {
      std::lock_guard<std::mutex> lock(mutex);
      ++requests;
      answer = handler;
      if (!answer)
        pending.push_back(call);
    }
    if (answer)
      answer(std::move(call));
  }

  void onCancel(const ServiceRequest& request) override {
    std::lock_guard<std::mutex> lock(mutex);
    cancelled.push_back(request.op);
  }

  void onDiscarded(const ServiceRequest&, const std::vector<uint8_t>& response) override {
    std::lock_guard<std::mutex> lock(mutex);
    discarded.push_back(response);
  }

  std::shared_ptr<ServiceCall> takePending() {
    std::lock_guard<std::mutex> lock(mutex);
    if (pending.empty())
      return nullptr;
    auto call = pending.front();
    pending.erase(pending.begin());
    return call;
  }

  std::mutex mutex;
  int32_t requests = 0;
  std::vector<std::shared_ptr<ServiceCall>> pending;
  std::vector<uint32_t> cancelled;
  std::vector<std::vector<uint8_t>> discarded;
};

// Register a service under a reserved kind, answering that kind's published
// contract. A test service stands in for the host's, so it is admitted
// against the same operations the real one would be.
inline void addReservedService(
    ServiceDirectory& directory, ServiceKind kind,
    std::shared_ptr<WorldService> service,
    uint32_t capacity = ServiceDirectory::kDefaultCapacity) {
  auto contract = reservedServiceContract(kind);
  directory.add(
      kind, std::move(service), contract ? *contract : ServiceContract{}, capacity);
}

// Issue one request to a service outside any isolate and wait for its
// terminal completion (two seconds at most).
inline ServiceCompletion invokeService(
    std::shared_ptr<WorldService> service, ServiceRequest request) {
  auto contract = reservedServiceContract(request.service);
  auto registration = std::make_shared<ServiceRegistration>(
      request.service, std::move(service),
      contract ? *contract : ServiceContract{}, ServiceDirectory::kDefaultCapacity);
  registration->admit();
  auto signal = std::make_shared<SchedulerSignal>();
  auto state = std::make_shared<ServiceCallState>(
      registration, std::move(request), signal);
  registration->service().onRequest(std::make_shared<ServiceCall>(state));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!state->completed() && std::chrono::steady_clock::now() < deadline)
    signal->wait(50);
  if (!state->completed()) {
    state->end();
    return ServiceCompletion{ServiceOutcome::DeadlineExceeded, 0, {}};
  }
  return state->take();
}

// r0 <- @service_request(@grant_lookup(service), op, some bytes, deadlineMs).
// Uses r0..r4.
inline void emitServiceRequest(
    BytecodeBuilder& code, ServiceKind service, int32_t op, int32_t deadlineMs = 0) {
  code.emitSomeBytes();
  code.emitMov(3, 0);
  code.emitI32Const(1, static_cast<int32_t>(service));
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::GrantLookup), 1);
  code.emitMov(1, 0);
  code.emitI32Const(2, op);
  code.emitI32Const(4, deadlineMs);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ServiceRequest), 4);
}

// Return the error code of the result in r0 (zero for a success).
inline void emitReturnErrorCode(BytecodeBuilder& code) {
  code.emitMov(1, 0);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ResultError), 1);
  code.emitRet(0);
}

// Return the first response byte of the successful result in r0.
inline void emitReturnFirstResponseByte(BytecodeBuilder& code) {
  code.emitMov(2, 0);
  code.emitI32Const(1, 0);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ResultGetTyped), 2);
  code.emitMov(1, 0);
  code.emitI32Const(2, 0);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayGet), 2);
  code.emitRet(0);
}

} // namespace caldril::vm::test
