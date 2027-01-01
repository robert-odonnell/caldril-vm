// Bytecode Reader Utilities
//
// This file provides inline functions for reading primitive values from
// bytecode buffers. These functions handle little-endian byte order
// and bounds checking for safe bytecode decoding.
//
// All functions:
// - Take a bytecode buffer and a program counter (PC)
// - Increment the PC past the read value
// - Return false if the read would exceed the buffer bounds

#pragma once

#include <cstdint>
#include <vector>

namespace caldril::vm {

// Read an 8-bit unsigned integer from bytecode
// Returns false if reading would exceed buffer bounds
inline bool readU8(const std::vector<uint8_t>& code, uint32_t& pc, uint8_t& out) {
  if (pc + 1 > code.size())
    return false;
  out = code[pc];
  pc += 1;
  return true;
}

// Read a 16-bit unsigned integer from bytecode (little-endian)
// Returns false if reading would exceed buffer bounds
// spec: RMOD-ENVELOPE-002(1)
inline bool readU16(const std::vector<uint8_t>& code, uint32_t& pc, uint16_t& out) {
  if (pc + 2 > code.size())
    return false;
  out = static_cast<uint16_t>(code[pc] | (static_cast<uint16_t>(code[pc + 1]) << 8));
  pc += 2;
  return true;
}

// Read a 32-bit signed integer from bytecode (little-endian)
// Returns false if reading would exceed buffer bounds
inline bool readI32(const std::vector<uint8_t>& code, uint32_t& pc, int32_t& out) {
  if (pc + 4 > code.size())
    return false;
  const auto value = static_cast<uint32_t>(code[pc]) |
                     (static_cast<uint32_t>(code[pc + 1]) << 8) |
                     (static_cast<uint32_t>(code[pc + 2]) << 16) |
                     (static_cast<uint32_t>(code[pc + 3]) << 24);
  out = static_cast<int32_t>(value);
  pc += 4;
  return true;
}

// Read a 64-bit signed integer from bytecode (little-endian)
// Returns false if reading would exceed buffer bounds
inline bool readI64(const std::vector<uint8_t>& code, uint32_t& pc, int64_t& out) {
  if (pc + 8 > code.size())
    return false;
  uint64_t value = 0;
  for (uint32_t index = 0; index < 8; ++index)
    value |= static_cast<uint64_t>(code[pc + index]) << (8u * index);
  out = static_cast<int64_t>(value);
  pc += 8;
  return true;
}

// Read a 32-bit unsigned integer from bytecode (little-endian)
// Returns false if reading would exceed buffer bounds
// spec: RMOD-ENVELOPE-002(1)
inline bool readU32(const std::vector<uint8_t>& code, uint32_t& pc, uint32_t& out) {
  if (pc + 4 > code.size())
    return false;
  out = static_cast<uint32_t>(code[pc]) |
      (static_cast<uint32_t>(code[pc + 1]) << 8) |
      (static_cast<uint32_t>(code[pc + 2]) << 16) |
      (static_cast<uint32_t>(code[pc + 3]) << 24);
  pc += 4;
  return true;
}

} // namespace caldril::vm
