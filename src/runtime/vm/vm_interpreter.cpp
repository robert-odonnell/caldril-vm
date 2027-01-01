// VM Interpreter
//
// This file implements the core bytecode interpreter for the Caldril VM.
// The runFiber function executes a fiber's instruction stream until it
// yields, blocks, finishes, faults, or traps.

#include "runtime/vm/vm_interpreter.h"
#include "runtime/vm/dispatch_profile.h"
#ifdef RILL_VM_RECORD_LIMIT
#include "runtime/vm/interpreter_records.h"
#endif
#include "runtime/vm/error_codes.h"
#include <array>
#include <algorithm>
#include <charconv>
#include <cstring>
#include <iomanip>
#include <limits>
#include <memory>
#include <sstream>
#include "runtime/vm/fiber_faults.h"
#include "runtime/vm/floating_point.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/vm_exec_state.h"
#include "runtime/vm/vm_traps.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/vm_decode.h"
#include "runtime/vm/vm_opcodes.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/module_initialization.h"
#include "runtime/vm/preparation_work.h"
#include "runtime/vm/opcodes/opcode_handler.h"
#include "runtime/vm/opcodes/native_ops.h"
#include "runtime/vm/opcodes/array_ops.h"
#include "runtime/vm/opcodes/check_ops.h"
#include "runtime/vm/opcodes/arithmetic_ops.h"
#include "runtime/vm/opcodes/compare_ops.h"
#include "runtime/vm/opcodes/unsigned_ops.h"
#include "runtime/vm/opcodes/wide_ops.h"
#include "runtime/vm/opcodes/const_ops.h"
#include "runtime/vm/opcodes/memory_ops.h"
#include "runtime/vm/opcodes/control_flow_ops.h"
#include "runtime/vm/opcodes/task_ops.h"
#include "runtime/vm/opcodes/object_ops.h"
#include "runtime/vm/opcodes/provider_ops.h"

namespace caldril::vm {

namespace {

// Use the opcodes namespace
using namespace caldril::vm::opcodes;

// Runs one instruction. Each call constructs only the handler for the
// instruction's opcode, on the stack; building every handler per instruction
// made each instruction pay for the whole opcode set.
class Dispatcher {
public:
  Dispatcher(FiberRunResult& result, Fiber& fiber, InterpreterContext& ctx, CallFrame& frame,
             const ModuleImage& module, const VmFunction& fn,
             std::vector<CallFrame>& stack, std::optional<VmException>& pending,
             UnwindContext& unwindCtx)
    : driveResult_(result), fiber_(fiber), ctx_(ctx), frame_(frame), module_(module), fn_(fn),
      stack_(stack), pending_(pending), unwindCtx_(unwindCtx) {}

  // Whether the opcode has a handler; execute() runs it.
  static bool knows(Op op) {
    switch (op) {
    case Op::I32_CONST:
    case Op::BOOL_CONST:
    case Op::STRING_CONST:
    case Op::LD_LOCAL:
    case Op::ST_LOCAL:
    case Op::I32_ADD:
    case Op::I32_AND:
    case Op::I32_OR:
    case Op::I32_XOR:
    case Op::I32_SHL:
    case Op::F64_TO_I32_WRAP:
    case Op::I32_SHR_U:
    case Op::U32_TO_F64:
    case Op::I32_SHR:
    case Op::I32_EQ:
    case Op::I32_NE:
    case Op::STR_EQ:
    case Op::I32_LT:
    case Op::BOOL_NOT:
    case Op::GUARD: case Op::BR_TABLE: case Op::I32_TEST:
    case Op::TRY_ELEM: case Op::ELEM_AT: case Op::SET_OR_APPEND:
    case Op::TRY_UNIT: case Op::UNIT_CODE:
    case Op::IS_ABSENT:
    case Op::BOOL_AND:
    case Op::BOOL_OR:
    case Op::MOV:
    case Op::CALL_WINDOW:
    case Op::CALL_IMPORT_WINDOW:
    case Op::CALL:
    case Op::CALL_IMPORT:
    case Op::CALL_ADAPTED: case Op::CALL_CLOSURE_WINDOW:
    case Op::CALL_INTRINSIC:
    case Op::CALL_NATIVE:
    case Op::PROVIDERS:
    case Op::FIBER_PENDING:
    case Op::FIBER_CLAIM:
    case Op::FIBER_FULFILL:
    case Op::FIBER_FORWARD_FAULT:
    case Op::FIBER_REJECT:
    case Op::TASK_START: case Op::TASK_VIEW: case Op::TASK_ID: case Op::AWAIT:
    case Op::FIBER_REACT:
    case Op::PROVIDER_CREATE:
    case Op::TYPE_TEST:
    case Op::ARRAY_VIEW: case Op::CAST:
    case Op::CAST_NONNULL:
    case Op::CONST_TID:
    case Op::NEW_OBJ:
    case Op::LD_FIELD:
    case Op::ST_FIELD:
    case Op::BR:
    case Op::BR_TRUE:
    case Op::BR_FALSE:
    case Op::RET:
    case Op::THROW:
    case Op::ENTER_FINALLY:
    case Op::END_FINALLY:
    case Op::MAKE_IFACE:
    case Op::CALL_IFACE_WINDOW:
    case Op::CALL_VIRT_WINDOW:
    case Op::ARR_GET_I32: case Op::ARR_GET_F64:
    case Op::ARR_SET_I32: case Op::ARR_SET_F64:
    case Op::ARR_LEN_F64:
    case Op::RETHROW_HANDLER:
    case Op::ISOLATE_SPAWN:
    case Op::U8_WRAP:
    case Op::F64_CONST:
    case Op::F64_REM:
    case Op::F64_ADD:
    case Op::F64_SUB:
    case Op::F64_MUL:
    case Op::F64_DIV:
    case Op::F64_NEG:
    case Op::F64_EQ:
    case Op::F64_NE:
    case Op::F64_LT:
    case Op::F64_LE:
    case Op::F64_GT:
    case Op::F64_GE:
    case Op::I64_TO_F64:
    case Op::I32_TO_F64:
    case Op::F64_TO_I32:
    case Op::LD_FIELD64:
    case Op::ST_FIELD64:
    case Op::LD_FIELD_WIDE:
    case Op::ST_FIELD_WIDE:
      return true;
    default:
      return false;
    }
  }

