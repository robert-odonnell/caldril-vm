#pragma once

#include <algorithm>
#include <limits>

#include "intrinsic_handler.h"
#include "runtime/vm/natives/natives.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/closure_call_sites.h"
#include "runtime/vm/memory/handles.h"

namespace caldril::vm::intrinsics {

// A scalar box holds the compiler-supplied type witness and the value's whole
// cell: its low half in PayloadSlot and, for an i64 or f64, its high half in
// PayloadHighSlot (INTRINSIC-CORE-002).
class ScalarBoxHandler : public IntrinsicHandler {
protected:
  using IntrinsicHandler::IntrinsicHandler;

  void box(int32_t typeIdRaw, VmCell payload, bool wide) {
    const auto& layout = v.program.boxLayout;
    if (!layout.isValid)
      trap(TrapCode::InvalidIntrinsic, "box layout missing");

    const auto handle = v.memory.allocObject(kBoxTypeId, layout.totalSlots());
    if (!v.setResult(handle))
      trap(TrapCode::InvalidReg, "invalid reg r0");

    HandleError err{};
    uint32_t index = 0;
    if (!parseObjectHandle(handle, index, err))
      trap(err.code, err.reason);

    IMemoryManager::ObjectViewMut box{};
    if (!v.memory.tryGetObjectMut(index, box))
      trap(TrapCode::InvalidHandle, "invalid box handle");
    if (!box.fields || box.fields->size() < layout.totalSlots())
      trap(TrapCode::InvalidHandle, "invalid box fields");

    (*box.fields)[layout.payloadSlot(BoxLayout::TypeIdSlot)] = typeIdRaw;
    (*box.fields)[layout.payloadSlot(BoxLayout::PayloadSlot)] = cellI32(payload);
    (*box.fields)[layout.payloadSlot(BoxLayout::PayloadHighSlot)] =
        wide ? static_cast<int32_t>(static_cast<uint64_t>(payload) >> 32) : 0;

    v.memory.maybeCollect(v.buildRoots);
  }

  void setNarrow(int32_t value) {
    if (!v.setResult(value))
      trap(TrapCode::InvalidReg, "invalid reg r0");
  }
};

class BoxBoolHandler : public ScalarBoxHandler {
public:
  using ScalarBoxHandler::ScalarBoxHandler;

  Step execute() override {
    box(v.arg(0), v.arg(1) ? 1 : 0, false);
    return Step::Continue;
  }
};

class BoxF64Handler : public ScalarBoxHandler {
public:
  using ScalarBoxHandler::ScalarBoxHandler;

  Step execute() override {
    box(v.arg(0), v.arg64(1), true);
    return Step::Continue;
  }
};

enum class RuntimeValueKind : uint8_t {
  Object,
  BoxedValue,
  AggregateBox,
  String,
  BigInt,
  Array,
  Result,
};

struct RuntimeValueReference {
  RuntimeValueKind kind{RuntimeValueKind::Object};
  int32_t rawValue = 0;
  int32_t objectHandle = 0;
  uint32_t typeId = 0;
  uint32_t arrayElementTypeId = 0;
  uint32_t exposedTypeId = 0;
  VmCell payload = 0;  // a boxed scalar's whole cell: both halves for an i64 or f64
  int32_t sourceInterfaceHandle = 0;
  uint32_t sourceInterfaceTypeId = 0;
};

enum class RuntimeTypeMatchKind : uint8_t {
  Null,
  Mismatch,
  ConvertedValue,
  InterfaceBox,
};

struct RuntimeTypeMatch {
  RuntimeTypeMatchKind kind{RuntimeTypeMatchKind::Mismatch};
  uint32_t targetTypeId = 0;
  VmCell convertedValue = 0;  // whole cell: a boxed i64 or f64 needs both halves
  RuntimeValueReference source{};
  std::size_t interfaceIndex = 0;
};

class RuntimeTypeOperations {
public:
  RuntimeTypeOperations(const LoadedProgram& program, IMemoryManager& memory, uint32_t pc)
      : program_(program), memory_(memory), pc_(pc) {}

  struct CastResult {
    VmCell value;
    bool allocated;
  };

