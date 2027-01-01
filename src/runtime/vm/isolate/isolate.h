// Isolate Runtime - Header
//
// An Isolate is a fully independent VM instance running on its own OS thread.
// Each isolate has its own heap/GC, fibers, scheduler, and module state.
// The only way isolates communicate is via message passing through ports.
//
// Key Invariants:
// - No shared heap between isolates
// - Messages are bytes only (no heap pointers)
// - Each isolate owns its scheduler (fibers are cooperative within isolate)
// - Communication is explicit via Ports

#pragma once
#include "authority_table.h"
#include "budget.h"
#include "inbound_queue.h"
#include "isolate_types.h"
#include "port.h"
#include "runtime/vm/work_meter.h"
#include "runtime/vm/preparation_work.h"
#include "runtime/vm/random.h"
#include "runtime/vm/scheduler_signal.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <optional>
#include <array>
#include <vector>
#include <unordered_map>

namespace caldril::vm {

struct IsolateExecution;
struct VmExecResult;
class IExecutionContexts;
enum class VmStepKind : uint8_t;

// Forward declarations - will be needed for full integration
class IMemoryManager;
class IsolateRegistry;
struct VmHost;
struct NativeDirectory;
struct NativeCallSequence;
struct LoadedProgram;
struct ModuleImage;
struct VmFunction;
class ServiceDirectory;

// IsolateConfig: Configuration for creating an isolate
struct IsolateConfig {
  // Shared module image(s) - read-only, shared across all isolates
  const LoadedProgram* program = nullptr;
  
  // Entry function info
  uint16_t entryModuleIdx = 0;
  uint32_t entryFuncId = 0;
  
  // Execution-scoped registry shared by the root scheduler and every child.
  // Keeping it alive in the worker prevents nested isolate/port operations
  // from observing a destroyed supervisor during orderly shutdown.
  std::shared_ptr<IsolateRegistry> isolates;

  // The world services a child reaches, shared with its spawner. The config
  // owns this reference: a child may prepare after the spawning execution
  // (and the VmHost it ran with) has been destroyed, for example when the
  // spawner is cancelled while the spawn is still pending.
  std::shared_ptr<ServiceDirectory> services;

  // Ambient world authority for the isolate, validated by the spawner against
  // its own grants (VM-CAP-003). Empty means computation-only.
  std::vector<ServiceGrant> grants;

  // The directory is shared and frozen for the drive. Only these validated
  // grants give this child authority to invoke a binding in it.
  std::shared_ptr<const NativeDirectory> natives;
  const void* nativeMachine = nullptr;
  NativeCallSequence* nativeCalls = nullptr;
  NativeGrants nativeGrants;

  // spec: TS-TEXT-009. What fixes the isolate's random numbers; none when the
  // host gave the run no seed.
  std::optional<uint64_t> randomSeed;

  // The isolate's budget node. For a spawned child, its parent node has
  // already been charged one isolate, which the child returns at exit.
  std::shared_ptr<Budget> budget;
  std::shared_ptr<const metering::UnitAllowance> unitAllowance;
  bool ownsUnitAllowance = false;

  // Where this isolate runs. A stepped machine supplies a time-sliced
  // context provider by default. Null uses the standalone default, a thread
  // per isolate where the platform supports threads.
  std::shared_ptr<IExecutionContexts> contexts;

  IsolateId spawner = kInvalidIsolateId;
};

// Module state (VM-ISO-009):
// this isolate's state object of each module that carries MODULE_INIT, by
// module index, 0 until its initializer publishes it; and where this
// isolate's run of the program's initializers has got to.
struct ModuleStateTable {
  std::vector<int32_t> states;
  // The next entry to run of LoadedProgram::initializationOrder, and of entryRuns after them.
  std::size_t nextInitializer = 0;
  // The module whose initializer is running, or -1.
  int32_t activeModule = -1;
};

// Isolate: A fully independent VM instance on its own OS thread
//
// Lifecycle:
// 1. Create with IsolateId
// 2. Call start() to spawn the OS thread
// 3. Post messages via post()
// 4. Call join() to wait for completion
// 5. Access exit() for results
//
// Thread Safety:
// - post() is thread-safe (routes to inbound queue)
// - All other methods should only be called from the creating thread
//   or after join() completes
class Isolate {
public:
  // Construct with unique ID
  explicit Isolate(IsolateId id);
  
