// Task faults: what becomes of a fiber's unhandled exception.
//
// A non-entry fiber whose exception escapes faults (VM-FIBER-004(1)). Its
// report, the one the unwinder built, is kept on the fiber. A join that names
// the fiber delivers the original fault as a catchable exception. A fault no join delivers fails the run
// once the scheduler quiesces (VM-FIBER-003(3), VM-FIBER-011).

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_fibers.h"

namespace caldril::vm {

struct UnwindContext;

// The causal stack extends across a join before either fiber unwinds.
std::shared_ptr<const VmAsyncTrapStack> appendAwaitingStack(
    const VmExecResult& report, const Fiber& joiner, uint32_t pc);

std::optional<VmExecResult> deliverFault(const std::shared_ptr<const VmExecResult>& report,
    Fiber& joiner, VmException fault, uint32_t pc, UnwindContext& unwind);

// Deliver the original exception at the await instruction through the joiner's
// handlers. An unhandled result faults the joiner at the original raise site.
std::optional<VmExecResult> rethrowJoinedFault(Fiber& target, Fiber& joiner,
                                             VmException fault, uint32_t pc,
                                             UnwindContext& unwind);

// The run's outcome when a listed fault was never delivered: the first such
// fault's report, followed by "fiber <id> faulted and was never joined" and,
// when others were not delivered either, "(<n> more unjoined faults)".
// Faults are listed in the order the scheduler recorded them.
std::optional<VmExecResult> unjoinedFaultOutcome(
    const std::vector<int32_t>& faults,
    const FiberTable& fibers);

} // namespace caldril::vm
