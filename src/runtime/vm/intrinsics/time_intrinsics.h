#pragma once

#include <algorithm>
#include <chrono>
#include "intrinsic_handler.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/memory/handles.h"

namespace caldril::vm::intrinsics {

// A real timer reveals host time even without reading a clock directly, so
// @timer_wait_ms requires clock:invoke, as other real-time operations do. The table declares the grant and the dispatch checks it before
// this runs (caldril-contracts/intrinsics.json; INTRINSIC-004(3)).
//
// It always parks, so a timer already due still waits for the ready jobs.
class TimerWaitHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  // spec: VM-FIBER-009(1), VM-FIBER-009(4)
  Step execute() override {
    const auto durationMs = v.arg(0);
    c.fiber.status = FiberStatus::Blocked;
    c.fiber.blockedPc = c.instPc;
    c.fiber.waitKind = FiberWaitKind::Timer;
    c.fiber.wakeDeadline = std::chrono::steady_clock::now() +
                           std::chrono::milliseconds(std::max(durationMs, 0));
    ++c.fiber.waitGeneration;
    c.driveResult.stop = FiberStop::Blocked;
    return Step::Stop;
  }
};

} // namespace caldril::vm::intrinsics