  CastResult cast(int32_t target, int32_t value) {
    const auto match = matchRuntimeType(target, value);
    if (match.kind == RuntimeTypeMatchKind::Mismatch) {
      const auto* descriptor = runtimeTypeDescriptor(program_, match.targetTypeId);
      const auto name = descriptor == nullptr || descriptor->displayName.empty()
          ? "t#" + std::to_string(match.targetTypeId)
          : descriptor->displayName;
      fail(TrapCode::TypeMismatch,
           "object is not assignable to '" + name + "'");
    }

    if (match.kind == RuntimeTypeMatchKind::InterfaceBox)
      return {static_cast<VmCell>(boxInterface(match)), true};
    const bool wide = match.targetTypeId == program_.i64TypeId || match.targetTypeId == program_.f64TypeId;
    return {wide ? match.convertedValue : cellI32(match.convertedValue), false};
  }

  bool test(int32_t target, int32_t value) {
    // spec: VM-LAYOUT-008(4) — a class type template's definition as the
    // witness: whether the value is an instance of any of its
    // instantiations, or of a class derived from one.
    if (target > 0 && isClassTemplateDefinition(program_, static_cast<uint32_t>(target))) {
      bool matches = false;
      if (!isAbsentHandle(value)) {
        const auto source = resolveRuntimeValue(value);
        matches = source.kind == RuntimeValueKind::Object &&
            instantiatesClassTemplate(program_, source.typeId, static_cast<uint32_t>(target));
      }
      return matches;
    }

    const auto match = matchRuntimeType(target, value);
    return match.kind == RuntimeTypeMatchKind::ConvertedValue ||
        match.kind == RuntimeTypeMatchKind::InterfaceBox;
  }

protected:
  // spec: VM-LAYOUT-006(2)
  RuntimeTypeMatch matchRuntimeType(int32_t rawTypeId, int32_t value) {
    const auto targetTypeId = requireTargetType(rawTypeId);
    const auto targetKind = runtimeTypeKind(program_, targetTypeId);
    if (isAbsentHandle(value)) {
      RuntimeTypeMatch result{RuntimeTypeMatchKind::Null};
      result.targetTypeId = targetTypeId;
      // The same absent reference in the new type. A scalar has none, and 4
      // there would be a number: it keeps the zero it always had.
      const auto* target = runtimeTypeDescriptor(program_, targetTypeId);
      const bool aggregate = targetTypeId < program_.valueLayouts.size() &&
          program_.valueLayouts[targetTypeId].isValid;
      if (targetKind != RuntimeTypeKind::Value || aggregate || (target && target->nullableScalarTypeId != 0))
        result.convertedValue = value;
      return result;
    }

    const auto source = resolveRuntimeValue(value);
    auto converted = [&](VmCell convertedValue) {
      RuntimeTypeMatch result{RuntimeTypeMatchKind::ConvertedValue};
      result.targetTypeId = targetTypeId;
      result.convertedValue = convertedValue;
      result.source = source;
      return result;
    };
    auto mismatch = [&] {
      RuntimeTypeMatch result{RuntimeTypeMatchKind::Mismatch};
      result.targetTypeId = targetTypeId;
      result.source = source;
      return result;
    };

    if (source.kind == RuntimeValueKind::BoxedValue) {
      // T? for a scalar is carried by the original box, including both
      // payload words for an i64 or f64. Only casting to T unboxes it.
      const auto* target = runtimeTypeDescriptor(program_, targetTypeId);
      if (target && target->nullableScalarTypeId == source.typeId)
        return converted(value);
      if (targetKind == RuntimeTypeKind::Value &&
          source.typeId == targetTypeId) {
        return converted(source.payload);
      }
      return mismatch();
    }
    if (source.kind == RuntimeValueKind::AggregateBox) {
      if (targetKind == RuntimeTypeKind::Value &&
          source.typeId == targetTypeId) {
        return converted(source.objectHandle);
      }
      return mismatch();
    }

    if (targetKind == RuntimeTypeKind::Object) {
      return converted(source.kind == RuntimeValueKind::Object
          ? source.objectHandle
          : source.rawValue);
    }
    if (targetKind == RuntimeTypeKind::Handle)
      return converted(source.rawValue);

    if (source.kind == RuntimeValueKind::BigInt) {
      return targetKind == RuntimeTypeKind::BigInt
          ? converted(source.rawValue)
          : mismatch();
    }
    if (source.kind == RuntimeValueKind::String) {
      return targetKind == RuntimeTypeKind::String
          ? converted(source.rawValue)
          : mismatch();
    }
    if (source.kind == RuntimeValueKind::Array) {
      const auto* target = runtimeTypeDescriptor(program_, targetTypeId);
      return targetKind == RuntimeTypeKind::Array && target != nullptr &&
              target->elementTypeId == source.arrayElementTypeId
          ? converted(source.rawValue)
          : mismatch();
    }
    if (source.kind == RuntimeValueKind::Result) {
      return mismatch();
    }
    // spec: VM-LAYOUT-010(5) — a closure is a value of every
    // function type it is callable through (VM-VER-017(3)).
    if (targetKind == RuntimeTypeKind::Function) {
      return closureCallAgrees(program_, targetTypeId, source.exposedTypeId)
          ? converted(source.objectHandle)
          : mismatch();
    }

    if (source.typeId == kHostObjectTypeId) {
      return nativeInterfaceIs(program_, source.sourceInterfaceTypeId, targetTypeId)
          ? converted(source.objectHandle)
          : mismatch();
    }

    if (targetKind == RuntimeTypeKind::Class) {
      if (!classAssignableTo(program_, source.typeId, targetTypeId))
        return mismatch();
      return converted(source.objectHandle);
    }

    if (targetKind == RuntimeTypeKind::Interface) {
      std::size_t interfaceIndex = 0;
      if (!findInterface(source.typeId, targetTypeId, interfaceIndex))
        return mismatch();
      // spec: VM-LOAD-016(4) — a shape's values are never boxed: the raw
      // class handle, with nothing allocated.
      if (isShapeType(program_, targetTypeId))
        return converted(source.objectHandle);
      RuntimeTypeMatch result{};
      result.targetTypeId = targetTypeId;
      result.source = source;
      result.interfaceIndex = interfaceIndex;
      if (source.sourceInterfaceHandle != 0 &&
          source.sourceInterfaceTypeId == targetTypeId) {
        result.kind = RuntimeTypeMatchKind::ConvertedValue;
        result.convertedValue = source.sourceInterfaceHandle;
      } else {
        result.kind = RuntimeTypeMatchKind::InterfaceBox;
      }
      return result;
    }

    if (targetKind == RuntimeTypeKind::Reference &&
        source.typeId == targetTypeId) {
      return converted(source.objectHandle);
    }

    return mismatch();
  }