  Step execute(const DecodedInst& inst, uint32_t instPc) {
    switch (inst.op) {
    case Op::I32_CONST: return run<I32ConstHandler>(inst, instPc);
    case Op::BOOL_CONST: return run<BoolConstHandler>(inst, instPc);
    case Op::STRING_CONST: return run<StringConstHandler>(inst, instPc);
    case Op::LD_LOCAL: return run<LdLocalHandler>(inst, instPc);
    case Op::ST_LOCAL: return run<StLocalHandler>(inst, instPc);
    case Op::I32_ADD: return run<I32AddHandler>(inst, instPc);
    case Op::I32_AND: return run<I32AndHandler>(inst, instPc);
    case Op::I32_OR: return run<I32OrHandler>(inst, instPc);
    case Op::I32_XOR: return run<I32XorHandler>(inst, instPc);
    case Op::I32_SHL: return run<I32ShlHandler>(inst, instPc);
    case Op::I32_SHR: return run<I32ShrHandler>(inst, instPc);
    case Op::F64_TO_I32_WRAP: return run<UnsignedConversionHandler<wrapF64ToI32>>(inst, instPc);
    case Op::I32_SHR_U: return run<I32ShrUHandler>(inst, instPc);
    case Op::U32_TO_F64: return run<UnsignedConversionHandler<unsignedToF64>>(inst, instPc);
    case Op::I32_EQ: return run<I32EqHandler>(inst, instPc);
    case Op::I32_NE: return run<I32NeHandler>(inst, instPc);
    case Op::STR_EQ: return run<StrEqHandler>(inst, instPc);
    case Op::I32_LT: return run<I32LtHandler>(inst, instPc);
    case Op::BOOL_NOT: return run<BoolNotHandler>(inst, instPc);
    case Op::GUARD: case Op::BR_TABLE: case Op::I32_TEST:
    case Op::TRY_ELEM: case Op::ELEM_AT: case Op::SET_OR_APPEND:
    case Op::TRY_UNIT: case Op::UNIT_CODE: return run<CheckHandler>(inst, instPc);
    case Op::IS_ABSENT: return run<IsAbsentHandler>(inst, instPc);
    case Op::BOOL_AND: return run<BoolAndHandler>(inst, instPc);
    case Op::BOOL_OR: return run<BoolOrHandler>(inst, instPc);
    case Op::MOV: return run<MovHandler>(inst, instPc);
    case Op::CALL_WINDOW:
    case Op::CALL: return run<CallHandler>(inst, instPc);
    case Op::CALL_IMPORT_WINDOW:
    case Op::CALL_IMPORT: return run<CallImportHandler>(inst, instPc);
    case Op::CALL_ADAPTED: case Op::CALL_CLOSURE_WINDOW: return run<CallClosureHandler>(inst, instPc);
    case Op::CALL_INTRINSIC: return run<CallIntrinsicHandler>(inst, instPc);
    case Op::CALL_NATIVE: return run<CallNativeHandler>(inst, instPc);
    case Op::PROVIDERS: return run<ProvidersHandler>(inst, instPc);
    case Op::FIBER_PENDING:
    case Op::FIBER_CLAIM:
    case Op::FIBER_FULFILL:
    case Op::FIBER_FORWARD_FAULT:
    case Op::FIBER_REJECT:
      return run<FiberCompletionHandler>(inst, instPc);
    case Op::TASK_START: case Op::TASK_VIEW: case Op::TASK_ID: case Op::AWAIT:
      return run<TaskHandler>(inst, instPc);
    case Op::FIBER_REACT: return run<FiberReactHandler>(inst, instPc);
    case Op::PROVIDER_CREATE: return run<ProviderCreateHandler>(inst, instPc);
    case Op::TYPE_TEST:
    case Op::ARRAY_VIEW: case Op::CAST:
    case Op::CAST_NONNULL: return run<TypedCastHandler>(inst, instPc);
    case Op::CONST_TID: return run<ConstTidHandler>(inst, instPc);
    case Op::NEW_OBJ: return run<NewObjHandler>(inst, instPc);
    case Op::LD_FIELD: return run<LdFieldHandler>(inst, instPc);
    case Op::ST_FIELD: return run<StFieldHandler>(inst, instPc);
    case Op::BR: return run<BrHandler>(inst, instPc);
    case Op::BR_TRUE: return run<BrTrueHandler>(inst, instPc);
    case Op::BR_FALSE: return run<BrFalseHandler>(inst, instPc);
    case Op::RET: return run<RetHandler>(inst, instPc);
    case Op::THROW: return run<ThrowHandler>(inst, instPc);
    case Op::ENTER_FINALLY: return run<EnterFinallyHandler>(inst, instPc);
    case Op::END_FINALLY: return run<EndFinallyHandler>(inst, instPc);
    case Op::MAKE_IFACE: return run<MakeIfaceHandler>(inst, instPc);
    case Op::CALL_IFACE_WINDOW: return run<CallIfaceHandler>(inst, instPc);
    case Op::CALL_VIRT_WINDOW: return run<CallVirtHandler>(inst, instPc);
    case Op::ARR_GET_I32: case Op::ARR_GET_F64:
    case Op::ARR_SET_I32: case Op::ARR_SET_F64:
    case Op::ARR_LEN_F64: return run<ArrayAccessHandler>(inst, instPc);
    case Op::RETHROW_HANDLER: return run<RethrowHandler>(inst, instPc);
    case Op::ISOLATE_SPAWN: return run<IsolateSpawnOpcodeHandler>(inst, instPc);
    case Op::U8_WRAP: return run<U8WrapHandler>(inst, instPc);
    case Op::F64_CONST: return run<F64ConstHandler>(inst, instPc);
    case Op::F64_REM: return run<F64RemainderOpHandler>(inst, instPc);
    case Op::F64_ADD: return run<F64AddHandler>(inst, instPc);
    case Op::F64_SUB: return run<F64SubHandler>(inst, instPc);
    case Op::F64_MUL: return run<F64MulHandler>(inst, instPc);
    case Op::F64_DIV: return run<F64DivHandler>(inst, instPc);
    case Op::F64_NEG: return run<F64NegHandler>(inst, instPc);
    case Op::F64_EQ: return run<F64EqHandler>(inst, instPc);
    case Op::F64_NE: return run<F64NeHandler>(inst, instPc);
    case Op::F64_LT: return run<F64LtHandler>(inst, instPc);
    case Op::F64_LE: return run<F64LeHandler>(inst, instPc);
    case Op::F64_GT: return run<F64GtHandler>(inst, instPc);
    case Op::F64_GE: return run<F64GeHandler>(inst, instPc);
    case Op::I64_TO_F64: return run<I64ToF64Handler>(inst, instPc);
    case Op::I32_TO_F64: return run<I32ToF64Handler>(inst, instPc);
    case Op::F64_TO_I32: return run<F64ToI32Handler>(inst, instPc);
    case Op::LD_FIELD64: return run<LdField64Handler>(inst, instPc);
    case Op::ST_FIELD64: return run<StField64Handler>(inst, instPc);
    case Op::LD_FIELD_WIDE: return run<LdFieldWideHandler>(inst, instPc);
    case Op::ST_FIELD_WIDE: return run<StFieldWideHandler>(inst, instPc);
    default:
      return Step::Continue;
    }
  }

private:
  template<class Handler, class... Args>
  Step completeIntrinsic(IntrinsicId id, uint32_t pc, Args&&... args) {
    CallIntrinsicHandler context(driveResult_, fiber_, ctx_, frame_, module_, fn_, stack_, pending_, unwindCtx_);
    return context.withContext(static_cast<uint16_t>(id), 0, pc, [&](auto& v, auto& c) {
      Handler handler(v, c);
      return handler.complete(std::forward<Args>(args)...);
    });
  }

public:
  Step complete(const ParkedOperation& operation) {
    using namespace intrinsics;
    const auto pc = operation.pc;
    return std::visit([&](const auto& action) -> Step {
      using Action = std::decay_t<decltype(action)>;
      if constexpr (std::is_same_v<Action, ParkedServiceRequest>) {
        return completeIntrinsic<ServiceRequestHandler>(IntrinsicId::ServiceRequest, pc);
      } else if constexpr (std::is_same_v<Action, PortReceiveCompletion>) {
        return completeIntrinsic<MailboxReceiveHandler>(IntrinsicId::MailboxReceive, pc, action.port);
      } else if constexpr (std::is_same_v<Action, IsolateJoinCompletion>) {
        const auto id = action.outcome ? IntrinsicId::IsolateOutcome : IntrinsicId::IsolateJoin;
        return completeIntrinsic<IsolateJoinHandler>(id, pc, action.child, action.outcome);
      } else {
        IsolateSpawnOpcodeHandler handler(driveResult_, fiber_, ctx_, frame_, module_, fn_, stack_, pending_, unwindCtx_);
        return handler.complete(pc);
      }
    }, operation.action);
  }

private:
  template <typename Handler>
  Step run(const DecodedInst& inst, uint32_t instPc) {
    Handler handler(driveResult_, fiber_, ctx_, frame_, module_, fn_, stack_, pending_, unwindCtx_);
    return handler.execute(inst, instPc);
  }

