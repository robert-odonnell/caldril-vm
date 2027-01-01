#pragma once

#include "runtime/vm/opcodes/opcode_handler.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/slot_storage.h"

namespace caldril::vm::opcodes {

// Memory Operations

class LdLocalHandler : public LocalLoadHandler {
public:
  using LocalLoadHandler::LocalLoadHandler;
};

class StLocalHandler : public LocalStoreHandler {
public:
  using LocalStoreHandler::LocalStoreHandler;
};

class LdFieldHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  Step execute(const DecodedInst& inst, uint32_t instPc) override {
      const auto rd = inst.a;
      const auto ro = inst.b;
      const auto fieldIndex = inst.c;
      if (rd >= frame.regs.size())
        trap(instPc, TrapCode::InvalidReg,
                    "invalid reg r" + std::to_string(rd));
      if (ro >= frame.regs.size())
        trap(instPc, TrapCode::InvalidReg,
                    "invalid reg r" + std::to_string(ro));
      HandleError err{};
      IMemoryManager::ObjectView obj;
      std::size_t slot = 0;
      if (!resolveObjectFieldSlot(ctx.program, &ctx.memory, cellI32(frame.regs[ro]), fieldIndex, obj,
                                  slot, err)) {
        trap(instPc, err.code, err.reason);
      }
      // spec: VM-VAL-009 — the slot's storage is the
      // destination's.
      if (!fieldStorageMatches(ctx.program, fn, rd, obj.typeId, fieldIndex))
        trap(instPc, TrapCode::TypeMismatch,
             fieldStorageMismatch(ctx.program, fn, rd, obj.typeId, fieldIndex, true));
      frame.regs[rd] = (*obj.fields)[slot];
      return Step::Continue;
  }
};

class StFieldHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  Step execute(const DecodedInst& inst, uint32_t instPc) override {
      const auto ro = inst.a;
      const auto fieldIndex = inst.b;
      const auto rs = inst.c;
      if (ro >= frame.regs.size())
        trap(instPc, TrapCode::InvalidReg,
                    "invalid reg r" + std::to_string(ro));
      if (rs >= frame.regs.size())
        trap(instPc, TrapCode::InvalidReg,
                    "invalid reg r" + std::to_string(rs));
      HandleError err{};
      IMemoryManager::ObjectViewMut obj;
      std::size_t slot = 0;
      if (!resolveObjectFieldSlotMut(ctx.program, &ctx.memory, cellI32(frame.regs[ro]), fieldIndex, obj,
                                     slot, err)) {
        trap(instPc, err.code, err.reason);
      }
      // spec: VM-VAL-009 — the source's storage is the
      // slot's.
      if (!fieldStorageMatches(ctx.program, fn, rs, obj.typeId, fieldIndex))
        trap(instPc, TrapCode::TypeMismatch,
             fieldStorageMismatch(ctx.program, fn, rs, obj.typeId, fieldIndex, false));
      const VmModule::VmClassLayout* layout = nullptr;
      if (getFieldLayout(ctx.program, obj.typeId, layout, err)) {
        const bool fieldIsRef = layout->fieldIsRef.size() > fieldIndex &&
                                layout->fieldIsRef[fieldIndex] != 0;
        // The exact type says whether the bits are a reference, so an absent
        // one needs no lookup. 4 may be the integer in a type parameter's slot,
        // unless the loader named the slot's storage a reference.
        const auto value = cellI32(frame.regs[rs]);
        const bool absent = value == kUndefinedHandle ||
            (value == kNullHandle &&
             fieldStorage(ctx.program, obj.typeId, fieldIndex) == SlotStorage::Reference);
        const auto exactTypeId = fieldIsRef && !absent
            ? objectFieldExactType(ctx.program, obj.typeId, fieldIndex)
            : 0;
        if (!checkReferenceWrite(&ctx.memory, cellI32(frame.regs[rs]), fieldIsRef, err,
                               &ctx.program, exactTypeId)) {
          trap(instPc, err.code, err.reason);
        }
      }
      (*obj.fields)[slot] = cellI32(frame.regs[rs]);
      return Step::Continue;
  }
};

class MovHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  Step execute(const DecodedInst& inst, uint32_t instPc) override {
      const auto rd = inst.a;
      const auto rs = inst.b;
      if (rd >= frame.regs.size())
        trap(instPc, TrapCode::InvalidReg,
                    "invalid reg r" + std::to_string(rd));
      if (rs >= frame.regs.size())
        trap(instPc, TrapCode::InvalidReg,
                    "invalid reg r" + std::to_string(rs));
      frame.regs[rd] = frame.regs[rs];
      return Step::Continue;
  }
};

} // namespace caldril::vm::opcodes
