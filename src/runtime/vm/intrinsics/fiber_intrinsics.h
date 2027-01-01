#pragma once

#include "intrinsic_handler.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/fiber_faults.h"
#include "runtime/vm/natives/native_ancestry.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/vm_unwind.h"
#include "runtime/vm/vm_opcodes.h"
#include <limits>
#include <memory>

namespace caldril::vm::intrinsics {

// A spawned fiber holds one unit of the isolate's live-fiber budget until it
// stops (VM-CAP-006). The entry fiber rides on the isolate itself.
inline void chargeFiberBudget(ValueContext& v, Fiber& fiber) {
  if (!v.isolate.chargeBudget(BudgetResource::Fibers, 1))
    throw TrapException(v.args.instPc, TrapCode::BudgetExhausted,
                        "fiber spawn: live-fiber budget exhausted");
  fiber.budgetCharged = true;
}

class AssertHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    if (v.arg(0) == 0) {
      // An assert is a raise path other than THROW: it discards the pending
      // message and payload (VM-TRAP-012(2)).
      c.fiber.discardPendingThrow();
      VmException ex{};
      ex.code = runtimeCodeOf(TrapCode::AssertFail);
      ex.throwPc = c.instPc;
      ex.throwModule = c.frame.moduleIndex;
      ex.throwFuncId = c.frame.funcId;
      ex.throwFrameId = c.fiber.ensureFrameId(c.frame.frameId);
      if (const auto* span = lookupSpan(v.fn, c.instPc))
        ex.throwSpan = *span;
      c.fiber.pending = ex;
      CallFrame::UnwindState unwind{};
      if (auto result = ::caldril::vm::unwindFrom(c.fiber.stack.size() - 1, c.instPc, unwind, c.unwind))
        return c.fault(*result);
    }
    return Step::Continue;
  }
};

class FiberCancelSourceNewHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    const auto newId = static_cast<int32_t>(c.cancelSlots.size());
    c.cancelSlots.push_back(CancelSlot{});
    if (!v.setResult(newId))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class FiberCancelHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    const auto sourceId = v.arg(0);
    if (sourceId <= 0 || static_cast<std::size_t>(sourceId) >= c.cancelSlots.size())
      trap(TrapCode::InvalidIntrinsic, "invalid cancel source id");
    auto& slot = c.cancelSlots[static_cast<std::size_t>(sourceId)];
    slot.cancelled = true;
    if (slot.fiberId >= 0 &&
        static_cast<std::size_t>(slot.fiberId) < c.fibers.size()) {
      auto* target = c.fibers[static_cast<std::size_t>(slot.fiberId)].get();
      if (target) {
        target->cancelled = true;
        if (target->status == FiberStatus::Blocked) {
          // A parked world-service request ends Cancelled; the replayed
          // request reports that outcome (CONTRACT-SERVICE-002).
          if (target->waitKind == FiberWaitKind::Service &&
              target->serviceCall) {
            endServiceCall(v.isolate, *target);
            target->serviceEnded = ServiceOutcome::Cancelled;
          }
          target->status = FiberStatus::Runnable;
          target->waitKind = FiberWaitKind::None;
          target->blockedOnPort = kInvalidPortId;
          ++target->waitGeneration;
          c.runQueue.addTask(target->id);
        }
      }
    }
    return Step::Continue;
  }
};

class FiberIsCancelledHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    const auto tokenId = v.arg(0);
    if (tokenId <= 0 || static_cast<std::size_t>(tokenId) >= c.cancelSlots.size())
      trap(TrapCode::InvalidIntrinsic, "invalid cancel token id");
    const auto cancelled = c.cancelSlots[static_cast<std::size_t>(tokenId)].cancelled;
    if (!v.setResult(cancelled ? 1 : 0))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class FiberSpawnHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    const auto step = spawn(v.arg(0), 0, nullptr);
    c.fibers.back()->startableBy = c.fiber.id;
    return step;
  }

  // VM-FIBER-006(1): both starts validate the same isolate-local entry closure.
  Step spawn(int32_t closure, uint16_t destination, Fiber* source, bool typed = false,
             std::shared_ptr<TaskState> reaction = {}) {
    uint32_t closureHandle = 0;
    HandleError err{};
    if (!parseObjectHandle(closure, closureHandle, err))
      trap(err.code, err.reason);
    IMemoryManager::ObjectView obj{};
    if (!v.memory.tryGetObject(closureHandle, obj))
      trap(TrapCode::InvalidHandle, "invalid object handle");
    if (obj.typeId >= v.program.closureFuncs.size())
      trap(TrapCode::InvalidFunction, "invalid closure type");
    const auto target = v.program.closureFuncs[obj.typeId];
    if (target.moduleIndex == std::numeric_limits<uint16_t>::max() ||
        target.moduleIndex >= v.program.modules.size())
      trap(TrapCode::InvalidFunction, "invalid closure target");
    const auto* targetModule = v.program.modules[target.moduleIndex].image;
    if (!targetModule || target.funcIndex >= targetModule->functions.size())
      trap(TrapCode::InvalidFunction, "invalid closure target");
    const auto& callee = targetModule->functions[target.funcIndex];
    if (callee.argCount != 1)
      trap(TrapCode::InvalidCallArgs, "invalid fiber closure args");
    if (callee.argCount > callee.localCount)
      trap(TrapCode::InvalidCallArgs, "invalid callee locals");

    if (c.fibers.size() > static_cast<std::size_t>(INT32_MAX))
      trap(TrapCode::BudgetExhausted, "fiber identity exhausted");
    auto fiberPtr = std::make_unique<Fiber>();
    fiberPtr->id = static_cast<int32_t>(c.fibers.size());
    inheritNativeAncestry(*fiberPtr, c.fiber);
    fiberPtr->status = FiberStatus::Runnable;
    CallFrame next{};
    next.moduleIndex = target.moduleIndex;
    next.funcId = target.funcIndex;
    next.pc = 0;
    next.returnPc = 0;
    next.lastPc = 0;
    next.hasLastPc = false;
    initializeFrameStorage(*fiberPtr, next, callee, v.memory, 1);
    if (!next.locals.empty())
      next.locals[0] = closure;
    metering::copyBytes(callee.argCount * uint64_t{8});
    fiberPtr->stack.push_back(std::move(next));
    chargeFiberBudget(v, *fiberPtr);
    const auto newId = fiberPtr->id;
    c.fibers.push_back(std::move(fiberPtr));
    metering::allocated();
    if (source) c.fibers.back()->reactionSource = source->id;
    c.fibers.back()->reactionTask = reaction;
    // VM-FIBER-006(3): publish once, among the jobs as ordinary awaiters are.
    // VM-FIBER-006(1): a plain spawn is a task.
    if (source && source->status != FiberStatus::Finished && source->status != FiberStatus::Faulted) {
      auto& worker = *c.fibers.back();
      worker.status = FiberStatus::Blocked;
      worker.waitKind = FiberWaitKind::Reaction;
      worker.waitOwnerFiber = source->id;
      source->joinWaiters.push_back(newId);
    } else if (source || reaction) {
      c.runQueue.addJob(newId);
    } else {
      c.runQueue.addTask(newId);
    }
    if (!typed) c.frame.regs[destination] = newId;
    return Step::Continue;
  }
};

class FiberSpawnWithCancelHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    const auto tokenId = v.arg(1);
    if (tokenId <= 0 || static_cast<std::size_t>(tokenId) >= c.cancelSlots.size())
      trap(TrapCode::InvalidIntrinsic, "invalid cancel token id");
    uint32_t closureHandle = 0;
    HandleError err{};
    if (!parseObjectHandle(v.arg(0), closureHandle, err))
      trap(err.code, err.reason);
    IMemoryManager::ObjectView obj{};
    if (!v.memory.tryGetObject(closureHandle, obj))
      trap(TrapCode::InvalidHandle, "invalid object handle");
    if (obj.typeId >= v.program.closureFuncs.size())
      trap(TrapCode::InvalidFunction, "invalid closure type");
    const auto target = v.program.closureFuncs[obj.typeId];
    if (target.moduleIndex == std::numeric_limits<uint16_t>::max() ||
        target.moduleIndex >= v.program.modules.size())
      trap(TrapCode::InvalidFunction, "invalid closure target");
    const auto* targetModule = v.program.modules[target.moduleIndex].image;
    if (!targetModule || target.funcIndex >= targetModule->functions.size())
      trap(TrapCode::InvalidFunction, "invalid closure target");
    const auto& callee = targetModule->functions[target.funcIndex];
    if (callee.argCount != 2)
      trap(TrapCode::InvalidCallArgs, "invalid fiber closure args");
    if (callee.argCount > callee.localCount)
      trap(TrapCode::InvalidCallArgs, "invalid callee locals");

    if (c.fibers.size() > static_cast<std::size_t>(INT32_MAX))
      trap(TrapCode::BudgetExhausted, "fiber identity exhausted");
    auto fiberPtr = std::make_unique<Fiber>();
    fiberPtr->id = static_cast<int32_t>(c.fibers.size());
    inheritNativeAncestry(*fiberPtr, c.fiber);
    fiberPtr->status = FiberStatus::Runnable;
    chargeFiberBudget(v, *fiberPtr);
    fiberPtr->cancelId = tokenId;
    fiberPtr->cancelled = c.cancelSlots[static_cast<std::size_t>(tokenId)].cancelled;
    CallFrame next{};
    next.moduleIndex = target.moduleIndex;
    next.funcId = target.funcIndex;
    next.pc = 0;
    next.returnPc = 0;
    next.lastPc = 0;
    next.hasLastPc = false;
    initializeFrameStorage(*fiberPtr, next, callee, v.memory, 1);
    if (!next.locals.empty())
      next.locals[0] = v.arg(0);
    if (next.locals.size() > 1)
      next.locals[1] = tokenId;
    metering::copyBytes(callee.argCount * uint64_t{8});
    fiberPtr->stack.push_back(std::move(next));
    const auto newId = fiberPtr->id;
    c.fibers.push_back(std::move(fiberPtr));
    metering::allocated();
    c.cancelSlots[static_cast<std::size_t>(tokenId)].fiberId = newId;
    c.fibers.back()->startableBy = c.fiber.id;
    c.runQueue.addTask(newId);
    if (!v.setResult(newId))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class FiberCurrentIdHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  // spec: INTRINSIC-001(3)
  Step execute() override {
    if (!v.setResult(c.fiber.id)) trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class FiberYieldHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    if (c.fiber.cancelId > 0 &&
        static_cast<std::size_t>(c.fiber.cancelId) < c.cancelSlots.size() &&
        c.cancelSlots[static_cast<std::size_t>(c.fiber.cancelId)].cancelled) {
      c.fiber.cancelled = true;
    }
    c.driveResult.stop = FiberStop::Yielded;
    return Step::Stop;
  }
};

// VM-FIBER-005(6): the fiber resumes behind the jobs already ready.
class FiberTurnHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    c.driveResult.stop = FiberStop::Turn;
    return Step::Stop;
  }
};

// VM-FIBER-006(6): hand this fiber's turn to a fiber it spawned that has not
// run. The target moves to the head of the jobs, and recordFiberStop
// places this fiber directly behind it.
class FiberStartHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    return start(v.arg(0));
  }

  Step start(int32_t targetId) {
    auto* target = targetId >= 0 && static_cast<std::size_t>(targetId) < c.fibers.size()
        ? c.fibers[static_cast<std::size_t>(targetId)].get() : nullptr;
    if (!target || target->startableBy != c.fiber.id)
      trap(TrapCode::InvalidIntrinsic, "fiber start: the target is not an unstarted fiber of the caller");
    // Isolate cancellation can run the target first, to unwind it.
    if (target->status != FiberStatus::Runnable) {
      target->startableBy = -1;
      return Step::Continue;
    }
    // Its spawn made it a task, and it has not run since.
    if (!c.runQueue.removeTask(targetId))
      trap(TrapCode::InvalidIntrinsic, "fiber start: the target is not in the ready queue");
    target->startableBy = -1;
    target->startedBy = c.fiber.id;
    c.fiber.blockedPc = c.instPc;
    c.runQueue.addFirst(targetId);
    c.driveResult.stop = FiberStop::Handoff;
    return Step::Stop;
  }
};

// Whether owner already waits, through other fibers, for waiting.
inline bool createsFiberWaitCycle(int32_t waiting, int32_t owner,
    const FiberTable& fibers) {
  for (std::size_t traversed = 0; traversed <= fibers.size(); ++traversed) {
    metering::visitGraphNode();
    if (owner == waiting) return true;
    if (owner < 0 || static_cast<std::size_t>(owner) >= fibers.size()) return false;
    const auto* fiber = fibers[static_cast<std::size_t>(owner)].get();
    if (!fiber || fiber->status != FiberStatus::Blocked ||
        (fiber->waitKind != FiberWaitKind::Join && fiber->waitKind != FiberWaitKind::Reaction)) return false;
    owner = fiber->waitOwnerFiber;
  }
  return true;
}

class FiberAwaitHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    // VM-FIBER-005(5): this await gives up its turn even when the target has stopped.
    const bool takesTurn = v.args.id == static_cast<uint16_t>(IntrinsicId::FiberAwaitTurn);
    return join(v.arg(0), takesTurn, nullptr);
  }

  // spec: VM-FIBER-005(7). A settled await still takes its turn.
  Step join(int32_t targetId, bool takesTurn, const std::shared_ptr<TaskState>& task) {
    if (task && task->settled) {
      if (task->fault) {
        if (takesTurn) {
          c.fiber.joinFault = *task->fault;
          c.fiber.joinedTask = task;
          c.fiber.blockedPc = c.instPc;
        } else {
          c.fibers.unobserved.erase(targetId);
          if (auto result = deliverFault(task->report, c.fiber, *task->fault, c.instPc, c.unwind))
            return c.fault(std::move(*result));
        }
      }
      return takesTurn ? yieldTurn() : Step::Continue;
    }
    if (targetId < 0 || static_cast<std::size_t>(targetId) >= c.fibers.size())
      trap(TrapCode::InvalidIntrinsic, "invalid fiber id");
    if (targetId == c.fiber.id)
      trap(TrapCode::InvalidIntrinsic, "invalid self join");
    auto* target = c.fibers[static_cast<std::size_t>(targetId)].get();
    if (!target || task != target->task)
      trap(TrapCode::InvalidIntrinsic, "invalid fiber id");
    if (target->status == FiberStatus::Finished) {
      if (!v.setResult(target->result))
        trap(TrapCode::InvalidReg, "invalid reg r0");
      return takesTurn ? yieldTurn() : Step::Continue;
    } else if (target->status == FiberStatus::Faulted) {
      if (takesTurn && target->fault) {
        // As wakeJoiners leaves a joiner: the fault is delivered, and so
        // observed, when this fiber next runs (VM-FIBER-011(1)).
        c.fiber.joinFault = *target->fault;
        c.fiber.joinFaultFiber = targetId;
        c.fiber.blockedPc = c.instPc;
        return yieldTurn();
      }
      if (target->fault) {
        if (auto result = rethrowJoinedFault(*target, c.fiber, *target->fault, c.instPc, c.unwind))
          return c.fault(std::move(*result));
        return Step::Continue;
      }
      trap(TrapCode::InvalidIntrinsic, "join failed: the fiber faulted without a fault");
    } else {
      if (createsFiberWaitCycle(c.fiber.id, targetId, c.fibers)) {
        c.fiber.discardPendingThrow();
        VmException exception{};
        exception.code = runtimeCodeOf(TrapCode::AssertFail);
        exception.throwPc = c.instPc;
        exception.throwModule = c.frame.moduleIndex;
        exception.throwFuncId = c.frame.funcId;
        exception.throwFrameId = c.fiber.ensureFrameId(c.frame.frameId);
        exception.message =
            std::make_shared<const std::string>("fiber join depends on its own completion");
        if (const auto* span = lookupSpan(v.fn, c.instPc)) exception.throwSpan = *span;
        c.fiber.pending = std::move(exception);
        CallFrame::UnwindState unwind{};
        if (auto result = ::caldril::vm::unwindFrom(c.fiber.stack.size() - 1, c.instPc, unwind, c.unwind)) return c.fault(*result);
        return Step::Continue;
      }
      c.fiber.status = FiberStatus::Blocked;
      c.fiber.blockedPc = c.instPc;
      c.fiber.waitKind = FiberWaitKind::Join;
      c.fiber.waitOwnerFiber = targetId;
      ++c.fiber.waitGeneration;
      target->joinWaiters.push_back(c.fiber.id);
      c.driveResult.stop = FiberStop::Blocked;
      return Step::Stop;
    }
  }

private:
  Step yieldTurn() {
    c.driveResult.stop = FiberStop::Turn;
    return Step::Stop;
  }
};

} // namespace caldril::vm::intrinsics
