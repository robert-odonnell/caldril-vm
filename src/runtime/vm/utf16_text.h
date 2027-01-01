// The UTF-16 units of the VM's strings (INTRINSIC-STRING-021 to INTRINSIC-STRING-024): what JavaScript counts, cuts and compares a
// text by.
//
// A string stays the bytes it is. A unit is worked out from them: a sequence of four bytes is two units, and any other is one. Half of
// a pair that stands alone is no code point and UTF-8 has no form for it; here it is the three bytes that its number would have, ED A0
// to ED BF. A high half never stands right before a low one: together they are the four bytes of their code point, so equal texts are
// equal bytes. What joins two texts keeps that so (joined).
//
// Finding a unit walks the bytes, but for ASCII. The walk starts from the start, the end or the place that the last call for the same
// string found, whichever is nearest, so a loop over the units of a text is linear. The place changes no result.

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "runtime/vm/preparation_work.h"
#include "runtime/vm/utf8_text.h"
#include "runtime/vm/work_meter.h"

namespace caldril::vm::utf16 {

inline constexpr const char* kNotText = "string is not well-formed text";
inline constexpr const char* kOutside = "string index outside the string: use a whole number from zero to the length minus one";
inline constexpr const char* kReversed = "string range ends before it starts, or outside the string";

// The start of a sequence: how many units and how many bytes come before it.
struct Place {
  int32_t unit = 0;
  int32_t byte = 0;
};

struct Text {
  std::string_view bytes;
  utf8::TextFacts facts;
  Place* last = nullptr;

