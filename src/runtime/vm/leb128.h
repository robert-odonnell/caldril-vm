// LEB128 Encoding Utilities
//
// Implements Little Endian Base 128 variable-length integer encoding
// Used for compact representation of integers in module files

#pragma once

#include <cstdint>
#include <vector>

namespace caldril::vm {

// Write unsigned LEB128
// spec: RMOD-ENVELOPE-002(2)
inline void writeVarU(std::vector<uint8_t>& buf, uint64_t value) {
  do {
    uint8_t byte = value & 0x7F;
    value >>= 7;
    if (value != 0)
      byte |= 0x80; // More bytes follow
    buf.push_back(byte);
  } while (value != 0);
}

// Write signed LEB128
inline void writeVarS(std::vector<uint8_t>& buf, int64_t value) {
  bool more = true;
  while (more) {
    uint8_t byte = value & 0x7F;
    value >>= 7;
    // Sign bit of byte is second high order bit (0x40)
    if ((value == 0 && (byte & 0x40) == 0) ||
        (value == -1 && (byte & 0x40) != 0)) {
      more = false;
    } else {
      byte |= 0x80;
    }
    buf.push_back(byte);
  }
}

// Read unsigned LEB128
inline bool readVarU(const std::vector<uint8_t>& data, uint32_t& pc, uint64_t& out) {
  out = 0;
  int shift = 0;
  while (true) {
    if (pc >= data.size())
      return false;
    uint8_t byte = data[pc++];
    out |= static_cast<uint64_t>(byte & 0x7F) << shift;
    if ((byte & 0x80) == 0)
      break;
    shift += 7;
    if (shift >= 64)
      return false; // Overflow
  }
  return true;
}

// Read signed LEB128
inline bool readVarS(const std::vector<uint8_t>& data, uint32_t& pc, int64_t& out) {
  out = 0;
  int shift = 0;
  uint8_t byte = 0;
  while (true) {
    if (pc >= data.size())
      return false;
    byte = data[pc++];
    out |= static_cast<int64_t>(byte & 0x7F) << shift;
    shift += 7;
    if ((byte & 0x80) == 0)
      break;
    if (shift >= 64)
      return false;
  }
  // Sign extend if necessary
  if ((shift < 64) && (byte & 0x40))
    out |= -(static_cast<int64_t>(1) << shift);
  return true;
}

} // namespace caldril::vm