  int32_t boxInterface(const RuntimeTypeMatch& match) {
    const auto& layout = program_.ifaceBoxLayout;
    if (!layout.isValid)
      fail(TrapCode::InvalidIntrinsic, "interface box layout missing");

    const auto boxHandle =
        memory_.allocObject(kIfaceBoxTypeId, layout.totalSlots());
    if (boxHandle == 0)
      fail(TrapCode::InvalidHandle, "failed to allocate interface box");

    HandleError error{};
    uint32_t boxIndex = 0;
    if (!parseObjectHandle(boxHandle, boxIndex, error))
      fail(error.code, error.reason);

    IMemoryManager::ObjectViewMut box{};
    if (!memory_.tryGetObjectMut(boxIndex, box) || !box.fields ||
        box.fields->size() < layout.totalSlots()) {
      fail(TrapCode::InvalidHandle, "invalid interface box");
    }
    (*box.fields)[layout.payloadSlot(IfaceBoxLayout::TargetObjSlot)] =
        match.source.objectHandle;
    (*box.fields)[layout.payloadSlot(IfaceBoxLayout::ItableIndexSlot)] =
        static_cast<int32_t>(match.interfaceIndex);
    return boxHandle;
  }

private:
  const LoadedProgram& program_;
  IMemoryManager& memory_;
  uint32_t pc_;

  [[noreturn]] void fail(TrapCode code, std::string reason) {
    throw TrapException(pc_, code, std::move(reason));
  }

