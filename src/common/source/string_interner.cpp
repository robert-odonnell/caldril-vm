// String Interner
//
// This file implements string interning, a technique to store only one copy
// of each distinct string value. String interning:
// - Reduces memory usage by eliminating duplicate strings
// - Enables fast string comparison by comparing IDs instead of contents
// - Provides stable identifiers for strings across compilation phases

#include "common/source/string_interner.h"

#include <cassert>

namespace caldril {

// Constructor: Initialize the string interner with an empty string at index 0
// This ensures that StringId() (null/zero) always maps to an empty string
StringInterner::StringInterner() { strings.emplace_back(); }

// Intern a string view, returning a stable StringId
// If the string has already been interned, returns the existing ID
// Otherwise, adds the string to the table and returns a new ID
StringId StringInterner::intern(std::string_view s) {
  // Empty strings map to the null StringId (index 0)
  if (s.empty())
    return StringId();

  const std::string key(s);
  auto it = lookup.find(key);
  if (it != lookup.end())
    return it->second;  // Already interned, return existing ID

  // New string: add to storage and assign a new ID
  strings.push_back(key);
  const StringId id(static_cast<uint32_t>(strings.size() - 1));
  lookup.emplace(strings.back(), id);
  return id;
}

// Get a string view for a given StringId
// Returns empty string_view for invalid or null IDs
std::string_view StringInterner::view(StringId id) const {
  if (!id)
    return {};  // Null ID returns empty view
  const auto index = id.raw();
  if (index >= strings.size())
    return {};  // Invalid ID returns empty view
  return strings[index];
}

} // namespace caldril
