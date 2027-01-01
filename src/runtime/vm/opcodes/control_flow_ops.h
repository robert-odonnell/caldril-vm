#pragma once

#include "runtime/vm/opcodes/call_conversion.h"

#include "runtime/vm/error_codes.h"

#include "runtime/vm/opcodes/opcode_handler.h"
#include "runtime/vm/module_initialization.h"
#include "runtime/vm/preparation_work.h"
#include "runtime/vm/vm_unwind.h"
#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>
#include <vector>

namespace caldril::vm::opcodes {

// Control Flow Operations

class BrHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  // spec: VM-EXEC-009(1)
  Step execute(const DecodedInst& inst, uint32_t instPc) override {
      const auto rel = inst.imm;
      const auto next = static_cast<int64_t>(inst.nextPc);
      const auto target = next + rel;
      if (target < 0 || target >= static_cast<int64_t>(fn.code.size()))
        trap(instPc, TrapCode::BadBranch, "branch out of range");
      frame.pc = static_cast<uint32_t>(target);
      return Step::Continue;
  }
};

class BrFalseHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  // spec: VM-EXEC-009(1), VM-EXEC-009(2), VM-EXEC-010(1), VM-EXEC-010(2)
  Step execute(const DecodedInst& inst, uint32_t instPc) override {
      const auto rc = inst.a;
      const auto rel = inst.imm;
      if (rc >= frame.regs.size())
        trap(instPc, TrapCode::InvalidReg,
                    "invalid reg r" + std::to_string(rc));
      const auto cond = cellI32(frame.regs[rc]) != 0;
      if (!cond) {
        const auto next = static_cast<int64_t>(inst.nextPc);
        const auto target = next + rel;
        if (target < 0 || target >= static_cast<int64_t>(fn.code.size()))
          trap(instPc, TrapCode::BadBranch, "branch out of range");
        frame.pc = static_cast<uint32_t>(target);
      }
      return Step::Continue;
  }
};

class BrTrueHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  // spec: VM-EXEC-009(1), VM-EXEC-009(2)
  Step execute(const DecodedInst& inst, uint32_t instPc) override {
      const auto rc = inst.a;
      const auto rel = inst.imm;
      if (rc >= frame.regs.size())
        trap(instPc, TrapCode::InvalidReg,
                    "invalid reg r" + std::to_string(rc));
      const auto cond = cellI32(frame.regs[rc]) != 0;
      if (cond) {
        const auto next = static_cast<int64_t>(inst.nextPc);
        const auto target = next + rel;
        if (target < 0 || target >= static_cast<int64_t>(fn.code.size()))
          trap(instPc, TrapCode::BadBranch, "branch out of range");
        frame.pc = static_cast<uint32_t>(target);
      }
      return Step::Continue;
  }
};

class RetHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  Step execute(const DecodedInst& inst, uint32_t instPc) override {
      const auto rs = inst.a;
      if (rs >= frame.regs.size())
        trap(instPc, TrapCode::InvalidReg,
                    "invalid reg r" + std::to_string(rs));
      const auto retval = frame.regs[rs];
      // A module initializer returns to no caller: the next initializer, or
      // the entry frame below it, which has not started, runs next
      // (VM-EXEC-016(2)).
      if (frame.moduleInitializer) {
        finishModuleInitializer(ctx.program, ctx.isolate, fiber, ctx.memory, instPc);
        return Step::Continue;
      }
      if (stack.size() == 1) {
        auto out = finish(cellI32(retval));
        fiber.resultIsRef = rs < fn.regTypes.size() && isRefValueType(fn.regTypes[rs]);
        fiber.resultCell = retval;  // the whole cell: an i64, f64 or reference
        return out;
      }
      // spec: VM-EXEC-017(5) — a void return preserves every caller register.
      if (frame.resultRegister == kNoCallResult) {
        stack.pop_back();
        return Step::Continue;
      }

      if (frame.providerReceiver != 0) {
        stack[stack.size() - 2].regs[frame.resultRegister] = frame.providerReceiver;
        stack.pop_back();
        return Step::Continue;
      }
      // spec: VM-EXEC-017(6). Exceptions and discarded results never
      // reach this conversion. Root the box before polling.
      const auto destination = frame.resultRegister;
      const auto conversion = frame.resultConversion;
      const auto value = conversion.type
          ? convertCallCell(ctx.program, ctx.memory, conversion, retval, stack[stack.size() - 2].lastPc)
          : retval;
      stack.pop_back();
      auto& caller = stack.back();
      if (destination < caller.regs.size())
        caller.regs[destination] = value;
      if (conversion.type && !conversion.extract)
        ctx.memory.maybeCollect(ctx.buildRoots);
      return Step::Continue;
  }
};

class ThrowHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  Step execute(const DecodedInst& inst, uint32_t instPc) override {
      // spec: VM-TRAP-016(1), VM-TRAP-015(1) — the operand names a catalogue
      // code or an ERROR_CODES entry of the module holding this body (a
      // stamped instance's is its template's), resolved in O(1). THROW takes
      // the pending payload and message together, and a payload that breaks
      // the code's contract is a hard TypeMismatch before anything is thrown.
      const auto code = ::caldril::vm::resolveCodeOperand(
          ctx.program, frame.moduleIndex, static_cast<uint16_t>(inst.a));
      if (code == 0)
        trap(instPc, TrapCode::InvalidIntrinsic, "THROW names no error code");
      const auto payload = std::exchange(fiber.pendingThrowPayload, VmCell{0});
      auto message = std::exchange(fiber.pendingThrowMessage, std::nullopt);
      const auto joined = std::exchange(fiber.pendingThrowJoined, std::nullopt);
      std::string contractFailure;
      if (!::caldril::vm::payloadMeetsContract(ctx.program, ctx.memory, code, payload, contractFailure))
        trap(instPc, TrapCode::TypeMismatch, std::move(contractFailure));
      VmException ex{};
      ex.code = code;
      ex.payload = payload;
      ex.joined = joined;
      ex.throwPc = instPc;
      ex.throwModule = frame.moduleIndex;
      ex.throwFuncId = frame.funcId;
      ex.throwFrameId = fiber.ensureFrameId(frame.frameId);
      if (const auto* span = lookupSpan(fn, instPc))
        ex.throwSpan = *span;
      if (message)
        ex.message = std::make_shared<const std::string>(std::move(*message));
      pending = std::move(ex);
      CallFrame::UnwindState unwind{};
      if (auto result = ::caldril::vm::unwindFrom(stack.size() - 1, instPc, unwind, unwindCtx))
        return fault(std::move(*result));
      return Step::Continue;
  }
};

class RethrowHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;

  Step execute(const DecodedInst& inst, uint32_t instPc) override {
      const auto target = static_cast<int64_t>(inst.nextPc) + inst.imm;
      if (target < 0 || target >= static_cast<int64_t>(fn.code.size()))
        trap(instPc, TrapCode::BadBranch, "rethrow handler target out of range");
      const auto* exceptions = frame.exceptions.get();
      if (!exceptions || !exceptions->caughtByHandler.contains(static_cast<uint32_t>(target)))
        trap(instPc, TrapCode::InvalidIntrinsic, "rethrow without matching catch handler");
      pending = exceptions->caughtByHandler.at(static_cast<uint32_t>(target));
      CallFrame::UnwindState unwind{};
      if (auto result = ::caldril::vm::unwindFrom(stack.size() - 1, instPc, unwind, unwindCtx))
        return fault(std::move(*result));
      return Step::Continue;
  }
};

class EnterFinallyHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  Step execute(const DecodedInst& inst, uint32_t instPc) override {
      const auto rel = inst.imm;
      const auto next = static_cast<int64_t>(inst.nextPc);
      const auto target = next + rel;
      if (target < 0 || target >= static_cast<int64_t>(fn.code.size()))
        trap(instPc, TrapCode::BadBranch, "enter_finally target out of range");
      CallFrame::UnwindState unwind{};
      unwind.resumePc = static_cast<uint32_t>(target);
      unwind.originPc = instPc;
      unwind.boundaryPc = instPc;
      frame.enterFinally(unwind, std::nullopt);
      return Step::Continue;
  }
};

class EndFinallyHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  Step execute(const DecodedInst& inst, uint32_t instPc) override {
      (void)inst;
      CallFrame::UnwindState completed{};
      std::optional<VmException> exception;
      if (!frame.leaveFinally(completed, exception))
        trap(instPc, TrapCode::InvalidIntrinsic, "end_finally outside unwind");
      if (completed.resumeIsThrow) {
        if (!exception)
          trap(instPc, TrapCode::InvalidIntrinsic, "exceptional finally lost its exception");
        pending = std::move(exception);
        if (auto result = ::caldril::vm::unwindFrom(
                stack.size() - 1,
                completed.originPc,
                completed,
                unwindCtx))
          return fault(*result);
      } else {
        frame.pc = completed.resumePc;
      }
      return Step::Continue;
  }
};

} // namespace caldril::vm::opcodes
