#pragma once
#include <vector>
#include <cstdint>
#include <cassert>
#include <utility>
#include <optional>
#include "common/base/id.h"

namespace caldril {

// 1-based arena: index 0 is reserved as "null".
template <typename T, typename IdT>
struct ArenaT {
  std::vector<std::optional<T>> items;

  ArenaT() { items.emplace_back(std::nullopt); } // reserve index 0

  IdT add(const T& v) {
    items.emplace_back(v);
    return IdT(static_cast<uint32_t>(items.size() - 1));
  }
  IdT add(T&& v) {
    items.emplace_back(std::move(v));
    return IdT(static_cast<uint32_t>(items.size() - 1));
  }

  T& operator[](IdT id) {
    assert(id.value != 0);
    return items.at(id.value).value();
  }
  const T& operator[](IdT id) const {
    assert(id.value != 0);
    return items.at(id.value).value();
  }

  T* tryGet(IdT id) {
    const auto index = static_cast<std::size_t>(id.value);
    if (index == 0 || index >= items.size())
      return nullptr;
    if (!items[index])
      return nullptr;
    return &items[index].value();
  }
  const T* tryGet(IdT id) const {
    const auto index = static_cast<std::size_t>(id.value);
    if (index == 0 || index >= items.size())
      return nullptr;
    if (!items[index])
      return nullptr;
    return &items[index].value();
  }

  IdT lastId() const {
    if (items.size() <= 1)
      return IdT();
    return IdT(static_cast<uint32_t>(items.size() - 1));
  }

  void clearKeepNull() {
    items.clear();
    items.emplace_back(std::nullopt);
  }

  std::size_t size() const { return items.size() - 1; }
};

} // namespace caldril
