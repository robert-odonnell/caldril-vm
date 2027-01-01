// VM Fibers - Cooperative Multitasking
//
// This file defines the fiber system for the Caldril VM. Fibers are lightweight
// coroutines that provide cooperative multitasking. Each fiber has its own
// call stack and can be independently scheduled, blocked, or cancelled.
//
// Key concepts:
// - Fiber: A lightweight coroutine with its own call stack
// - Fiber scheduler: Manages which fibers run and when
// - Cancellation: Fibers can be cancelled by other fibers
// - Joining: Fibers can wait for other fibers to complete

#pragma once

#include "runtime/vm/cell_stack.h"
#include "runtime/vm/ready_queue.h"
#include "runtime/vm/work_meter.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <algorithm>
#include <map>
#include <ranges>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "common/base/trap_code.h"
#include "common/source/source_manager.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/memory/memory_manager.h"
#include "runtime/vm/memory/root_set.h"
#include "runtime/vm/isolate/isolate_types.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_cell.h"
#include "runtime/vm/services/world_service.h"
#include "runtime/vm/vm_config.h"
#include "runtime/vm/vm_step.h"

namespace caldril::vm {

// Forward declarations
class IMemoryManager;
class Isolate;
class IsolateRegistry;
class ServiceCallState;
struct VmHost;
//struct LoadedProgram;
class FiberTable;
struct Fiber;
enum class IntrinsicId : uint16_t;

// Deliver queued messages and wake port waiters for one isolate. This is
// exposed for debugger-driven sessions, which may be stepped while blocked.
size_t pumpIsolateMessages(
  Isolate& isolate,
  FiberTable& fibers,
  ReadyQueue& runQueue
);

// End the world-service request a fiber waits on: the service is told, a late
// completion is discarded, and the isolate's in-flight budget unit returns.
void endServiceCall(Isolate& isolate, Fiber& fiber);

// Forward declaration from vm_unwind.h
struct UnwindContext;

enum class VmExceptionKind : uint8_t {
  Throw,
  IsolateCancellation,
};

// VmException: Exception information for throw/rethrow
//
// Carries the exception payload and metadata through the
// exception handling system.
struct VmException {
  VmExceptionKind kind{VmExceptionKind::Throw};
  bool raisedInAnotherFiber = false; // Frame IDs are local to a fiber.
  // The runtime code (VM-TRAP-014): a catalogue ordinal, or a
  // program code's runtime id (kFirstProgramRuntimeCode and up).
  uint32_t code = 0;
  // The payload: a root-owned heap reference, or 0 when the throw carried
  // none (VM-TRAP-012(1)). A traced root wherever the exception is held.
  VmCell payload = 0;
  uint32_t throwPc = 0;           // Where the exception was thrown
  uint16_t throwModule = 0;       // Module where exception was thrown
  uint16_t throwFuncId = 0;       // Function where exception was thrown
  uint64_t throwFrameId = 0;      // The raising frame (VM-TRAP-008(4))
  SourceSpan throwSpan{};         // Source location of throw
  // Catch records and fault deliveries share the immutable attached text (VM-TRAP-012).
  std::shared_ptr<const std::string> message;
  std::shared_ptr<const VmAsyncTrapStack> asyncStack;
  std::optional<uint32_t> joined; // CONTRACT-HOST-015(4)
};

// Forward declaration from vm_exec_internal.h
struct CallFrame;

// FiberStop: Reasons why a fiber stopped executing
//
// This enum indicates why a fiber returned from runFiber()
enum class FiberStop : uint8_t {
  Yielded,   // Fiber yielded control voluntarily
  Turn,      // Fiber gave the ready jobs their turn (VM-FIBER-005(6))
  Handoff,   // Fiber handed its turn to a fiber it spawned (VM-FIBER-006(6))
  Stepped,   // Fiber stopped after a single step (debugger)
  Blocked,   // Fiber is blocked (waiting for I/O, join, etc.)
  Finished,  // Fiber completed normally (returned)
  Faulted,   // Fiber encountered an unhandled exception
  Cancelled, // Isolate cancellation completed its cleanup unwind
  Trapped,   // Fiber trapped (runtime error or assertion)
};

// FiberStatus: Current scheduling status of a fiber
//
// This determines whether the fiber is in the run queue
enum class FiberStatus : uint8_t {
  Runnable,  // Fiber is ready to run (in run queue)
  Blocked,   // Fiber is blocked (not in run queue)
  Finished,  // Fiber has completed (will never run again)
  Faulted    // Fiber has faulted (will never run again)
};

enum class FiberWaitKind : uint8_t {
  None,
  Timer,
  Join,
  Reaction,
  PendingCompletion,
  IsolateJoin,
  IsolateReady,
  Port,
  Service,
  Started,  // the caller of a fiber that waits outside an await (VM-FIBER-006(6))
};

// Fiber: A lightweight coroutine with its own call stack
//
// Each fiber represents an independent thread of execution with:
// - Its own call stack (vector of CallFrames)
// - Its own exception state (pending, fault, joinFault)
// - Its own result value and join waiters
struct ParkedServiceRequest {};
struct PortReceiveCompletion { PortId port; };
struct IsolateJoinCompletion { IsolateId child; bool outcome; };
struct IsolateReadyCompletion {};

struct ParkedOperation {
  uint32_t pc;
  std::variant<ParkedServiceRequest, PortReceiveCompletion, IsolateJoinCompletion,
               IsolateReadyCompletion> action;
};

// spec: VM-FIBER-005(7). The task holds its outcome independently
// of the worker. A successful task keeps its value in the typed field.
struct TaskState {
  int32_t id = -1;
  uint32_t seal = 0;
  bool settled = false;
  std::unique_ptr<VmException> fault;
  std::shared_ptr<const VmExecResult> report;
};

struct Fiber {
  int32_t id = 0;                          // Unique fiber ID
  int32_t taskHandle = 0;
  std::shared_ptr<TaskState> task;
  std::shared_ptr<TaskState> reactionTask;
  std::shared_ptr<TaskState> joinedTask;
  FiberStatus status{FiberStatus::Runnable}; // Current scheduling status
  // What the frames charge. Declared before them, so it outlives them.
  std::shared_ptr<AllocationBudget> frameBudget;
  // The frames' registers and locals. Declared before them too.
  CellStack cells;
  std::vector<CallFrame> stack;             // Call stack for this fiber
  std::vector<std::pair<int32_t, uint64_t>> nativeAncestors; // Spawn-time invocation ancestry, copied values only.
  uint64_t nextFrameId = 1;                  // Non-reused stack-frame generation
  std::optional<VmException> pending;      // Exception being handled
  std::optional<VmException> fault;        // Unhandled exception (faulted state)
  std::optional<VmException> joinFault;    // Exception from joined fiber (if any)
  // A task fault (VM-FIBER-011): the report the unwinder built
  // when this fiber faulted, kept once its stack is gone (text and frames, no
  // heap references), and whether a join has delivered it yet. joinFaultFiber
  // names the fiber whose fault this fiber's joinFault holds.
  // VM-FIBER-006(5). Forwarding shares the immutable report, including a large
  // attached message. Each later await constructs its own delivery at the join site.
  std::shared_ptr<const VmExecResult> faultReport;
  bool faultObserved = false;
  int32_t joinFaultFiber = -1;
  // A message @trap_set_message attached to the next throw (VM-TRAP-012).
  std::optional<std::string> pendingThrowMessage;
  // A payload @trap_set_payload attached to the next throw, root-owned and
  // traced (VM-TRAP-012(2)); 0 when none.
  VmCell pendingThrowPayload = 0;
  // The trapped child an outcome attached to the next throw (VM-ISO-006(4)).
  std::optional<uint32_t> pendingThrowJoined;
  std::optional<ParkedOperation> parkedOperation;
  uint32_t blockedPc = 0;                   // Source of a parked operation, a join fault or a handoff
  // VM-FIBER-006(5). Only the registered reaction can consume this association.
  int32_t reactionSource = -1;
  // VM-FIBER-006(6). The spawner that may still hand its turn to this fiber, or
  // -1 once this fiber has run, has been started, or was never startable.
  int32_t startableBy = -1;
  // VM-DIAG-007(4). The caller waiting behind this fiber on that handoff, or -1
  // once this fiber has given the caller its turn back.
  int32_t startedBy = -1;
  int32_t waitOwnerFiber = -1;
  int32_t result = 0;                       // Return value (when finished)
  bool resultIsRef = false; // Typed top-level return retained after frame teardown.
  VmCell resultCell = 0;                    // The whole return cell
  std::vector<int32_t> joinWaiters;        // Fibers waiting for this fiber to finish
  int32_t cancelId = 0;                     // ID of cancellation (0 = none)
  bool cancelled = false;                   // Whether cancellation was requested
  bool isolateCancelPending = false;        // External isolate stop requested
  // One instruction of immunity from the breakpoint this fiber stands on, so
  // resuming from a breakpoint stop makes progress instead of stopping again.
  bool debugSkipBreakpoint = false;
  bool isolateCancelUnwinding = false;      // Internal cleanup unwind was injected
  FiberWaitKind waitKind{FiberWaitKind::None};
  // VM-FIBER-013. Parked without giving up the turn: no other fiber of the
  // isolate runs until this one's host operation ends.
  bool holdsTurn = false;
  std::chrono::steady_clock::time_point wakeDeadline{};
  uint64_t waitGeneration = 0;
  uint32_t blockedOnIsolate = 0;
  uint32_t pendingIsolateSpawn = 0;
  // VM-FIBER-006(4): a nonzero seal identifies a deferred task across its lifetime.
  uint32_t settlementSeal = 0;
  bool settlementClaimed = false;
  bool budgetCharged = false;  // holds one unit of the live-fiber budget
  // The live world-service request this fiber waits on, its deadline, and
  // an outcome recorded when the VM ended it while the fiber was parked.
  std::shared_ptr<ServiceCallState> serviceCall;
  std::optional<std::chrono::steady_clock::time_point> serviceDeadline;
  std::optional<ServiceOutcome> serviceEnded;
  
