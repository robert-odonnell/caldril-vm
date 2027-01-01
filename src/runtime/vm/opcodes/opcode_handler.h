#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/vm_exec_state.h"
#include "runtime/vm/vm_traps.h"
#include "runtime/vm/vm_decode.h"

namespace caldril::vm::opcodes {

// Import types from parent namespace
using caldril::vm::DecodedInst;
using caldril::vm::FiberRunResult;
using caldril::vm::VmExecResult;
using caldril::vm::VmException;
using caldril::vm::Fiber;
using caldril::vm::InterpreterContext;
using caldril::vm::CallFrame;
using caldril::vm::ModuleImage;
using caldril::vm::VmFunction;
using caldril::vm::UnwindContext;
using caldril::vm::TrapCode;
using caldril::vm::FiberStop;

// OpcodeHandler base class
class OpcodeHandler {
protected:
  uint32_t operandType(uint16_t reg) const {
    if (frame.funcId < currentModule.rmodFunctions.size()) {
      const auto& slots = currentModule.rmodFunctions[frame.funcId].frame.registers;
      if (reg >= slots.size() || frame.moduleIndex >= ctx.program.modules.size())
        return 0;
      const auto& ids = ctx.program.modules[frame.moduleIndex].rmodTypeRuntimeIds;
      const auto index = slots[reg].semanticType.typeIndex;
      return index < ids.size() ? ids[index] : 0;
    }
    return reg < fn.regSlotTypes.size() ? fn.regSlotTypes[reg].typeId : 0;
  }


  FiberRunResult& driveResult;
  Fiber& fiber;
  InterpreterContext& ctx;
  CallFrame& frame;
  const ModuleImage& currentModule;
  const VmFunction& fn;
  std::vector<CallFrame>& stack;
  std::optional<VmException>& pending;
  UnwindContext& unwindCtx;
  
public:
  OpcodeHandler(FiberRunResult& result, Fiber& f, InterpreterContext& c, CallFrame& fr,
                const ModuleImage& m, const VmFunction& func,
                std::vector<CallFrame>& s, std::optional<VmException>& p,
                UnwindContext& u)
    : driveResult(result), fiber(f), ctx(c), frame(fr), currentModule(m), fn(func),
      stack(s), pending(p), unwindCtx(u) {}
  
  virtual ~OpcodeHandler() = default;
  
  virtual Step execute(const DecodedInst& inst, uint32_t pc) = 0;
  
protected:
  // spec: VM-EXEC-010(1), VM-EXEC-010(2)
  void validateReg(uint16_t rd, uint32_t pc, const std::string& msg = "invalid register") {
    if (rd >= frame.regs.size())
      trap(pc, TrapCode::InvalidReg, msg);
  }
  
  void validateLocal(uint16_t local, uint32_t pc) {
    if (local >= fn.localCount)
      trap(pc, TrapCode::InvalidLocal, "invalid local l" + std::to_string(local));
  }
  
  [[noreturn]] void trap(uint32_t pc, TrapCode code, std::string reason) {
    throw TrapException(pc, code, std::move(reason));
  }
  
  Step finish(int32_t value) {
    fiber.result = value;
    fiber.resultCell = static_cast<VmCell>(static_cast<uint32_t>(value));
    driveResult.stop = FiberStop::Finished;
    return Step::Stop;
  }
  
  // spec: VM-FIBER-008(3)
  Step fault(VmExecResult result) {
    if (result.cancelled) {
      pending.reset();
      fiber.result = 0;
      driveResult.stop = FiberStop::Cancelled;
      driveResult.trap = std::move(result);
      return Step::Stop;
    }
    if (pending)
      fiber.fault = *pending;
    pending.reset();
    driveResult.stop = FiberStop::Faulted;
    driveResult.trap = std::move(result);
    return Step::Stop;
  }
};

// Base for binary operations (rd = ra OP rb)
class BinaryOpHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  Step execute(const DecodedInst& inst, uint32_t pc) override {
    validateReg(inst.a, pc, "invalid dest reg");
    validateReg(inst.b, pc, "invalid src reg");
    validateReg(inst.c, pc, "invalid src reg");
    
    const auto lhs = cellI32(frame.regs[inst.b]);
    const auto rhs = cellI32(frame.regs[inst.c]);
    frame.regs[inst.a] = compute(lhs, rhs, pc);
    return Step::Continue;
  }
  
protected:
  virtual int32_t compute(int32_t lhs, int32_t rhs, uint32_t pc) = 0;
};

// Base for comparison operations (returns 0 or 1)
class CompareOpHandler : public BinaryOpHandler {
public:
  using BinaryOpHandler::BinaryOpHandler;
protected:
  int32_t compute(int32_t lhs, int32_t rhs, uint32_t pc) final {
    return compare(lhs, rhs, pc) ? 1 : 0;
  }
  virtual bool compare(int32_t lhs, int32_t rhs, uint32_t pc) = 0;
};

// Base for unary operations (rd = OP ra)
class UnaryOpHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  Step execute(const DecodedInst& inst, uint32_t pc) override {
    validateReg(inst.a, pc, "invalid dest reg");
    validateReg(inst.b, pc, "invalid src reg");
    
    const auto value = cellI32(frame.regs[inst.b]);
    frame.regs[inst.a] = compute(value, pc);
    return Step::Continue;
  }
  
protected:
  virtual int32_t compute(int32_t value, uint32_t pc) = 0;
};

// Base for constant loading (rd = immediate)
class ConstHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  Step execute(const DecodedInst& inst, uint32_t pc) override {
    validateReg(inst.a, pc, "invalid dest reg");
    frame.regs[inst.a] = getValue(inst, pc);
    return Step::Continue;
  }
  
protected:
  virtual int32_t getValue(const DecodedInst& inst, uint32_t pc) = 0;
};

// Base for local variable load (rd = local)
class LocalLoadHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  Step execute(const DecodedInst& inst, uint32_t pc) override {
    validateReg(inst.a, pc, "invalid dest reg");
    validateLocal(inst.b, pc);
    frame.regs[inst.a] = frame.locals[inst.b];
    return Step::Continue;
  }
};

// Base for local variable store (local = rs)
class LocalStoreHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  Step execute(const DecodedInst& inst, uint32_t pc) override {
    validateLocal(inst.a, pc);
    validateReg(inst.b, pc, "invalid src reg");
    frame.locals[inst.a] = frame.regs[inst.b];
    return Step::Continue;
  }
};

} // namespace caldril::vm::opcodes