  uint32_t requireTargetType(int32_t rawTypeId) {
    if (rawTypeId <= 0)
      fail(TrapCode::TypeMismatch, "invalid runtime type witness");
    const auto typeId = static_cast<uint32_t>(rawTypeId);
    if (runtimeTypeKind(program_, typeId) == RuntimeTypeKind::Unknown)
      fail(TrapCode::TypeMismatch, "invalid runtime type witness");
    return typeId;
  }

protected:
  RuntimeValueReference resolveRuntimeValue(int32_t value) {
    if (value <= 0)
      fail(TrapCode::InvalidHandle, "invalid runtime value handle");

    const auto tag = static_cast<uint32_t>(value) &
                     static_cast<uint32_t>(kRefTagMask);
    HandleError error{};
    uint32_t index = 0;
    if (tag == static_cast<uint32_t>(RefTag::Str)) {
      std::string_view text;
      if (!parseStringHandle(value, index, error) ||
          !memory_.tryGetString(index, text)) {
        fail(TrapCode::InvalidHandle, "invalid string handle");
      }
      RuntimeValueReference result{};
      result.kind = RuntimeValueKind::String;
      result.rawValue = value;
      result.typeId = program_.stringTypeId;
      return result;
    }
    if (tag == static_cast<uint32_t>(RefTag::Arr)) {
      IMemoryManager::ArrayView array{};
      if (!parseArrayHandle(value, index, error) ||
          !memory_.tryGetArray(index, array)) {
        fail(TrapCode::InvalidHandle, "invalid array handle");
      }
      RuntimeValueReference result{};
      result.kind = RuntimeValueKind::Array;
      result.rawValue = value;
      result.arrayElementTypeId = array.elemTypeId;
      return result;
    }
    if (tag != static_cast<uint32_t>(RefTag::Obj) ||
        !parseObjectHandle(value, index, error)) {
      fail(TrapCode::InvalidHandle, "invalid runtime value handle");
    }

    IMemoryManager::ObjectView object{};
    if (!memory_.tryGetObject(index, object))
      fail(TrapCode::InvalidHandle, "invalid object handle");
    if (object.typeId == kBigIntTypeId) {
      RuntimeValueReference result{};
      result.kind = RuntimeValueKind::BigInt;
      result.rawValue = value;
      result.typeId = program_.bigIntTypeId;
      return result;
    }
    if (object.typeId == kBoxTypeId)
      return resolveBox(object);
    if (object.typeId == kHostObjectTypeId) {
      // A native interface instance: its type is the interface
      // it was made as.
      RuntimeValueReference result{};
      result.kind = RuntimeValueKind::Object;
      result.rawValue = value;
      result.objectHandle = value;
      result.typeId = kHostObjectTypeId;
      result.sourceInterfaceTypeId = object.fields && !object.fields->empty()
          ? static_cast<uint32_t>((*object.fields)[HostObjectLayout::InterfaceSlot]) : 0u;
      return result;
    }
    if (object.typeId == kIfaceBoxTypeId)
      return resolveInterfaceBox(value, object);
    if (object.typeId == kResultTypeId) {
      RuntimeValueReference result{};
      result.kind = RuntimeValueKind::Result;
      result.rawValue = value;
      return result;
    }
    if (object.typeId < program_.valueLayouts.size() &&
        program_.valueLayouts[object.typeId].isValid) {
      const auto& layout = program_.valueLayouts[object.typeId];
      constexpr auto slotSize = static_cast<uint32_t>(sizeof(int32_t));
      if (layout.size == 0 || layout.size % slotSize != 0 ||
          !object.fields || object.fields->size() != layout.size / slotSize) {
        fail(TrapCode::InvalidHandle, "invalid aggregate box payload");
      }
      RuntimeValueReference result{};
      result.kind = RuntimeValueKind::AggregateBox;
      result.rawValue = value;
      result.objectHandle = value;
      result.typeId = object.typeId;
      return result;
    }
    if (runtimeTypeKind(program_, object.typeId) != RuntimeTypeKind::Class)
      fail(TrapCode::InvalidHandle, "object has an invalid runtime type id");

    RuntimeValueReference result{};
    result.kind = RuntimeValueKind::Object;
    result.rawValue = value;
    result.objectHandle = value;
    result.typeId = object.typeId;
    if (object.typeId < program_.closureExposedTypeIds.size())
      result.exposedTypeId = program_.closureExposedTypeIds[object.typeId];
    return result;
  }

private:
  RuntimeValueReference resolveBox(const IMemoryManager::ObjectView& box) {
    const auto& layout = program_.boxLayout;
    if (!layout.isValid || !box.fields || box.fields->size() < layout.totalSlots())
      fail(TrapCode::InvalidHandle, "invalid boxed value");

    const auto rawTypeId =
        (*box.fields)[layout.payloadSlot(BoxLayout::TypeIdSlot)];
    if (rawTypeId <= 0)
      fail(TrapCode::InvalidHandle, "boxed value has an invalid type id");
    const auto typeId = static_cast<uint32_t>(rawTypeId);
    if (runtimeTypeKind(program_, typeId) != RuntimeTypeKind::Value)
      fail(TrapCode::InvalidHandle, "boxed value has an invalid type id");

    RuntimeValueReference result{};
    result.kind = RuntimeValueKind::BoxedValue;
    result.rawValue = 0;
    result.typeId = typeId;
    const auto low = static_cast<uint32_t>(
        (*box.fields)[layout.payloadSlot(BoxLayout::PayloadSlot)]);
    const auto high = static_cast<uint32_t>(
        (*box.fields)[layout.payloadSlot(BoxLayout::PayloadHighSlot)]);
    result.payload = static_cast<VmCell>((static_cast<uint64_t>(high) << 32) | low);
    return result;
  }

