#pragma once

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <span>
#include <variant>
#include <vector>

namespace caldril::vm::byte_views {

// INTRINSIC-013(1): this is a closed VM enumeration, independent of RMOD
// type ids. Only descriptors of these kinds may name backing bytes.
enum class Kind : int32_t {
  Int8 = 1, Uint8, Uint8Clamped, Int16, Uint16, Int32, Uint32,
  Float32, Float64, BigInt64, BigUint64, DataView
};

constexpr uint32_t maximumBytes = 0x7fffffff;

constexpr uint32_t width(Kind kind) noexcept {
  switch (kind) {
    case Kind::Int8:
    case Kind::Uint8:
    case Kind::Uint8Clamped:
    case Kind::DataView: return 1;
    case Kind::Int16:
    case Kind::Uint16: return 2;
    case Kind::Int32:
    case Kind::Uint32:
    case Kind::Float32: return 4;
    case Kind::Float64:
    case Kind::BigInt64:
    case Kind::BigUint64: return 8;
  }
  return 0;
}

constexpr bool isBigInt(Kind kind) noexcept {
  return kind == Kind::BigInt64 || kind == Kind::BigUint64;
}

struct View {
  int32_t buffer;
  uint32_t offset;
  uint32_t length;
  Kind kind;

  bool fits(std::size_t bytes) const noexcept {
    const auto lane = width(kind);
    return lane != 0 && offset <= bytes && offset % lane == 0 &&
        length <= (bytes - offset) / lane;
  }
};

constexpr uint64_t nan64 = 0x7ff8000000000000;

// INTRINSIC-013(3): shift bytes explicitly so host byte order and alignment
// of the backing memory cannot affect either view's representation.
inline uint64_t readBits(std::span<const uint8_t> bytes, bool little) {
  uint64_t bits = 0;
  for (std::size_t i = 0; i < bytes.size(); ++i)
    bits = (bits << 8) | bytes[little ? bytes.size() - 1 - i : i];
  return bits;
}

inline double decodeNumber(Kind kind, uint64_t bits) {
  if (kind == Kind::Float32) {
    const auto value = std::bit_cast<float>(static_cast<uint32_t>(bits));
    return std::isnan(value) ? std::bit_cast<double>(nan64) : static_cast<double>(value);
  }
  if (kind == Kind::Float64) {
    const auto value = std::bit_cast<double>(bits);
    return std::isnan(value) ? std::bit_cast<double>(nan64) : value;
  }
  if (kind == Kind::Int8 || kind == Kind::Int16 || kind == Kind::Int32) {
    const auto modulus = uint64_t{1} << (8 * width(kind));
    if (bits >= modulus / 2)
      return static_cast<double>(bits) - static_cast<double>(modulus);
  }
  return static_cast<double>(bits);
}

using Buffer = std::vector<uint8_t>;
using Payload = std::variant<Buffer, View>;

constexpr uint64_t descriptorBytes = 16;

inline uint64_t logicalBytes(const Payload& payload) {
  if (const auto* bytes = std::get_if<Buffer>(&payload))
    return bytes->size();
  return descriptorBytes;
}

} // namespace caldril::vm::byte_views
