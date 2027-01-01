#pragma once

#include <bit>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "runtime/vm/f64_math.h"

namespace caldril::test::f64 {
namespace math = caldril::vm::f64math;

inline constexpr char magic[] = "RILLF641";
inline constexpr char library[] = "Caldril ieee754";
inline constexpr std::uint32_t blockSize = 64;

inline double partner(const std::vector<double>& xs, std::size_t i) {
  return xs[(i * 7919 + 13) % xs.size()];
}

// The digest the generator writes: FNV-1a over a double's little-endian
// bytes, any NaN as the one quiet NaN, or over a string's bytes then 0xFF.
class Digest {
public:
  void add(double value) {
    const auto bits = std::isnan(value) ? std::uint64_t{0x7FF8000000000000} : std::bit_cast<std::uint64_t>(value);
    for (int i = 0; i < 8; ++i)
      byte(static_cast<unsigned char>(bits >> (8 * i)));
  }

  void add(const std::string& value) {
    for (const char c : value)
      byte(static_cast<unsigned char>(c));
    byte(0xFF);
  }

  std::uint64_t value() const { return hash_; }

private:
  void byte(unsigned char b) {
    hash_ ^= b;
    hash_ *= 0x100000001b3ULL;
  }

  std::uint64_t hash_ = 0xcbf29ce484222325ULL;
};

using Unary = double (*)(double);

struct Function {
  const char* name;
  Unary compute;
};
inline constexpr Function functions[] = {
    {"sin", math::sin}, {"cos", math::cos}, {"tan", math::tan}, {"asin", math::asin},
    {"acos", math::acos}, {"atan", math::atan}, {"exp", math::exp}, {"expm1", math::expm1},
    {"log", math::log}, {"log2", math::log2}, {"log10", math::log10}, {"log1p", math::log1p},
    {"cbrt", math::cbrt}, {"sinh", math::sinh}, {"cosh", math::cosh}, {"tanh", math::tanh},
    {"asinh", math::asinh}, {"acosh", math::acosh}, {"atanh", math::atanh}, {"sqrt", math::sqrt},
    {"floor", math::floor}, {"ceil", math::ceil}, {"trunc", math::trunc}, {"round", math::round},
};

} // namespace caldril::test::f64
