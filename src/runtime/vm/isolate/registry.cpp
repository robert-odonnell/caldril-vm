// Isolate Registry - Implementation
//
// Global registry for isolate management and message routing.

#include "runtime/vm/isolate/registry.h"
#include <limits>
#include <algorithm>
#include <vector>

namespace caldril::vm {

IsolateRegistry::~IsolateRegistry() {
  shutdown();
}

void IsolateRegistry::reserveShutdownSlot() {
  // Every admitted isolate must fit in a shutdown snapshot, including
  // when shutdown follows a failed host allocation.
  if (shutdownTargets_.capacity() == isolates_.size())
    shutdownTargets_.reserve(std::max(isolates_.size() + 1, 2 * isolates_.size()));
}

// spec: VM-MACH-005(4)
IsolateId IsolateRegistry::createIsolate() {
  IsolateId id = kInvalidIsolateId;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (shuttingDown_ ||
        nextId_ == std::numeric_limits<IsolateId>::max())
      return kInvalidIsolateId;
    reserveShutdownSlot();
    id = ++nextId_;
    isolates_.emplace(id, std::make_shared<Isolate>(id));
  }
  return id;
}

IsolateId IsolateRegistry::createStartedIsolate(
    const IsolateConfig& config,
    ByteVec args,
    PortId controlPort) {
  std::lock_guard<std::mutex> lock(mu_);
  if (shuttingDown_ ||
      nextId_ == std::numeric_limits<IsolateId>::max()) {
    return kInvalidIsolateId;
  }

  reserveShutdownSlot();
  const IsolateId id = ++nextId_;
  auto isolate = std::make_shared<Isolate>(id);
  isolates_.emplace(id, isolate);
  try {
    isolate->start(config, std::move(args), controlPort);
  } catch (...) {
    isolates_.erase(id);
    throw;
  }
  return id;
}

// spec: VM-ISO-003(1)
IsolateId IsolateRegistry::createBootstrapIsolate(
    const IsolateConfig& config,
    ByteVec bootstrap, bool prepareInSpawner) {
  std::lock_guard<std::mutex> lock(mu_);
  if (shuttingDown_ ||
      nextId_ == std::numeric_limits<IsolateId>::max()) {
    return kInvalidIsolateId;
  }

  reserveShutdownSlot();
  const IsolateId id = ++nextId_;
  auto isolate = std::make_shared<Isolate>(id);
  isolates_.emplace(id, isolate);
  const auto bootstrapPort = isolate->createPort();
  if (bootstrapPort == kInvalidPortId) {
    isolates_.erase(id);
    return kInvalidIsolateId;
  }
  routes_.emplace(bootstrapPort, id);
  if (!isolate->post(Message::makeBootstrap(
          bootstrapPort, std::move(bootstrap)))) {
    routes_.erase(bootstrapPort);
    isolates_.erase(id);
    return kInvalidIsolateId;
  }
  try {
    isolate->startBootstrap(config, bootstrapPort, prepareInSpawner);
  } catch (...) {
    routes_.erase(bootstrapPort);
    isolates_.erase(id);
    throw;
  }
  return id;
}

std::vector<std::shared_ptr<Isolate>> IsolateRegistry::machineDriven() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<std::shared_ptr<Isolate>> driven;
  for (const auto& [id, isolate] : isolates_) {
    (void)id;
    if (isolate && isolate->isMachineDriven() && !isolate->isDone())
      driven.push_back(isolate);
  }
  std::sort(driven.begin(), driven.end(), [](const auto& a, const auto& b) {
    return a->id() < b->id();
  });
  return driven;
}

bool IsolateRegistry::cancelIndependent() {
  std::lock_guard<std::mutex> lock(mu_);
  bool pending = false;
  for (const auto& [id, isolate] : isolates_) {
    (void)id;
    if (isolate->isStarted() && !isolate->isMachineDriven() && !isolate->isDone()) {
      isolate->requestCancel();
      pending = true;
    }
  }
  return pending;
}

void IsolateRegistry::refundIndependentStepShares() {
  std::lock_guard<std::mutex> lock(mu_);
  for (const auto& entry : isolates_)
    entry.second->refundStepShare();
}

std::shared_ptr<Isolate> IsolateRegistry::get(IsolateId id) const {
  std::lock_guard<std::mutex> lock(mu_);
  const auto it = isolates_.find(id);
  return it == isolates_.end() ? nullptr : it->second;
}

bool IsolateRegistry::publishPort(PortId port) {
  if (!isValidPortId(port))
    return false;

  std::lock_guard<std::mutex> lock(mu_);
  const auto owner = isolates_.find(portIsolate(port));
  if (owner == isolates_.end())
    return false;

  const auto [route, inserted] = routes_.emplace(port, owner->first);
  return inserted || route->second == owner->first;
}

