#pragma once

#include "unicode_properties.generated.h"

#include <algorithm>
#include <iterator>
#include <span>

namespace caldril::vm::unicode {

// The names are in byte order. Null for one that ECMAScript does not define.
inline const PropertyName* named(std::span<const PropertyName> names, std::string_view name) {
  const auto found = std::lower_bound(names.begin(), names.end(), name,
      [](const PropertyName& entry, std::string_view wanted) { return entry.name < wanted; });
  return found != names.end() && found->name == name ? &*found : nullptr;
}

// The value of the run that holds cp. The first run starts at zero.
inline uint32_t runValue(std::span<const uint32_t> runs, char32_t cp) {
  const auto after = std::upper_bound(runs.begin(), runs.end(), (static_cast<uint32_t>(cp) << 8) | 0xff);
  return *std::prev(after) & 0xff;
}

inline bool inCategory(char32_t cp, uint32_t mask) { return (mask >> runValue(CategoryRuns, cp)) & 1; }

inline bool inScript(char32_t cp, uint32_t script) { return runValue(ScriptRuns, cp) == script; }

// A code point that ScriptExtensions.txt does not list has its script as its only extension.
inline bool inScriptExtensions(char32_t cp, uint32_t script) {
  const auto set = runValue(ExtensionRuns, cp);
  if (set == 0) return inScript(cp, script);
  const auto scripts = std::span<const uint8_t>(ExtensionScripts);
  const auto from = scripts.begin() + ExtensionOffsets[set], to = scripts.begin() + ExtensionOffsets[set + 1];
  return std::find(from, to, script) != to;
}

inline bool inBinary(char32_t cp, uint32_t property) {
  const auto all = std::span<const uint32_t>(BinaryBoundaries);
  const auto from = all.begin() + BinaryOffsets[property], to = all.begin() + BinaryOffsets[property + 1];
  return (std::upper_bound(from, to, static_cast<uint32_t>(cp)) - from) % 2 != 0;
}

} // namespace caldril::vm::unicode
