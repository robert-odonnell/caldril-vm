#pragma once

#include "intrinsic_handler.h"
#include "string_intrinsics.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/memory/handles.h"
#include <bit>
#include <cmath>
#include <limits>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace caldril::vm::intrinsics {

// @equals_builtin<T> and @hash_builtin<T> give `==` for a value of exact type
// T, and a hash that agrees with it (INTRINSIC-CORE-009). Neither
// runs user code:
// - scalars compare by value, floats as their operators do (NaN is unequal
//   to itself, -0.0 equals 0.0);
// - a string compares by content;
// - a record or struct compares field by field, each field by its own `==`;
// - every other reference compares by identity, and an interface value's
//   identity is the object it addresses, not its box.
class StructuralHandler : public IntrinsicHandler {
protected:
  using IntrinsicHandler::IntrinsicHandler;

  enum class Shape : uint8_t { Word, I64, F32, F64, String, BigInt, Struct, Record, Identity };

  Shape shapeOf(uint32_t typeId) const {
    const auto& p = v.program;
    if (typeId == 0)
      return Shape::Identity;
    if (typeId == p.i64TypeId)
      return Shape::I64;
    if (typeId == p.f64TypeId)
      return Shape::F64;
    if (typeId == p.f32TypeId)
      return Shape::F32;
    if (typeId == p.stringTypeId)
      return Shape::String;
    if (typeId == p.bigIntTypeId)
      return Shape::BigInt;
    if (typeId < p.structuralShapes.size() && p.structuralShapes[typeId].isValid)
      return p.structuralShapes[typeId].isRecord ? Shape::Record : Shape::Struct;
    // i32, u8, bool, enums, and capabilities are one 32-bit scalar.
    if (runtimeTypeKind(p, typeId) == RuntimeTypeKind::Value)
      return Shape::Word;
    return Shape::Identity;
  }

  const std::vector<StructuralField>& fieldsOf(uint32_t typeId) const {
    return v.program.structuralShapes[typeId].fields;
  }

  // The fields of a record, or of a struct's aggregate box.
  const std::vector<int32_t>& objectFields(int32_t handle) {
    HandleError err{};
    uint32_t index = 0;
    if (!parseObjectHandle(handle, index, err))
      trap(err.code, err.reason);
    IMemoryManager::ObjectView object{};
    if (!v.memory.tryGetObject(index, object) || !object.fields)
      trap(TrapCode::InvalidHandle, "invalid structural value");
    return *object.fields;
  }

  std::string_view stringOf(int32_t handle) {
    HandleError err{};
    std::string_view text;
    if (!getStringView(&v.memory, handle, text, err))
      trap(err.code, err.reason);
    return text;
  }

  bool bigIntOf(int32_t handle, bigint::View& value) {
    HandleError error{};
    uint32_t index = 0;
    return parseObjectHandle(handle, index, error) && v.memory.tryGetBigInt(index, value);
  }

  // Whether a value compared or formatted by its identity is an absent
  // reference. A capability is too, and there 4 is a binding like any other.
  bool isAbsent(uint32_t typeId, int32_t handle) const {
    return handle == 0 || (isAbsentHandle(handle) &&
        (typeId == v.program.bigIntTypeId ||
         (typeId < v.program.typeIsRef.size() && v.program.typeIsRef[typeId])));
  }

  // spec: INTRINSIC-CORE-009(2) — the identity of a reference: an
  // interface box's target object, else the reference itself.
  // A box is a representation (VM-LAYOUT-008(1)): converting one object to an
  // interface twice makes two boxes, which address the same object.
  int32_t identityOf(uint32_t typeId, int32_t handle) {
    if (typeId >= v.program.typeIsRef.size() || !v.program.typeIsRef[typeId])
      return handle;
    const auto tag = static_cast<uint32_t>(handle) & static_cast<uint32_t>(kRefTagMask);
    if (tag != static_cast<uint32_t>(RefTag::Obj))
      return handle;
    HandleError err{};
    uint32_t index = 0;
    IMemoryManager::ObjectView object{};
    if (!parseObjectHandle(handle, index, err) || !v.memory.tryGetObject(index, object))
      trap(TrapCode::InvalidHandle, "invalid runtime value handle");
    if (object.typeId != kIfaceBoxTypeId)
      return handle;
    const auto& layout = v.program.ifaceBoxLayout;
    if (!layout.isValid || !object.fields || object.fields->size() < layout.totalSlots())
      trap(TrapCode::InvalidHandle, "invalid interface box");
    return (*object.fields)[layout.payloadSlot(IfaceBoxLayout::TargetObjSlot)];
  }