  // Port blocking
  PortId blockedOnPort = kInvalidPortId; // Owned mailbox route this fiber is waiting on
  PortId reservedPortMessage = kInvalidPortId; // Reserved inbox slot until recv replays
  std::vector<int32_t> receivedCaps; // Minted from the last received message until taken
  
  // Arena/Store tracking

  // Every raise path other than THROW discards what @trap_set_message,
  // @trap_set_payload and an outcome left pending (VM-TRAP-012(2)), so none
  // attaches to an unrelated later throw; @trap_raise alone takes the message as its reason.
  void discardPendingThrow() {
    pendingThrowMessage.reset();
    pendingThrowPayload = 0;
    pendingThrowJoined.reset();
  }

  // spec: VM-GC-009(2)
  uint64_t ensureFrameId(uint64_t& frameId) {
    if (frameId != 0)
      return frameId;
    if (nextFrameId == 0)
      return 0;
    frameId = nextFrameId++;
    return frameId;
  }
};

// spec: VM-FIBER-012(4). Tickets never repeat. The ordered table
// keeps debugger and cancellation order without retaining empty slots.
class FiberTable {
  friend class MachineImage;
  std::map<std::size_t, std::unique_ptr<Fiber>> workers;
  std::size_t issued = 0;
  std::size_t compactAt = 64;
public:
  std::map<int32_t, std::shared_ptr<const VmExecResult>> unobserved;
  auto live() const { return std::views::values(workers); }
  bool empty() const { return workers.empty(); }
  std::size_t size() const { return issued; }
  std::size_t retained() const { return workers.size(); }
  const std::unique_ptr<Fiber>& operator[](std::size_t id) const {
    static const std::unique_ptr<Fiber> missing;
    auto found = workers.find(id);
    return found == workers.end() ? missing : found->second;
  }
  const auto& front() const { return workers.begin()->second; }
  const auto& emplace_back(std::unique_ptr<Fiber> worker) {
    push_back(std::move(worker));
    return back();
  }
  const std::unique_ptr<Fiber>& back() const { return workers.rbegin()->second; }
  void push_back(std::unique_ptr<Fiber> worker) {
    workers.emplace(issued, std::move(worker));
    ++issued;
  }

