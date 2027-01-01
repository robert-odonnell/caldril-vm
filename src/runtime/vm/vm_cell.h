// Register and scalar-local cells.
//
// A cell is 64 bits wide. A 32-bit value (i32, u8, f32, bool, a handle, an
// address token, a capability) occupies the low half of a cell and its high
// half is unspecified: 32-bit consumers read the low half with cellI32, and
// only 64-bit producers write a cell that a 64-bit consumer reads, which
// register typing guarantees.

#pragma once

#include <cstdint>

namespace caldril::vm {

using VmCell = int64_t;

// The 32-bit value in a cell's low half.
constexpr int32_t cellI32(VmCell cell) noexcept {
  return static_cast<int32_t>(cell);
}

} // namespace caldril::vm