  // spec: INTRINSIC-007(3) — the walk reads a record by the layout of the
  // type its witness names. A hand-built module can give a record whose own
  // slots end before that layout does: the value is invalid and traps, as a
  // field access outside its object does (VM-VAL-009), rather than leaving
  // the machine through an exception (the fuzz campaign's first finding).
  VmCell readCell(const std::vector<int32_t>& fields, std::size_t slot, bool wide) {
    if (slot >= fields.size() || (wide && slot + 1 >= fields.size()))
      trap(TrapCode::InvalidHandle, "invalid structural value: a field outside its record");
    const auto low = static_cast<uint32_t>(fields[slot]);
    if (!wide)
      return static_cast<VmCell>(static_cast<int32_t>(low));
    const auto high = static_cast<uint32_t>(fields[slot + 1]);
    return static_cast<VmCell>((static_cast<uint64_t>(high) << 32) | low);
  }

  // The structure a record or struct is compared and hashed through
  // (INTRINSIC-007(3)): a walk with its own stack,
  // not native recursion, so a deep graph cannot exhaust the machine's
  // stack, and with each record visited once per call, so a graph that
  // shares a record (r1 = R(r0, r0), r2 = R(r1, r1), ...) costs its size
  // rather than 2^depth. Fields are visited depth first in declaration
  // order, as a recursive walk visits them. A record reached again while its
  // own fields are being visited is a cycle. No compiled program builds one,
  // since a record's fields are fixed at construction, but a hand-built
  // module that writes a record's field can; such a value is refused as
  // invalid rather than walked for ever.
  static constexpr const char* kCyclicRecord = "invalid structural value: a record contains itself";

  // The fields of one record or struct still to compare, side by side.
  struct EqualsFrame {
    uint32_t typeId;
    const std::vector<int32_t>* a;
    std::size_t baseA;
    const std::vector<int32_t>* b;
    std::size_t baseB;
    std::size_t next;
    bool keyed;    // a record pair, rather than a struct stored inline
    int32_t left;  // the pair's records, when keyed
    int32_t right;
  };

  std::vector<EqualsFrame> equalsStack;
  std::unordered_set<int32_t> leftOnStack;  // records whose fields are being compared,
  std::unordered_set<int32_t> rightOnStack; // as the left or right side of a pair

  // The records the comparison has taken as equal, as classes of a
  // union-find (Hopcroft and Karp's test of automaton equivalence, 1971). A
  // pair of records is walked only when the classes do not already make it
  // equal, and walking it joins two classes or marks a record as taken equal
  // to itself, so one call walks fewer pairs than twice the records it
  // reaches, however the two graphs share records. Taking a pair as equal
  // before its fields are compared is sound: the first field that differs
  // ends the whole call with false, and the walk compares every field of
  // every pair it took, so when it answers true every pair it took is equal
  // by the definition, by induction on depth. Equality is transitive on
  // every value but NaN, and a record holding NaN never compares equal, so
  // the classes imply nothing the definition does not. A record is not equal
  // to itself without a walk: a record holding NaN is unequal to itself.
  std::unordered_map<int32_t, uint32_t> recordClass;
  std::vector<uint32_t> classParent;
  std::vector<uint32_t> classSize;
  std::unordered_set<int32_t> selfEqual; // records walked against themselves

  uint32_t classOf(int32_t record) {
    const auto [entry, added] = recordClass.try_emplace(record, static_cast<uint32_t>(classParent.size()));
    if (added) {
      classParent.push_back(entry->second);
      classSize.push_back(1);
    }
    auto at = entry->second;
    while (classParent[at] != at) {
      classParent[at] = classParent[classParent[at]];
      at = classParent[at];
    }
    return at;
  }

