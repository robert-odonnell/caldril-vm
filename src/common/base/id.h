#pragma once
#include <cstdint>
#include <cstddef>

namespace caldril {

template <typename Tag>
struct Id {
  uint32_t value = 0;

  constexpr Id() = default;
  constexpr explicit Id(uint32_t v) : value(v) {}

  constexpr std::size_t index() const { return static_cast<std::size_t>(value); }
  constexpr uint32_t raw() const { return value; }
  constexpr static Id null() { return {}; }
  constexpr explicit operator bool() const { return value != 0; }

  friend constexpr bool operator==(Id a, Id b) { return a.value == b.value; }
  friend constexpr bool operator!=(Id a, Id b) { return a.value != b.value; }
};

// Macro to reduce boilerplate for declaring ID types
#define RILL_ID_TYPE(Name) \
  struct Name##Tag {}; \
  using Name = ::caldril::Id<Name##Tag>

} // namespace caldril