  FiberRunResult& driveResult_;
  Fiber& fiber_;
  InterpreterContext& ctx_;
  CallFrame& frame_;
  const ModuleImage& module_;
  const VmFunction& fn_;
  std::vector<CallFrame>& stack_;
  std::optional<VmException>& pending_;
  UnwindContext& unwindCtx_;
};

} // namespace

// spec: VM-DIAG-001(1), VM-DIAG-001(2), VM-DIAG-001(3), VM-DIAG-001(4), VM-DIAG-002(1), VM-DIAG-010(2)
// spec: VM-DIAG-010(3), VM-DIAG-010(4), VM-EXEC-001(1), VM-EXEC-002(1), VM-EXEC-002(2), VM-EXEC-003(1)
// spec: VM-EXEC-003(2), VM-EXEC-011(1), VM-EXEC-011(2), VM-EXEC-012(1), VM-EXEC-012(2), VM-EXEC-014(1)
// spec: VM-EXEC-014(2), VM-FIBER-008(2), VM-TRAP-010(1), VM-TRAP-010(2), VM-TRAP-010(3)
FiberRunResult runFiber(Fiber& fiber, InterpreterContext& ctx) {
  InterpreterRounding rounding;
  auto& stack = fiber.stack;
  auto& pending = fiber.pending;

  // Keep the hot loop readable: use a small helper object rather than dozens of
  // ad-hoc lambdas sprinkled through the interpreter.
  struct Runner : InterpreterRunner {
    Fiber& fiber;
    InterpreterContext& ctx;
    std::vector<CallFrame>& stack;
    std::optional<VmException>& pending;

    Runner(Fiber& f, InterpreterContext& c, std::vector<CallFrame>& s, std::optional<VmException>& p)
      : fiber(f), ctx(c), stack(s), pending(p) {}

    const ModuleImage* moduleForFrame(const CallFrame& frame) const override {
      if (frame.moduleIndex >= ctx.program.modules.size())
        return nullptr;
      return ctx.program.modules[frame.moduleIndex].image;
    }

    VmExecResult trapAt(uint32_t pc, TrapCode code, std::string reason) const override {
      VmExecResult result;
      result.trapped = true;
      result.code = code;
      result.trapMsg = "vm.trap: " + std::move(reason) + " at pc=0x" + hexPc(pc);
      result.stack.reserve(stack.size());
      for (std::size_t i = stack.size(); i-- > 0;) {
        const auto& frame = stack[i];
        const bool isTop = (i == stack.size() - 1);
        uint32_t framePc = 0;
        if (isTop) {
          framePc = pc;
        } else if (frame.hasLastPc) {
          framePc = frame.lastPc;
        } else {
          framePc = frame.pc;
        }
        const auto* frameModule = moduleForFrame(frame);
        if (!frameModule || frame.funcId >= frameModule->functions.size()) {
          VmStackFrame frameEntry{};
          frameEntry.moduleIndex = frame.moduleIndex;
          frameEntry.funcId = frame.funcId;
          frameEntry.pc = framePc;
          frameEntry.funcName = "f" + std::to_string(frame.funcId);
          result.stack.push_back(std::move(frameEntry));
          continue;
        }
        const auto& frameFn = frameModule->functions[frame.funcId];
        VmStackFrame frameEntry{};
        frameEntry.moduleIndex = frame.moduleIndex;
        frameEntry.funcId = frame.funcId;
        frameEntry.pc = framePc;
        frameEntry.funcName = frameFn.name.empty()
                                    ? ("f" + std::to_string(frame.funcId))
                                    : frameFn.name;
        if (const auto* span = lookupSpan(frameFn, framePc))
          frameEntry.span = *span;
        result.stack.push_back(std::move(frameEntry));
      }
      if (!result.stack.empty() && result.stack.front().span.end > result.stack.front().span.start)
        result.span = result.stack.front().span;
      return result;
    }

    // Fill a debugger's snapshot of the boundary about to dispatch. The step
    // budget and a breakpoint hit report the same state for the same
    // instruction, so both go through here.
    void describeBoundary(VmStepInfo& out, const CallFrame& frame, const VmFunction& fn,
                          uint32_t pc, uint16_t opcode) const {
      out.moduleIndex = frame.moduleIndex;
      out.funcId = frame.funcId;
      out.pc = pc;
      out.opcode = opcode;
      if (const auto* span = lookupSpan(fn, pc))
        out.span = *span;
      else
        out.span.reset();
      out.fiberId = fiber.id;
      out.frameDepth = static_cast<uint32_t>(stack.size());
    }

    // spec: VM-TRAP-008(1), VM-TRAP-008(4) — the raise site first, then the
    // frames of the stack where the search ended, the raising frame once.
    VmExecResult unhandledAt(const VmException& exception, std::string reason) const override {
      if (exception.throwFrameId == 0) {
        auto result = trapAt(exception.throwPc, catalogueCodeOf(exception.code), std::move(reason));
        result.asyncStack = exception.asyncStack;
        result.joined = exception.joined;
        if (isProgramRuntimeCode(exception.code))
          result.codeName = runtimeCodeName(ctx.program, exception.code);
        return result;
      }
      VmExecResult result;
      result.trapped = true;
      result.asyncStack = exception.asyncStack;
      result.joined = exception.joined;
      result.code = catalogueCodeOf(exception.code);
      if (isProgramRuntimeCode(exception.code))
        result.codeName = runtimeCodeName(ctx.program, exception.code);
      result.trapMsg = "vm.trap: " + std::move(reason) + " at pc=0x" + hexPc(exception.throwPc);
      auto entry = [&](uint16_t moduleIndex, uint16_t funcId, uint32_t pc, const SourceSpan* span) {
        VmStackFrame frameEntry{};
        frameEntry.moduleIndex = moduleIndex;
        frameEntry.funcId = funcId;
        frameEntry.pc = pc;
        frameEntry.funcName = "f" + std::to_string(funcId);
        const auto* image = moduleIndex < ctx.program.modules.size()
            ? ctx.program.modules[moduleIndex].image
            : nullptr;
        if (image && funcId < image->functions.size()) {
          const auto& function = image->functions[funcId];
          if (!function.name.empty())
            frameEntry.funcName = function.name;
          if (!span)
            span = lookupSpan(function, pc);
        }
        if (span)
          frameEntry.span = *span;
        result.stack.push_back(std::move(frameEntry));
      };
      result.stack.reserve(stack.size() + 1);
      entry(exception.throwModule, exception.throwFuncId, exception.throwPc,
            exception.throwSpan.end > exception.throwSpan.start ? &exception.throwSpan : nullptr);
      for (std::size_t i = stack.size(); i-- > 0;) {
        const auto& frame = stack[i];
        if (!exception.raisedInAnotherFiber && frame.frameId == exception.throwFrameId)
          continue;
        entry(frame.moduleIndex, frame.funcId, frame.hasLastPc ? frame.lastPc : frame.pc, nullptr);
      }
      if (result.stack.front().span.end > result.stack.front().span.start)
        result.span = result.stack.front().span;
      return result;
    }

    std::string unhandledReason(uint32_t code) const override {
      if (code == runtimeCodeOf(TrapCode::AssertFail))
        return "assert failed";
      return "unhandled exception";
    }

    FiberRunResult trap(uint32_t pc, TrapCode code, std::string reason) {
      FiberRunResult out;
      out.stop = FiberStop::Trapped;
      out.trap = trapAt(pc, code, std::move(reason));
      return out;
    }

    FiberRunResult finish(int32_t value) {
      fiber.result = value;
    fiber.resultCell = static_cast<VmCell>(static_cast<uint32_t>(value));
      FiberRunResult out;
      out.stop = FiberStop::Finished;
      return out;
    }

    FiberRunResult fault(VmExecResult result) {
      if (result.cancelled) {
        pending.reset();
        fiber.result = 0;
        FiberRunResult out;
        out.stop = FiberStop::Cancelled;
        out.trap = std::move(result);
        return out;
      }
      if (pending)
        fiber.fault = std::move(pending);
      pending.reset();
      FiberRunResult out;
      out.stop = FiberStop::Faulted;
      out.trap = std::move(result);
      return out;
    }
  };

  Runner runner{fiber, ctx, stack, pending};

  // Create unwind context for exception handling
  UnwindContext unwindCtx{
    ctx.program,
    ctx.entryModule,
    ctx.entryFn,
    stack,
    pending,
    0, // entryPc (not used in current implementation)
    &runner
  };

  // A fiber that never returns to the scheduler — a busy loop — would never be
  // flagged by requestIsolateCancellation, which runs only between fiber runs.
  // Poll the isolate's own cancellation flag here so a spinning fiber reaches
  // the same injection point a cooperative one does (VM-FIBER-010). The count
  // keeps the atomic load off the per-instruction path.
  uint32_t cancelPoll = kCancelPollInstructions;
  auto observeIsolateCancellation = [&]() {
    if (fiber.isolateCancelPending || --cancelPoll != 0)
      return;
    cancelPoll = kCancelPollInstructions;
    if (!ctx.isolate.isCancelRequested())
      return;
    fiber.isolateCancelPending = true;
    if (!ctx.isolate.stepShare() && !ctx.isolate.unitAllowance()) {
      fiber.joinFault.reset();
      fiber.joinedTask.reset();
    }
  };

  FiberRunResult driveResult;
  auto beginIsolateCancellation = [&]() -> Step {
    if (!fiber.isolateCancelPending || fiber.isolateCancelUnwinding ||
        pending) {
      return Step::Continue;
    }
    if (stack.empty()) {
      driveResult.stop = FiberStop::Cancelled;
      driveResult.trap.cancelled = true;
      return Step::Stop;
    }

    // Do not interrupt a finally already executing for ordinary control flow
    // or another throw, including one executing in a caller frame. The loop
    // retries after END_FINALLY restores the surrounding continuation.
    if (hasActiveFinally(stack))
      return Step::Continue;

    auto& frame = stack.back();
    const auto* frameModule = runner.moduleForFrame(frame);
    if (!frameModule || frame.funcId >= frameModule->functions.size()) {
      driveResult = runner.trap(frame.pc, TrapCode::InvalidFunction, "invalid frame");
      return Step::Stop;
    }
    const auto& frameFn = frameModule->functions[frame.funcId];
    const uint32_t cancellationPc = frame.hasLastPc
        ? frame.lastPc
        : frame.pc;

    VmException cancellation{};
    cancellation.kind = VmExceptionKind::IsolateCancellation;
    cancellation.code = runtimeCodeOf(TrapCode::None);
    cancellation.throwFrameId = fiber.ensureFrameId(frame.frameId);
    // Cancellation is a raise path other than THROW (VM-TRAP-012(2)).
    fiber.discardPendingThrow();
    cancellation.throwPc = cancellationPc;
    cancellation.throwModule = frame.moduleIndex;
    cancellation.throwFuncId = frame.funcId;
    if (const auto* span = lookupSpan(frameFn, cancellationPc))
      cancellation.throwSpan = *span;
    pending = cancellation;
    fiber.joinFault.reset();
    fiber.joinedTask.reset();
    fiber.isolateCancelUnwinding = true;
    fiber.parkedOperation.reset();

    CallFrame::UnwindState unwind{};
    if (auto result = unwindFrom(
            stack.size() - 1,
            cancellationPc,
            unwind,
            unwindCtx)) {
      driveResult = runner.fault(std::move(*result));
      return Step::Stop;
    }
    return Step::Continue;
  };

  metering::Meter::Boundary continuation(ctx.executionMeter);
  const bool limited = ctx.isolate.stepShare() || ctx.isolate.unitAllowance();
  if (!limited) {
    if (beginIsolateCancellation() == Step::Stop)
      return driveResult;
  }

  // Handle join fault (fiber waited on another fiber that faulted)
  if (fiber.joinFault) {
    auto joinFault = std::move(*fiber.joinFault);
    fiber.joinFault.reset();
    if (stack.empty()) {
      return runner.trap(0, TrapCode::InvalidIntrinsic, "vm.trap: join failed: empty fiber at pc=0x0000");
    }
    const auto& frame = stack.back();
    const auto* frameModule = runner.moduleForFrame(frame);
    if (!frameModule || frame.funcId >= frameModule->functions.size()) {
      return runner.trap(fiber.blockedPc, TrapCode::InvalidIntrinsic, "join failed: invalid frame");
    }
    Fiber* target = nullptr;
    if (fiber.joinFaultFiber >= 0 &&
        static_cast<std::size_t>(fiber.joinFaultFiber) < ctx.fibers.size())
      target = ctx.fibers[static_cast<std::size_t>(fiber.joinFaultFiber)].get();
    fiber.joinFaultFiber = -1;
    auto joined = std::move(fiber.joinedTask);
    if (joined) {
      ctx.fibers.unobserved.erase(joined->id);
      if (auto result = deliverFault(joined->report, fiber, std::move(joinFault), fiber.blockedPc, unwindCtx))
        return runner.fault(std::move(*result));
    } else if (!target)
      return runner.trap(fiber.blockedPc, TrapCode::InvalidIntrinsic, "join failed: missing fiber");
    else if (auto result = rethrowJoinedFault(*target, fiber, std::move(joinFault), fiber.blockedPc, unwindCtx))
      return runner.fault(std::move(*result));
  }

  AllocationScope allocationScope(ctx.memory.allocationBudget().get());

  // A completion uses its originating PC for faults. It has no dispatch
  // event and owns no flat charge. The frame already names the next opcode.
  if (auto parked = std::exchange(fiber.parkedOperation, std::nullopt)) {
    if (stack.empty())
      return runner.trap(parked->pc, TrapCode::InvalidFunction, "missing parked frame");
    auto& frame = stack.back();
    const auto* module = runner.moduleForFrame(frame);
    if (!module || frame.funcId >= module->functions.size())
      return runner.trap(parked->pc, TrapCode::InvalidFunction, "invalid parked frame");
    Dispatcher dispatcher(driveResult, fiber, ctx, frame, *module, module->functions[frame.funcId],
                          stack, pending, unwindCtx);
    try {
      if (dispatcher.complete(*parked) == Step::Stop)
        return driveResult;
    } catch (const TrapException& failure) {
      fiber.discardPendingThrow();
      auto out = runner.trap(parked->pc, failure.code, failure.reason);
      out.trap.codeName = failure.codeName;
      out.trap.joined = failure.joined;
      return out;
    }
  }
  continuation.finish();
  if (limited) {
    metering::Meter::Boundary cancellation(ctx.executionMeter);
    if (cancellation.canDispatch()) {
      if (beginIsolateCancellation() == Step::Stop)
        return driveResult;
    }
  }
  const auto spent = [&] {
    if (!ctx.countedDrive)
      return false;
#ifdef RILL_VM_BENCHMARK_NO_C0
    return ctx.stepBudget == 0;
#else
    return ctx.executionMeter->used() >= ctx.stepBudget;
#endif
  };
  const bool debugStep = !ctx.countedDrive && ctx.stepBudget > 0;

  auto observe = [&](CallFrame& frame, const VmFunction& fn, uint32_t instPc,
                     const DecodedInst& inst) -> Step {
    if (ctx.host.trace) {
      VmStepInfo traceInfo{};
      runner.describeBoundary(traceInfo, frame, fn, instPc,
                              static_cast<uint16_t>(inst.op));
      metering::Meter::Scope uncharged(nullptr);
      HostRounding hostRounding;
      ctx.host.trace(traceInfo);
    }

    // Step snapshot: the last boundary a budgeted drive allows, which for a
    // budget of one (debugger-driven stepping) is the only one.
    if (ctx.stepOut && debugStep && ctx.stepBudget == 1) {
      runner.describeBoundary(*ctx.stepOut, frame, fn, instPc,
                              static_cast<uint16_t>(inst.op));
      ctx.stepOut->atBreakpoint = false;
    }

    // Breakpoint check (debugger-driven resume). The instruction has been
    // decoded but not dispatched, so rewinding the pc to its boundary leaves
    // the fiber standing exactly where a step would have stopped. The fiber
    // carries one instruction of immunity so that resuming from this stop
    // makes progress rather than stopping here again.
    if (ctx.breakpoints && !ctx.breakpoints->empty()) {
      if (fiber.debugSkipBreakpoint) {
        fiber.debugSkipBreakpoint = false;
      } else if (const auto named = ctx.breakpoints->contains(frame.moduleIndex, frame.funcId, instPc);
                 named || (ctx.breakpoints->target &&
                           ctx.breakpoints->target->reached(fiber.id, stack.size()))) {
        frame.pc = instPc;
        fiber.debugSkipBreakpoint = true;
        if (ctx.stepOut) {
          runner.describeBoundary(*ctx.stepOut, frame, fn, instPc,
                                  static_cast<uint16_t>(inst.op));
          ctx.stepOut->atBreakpoint = named;
          ctx.stepOut->atTarget = !named;
        }
        driveResult.stop = FiberStop::Stepped;
        return Step::Stop;
      }
    }

    return Step::Continue;
  };
  auto loop = [&]<bool observed>() -> FiberRunResult {
    // Reacquire stack.back() even when a call or unwind could have moved it.
    // Only the immutable program lookup survives, keyed by both frame indices.
    const ModuleImage* frameModule = nullptr;
    const VmFunction* function = nullptr;
    uint16_t moduleIndex = 0, funcId = 0;
#ifdef RILL_VM_RECORD_LIMIT
    RecordCursor cursor;
#endif
    // Main instruction execution loop
    while (!stack.empty()) {
      RILL_MARK(startTime);
      if (observed && ctx.preparingInitializers && stack.size() == 1)
        return FiberRunResult{FiberStop::Stepped};
      if (spent()) {
        fiber.debugSkipBreakpoint = false;
        return FiberRunResult{FiberStop::Stepped};
      }
      metering::Meter::Boundary boundary(ctx.executionMeter);
      if (!boundary.canDispatch())
        return FiberRunResult{FiberStop::Stepped};
      observeIsolateCancellation();
      if (fiber.isolateCancelPending) [[unlikely]] {
        if (beginIsolateCancellation() == Step::Stop)
          return std::move(driveResult);
      }
      RILL_MARK(resolveTime);
      auto& frame = stack.back();
      if (!function || moduleIndex != frame.moduleIndex || funcId != frame.funcId) {
        frameModule = runner.moduleForFrame(frame);
        if (!frameModule || frame.funcId >= frameModule->functions.size())
          return runner.trap(frame.pc, TrapCode::InvalidFunction, "invalid frame");
        moduleIndex = frame.moduleIndex;
        funcId = frame.funcId;
        function = &frameModule->functions[funcId];
#ifdef RILL_VM_RECORD_LIMIT
        cursor.select(ctx.program, function);
#endif
      }
      const auto& fn = *function;
      const auto& currentModule = *frameModule;
      if (frame.pc >= fn.code.size())
        return runner.trap(frame.pc, TrapCode::FellOffEnd, "fell off end");

      RILL_MARK(decodeTime);
      const auto instPc = frame.pc;
      DecodedInst inst{};
      DecodeError decodeError = DecodeError::None;
      if (
#ifdef RILL_VM_RECORD_LIMIT
          !cursor.read(frame.pc, inst) &&
#endif
          !decodeInst(fn.code, frame.pc, inst, decodeError)) {
        if (decodeError == DecodeError::InvalidOp)
          return runner.trap(instPc, TrapCode::InvalidOpcode, "invalid opcode " + std::to_string(inst.opByte));
        return runner.trap(instPc, TrapCode::TruncatedInstruction, "truncated instruction");
      }
      RILL_MARK(observeTime);
      if (observed && ctx.preparingInitializers)
        checkInitializationInstruction(inst, fn.name, instPc);
      Dispatcher dispatcher(driveResult, fiber, ctx, frame, currentModule, fn, stack, pending, unwindCtx);
      frame.lastPc = instPc;
      frame.hasLastPc = true;

      if constexpr (observed) {
        if (observe(frame, fn, instPc, inst) == Step::Stop)
          return std::move(driveResult);
      }

      // spec: OPCODE-006(1), HOST-STEP-002(2)
      if (observed && ctx.preparingInitializers)
        PreparationWork::debit(1);
#ifndef RILL_VM_BENCHMARK_NO_C0
      if (ctx.executionMeter)
        ctx.executionMeter->debit(1);
#else
      // Keep preparation and explicit child allowances metered in benchmarks.
      if ((observed && ctx.preparingInitializers) || ctx.isolate.unitAllowance())
        ctx.executionMeter->debit(1);
#endif

      // Execute the instruction with try/catch for TrapException
      try {
        const auto op = inst.op;
        RILL_MARK(coverageTime);
        if (!Dispatcher::knows(op)) {
          return runner.trap(instPc, TrapCode::InvalidOpcode, "no handler for opcode " + std::to_string(static_cast<int>(op)));
        }
        RILL_MARK(bodyTime);
#ifdef RILL_VM_PROFILE_DISPATCH
        RILL_MARK(beforeCount);
        auto& counts = dispatchProfile.functions[fn.name];
        ++counts.dispatches;
        if (!std::exchange(frame.profiled, true))
          ++counts.entries;
        RILL_MARK(afterCount);
#endif
        const auto step = dispatcher.execute(inst, instPc);
#ifdef RILL_VM_PROFILE_DISPATCH
        RILL_MARK(endTime);
        auto& timing = dispatchProfile.ops[inst.opByte];
        ++timing.count;
        timing.observe += resolveTime - startTime + coverageTime - observeTime;
        timing.resolve += decodeTime - resolveTime;
        timing.decode += observeTime - decodeTime;
        timing.coverage += bodyTime - coverageTime;
        timing.body += endTime - afterCount + beforeCount - bodyTime;
#endif
        if (step == Step::Stop)
          return std::move(driveResult);
      } catch (const TrapException& e) {
        // A hard trap is a raise path other than THROW (VM-TRAP-012(2)).
        fiber.discardPendingThrow();
        try {
          auto out = runner.trap(instPc, e.code, e.reason);
          out.trap.codeName = e.codeName;
          out.trap.joined = e.joined;
          return out;
        } catch (const std::bad_alloc&) {
          if (inst.op != Op::CALL_NATIVE)
            throw;
          return FiberRunResult::allocationTrap("allocation failed while reporting a native trap",
                                                e.code);
        }
      }

      if (observed && debugStep && --ctx.stepBudget == 0) {
        // The fiber left the boundary it stood on, so its breakpoint immunity
        // is spent: a resume that arrives back here stops.
        fiber.debugSkipBreakpoint = false;
        FiberRunResult out;
        out.stop = FiberStop::Stepped;
        return out;
      }
    }

    FiberRunResult out;
    out.stop = FiberStop::Trapped;
    out.trap.trapped = true;
    out.trap.code = TrapCode::FellOffEnd;
    out.trap.trapMsg = "vm.trap: fell off end at pc=0x0000";
    return out;
  };
  // VM-FIBER-006(6): a fiber that has run cannot be started. Isolate
  // cancellation may run one ahead of its spawner's handoff, which then has
  // nothing left to start (VM-TRAP-010(2)), so its mark stays.
  if (!fiber.isolateCancelPending)
    fiber.startableBy = -1;
  if (ctx.host.trace || debugStep || ctx.preparingInitializers ||
      (ctx.breakpoints && !ctx.breakpoints->empty()))
    return loop.operator()<true>();
  return loop.operator()<false>();
}


} // namespace caldril::vm