  // A scalar, a string or an identity: everything but a record or struct.
  bool equalsLeaf(Shape shape, uint32_t typeId, VmCell a, VmCell b) {
    switch (shape) {
      case Shape::Word:
        return cellI32(a) == cellI32(b);
      case Shape::Identity: {
        const auto left = identityOf(typeId, cellI32(a));
        const auto right = identityOf(typeId, cellI32(b));
        bigint::View lhs, rhs;
        const bool leftBig = bigIntOf(left, lhs);
        const bool rightBig = bigIntOf(right, rhs);
        return leftBig || rightBig ? leftBig && rightBig && bigint::compare(lhs, rhs) == 0 : left == right;
      }
      case Shape::BigInt: {
        const auto left = cellI32(a);
        const auto right = cellI32(b);
        if (isAbsentHandle(left) || isAbsentHandle(right))
          return left == right;
        bigint::View lhs, rhs;
        if (!bigIntOf(left, lhs) || !bigIntOf(right, rhs))
          trap(TrapCode::TypeMismatch, "invalid bigint for equality witness");
        return bigint::compare(lhs, rhs) == 0;
      }
      case Shape::I64:
        return a == b;
      case Shape::F32:
        return std::bit_cast<float>(static_cast<uint32_t>(a)) ==
               std::bit_cast<float>(static_cast<uint32_t>(b));
      case Shape::F64:
        return std::bit_cast<double>(a) == std::bit_cast<double>(b);
      case Shape::String: {
        const auto left = cellI32(a);
        const auto right = cellI32(b);
        if (left == right)
          return true;
        if (isAbsentHandle(left) || isAbsentHandle(right))
          return false;
        const auto leftText = stringOf(left);
        const auto rightText = stringOf(right);
        return leftText.size() == rightText.size() &&
               metering::compareBytes(leftText, rightText, &textScan_) == 0;
      }
      case Shape::Record:
      case Shape::Struct:
        break;
    }
    return false;
  }

  // Compares one value; a record pair or a struct not yet known equal is
  // pushed to be walked, and counts as equal until the walk says otherwise.
  bool equalsStep(uint32_t typeId, VmCell a, VmCell b) {
    if (typeId < v.program.typeIsRef.size() && v.program.typeIsRef[typeId]) {
      validateReference(cellI32(a));
      validateReference(cellI32(b));
    }
    const auto shape = shapeOf(typeId);
    if (shape == Shape::Struct) {
      // A struct value outside a record is its aggregate box.
      equalsStack.push_back({typeId, &objectFields(cellI32(a)), 0, &objectFields(cellI32(b)), 0,
                             0, false, 0, 0});
      return true;
    }
    if (shape != Shape::Record)
      return equalsLeaf(shape, typeId, a, b);
    const auto left = cellI32(a);
    const auto right = cellI32(b);
    if (isAbsentHandle(left) || isAbsentHandle(right))
      return left == right;
    if (leftOnStack.contains(left) || rightOnStack.contains(right))
      trap(TrapCode::InvalidHandle, kCyclicRecord);
    const auto leftClass = classOf(left);
    const auto rightClass = classOf(right);
    if (leftClass != rightClass) {
      // Union by size keeps every find short.
      const auto [small, large] = classSize[leftClass] < classSize[rightClass]
          ? std::pair{leftClass, rightClass} : std::pair{rightClass, leftClass};
      classParent[small] = large;
      classSize[large] += classSize[small];
    } else if (left != right || classSize[leftClass] > 1 || !selfEqual.insert(left).second) {
      // Already taken as equal. No identity shortcut otherwise: a record
      // holding NaN is unequal to itself.
      return true;
    }
    leftOnStack.insert(left);
    rightOnStack.insert(right);
    equalsStack.push_back({typeId, &objectFields(left), 0, &objectFields(right), 0, 0, true, left, right});
    return true;
  }

  bool equalsCell(uint32_t typeId, VmCell a, VmCell b) {
    equalsStack.clear();
    if (!equalsStep(typeId, a, b))
      return false;
    while (!equalsStack.empty()) {
      auto& frame = equalsStack.back();
      const auto& fields = fieldsOf(frame.typeId);
      if (frame.next == fields.size()) {
        if (frame.keyed) {
          leftOnStack.erase(frame.left);
          rightOnStack.erase(frame.right);
        }
        equalsStack.pop_back();
        continue;
      }
      const auto& field = fields[frame.next++];
      visit();
      const auto slotA = frame.baseA + field.slot;
      const auto slotB = frame.baseB + field.slot;
      const auto shape = shapeOf(field.typeId);
      if (shape == Shape::Struct) {
        // Stored inline: its fields are this frame's, from its slot on.
        const EqualsFrame inner{field.typeId, frame.a, slotA, frame.b, slotB, 0, false, 0, 0};
        equalsStack.push_back(inner);
        continue;
      }
      const auto wide = shape == Shape::I64 || shape == Shape::F64;
      const auto leftCell = readCell(*frame.a, slotA, wide);
      const auto rightCell = readCell(*frame.b, slotB, wide);
      if (!equalsStep(field.typeId, leftCell, rightCell))
        return false;
    }
    return true;
  }

