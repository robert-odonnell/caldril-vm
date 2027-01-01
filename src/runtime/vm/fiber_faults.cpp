// Task faults: see fiber_faults.h.

#include "runtime/vm/fiber_faults.h"

#include <string>
#include <utility>

#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/vm_traps.h"
#include "runtime/vm/vm_unwind.h"

namespace caldril::vm {

// spec: VM-DIAG-007(4)
std::shared_ptr<const VmAsyncTrapStack> appendAwaitingStack(
    const VmExecResult& report, const Fiber& joiner, uint32_t pc) {
  if (report.asyncStack && report.asyncStack->truncated)
    return report.asyncStack;
  auto stack = std::make_shared<VmAsyncTrapStack>();
  auto append = [&](VmTrapFrame frame) {
    if (stack->frames.size() == kTrapReportFrames) {
      stack->truncated = true;
      return false;
    }
    stack->frames.push_back(frame);
    return true;
  };
  if (report.asyncStack) {
    stack->frames = report.asyncStack->frames;
  } else {
    for (const auto& frame : report.stack)
      if (!append({frame.moduleIndex, frame.funcId, frame.pc, {}}))
        break;
  }
  if (!stack->truncated) {
    bool atJoin = true;
    for (auto it = joiner.stack.rbegin(); it != joiner.stack.rend(); ++it) {
      const auto& frame = *it;
      if (!append({frame.moduleIndex, frame.funcId,
                   atJoin ? pc : frame.hasLastPc ? frame.lastPc : frame.pc,
                   atJoin ? std::optional(frame.pc) : std::nullopt}))
        break;
      atJoin = false;
    }
  }
  return stack;
}

// spec: VM-EXEC-014(2)
std::optional<VmExecResult> rethrowJoinedFault(Fiber& target, Fiber& joiner,
                                             VmException fault, uint32_t pc,
                                             UnwindContext& unwind) {
  target.faultObserved = true;
  return deliverFault(target.faultReport, joiner, std::move(fault), pc, unwind);
}

std::optional<VmExecResult> deliverFault(const std::shared_ptr<const VmExecResult>& report,
    Fiber& joiner, VmException fault, uint32_t pc, UnwindContext& unwind) {
  joiner.discardPendingThrow();
  fault.raisedInAnotherFiber = true;
  if (report)
    fault.asyncStack = appendAwaitingStack(*report, joiner, pc);
  joiner.pending = std::move(fault);
  return unwindFrom(joiner.stack.size() - 1, pc, {}, unwind);
}

std::optional<VmExecResult> unjoinedFaultOutcome(
    const std::vector<int32_t>& faults,
    const FiberTable& fibers) {
  std::shared_ptr<const VmExecResult> first;
  int32_t firstId = -1;
  std::size_t others = 0;
  for (const auto id : faults) {
    if (id < 0 || static_cast<std::size_t>(id) >= fibers.size()) continue;
    const auto& worker = fibers[id];
    const auto task = fibers.unobserved.find(id);
    auto report = task != fibers.unobserved.end() ? task->second :
        worker && !worker->faultObserved ? worker->faultReport : nullptr;
    if (!report) continue;
    if (!first) {
      first = report;
      firstId = id;
    } else ++others;
  }
  if (!first)
    return std::nullopt;
  VmExecResult outcome = *first;
  outcome.trapped = true;
  outcome.cancelled = false;
  outcome.value = 0;
  outcome.returnCell = 0;
  outcome.notes.push_back(VmReportNote{
      "fiber " + std::to_string(firstId) + " faulted and was never joined", std::nullopt});
  if (others != 0) {
    outcome.notes.push_back(VmReportNote{
        "(" + std::to_string(others) + (others == 1 ? " more unjoined fault)" : " more unjoined faults)"),
        std::nullopt});
  }
  return outcome;
}

} // namespace caldril::vm
