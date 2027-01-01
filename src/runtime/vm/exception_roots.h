// The collector's view of a fiber's completed values and exceptions
// (VM-GC-007(3)).
//
// A thrown payload is a traced root wherever a VmException is held: the
// fiber's pending, faulted and joined exceptions and the payload
// @trap_set_payload left pending; each frame's caught exception, every
// handler's caught exception, the exception a finally suspended, and both
// exceptions of every suspended finally. All three root builders (the
// executor's two and a spawned isolate's) call appendFiberRoots, so no
// holder is missed in any isolate.

#pragma once

#include <optional>

#include "runtime/vm/work_meter.h"
#include "runtime/vm/memory/root_set.h"
#include "runtime/vm/preparation_work.h"
#include "runtime/vm/vm_cell.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/vm_fibers.h"

namespace caldril::vm {

// Only a positive value can name a heap slot (VM-VAL-003(1)); the rest are
// left out, so a stopped fiber's empty records cost a collection nothing.
inline void appendExceptionPayload(const std::optional<VmException>& exception, RootSetView& roots) {
  if (exception && cellI32(exception->payload) > 0)
    roots.retainedReferences.push_back(cellI32(exception->payload));
}

inline void appendFiberRoots(const Fiber& fiber, RootSetView& roots) {
  // spec: VM-GC-007(4). A worker can drop the last guest reference.
  if (fiber.taskHandle) roots.retainedReferences.push_back(fiber.taskHandle);
  if (fiber.reactionTask && fiber.reactionTask->fault)
    roots.retainedReferences.push_back(cellI32(fiber.reactionTask->fault->payload));
  // A completed result outlives its typed frame.
  const auto result = cellI32(fiber.resultCell);
  if (result > 0) {
    if (fiber.resultIsRef) roots.retainedReferences.push_back(result);
    else roots.opaqueIdentities.push_back(result);
  }
  for (const auto* exception : {&fiber.pending, &fiber.fault, &fiber.joinFault})
    appendExceptionPayload(*exception, roots);
  if (cellI32(fiber.pendingThrowPayload) > 0)
    roots.retainedReferences.push_back(cellI32(fiber.pendingThrowPayload));
  for (const auto& frame : fiber.stack) {
    if (frame.providerReceiver != 0)
      roots.retainedReferences.push_back(frame.providerReceiver);
    PreparationWork::debit(1);
    if (!frame.exceptions)
      continue;
    const auto& held = *frame.exceptions;
    PreparationWork::debit(held.caughtByHandler.size() + held.unwindStack.size());
    appendExceptionPayload(held.caught, roots);
    for (const auto& [handlerPc, caught] : held.caughtByHandler) {
      (void)handlerPc;
      if (cellI32(caught.payload) > 0)
        roots.retainedReferences.push_back(cellI32(caught.payload));
    }
    appendExceptionPayload(held.unwindException, roots);
    appendExceptionPayload(held.unwindCaughtAtEntry, roots);
    for (const auto& suspended : held.unwindStack) {
      appendExceptionPayload(suspended.exception, roots);
      appendExceptionPayload(suspended.caughtAtEntry, roots);
    }
  }
}

} // namespace caldril::vm
