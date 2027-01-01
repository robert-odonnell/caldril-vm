#pragma once

#include "intrinsic_handler.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/memory/handles.h"
#include <string_view>

namespace caldril::vm::intrinsics {

inline void loadResult(ValueContext& v, ControlContext& c, int32_t handle, IMemoryManager::ObjectView& out) {
  HandleError err{};
  uint32_t index = 0;
  if (!parseObjectHandle(handle, index, err)) {
    throw TrapException(c.instPc, err.code, err.reason);
  }
  if (!v.memory.tryGetObject(index, out)) {
    throw TrapException(c.instPc, TrapCode::InvalidHandle, "invalid result handle");
  }
  if (out.typeId != kResultTypeId) {
    throw TrapException(c.instPc, TrapCode::TypeMismatch, "not a result value");
  }
  const auto& layout = v.program.resultLayout;
  if (!layout.isValid || !out.fields || out.fields->size() < layout.totalSlots()) {
    throw TrapException(c.instPc, TrapCode::InvalidHandle, "invalid result fields");
  }
}

inline bool isAbiReferencePayload(const LoadedProgram& program, int32_t rawTypeId) {
  if (rawTypeId <= 0)
    return false;
  const auto typeId = static_cast<std::size_t>(rawTypeId);
  if (typeId < program.typeIsRef.size() && program.typeIsRef[typeId] != 0)
    return true;
  // Closed structs are semantically values, but generic/result ABI transport
  // carries them as typed object boxes which must be traced as references.
  return typeId < program.valueLayouts.size() &&
         program.valueLayouts[typeId].isValid;
}

// A result payload is a whole cell: its low half in
// PayloadSlot and, for an i64 or f64 payload, its high half in PayloadHighSlot.
inline void storePayload(const LoadedProgram& program, std::vector<int32_t>& fields,
                  int32_t typeId, VmCell payload) {
  const auto& layout = program.resultLayout;
  const auto wide = typeId > 0 &&
      (static_cast<uint32_t>(typeId) == program.i64TypeId ||
       static_cast<uint32_t>(typeId) == program.f64TypeId);
  fields[layout.payloadSlot(ResultLayout::PayloadSlot)] = cellI32(payload);
  fields[layout.payloadSlot(ResultLayout::PayloadHighSlot)] =
      wide ? static_cast<int32_t>(static_cast<uint64_t>(payload) >> 32) : 0;
}

inline VmCell loadPayload(const LoadedProgram& program, const std::vector<int32_t>& fields) {
  const auto& layout = program.resultLayout;
  const auto low = static_cast<uint32_t>(fields[layout.payloadSlot(ResultLayout::PayloadSlot)]);
  const auto high =
      static_cast<uint32_t>(fields[layout.payloadSlot(ResultLayout::PayloadHighSlot)]);
  return static_cast<VmCell>((static_cast<uint64_t>(high) << 32) | low);
}

// Allocates a result, makes it the call's result, and
// returns its fields for the caller to fill.
inline std::vector<int32_t>& allocResult(ValueContext& v, ControlContext& c) {
  const auto& layout = v.program.resultLayout;
  if (!layout.isValid)
    throw TrapException(c.instPc, TrapCode::InvalidIntrinsic, "result layout missing");

  const auto handle =
      v.memory.allocObject(kResultTypeId, layout.totalSlots());
  if (!v.setResult(handle))
    throw TrapException(c.instPc, TrapCode::InvalidReg, "invalid reg r0");

  HandleError err{};
  uint32_t index = 0;
  if (!parseObjectHandle(handle, index, err))
    throw TrapException(c.instPc, err.code, err.reason);

  IMemoryManager::ObjectViewMut result{};
  if (!v.memory.tryGetObjectMut(index, result))
    throw TrapException(c.instPc, TrapCode::InvalidHandle, "invalid result handle");
  if (!result.fields || result.fields->size() < layout.totalSlots())
    throw TrapException(c.instPc, TrapCode::InvalidHandle, "invalid result fields");
  return *result.fields;
}

// A success result carrying a payload of the exact runtime type typeId.
inline void makeOk(ValueContext& v, ControlContext& c, int32_t typeId, VmCell payload) {
  auto& fields = allocResult(v, c);
  const auto& layout = v.program.resultLayout;
  int32_t flags = ResultLayout::OkMask;
  if (isAbiReferencePayload(v.program, typeId))
    flags |= ResultLayout::PayloadRefMask;

  fields[layout.payloadSlot(ResultLayout::FlagsSlot)] = flags;
  storePayload(v.program, fields, typeId, payload);
  fields[layout.payloadSlot(ResultLayout::ErrSlot)] = 0;
  fields[layout.payloadSlot(ResultLayout::TypeIdSlot)] = typeId;
  v.memory.maybeCollect(v.buildRoots);
}

// An error result carrying errValue.
inline void makeFail(ValueContext& v, ControlContext& c, int32_t errValue) {
  auto& fields = allocResult(v, c);
  const auto& layout = v.program.resultLayout;
  fields[layout.payloadSlot(ResultLayout::FlagsSlot)] = 0;
  fields[layout.payloadSlot(ResultLayout::PayloadSlot)] = 0;
  fields[layout.payloadSlot(ResultLayout::ErrSlot)] = errValue;
  fields[layout.payloadSlot(ResultLayout::TypeIdSlot)] = 0;
  fields[layout.payloadSlot(ResultLayout::PayloadHighSlot)] = 0;
  v.memory.maybeCollect(v.buildRoots);
}

class ResultOkHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    const auto handle = v.arg(0);
    IMemoryManager::ObjectView result{};
    loadResult(v, c, handle, result);

    const auto& layout = v.program.resultLayout;
    const auto flags = (*result.fields)[layout.payloadSlot(ResultLayout::FlagsSlot)];
    const auto ok = (flags & ResultLayout::OkMask) != 0 ? 1 : 0;
    if (!v.setResult(ok))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class ResultErrHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    const auto handle = v.arg(0);
    IMemoryManager::ObjectView result{};
    loadResult(v, c, handle, result);

    const auto& layout = v.program.resultLayout;
    const auto errValue = (*result.fields)[layout.payloadSlot(ResultLayout::ErrSlot)];
    if (!v.setResult(errValue))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class ResultGetTypedHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    const auto expectedTypeId = v.arg(0);
    const auto handle = v.arg(1);
    IMemoryManager::ObjectView result{};
    loadResult(v, c, handle, result);

    const auto& layout = v.program.resultLayout;
    const auto flags = (*result.fields)[layout.payloadSlot(ResultLayout::FlagsSlot)];
    if ((flags & ResultLayout::OkMask) == 0) {
      trap(TrapCode::InvalidIntrinsic, "result has error");
    }
    const auto storedTypeId = (*result.fields)[layout.payloadSlot(ResultLayout::TypeIdSlot)];
    if (expectedTypeId != 0 && storedTypeId != 0 && expectedTypeId != storedTypeId) {
      trap(TrapCode::TypeMismatch, "result payload type mismatch");
    }
    const auto payload = loadPayload(v.program, *result.fields);
    if (!v.setResult64(payload))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

} // namespace caldril::vm::intrinsics