  void publish(Fiber& worker) {
    if (!worker.task) return;
    auto& task = *worker.task;
    task.settled = true;
    if (worker.fault) {
      task.fault = std::make_unique<VmException>(*worker.fault);
      task.report = worker.faultReport;
      unobserved.emplace(task.id, task.report);
    }
  }

  void retire(const Fiber& worker) {
    if (worker.task && worker.task->settled)
      workers.erase(static_cast<std::size_t>(worker.id));
  }

  // spec: VM-FIBER-011(8). Delivery removes the reporting root.
  // Keep registration order, including older integer joins.
  void record(std::vector<int32_t>& order, int32_t id) {
    if (order.size() >= compactAt) {
      std::erase_if(order, [&](int32_t old) {
        const auto& worker = (*this)[old];
        return (!worker || worker->faultObserved) && !unobserved.contains(old);
      });
      compactAt = std::max<std::size_t>(64, order.size() * 2);
    }
    order.push_back(id);
  }
};

void wakeJoiners(Fiber& target, bool faulted, FiberTable& fibers,
                 ReadyQueue& runQueue);

// CancelSlot: Cancellation tracking for fibers
//
// Used to track cancellation requests. Each fiber can have
// at most one cancellation pending at a time.
struct CancelSlot {
  bool cancelled = false;  // Whether cancellation was requested
  int32_t fiberId = -1;    // The fiber to cancel
};

// FiberRunResult: Result of running a single fiber
//
// Returned by runFiber() to indicate why the fiber stopped
// and any trap/fault information.
struct FiberRunResult {
  FiberStop stop{FiberStop::Yielded}; // Why the fiber stopped
  VmExecResult trap{};                  // Trap information (if trapped/faulted)