  RuntimeValueReference resolveInterfaceBox(
      int32_t sourceHandle,
      const IMemoryManager::ObjectView& box) {
    const auto& layout = program_.ifaceBoxLayout;
    if (!layout.isValid || !box.fields || box.fields->size() < layout.totalSlots())
      fail(TrapCode::InvalidHandle, "invalid interface box");

    const auto targetHandle =
        (*box.fields)[layout.payloadSlot(IfaceBoxLayout::TargetObjSlot)];
    const auto rawInterfaceIndex =
        (*box.fields)[layout.payloadSlot(IfaceBoxLayout::ItableIndexSlot)];
    if (rawInterfaceIndex < 0)
      fail(TrapCode::InvalidHandle, "invalid interface table index");

    HandleError error{};
    uint32_t targetIndex = 0;
    if (!parseObjectHandle(targetHandle, targetIndex, error))
      fail(TrapCode::InvalidHandle, "invalid interface target handle");

    IMemoryManager::ObjectView target{};
    if (!memory_.tryGetObject(targetIndex, target) ||
        runtimeTypeKind(program_, target.typeId) != RuntimeTypeKind::Class) {
      fail(TrapCode::InvalidHandle, "invalid interface target object");
    }
    if (target.typeId >= program_.classVtables.size())
      fail(TrapCode::InvalidHandle, "interface target has no dispatch table");

    const auto interfaceIndex = static_cast<std::size_t>(rawInterfaceIndex);
    const auto& dispatch = program_.classVtables[target.typeId];
    if (interfaceIndex >= dispatch.itableOffsets.size())
      fail(TrapCode::InvalidHandle, "invalid interface table index");
    const auto interfaceTypeId = dispatch.itableOffsets[interfaceIndex].ifaceTypeId;
    if (runtimeTypeKind(program_, interfaceTypeId) != RuntimeTypeKind::Interface)
      fail(TrapCode::InvalidHandle, "interface box has an invalid type id");

    RuntimeValueReference result{};
    result.kind = RuntimeValueKind::Object;
    result.rawValue = sourceHandle;
    result.objectHandle = targetHandle;
    result.typeId = target.typeId;
    if (target.typeId < program_.closureExposedTypeIds.size())
      result.exposedTypeId = program_.closureExposedTypeIds[target.typeId];
    result.sourceInterfaceHandle = sourceHandle;
    result.sourceInterfaceTypeId = interfaceTypeId;
    return result;
  }

  bool findInterface(uint32_t actualTypeId,
                     uint32_t targetTypeId,
                     std::size_t& interfaceIndex) const {
    return tryFindInterfaceDispatch(
        program_, actualTypeId, targetTypeId, interfaceIndex);
  }
};

class RuntimeTypeHandler : public IntrinsicHandler, protected RuntimeTypeOperations {
public:
  RuntimeTypeHandler(ValueContext& value, ControlContext& control)
      : IntrinsicHandler(value, control),
        RuntimeTypeOperations(value.program, value.memory, control.instPc) {}
};

// @to_object<T>(value): the value as an object. A reference or a struct's
// aggregate box is already one; a scalar is boxed under its witness.
class ToObjectHandler : public ScalarBoxHandler {
public:
  using ScalarBoxHandler::ScalarBoxHandler;

  Step execute() override {
    const auto rawType = v.arg(0);
    const auto typeId = static_cast<uint32_t>(rawType);
    if (rawType <= 0 || runtimeTypeKind(v.program, typeId) == RuntimeTypeKind::Unknown)
      trap(TrapCode::TypeMismatch, "invalid runtime type witness");
    const auto isReference =
        typeId < v.program.typeIsRef.size() && v.program.typeIsRef[typeId] != 0;
    const auto isStruct = typeId < v.program.valueLayouts.size() &&
        v.program.valueLayouts[typeId].isValid;
    if (isReference || isStruct) {
      validateReference(v.arg(1));
      setNarrow(v.arg(1));
      return Step::Continue;
    }
    const auto wide = typeId == v.program.i64TypeId || typeId == v.program.f64TypeId;
    box(rawType, v.arg64(1), wide);
    return Step::Continue;
  }
};

// @is_closure(value), Caldril's Object.is_closure (INTRINSIC-CORE-014,
// VM-LAYOUT-010(4)): whether a reference is a closure of any function type,
// whichever module declared that type. A closure is an object whose runtime
// type has an implementing function in the program-wide table CALL_CLOSURE
// dispatches through (VM-LAYOUT-010(1)); the loader fills it for every
// module's closures, so no witness is needed. Null and every other reference,
// an interface box included, give false; an invalid handle traps, as
// TYPE_TEST's operand does.
class IsClosureHandler : public RuntimeTypeHandler {
public:
  using RuntimeTypeHandler::RuntimeTypeHandler;

