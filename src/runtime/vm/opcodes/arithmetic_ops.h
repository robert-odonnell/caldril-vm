#pragma once

#include <cstdint>
#include <limits>

#include "runtime/vm/opcodes/opcode_handler.h"

namespace caldril::vm::opcodes {

namespace detail {

constexpr auto i32SignBit = uint32_t{1} << 31;

constexpr int32_t i32FromBits(uint32_t bits) noexcept {
  if (bits < i32SignBit)
    return static_cast<int32_t>(bits);
  return std::numeric_limits<int32_t>::min() +
         static_cast<int32_t>(bits - i32SignBit);
}

constexpr int32_t wrappingAdd(int32_t lhs, int32_t rhs) noexcept {
  return i32FromBits(static_cast<uint32_t>(lhs) +
                     static_cast<uint32_t>(rhs));
}

constexpr int32_t bitwiseAnd(int32_t lhs, int32_t rhs) noexcept {
  return i32FromBits(static_cast<uint32_t>(lhs) &
                     static_cast<uint32_t>(rhs));
}

constexpr int32_t bitwiseOr(int32_t lhs, int32_t rhs) noexcept {
  return i32FromBits(static_cast<uint32_t>(lhs) |
                     static_cast<uint32_t>(rhs));
}

constexpr int32_t bitwiseXor(int32_t lhs, int32_t rhs) noexcept {
  return i32FromBits(static_cast<uint32_t>(lhs) ^
                     static_cast<uint32_t>(rhs));
}

constexpr int32_t wrappingShiftLeft(int32_t value, int32_t count) noexcept {
  const auto shift = static_cast<uint32_t>(count) & 31u;
  return i32FromBits(static_cast<uint32_t>(value) << shift);
}

constexpr int32_t arithmeticShiftRight(int32_t value, int32_t count) noexcept {
  const auto shift = static_cast<uint32_t>(count) & 31u;
  const auto bits = static_cast<uint32_t>(value);
  if (shift == 0)
    return i32FromBits(bits);

  auto shifted = bits >> shift;
  if ((bits & i32SignBit) != 0)
    shifted |= ~uint32_t{0} << (32u - shift);
  return i32FromBits(shifted);
}

} // namespace detail

// Arithmetic Operations

class I32AddHandler : public BinaryOpHandler {
public:
  using BinaryOpHandler::BinaryOpHandler;
protected:
  int32_t compute(int32_t lhs, int32_t rhs, uint32_t) override {
    return detail::wrappingAdd(lhs, rhs);
  }
};

class I32XorHandler : public BinaryOpHandler {
public:
  using BinaryOpHandler::BinaryOpHandler;
protected:
  int32_t compute(int32_t lhs, int32_t rhs, uint32_t) override {
    return detail::bitwiseXor(lhs, rhs);
  }
};
  
class I32AndHandler : public BinaryOpHandler {
public:
  using BinaryOpHandler::BinaryOpHandler;
protected:
  int32_t compute(int32_t lhs, int32_t rhs, uint32_t) override {
    return detail::bitwiseAnd(lhs, rhs);
  }
};

class I32OrHandler : public BinaryOpHandler {
public:
  using BinaryOpHandler::BinaryOpHandler;
protected:
  int32_t compute(int32_t lhs, int32_t rhs, uint32_t) override {
    return detail::bitwiseOr(lhs, rhs);
  }
};

class I32ShlHandler : public BinaryOpHandler {
public:
  using BinaryOpHandler::BinaryOpHandler;
protected:
  int32_t compute(int32_t lhs, int32_t rhs, uint32_t) override {
    return detail::wrappingShiftLeft(lhs, rhs);
  }
};

class I32ShrHandler : public BinaryOpHandler {
public:
  using BinaryOpHandler::BinaryOpHandler;
protected:
  int32_t compute(int32_t lhs, int32_t rhs, uint32_t) override {
    return detail::arithmeticShiftRight(lhs, rhs);
  }
};

// A u8 is zero-extended in its slot, so u8 to i32 is a plain move.
// Keeps the low byte: i32 to u8 conversion.
class U8WrapHandler : public UnaryOpHandler {
public:
  using UnaryOpHandler::UnaryOpHandler;
protected:
  int32_t compute(int32_t value, uint32_t) override {
    return static_cast<int32_t>(static_cast<uint32_t>(value) & 0xFFu);
  }
};

} // namespace caldril::vm::opcodes