  // Non-copyable, non-movable (owns thread and mutexes)
  Isolate(const Isolate&) = delete;
  Isolate& operator=(const Isolate&) = delete;
  Isolate(Isolate&&) = delete;
  Isolate& operator=(Isolate&&) = delete;
  
  ~Isolate();
  
  // Get the isolate's unique ID
  IsolateId id() const { return id_; }
  
  // Get the inbound message queue (for routing from other isolates)
  InboundQueue& inbound() { return inbound_; }

  SchedulerSignal& schedulerSignal() { return *schedulerSignalValue; }
  std::shared_ptr<SchedulerSignal> schedulerSignalHandle() const {
    return schedulerSignalValue;
  }
  
  // Drain inbound queue into the provided vector (for external processing)
  void drainInbound(std::vector<Message>& out) { inbound_.drain(out); }
  
  // Get the port table (only valid from isolate thread)
  PortTable& ports() { return ports_; }
  const PortTable& ports() const { return ports_; }
  
  // The capability bindings held by this isolate (only valid from isolate thread).
  AuthorityTable& authority() { return authority_; }

  // Accessed only by this isolate's cooperative scheduler.
  void appendModuleStateRoots(std::vector<int32_t>& roots) const {
    PreparationWork::debit(moduleStateValues.states.size());
    // Published module states are roots for the isolate's lifetime
    // (VM-ISO-009).
    for (const auto state : moduleStateValues.states)
      if (state > 0) roots.push_back(state);
  }

  // Accessed only by this isolate's cooperative scheduler.
  ModuleStateTable& moduleStates() { return moduleStateValues; }
  const ModuleStateTable& moduleStates() const { return moduleStateValues; }


  // Bind the isolate's ambient grants and budget before it runs (owner
  // thread, or before start). Returns false when the authority table cannot
  // hold the grants.
  bool bindAuthority(const std::vector<ServiceGrant>& grants,
                     std::shared_ptr<Budget> budget);

  // Rights of the ambient grant for a service; zero when it was not granted.
  uint32_t ambientRights(ServiceKind service) const {
    const auto* entry = authority_.resolve(ambientCapability(service));
    return entry ? entry->rights : 0;
  }

  // The capability value of the ambient grant for a service; zero when it was
  // not granted.
  int32_t ambientCapability(ServiceKind service) const {
    const auto kind = static_cast<uint8_t>(service);
    if (kind <= kLastReservedServiceKind)
      return reserved_[kind];
    // Unsigned subtraction also puts kinds below the range out of bounds.
    const auto offset = static_cast<std::size_t>(kind) - firstHostKind_;
    return offset < hostHandles_.size() ? hostHandles_[offset] : 0;
  }

  // True when the ambient grant for service carries every right in rights.
  bool holdsGrant(ServiceKind service, uint32_t rights) const {
    return rights != 0 && (ambientRights(service) & rights) == rights;
  }

  // spec: TS-TEXT-009. This isolate's random numbers; null when the host gave
  // the run no seed (only from the isolate's own thread, or before start).
  RandomNumbers* random() { return random_ ? &*random_ : nullptr; }
  void seedRandom(std::optional<uint64_t> seed) {
    random_.reset();
    if (seed) random_.emplace(*seed);
  }

  // The isolate's budget node; null only before bindAuthority.
  const std::shared_ptr<Budget>& budget() const { return budget_; }

  // Charge or release this isolate's own use of a budgeted resource. What is
  // still held when the isolate exits is released then.
  bool chargeBudget(BudgetResource resource, uint32_t amount);
  void releaseBudget(BudgetResource resource, uint32_t amount);

  // Create a new port owned by this isolate (only call from isolate thread).
  // The route is published separately from the owner-only PortTable so sender
  // threads never inspect isolate heap state. A nonzero capacity bounds the
  // messages accepted but not yet received; zero is reserved for VM-private
  // bootstrap and control ports.
  PortId createPort(uint32_t capacity = 0);