  Step execute() override {
    if (!v.requireArgs(1))
      trap(TrapCode::InvalidCallArgs, "invalid @is_closure args");
    const auto value = v.arg(0);
    auto closure = false;
    if (!isAbsentHandle(value)) {
      const auto source = resolveRuntimeValue(value);
      if (source.kind == RuntimeValueKind::Object && source.sourceInterfaceHandle == 0 &&
          source.typeId < v.program.closureFuncs.size()) {
        const auto target = v.program.closureFuncs[source.typeId];
        closure = target.moduleIndex != std::numeric_limits<uint16_t>::max() &&
            target.moduleIndex < v.program.modules.size();
      }
    }
    if (!v.setResult(closure ? 1 : 0))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

// spec: VM-LAYOUT-011(1)
// @is_array(value): whether a reference is an array of any element type,
// whichever module made it. The handle's tag says so, and the heap that it is
// live. A string, a buffer view and a collection are not arrays.
class IsArrayHandler : public RuntimeTypeHandler {
public:
  using RuntimeTypeHandler::RuntimeTypeHandler;

  Step execute() override {
    if (!v.requireArgs(1))
      trap(TrapCode::InvalidCallArgs, "invalid @is_array args");
    const auto value = v.arg(0);
    const auto array = !isAbsentHandle(value) &&
        resolveRuntimeValue(value).kind == RuntimeValueKind::Array;
    if (!v.setResult(array ? 1 : 0))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

// spec: VM-LAYOUT-011(2), VM-LAYOUT-011(3)
// @array_get_object(array, index): the element as an object. The array's own
// element type says how the slot is stored: a reference, a struct's box or a
// nullable scalar's box is given as it is, and a scalar is boxed under its type.
class ArrayGetObjectHandler : public ScalarBoxHandler {
public:
  using ScalarBoxHandler::ScalarBoxHandler;

  Step execute() override {
    if (!v.requireArgs(2))
      trap(TrapCode::InvalidCallArgs, "invalid @array_get_object args");
    HandleError err{};
    IMemoryManager::ArrayView array{};
    if (!getArrayView(&v.memory, v.arg(0), array, err))
      trap(err.code, err.reason);
    std::size_t index = 0;
    if (!parseArrayIndex(v.arg(1), array.items->size(), index, err))
      trap(err.code, err.reason);
    // Copied out: the box's allocation may move or collect the storage.
    const auto typeId = array.elemTypeId;
    const auto element = array.items->get64(index);

    const auto* type = runtimeTypeDescriptor(v.program, typeId);
    // spec: VM-CAP-002 — an object box would hide a capability from the
    // checks that keep it in its isolate.
    if (type == nullptr ||
        (typeId < v.program.typeIsCapability.size() && v.program.typeIsCapability[typeId] != 0))
      trap(TrapCode::TypeMismatch, "the array's element type has no object form");
    const auto isStruct = typeId < v.program.valueLayouts.size() &&
        v.program.valueLayouts[typeId].isValid;
    if (type->kind != RuntimeTypeKind::Value || type->nullableScalarTypeId != 0 || isStruct) {
      validateReference(cellI32(element));
      setNarrow(cellI32(element));
      return Step::Continue;
    }
    box(static_cast<int32_t>(typeId), element,
        typeId == v.program.i64TypeId || typeId == v.program.f64TypeId);
    return Step::Continue;
  }
};

// spec: INTRINSIC-015, VM-VAL-003. A valid receiver without the requested
// contract falls back to program dispatch only at the support probe.
class LayoutHandler : public ScalarBoxHandler {
protected:
  using ScalarBoxHandler::ScalarBoxHandler;
  enum Operation { Read = 1, Own = 2, Has = 4, ObjectPrototype = 8 };

  const ClassFieldTable* resolve(int32_t op, IMemoryManager::ObjectView& object) {
    const auto handle = v.arg(0);
    if ((handle & kRefTagMask) != static_cast<int>(RefTag::Obj)) {
      validateReference(handle);
      return nullptr;
    }
    HandleError err{};
    uint32_t index = 0;
    if (!parseObjectHandle(handle, index, err) || !v.memory.tryGetObject(index, object))
      trap(TrapCode::InvalidHandle, "invalid layout receiver");
    if (object.typeId >= v.program.classFields.size()) return nullptr;
    const auto& table = v.program.classFields[object.typeId];
    return table.isValid && (table.access & op) ? &table : nullptr;
  }

  Step lookup(Operation op) {
    IMemoryManager::ObjectView object{};
    const auto* table = resolve(op, object);
    if (!table || !object.fields)
      trap(TrapCode::TypeMismatch, "layout does not support this lookup");
    std::string_view key;
    HandleError err{};
    if (!getStringView(&v.memory, v.arg(1), key, err))
      trap(err.code, err.reason);

    const auto& names = table->lookupMembers.empty() ? table->outputMembers : table->lookupMembers;
    size_t lo = 0, hi = names.size();
    while (lo < hi) {
      const auto mid = lo + (hi - lo) / 2;
      const auto& [name, ordinal] = names[mid];
      visit();
      meterBytes(1 + std::min(name.size(), key.size()));
      const int cmp = name.compare(key);
      if (cmp < 0) { lo = mid + 1; continue; }
      if (cmp > 0) { hi = mid; continue; }
      const auto& slot = table->fields[ordinal];
      const auto& fields = *object.fields;
      if (slot.slot >= fields.size() || slot.presenceSlot >= fields.size() ||
          (slot.byteSize == 8 && slot.slot + 1 >= fields.size()))
        trap(TrapCode::InvalidHandle, "layout field out of range");
      const auto low = fields[slot.slot];
      if (slot.isReference) validateReference(low);
      if (slot.presenceMask && !low && !(fields[slot.presenceSlot] & slot.presenceMask)) break;
      if (op != Read) setNarrow(1);
      else if (slot.isReference) setNarrow(low);
      else if (slot.typeId == v.program.f64TypeId && slot.byteSize == 8)
        box(slot.typeId, static_cast<uint32_t>(low) |
              (static_cast<uint64_t>(fields[slot.slot + 1]) << 32), true);
      else if (slot.typeId == v.program.boolTypeId && slot.byteSize == 4)
        box(slot.typeId, low != 0, false);
      else trap(TrapCode::TypeMismatch, "invalid layout scalar");
      return Step::Continue;
    }
    // Keep this list in step with ProgramLowering.ObjectPrototype.
    if (op == Has && (table->access & ObjectPrototype)) {
      constexpr std::string_view inherited[] = {
          "constructor", "hasOwnProperty", "isPrototypeOf", "propertyIsEnumerable",
          "toLocaleString", "toString", "valueOf", "__proto__"};
      for (auto name : inherited) {
        visit();
        if (name == key) { setNarrow(1); return Step::Continue; }
      }
    }
    setNarrow(op == Read ? kUndefinedHandle : 0);
    return Step::Continue;
  }
};

class LayoutSupportsHandler final : public LayoutHandler {
public:
  using LayoutHandler::LayoutHandler;
  Step execute() override {
    const auto op = v.arg(1);
    if (op != Read && op != Own && op != Has)
      trap(TrapCode::TypeMismatch, "invalid layout operation");
    IMemoryManager::ObjectView object{};
    setNarrow(resolve(op, object) != nullptr);
    return Step::Continue;
  }
};

class LayoutReadHandler final : public LayoutHandler {
public:
  using LayoutHandler::LayoutHandler;
  Step execute() override { return lookup(Read); }
};

class LayoutHasHandler final : public LayoutHandler {
public:
  using LayoutHandler::LayoutHandler;
  Step execute() override { return lookup(v.arg(2) ? Has : Own); }
};

// spec: INTRINSIC-015, VM-GC-011(2), TS-RECORD-004(14).
// Only the owner's typed method may use this representation. In particular,
// a string index, an output field or a lookup operation is never a write key.
class LayoutWriteHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    if (!v.requireArgs(3)) trap(TrapCode::InvalidCallArgs, "invalid @layout_write args");
    const auto receiver = v.arg(0);
    const auto ordinal = static_cast<uint32_t>(v.arg(1));
    const auto value = v.arg(2);
    HandleError err{};
    uint32_t token = 0;
    if (!parseObjectHandle(receiver, token, err)) trap(err.code, err.reason);
    IMemoryManager::ObjectViewMut object{};
    if (!v.memory.tryGetObjectMut(token, object) || !object.fields)
      trap(TrapCode::InvalidHandle, "invalid object handle");
    const auto type = object.typeId;
    if (type >= v.program.classFields.size())
      trap(TrapCode::TypeMismatch, "missing write layout");
    const auto& table = v.program.classFields[type];
    if (!table.isValid || table.writeModule != c.frame.moduleIndex ||
        ordinal >= table.fields.size() || !table.fields[ordinal].writePrefix)
      trap(TrapCode::TypeMismatch, "layout does not authorize this write");
    const auto& slot = table.fields[ordinal];
    const auto last = std::max({slot.slot, slot.presenceSlot, table.orderSlot});
    if (last >= object.fields->size())
      trap(TrapCode::InvalidHandle, "layout field out of range");
    // The loader admits only the complete object? carrier, never a narrower
    // type or an untraced capability. Use the same barrier as ST_FIELD.
    if (!checkReferenceWrite(&v.memory, value, true, err, &v.program, slot.typeId))
      trap(err.code, err.reason);
    const auto previous = (*object.fields)[slot.slot];
    const auto order = (*object.fields)[table.orderSlot];
    validateReference(previous);
    validateReference(order);
    const bool missing = !previous && !((*object.fields)[slot.presenceSlot] & slot.presenceMask);
    if (missing && (!isAbsentHandle(order) || slot.nameRank != slot.writePrefix)) {
      const auto result = movedToEnd(table, slot, order);
      if (!checkReferenceWrite(&v.memory, result, true, err))
        trap(err.code, err.reason);
      if (!v.memory.tryGetObjectMut(token, object) || object.typeId != type ||
          !object.fields || last >= object.fields->size())
        trap(TrapCode::InvalidHandle, "invalid object handle");
      // All checks and allocations are complete. No safepoint during publication.
      (*object.fields)[table.orderSlot] = result;
    }
    (*object.fields)[slot.slot] = value;
    if (!value) (*object.fields)[slot.presenceSlot] |= slot.presenceMask;
    return Step::Continue;
  }

private:
  int32_t movedToEnd(const ClassFieldTable& table, const ClassFieldSlot& slot, int32_t order) {
    const auto& pool = v.module.stringPool;
    const auto& name = pool[table.orderNames[slot.nameRank - 1]];
    const bool initial = isAbsentHandle(order);
    IMemoryManager::ArrayView array{};
    HandleError err{};
    if (!initial) {
      if (!getArrayView(&v.memory, order, array, err)) trap(err.code, err.reason);
      if (!array.items || !array.elemIsRef || array.elemTypeId != v.program.stringTypeId)
        trap(TrapCode::TypeMismatch, "invalid member order");
    }
    ArrayStorage items(4, initial ? slot.writePrefix : array.items->size() + 1);
    size_t count = 0;
    // A partially filled ArrayStorage is not yet part of the heap. Include
    // its initialized elements explicitly whenever an allocation triggers GC.
    const auto collect = [&](int32_t result) {
      if (!v.memory.collectionDue()) return;
      auto roots = v.buildRoots();
      roots.retainedReferences.push_back(v.arg(0));
      roots.retainedReferences.push_back(v.arg(2));
      if (result) roots.retainedReferences.push_back(result);
      else for (size_t i = 0; i < count; ++i) roots.retainedReferences.push_back(items.get(i));
      v.memory.maybeCollect(roots);
    };
    const auto append = [&](const std::string& text) {
      visit();
      meterBytes(text.size());
      items.set(count++, v.memory.allocString(text));
      collect(0);
    };
    if (initial) {
      for (uint32_t i = 0; i < slot.writePrefix; ++i)
        if (i + 1 != slot.nameRank) append(pool[table.orderNames[i]]);
    } else {
      for (const auto handle : *array.items) {
        visit();
        std::string_view text;
        if (!getStringView(&v.memory, handle, text, err)) trap(err.code, err.reason);
        meterBytes(1 + std::min(text.size(), name.size()));
        if (text != name) items.set(count++, handle);
      }
    }
    append(name);
    items.truncate(count);
    const auto result = v.memory.allocArray(v.program.stringTypeId, true, std::move(items));
    collect(result);
    return result;
  }
};

} // namespace caldril::vm::intrinsics
