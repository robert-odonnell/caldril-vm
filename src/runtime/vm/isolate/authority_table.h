// Authority Table - Header
//
// Every isolate owns one authority table. A Caldril capability value (`Cap<S>`)
// is an index plus generation into the executing isolate's table; the table
// entry, not the value's bits, carries the target (a mailbox route, a world
// service or a supervised isolate) and the rights. Bits copied
// to another isolate name nothing there. Entries live as long as the isolate:
// closing an endpoint leaves bindings in place and they observe the closed
// route. The generation field is reserved so a future revocation can retire a
// slot without a stale value aliasing its successor.
//
// Thread Safety: owner-thread only, like PortTable.

#pragma once
#include "isolate_types.h"
#include <cstdint>
#include <optional>
#include <unordered_map>
#include <vector>

namespace caldril::vm {

class AuthorityTable {
public:
  // Slot encoding: index:20 | generation:12. Index zero is never used, so the
  // zero value is always invalid.
  static constexpr uint32_t kGenerationBits = 12;
  static constexpr uint32_t kGenerationMask = (1u << kGenerationBits) - 1;
  static constexpr uint32_t kMaxIndex = (1u << (32 - kGenerationBits)) - 1;

  // Mint (or reuse) the entry for exactly this target and rights. Returns
  // nullopt when the table is exhausted.
  std::optional<int32_t> mint(const CapabilityTarget& target, uint32_t rights);

  // Resolve a capability value held by this isolate. Returns nullptr for a
  // value that names no live entry here (stale, foreign, or forged).
  // spec: VM-VAL-006(1)
  const CapabilityEntry* resolve(int32_t value) const {
    const auto bits = static_cast<uint32_t>(value);
    const auto index = bits >> kGenerationBits;
    const auto generation = bits & kGenerationMask;
    if (index == 0 || index >= slots_.size())
      return nullptr;
    const auto& slot = slots_[index];
    if (!slot.live || slot.generation != generation)
      return nullptr;
    return &slot.entry;
  }

  size_t liveCount() const { return live_; }

  // Whether a new entry would fit. An operation that mints only after it has
  // changed something else asks first, so it can fail before the change.
  bool hasRoom() const { return slots_.size() <= kMaxIndex; }

private:
  struct Slot {
    CapabilityEntry entry;
    uint32_t generation = 0;
    bool live = false;
  };

  struct Key {
    CapabilityTarget target;
    uint32_t rights = 0;
    bool operator==(const Key&) const = default;
  };
  struct KeyHash {
    size_t operator()(const Key& key) const noexcept;
  };

  std::vector<Slot> slots_{Slot{}};  // Slot 0 is the permanent invalid slot.
  std::unordered_map<Key, uint32_t, KeyHash> byTargetAndRights_;
  size_t live_ = 0;
};

}  // namespace caldril::vm
