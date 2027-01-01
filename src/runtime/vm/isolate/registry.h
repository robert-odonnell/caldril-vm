// Isolate Registry - Header
//
// Execution-scoped thread-safe registry for managing isolates and routing
// messages. Production VM executions own one registry; the global accessor is
// retained only for narrow native fixtures.
//
// Thread Safety:
// - All methods are thread-safe (protected by mutex)
// - Isolate heaps are never accessed through the registry

#pragma once
#include "isolate.h"
#include "isolate_types.h"
#include "runtime/vm/vm_config.h"
#include <memory>
#include <mutex>
#include <unordered_map>

namespace caldril::vm {

// IsolateRegistry: Global registry for isolate management and message routing
//
// Responsibilities:
// - Create and track isolates by ID
// - Route messages to destination isolates
// - Clean up isolates after join
//
// This is a singleton-style class but can also be instantiated for testing.
class IsolateRegistry {
public:
  IsolateRegistry() = default;
  explicit IsolateRegistry(std::shared_ptr<metering::ExecutionShare> rootStepShare,
                           TrapStream trapStream = {})
      : rootStepShare_(std::move(rootStepShare)), trapStream_(trapStream) {}
  ~IsolateRegistry();

  const auto& rootStepShare() const { return rootStepShare_; }
  const auto& trapStream() const { return trapStream_; }

  // Non-copyable, non-movable
  IsolateRegistry(const IsolateRegistry&) = delete;
  IsolateRegistry& operator=(const IsolateRegistry&) = delete;
  IsolateRegistry(IsolateRegistry&&) = delete;
  IsolateRegistry& operator=(IsolateRegistry&&) = delete;
  
  // Create a new isolate and register it. Returns the new isolate's ID.
  // Creation is rejected once execution shutdown begins.
  IsolateId createIsolate();

  // Register and start a worker as one operation with respect to shutdown.
  // Holding the registry lock through native thread publication guarantees
  // that shutdown either rejects the spawn or includes the started worker in
  // its supervision snapshot.
  IsolateId createStartedIsolate(
      const IsolateConfig& config,
      ByteVec args,
      PortId controlPort = kInvalidPortId);

  // Create a suspended isolate, route one VM-owned bootstrap message through
  // its private port, then start its hydration thread.
  IsolateId createBootstrapIsolate(
      const IsolateConfig& config,
      ByteVec bootstrap, bool prepareInSpawner = false);
  
  // Get an isolate by ID (returns nullptr if not found)
  std::shared_ptr<Isolate> get(IsolateId id) const;

  // Publish exactly one port route. Publication succeeds only when the port
  // has a lossless public handle representation and its owner is registered.
  // Re-publishing an already-published route is idempotent for that owner.
  bool publishPort(PortId port);

  // Stop routing to one exact port, or to every port owned by an isolate.
  bool unpublishPort(PortId port);
  size_t unpublishPorts(IsolateId owner);

  bool isPortPublished(PortId port) const;

  // Wake every scheduler in this execution scope. Isolate handles may be
  // passed between isolates, so completion cannot target only the spawner.
  void notifySchedulers();

  // A host's further shutdown request: in every isolate of this execution, once
  // it is cancelled, the host requests its cleanup made or makes end cancelled.
  // spec: HOST-NATIVE-004(2)
  void endCleanupRequests();
  bool cleanupRequestsEnded() const { return cleanupRequestsEnded_.load(std::memory_order_acquire); }
  
  // Route a message to its destination isolate
  // Returns true if message was delivered, false if destination not found
  bool post(Message msg);
  
  // Remove an isolate from the registry
  // Call this after join() to clean up
  void remove(IsolateId id);
  
  // Every isolate whose drive belongs to the machine rather than to a context
  // of its own (HOST-WASM-STEP). The snapshot is taken under the registry
  // lock and handed back by value, so driving one cannot deadlock against a
  // spawn from another.
  std::vector<std::shared_ptr<Isolate>> machineDriven() const;
  bool cancelIndependent();
  void refundIndependentStepShares();

  // Get number of registered isolates
  size_t size() const;
  
  // Check if an isolate exists
  bool exists(IsolateId id) const;
  
  // Clear all isolates (for testing/shutdown)
  // Isolate destruction (and therefore any thread join) occurs after the
  // registry mutex has been released.
  void clear();

  // End an execution scope. No new isolates can be created after this call
  // starts. Every running isolate is cooperatively cancelled, joined, and
  // removed before the call returns, so borrowed program/runtime state cannot
  // outlive its owning exec or VmSession.
  void shutdown();

  bool isShuttingDown() const;

private:
  using IsolateMap =
      std::unordered_map<IsolateId, std::shared_ptr<Isolate>>;
  using RouteMap = std::unordered_map<PortId, IsolateId>;

  size_t unpublishPortsLocked(IsolateId owner);
  void reserveShutdownSlot();

  std::atomic<bool> cleanupRequestsEnded_{false};
  std::mutex shutdownMu_;
  mutable std::mutex mu_;
  IsolateId nextId_ = 0;
  IsolateMap isolates_;
  RouteMap routes_;
  std::vector<std::shared_ptr<Isolate>> shutdownTargets_;
  bool shuttingDown_ = false;
  std::shared_ptr<metering::ExecutionShare> rootStepShare_;
  TrapStream trapStream_;
};

// Global registry instance (optional - can also use local instances)
// Defined in registry.cpp
IsolateRegistry& globalIsolateRegistry();

}  // namespace caldril::vm
