// World Services - Header
//
// A world service is host authority (console, file system, clock, arguments)
// reached through a correlated request protocol (CONTRACT-WORLD-SERVICES). An
// isolate fiber issues a request through a service capability; the VM admits
// it, hands the service a ServiceCall, and parks the fiber until the request
// reaches exactly one terminal outcome (CONTRACT-SERVICE-002).
//
// The VM owns correlation: each accepted request has its own call record,
// held by the waiting fiber and never named by program-visible bits, so a
// late or duplicate completion cannot reach another request
// (CONTRACT-SERVICE-001).
//
// Thread Safety: services may complete a call from any thread. Everything a
// service observes through ServiceCall is thread-safe; ServiceCallState's VM
// operations run on the requesting isolate's thread.

#pragma once
#include "runtime/vm/services/service_contract.h"
#include <array>
#include "runtime/vm/grants.h"
#include "runtime/vm/isolate/isolate_types.h"
#include "runtime/vm/scheduler_signal.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_set>
#include <vector>

namespace caldril::vm {

enum class ServiceOutcome : uint8_t {
  Response,          // The service answered with response bytes
  ServiceError,      // The service answered with a contract error code
  Cancelled,         // The requesting fiber or isolate was cancelled
  DeadlineExceeded,  // The request's deadline passed first
  PeerTerminated,    // The service vanished or dropped the request
};

// Error codes a service result carries for VM outcomes. Service errors from a
// contract are positive, so the two never collide.
namespace service_result {
inline constexpr int32_t kBusy = -2;
inline constexpr int32_t kBudgetExhausted = -3;
inline constexpr int32_t kCancelled = -4;
inline constexpr int32_t kDeadlineExceeded = -5;
}  // namespace service_result

struct ServiceRequest {
  ServiceKind service = ServiceKind::None;
  uint32_t op = 0;
  uint32_t rights = 0;  // Rights of the binding the request was made through
  IsolateId client = kInvalidIsolateId;
  std::vector<uint8_t> bytes;
  std::optional<std::chrono::steady_clock::time_point> deadline;
};

struct ServiceCompletion {
  ServiceOutcome outcome = ServiceOutcome::PeerTerminated;
  int32_t error = 0;
  std::vector<uint8_t> response;
};

class ServiceCallState;
class ServiceRegistration;

// A service's handle to one accepted request. The first completion wins; a
// completion after the request ended (cancellation or deadline) is discarded
// through WorldService::onDiscarded. Dropping the last handle without
// completing ends the request with PeerTerminated, so a service cannot strand
// a parked fiber.
class ServiceCall {
public:
  explicit ServiceCall(std::shared_ptr<ServiceCallState> state);
  ~ServiceCall();

  ServiceCall(const ServiceCall&) = delete;
  ServiceCall& operator=(const ServiceCall&) = delete;

  const ServiceRequest& request() const;

  // Complete with response bytes (copied into the VM at the call). Returns
  // false when the request already completed or ended.
  bool respond(std::vector<uint8_t> response);

  // Complete with a positive contract error code.
  bool fail(int32_t serviceError);

  // Give up on the request: the requester traps PeerTerminated.
  bool drop();

  // True once the requester stopped waiting (cancelled, timed out, or done).
  bool isEnded() const;

private:
  std::shared_ptr<ServiceCallState> state_;
};

// Host authority behind a service kind.
class WorldService {
public:
  virtual ~WorldService() = default;

  // Accept one admitted request. Runs on the requesting isolate's thread and
  // must not block: complete the call now, or keep it and complete it later
  // from any thread.
  virtual void onRequest(std::shared_ptr<ServiceCall> call) = 0;

  // The requester stopped waiting before the call completed. The service may
  // abandon the work; a later completion is discarded.
  virtual void onCancel(const ServiceRequest& request) { (void)request; }

  // A response arrived for a request that had already ended. Free whatever it
  // carries, such as a file handle opened for it.
  virtual void onDiscarded(
      const ServiceRequest& request, const std::vector<uint8_t>& response) {
    (void)request;
    (void)response;
  }
};

// VM-side record of one accepted request.
// spec: VM-MACH-008(4)
class ServiceCallState {
public:
  ServiceCallState(
      std::shared_ptr<ServiceRegistration> registration,
      ServiceRequest request,
      std::shared_ptr<SchedulerSignal> signal);
  ~ServiceCallState();

