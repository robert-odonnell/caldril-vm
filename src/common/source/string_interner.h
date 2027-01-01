#pragma once
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include "common/base/id.h"

namespace caldril {

struct StringIdTag{};
using StringId = Id<StringIdTag>;

struct StringInterner {
  // Shape-only storage: id 0 (the null id) is the empty string, and every
  // other string takes the next id from 1.
  std::vector<std::string> strings;
  std::unordered_map<std::string, StringId> lookup;

  StringInterner();

  StringId intern(std::string_view s);
  std::string_view view(StringId id) const;
};

} // namespace caldril