  static FiberRunResult allocationTrap(std::string_view reason,
                                       TrapCode code = TrapCode::BudgetExhausted) {
    FiberRunResult out;
    out.stop = FiberStop::Trapped;
    out.trap.trapped = true;
    out.trap.code = code;
    out.trap.allocationFailure = reason;
    return out;
  }
};

// Persistent scheduler state shared by debugger stepping and full execution.
// In particular, timer registrations and terminal results survive a transition
// from step() to run().
class FiberSchedulerState {
public:
  struct Impl;

  struct Saved {
    bool mainFinished = false;
    int32_t mainResult = 0;
    VmCell mainResultCell = 0;
    std::vector<int32_t> faults;
  };
  bool save(Saved& out) const;
  void restore(Saved saved, const FiberTable& fibers, int32_t holder);
  FiberSchedulerState();
  ~FiberSchedulerState();
  FiberSchedulerState(FiberSchedulerState&&) noexcept;
  FiberSchedulerState& operator=(FiberSchedulerState&&) noexcept;

  FiberSchedulerState(const FiberSchedulerState&) = delete;
  FiberSchedulerState& operator=(const FiberSchedulerState&) = delete;

  // Service the scheduler, then run the next runnable fiber for at most
  // `budget` instruction boundaries: until it yields, blocks,
  // stops, or spends the budget. `out` describes the last boundary the budget
  // allowed, so a budget of one is a single step. `used` receives the
  // boundaries taken, counting the one a fiber stopped on, and `ranFiber` the
  // fiber that ran, or -1 when none was runnable.
  VmStepKind step(
    FiberTable& fibers,
    std::vector<CancelSlot>& cancelSlots,
    ReadyQueue& runQueue,
    const LoadedProgram& program,
    const ModuleImage& entryModule,
    const VmFunction& entryFn,
    IMemoryManager& memory,
    const std::function<RootSetView()>& buildRoots,
    const VmHost& host,
    Isolate& isolate,
    const std::shared_ptr<IsolateRegistry>& isolates,
    VmStepInfo& out,
    uint64_t budget = 1,
    uint64_t* used = nullptr,
    int32_t* ranFiber = nullptr
  );

  // Share the drive between runnable fibers, including a joiner that wakes
  // after a worker stops. A zero-credit poll settles such transitions until
  // the next new instruction, a genuine wait, or the isolate's exit.
  //
  // A dispatch can overdraw the share. Terminal outcomes take precedence
  // over a budget stop (HOST-STEP-002(2)).
  template<class Step>
  VmStepKind driveSlice(uint64_t budget, uint64_t& used, Step stepFiber,
                        uint64_t alreadyCharged = 0) {
    used = alreadyCharged;
    for (;;) {
      uint64_t taken = 0;
      auto kind = stepFiber(used >= budget ? 0 : budget - used, taken);
      used = metering::saturatingAdd(used, taken);
      if (terminalResult() || kind == VmStepKind::Blocked)
        return kind;
      if (budget == 0) {
        if (kind == VmStepKind::Stepped)
          return kind;  // The interpreter stopped before a new instruction.
      } else if (used >= budget) {
        return VmStepKind::Stepped;
      }
    }
  }

