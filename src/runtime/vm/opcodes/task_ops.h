#pragma once

#include "runtime/vm/opcodes/call_ops.h"

namespace caldril::vm::opcodes {

// spec: VM-FIBER-006(7). A receipt is private to the actual heap object.
// Validate its generation and the declared base even on a second await.
class TaskHandler : public CallIntrinsicHandler {
public:
  using CallIntrinsicHandler::CallIntrinsicHandler;

  Step execute(const DecodedInst& inst, uint32_t pc) override {
    validateReg(inst.a, pc);
    if (inst.op == Op::AWAIT) {
      auto task = receipt(inst.a, pc);
      if (inst.imm8 > 1) trap(pc, TrapCode::InvalidIntrinsic, "invalid await mode");
      return withContext(0, 0, pc, [&](auto& v, auto& c) {
        return intrinsics::FiberAwaitHandler(v, c).join(task->id, inst.imm8 != 0, task);
      });
    }
    validateReg(inst.b, pc);
    if (inst.op == Op::TASK_ID) {
      frame.regs[inst.a] = receipt(inst.b, pc)->id;
      return Step::Continue;
    }
    if (inst.op == Op::TASK_VIEW) {
      auto source = receipt(inst.b, pc);
      receipt(inst.a, pc, true) = std::move(source);
      return Step::Continue;
    }
    receipt(inst.a, pc, true);
    return withContext(0, 0, pc, [&](auto& v, auto& c) {
      const auto spawned = intrinsics::FiberSpawnHandler(v, c).spawn(cellI32(frame.regs[inst.b]), 0, nullptr, true);
      if (spawned != Step::Continue) return spawned;
      auto& worker = *c.fibers.back();
      bind(worker, inst.a, pc);
      worker.startableBy = c.fiber.id;
      return intrinsics::FiberStartHandler(v, c).start(worker.id);
    });
  }

protected:
  std::shared_ptr<TaskState>& receipt(uint16_t reg, uint32_t pc, bool fresh = false) {
    const auto type = operandType(reg);
    const auto* base = runtimeTypeDescriptor(ctx.program, type);
    uint32_t token = 0;
    HandleError error{};
    IMemoryManager::ObjectView view{};
    if (!parseObjectHandle(cellI32(frame.regs[reg]), token, error) ||
        !ctx.memory.tryGetObject(token, view))
      trap(pc, TrapCode::InvalidHandle, "invalid task handle");
    auto* slot = ctx.memory.taskSlot(token);
    if (!slot || !base || base->role != RmodIntrinsicTypeRole::Task ||
        !classAssignableTo(ctx.program, view.typeId, type) || static_cast<bool>(*slot) == fresh)
      trap(pc, TrapCode::TypeMismatch, "invalid task binding");
    return *slot;
  }

  void bind(Fiber& worker, uint16_t reg, uint32_t pc) {
    auto task = std::make_shared<TaskState>();
    task->id = worker.id;
    task->seal = worker.settlementSeal;
    receipt(reg, pc, true) = task;
    worker.task = std::move(task);
    worker.taskHandle = cellI32(frame.regs[reg]);
  }

  bool typed(uint16_t reg) const {
    return reg < fn.regTypes.size() && fn.regTypes[reg] == VmValueType::Object;
  }
};

// VM-FIBER-006(4), VM-CAP-002. These capabilities use odd, never-reissued
// values. Ordinary authority-table bindings have generation zero. Copying a
// resolver environment across an isolate boundary therefore cannot re-mint it.
class FiberCompletionHandler final : public TaskHandler {
public:
  using TaskHandler::TaskHandler;

