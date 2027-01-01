// World Services - Implementation

#include "runtime/vm/services/world_service.h"
#include "runtime/vm/floating_point.h"
#include <utility>

namespace caldril::vm {

// ---------------------------------------------------------------------------
// ServiceCall
// ---------------------------------------------------------------------------

ServiceCall::ServiceCall(std::shared_ptr<ServiceCallState> state)
    : state_(std::move(state)) {}

ServiceCall::~ServiceCall() {
  // A service that lets go of a call without answering has abandoned it.
  if (state_)
    state_->complete(ServiceOutcome::PeerTerminated, 0, {});
}

const ServiceRequest& ServiceCall::request() const { return state_->request(); }

bool ServiceCall::respond(std::vector<uint8_t> response) {
  return state_->complete(ServiceOutcome::Response, 0, std::move(response));
}

bool ServiceCall::fail(int32_t serviceError) {
  return state_->complete(ServiceOutcome::ServiceError, serviceError, {});
}

bool ServiceCall::drop() {
  return state_->complete(ServiceOutcome::PeerTerminated, 0, {});
}

bool ServiceCall::isEnded() const { return state_->ended(); }

// ---------------------------------------------------------------------------
// ServiceCallState
// ---------------------------------------------------------------------------

ServiceCallState::ServiceCallState(
    std::shared_ptr<ServiceRegistration> registration,
    ServiceRequest request,
    std::shared_ptr<SchedulerSignal> signal)
    : registration_(std::move(registration)),
      request_(std::move(request)),
      signal_(std::move(signal)) {
  registration_->track(this);
}

ServiceCallState::~ServiceCallState() {
  registration_->untrack(this);
  finishVm();
}

void ServiceCallState::finishVm() {
  if (finished_)
    return;
  finished_ = true;
  registration_->release();
}

ServiceCompletion ServiceCallState::take() {
  ServiceCompletion completion;
  {
    std::lock_guard<std::mutex> lock(mu_);
    completion = std::move(completion_);
    state_ = State::Ended;
  }
  finishVm();
  return completion;
}

void ServiceCallState::end() {
  end(false);
}

bool ServiceCallState::endIfPending() {
  return end(true);
}

// spec: HOST-NATIVE-004(2)
bool ServiceCallState::end(bool preserveCompleted) {
  State previous;
  ServiceCompletion raced;
  {
    std::lock_guard<std::mutex> lock(mu_);
    previous = state_;
    if (previous == State::Completed && preserveCompleted)
      return false;
    if (previous == State::Completed)
      raced = std::move(completion_);
    state_ = State::Ended;
  }
  finishVm();
  if (deferred)
    return true;
  if (previous == State::Pending) {
    HostRounding hostRounding;
    registration_->service().onCancel(request_);
  } else if (previous == State::Completed &&
             raced.outcome == ServiceOutcome::Response) {
    HostRounding hostRounding;
    registration_->service().onDiscarded(request_, raced.response);
  }
  return true;
}

// spec: SERVICE-IO-008, VM-MACH-008(4)
bool ServiceCallState::complete(
    ServiceOutcome outcome, int32_t error, std::vector<uint8_t> response) {
  State previous;
  {
    std::lock_guard<std::mutex> lock(mu_);
    previous = state_;
    if (previous == State::Pending) {
      completion_ = ServiceCompletion{outcome, error, std::move(response)};
      state_ = State::Completed;
      completed_.store(true, std::memory_order_release);
    }
  }
  if (previous == State::Pending) {
    if (signal_)
      signal_->notify();
    return true;
  }
  // An ended requester will never read this response; let the service free
  // what it carries.
  if (previous == State::Ended && outcome == ServiceOutcome::Response) {
    HostRounding hostRounding;
    registration_->service().onDiscarded(request_, response);
  }
  return false;
}

bool ServiceCallState::ended() const {
  std::lock_guard<std::mutex> lock(mu_);
  return state_ == State::Ended;
}

// ---------------------------------------------------------------------------
// ServiceRegistration
// ---------------------------------------------------------------------------

ServiceRegistration::ServiceRegistration(
    ServiceKind kind, std::shared_ptr<WorldService> service,
    ServiceContract contract, uint32_t capacity)
    : kind_(kind),
      service_(std::move(service)),
      contract_(std::move(contract)),
      capacity_(capacity) {}

bool ServiceRegistration::admit() {
  uint32_t current = inflight_.load(std::memory_order_relaxed);
  do {
    if (current >= capacity_)
      return false;
  } while (!inflight_.compare_exchange_weak(
      current, current + 1, std::memory_order_acq_rel,
      std::memory_order_relaxed));
  return true;
}

void ServiceRegistration::release() {
  inflight_.fetch_sub(1, std::memory_order_acq_rel);
}

void ServiceRegistration::track(ServiceCallState* call) {
  std::lock_guard<std::mutex> lock(liveMu_);
  live_.insert(call);
}

void ServiceRegistration::untrack(ServiceCallState* call) {
  std::lock_guard<std::mutex> lock(liveMu_);
  live_.erase(call);
}

void ServiceRegistration::terminate() {
  terminated_.store(true, std::memory_order_release);
  // Holding liveMu_ keeps every tracked call alive: a call's destructor
  // untracks itself under the same lock before it is freed.
  std::lock_guard<std::mutex> lock(liveMu_);
  for (auto* call : live_)
    call->complete(ServiceOutcome::PeerTerminated, 0, {});
}

// ---------------------------------------------------------------------------
// ServiceDirectory
// ---------------------------------------------------------------------------

void ServiceDirectory::add(
    ServiceKind kind, std::shared_ptr<WorldService> service,
    ServiceContract contract, uint32_t capacity) {
  const auto index = static_cast<std::size_t>(kind);
  if (index == 0 || !service)
    return;
  std::lock_guard<std::mutex> lock(mu_);
  services_[index] = std::make_shared<ServiceRegistration>(
      kind, std::move(service), std::move(contract), capacity);
}

std::shared_ptr<ServiceRegistration> ServiceDirectory::find(ServiceKind kind) const {
  const auto index = static_cast<std::size_t>(kind);
  if (index == 0)
    return nullptr;
  std::lock_guard<std::mutex> lock(mu_);
  return services_[index];
}

uint32_t ServiceDirectory::rightsDomain(ServiceKind kind) const {
  if (const auto registration = find(kind))
    return registration->contract().rightsDomain();
  return reservedServiceRightsDomain(kind);
}

void ServiceDirectory::terminate(ServiceKind kind) {
  if (const auto registration = find(kind))
    registration->terminate();
}

}  // namespace caldril::vm