  // Create a bounded mailbox route whose capacity is charged to the queue
  // budget until the port is destroyed. Sets budgetExhausted and returns
  // kInvalidPortId when the budget cannot hold the capacity.
  PortId createMailboxPort(uint32_t capacity, bool& budgetExhausted);
  void destroyPort(PortId port);

  // Remove the next received message from an owned port and release its
  // queue slot (only call from isolate thread).
  std::optional<Message> takeMessage(PortId port);
  
  // Post a message to this isolate's inbound queue (thread-safe). Returns
  // false when the destination port is not currently accepting messages.
  bool post(Message msg);

  // Stop accepting new routed messages. The registry calls this before an
  // isolate is unpublished so a sender holding a shared reference cannot
  // enqueue into a completed execution.
  void deactivatePorts();

  // Drain and deliver inbound messages. Only the owning isolate/scheduler
  // thread may call this method because it mutates PortTable state.
  size_t processInbound();
  
  // Start the isolate on a new OS thread
  // entryFuncId: The function to run (signature: fn(Bytes) -> Bytes)
  // args: Arguments passed to entry function as bytes
  // controlPort: Optional port for control messages (cancel, etc.)
  void start(const IsolateConfig& config, ByteVec args, PortId controlPort = kInvalidPortId);

  // Start from a closure bootstrap message already queued on bootstrapPort.
  // The child publishes readiness only after that message has been decoded
  // into its own heap and its initial closure frame is complete.
  void startBootstrap(const IsolateConfig& config, PortId bootstrapPort,
                      bool prepareInSpawner = false);
  
  // Wait for the isolate thread to complete
  void join();

  // --- Machine-driven isolates (HOST-WASM-STEP) ---
  //
  // An isolate the host gave no context of its own is advanced by the
  // machine's drive instead. These three are the same prepare/drive/publish
  // an independent context runs, taken one slice at a time.

  // Whether this isolate's drive belongs to the machine.
  bool isMachineDriven() const { return machineDriven_; }

  // The provider that answered for this isolate. A child inherits it, so one
  // host answer governs a whole execution rather than only its root.
  const std::shared_ptr<const metering::UnitAllowance>& unitAllowance() const {
    return unitAllowance_;
  }
  const metering::UnitAllowance* exhaustedAllowance() const {
    return unitAllowance_ ? unitAllowance_->exhausted() : nullptr;
  }

  metering::ExecutionShare* stepShare() const { return stepShare_.get(); }
  void setStepShare(std::shared_ptr<metering::ExecutionShare> share) {
    stepShare_ = std::move(share);
  }
  IsolateId spawner() const { return spawner_; }
  void refundStepShare();

  const std::shared_ptr<IExecutionContexts>& executionContexts() const {
    return contexts_;
  }
  void setExecutionContexts(std::shared_ptr<IExecutionContexts> contexts) {
    contexts_ = std::move(contexts);
  }

  // Build this isolate's execution state and run it up to its first
  // instruction. False means it already published why it could not start.
  bool beginMachineDrive();

  // Advance until `budget` units are charged (HOST-STEP-002). `used` reports
  // the units charged, which can pass the budget by the last instruction's work.
  VmStepKind driveSlice(uint64_t budget, uint64_t& used);

  // Publish the outcome and release what the isolate held.
  void endMachineDrive(uint64_t* used = nullptr);

  // Whether beginMachineDrive has run.
  bool machineDriveStarted() const { return driveStarted_; }
  
  // Check whether the immutable exit payload has been published. Fiber-side
  // join reads that payload but never calls the blocking native join; execution
  // supervision reclaims the already-completing thread at scope teardown.
  bool isDone() const {
    return resultPublished_.load(std::memory_order_acquire);
  }

  bool isStarted() const {
    return started_.load(std::memory_order_acquire);
  }

  bool isReady() const {
    return readyPublished.load(std::memory_order_acquire);
  }
  
  // Get the exit status (only valid after isDone() returns true)
  const IsolateExit& exit() const { return exit_; }
  
  // Request cooperative cancellation
  void requestCancel();
  
