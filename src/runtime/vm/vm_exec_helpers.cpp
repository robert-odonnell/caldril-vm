// VM Execution Helpers
//
// This file implements helper utilities for the Caldril VM execution engine.
// Includes views for arrays, strings, objects, field slot resolution,
// and iterator helpers.

#include "runtime/vm/vm_exec_internal.h"
#include <algorithm>
#include "runtime/vm/closure_call_sites.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/memory/memory_manager.h"

namespace caldril::vm {

// Look up the source span for a given program counter in debug info
const SourceSpan* lookupSpan(const VmFunction& fn, uint32_t pc) {
  const auto& spans = fn.debug.spans;
  if (spans.empty())
    return nullptr;
  auto it = std::upper_bound(
      spans.begin(), spans.end(), pc,
      [](uint32_t value, const VmFunction::PcSpan& entry) {
        return value < entry.pcStart;
      });
  if (it == spans.begin())
    return nullptr;
  --it;
  if (pc >= it->pcStart && pc < it->pcEnd)
    return &it->span;
  return nullptr;
}

// String access helpers

// Get a read-only view of a string from an encoded handle value
bool getStringView(IMemoryManager* memory, int32_t value, std::string_view& out,
                   HandleError& err) {
  uint32_t handle = 0;
  if (!parseStringHandle(value, handle, err))
    return false;
  if (!memory->tryGetString(handle, out)) {
    err = {TrapCode::InvalidHandle, "invalid string handle"};
    return false;
  }
  return true;
}

// The string's view and its cached text shape, from an encoded handle value
bool getStringText(IMemoryManager* memory, int32_t value, std::string_view& out,
                   utf8::TextFacts& facts, HandleError& err) {
  uint32_t handle = 0;
  if (!parseStringHandle(value, handle, err))
    return false;
  if (!memory->tryGetStringText(handle, out, facts)) {
    err = {TrapCode::InvalidHandle, "invalid string handle"};
    return false;
  }
  return true;
}

bool getStringUnits(IMemoryManager* memory, int32_t value, utf16::Text& out, HandleError& err) {
  uint32_t handle = 0;
  if (!parseStringHandle(value, handle, err))
    return false;
  if (!memory->tryGetStringUnits(handle, out)) {
    err = {TrapCode::InvalidHandle, "invalid string handle"};
    return false;
  }
  return true;
}

// Validate array access bounds and convert signed indices to size_t
bool validateArrayRange(const ArrayStorage& items, int32_t offset, int32_t count,
                        std::size_t& offsetIndex, std::size_t& countIndex,
                        HandleError& err) {
  if (offset < 0 || count < 0) {
    err = {TrapCode::InvalidArray, "invalid array range"};
    return false;
  }
  offsetIndex = static_cast<std::size_t>(offset);
  countIndex = static_cast<std::size_t>(count);
  if (offsetIndex > items.size() || countIndex > items.size() - offsetIndex) {
    err = {TrapCode::InvalidArray, "invalid array range"};
    return false;
  }
  return true;
}

// spec: VM-VER-014(7)
bool checkArrayElementClass(const LoadedProgram& program, IMemoryManager& memory,
                            uint32_t elementTypeId, int32_t value, HandleError& err) {
  if (isAbsentHandle(value) || runtimeTypeKind(program, elementTypeId) != RuntimeTypeKind::Class)
    return true;
  uint32_t handle = 0;
  IMemoryManager::ObjectView object{};
  if (parseObjectHandle(value, handle, err) && heapOf(memory).tryGetObject(handle, object)) {
    if (classAssignableTo(program, object.typeId, elementTypeId))
      return true;
  } else if (!memory.isLiveReference(value)) {
    err = {TrapCode::InvalidHandle, "invalid reference in store write"};
    return false;
  }
  err = {TrapCode::TypeMismatch, "value is not an instance of the array element class"};
  return false;
}

IMemoryManager::ElementKind classifyElement(const LoadedProgram& program, uint32_t elementTypeId) {
  const auto kind = runtimeTypeKind(program, elementTypeId);
  const auto* type = runtimeTypeDescriptor(program, elementTypeId);
  const bool aggregate = elementTypeId < program.valueLayouts.size() &&
                         program.valueLayouts[elementTypeId].isValid;
  if (kind == RuntimeTypeKind::Value && !aggregate && type && type->nullableScalarTypeId == 0)
    return IMemoryManager::ElementKind::Scalar;
  return kind == RuntimeTypeKind::Class ? IMemoryManager::ElementKind::Class
                                        : IMemoryManager::ElementKind::Other;
}

int32_t boxScalar(const LoadedProgram& program, IMemoryManager& memory, uint32_t typeId,
                  VmCell payload, HandleError& err) {
  const auto& layout = program.boxLayout;
  const auto* type = runtimeTypeDescriptor(program, typeId);
  // spec: VM-CAP-002 — an object box would hide a capability from the
  // checks that keep it in its isolate.
  if (!layout.isValid || type == nullptr || type->kind != RuntimeTypeKind::Value ||
      (typeId < program.typeIsCapability.size() && program.typeIsCapability[typeId] != 0)) {
    err = {TrapCode::TypeMismatch, "the array's element type has no object form"};
    return 0;
  }
  const auto handle = memory.allocObject(kBoxTypeId, layout.totalSlots());
  uint32_t index = 0;
  IMemoryManager::ObjectViewMut box{};
  if (!parseObjectHandle(handle, index, err))
    return 0;
  if (!memory.tryGetObjectMut(index, box) || !box.fields || box.fields->size() < layout.totalSlots()) {
    err = {TrapCode::InvalidHandle, "invalid box fields"};
    return 0;
  }
  const bool wide = typeId == program.i64TypeId || typeId == program.f64TypeId;
  (*box.fields)[layout.payloadSlot(BoxLayout::TypeIdSlot)] = static_cast<int32_t>(typeId);
  (*box.fields)[layout.payloadSlot(BoxLayout::PayloadSlot)] = cellI32(payload);
  (*box.fields)[layout.payloadSlot(BoxLayout::PayloadHighSlot)] =
      wide ? static_cast<int32_t>(static_cast<uint64_t>(payload) >> 32) : 0;
  return handle;
}

namespace {

// Whether an array of `actual` elements can be read as one of `wanted`, by the two types alone. A class is
// tested by each element (checkArrayElementClass), and a function by each closure.
bool elementsReadAs(const LoadedProgram& program, uint32_t actual, uint32_t wanted, std::size_t depth) {
  if (actual == wanted)
    return true;
  const auto* from = runtimeTypeDescriptor(program, actual);
  const auto* to = runtimeTypeDescriptor(program, wanted);
  if (from == nullptr || to == nullptr || depth > 64 ||
      (actual < program.typeIsCapability.size() && program.typeIsCapability[actual] != 0) ||
      (wanted < program.typeIsCapability.size() && program.typeIsCapability[wanted] != 0))
    return false;
  if (to->nullableScalarTypeId != 0)
    return to->nullableScalarTypeId == actual;
  if (to->kind == RuntimeTypeKind::Object)
    return true;
  if (to->kind != from->kind)
    return false;
  if (to->kind == RuntimeTypeKind::Class)
    return classAssignableTo(program, actual, wanted);
  if (to->kind == RuntimeTypeKind::Function)
    return closureCallAgrees(program, wanted, actual);
  if (to->kind == RuntimeTypeKind::String || to->kind == RuntimeTypeKind::BigInt)
    return true;
  return to->kind == RuntimeTypeKind::Array &&
      elementsReadAs(program, from->elementTypeId, to->elementTypeId, depth + 1);
}

} // namespace

// spec: INTRINSIC-ARRAY-008(1)
bool convertElements(const LoadedProgram& program, IMemoryManager& memory, uint32_t elementTypeId,
                     const IMemoryManager::ArrayView& values, ArrayStorage& converted, HandleError& err) {
  if (!elementsReadAs(program, values.elemTypeId, elementTypeId, 0)) {
    err = {TrapCode::TypeMismatch, "array append element types differ"};
    return false;
  }
  if (elementKind(program, values) != IMemoryManager::ElementKind::Scalar) {
    converted = *values.items;
    return true;
  }
  // Copied out: a box's allocation may move the storage.
  const auto source = *values.items;
  const auto typeId = values.elemTypeId;
  converted = ArrayStorage(4, source.size());
  for (std::size_t index = 0; index < source.size(); ++index) {
    const auto box = boxScalar(program, memory, typeId, source.get64(index), err);
    if (box == 0)
      return false;
    converted.set(index, box);
  }
  return true;
}

bool storeArrayElement(const LoadedProgram& program, IMemoryManager& memory, const IMemoryManager::ArrayViewMut& array,
                       std::size_t index, uint64_t value, HandleError& error) {
  const auto reference = cellI32(value);
  if (!checkArrayElementClass(program, memory, array.elemTypeId, reference, error) ||
      !checkReferenceWrite(&memory, reference, array.elemIsRef, error, &program, array.elemTypeId))
    return false;
  array.items->set64(index, value);
  return true;
}

// Whether `value` may be written into a slot: a reference must still name a live
// heap object, so a stale handle never enters the heap.
// spec: VM-VAL-003(3)
bool checkReferenceWrite(IMemoryManager* memory, int32_t value, bool fieldIsRef,
                         HandleError& err, const LoadedProgram* program,
                         uint32_t exactTypeId) {
  if (!fieldIsRef || isAbsentHandle(value))
    return true;

  // Generic ABI slots are physically handle-classified even when their exact
  // closed type is a scalar. Such bits must not be interpreted as references;
  // a typed aggregate value, in contrast, is transported in an object box.
  if (program != nullptr && exactTypeId != 0 &&
      runtimeTypeKind(*program, exactTypeId) == RuntimeTypeKind::Value) {
    const auto isAggregateBox = exactTypeId < program->valueLayouts.size() &&
                                program->valueLayouts[exactTypeId].isValid;
    if (!isAggregateBox)
      return true;
  }

  if (heapOf(*memory).isLiveReference(value))
    return true;
  err = {TrapCode::InvalidHandle, "invalid reference in store write"};
  return false;
}

} // namespace caldril::vm
