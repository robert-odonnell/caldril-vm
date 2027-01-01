// VM Fiber Scheduling
//
// This file implements the fiber scheduling system for the Caldril VM.
// It manages cooperative multitasking with fibers, including:
// - Fiber state management
// - Wake joiners (fibers waiting on other fibers to complete)
// - The main scheduling loop that runs fibers until completion or trap

#include "runtime/vm/vm_fibers.h"
#include "runtime/vm/fiber_faults.h"
#include "runtime/vm/fiber_wait_index.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/vm_interpreter.h"
#include "runtime/vm/vm_unwind.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <memory>
#include <limits>
#include "runtime/vm/timer_wheel.h"
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "runtime/vm/memory/handles.h"
#include "runtime/vm/memory/memory_manager.h"
#include "runtime/vm/memory/root_set.h"
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/port_ops.h"

namespace caldril::vm {

// wakeJoiners: Wake up fibers that are waiting on a target fiber to complete
// If faulted is true, propagates the fault to all waiting fibers
// If faulted is false, copies the result value to the first register of each waiting fiber
void wakeJoiners(
  Fiber& target,
  bool faulted,
  FiberTable& fibers,
  ReadyQueue& runQueue
) {
  for (const auto waiterId : target.joinWaiters) {
    metering::visitGraphNode();
    if (waiterId < 0 || static_cast<std::size_t>(waiterId) >= fibers.size())
      continue;
    auto* waiter = fibers[static_cast<std::size_t>(waiterId)].get();
    if (!waiter || waiter->status != FiberStatus::Blocked ||
        waiter->waitOwnerFiber != target.id ||
        (waiter->waitKind != FiberWaitKind::Join && waiter->waitKind != FiberWaitKind::Reaction))
      continue;
    // VM-FIBER-006(3): a reaction starts at its entry point and reads the
    // outcome through its own await. Only a suspended join needs delivery.
    if (waiter->waitKind == FiberWaitKind::Join) {
      if (faulted) {
        if (target.fault)
          waiter->joinFault = *target.fault;
        // VM-FIBER-011(1): observation occurs when the waiter delivers the fault.
        waiter->joinFaultFiber = target.id;
        waiter->joinedTask = target.task;
      } else if (!target.task && !waiter->stack.empty() && !waiter->stack.back().regs.empty()) {
        waiter->stack.back().regs[0] = target.result;
      }
    }
    waiter->status = FiberStatus::Runnable;
    waiter->waitKind = FiberWaitKind::None;
    ++waiter->waitGeneration;
    runQueue.addJob(waiter->id);
  }
  target.joinWaiters.clear();
}

namespace {

// A fiber parked on the host or on another isolate is ready again. One that
// held the turn goes first, so a late answer leaves the queue as an answer
// inside the call would (VM-FIBER-013(3)).
void wakeParked(Fiber& fiber, ReadyQueue& runQueue) {
  fiber.status = FiberStatus::Runnable;
  fiber.waitKind = FiberWaitKind::None;
  ++fiber.waitGeneration;
  if (std::exchange(fiber.holdsTurn, false))
    runQueue.addFirst(fiber.id);
  else
    runQueue.addTask(fiber.id);
}

bool serviceWaitOver(const Fiber& fiber, std::chrono::steady_clock::time_point now) {
  return fiber.serviceCall &&
         (fiber.serviceCall->completed() ||
          (fiber.serviceDeadline && now >= *fiber.serviceDeadline));
}

bool isolateWaitOver(const Fiber& fiber, const IsolateRegistry& isolates) {
  const auto isolate = isolates.get(static_cast<IsolateId>(fiber.blockedOnIsolate));
  return !isolate || isolate->isDone() ||
         (fiber.waitKind == FiberWaitKind::IsolateReady && isolate->isReady());
}

int32_t millisecondsUntil(std::chrono::steady_clock::time_point time) {
  const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(
      time - std::chrono::steady_clock::now());
  return static_cast<int32_t>(std::clamp<int64_t>(
      remaining.count(), 0, std::numeric_limits<int32_t>::max()));
}

// Wake fibers whose world-service request completed or whose deadline
// passed. Readiness polling is scheduler work. Delivery charges in the handler. `waiters` is the index's
// set of fibers parked on a service (VM-FIBER-012).
size_t wakeServiceWaiters(
    FiberTable& fibers,
    std::set<int32_t>& waiters,
    ReadyQueue& runQueue) {
  const auto now = std::chrono::steady_clock::now();
  size_t woken = 0;
  for (const auto id : waiters) {
    auto* fiberPtr = indexedFiber(fibers, id);
    if (!fiberPtr || !waitsOnService(*fiberPtr) || !serviceWaitOver(*fiberPtr, now))
      continue;
    wakeParked(*fiberPtr, runQueue);
    ++woken;
  }
  std::erase_if(waiters, [&](int32_t id) {
    const auto* fiber = indexedFiber(fibers, id);
    return !fiber || !waitsOnService(*fiber);
  });
  return woken;
}

// Milliseconds until the nearest service deadline, or -1 when none is set.
int32_t serviceDeadlineTimeoutMs(
    const FiberTable& fibers,
    const std::set<int32_t>& waiters) {
  std::optional<std::chrono::steady_clock::time_point> nearest;
  for (const auto id : waiters) {
    const auto* fiberPtr = indexedFiber(fibers, id);
    if (!fiberPtr || fiberPtr->status != FiberStatus::Blocked ||
        fiberPtr->waitKind != FiberWaitKind::Service ||
        !fiberPtr->serviceDeadline) {
      continue;
    }
    if (!nearest || *fiberPtr->serviceDeadline < *nearest)
      nearest = fiberPtr->serviceDeadline;
  }
  if (!nearest)
    return -1;
  return millisecondsUntil(*nearest);
}

size_t wakeIsolateWaiters(
    FiberTable& fibers,
    std::set<int32_t>& waiters,
    ReadyQueue& runQueue,
    IsolateRegistry& isolates) {
  size_t woken = 0;
  for (const auto id : waiters) {
    auto* fiberPtr = indexedFiber(fibers, id);
    if (!fiberPtr || !waitsOnIsolate(*fiberPtr) || !isolateWaitOver(*fiberPtr, isolates))
      continue;
    fiberPtr->blockedOnIsolate = kInvalidIsolateId;
    wakeParked(*fiberPtr, runQueue);
    ++woken;
  }
  std::erase_if(waiters, [&](int32_t id) {
    const auto* fiber = indexedFiber(fibers, id);
    return !fiber || !waitsOnIsolate(*fiber);
  });
  return woken;
}

// Whether a fiber in `waiters` still satisfies `waits`.
template <class Waits>
bool anyWaiter(const FiberTable& fibers,
               const std::set<int32_t>& waiters, Waits waits) {
  return std::any_of(waiters.begin(), waiters.end(), [&](int32_t id) {
    const auto* fiber = indexedFiber(fibers, id);
    return fiber && waits(*fiber);
  });
}

void teardownFiberService(Fiber& fiber) {
  // A request still live when its fiber is torn down ends here; a late
  // completion is discarded. Held budget returns when the isolate exits.
  if (fiber.serviceCall) {
    fiber.serviceCall->end();
    fiber.serviceCall.reset();
  }
  fiber.serviceDeadline.reset();
  fiber.serviceEnded.reset();
}

// Ends a request the host has not answered as cancelled. The fiber resumes with
// result error -4 and continues from there, so its cleanup skips nothing. An
// answer that has already arrived stays owed.
// spec: HOST-NATIVE-004(2), VM-FIBER-008(1)
void cancelServiceRequest(Isolate& isolate, Fiber& fiber, ReadyQueue& runQueue) {
  if (!waitsOnService(fiber) || !fiber.serviceCall || !fiber.serviceCall->endIfPending())
    return;
  endServiceCall(isolate, fiber);
  fiber.serviceEnded = ServiceOutcome::Cancelled;
  wakeParked(fiber, runQueue);
}

// `uncancelled` is the index's list of fibers not yet flagged, in id order;
// a flagged fiber is never flagged again, so the pass drops it.
// spec: VM-FIBER-008(1)
void requestIsolateCancellation(
    Isolate& isolate,
    IsolateRegistry& isolates,
    FiberTable& fibers,
    std::vector<int32_t>& uncancelled,
    ReadyQueue& runQueue) {
  if (!isolate.isCancelRequested())
    return;

  for (const auto id : uncancelled) {
    metering::visitGraphNode();
    auto* fiberPtr = indexedFiber(fibers, id);
    if (!fiberPtr ||
        fiberPtr->status == FiberStatus::Finished ||
        fiberPtr->status == FiberStatus::Faulted ||
        fiberPtr->isolateCancelPending) {
      continue;
    }

    auto& fiber = *fiberPtr;
    fiber.isolateCancelPending = true;
    // VM-FIBER-006(4): a pending completion has no frame to unwind.
    if (fiber.waitKind == FiberWaitKind::PendingCompletion)
      continue;
    const bool inCleanup = hasActiveFinally(fiber.stack);
    if (inCleanup)
      cancelServiceRequest(isolate, fiber, runQueue);
    if ((isolate.stepShare() || isolate.unitAllowance()) &&
        (fiber.status == FiberStatus::Runnable ||
         (fiber.serviceCall && !fiber.serviceCall->endIfPending())))
      continue;
    if (fiber.pendingIsolateSpawn != kInvalidIsolateId && !inCleanup) {
      if (const auto child = isolates.get(fiber.pendingIsolateSpawn))
        child->requestCancel();
      fiber.pendingIsolateSpawn = kInvalidIsolateId;
    }
    fiber.joinFault.reset();
    fiber.joinedTask.reset();
    if (fiber.status != FiberStatus::Blocked)
      continue;

    // A cleanup that was already active when cancellation arrived must finish
    // under its existing wait semantics. Waking and replaying a timer or port
    // wait here would restart that wait forever; interrupting it would skip
    // the remainder of the cleanup. The pending cancellation is injected after
    // END_FINALLY restores ordinary control flow.
    if (inCleanup)
      continue;

    fiber.reservedPortMessage = kInvalidPortId;
    fiber.parkedOperation.reset();
    if (fiber.waitKind == FiberWaitKind::Service)
      endServiceCall(isolate, fiber);
    fiber.blockedOnPort = kInvalidPortId;
    fiber.blockedOnIsolate = kInvalidIsolateId;
    wakeParked(fiber, runQueue);
  }
  std::erase_if(uncancelled, [&](int32_t id) {
    const auto* fiber = indexedFiber(fibers, id);
    return !fiber || isTerminalFiber(*fiber) || fiber->isolateCancelPending;
  });
}

// Deliver queued messages and wake port waiters. `eachReserved` and
// `eachWaiter` each visit candidate fibers in id order; the conditions below
// pick the ones that take part, exactly as a walk of the whole table did.
template <class EachReserved, class EachWaiter, class OnWake>
size_t pumpPortWaiters(
    Isolate& isolate,
    ReadyQueue& runQueue,
    EachReserved&& eachReserved,
    EachWaiter&& eachWaiter,
    OnWake&& onWake) {
  isolate.processInbound();

  std::unordered_map<PortId, std::size_t> reserved;
  eachReserved([&](Fiber& fiber) {
    if (fiber.status != FiberStatus::Runnable ||
        fiber.reservedPortMessage == kInvalidPortId) {
      return;
    }
    ++reserved[fiber.reservedPortMessage];
  });

  std::unordered_map<PortId, std::size_t> available;
  eachWaiter([&](Fiber& fiber) {
    if (!waitsOnPort(fiber))
      return;
    const auto port = fiber.blockedOnPort;
    if (!available.contains(port)) {
      const auto* state = isolate.ports().get(port);
      // A closed mailbox wakes every receiver so its replayed receive traps
      // instead of parking forever.
      if (!state) {
        available[port] = std::numeric_limits<std::size_t>::max();
        return;
      }
      const auto queued = state->inbox.size();
      const auto claimed = reserved.contains(port) ? reserved[port] : 0;
      available[port] = queued > claimed ? queued - claimed : 0;
    }
  });

  size_t count = 0;
  eachWaiter([&](Fiber& fiber) {
    if (!waitsOnPort(fiber))
      return;
    const auto port = fiber.blockedOnPort;
    if (!available.contains(port) || available[port] == 0)
      return;

    fiber.status = FiberStatus::Runnable;
    fiber.reservedPortMessage = fiber.blockedOnPort;
    fiber.blockedOnPort = kInvalidPortId;
    fiber.waitKind = FiberWaitKind::None;
    ++fiber.waitGeneration;
    runQueue.addTask(fiber.id);
    onWake(fiber);
    if (available[port] != std::numeric_limits<std::size_t>::max())
      --available[port];
    ++count;
  });
  return count;
}

// The scheduler's own pass over the port waiters and reservations it indexes.
size_t pumpIndexedPortWaiters(
    Isolate& isolate,
    FiberTable& fibers,
    FiberWaitIndex& index,
    ReadyQueue& runQueue) {
  // The index of the fiber being visited, for the wake callback.
  int32_t visiting = -1;
  const auto visit = [&fibers, &visiting](const std::set<int32_t>& ids) {
    return [&fibers, &visiting, &ids](auto&& apply) {
      for (const auto id : ids) {
        if (auto* fiber = indexedFiber(fibers, id)) {
          visiting = id;
          apply(*fiber);
        }
      }
    };
  };
  // A woken receiver holds a reserved message until its replayed receive
  // takes it.
  std::vector<int32_t> woken;
  const auto count = pumpPortWaiters(
      isolate, runQueue, visit(index.reservations), visit(index.portWaiters),
      [&](Fiber&) { woken.push_back(visiting); });
  index.reservations.insert(woken.begin(), woken.end());
  std::erase_if(index.portWaiters, [&](int32_t id) {
    const auto* fiber = indexedFiber(fibers, id);
    return !fiber || !waitsOnPort(*fiber);
  });
  std::erase_if(index.reservations, [&](int32_t id) {
    const auto* fiber = indexedFiber(fibers, id);
    return !fiber || isTerminalFiber(*fiber) ||
           fiber->reservedPortMessage == kInvalidPortId;
  });
  return count;
}

} // namespace

void endServiceCall(Isolate& isolate, Fiber& fiber) {
  if (!fiber.serviceCall)
    return;
  fiber.serviceCall->end();
  if (fiber.serviceCall->budgetCharged)
    isolate.releaseBudget(BudgetResource::InflightRequests, 1);
  fiber.serviceCall.reset();
  fiber.serviceDeadline.reset();
}

// The public pass walks the whole table: it serves a fiber table that no
// FiberSchedulerState drives (the scheduler keeps its own index).
size_t pumpIsolateMessages(
    Isolate& isolate,
    FiberTable& fibers,
    ReadyQueue& runQueue) {
  const auto everyFiber = [&fibers](auto&& apply) {
    for (auto& fiberPtr : fibers.live()) {
      if (fiberPtr)
        apply(*fiberPtr);
    }
  };
  return pumpPortWaiters(isolate, runQueue, everyFiber, everyFiber, [](Fiber&) {});
}

struct FiberSchedulerState::Impl {
  TimerWheel timerWheel;
  FiberWaitIndex index;
  // The fiber that last held the turn. It holds it while its holdsTurn is set,
  // and the index does not list it (VM-FIBER-013).
  int32_t holder = -1;
  bool mainFinished = false;
  bool mainCancelled = false;
  int32_t mainResult = 0;
  VmCell mainResultCell = 0;
  std::optional<VmExecResult> terminal;
  FiberStop terminalStop = FiberStop::Finished;
  std::optional<VmExecResult> cancellationFailure;
  FiberStop cancellationFailureStop = FiberStop::Faulted;
  // Every non-entry fiber that faulted outside cancellation, in the order it
  // faulted; one no join delivered fails the run at quiescence (VM-FIBER-011).
  std::vector<int32_t> faults;
  bool cleanedUp = false;
  bool settleOwedAtExit = false;
};

bool FiberSchedulerState::save(Saved& out) const {
  const auto& s = *implementation;
  if (s.mainCancelled || s.terminal || s.cancellationFailure || s.cleanedUp)
    return false;
  out = {s.mainFinished, s.mainResult, s.mainResultCell, s.faults};
  return true;
}

void FiberSchedulerState::restore(Saved saved, const FiberTable& fibers, int32_t holder) {
  auto s = std::make_unique<Impl>();
  s->mainFinished = saved.mainFinished;
  s->mainResult = saved.mainResult;
  s->mainResultCell = saved.mainResultCell;
  s->faults = std::move(saved.faults);
  s->holder = holder;
  s->index.admit(fibers);
  if (holder >= 0)
    s->index.serviceWaiters.erase(holder);
  implementation = std::move(s);
}

FiberSchedulerState::FiberSchedulerState()
    : implementation(std::make_unique<Impl>()) {}

FiberSchedulerState::~FiberSchedulerState() = default;
FiberSchedulerState::FiberSchedulerState(FiberSchedulerState&&) noexcept = default;
FiberSchedulerState& FiberSchedulerState::operator=(FiberSchedulerState&&) noexcept = default;

namespace {

enum class SchedulerReadiness : uint8_t {
  Runnable,
  Waiting,
  Terminal,
};

void teardownScheduler(
    FiberSchedulerState::Impl& scheduler,
    FiberTable& fibers) {
  if (scheduler.cleanedUp)
    return;
  for (auto& fiberPtr : fibers.live()) {
    if (!fiberPtr)
      continue;
    teardownFiberService(*fiberPtr);
    fiberPtr->stack.clear();
    fiberPtr->pending.reset();
    fiberPtr->parkedOperation.reset();
    fiberPtr->reservedPortMessage = kInvalidPortId;
  }
  scheduler.cleanedUp = true;
}

void setTerminal(
    FiberSchedulerState::Impl& scheduler,
    VmExecResult result,
    FiberStop stop,
    FiberTable& fibers) {
  if (scheduler.terminal)
    return;
  if (!scheduler.settleOwedAtExit)
    teardownScheduler(scheduler, fibers);
  scheduler.terminalStop = stop;
  scheduler.terminal = std::move(result);
}

void finishQuiescentScheduler(
    FiberSchedulerState::Impl& scheduler,
    FiberTable& fibers) {
  if (scheduler.terminal)
    return;

  VmExecResult result;
  FiberStop stop = FiberStop::Finished;
  // VM-FIBER-003(3): a failure during cancellation cleanup, then the first
  // task fault no join delivered (it outranks a host-requested shutdown and
  // a deadlock, and fiber 0's result is not reported), then cancellation,
  // deadlock and fiber 0's result.
  auto unjoined = scheduler.cancellationFailure
      ? std::optional<VmExecResult>{}
      : unjoinedFaultOutcome(scheduler.faults, fibers);
  if (scheduler.cancellationFailure) {
    result = std::move(*scheduler.cancellationFailure);
    stop = scheduler.cancellationFailureStop;
  } else if (unjoined) {
    result = std::move(*unjoined);
    stop = FiberStop::Faulted;
  } else if (scheduler.mainCancelled) {
    result.cancelled = true;
    stop = FiberStop::Cancelled;
  } else if (!scheduler.mainFinished) {
    result.trapped = true;
    result.code = TrapCode::InvalidIntrinsic;
    result.trapMsg = "vm.trap: deadlock/no runnable fibers at pc=0x0000";
    stop = FiberStop::Trapped;
  } else {
    result.value = scheduler.mainResult;
    result.returnCell = scheduler.mainResultCell;
  }
  setTerminal(
      scheduler, std::move(result), stop, fibers);
}

// The fiber that holds the isolate's turn, or null.
Fiber* holdingFiber(const FiberSchedulerState::Impl& scheduler,
                    const FiberTable& fibers) {
  auto* fiber = indexedFiber(fibers, scheduler.holder);
  return fiber && fiber->holdsTurn ? fiber : nullptr;
}

// Milliseconds until a held operation's deadline, or -1 when it has none.
int32_t holdTimeoutMs(const Fiber& holder) {
  return holder.serviceDeadline ? millisecondsUntil(*holder.serviceDeadline) : -1;
}

// While a fiber holds the turn, only the operation it holds for is observed,
// and nothing else is polled before that fiber runs (VM-FIBER-013(2), (3)).
void wakeReady(FiberSchedulerState::Impl& scheduler,
               FiberTable& fibers, ReadyQueue& runQueue,
               Isolate& isolate, IsolateRegistry& isolates) {
  if (auto* holder = holdingFiber(scheduler, fibers)) {
    const bool over = waitsOnService(*holder)
        ? serviceWaitOver(*holder, std::chrono::steady_clock::now())
        : isolateWaitOver(*holder, isolates);
    if (over)
      wakeParked(*holder, runQueue);
    return;
  }
  auto& index = scheduler.index;
  scheduler.timerWheel.wakeExpired(fibers, runQueue);
  pumpIndexedPortWaiters(isolate, fibers, index, runQueue);
  wakeServiceWaiters(fibers, index.serviceWaiters, runQueue);
  wakeIsolateWaiters(fibers, index.isolateWaiters, runQueue, isolates);
}

void observeCancellation(FiberSchedulerState::Impl& scheduler,
                         FiberTable& fibers, ReadyQueue& runQueue,
                         Isolate& isolate, IsolateRegistry& isolates) {
  requestIsolateCancellation(isolate, isolates, fibers, scheduler.index.uncancelled, runQueue);
  // HOST-NATIVE-004(2): a further shutdown request also ends what cleanup has
  // asked the host for since the first.
  if (!isolate.isCancelRequested() || !isolates.cleanupRequestsEnded())
    return;
  if (auto* holder = holdingFiber(scheduler, fibers))
    cancelServiceRequest(isolate, *holder, runQueue);
  for (const auto id : scheduler.index.serviceWaiters) {
    if (auto* fiber = indexedFiber(fibers, id))
      cancelServiceRequest(isolate, *fiber, runQueue);
  }
}

// With `probe` the drive only delivers what has arrived (HOST-STEP-002(5)).
// spec: VM-FIBER-002(1), VM-FIBER-009(3), VM-ISO-007(2)
SchedulerReadiness serviceScheduler(
    FiberSchedulerState::Impl& scheduler,
    FiberTable& fibers,
    ReadyQueue& runQueue,
    Isolate& isolate,
    IsolateRegistry& isolates,
    bool wait,
    bool probe = false) {
  for (;;) {
    metering::Meter::Boundary boundary;
    if (scheduler.terminal)
      return SchedulerReadiness::Terminal;

    // Cancellation belongs to the isolate execution, not only to fiber 0.
    // If the main fiber has already returned while another fiber keeps the
    // scheduler alive, observing a cancellation request still makes the
    // isolate's eventual join result the rmod empty byte payload.
    const bool cancelling = isolate.isCancelRequested();
    auto* share = isolate.stepShare();
    const bool limited = share || isolate.unitAllowance();
    const auto canDispatch = [&] {
      return metering::remaining(share) != 0 && !isolate.exhaustedAllowance();
    };
    if (cancelling && canDispatch())
      scheduler.mainCancelled = true;
    auto& index = scheduler.index;
    index.admit(fibers);
    if (!limited)
      observeCancellation(scheduler, fibers, runQueue, isolate, isolates);
    // Nothing from outside runs before a ready job, so the sources wait until
    // none is left. A drive that may not dispatch still delivers what has
    // arrived: arrivals join the tasks, behind the jobs.
    if (holdingFiber(scheduler, fibers) || !runQueue.hasJobs() || probe || !canDispatch())
      wakeReady(scheduler, fibers, runQueue, isolate, isolates);
    boundary.finish();
    const bool spent = !canDispatch();
    if (limited && !spent) {
      metering::Meter::Boundary cancellationWork;
      observeCancellation(scheduler, fibers, runQueue, isolate, isolates);
      // Completion may have won the race with cancellation.
      if (isolate.isCancelRequested()) {
        if (holdingFiber(scheduler, fibers))
          wakeReady(scheduler, fibers, runQueue, isolate, isolates);
        else
          wakeServiceWaiters(fibers, index.serviceWaiters, runQueue);
      }
    }

    const auto* holder = holdingFiber(scheduler, fibers);
    if (!holder && !runQueue.empty())
      return SchedulerReadiness::Runnable;

    const bool hasTimer = !scheduler.timerWheel.empty(fibers);
    const bool hasPort = anyWaiter(fibers, index.portWaiters, waitsOnPort);
    const bool hasService = anyWaiter(fibers, index.serviceWaiters, waitsOnService);
    const bool hasIsolateWait = anyWaiter(fibers, index.isolateWaiters, waitsOnIsolate);
    const bool hasWaiters = holder || hasTimer || hasPort || hasService || hasIsolateWait;
    if (!hasWaiters || (spent && cancelling)) {
      // Spent credit can settle readiness, but cannot start cancellation
      // cleanup. Cancellation of still-parked work can retire it directly.
      scheduler.mainCancelled |= hasWaiters && cancelling;
      metering::Meter::Boundary quiescence;
      finishQuiescentScheduler(scheduler, fibers);
      return SchedulerReadiness::Terminal;
    }

    if (!wait)
      return SchedulerReadiness::Waiting;

    if (holder) {
      isolate.schedulerSignal().wait(holdTimeoutMs(*holder));
      continue;
    }

    // Timers, service deadlines, and the scheduler signal (messages, service
    // completions, cancellation) are the only wake sources.
    auto timeoutMs = scheduler.timerWheel.pollTimeoutMs(fibers, -1);
    const auto serviceTimeoutMs =
        serviceDeadlineTimeoutMs(fibers, index.serviceWaiters);
    if (serviceTimeoutMs >= 0 && (timeoutMs < 0 || serviceTimeoutMs < timeoutMs))
      timeoutMs = serviceTimeoutMs;
    isolate.schedulerSignal().wait(timeoutMs);
  }
}

// A stopped fiber returns its live-fiber budget unit at once; whatever is
// still held when the isolate exits is returned then.
void releaseStoppedFiberBudget(Isolate& isolate, Fiber& fiber) {
  if (!fiber.budgetCharged ||
      (fiber.status != FiberStatus::Finished &&
       fiber.status != FiberStatus::Faulted)) {
    return;
  }
  fiber.budgetCharged = false;
  isolate.releaseBudget(BudgetResource::Fibers, 1);
}

// Drop frames and ancestry before retiring the worker. Numeric
// joins still use the record after it stops.
void releaseFiberFrames(Fiber& fiber) {
  std::vector<CallFrame>().swap(fiber.stack);
  fiber.cells.clear();
  std::vector<std::pair<int32_t, uint64_t>>().swap(fiber.nativeAncestors);
}

// VM-FIBER-006(6). A wait for an isolate or for a message is no await: the code that waits returns only
// when it is over, so whoever called the started fiber goes on waiting too, and the others run meanwhile.
bool keepsStarter(const Fiber& fiber, FiberStop stop) {
  return stop == FiberStop::Blocked && fiber.startedBy >= 0 &&
         (fiber.waitKind == FiberWaitKind::IsolateJoin || fiber.waitKind == FiberWaitKind::Port);
}

// The callers behind the fiber leave the queue, each until the one it started gives the turn back.
void parkStarters(const Fiber& fiber, FiberTable& fibers, ReadyQueue& runQueue) {
  const auto* started = &fiber;
  while (auto* starter = indexedFiber(fibers, started->startedBy)) {
    metering::visitGraphNode();
    if (starter->status != FiberStatus::Runnable || !runQueue.removeJob(starter->id))
      return;  // parked already, with every caller behind it
    starter->status = FiberStatus::Blocked;
    starter->waitKind = FiberWaitKind::Started;
    starter->waitOwnerFiber = started->id;
    ++starter->waitGeneration;
    started = starter;
  }
}

void resumeStarter(const Fiber& fiber, int32_t startedBy, FiberTable& fibers, ReadyQueue& runQueue) {
  auto* starter = indexedFiber(fibers, startedBy);
  if (!starter || starter->status != FiberStatus::Blocked || starter->waitKind != FiberWaitKind::Started ||
      starter->waitOwnerFiber != fiber.id)
    return;  // it stands in the queue, or a cancellation woke it
  starter->status = FiberStatus::Runnable;
  starter->waitKind = FiberWaitKind::None;
  starter->waitOwnerFiber = -1;
  ++starter->waitGeneration;
  runQueue.addFirst(startedBy);
}

// spec: VM-FIBER-008(3)
void recordFiberStop(
    FiberSchedulerState::Impl& scheduler,
    Fiber& fiber,
    int32_t fiberId,
    FiberRunResult result,
    bool cancellationActive,
    FiberTable& fibers,
    ReadyQueue& runQueue) {
  // Any other stop gives a waiting caller its turn back (VM-FIBER-006(6)). A
  // hold is not a stop (VM-FIBER-013(4)).
  const auto startedBy = fiber.startedBy;
  if (!cancellationActive && keepsStarter(fiber, result.stop)) {
    parkStarters(fiber, fibers, runQueue);
  } else if (result.stop != FiberStop::Stepped && result.stop != FiberStop::Handoff &&
             !fiber.holdsTurn) {
    fiber.startedBy = -1;
    resumeStarter(fiber, startedBy, fibers, runQueue);
  }
  switch (result.stop) {
    case FiberStop::Yielded:
      fiber.status = FiberStatus::Runnable;
      runQueue.addTask(fiberId);
      break;
    case FiberStop::Turn:
      fiber.status = FiberStatus::Runnable;
      runQueue.addJob(fiberId);
      break;
    case FiberStop::Handoff:
      // VM-FIBER-006(6): the handler left the started fiber at the head. The
      // caller waits directly behind it, ahead of every other runnable fiber.
      fiber.status = FiberStatus::Runnable;
      runQueue.addSecond(fiberId);
      break;
    case FiberStop::Stepped:
      // A spent step budget is not a scheduling point (VM-FIBER-001(3)): the
      // fiber resumes first, as it would have kept running in an unbudgeted
      // run, so a stepped host reaches the same answer (HOST-STEP-002(1)).
      // At the head of the jobs, it also keeps wake sources from being polled
      // in the middle of its turn.
      fiber.status = FiberStatus::Runnable;
      runQueue.addFirst(fiberId);
      break;
    case FiberStop::Blocked:
      fiber.status = FiberStatus::Blocked;
      if (fiber.waitKind == FiberWaitKind::Timer)
        scheduler.timerWheel.add(fiber);
      if (fiber.holdsTurn)
        scheduler.holder = fiberId;
      else
        scheduler.index.parked(fiberId, fiber);
      break;
    case FiberStop::Finished:
      fiber.status = FiberStatus::Finished;
      if (fiberId == 0) {
        scheduler.mainFinished = true;
        scheduler.mainResult = fiber.result;
        scheduler.mainResultCell = fiber.resultCell;
      }
      fibers.publish(fiber);
      wakeJoiners(fiber, false, fibers, runQueue);
      teardownFiberService(fiber);
      releaseFiberFrames(fiber);
      fiber.pending.reset();
      break;
    case FiberStop::Cancelled:
      fiber.status = FiberStatus::Finished;
      fiber.result = 0;
      if (fiberId == 0)
        scheduler.mainCancelled = true;
      fibers.publish(fiber);
      wakeJoiners(fiber, false, fibers, runQueue);
      teardownFiberService(fiber);
      releaseFiberFrames(fiber);
      fiber.pending.reset();
      fiber.reservedPortMessage = kInvalidPortId;
      break;
    case FiberStop::Faulted:
      fiber.status = FiberStatus::Faulted;
      // Keep the report a join delivers, or the run ends with (VM-FIBER-011).
      if (fiberId != 0)
        fiber.faultReport = std::make_shared<const VmExecResult>(result.trap);
      if (cancellationActive) {
        if (!scheduler.cancellationFailure) {
          scheduler.cancellationFailure = std::move(result.trap);
          scheduler.cancellationFailureStop = FiberStop::Faulted;
        }
        fibers.publish(fiber);
        wakeJoiners(fiber, true, fibers, runQueue);
        teardownFiberService(fiber);
        releaseFiberFrames(fiber);
        fiber.pending.reset();
        break;
      }
      if (fiberId == 0) {
        setTerminal(
            scheduler,
            std::move(result.trap),
            FiberStop::Faulted,
            fibers);
        break;
      }
      fibers.record(scheduler.faults, fiberId);
      fibers.publish(fiber);
      wakeJoiners(fiber, true, fibers, runQueue);
      teardownFiberService(fiber);
      releaseFiberFrames(fiber);
      fiber.pending.reset();
      break;
    case FiberStop::Trapped:
      // Hard traps end the isolate immediately, before waits can deliver them.
      // Follow still-parked joiners in registration order, or the caller still
      // waiting on a handoff (VM-DIAG-007(4)).
      if (result.trap.allocationFailure.empty()) {
        auto* target = &fiber;
        auto starter = startedBy;
        while (!result.trap.asyncStack || !result.trap.asyncStack->truncated) {
          Fiber* waiter = nullptr;
          for (auto id : target->joinWaiters) {
            if (id < 0 || static_cast<std::size_t>(id) >= fibers.size())
              continue;
            auto* candidate = fibers[static_cast<std::size_t>(id)].get();
            if (candidate && candidate->status == FiberStatus::Blocked &&
                candidate->waitKind == FiberWaitKind::Join &&
                candidate->waitOwnerFiber == target->id) {
              waiter = candidate;
              break;
            }
          }
          if (!waiter)
            waiter = indexedFiber(fibers, starter);
          if (!waiter)
            break;
          starter = waiter->startedBy;
          result.trap.asyncStack = appendAwaitingStack(result.trap, *waiter, waiter->blockedPc);
          target = waiter;
        }
      }
      fiber.status = FiberStatus::Faulted;
      // Cleanup code can require allocation too. Once allocation fails,
      // seal the exit without scheduling any more guest work.
      if (cancellationActive && result.trap.allocationFailure.empty()) {
        if (!scheduler.cancellationFailure) {
          scheduler.cancellationFailure = std::move(result.trap);
          scheduler.cancellationFailureStop = FiberStop::Trapped;
        }
        wakeJoiners(fiber, true, fibers, runQueue);
        teardownFiberService(fiber);
        releaseFiberFrames(fiber);
        fiber.pending.reset();
        break;
      }
      setTerminal(
          scheduler,
          std::move(result.trap),
          FiberStop::Trapped,
          fibers);
      break;
  }
}

VmStepKind stepKind(FiberStop stop) {
  switch (stop) {
    case FiberStop::Stepped:
      return VmStepKind::Stepped;
    case FiberStop::Yielded:
    case FiberStop::Turn:
    case FiberStop::Handoff:
      return VmStepKind::Yielded;
    case FiberStop::Blocked:
      return VmStepKind::Blocked;
    case FiberStop::Finished:
    case FiberStop::Cancelled:
      return VmStepKind::Finished;
    case FiberStop::Faulted:
      return VmStepKind::Faulted;
    case FiberStop::Trapped:
      return VmStepKind::Trapped;
  }
  return VmStepKind::Trapped;
}

VmExecResult invalidRunnableFiberResult() {
  VmExecResult result;
  result.trapped = true;
  result.code = TrapCode::InvalidIntrinsic;
  result.trapMsg = "vm.trap: scheduler selected an invalid runnable fiber";
  return result;
}

// spec: VM-TRAP-010(2)
auto nextOwedFiber(const FiberTable& fibers,
                  const ReadyQueue& runQueue, bool canBeginCancellation) {
  return runQueue.find([&](int32_t id) {
    const auto* fiber = indexedFiber(fibers, id);
    return fiber && (fiber->parkedOperation || fiber->joinFault ||
        (canBeginCancellation && fiber->isolateCancelPending && !fiber->isolateCancelUnwinding &&
         !fiber->pending && !hasActiveFinally(fiber->stack)));
  });
}

// The first terminal outcome stands. Finish already-ready operations, then
// abandon parked work that still needs an external event.
void settleTerminalWork(FiberSchedulerState::Impl& scheduler, InterpreterContext& ctx) {
  if (scheduler.cleanedUp)
    return;
  ctx.countedDrive = true;
  ctx.stepBudget = 0;
  // No turn is left to hold: the operation settles or is abandoned like any other.
  if (auto* holder = holdingFiber(scheduler, ctx.fibers)) {
    holder->holdsTurn = false;
    scheduler.index.parked(scheduler.holder, *holder);
  }
  if (scheduler.terminal->allocationFailure.empty()) {
    for (;;) {
      {
        metering::Meter::Boundary boundary;
        scheduler.index.admit(ctx.fibers);
        wakeReady(scheduler, ctx.fibers, ctx.runQueue, ctx.isolate, *ctx.isolates);
      }
      const auto position = nextOwedFiber(ctx.fibers, ctx.runQueue, false);
      if (!position)
        break;
      if (!position->job) ctx.memory.finishTurn();
      const auto id = ctx.runQueue.take(*position);
      auto& fiber = *ctx.fibers[static_cast<size_t>(id)];
      auto result = runFiber(fiber, ctx);
      metering::Meter::Boundary boundary;
      recordFiberStop(scheduler, fiber, id, std::move(result),
                      ctx.isolate.isCancelRequested(), ctx.fibers, ctx.runQueue);
    }
  }
  for (const auto& fiber : ctx.fibers.live()) {
    if (fiber)
      endServiceCall(ctx.isolate, *fiber);
  }
  teardownScheduler(scheduler, ctx.fibers);
}

// Reaching a spent allowance is an isolate exit, including on the shared
// root drive. The host share is only debited for work already performed.
void exhaustUnits(FiberSchedulerState::Impl& scheduler, std::string message,
                  FiberTable& fibers) {
  VmExecResult exhausted;
  exhausted.trapped = true;
  exhausted.code = TrapCode::BudgetExhausted;
  exhausted.trapMsg = std::move(message);
  scheduler.settleOwedAtExit = false;
  setTerminal(scheduler, std::move(exhausted), FiberStop::Trapped, fibers);
}

} // namespace

// spec: VM-DIAG-002(1)
VmStepKind FiberSchedulerState::step(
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
    uint64_t budget,
    uint64_t* used,
    int32_t* ranFiber) {
  auto& scheduler = *implementation;
  metering::Meter meter(isolate.stepShare(), isolate.unitAllowance().get());
  metering::Meter::Scope scope(used || isolate.unitAllowance() ? &meter : nullptr);
  const auto report = [&](VmStepKind kind) {
    if (used)
      *used = meter.used();
    return kind;
  };
  if (ranFiber)
    *ranFiber = -1;
  InterpreterContext ctx{
    program,
    entryModule,
    entryFn,
    memory,
    buildRoots,
    host,
    isolate,
    isolates,
    budget,
    &out,
    nullptr,
    fibers,
    cancelSlots,
    runQueue
  };
  ctx.schedulerFaults = &scheduler.faults;

  ctx.countedDrive = used != nullptr;
  ctx.executionMeter = &meter;
  scheduler.settleOwedAtExit = isolate.stepShare() || isolate.unitAllowance();
  const auto reportTerminal = [&] {
    if (scheduler.settleOwedAtExit)
      settleTerminalWork(scheduler, ctx);
    return report(stepKind(scheduler.terminalStop));
  };
  const bool probe = used && budget == 0;
  const auto readiness = serviceScheduler(
      scheduler,
      fibers,
      runQueue,
      isolate,
      *isolates,
      false,
      probe);
  if (readiness == SchedulerReadiness::Terminal)
    return reportTerminal();
  if (readiness == SchedulerReadiness::Waiting)
    return report(VmStepKind::Blocked);

  const auto* exhausted = isolate.exhaustedAllowance();
  const bool canDispatch = !exhausted && metering::remaining(isolate.stepShare()) != 0;
  const bool poll = !canDispatch || probe;
  const auto position = poll ? nextOwedFiber(fibers, runQueue, canDispatch) : runQueue.first();
  if (!position) {
    if (exhausted) {
      exhaustUnits(scheduler, exhausted->exhaustionMessage(), fibers);
      return reportTerminal();
    }
    return report(VmStepKind::Stepped);
  }
  // spec: VM-GC-006(4). Jobs stay in the turn of the task that queued them.
  if (!position->job) memory.finishTurn();
  const auto fiberId = runQueue.take(*position);
  if (fiberId < 0 ||
      static_cast<std::size_t>(fiberId) >= fibers.size() ||
      !fibers[static_cast<std::size_t>(fiberId)] ||
      fibers[static_cast<std::size_t>(fiberId)]->status != FiberStatus::Runnable) {
    setTerminal(
        scheduler,
        invalidRunnableFiberResult(),
        FiberStop::Trapped,
        fibers);
    return reportTerminal();
  }

  auto& fiber = *fibers[static_cast<std::size_t>(fiberId)];
  auto result = runFiber(fiber, ctx);
  const auto stop = result.stop;
  if (ranFiber)
    *ranFiber = fiberId;
  metering::Meter::Boundary boundary(&meter);
  recordFiberStop(
      scheduler,
      fiber,
      fiberId,
      std::move(result),
      isolate.isCancelRequested(),
      fibers,
      runQueue);
  releaseStoppedFiberBudget(isolate, fiber);
  fibers.retire(fiber);
  boundary.finish();
  if (!scheduler.terminal) {
    serviceScheduler(
        scheduler,
        fibers,
        runQueue,
        isolate,
        *isolates,
        false,
        probe);
  }
  if (scheduler.terminal)
    return reportTerminal();
  if (used && stop == FiberStop::Blocked && !runQueue.empty() && !holdingFiber(scheduler, fibers))
    return report(VmStepKind::Yielded);  // A fiber parked, but the isolate can still run.
  if (poll && stop == FiberStop::Stepped) {
    // Keep the completed fiber in the same ready order. A poll can still
    // settle an owed operation behind it.
    runQueue.returnFirstTo(*position);
    return report(VmStepKind::Yielded);
  }
  return report(stepKind(stop));
}

VmStepKind FiberSchedulerState::resume(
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
    VmStepInfo& out) {
  auto& scheduler = *implementation;
  auto active = breakpoints;
  InterpreterContext ctx{
    program,
    entryModule,
    entryFn,
    memory,
    buildRoots,
    host,
    isolate,
    isolates,
    0,
    &out,
    &active,
    fibers,
    cancelSlots,
    runQueue
  };
  ctx.schedulerFaults = &scheduler.faults;

  for (;;) {
    // A debugger drives its own waiting, so resting on a timer or a service
    // reports Blocked rather than sleeping inside the scheduler the way a
    // straight run does.
    const auto readiness = serviceScheduler(
        scheduler,
        fibers,
        runQueue,
        isolate,
        *isolates,
        false);
    if (readiness == SchedulerReadiness::Terminal)
      return stepKind(scheduler.terminalStop);
    if (readiness == SchedulerReadiness::Waiting)
      return VmStepKind::Blocked;

    if (!runQueue.hasJobs()) memory.finishTurn();
    const auto fiberId = runQueue.take(*runQueue.first());
    if (fiberId < 0 ||
        static_cast<std::size_t>(fiberId) >= fibers.size() ||
        !fibers[static_cast<std::size_t>(fiberId)] ||
        fibers[static_cast<std::size_t>(fiberId)]->status != FiberStatus::Runnable) {
      setTerminal(
          scheduler,
          invalidRunnableFiberResult(),
          FiberStop::Trapped,
          fibers);
      return VmStepKind::Trapped;
    }

    auto& fiber = *fibers[static_cast<std::size_t>(fiberId)];
    auto result = runFiber(fiber, ctx);
    const auto stop = result.stop;
    // A target whose fiber ends passes to the one that waits for it, and with
    // none to whatever runs next.
    if (active.target && active.target->fiber == fiberId &&
        (stop == FiberStop::Finished || stop == FiberStop::Faulted || stop == FiberStop::Cancelled))
      active.target = VmBreakpoints::Target{waitingFor(fiber, fibers),
                                            std::numeric_limits<std::size_t>::max()};
    recordFiberStop(
        scheduler,
        fiber,
        fiberId,
        std::move(result),
        isolate.isCancelRequested(),
        fibers,
        runQueue);
    releaseStoppedFiberBudget(isolate, fiber);
    fibers.retire(fiber);
    // Only a breakpoint can end a fiber's turn with Stepped here: this drive
    // sets no step budget. Anything else means the fiber gave up its turn, so
    // the drive continues with whatever the scheduler picks next.
    if (stop == FiberStop::Stepped && (out.atBreakpoint || out.atTarget))
      return VmStepKind::Stepped;
    if (scheduler.terminal)
      return stepKind(scheduler.terminalStop);
  }
}

// spec: VM-MACH-006(1)
VmExecResult FiberSchedulerState::run(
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
    const std::shared_ptr<IsolateRegistry>& isolates) {
  auto& scheduler = *implementation;
  auto* share = isolate.stepShare();
  metering::Meter meter(share, isolate.unitAllowance().get());
  const bool limited = share || isolate.unitAllowance();
  metering::Meter::Scope scope(limited ? &meter : nullptr);
  InterpreterContext ctx{
    program,
    entryModule,
    entryFn,
    memory,
    buildRoots,
    host,
    isolate,
    isolates,
    0,
    nullptr,
    nullptr,
    fibers,
    cancelSlots,
    runQueue
  };
  ctx.schedulerFaults = &scheduler.faults;

  ctx.executionMeter = limited ? &meter : nullptr;
  scheduler.settleOwedAtExit = limited;
  const auto terminal = [&] {
    if (scheduler.settleOwedAtExit)
      settleTerminalWork(scheduler, ctx);
    return *scheduler.terminal;
  };
  for (;;) {
    const auto readiness = serviceScheduler(
        scheduler,
        fibers,
        runQueue,
        isolate,
        *isolates,
        true);
    if (readiness == SchedulerReadiness::Terminal)
      return terminal();

    const auto* exhausted = isolate.exhaustedAllowance();
    const auto position = exhausted || metering::remaining(share) == 0
        ? nextOwedFiber(fibers, runQueue, false) : runQueue.first();
    if (!position) {
      exhaustUnits(scheduler, exhausted ? exhausted->exhaustionMessage() : share->exhaustionMessage(),
                   fibers);
      return terminal();
    }
    if (!position->job) memory.finishTurn();
    const auto fiberId = runQueue.take(*position);
    if (fiberId < 0 ||
        static_cast<std::size_t>(fiberId) >= fibers.size() ||
        !fibers[static_cast<std::size_t>(fiberId)] ||
        fibers[static_cast<std::size_t>(fiberId)]->status != FiberStatus::Runnable) {
      setTerminal(
          scheduler,
          invalidRunnableFiberResult(),
          FiberStop::Trapped,
          fibers);
      return terminal();
    }

    auto& fiber = *fibers[static_cast<std::size_t>(fiberId)];
    auto result = runFiber(fiber, ctx);
    metering::Meter::Boundary boundary(&meter);
    recordFiberStop(
        scheduler,
        fiber,
        fiberId,
        std::move(result),
        isolate.isCancelRequested(),
        fibers,
        runQueue);
    releaseStoppedFiberBudget(isolate, fiber);
    fibers.retire(fiber);
  }
}

// runFiberScheduler: Execute the fiber scheduling loop
// Returns VmExecResult with the final result or trap information
int64_t FiberSchedulerState::pendingTimeoutMs(
    const FiberTable& fibers) const {
  if (!implementation)
    return -1;
  // The same two wake sources the waiting scheduler arms itself with.
  implementation->index.admit(fibers);
  // While a fiber holds, another fiber's timer could not run it (HOST-STEP-004(1)).
  if (const auto* holder = holdingFiber(*implementation, fibers))
    return holdTimeoutMs(*holder);
  auto timeoutMs = implementation->timerWheel.pollTimeoutMs(fibers, -1);
  const auto serviceTimeoutMs =
      serviceDeadlineTimeoutMs(fibers, implementation->index.serviceWaiters);
  if (serviceTimeoutMs >= 0 && (timeoutMs < 0 || serviceTimeoutMs < timeoutMs))
    timeoutMs = serviceTimeoutMs;
  return timeoutMs;
}

void FiberSchedulerState::forEachRootedFiber(
    const FiberTable& fibers,
    const std::function<void(const Fiber&)>& visit) const {
  if (!implementation) {
    for (const auto& fiber : fibers.live()) {
      if (fiber)
        visit(*fiber);
    }
    return;
  }
  implementation->index.forEachRooted(fibers, visit);
}

std::size_t FiberSchedulerState::indexedFiberCount() const {
  return implementation ? implementation->index.size() : 0;
}

const VmExecResult* FiberSchedulerState::terminalResult() const {
  return implementation && implementation->terminal
      ? &*implementation->terminal
      : nullptr;
}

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
) {
  FiberSchedulerState scheduler;
  return scheduler.run(
      fibers,
      cancelSlots,
      runQueue,
      program,
      entryModule,
      entryFn,
      memory,
      buildRoots,
      host,
      isolate,
      isolates);
}

} // namespace caldril::vm
