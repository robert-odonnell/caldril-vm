// VM Exception Handling and Unwinding
//
// This file implements exception handling mechanics for the Caldril VM:
// - HandlerMatch: Result of searching for an exception handler
// - findHandler: Searches for an appropriate catch/finally handler
// - unwindFrom: Unwinds the stack to find a handler for an exception

#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/vm_unwind.h"
#include "runtime/vm/error_codes.h"
#include <algorithm>
#include <limits>

namespace caldril::vm {

namespace {

bool logicalRegionContains(
    const VmFunction& fn,
    uint16_t matchedRegion,
    uint32_t pc) {
  if (matchedRegion >= fn.tryRegions.size())
    return false;
  const auto& matched = fn.tryRegions[matchedRegion];
  for (const auto& region : fn.tryRegions) {
    metering::visitGraphNode();
    if (region.handlerStart == matched.handlerStart &&
        region.handlerCount == matched.handlerCount &&
        pc >= region.startPc && pc < region.endPc) {
      return true;
    }
  }
  return false;
}

void abandonExitedFinalizers(
    CallFrame& frame,
    const VmFunction& fn,
    uint16_t matchedRegion) {
  while (frame.finallyActive() &&
         logicalRegionContains(fn, matchedRegion, frame.exceptions->unwind.boundaryPc)) {
    frame.abandonFinally();
  }
}

} // namespace

// Find an exception handler for the given PC and trap code
HandlerMatch findHandler(const VmFunction& fn, uint32_t pc, uint32_t code,
                        bool catchable,
                        const CallFrame::UnwindState& unwind) {
  HandlerMatch match{};
  std::vector<std::size_t> orderedRegions;
  orderedRegions.reserve(fn.tryRegions.size());
  for (std::size_t index = 0; index < fn.tryRegions.size(); ++index) {
    metering::visitGraphNode();
    if (index > std::numeric_limits<uint16_t>::max())
      break;
    const auto& region = fn.tryRegions[index];
    if (pc >= region.startPc && pc < region.endPc)
      orderedRegions.push_back(index);
  }

  // Range specificity defines lexical nesting. Exact range ties retain RMOD
  // table order, which lets producers describe otherwise indistinguishable
  // inner-to-outer regions without another wire-format field.
  const auto earlier = [&](std::size_t leftIndex, std::size_t rightIndex) {
    metering::visitGraphNode();
    const auto& left = fn.tryRegions[leftIndex];
    const auto& right = fn.tryRegions[rightIndex];
    if (left.startPc != right.startPc)
      return left.startPc > right.startPc;
    if (left.endPc != right.endPc)
      return left.endPc < right.endPc;
    return leftIndex < rightIndex;
  };
  // Heap order uses a fixed comparison sequence on every host.
  const auto sift = [&](std::size_t root, std::size_t size) {
    while (root < size / 2) {
      auto child = root * 2 + 1;
      if (child + 1 < size && earlier(orderedRegions[child], orderedRegions[child + 1]))
        ++child;
      if (!earlier(orderedRegions[root], orderedRegions[child]))
        break;
      std::swap(orderedRegions[root], orderedRegions[child]);
      root = child;
    }
  };
  for (auto i = orderedRegions.size() / 2; i > 0; --i)
    sift(i - 1, orderedRegions.size());
  for (auto i = orderedRegions.size(); i > 1; --i) {
    std::swap(orderedRegions.front(), orderedRegions[i - 1]);
    sift(0, i - 1);
  }

  // During END_FINALLY, skipRegion is a cursor rather than a one-element
  // exclusion. Searching only the regions after it prevents an already-run
  // inner handler from being selected again while the same throw unwinds.
  bool canSearch = !unwind.hasSkipRegion;
  for (const auto regionIndex : orderedRegions) {
    metering::visitGraphNode();
    if (!canSearch) {
      if (regionIndex == unwind.skipRegion)
        canSearch = true;
      continue;
    }

    const auto& region = fn.tryRegions[regionIndex];
    if (unwind.hasSkipRegion && unwind.skipRegion < fn.tryRegions.size()) {
      const auto& skipped = fn.tryRegions[unwind.skipRegion];
      if (region.handlerStart == skipped.handlerStart &&
          region.handlerCount == skipped.handlerCount)
        continue;
    }
    VmFunction::VmHandler finallyHandler{};
    bool hasFinally = false;
    const auto handlerStart = static_cast<std::size_t>(region.handlerStart);
    const auto handlerEnd = handlerStart + region.handlerCount;
    for (std::size_t index = handlerStart;
         index < handlerEnd && index < fn.handlers.size(); ++index) {
           metering::visitGraphNode();
      const auto& handler = fn.handlers[index];
      if (handler.kind == VmFunction::HandlerKind::Catch) {
        // spec: VM-TRAP-005(1) — a catch matches exactly one code identity,
        // resolved once at load (VM-LOAD-017(4)).
        // A handler of an unlinked in-memory function names a catalogue
        // code directly; a program code operand never matches unresolved.
        const auto handlerCode = handler.catchRuntimeCode != 0
            ? handler.catchRuntimeCode
            : (handler.catchCode < kFirstProgramCodeOperand ? handler.catchCode : 0u);
        if (catchable && handlerCode != 0 && handlerCode == code) {
          match.handler = handler;
          match.regionIndex = static_cast<uint16_t>(regionIndex);
          match.found = true;
          return match;
        }
      } else if (handler.kind == VmFunction::HandlerKind::Finally) {
        finallyHandler = handler;
        hasFinally = true;
      }
    }

    // VM-CONF-006(5): only leave through finally after finding no catch here.
    if (hasFinally) {
      match.handler = finallyHandler;
      match.regionIndex = static_cast<uint16_t>(regionIndex);
      match.found = true;
      return match;
    }
  }

  return match;
}

// Unwind the stack starting from a given frame, searching for an exception handler
// Returns std::nullopt if a handler was found and execution should continue,
// or VmExecResult if the exception was unhandled and execution should trap.
// spec: VM-TRAP-010(1), VM-TRAP-010(3)
std::optional<VmExecResult> unwindFrom(std::size_t frameIndex, uint32_t pc,
                                       CallFrame::UnwindState unwind,
                                       UnwindContext& ctx) {
  // Helper to create a trap result for unhandled exceptions
  auto trapUnhandled = [&](uint32_t cursorPc, uint16_t cursorModule,
                           uint16_t cursorFuncId) -> VmExecResult {
    if (ctx.pending &&
        ctx.pending->kind == VmExceptionKind::IsolateCancellation) {
      VmExecResult result;
      result.cancelled = true;
      return result;
    }
    if (!ctx.pending) {
      return ctx.runner->trapAt(cursorPc, TrapCode::InvalidIntrinsic,
                                ctx.runner->unhandledReason(runtimeCodeOf(TrapCode::InvalidIntrinsic)));
    }
    (void)cursorModule;
    (void)cursorFuncId;
    const auto& exception = *ctx.pending;
    // A trap that carries a message reports it (VM-TRAP-012).
    // Rendering an unhandled exception materializes the message in its report.
    if (exception.message)
      metering::copyBytes(exception.message->size());
    auto reason = exception.message
        ? *exception.message
        : ctx.runner->unhandledReason(exception.code);

    // Look up the module where the exception originated
    const auto* trapModulePtr = exception.throwModule < ctx.program.modules.size()
        ? ctx.program.modules[exception.throwModule].image
        : nullptr;
    if (!trapModulePtr || exception.throwFuncId >= trapModulePtr->functions.size()) {
      VmExecResult result;
      result.trapped = true;
      result.code = catalogueCodeOf(exception.code);
      if (isProgramRuntimeCode(exception.code))
        result.codeName = runtimeCodeName(ctx.program, exception.code);
      result.trapMsg = "vm.trap: " + reason + " at pc=0x" + hexPc(exception.throwPc);
      return result;
    }

    return ctx.runner->unhandledAt(exception, std::move(reason));
  };

  // Walk up the stack looking for a handler
  std::size_t cursor = frameIndex;
  uint32_t cursorPc = pc;

  while (true) {
    if (cursor >= ctx.stack.size())
      break;

    metering::visitGraphNode();
    const auto& frame = ctx.stack[cursor];
    const auto* frameModule = ctx.runner->moduleForFrame(frame);
    if (!frameModule || frame.funcId >= frameModule->functions.size())
      break;

    const auto& fn = frameModule->functions[frame.funcId];

    // Try to find a handler in this frame
    const bool catchable = !ctx.pending ||
        ctx.pending->kind == VmExceptionKind::Throw;
    const auto match = findHandler(
        fn,
        cursorPc,
        ctx.pending ? ctx.pending->code : 0u,
        catchable,
        unwind);

    if (match.found) {
      // Found a handler - truncate the stack to this frame
      if (cursor + 1 < ctx.stack.size())
        ctx.stack.resize(cursor + 1);

      auto& targetFrame = ctx.stack.back();
      abandonExitedFinalizers(targetFrame, fn, match.regionIndex);

      if (match.handler.kind == VmFunction::HandlerKind::Catch) {
        // Catch handler: r0 carries nothing load-bearing; r1 the catalogue
        // ordinal, or ProgramCode for a program code, so a program never
        // observes a runtime code id. The payload is read
        // with @trap_payload (VM-TRAP-012(3)).
        if (targetFrame.regs.size() > 0) {
          targetFrame.regs[0] = 0;
        }
        if (targetFrame.regs.size() > 1) {
          targetFrame.regs[1] = static_cast<int32_t>(
              catalogueCodeOf(ctx.pending ? ctx.pending->code : 0u));
        }

        // A catch nested inside an active finally preserves that finally's
        // continuation. A catch outside it discarded the context above.
        targetFrame.pc = match.handler.handlerPc;
        auto& exceptions = targetFrame.exceptionState();
        exceptions.caught = ctx.pending;
        if (ctx.pending) {
          exceptions.caughtByHandler.insert_or_assign(
              match.handler.handlerPc,
              *ctx.pending);
        } else {
          exceptions.caughtByHandler.erase(match.handler.handlerPc);
        }
        ctx.pending.reset();
        return std::nullopt;
      }

      // Suspend the exception while the finally body executes, so a nested
      // throw/catch cannot overwrite the exception currently being unwound.
      CallFrame::UnwindState next{};
      next.resumeIsThrow = true;
      next.originPc = cursorPc;
      next.boundaryPc = match.handler.handlerPc;
      next.skipRegion = match.regionIndex;
      next.hasSkipRegion = true;
      auto exception = std::move(ctx.pending);
      ctx.pending.reset();
      targetFrame.enterFinally(next, std::move(exception));
      targetFrame.pc = match.handler.handlerPc;
      return std::nullopt;
    }

    // No handler found in this frame. A module initializer's frame is a
    // barrier: its exception never reaches the entry frame below it, which
    // has not started (VM-EXEC-016(3)).
    if (cursor == 0 || frame.moduleInitializer) {
      // Reached the top of the stack without finding a handler
      return trapUnhandled(cursorPc, frame.moduleIndex, frame.funcId);
    }

    // Move to the caller's frame
    cursor -= 1;
    const auto& caller = ctx.stack[cursor];
    cursorPc = caller.hasLastPc ? caller.lastPc : caller.pc;
    unwind = {}; // Clear skip region when moving to a new frame
  }

  // Exhausted the stack without finding a handler
  return trapUnhandled(cursorPc, 0, 0);
}

} // namespace caldril::vm
