#pragma once

#include "intrinsic_handler.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/vm_opcodes.h"

#include <algorithm>
#include <cstddef>
#include <limits>

namespace caldril::vm::intrinsics {

class ArrayNewHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    const auto elemTypeIdRaw = v.arg(0);
    const auto elemIsRefRaw = v.arg(1);
    const auto size = v.arg(2);
    if (elemTypeIdRaw <= 0)
      trap(TrapCode::TypeMismatch, "invalid array element type");
    if (elemIsRefRaw != 0 && elemIsRefRaw != 1)
      trap(TrapCode::TypeMismatch, "invalid array element reference flag");
    if (size < 0)
      trap(TrapCode::InvalidArray, "invalid array size");
    const auto elemTypeId = static_cast<uint32_t>(elemTypeIdRaw);
    if (elemTypeId >= v.program.typeIsRef.size())
      trap(TrapCode::TypeMismatch, "invalid array element type");
    const auto definitelyReference =
        v.program.typeIsRef[elemTypeId] != 0 ||
        (elemTypeId < v.program.valueLayouts.size() &&
         v.program.valueLayouts[elemTypeId].isValid);
    if (definitelyReference && elemIsRefRaw == 0)
      trap(TrapCode::TypeMismatch, "array reference flag contradicts element type");
    // A conservative true flag is valid for symbolic/generic handle storage.
    // An i64 or f64 element is never a reference, so generic code gets its
    // 8-byte width from the exact witness.
    const auto wideScalar =
        elemTypeId == v.program.i64TypeId || elemTypeId == v.program.f64TypeId;
    const auto elemIsRef = elemIsRefRaw != 0 && !wideScalar;
    const auto width = arrayElementWidth(v.program, elemTypeId, elemIsRef);
    if (!v.setResult(v.memory.allocArray(elemTypeId, elemIsRef,
                                      ArrayStorage(width, static_cast<std::size_t>(size)))))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }
};

class ArrGetHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    HandleError err{};
    IMemoryManager::ArrayView arr{};
    if (!getArrayView(&v.memory, v.arg(0), arr, err))
      trap(err.code, err.reason);
    std::size_t index = 0;
    if (!parseArrayIndex(v.arg(1), arr.items->size(), index, err))
      trap(err.code, err.reason);
    if (!v.setResult64(arr.items->get64(index)))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class ArrSetHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    const auto wide = v.arg64(2);
    HandleError err{};
    IMemoryManager::ArrayViewMut arr{};
    if (!getArrayViewMut(&v.memory, v.arg(0), arr, err))
      trap(err.code, err.reason);
    std::size_t index = 0;
    if (!parseArrayIndex(v.arg(1), arr.items->size(), index, err))
      trap(err.code, err.reason);
    if (!storeArrayElement(v.program, v.memory, arr, index, wide, err))
      trap(err.code, err.reason);
    return Step::Continue;
  }
};

class ArrLenHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    HandleError err{};
    IMemoryManager::ArrayView arr{};
    if (!getArrayView(&v.memory, v.arg(0), arr, err))
      trap(err.code, err.reason);
    if (!v.setResult(static_cast<int32_t>(arr.items->size())))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class ArraySliceHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    HandleError err{};
    IMemoryManager::ArrayView arr{};
    if (!getArrayView(&v.memory, v.arg(0), arr, err))
      trap(err.code, err.reason);
    if (!arr.items)
      trap(TrapCode::InvalidHandle, "invalid array handle");
    std::size_t offsetIndex = 0;
    std::size_t countIndex = 0;
    if (!validateArrayRange(*arr.items, v.arg(1), v.arg(2), offsetIndex, countIndex, err))
      trap(err.code, err.reason);
    auto out = arr.items->slice(offsetIndex, countIndex);
    if (!v.setResult(v.memory.allocArray(arr.elemTypeId, arr.elemIsRef, std::move(out))))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }
};

class ArrayAppendHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    const auto target = v.arg(0);
    HandleError error{};
    IMemoryManager::ArrayView destination{};
    IMemoryManager::ArrayView values{};
    if (!getArrayView(&v.memory, target, destination, error) ||
        !getArrayView(&v.memory, v.arg(1), values, error))
      trap(error.code, error.reason);
    // Values held at a narrower element type are read as the destination's.
    ArrayStorage converted;
    if (destination.elemTypeId != values.elemTypeId) {
      if (!convertElements(v.program, v.memory, destination.elemTypeId, values, converted, error))
        trap(error.code, error.reason);
      if (!getArrayView(&v.memory, target, destination, error))
        trap(error.code, error.reason);
      values.items = &converted;
    }
    if (destination.items->width() != values.items->width())
      trap(TrapCode::TypeMismatch, "array append element types differ");
    const auto limit = static_cast<std::size_t>(std::numeric_limits<int32_t>::max());
    if (destination.items->size() > limit ||
        values.items->size() > limit - destination.items->size())
      trap(TrapCode::InvalidArray, "array append length exceeds supported range");
    // Validate every write before changing the destination, including a value
    // carried by a source array in a shorter-lived store.
    PreparationWork::debit(values.items->size());
    metering::ScanTally scan;
    for (std::size_t index = 0; index < values.items->size(); ++index) {
      scan.examine();
      if (!checkArrayElementClass(v.program, v.memory, destination.elemTypeId,
                                  values.items->get(index), error))
        trap(error.code, error.reason);
      if (!checkReferenceWrite(&v.memory,
              values.items->get(index), destination.elemIsRef, error,
              &v.program, destination.elemTypeId))
        trap(error.code, error.reason);
    }
    const auto length = destination.items->size() + values.items->size();
    uint32_t targetIndex = 0;
    if (!parseArrayHandle(target, targetIndex, error))
      trap(error.code, error.reason);
    if (!v.memory.appendArray(targetIndex, *values.items))
      trap(TrapCode::InvalidArray, "invalid array append");
    if (!v.setResult(static_cast<int32_t>(length)))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }
};

// @array_truncate(a, length): shortens the array in place (INTRINSIC-ARRAY-009).
class ArrayTruncateHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    const auto target = v.arg(0);
    const auto length = v.arg(1);
    HandleError error{};
    IMemoryManager::ArrayView array{};
    if (!getArrayView(&v.memory, target, array, error))
      trap(error.code, error.reason);
    if (length < 0 || static_cast<std::size_t>(length) > array.items->size())
      trap(TrapCode::InvalidArray, "array truncate length is outside the array");
    uint32_t targetIndex = 0;
    if (!parseArrayHandle(target, targetIndex, error))
      trap(error.code, error.reason);
    if (!v.memory.truncateArray(targetIndex, static_cast<std::size_t>(length)))
      trap(TrapCode::InvalidArray, "invalid array truncate");
    if (!v.setResult(length))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

} // namespace caldril::vm::intrinsics
