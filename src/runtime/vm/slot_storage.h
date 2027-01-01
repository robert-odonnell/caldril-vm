// What a slot holds, checked at run time (// VM-VAL-009).
//
// LD_FIELD and ST_FIELD resolve against the object's own class
// (VM-VAL-007(2)). The loader holds a class-typed base's access to that
// class's layout (VM-VER-016), but a base whose type is erased (an object or
// handle, an interface, a shape or a union) or staged in Transport names no
// class, and a class base's object is whatever the compiler's casts proved.
// So every one-slot field access whose value register has a storage the
// loader named is checked against the slot of the object it reaches: a
// reference slot moves to or from a reference register, a capability slot a
// capability register, any other slot a scalar register. A mismatch traps
// TypeMismatch before anything moves. The storages are computed once at load
// (prepareRunTimeSlotChecks, register_moves.h). One C++ implementation serves
// native and WASM.

#pragma once

#include <cstdint>
#include <string>

#include "runtime/vm/module_image.h"

namespace caldril::vm {

inline const char* slotStorageName(SlotStorage storage) {
  switch (storage) {
    case SlotStorage::Unknown: return "unknown";
    case SlotStorage::Scalar: return "scalar";
    case SlotStorage::Reference: return "reference";
    case SlotStorage::Capability: return "capability";
  }
  return "unknown";
}

// The storage the loader named for register `reg` of `fn`, or Unknown.
inline SlotStorage registerStorage(const VmFunction& fn, uint16_t reg) {
  return reg < fn.regValueStorage.size() ? static_cast<SlotStorage>(fn.regValueStorage[reg])
                                         : SlotStorage::Unknown;
}

// The storage of payload slot `fieldIndex` of `classType`, or Unknown.
inline SlotStorage fieldStorage(const LoadedProgram& program, uint32_t classType,
                                uint16_t fieldIndex) {
  if (classType >= program.classLayouts.size())
    return SlotStorage::Unknown;
  const auto& slots = program.classLayouts[classType].fieldStorage;
  return fieldIndex < slots.size() ? static_cast<SlotStorage>(slots[fieldIndex])
                                   : SlotStorage::Unknown;
}

// spec: VM-VAL-009 — whether a one-slot field access
// of register `reg` agrees with the object's field slot. The caller has
// resolved the object, so `classType` names a valid layout. Kept small: it
// runs at every LD_FIELD and ST_FIELD.
inline bool fieldStorageMatches(const LoadedProgram& program, const VmFunction& fn, uint16_t reg,
                                uint32_t classType, uint16_t fieldIndex) {
  if (reg >= fn.regValueStorage.size())
    return true;
  const auto value = fn.regValueStorage[reg];
  if (value == static_cast<uint8_t>(SlotStorage::Unknown) || classType >= program.classLayouts.size())
    return true;
  const auto& slots = program.classLayouts[classType].fieldStorage;
  if (fieldIndex >= slots.size())
    return true;
  const auto field = slots[fieldIndex];
  return field == value || field == static_cast<uint8_t>(SlotStorage::Unknown);
}

// The trap message when it does not: what moved where.
#if __has_cpp_attribute(gnu::cold)
[[gnu::cold]]
#endif
inline std::string fieldStorageMismatch(const LoadedProgram& program, const VmFunction& fn,
                                                     uint16_t reg, uint32_t classType,
                                                     uint16_t fieldIndex, bool load) {
  const auto value = registerStorage(fn, reg);
  const auto field = fieldStorage(program, classType, fieldIndex);
  const auto* descriptor = runtimeTypeDescriptor(program, classType);
  const auto subject = (descriptor != nullptr && !descriptor->displayName.empty()
                            ? descriptor->displayName
                            : "t#" + std::to_string(classType)) +
      "'s field slot " + std::to_string(fieldIndex) + " (" + slotStorageName(field) + ")";
  return load ? "ld_field cannot move " + subject + " into " + slotStorageName(value) + " storage"
              : "st_field cannot move " + std::string(slotStorageName(value)) + " into " + subject;
}

}  // namespace caldril::vm