bool IsolateRegistry::unpublishPort(PortId port) {
  std::lock_guard<std::mutex> lock(mu_);
  return routes_.erase(port) != 0;
}

size_t IsolateRegistry::unpublishPortsLocked(IsolateId owner) {
  size_t count = 0;
  for (auto route = routes_.begin(); route != routes_.end();) {
    if (portIsolate(route->first) == owner) {
      route = routes_.erase(route);
      ++count;
    } else {
      ++route;
    }
  }
  return count;
}

size_t IsolateRegistry::unpublishPorts(IsolateId owner) {
  std::lock_guard<std::mutex> lock(mu_);
  return unpublishPortsLocked(owner);
}

bool IsolateRegistry::isPortPublished(PortId port) const {
  std::lock_guard<std::mutex> lock(mu_);
  return routes_.contains(port);
}

void IsolateRegistry::endCleanupRequests() {
  cleanupRequestsEnded_.store(true, std::memory_order_release);
  notifySchedulers();
}

void IsolateRegistry::notifySchedulers() {
  std::vector<std::shared_ptr<Isolate>> snapshot;
  {
    std::lock_guard<std::mutex> lock(mu_);
    snapshot.reserve(isolates_.size());
    for (const auto& [id, isolate] : isolates_) {
      (void)id;
      snapshot.push_back(isolate);
    }
  }
  for (const auto& isolate : snapshot)
    isolate->schedulerSignal().notify();
}

bool IsolateRegistry::post(Message msg) {
  std::lock_guard<std::mutex> lock(mu_);
  const auto route = routes_.find(msg.dest);
  if (route == routes_.end())
    return false;
  const auto isolate = isolates_.find(route->second);
  if (isolate == isolates_.end())
    return false;

  // Keep route lookup and enqueue in one critical section so that a
  // successful unpublish is a hard boundary: no later post can slip through
  // using a stale route reference.
  return isolate->second->post(std::move(msg));
}

void IsolateRegistry::remove(IsolateId id) {
  std::shared_ptr<Isolate> removed;
  {
    std::lock_guard<std::mutex> lock(mu_);
    const auto isolate = isolates_.find(id);
    if (isolate == isolates_.end())
      return;
    removed = std::move(isolate->second);
    isolates_.erase(isolate);
    unpublishPortsLocked(id);
  }

  removed->deactivatePorts();
  removed->refundStepShare();
  // `removed` is destroyed here, after mu_ is released. If this is the last
  // owner, Isolate::~Isolate may join its OS thread without blocking registry
  // operations.
}

size_t IsolateRegistry::size() const {
  std::lock_guard<std::mutex> lock(mu_);
  return isolates_.size();
}

bool IsolateRegistry::exists(IsolateId id) const {
  std::lock_guard<std::mutex> lock(mu_);
  return isolates_.contains(id);
}

void IsolateRegistry::clear() {
  shutdown();
  std::lock_guard<std::mutex> lock(mu_);
  // Native fixtures reuse a local/global registry between cases. IDs remain
  // monotonic so a stale public handle can never regain authority.
  shuttingDown_ = false;
  cleanupRequestsEnded_.store(false, std::memory_order_release);
}

// spec: VM-MACH-005(3), VM-MACH-005(4)
void IsolateRegistry::shutdown() {
  std::lock_guard<std::mutex> shutdownLock(shutdownMu_);
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (shuttingDown_ && isolates_.empty())
      return;
    shuttingDown_ = true;
    for (const auto& [id, isolate] : isolates_) {
      (void)id;
      shutdownTargets_.push_back(isolate);
    }
    routes_.clear();
  }

  for (const auto& isolate : shutdownTargets_) {
    isolate->deactivatePorts();
    if (isolate->isStarted())
      isolate->requestCancel();
  }
  for (const auto& isolate : shutdownTargets_) {
    // Destroying a suspended machine (for example at its instruction limit)
    // must release a deferred child without dispatching another instruction.
    // No worker exists to publish completion for that child.
    if (isolate->isMachineDriven() && !isolate->isDone())
      isolate->endMachineDrive();
    if (isolate->isStarted())
      isolate->join();
  }

  {
    std::lock_guard<std::mutex> lock(mu_);
    isolates_.clear();
    routes_.clear();
  }
  // Release the last references outside mu_, after workers have stopped
  // using the execution-owned program and runtime.
  shutdownTargets_.clear();
}

bool IsolateRegistry::isShuttingDown() const {
  std::lock_guard<std::mutex> lock(mu_);
  return shuttingDown_;
}

// Global registry instance
IsolateRegistry& globalIsolateRegistry() {
  static IsolateRegistry instance;
  return instance;
}

}  // namespace caldril::vm
