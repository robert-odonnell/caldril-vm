#pragma once

#include "runtime/vm/machine_image.h"

#include <bit>
#include <cstring>
#include <limits>
#include <type_traits>

namespace caldril::vm {

// One field order for both directions. Wire integers have fixed widths. Count prefixes
// are validated before a resize, with a second limit on allocations for compact records.
class ImageStream {
public:
  ImageStream(std::vector<uint8_t>& bytes, size_t cap) : output(&bytes), byteLimit(cap) {}
  explicit ImageStream(std::span<const uint8_t> bytes) : input(bytes), byteLimit(bytes.size()) {}
  bool reading() const { return !output; }
  bool finished() const { return input.empty(); }
  static void require(bool value, const char* why = "invalid machine image") {
    if (!value) throw ImageError(why);
  }
  void allocate(size_t count, size_t width) {
    if (!reading() || !width) return;
    require(count <= remainingAllocation / width, "image decode limit exceeded");
    remainingAllocation -= count * width;
  }
  void append(const void* data, size_t size) {
    require(output && size <= byteLimit - output->size(), "snapshot byte limit exceeded");
    if (!size) return;
    const auto* p = static_cast<const uint8_t*>(data);
    output->insert(output->end(), p, p + size);
  }
  std::span<const uint8_t> take(size_t size) {
    require(size <= input.size(), "truncated machine image");
    auto data = input.first(size);
    input = input.subspan(size);
    return data;
  }
  void fixed(const void* expected, size_t size, const char* what) {
    if (reading()) require(std::memcmp(take(size).data(), expected, size) == 0, what);
    else append(expected, size);
  }
  template<typename T>
  void scalar(T& value) {
    if constexpr (std::is_same_v<T, bool>) {
      uint8_t b = !reading() && value ? 1 : 0;
      scalar(b);
      require(b < 2);
      value = b != 0;
    } else if constexpr (std::is_enum_v<T>) {
      using U = std::underlying_type_t<T>;
      U n = reading() ? U{} : static_cast<U>(value);
      scalar(n);
      value = static_cast<T>(n);
    } else {
      static_assert(std::is_integral_v<T> && !std::is_const_v<T>);
      using U = std::make_unsigned_t<T>;
      if (reading()) {
        const auto data = take(sizeof(T));
        U n = 0;
        for (size_t i = 0; i < data.size(); ++i)
          n = static_cast<U>(n | (uint64_t{data[i]} << (8 * i)));
        value = std::bit_cast<T>(n);
      } else {
        uint8_t data[sizeof(T)];
        const U n = std::bit_cast<U>(value);
        for (size_t i = 0; i < sizeof(T); ++i)
          data[i] = static_cast<uint8_t>(n >> (8 * i));
        append(data, sizeof(data));
      }
    }
  }
  template<typename... Fields>
  void fields(Fields&... values) { (scalar(values), ...); }

  template<typename T>
  void expect(T expected, const char* why) {
    T actual = expected;
    scalar(actual);
    require(actual == expected, why);
  }

  uint32_t count(size_t current, size_t maximum, size_t minBytes = 1) {
    require(current <= UINT32_MAX);
    auto n = static_cast<uint32_t>(current);
    scalar(n);
    require(n <= maximum && (!reading() || !minBytes || n <= input.size() / minBytes),
            "invalid image collection length");
    return n;
  }

  template<typename C>
  void resize(C& values, size_t maximum, size_t minBytes = 1) {
    const auto n = count(values.size(), maximum, minBytes);
    if (reading()) {
      allocate(n, sizeof(typename C::value_type));
      values.resize(n);
    }
  }

  template<typename C>
  void numbers(C& values, size_t maximum = UINT32_MAX) {
    resize(values, maximum, sizeof(typename C::value_type));
    for (auto& item : values) scalar(item);
  }

  template<typename C>
  void blob(C& values, size_t maximum = UINT32_MAX) {
    static_assert(sizeof(typename C::value_type) == 1);
    resize(values, maximum);
    if (reading()) {
      if (!values.empty()) std::memcpy(values.data(), take(values.size()).data(), values.size());
    } else append(values.data(), values.size());
  }

  template<typename T, typename Fn>
  void optional(std::optional<T>& value, Fn visit) {
    bool present = value.has_value();
    scalar(present);
    if (reading()) {
      if (present) value.emplace();
      else value.reset();
    }
    if (present) visit(*value);
  }
  template<typename T>
  void optionalNumber(std::optional<T>& value) {
    optional(value, [this](T& n) { scalar(n); });
  }

private:
  std::vector<uint8_t>* output = nullptr;
  std::span<const uint8_t> input;
  size_t byteLimit;
  size_t remainingAllocation = 512u * 1024u * 1024u;
};
} // namespace caldril::vm