  Step execute(const DecodedInst& inst, uint32_t pc) override {
    const bool forward = inst.op == Op::FIBER_FORWARD_FAULT;
    const bool claim = inst.op == Op::FIBER_CLAIM || forward;
    validateReg(inst.a, pc);
    validateReg(inst.b, pc);
    if (claim)
      validateReg(inst.c, pc);
    if (!ctx.schedulerFaults)
      trap(pc, TrapCode::InvalidIntrinsic, "deferred task outside scheduler");
    if (inst.op == Op::FIBER_PENDING) {
      if (ctx.fibers.size() > static_cast<size_t>(INT32_MAX))
        trap(pc, TrapCode::BudgetExhausted, "fiber identity exhausted");
      if (inst.a == inst.b)
        trap(pc, TrapCode::InvalidIntrinsic, "invalid deferred task allocation");
      if (typed(inst.a)) receipt(inst.a, pc, true);
      auto task = std::make_unique<Fiber>();
      task->id = static_cast<int32_t>(ctx.fibers.size());
      task->status = FiberStatus::Blocked;
      task->waitKind = FiberWaitKind::PendingCompletion;
      if (!ctx.isolate.chargeBudget(BudgetResource::Fibers, 1))
        trap(pc, TrapCode::BudgetExhausted, "deferred task: live-fiber budget exhausted");
      try {
        // Zero marks exhaustion. Saturation prevents wraparound even when
        // several isolates allocate their last available seals concurrently.
        static std::atomic<uint32_t> next{1};
        auto seal = next.load(std::memory_order_relaxed);
        do {
          if (!seal)
            trap(pc, TrapCode::BudgetExhausted, "settlement capability space exhausted");
        } while (!next.compare_exchange_weak(seal, seal == UINT32_MAX ? 0 : seal + 2,
                                             std::memory_order_relaxed));
        task->settlementSeal = seal;
        task->budgetCharged = true;
        ctx.fibers.push_back(std::move(task));
      } catch (...) {
        ctx.isolate.releaseBudget(BudgetResource::Fibers, 1);
        throw;
      }
      auto& created = *ctx.fibers.back();
      if (typed(inst.a)) bind(created, inst.a, pc);
      else frame.regs[inst.a] = created.id;
      frame.regs[inst.b] = created.settlementSeal;
      metering::allocated();
      return Step::Continue;
    }
    const auto reg = claim ? inst.b : inst.a;
    auto state = typed(reg) ? receipt(reg, pc) : nullptr;
    const auto id = state ? state->id : cellI32(frame.regs[reg]);
    const auto seal = static_cast<uint32_t>(frame.regs[claim ? inst.c : inst.b]);
    if (state && state->settled && seal && seal == state->seal) {
      if (inst.op == Op::FIBER_CLAIM) {
        frame.regs[inst.a] = 0;
        return Step::Continue;
      }
      if (forward) return forwardFault(nullptr, state, inst, pc);
      trap(pc, TrapCode::InvalidIntrinsic, "deferred task has no outstanding claim");
    }
    if (!seal || id <= 0 || static_cast<size_t>(id) >= ctx.fibers.size() ||
        !ctx.fibers[id] || ctx.fibers[id]->task != state || ctx.fibers[id]->settlementSeal != seal)
      trap(pc, TrapCode::InvalidCapability, "invalid deferred task settlement capability");
    auto& task = *ctx.fibers[id];
    if (forward)
      return forwardFault(&task, state, inst, pc);
    if (claim) {
      frame.regs[inst.a] = task.settlementClaimed ? 0 : 1;
      task.settlementClaimed = true;
      return Step::Continue;
    }
    if (!task.settlementClaimed || task.waitKind != FiberWaitKind::PendingCompletion ||
        task.status != FiberStatus::Blocked)
      trap(pc, TrapCode::InvalidIntrinsic, "deferred task has no outstanding claim");
    const bool reject = inst.op == Op::FIBER_REJECT;
    if (reject) {
      const auto* caught = frame.caught();
      if (!caught || caught->kind != VmExceptionKind::Throw)
        trap(pc, TrapCode::InvalidIntrinsic, "task rejection requires a caught exception");
      auto report = std::make_shared<const VmExecResult>(unwindCtx.runner->unhandledAt(*caught, caught->message
          ? *caught->message : unwindCtx.runner->unhandledReason(caught->code)));
      ctx.fibers.record(*ctx.schedulerFaults, id);
      task.fault = *caught;
      task.faultReport = std::move(report);
    }
    finishCompletion(task, reject);
    return Step::Continue;
  }

private:
  // VM-FIBER-006(5). Inspect only this reaction's own terminal source. A private
  // code never enters a guest register. Validate the entire operation before observation.
  Step forwardFault(Fiber* target, const std::shared_ptr<TaskState>& destination,
                    const DecodedInst& inst, uint32_t pc) {
    const auto sourceId = fiber.reactionSource;
    const auto& state = fiber.reactionTask;
    auto* source = sourceId >= 0 ? ctx.fibers[sourceId].get() : nullptr;
    if (state ? !state->settled || state == destination :
        !source || source == target ||
        (source->status != FiberStatus::Finished && source->status != FiberStatus::Faulted))
      trap(pc, TrapCode::InvalidIntrinsic, "fault forwarding requires an unused reaction source");
    const auto* fault = state ? state->fault.get() : source->fault ? &*source->fault : nullptr;
    auto report = state ? state->report : source->faultReport;
    const auto handled = resolveCodeOperand(ctx.program, frame.moduleIndex, static_cast<uint16_t>(inst.uimm));
    if (inst.uimm > 0x1ffffu || !handled)
      trap(pc, TrapCode::InvalidIntrinsic, "invalid fault forwarding code or mode");
    const bool claimed = (inst.uimm & 0x10000u) != 0;
    const bool alreadyClaimed = !target || target->settlementClaimed;
    const bool completionPending = target && target->status == FiberStatus::Blocked && target->waitKind == FiberWaitKind::PendingCompletion;
    if ((claimed && !alreadyClaimed) || ((claimed || !alreadyClaimed) && !completionPending))
      trap(pc, TrapCode::InvalidIntrinsic, "fault forwarding has no outstanding completion");
    if ((!state && source->status == FiberStatus::Faulted && !fault) ||
        (fault && (fault->kind != VmExceptionKind::Throw || !report)))
      trap(pc, TrapCode::InvalidIntrinsic, "reaction source has no soft fault report");
    const bool foreign = fault && fault->code != handled;
    if (foreign) {
      if (target && (claimed || !alreadyClaimed)) {
        ctx.fibers.record(*ctx.schedulerFaults, target->id);
        target->faultReport = report;
        target->fault = *fault;
        target->settlementClaimed = true;
        finishCompletion(*target, true);
      }
      if (state) ctx.fibers.unobserved.erase(state->id);
      else source->faultObserved = true;
    }
    fiber.reactionSource = -1;
    fiber.reactionTask.reset();
    frame.regs[inst.a] = foreign ? 1 : 0;
    return Step::Continue;
  }