  static uint32_t mix(uint32_t h) {
    h ^= h >> 16;
    h *= 0x85EBCA6Bu;
    h ^= h >> 13;
    h *= 0xC2B2AE35u;
    h ^= h >> 16;
    return h;
  }

  static uint32_t mix64(uint64_t bits) {
    return mix(static_cast<uint32_t>(bits) ^ mix(static_cast<uint32_t>(bits >> 32)));
  }

  // The fields of one record or struct still to hash, and the hash so far.
  struct HashFrame {
    uint32_t typeId;
    const std::vector<int32_t>* fields;
    std::size_t base;
    std::size_t next;
    uint32_t h;
    int32_t record; // the record's handle, or 0 for a struct
  };

  std::vector<HashFrame> hashStack;
  std::unordered_map<int32_t, uint32_t> recordHashes; // records hashed this call
  std::unordered_set<int32_t> hashingRecords;         // records being hashed

  uint32_t hashLeaf(Shape shape, uint32_t typeId, VmCell value) {
    switch (shape) {
      case Shape::Word:
        return mix(static_cast<uint32_t>(cellI32(value)));
      case Shape::Identity: {
        const auto handle = identityOf(typeId, cellI32(value));
        if (isAbsent(typeId, handle))
          return 0;
        bigint::View integer;
        if (bigIntOf(handle, integer))
          return mix(static_cast<uint32_t>(bigint::hash(integer)));
        // Not the handle: its slot depends on when the heap collects
        // (INTRINSIC-CORE-009(4)).
        if (const auto number = v.memory.identityNumber(handle))
          return mix(number);
        return mix(static_cast<uint32_t>(handle));
      }
      case Shape::BigInt: {
        const auto handle = cellI32(value);
        if (isAbsentHandle(handle))
          return 0;
        bigint::View integer;
        if (!bigIntOf(handle, integer))
          trap(TrapCode::TypeMismatch, "invalid bigint for hash witness");
        return mix(static_cast<uint32_t>(bigint::hash(integer)));
      }
      case Shape::I64:
        return mix64(static_cast<uint64_t>(value));
      case Shape::F32: {
        auto f = std::bit_cast<float>(static_cast<uint32_t>(value));
        if (f == 0.0f)
          f = 0.0f;
        if (std::isnan(f))
          f = std::numeric_limits<float>::quiet_NaN();
        return mix(std::bit_cast<uint32_t>(f));
      }
      case Shape::F64: {
        auto d = std::bit_cast<double>(value);
        if (d == 0.0)
          d = 0.0;
        if (std::isnan(d))
          d = std::numeric_limits<double>::quiet_NaN();
        return mix64(std::bit_cast<uint64_t>(d));
      }
      case Shape::String: {
        const auto handle = cellI32(value);
        if (isAbsentHandle(handle))
          return 0;
        // FNV-1a visits every byte of the string.
        const auto text = stringOf(handle);
        meterBytes(text.size());
        uint32_t h = 2166136261u;
        for (const auto byte : text) {
          h ^= static_cast<uint8_t>(byte);
          h *= 16777619u;
        }
        return mix(h);
      }
      case Shape::Record:
      case Shape::Struct:
        break;
    }
    return 0;
  }

  // Hashes one value, or pushes the record or struct whose fields give its
  // hash and returns nothing until the walk has them.
  std::optional<uint32_t> hashStep(uint32_t typeId, VmCell value) {
    if (typeId < v.program.typeIsRef.size() && v.program.typeIsRef[typeId])
      validateReference(cellI32(value));
    const auto shape = shapeOf(typeId);
    if (shape == Shape::Struct) {
      hashStack.push_back({typeId, &objectFields(cellI32(value)), 0, 0, 17, 0});
      return std::nullopt;
    }
    if (shape != Shape::Record)
      return hashLeaf(shape, typeId, value);
    const auto handle = cellI32(value);
    if (isAbsentHandle(handle))
      return 0u;
    if (const auto known = recordHashes.find(handle); known != recordHashes.end())
      return known->second;
    if (!hashingRecords.insert(handle).second)
      trap(TrapCode::InvalidHandle, kCyclicRecord);
    hashStack.push_back({typeId, &objectFields(handle), 0, 0, 17, handle});
    return std::nullopt;
  }