  // Run at interpreter speed until a breakpoint names the next boundary, the
  // scheduler has nothing runnable, or the program ends. A breakpoint stop
  // reports Stepped with out.atBreakpoint set and leaves the fiber standing
  // on the named instruction; any other kind ends the drive.
  // spec: VM-DIAG-010(2)
  VmStepKind resume(
    FiberTable& fibers,
    std::vector<CancelSlot>& cancelSlots,
    ReadyQueue& runQueue,
    const LoadedProgram& program,
    const ModuleImage& entryModule,
    const VmFunction& entryFn,
    IMemoryManager& memory,
    const std::function<RootSetView()>& buildRoots,
    const VmHost& host,
    Isolate& isolate,
    const std::shared_ptr<IsolateRegistry>& isolates,
    const VmBreakpoints& breakpoints,
    VmStepInfo& out
  );

  // Milliseconds until the earliest wake this scheduler is waiting on: a
  // fiber's timer or a service deadline. -1 means it waits on neither, so
  // only host work can move it.
  int64_t pendingTimeoutMs(
    const FiberTable& fibers) const;

  // The outcome a stepped drive reached, once one of its steps reported a
  // terminal kind. A drive that is still going has none.
  const VmExecResult* terminalResult() const;

  // Calls `visit` with every fiber a root set has to read, in id order: the
  // others are stopped fibers that hold nothing a collection looks at, so a
  // root set built this way equals one built from the whole table
  // (VM-GC-004(3), VM-FIBER-012(3)).
  void forEachRootedFiber(const FiberTable& fibers,
                          const std::function<void(const Fiber&)>& visit) const;

  // How many fibers the scheduler's index lists, for tests (VM-FIBER-012).
  std::size_t indexedFiberCount() const;

  VmExecResult run(
    FiberTable& fibers,
    std::vector<CancelSlot>& cancelSlots,
    ReadyQueue& runQueue,
    const LoadedProgram& program,
    const ModuleImage& entryModule,
    const VmFunction& entryFn,
    IMemoryManager& memory,
    const std::function<RootSetView()>& buildRoots,
    const VmHost& host,
    Isolate& isolate,
    const std::shared_ptr<IsolateRegistry>& isolates
  );

private:
  std::unique_ptr<Impl> implementation;
};

// Forward declaration from vm_exec_internal.h
struct InterpreterContext;

// runFiber: Execute a fiber's stack until it yields, blocks, finishes, faults, or traps
//
// This is the core execution function for the VM interpreter.
// It interprets bytecode instructions in the context of the given fiber.
//
// Parameters:
//   fiber: The fiber to execute (modified by execution)
//   ctx: Interpreter context with all runtime state
//
// Returns:
//   FiberRunResult indicating what happened and any trap/fault information
FiberRunResult runFiber(Fiber& fiber, InterpreterContext& ctx);

// runFiberScheduler: Execute the fiber scheduling loop
//
// This function implements the cooperative scheduler:
// 1. Pull fibers from the run queue
// 2. Execute each fiber until it yields, blocks, finishes, faults, or traps
// 3. Return the final result when all fibers complete or one traps
//
// Parameters:
//   fibers: All active fibers
//   cancelSlots: Cancellation tracking
//   runQueue: Queue of runnable fiber IDs
//   program: Loaded program with all modules
//   entryModule: Module containing the entry function
//   entryFn: Entry function to start execution with
//   memory: Memory manager for allocations
//   buildRoots: Function to build GC root set
//   runtime: Platform runtime for I/O
//   host: Host callbacks
//   hooks: Optional debug hooks
//
// Returns:
//   VmExecResult with the final result or trap information
VmExecResult runFiberScheduler(
  FiberTable& fibers,
  std::vector<CancelSlot>& cancelSlots,
  ReadyQueue& runQueue,
  const LoadedProgram& program,
  const ModuleImage& entryModule,
  const VmFunction& entryFn,
  IMemoryManager& memory,
  const std::function<RootSetView()>& buildRoots,
  const VmHost& host,
  Isolate& isolate,
  const std::shared_ptr<IsolateRegistry>& isolates
);

} // namespace caldril::vm