  void finishCompletion(Fiber& task, bool reject) {
    task.status = reject ? FiberStatus::Faulted : FiberStatus::Finished;
    task.waitKind = FiberWaitKind::None;
    task.budgetCharged = false;
    ctx.isolate.releaseBudget(BudgetResource::Fibers, 1);
    ctx.fibers.publish(task);
    wakeJoiners(task, reject, ctx.fibers, ctx.runQueue);
    ctx.fibers.retire(task);
  }
};

class FiberReactHandler final : public TaskHandler {
public:
  using TaskHandler::TaskHandler;

  Step execute(const DecodedInst& inst, uint32_t pc) override {
    validateReg(inst.a, pc);
    validateReg(inst.b, pc);
    validateReg(inst.c, pc);
    if (typed(inst.a)) {
      receipt(inst.a, pc, true);
      auto state = receipt(inst.b, pc);
      auto* sourceFiber = ctx.fibers[state->id].get();
      if (!state->settled && (!sourceFiber || sourceFiber->task != state))
        trap(pc, TrapCode::InvalidIntrinsic, "missing reaction source");
      return withContext(0, 0, pc, [&](auto& v, auto& c) {
        auto step = intrinsics::FiberSpawnHandler(v, c).spawn(cellI32(frame.regs[inst.c]), 0,
                                                              sourceFiber, true, state);
        bind(*c.fibers.back(), inst.a, pc);
        return step;
      });
    }
    const auto source = cellI32(frame.regs[inst.b]);
    if (source < 0 || static_cast<size_t>(source) >= ctx.fibers.size() || !ctx.fibers[source] || ctx.fibers[source]->task)
      trap(pc, TrapCode::InvalidIntrinsic, "invalid reaction source fiber");
    return withContext(0, 0, pc, [&](auto& v, auto& c) {
      return intrinsics::FiberSpawnHandler(v, c).spawn(cellI32(frame.regs[inst.c]), inst.a, ctx.fibers[source].get());
    });
  }
};

} // namespace caldril::vm::opcodes