  uint32_t hashCell(uint32_t typeId, VmCell value) {
    hashStack.clear();
    if (const auto leaf = hashStep(typeId, value))
      return *leaf;
    while (true) {
      auto& frame = hashStack.back();
      const auto& fields = fieldsOf(frame.typeId);
      if (frame.next == fields.size()) {
        const auto done = mix(frame.h);
        if (frame.record != 0) {
          hashingRecords.erase(frame.record);
          recordHashes.emplace(frame.record, done);
        }
        hashStack.pop_back();
        if (hashStack.empty())
          return done;
        hashStack.back().h = hashStack.back().h * 31u + done;
        continue;
      }
      const auto& field = fields[frame.next++];
      visit();
      const auto slot = frame.base + field.slot;
      const auto shape = shapeOf(field.typeId);
      if (shape == Shape::Struct) {
        const HashFrame inner{field.typeId, frame.fields, slot, 0, 17, 0};
        hashStack.push_back(inner);
        continue;
      }
      const auto wide = shape == Shape::I64 || shape == Shape::F64;
      const auto cell = readCell(*frame.fields, slot, wide);
      const auto depth = hashStack.size();
      if (const auto leaf = hashStep(field.typeId, cell))
        hashStack[depth - 1].h = hashStack[depth - 1].h * 31u + *leaf;
    }
  }

  uint32_t witness(uint16_t index) {
    const auto raw = v.arg(index);
    if (raw <= 0 || runtimeTypeKind(v.program, static_cast<uint32_t>(raw)) ==
                        RuntimeTypeKind::Unknown) {
      trap(TrapCode::TypeMismatch, "invalid runtime type witness");
    }
    return static_cast<uint32_t>(raw);
  }
};

class EqualsBuiltinHandler : public StructuralHandler {
public:
  using StructuralHandler::StructuralHandler;