  ServiceCallState(const ServiceCallState&) = delete;
  ServiceCallState& operator=(const ServiceCallState&) = delete;

  const ServiceRequest& request() const { return request_; }

  // Terminal completion is available (acquire).
  bool completed() const { return completed_.load(std::memory_order_acquire); }

  // Take the terminal completion once completed() holds; the call ends.
  ServiceCompletion take();

  // End a request the VM stops waiting for (Cancelled or DeadlineExceeded).
  // The service is told through onCancel while it still owns the work, and a
  // response that raced in is discarded.
  void end();

  // Cancel a pending request, leaving a completion that already arrived owed.
  bool endIfPending();

  // Service side: record a terminal outcome. Returns false when the call
  // already completed or ended; an ended call discards the response.
  bool complete(ServiceOutcome outcome, int32_t error, std::vector<uint8_t> response);

  bool ended() const;

  // Whether the requester's in-flight budget is charged for this call.
  bool budgetCharged = false;
  // Deferred requests have no outstanding provider callback to cancel.
  bool deferred = false;

private:
  enum class State : uint8_t { Pending, Completed, Ended };

  bool end(bool preserveCompleted);
  void finishVm();

  std::shared_ptr<ServiceRegistration> registration_;
  ServiceRequest request_;
  std::shared_ptr<SchedulerSignal> signal_;

  mutable std::mutex mu_;
  State state_ = State::Pending;
  ServiceCompletion completion_;
  std::atomic<bool> completed_{false};
  bool finished_ = false;
};

// One registered service: its implementation, bounded queue, and live calls.
class ServiceRegistration {
public:
  ServiceRegistration(
      ServiceKind kind, std::shared_ptr<WorldService> service,
      ServiceContract contract, uint32_t capacity);

  ServiceKind kind() const { return kind_; }
  WorldService& service() const { return *service_; }

  // What this service promises: its admissible operations, its rights domain,
  // and the identity a client binds against (CONTRACT-SERVICE-004). The
  // registration is the admission table, so a host-defined service needs no
  // compiled-in entry.
  const ServiceContract& contract() const { return contract_; }

  // Reserve one slot of the service's bounded queue (CONTRACT-SERVICE-003).
  bool admit();
  void release();
  uint32_t inflight() const { return inflight_.load(std::memory_order_acquire); }

  bool terminated() const { return terminated_.load(std::memory_order_acquire); }

  // The service is gone: every live call ends PeerTerminated and new requests
  // trap (CONTRACT-SERVICE-002).
  void terminate();

  void track(ServiceCallState* call);
  void untrack(ServiceCallState* call);

private:
  ServiceKind kind_;
  std::shared_ptr<WorldService> service_;
  ServiceContract contract_;
  uint32_t capacity_;
  std::atomic<uint32_t> inflight_{0};
  std::atomic<bool> terminated_{false};
  std::mutex liveMu_;
  std::unordered_set<ServiceCallState*> live_;
};

// The services a host provides to one execution, shared by every isolate.
class ServiceDirectory {
public:
  static constexpr uint32_t kDefaultCapacity = 1024;

  // Register (or replace) the service for a kind before execution starts.
  void add(ServiceKind kind, std::shared_ptr<WorldService> service,
           ServiceContract contract, uint32_t capacity = kDefaultCapacity);

  std::shared_ptr<ServiceRegistration> find(ServiceKind kind) const;

  // Rights a grant for this kind may carry. A registered service declares its
  // own; a reserved kind with nothing registered falls back to the domain
  // this project defines, which is what answers for spawn, since the machine
  // rather than a registered service answers it.
  uint32_t rightsDomain(ServiceKind kind) const;

  // End every live request to the service and refuse new ones.
  void terminate(ServiceKind kind);

private:
  mutable std::mutex mu_;
  std::array<std::shared_ptr<ServiceRegistration>, kServiceKindCount> services_;
};

}  // namespace caldril::vm
