// The one form a program's own text takes in trap text. Header-only, so a tool
// that prints names from a trap record writes them as the VM does.
// spec: CONTRACT-HOST-004(6)

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "runtime/vm/utf8_text.h"

namespace caldril::vm {

inline constexpr std::size_t kTrapNameLimit = 256;

// Fixed trap text (CONTRACT-HOST-004(6)). A trap's message, a program code's
// display name and a function's name are text a program chooses, and a host
// writes them into its own logs, so the text the Host ABI reports is fixed in
// form and bounded in size:
// - a backslash is written "\\", and a byte that is not part of a well-formed
//   UTF-8 sequence, or that is a C0 control or DEL, is written "\xHH";
// - a C1 control (U+0080..U+009F), the line and paragraph separators
//   (U+2028, U+2029) and the bidirectional controls (U+200E, U+200F,
//   U+202A..U+202E, U+2066..U+2069) are written "\u{HHHH}";
// - text longer than `limit` bytes once written so is cut at the last whole
//   character that fits and ends " [+N bytes]", N counting the bytes of the
//   original that were left out.
// Everything else is copied as it is. The result never exceeds limit + 24
// bytes and holds no line break, so one report line is one line.
inline std::string fixedTrapText(std::string_view raw, std::size_t limit) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(std::min(raw.size(), limit) + 24);
  std::size_t at = 0;
  std::string unit;
  while (at < raw.size()) {
    unit.clear();
    std::size_t consumed = 1;
    const auto byte = static_cast<uint8_t>(raw[at]);
    const auto escapeByte = [&](uint8_t value) {
      unit += "\\x";
      unit += kHex[value >> 4];
      unit += kHex[value & 0xF];
    };
    if (byte == '\\') {
      unit = "\\\\";
    } else if (byte < 0x20 || byte == 0x7F) {
      escapeByte(byte);
    } else if (byte < 0x80) {
      unit.push_back(static_cast<char>(byte));
    } else if (const auto length = utf8::sequenceLength(raw, at); length == 0) {
      escapeByte(byte);
    } else {
      consumed = length;
      uint32_t point = length == 2 ? byte & 0x1Fu : length == 3 ? byte & 0x0Fu : byte & 0x07u;
      for (std::size_t i = 1; i < length; ++i)
        point = (point << 6) | (static_cast<uint8_t>(raw[at + i]) & 0x3Fu);
      const bool control = point <= 0x9F || point == 0x2028 || point == 0x2029 ||
                           point == 0x200E || point == 0x200F ||
                           (point >= 0x202A && point <= 0x202E) ||
                           (point >= 0x2066 && point <= 0x2069);
      if (control) {
        unit = "\\u{";
        for (int shift = 12; shift >= 0; shift -= 4)
          unit += kHex[(point >> shift) & 0xF];
        unit += "}";
      } else {
        unit.assign(raw.substr(at, length));
      }
    }
    if (out.size() + unit.size() > limit) {
      out += " [+" + std::to_string(raw.size() - at) + " bytes]";
      return out;
    }
    out += unit;
    at += consumed;
  }
  return out;
}

} // namespace caldril::vm