  Step execute() override {
    const auto typeId = witness(0);
    const auto equal = equalsCell(typeId, v.arg64(1), v.arg64(2));
    if (!v.setResult(equal ? 1 : 0))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class HashBuiltinHandler : public StructuralHandler {
public:
  using StructuralHandler::StructuralHandler;

  Step execute() override {
    const auto typeId = witness(0);
    const auto hash = hashCell(typeId, v.arg64(1));
    if (!v.setResult(static_cast<int32_t>(hash)))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

// @format_builtin<T>(value): a value's text without user code (INTRINSIC-STRING-012).
// Scalars spell as their *_to_string conversions; a string is itself; null is
// "null"; a boxed scalar formats its payload; any other value is its runtime
// type's display name.
class FormatBuiltinHandler : public StructuralHandler {
public:
  using StructuralHandler::StructuralHandler;

  Step execute() override {
    const auto typeId = witness(0);
    const auto value = v.arg64(1);
    if (typeId == v.program.stringTypeId && !isAbsentHandle(cellI32(value))) {
      stringOf(cellI32(value));
      if (!v.setResult(cellI32(value)))
        trap(TrapCode::InvalidReg, "invalid reg r0");
      return Step::Continue;
    }
    const bool bigintWitness = typeId == v.program.bigIntTypeId;
    bigint::View integer;
    if ((bigintWitness || (typeId < v.program.typeIsRef.size() && v.program.typeIsRef[typeId])) &&
        bigIntOf(cellI32(value), integer)) {
      bigint::Scratch scratch(*v.memory.allocationBudget());
      const auto text = bigint::format(integer, 10, &scratch);
      const auto handle = v.memory.allocString({text.data(), text.size()},
          {utf8::TextShape::Ascii, static_cast<int32_t>(text.size())});
      if (!v.setResult(handle))
        trap(TrapCode::InvalidReg, "invalid reg r0");
      v.memory.maybeCollect(v.buildRoots);
      return Step::Continue;
    }
    if (bigintWitness && !isAbsentHandle(cellI32(value)))
      trap(TrapCode::TypeMismatch, "invalid bigint for text witness");
    const auto text = format(typeId, value);
    meterBytes(text.size());
    if (!v.setResult(v.memory.allocString(text)))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }

private:
  std::string displayName(uint32_t typeId) const {
    const auto* descriptor = runtimeTypeDescriptor(v.program, typeId);
    if (descriptor == nullptr || descriptor->displayName.empty())
      return "t#" + std::to_string(typeId);
    PreparationWork::debit(descriptor->displayName.size());
    metering::copyBytes(descriptor->displayName.size());
    return descriptor->displayName;
  }

  std::string format(uint32_t typeId, VmCell value) {
    const auto& p = v.program;
    if (typeId == p.boolTypeId)
      return cellI32(value) != 0 ? "true" : "false";
    if (typeId == p.u8TypeId)
      return std::to_string(cellI32(value) & 0xFF);
    switch (shapeOf(typeId)) {
      case Shape::Word:
        return std::to_string(cellI32(value));
      case Shape::I64:
        return std::to_string(value);
      case Shape::F32:
        return formatF32(std::bit_cast<float>(static_cast<uint32_t>(value)));
      case Shape::F64:
        return formatF64(std::bit_cast<double>(value));
      case Shape::Struct:
        return displayName(typeId);
      case Shape::String:
      case Shape::BigInt:
      case Shape::Record:
      case Shape::Identity:
        break;
    }
    return formatReference(typeId, cellI32(value));
  }

  // A reference formats by what it refers to, so an object holding a boxed
  // scalar or a string formats as that value. A box or an interface box is
  // followed in a loop rather than by recursion (INTRINSIC-007(5)): only a
  // hand-built module nests them, and such a chain may be as long as the
  // heap. One that reaches a box again (a module that writes a box's field)
  // is invalid and traps InvalidHandle.
  std::string formatReference(uint32_t staticTypeId, int32_t handle) {
    std::unordered_set<int32_t> followed;
    while (true) {
      visit();
      if (isAbsent(staticTypeId, handle))
        return "null";
      const auto tag = static_cast<uint32_t>(handle) & static_cast<uint32_t>(kRefTagMask);
      if (tag == static_cast<uint32_t>(RefTag::Str)) {
        const auto text = stringOf(handle);
        PreparationWork::debit(text.size());
        return std::string(text);
      }
      if (tag != static_cast<uint32_t>(RefTag::Obj))
        return displayName(staticTypeId);
      HandleError err{};
      uint32_t index = 0;
      IMemoryManager::ObjectView object{};
      if (!parseObjectHandle(handle, index, err) || !v.memory.tryGetObject(index, object))
        trap(TrapCode::InvalidHandle, "invalid formatted value");
      if ((object.typeId == kBoxTypeId || object.typeId == kIfaceBoxTypeId) && object.fields &&
          !followed.insert(handle).second)
        trap(TrapCode::InvalidHandle, "invalid formatted value: a box contains itself");
      if (object.typeId == kBoxTypeId && object.fields) {
        const auto& layout = v.program.boxLayout;
        const auto stored = static_cast<uint32_t>(
            (*object.fields)[layout.payloadSlot(BoxLayout::TypeIdSlot)]);
        const auto low = static_cast<uint32_t>(
            (*object.fields)[layout.payloadSlot(BoxLayout::PayloadSlot)]);
        const auto high = static_cast<uint32_t>(
            (*object.fields)[layout.payloadSlot(BoxLayout::PayloadHighSlot)]);
        const auto payload = static_cast<VmCell>((static_cast<uint64_t>(high) << 32) | low);
        if (!formatsAsReference(stored))
          return format(stored, payload);
        staticTypeId = stored;
        handle = cellI32(payload);
        continue;
      }
      if (object.typeId == kIfaceBoxTypeId && object.fields) {
        handle = (*object.fields)[
            v.program.ifaceBoxLayout.payloadSlot(IfaceBoxLayout::TargetObjSlot)];
        continue;
      }
      if (object.typeId == kResultTypeId)
        return "result";
      return displayName(object.typeId);
    }
  }

  // Whether format() hands a value of this type to formatReference.
  bool formatsAsReference(uint32_t typeId) const {
    const auto& p = v.program;
    if (typeId == p.boolTypeId || typeId == p.u8TypeId)
      return false;
    switch (shapeOf(typeId)) {
      case Shape::String:
      case Shape::BigInt:
      case Shape::Record:
      case Shape::Identity:
        return true;
      default:
        return false;
    }
  }
};

} // namespace caldril::vm::intrinsics
