// Authority Table - Implementation

#include "runtime/vm/isolate/authority_table.h"
#include <functional>

namespace caldril::vm {

size_t AuthorityTable::KeyHash::operator()(const Key& key) const noexcept {
  size_t hash = std::hash<uint64_t>{}(key.target.route);
  return hash ^ (static_cast<size_t>(key.target.kind) << 1) ^
         (static_cast<size_t>(key.target.service) << 4) ^
         (static_cast<size_t>(key.rights) << 9) ^
         (std::hash<uint32_t>{}(key.target.isolate) << 13);
}

std::optional<int32_t> AuthorityTable::mint(
    const CapabilityTarget& target, uint32_t rights) {
  const Key key{target, rights};
  if (const auto existing = byTargetAndRights_.find(key);
      existing != byTargetAndRights_.end()) {
    const auto& slot = slots_[existing->second];
    return static_cast<int32_t>(
        (existing->second << kGenerationBits) | slot.generation);
  }

  if (slots_.size() > kMaxIndex)
    return std::nullopt;
  const auto index = static_cast<uint32_t>(slots_.size());
  const auto inserted = byTargetAndRights_.emplace(key, index).first;
  try {
    slots_.push_back(Slot{CapabilityEntry{target, rights}, 0, true});
  } catch (...) {
    if (slots_.size() > index)
      slots_.pop_back();
    byTargetAndRights_.erase(inserted);
    throw;
  }
  ++live_;
  return static_cast<int32_t>(index << kGenerationBits);
}

}  // namespace caldril::vm
