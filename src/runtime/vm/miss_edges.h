#pragma once

#include <unordered_set>
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_decode.h"

namespace caldril::vm {

// spec: VM-VER-010(6). Follow each killed register until its next
// definition. A single incoming miss is enough to forbid a read.
class MissEdges {
public:
  void add(const DecodedInst& inst) {
    push(static_cast<uint32_t>(inst.nextPc + inst.imm), inst.a);
  }

  template<class Body>
  bool valid(const Body& fn) {
    return valid(fn, [](uint32_t, uint16_t, bool) {});
  }

  template<class Body, class Visit>
  bool valid(const Body& fn, Visit visit) {
    while (!work.empty() && !exhausted) {
      const auto [start, reg] = work.back();
      work.pop_back();
      uint32_t pc = start;
      DecodedInst inst{};
      DecodeError error{};
      if (!decodeInst(fn.code, pc, inst, error))
        return false;
      const auto op = inst.op;
      const auto& info = opInfo(op);
      const uint16_t fields[] = {inst.a, inst.b, inst.c};
      const bool writes = info.operands[0] == OperandKind::Reg && writesFirst(op);
      for (size_t i = writes ? 1 : 0; i < 3 && i < info.operandCount; ++i) {
        if (info.operands[i] == OperandKind::Reg && fields[i] == reg)
          return false;
        // Until the callee is linked its window may extend to the end.
        if (info.operands[i] == OperandKind::WindowBase && fields[i] <= reg)
          return false;
      }
      if (op == Op::CALL || op == Op::CALL_IMPORT ||
          ((op == Op::CALL_NATIVE || op == Op::CALL_INTRINSIC) && reg <= inst.b) ||
          (op == Op::ISOLATE_SPAWN && reg <= 3))
        return false;
      // spec: VM-VER-010(6). A handler sees the miss before the
      // successful result write. Cancellation does not enter a handler.
      if (op == Op::THROW || op == Op::RETHROW_HANDLER || op == Op::ENTER_FINALLY ||
          op == Op::AWAIT || op == Op::PROVIDER_CREATE ||
          op == Op::CALL_NATIVE || op == Op::CALL_INTRINSIC || isIndirectWindow(op) ||
          op == Op::CALL_WINDOW || op == Op::CALL_IMPORT_WINDOW) {
        for (const auto& handler : fn.handlers) {
          if (exhausted)
            return false;
          push(handler.handlerPc, reg);
        }
      }
      visit(start, reg, writes && inst.a == reg);
      if (writes && inst.a == reg)
        continue;

      if (op == Op::BR || op == Op::BR_TRUE || op == Op::BR_FALSE ||
          op == Op::TRY_ELEM || op == Op::TRY_UNIT || op == Op::ENTER_FINALLY)
        push(pc + inst.imm, reg);
      if (op == Op::BR_TABLE) {
        if (inst.uimm > 65535)
          return false;
        for (uint32_t i = 1; i <= inst.uimm && !exhausted; ++i)
          push(pc + 5 * i, reg);
      }
      if (op == Op::END_FINALLY)
        return false; // Its dynamic successor has no static proof.
      if (op != Op::BR && op != Op::RET && op != Op::THROW && op != Op::RETHROW_HANDLER)
        push(pc, reg);
    }
    return !exhausted;
  }

private:
  static bool writesFirst(Op op) {
    switch (op) {
      case Op::ARR_SET_I32: case Op::ARR_SET_F64: case Op::SET_OR_APPEND:
      case Op::GUARD: case Op::BR_TABLE: case Op::BR_TRUE: case Op::BR_FALSE: case Op::RET:
      case Op::TASK_START: case Op::TASK_VIEW: case Op::AWAIT:
      case Op::FIBER_REACT: case Op::FIBER_PENDING: case Op::FIBER_CLAIM:
      case Op::FIBER_FULFILL: case Op::FIBER_REJECT: case Op::FIBER_FORWARD_FAULT:
      case Op::ST_FIELD: case Op::ST_FIELD64: case Op::ST_FIELD_WIDE:
        return false;
      default:
        return true;
    }
  }

  void push(uint32_t pc, uint16_t reg) {
    if (!budget) {
      exhausted = true;
      return;
    }
    --budget;
    if (seen.insert((uint64_t{pc} << 16) | reg).second)
      work.emplace_back(pc, reg);
  }

  size_t budget = 1000000;
  bool exhausted = false;
  std::unordered_set<uint64_t> seen;
  std::vector<std::pair<uint32_t, uint16_t>> work;
};

} // namespace caldril::vm