  // Check if cancellation was requested
  bool isCancelRequested() const { return cancelRequested_.load(std::memory_order_acquire); }

private:
  // IsolateExecution is this class's own body, moved off the thread's
  // stack so a drive can be interrupted and resumed. It reaches what the
  // thread body reached.
  friend struct IsolateExecution;
  struct Startup;

  void startThread(
      const IsolateConfig& config,
      ByteVec args,
      PortId controlPort,
      PortId bootstrapPort, bool prepareInSpawner = false);

  // One isolate's whole execution, as an independent context runs it.
  bool prepareExecution(Startup& startup);
  void publishBootstrapReady(const Startup& startup);
  void runWholeExecution(Startup& startup);
  void threadMain(Startup& startup);

  // The event loop that runs fibers and processes messages
  void runLoop();
  
  // Deliver a message to its destination port
  void deliver(Message msg);
  
  // Handle a control message (cancel, shutdown, etc.)
  void handleControlMessage(const Message& msg);

  void endExecutionRequests();
  void finishThread(const std::shared_ptr<IsolateRegistry>& isolates);

  // Drive this isolate's scheduler until its execution ends.
  VmExecResult driveToCompletion();

  // Return everything this isolate holds against its budget, including the
  // isolate charge its spawner made on the parent node.
  void releaseHeldBudget();

private:
  ModuleStateTable moduleStateValues;
  std::optional<RandomNumbers> random_;
  IsolateId id_;
  InboundQueue inbound_;
  std::shared_ptr<SchedulerSignal> schedulerSignalValue =
      std::make_shared<SchedulerSignal>();
  PortTable ports_;
  
  // The execution state this isolate drives, built by threadMain. It
  // outlives any one drive so that a host without threads can advance it
  // in slices (HOST-WASM-STEP).
  std::unique_ptr<IsolateExecution> execution_;

  // The provider that answered for this isolate, and whether it kept the
  // drive for the machine rather than giving the isolate a context.
  std::shared_ptr<IExecutionContexts> contexts_;
  bool reclaimContext_ = false;
  std::shared_ptr<metering::ExecutionShare> stepShare_;
  std::shared_ptr<const metering::UnitAllowance> unitAllowance_;
  bool ownsUnitAllowance_ = false;
  IsolateId spawner_ = kInvalidIsolateId;
  bool machineDriven_ = false;

  // What startThread was given, kept only when the drive is the machine's:
  // an independent context carries this in its own call instead.
  std::shared_ptr<Startup> startup_;
  std::atomic<bool> started_{false};
  std::atomic<bool> cancelRequested_{false};
  std::atomic<bool> resultPublished_{false};
  bool driveStarted_ = false;
  std::atomic<bool> readyPublished{false};

  mutable std::mutex completionMu_;
  std::condition_variable completionCv_;
  bool threadExited_ = false;
  std::mutex joinMu_;
  bool joined_ = false;
  
  IsolateExit exit_;
  PortId controlPort_ = kInvalidPortId;

  AuthorityTable authority_;
  // VM-CAP-001(4), VM-CAP-002(1). Index handles only. Rights are always
  // resolved in this isolate's authority table, including after a rebind.
  std::array<int32_t, kLastReservedServiceKind + 1> reserved_{};
  // Host slots span only the granted range. A gap holds the invalid handle.
  std::size_t firstHostKind_ = 0;
  std::vector<int32_t> hostHandles_;
  std::shared_ptr<Budget> budget_;
  std::array<uint64_t, kBudgetResourceCount> heldBudget_{};

  // Routing metadata is deliberately separate from ports_. Sender threads
  // may consult this map, but only the owning scheduler touches PortTable.
  // depth counts messages accepted and not yet taken, so a bounded endpoint
  // rejects instead of growing without limit.
  struct RouteSlot {
    uint32_t capacity = 0;  // 0 = unbounded (VM-private ports only)
    uint32_t depth = 0;
    bool charged = false;   // capacity is held against the queue budget
  };
  std::mutex routeMu_;
  std::unordered_map<PortId, RouteSlot> openRoutes_;
  bool acceptsPosts_ = true;
};

}  // namespace caldril::vm
