// Handle Encoding and Decoding
//
// This file implements the handle system used by the VM for referencing
// garbage-collected objects. Handles are encoded as 32-bit integers that
// contain a type tag, slot index and allocation generation.
//
// Encoding Format:
// - Bits 0-1: Type tag (RefTag) - identifies object type (Obj=1, Str=2, Arr=3)
// - Bits 2-21: Slot index; bits 22-30: allocation generation; bit 31: zero
// - Sweep advances generations; exhausted slots retire, never wrap.
// - Values 0 and 4: the two absent references, undefined and null. Both have
//   tag 0, which no heap uses, so neither can ever name an object.
//
// The tag system provides runtime type safety when decoding handles,
// allowing the VM to detect type mismatches and produce appropriate traps.

#pragma once
#include <cstddef>
#include <cstdint>
#include "runtime/vm/vm_exec.h"

namespace caldril::vm {

// Reference type tags used in handle encoding
// Each tag identifies which heap the handle references
enum class RefTag : uint8_t {
  Obj = 1,  // Class instance in objectHeap
  Str = 2,  // String object in stringHeap
  Arr = 3   // Array object in arrayHeap
};

// spec: VM-VAL-003(1): the two absent references. They are the same in every
// reference type and every isolate. No heap allocates them.
constexpr int32_t kUndefinedHandle = 0;
constexpr int32_t kNullHandle = 4;

// Whether a reference is absent, null or undefined: what IS_ABSENT answers.
constexpr bool isAbsentHandle(int32_t value) {
  return (value & ~kNullHandle) == 0;
}

// Bit mask for extracting the tag from a handle value
constexpr int32_t kRefTagMask = 0x3;
constexpr uint32_t kRefIndexBits = 20;
constexpr uint32_t kRefIndexMask = (1u << kRefIndexBits) - 1;
constexpr uint16_t kRefMaximumGeneration = 511;

// The decoded payload is an opaque slot-and-generation token. Keep it intact
// through IMemoryManager calls; only the heap may turn it into a vector index.
inline uint32_t refSlotIndex(uint32_t token) { return token & kRefIndexMask; }
inline uint16_t refGeneration(uint32_t token) {
  return static_cast<uint16_t>(token >> kRefIndexBits);
}

// Error information returned when handle decoding fails
struct HandleError {
  TrapCode code{};      // Trap code to raise
  const char* reason = ""; // Human-readable error description
};

// Encode a reference handle from tag, slot index and allocation generation
// Returns a 32-bit integer that can be safely passed around the VM
// The encoded value includes type information for runtime validation
inline int32_t encodeRef(RefTag tag, uint32_t index, uint16_t generation = 0) {
  // Tag 0 is reserved for the absent references.
  const auto token = index | (static_cast<uint32_t>(generation) << kRefIndexBits);
  return static_cast<int32_t>((token << 2) | static_cast<uint32_t>(tag));
}

// Decode a reference handle, validating its type and index
// Returns true if decoding succeeded, false if the handle is invalid
// On failure, err is populated with the appropriate trap information
//
// This function performs several validations:
// - Absence check (undefined or null)
// - Sign check (handles must be positive)
// - Tag matching (ensures the handle has the expected type)
// - Index validity (index must be > 0)
inline bool decodeRef(int32_t value, RefTag expectedTag, uint32_t& index, HandleError& err,
                      TrapCode badTagCode, const char* badTagMsg) {
  if (value == 0) {
    err = {TrapCode::NullDeref, "null deref"};
    return false;
  }
  if (value < 0) {
    err = {badTagCode, badTagMsg};
    return false;
  }
  const auto tag = static_cast<uint32_t>(value) & static_cast<uint32_t>(kRefTagMask);
  if (tag != static_cast<uint32_t>(expectedTag)) {
    // Tested only here, so that a good handle pays nothing for it.
    err = value == kNullHandle ? HandleError{TrapCode::NullDeref, "null deref"}
                               : HandleError{badTagCode, badTagMsg};
    return false;
  }
  index = static_cast<uint32_t>(value) >> 2;
  if (refSlotIndex(index) == 0) {
    err = {badTagCode, badTagMsg};
    return false;
  }
  return true;
}

// Parse and validate a string handle
// Returns true if the handle is a valid string reference
// On success, handle contains the slot-and-generation token for the string heap
inline bool parseStringHandle(int32_t value, uint32_t& handle, HandleError& err) {
  if (!decodeRef(value, RefTag::Str, handle, err, TrapCode::InvalidString,
                 "invalid string handle"))
    return false;
  return true;
}

// Parse and validate an array handle
// Returns true if the handle is a valid array reference
// On success, handle contains the slot-and-generation token for the array heap
inline bool parseArrayHandle(int32_t value, uint32_t& handle, HandleError& err) {
  if (!decodeRef(value, RefTag::Arr, handle, err, TrapCode::InvalidArray,
                 "invalid array handle"))
    return false;
  return true;
}

// Parse and validate an object handle
// Returns true if the handle is a valid object reference
// On success, handle contains the slot-and-generation token for the object heap
inline bool parseObjectHandle(int32_t value, uint32_t& handle, HandleError& err) {
  if (!decodeRef(value, RefTag::Obj, handle, err, TrapCode::InvalidHandle,
                 "invalid object handle"))
    return false;
  return true;
}

// Parse and validate an array index
// Bounds checks the index against the array size
// Returns true if the index is valid (0 <= index < size)
inline bool parseArrayIndex(int32_t value, std::size_t size, std::size_t& index,
                            HandleError& err) {
  constexpr auto boundsRule = "array index must be an integer from zero to length minus one";
  if (value < 0) {
    err = {TrapCode::InvalidArray, boundsRule};
    return false;
  }
  index = static_cast<std::size_t>(value);
  if (index >= size) {
    err = {TrapCode::InvalidArray, boundsRule};
    return false;
  }
  return true;
}

} // namespace caldril::vm