  bool ascii() const { return facts.shape == utf8::TextShape::Ascii; }
  int32_t units() const { return facts.units; }
};

inline uint8_t byteAt(std::string_view text, std::size_t at) { return static_cast<uint8_t>(text[at]); }
inline bool isHigh(int32_t unit) { return unit >= 0xD800 && unit <= 0xDBFF; }
inline bool isLow(int32_t unit) { return unit >= 0xDC00 && unit <= 0xDFFF; }

// The number that the sequence at a boundary encodes: a code point, or half of a pair.
inline int32_t decode(std::string_view text, std::size_t at) {
  const auto lead = byteAt(text, at);
  const auto rest = [&](std::size_t index) { return byteAt(text, at + index) & 0x3F; };
  switch (utf8::knownSequenceLength(lead)) {
    case 1: return lead;
    case 2: return (lead & 0x1F) << 6 | rest(1);
    case 3: return (lead & 0x0F) << 12 | rest(1) << 6 | rest(2);
    default: return (lead & 0x07) << 18 | rest(1) << 12 | rest(2) << 6 | rest(3);
  }
}

inline int32_t highOf(int32_t codePoint) { return 0xD800 + ((codePoint - 0x10000) >> 10); }
inline int32_t lowOf(int32_t codePoint) { return 0xDC00 + ((codePoint - 0x10000) & 0x3FF); }

inline void append(std::string& out, int32_t unit) {
  if (unit < 0x80) {
    out.push_back(static_cast<char>(unit));
  } else if (unit < 0x800) {
    out.push_back(static_cast<char>(0xC0 | unit >> 6));
    out.push_back(static_cast<char>(0x80 | (unit & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xE0 | unit >> 12));
    out.push_back(static_cast<char>(0x80 | (unit >> 6 & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (unit & 0x3F)));
  }
}

inline void appendPair(std::string& out, int32_t high, int32_t low) {
  const auto codePoint = 0x10000 + ((high - 0xD800) << 10) + (low - 0xDC00);
  out.push_back(static_cast<char>(0xF0 | codePoint >> 18));
  out.push_back(static_cast<char>(0x80 | (codePoint >> 12 & 0x3F)));
  out.push_back(static_cast<char>(0x80 | (codePoint >> 6 & 0x3F)));
  out.push_back(static_cast<char>(0x80 | (codePoint & 0x3F)));
}

// The half of a pair that a text begins or ends with, or 0.
inline int32_t firstLow(std::string_view text) {
  return text.size() >= 3 && byteAt(text, 0) == 0xED && byteAt(text, 1) >= 0xB0 ? decode(text, 0) : 0;
}
inline int32_t lastHigh(std::string_view text) {
  const auto at = text.size() - 3;
  return text.size() >= 3 && byteAt(text, at) == 0xED && byteAt(text, at + 1) >= 0xA0 && byteAt(text, at + 1) <= 0xAF ? decode(text, at) : 0;
}

// The second text after the first. Two halves that meet become the code point that they are together.
inline std::string joined(std::string_view left, std::string_view right) {
  std::string out;
  out.reserve(left.size() + right.size());
  const auto high = lastHigh(left);
  const auto low = high ? firstLow(right) : 0;
  if (!low) {
    out.append(left).append(right);
    return out;
  }
  out.append(left.substr(0, left.size() - 3));
  appendPair(out, high, low);
  out.append(right.substr(3));
  return out;
}

// @string_well_formed(s): U+FFFD for each half that stands alone.
inline std::string wellFormed(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t at = 0; at < text.size();) {
    const auto length = utf8::knownSequenceLength(byteAt(text, at));
    const bool half = length == 3 && byteAt(text, at) == 0xED && byteAt(text, at + 1) >= 0xA0;
    out.append(half ? std::string_view("\xEF\xBF\xBD") : text.substr(at, length));
    at += length;
  }
  metering::copyBytes(text.size());
  return out;
}

// Where a unit is: the sequence that it is of, and whether it is the second of a pair.
struct Found {
  Place at;
  bool isSecond = false;
};

inline Found seek(const Text& text, int32_t unit) {
  if (text.ascii())
    return {{unit, unit}, false};
  const auto size = static_cast<int32_t>(text.bytes.size());
  Place at{};
  auto nearest = unit;
  if (text.units() - unit < nearest) {
    at = {text.units(), size};
    nearest = text.units() - unit;
  }
  if (text.last && std::abs(text.last->unit - unit) < nearest)
    at = *text.last;
  const auto from = at.byte;
  while (at.unit < unit) {
    const auto length = static_cast<int32_t>(utf8::knownSequenceLength(byteAt(text.bytes, static_cast<std::size_t>(at.byte))));
    const auto units = length == 4 ? 2 : 1;
    if (at.unit + units > unit)
      break;
    at.unit += units;
    at.byte += length;
  }
  while (at.unit > unit) {
    const auto end = at.byte;
    do
      --at.byte;
    while (utf8::isContinuation(byteAt(text.bytes, static_cast<std::size_t>(at.byte))));
    at.unit -= end - at.byte == 4 ? 2 : 1;
  }
  const auto walked = static_cast<std::size_t>(std::abs(at.byte - from));
  PreparationWork::debit(walked);
  metering::copyBytes(walked);
  if (text.last)
    *text.last = at;
  return {at, at.unit < unit};
}

// @string_unit_at(s, index)
inline utf8::Outcome unitAt(const Text& text, int32_t index) {
  if (index < 0 || index >= text.units())
    return utf8::Outcome::failure(kOutside);
  const auto found = seek(text, index);
  const auto value = decode(text.bytes, static_cast<std::size_t>(found.at.byte));
  return utf8::Outcome::success(value < 0x10000 ? value : found.isSecond ? lowOf(value) : highOf(value));
}

// @string_unit_slice(s, from, to): the units [from, to). A cut inside a pair leaves its half there.
inline bool slice(const Text& text, int32_t from, int32_t to, std::string& out) {
  if (from < 0 || to < from || to > text.units())
    return false;
  if (from == to)
    return true;
  const auto start = seek(text, from);
  const auto end = seek(text, to);
  auto first = static_cast<std::size_t>(start.at.byte);
  const auto last = static_cast<std::size_t>(end.at.byte);
  out.reserve(last - std::min(first, last) + 6);
  if (start.isSecond) {
    append(out, lowOf(decode(text.bytes, first)));
    first += 4;
  }
  if (first < last)
    out.append(text.bytes.substr(first, last - first));
  if (end.isSecond)
    append(out, highOf(decode(text.bytes, last)));
  return true;
}

// The text with every pair as its two halves, three bytes each. Each unit is then a sequence of its own, so a search of the bytes finds
// units, and only where one begins.
inline std::string split(const Text& text) {
  std::string out;
  out.reserve(text.bytes.size() + static_cast<std::size_t>(text.units() - text.facts.codePoints) * 2);
  for (std::size_t at = 0; at < text.bytes.size();) {
    const auto length = utf8::knownSequenceLength(byteAt(text.bytes, at));
    if (length < 4) {
      out.append(text.bytes.substr(at, length));
    } else {
      const auto value = decode(text.bytes, at);
      append(out, highOf(value));
      append(out, lowOf(value));
    }
    at += length;
  }
  metering::copyBytes(out.size());
  return out;
}

// In a text that is split: how many bytes come before a unit, and how many units before a byte.
inline std::size_t bytesBefore(std::string_view split, int32_t unit) {
  std::size_t at = 0;
  while (unit-- > 0)
    at += utf8::knownSequenceLength(byteAt(split, at));
  return at;
}
inline int32_t unitsBefore(std::string_view split, std::size_t end) {
  return static_cast<int32_t>(std::count_if(split.begin(), split.begin() + static_cast<std::ptrdiff_t>(end), [](char byte) { return !utf8::isContinuation(static_cast<uint8_t>(byte)); }));
}

// @string_unit_index_of(s, needle, from)
inline utf8::Outcome indexOf(const Text& text, const Text& needle, int32_t from) {
  if (from < 0 || from > text.units())
    return utf8::Outcome::failure(kOutside);
  if (needle.units() == 0)
    return utf8::Outcome::success(from);
  if (needle.units() > text.units() - from)
    return utf8::Outcome::success(-1);
  // A half at an edge of the needle can be half of a pair in the text, whose bytes do not show it.
  if (firstLow(needle.bytes) || lastHigh(needle.bytes)) {
    const auto units = split(text);
    const auto found = utf8::findBytes(units, split(needle), bytesBefore(units, from));
    return utf8::Outcome::success(found == std::string_view::npos ? -1 : unitsBefore(units, found));
  }
  const auto start = seek(text, from);
  const auto found = utf8::findBytes(text.bytes, needle.bytes, static_cast<std::size_t>(start.at.byte) + (start.isSecond ? 4 : 0));
  if (found == std::string_view::npos)
    return utf8::Outcome::success(-1);
  if (text.ascii())
    return utf8::Outcome::success(static_cast<int32_t>(found));
  auto at = start.at;
  while (at.byte < static_cast<int32_t>(found)) {
    const auto length = static_cast<int32_t>(utf8::knownSequenceLength(byteAt(text.bytes, static_cast<std::size_t>(at.byte))));
    at.unit += length == 4 ? 2 : 1;
    at.byte += length;
  }
  if (text.last)
    *text.last = at;
  return utf8::Outcome::success(at.unit);
}

// @string_unit_last_index_of(s, needle, from): the greatest place up to `from` where the needle's units occur. It is the first one in
// the bytes read backwards, which the same linear search finds.
inline utf8::Outcome lastIndexOf(const Text& text, const Text& needle, int32_t from) {
  if (from < 0 || from > text.units())
    return utf8::Outcome::failure(kOutside);
  const auto spare = text.units() - needle.units();
  if (spare < 0)
    return utf8::Outcome::success(-1);
  const auto last = std::min(from, spare);
  if (needle.units() == 0)
    return utf8::Outcome::success(last);
  const auto units = split(text);
  auto wanted = split(needle);
  const auto after = units.size() - bytesBefore(units, last + needle.units());
  auto back = units;
  std::reverse(back.begin(), back.end());
  std::reverse(wanted.begin(), wanted.end());
  const auto found = utf8::findBytes(back, wanted, after);
  return utf8::Outcome::success(found == std::string_view::npos ? -1 : unitsBefore(units, units.size() - found - wanted.size()));
}

// The units of a text, one after another; -1 after the last.
class Units {
public:
  Units(std::string_view text, std::size_t at) : text_(text), at_(at) {}

  int32_t next() {
    if (low_) {
      const auto unit = low_;
      low_ = 0;
      return unit;
    }
    if (at_ == text_.size())
      return -1;
    const auto value = decode(text_, at_);
    at_ += utf8::knownSequenceLength(byteAt(text_, at_));
    if (value < 0x10000)
      return value;
    low_ = lowOf(value);
    return highOf(value);
  }

private:
  std::string_view text_;
  std::size_t at_;
  int32_t low_ = 0;
};

// @string_unit_compare(a, b): -1, 0 or 1 by the first unit that differs. The order of the bytes is that of the code points, and a pair,
// whose units begin with D800 to DBFF, comes before U+E000 to U+FFFF.
inline int32_t compare(std::string_view left, std::string_view right) {
  if (metering::compareBytes(left, right) == 0)
    return 0;
  const auto common = std::min(left.size(), right.size());
  std::size_t at = 0;
  while (at < common && left[at] == right[at])
    ++at;
  while (at > 0 && ((at < left.size() && utf8::isContinuation(byteAt(left, at))) || (at < right.size() && utf8::isContinuation(byteAt(right, at)))))
    --at;
  Units a(left, at), b(right, at);
  while (true) {
    const auto x = a.next(), y = b.next();
    if (x != y)
      return x < y ? -1 : 1;
    if (x < 0)
      return 0;
  }
}

} // namespace caldril::vm::utf16
