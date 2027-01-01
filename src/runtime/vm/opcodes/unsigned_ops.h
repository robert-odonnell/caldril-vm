#pragma once

#include <bit>

#include "runtime/vm/opcodes/wide_ops.h"

namespace caldril::vm::opcodes {

// spec: VM-CONF-006(2)
class I32ShrUHandler : public Binary64OpHandler {
public:
  using Binary64OpHandler::Binary64OpHandler;
protected:
  VmCell compute(VmCell lhs, VmCell rhs, uint32_t) override {
    // The low word is sign-extended in a VM cell, as every i32 is.
    return static_cast<int32_t>(static_cast<uint32_t>(lhs) >> (static_cast<uint32_t>(rhs) & 31u));
  }
};

// ToInt32 truncates the actual binary64 value and keeps its low word.
// Exponent >= 84 means there are at least 32 zero bits below the significand;
// the same branch covers infinities and every NaN.
inline VmCell wrapF64ToI32(VmCell cell) noexcept {
  const auto bits = std::bit_cast<uint64_t>(cell);
  const int exponent = static_cast<int>((bits >> 52) & 0x7ffu) - 1023;
  if (exponent < 0 || exponent >= 84)
    return 0;
  constexpr uint64_t hiddenBit = uint64_t{1} << 52;
  const auto significand = hiddenBit | (bits & (hiddenBit - 1));
  const auto magnitude = static_cast<uint32_t>(exponent < 52
      ? significand >> (52 - exponent) : significand << (exponent - 52));
  return static_cast<int32_t>((bits >> 63) ? uint32_t{0} - magnitude : magnitude);
}

inline VmCell unsignedToF64(VmCell cell) noexcept {
  return detail::f64ToBits(static_cast<double>(static_cast<uint32_t>(cell)));
}

template <VmCell (*Convert)(VmCell)>
class UnsignedConversionHandler : public Unary64OpHandler {
public:
  using Unary64OpHandler::Unary64OpHandler;
protected:
  VmCell compute(VmCell value, uint32_t) override { return Convert(value); }
};

} // namespace caldril::vm::opcodes
