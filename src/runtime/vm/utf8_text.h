// Code points over the VM's UTF-8 strings (INTRINSIC-STRING-014 to
// INTRINSIC-STRING-017), and the cut between two code-point boundaries
// (INTRINSIC-STRING-018).
//
// A string is a byte buffer. Guest byte construction can hold ill-formed
// UTF-8 (VM-LAYOUT-003(1), INTRINSIC-STRING-008(2)). These functions are the code-point intrinsics'
// semantics, over the bytes and integer arguments alone: no locale, no
// library decoder and no value the C++ library defines, so the native and the
// WebAssembly VM answer alike. The intrinsic handlers
// (intrinsics/string_intrinsics.h) call them with the string's cached shape
// (memory/gc_heap.h), and the portable tests call them directly.
//
// Definitions (INTRINSIC-STRING-014):
// - a well-formed sequence is one of Unicode's well-formed UTF-8 byte
//   sequences (Table 3-7), exactly what Std.Utf8.decodeNext accepts with
//   ok = true (INTRINSIC-STRING-014(1));
// - a boundary is a byte offset b with 0 <= b <= byteLength where b is 0, or
//   b is byteLength, or byte b is not a continuation byte (0x80..0xBF).
//
// The shape only makes a query faster. Every result, and whether a query
// fails, is the same for every shape that is true of the string: a string of
// unknown or ill-formed shape is validated over exactly the bytes a query
// walks.

#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "runtime/vm/preparation_work.h"
#include "runtime/vm/work_meter.h"

namespace caldril::vm::utf8 {

// What one validating pass over a whole string found.
// It is cached per string slot and never observable.
enum class TextShape : uint8_t {
  Unknown = 0,    // not yet computed
  Ascii = 1,      // every byte is below 0x80
  WellFormed = 2, // a run of well-formed sequences, not all ASCII
  IllFormed = 3,  // anything else
  // A run of well-formed sequences and of halves of a UTF-16 pair that stand alone, never a high one right before a low one
  // (INTRINSIC-STRING-021(2)). It is no UTF-8, and to all but the unit operations (utf16_text.h) it is ill formed.
  WithHalves = 4,
};

inline constexpr bool isUtf8(TextShape shape) { return shape == TextShape::Ascii || shape == TextShape::WellFormed; }

struct TextFacts {
  TextShape shape = TextShape::Unknown;
  // The code points of the whole string, when the shape is Ascii or
  // WellFormed; otherwise 0. With halves, each of them counts as one.
  int32_t codePoints = 0;
  // Its UTF-16 units: -1 where whoever made the string did not count them.
  int32_t units = -1;
};

// A query's answer, or why it fails. A failure is a hard trap
// (InvalidString, VM-TRAP-002(2)) with `reason` as its message.
struct Outcome {
  bool ok = false;
  int32_t value = 0;
  const char* reason = "";

  static Outcome success(int32_t value) { return {true, value, ""}; }
  static Outcome failure(const char* reason) { return {false, 0, reason}; }
};

inline constexpr const char* kOutsideTheString = "string offset outside the string";
inline constexpr const char* kReversedRange = "string range ends before it starts";
inline constexpr const char* kNotABoundary = "string offset is not a code-point boundary";
inline constexpr const char* kIllFormed = "string is not well-formed UTF-8";
inline constexpr const char* kNegativeCount = "code-point count is negative";

inline bool isContinuation(uint8_t byte) { return byte >= 0x80 && byte <= 0xBF; }

// The length of the well-formed sequence that begins at byte `at` (Unicode
// Table 3-7, transcribed by byte range), or 0 when the bytes there are not
// one. A sequence cut short by the end of the string is not one.
inline std::size_t sequenceLength(std::string_view text, std::size_t at,
                                  metering::ScanTally* scan = nullptr) {
  const auto size = text.size();
  const auto byte = [&](std::size_t index) {
    if (scan) scan->examine();
    return static_cast<uint8_t>(text[index]);
  };
  const auto within = [&](std::size_t index, uint8_t low, uint8_t high) {
    if (index >= size)
      return false;
    const auto value = byte(index);
    return value >= low && value <= high;
  };
  const auto lead = byte(at);
  if (lead <= 0x7F)
    return 1;
  if (lead >= 0xC2 && lead <= 0xDF)
    return within(at + 1, 0x80, 0xBF) ? 2 : 0;
  if (lead == 0xE0)
    return within(at + 1, 0xA0, 0xBF) && within(at + 2, 0x80, 0xBF) ? 3 : 0;
  if ((lead >= 0xE1 && lead <= 0xEC) || lead == 0xEE || lead == 0xEF)
    return within(at + 1, 0x80, 0xBF) && within(at + 2, 0x80, 0xBF) ? 3 : 0;
  if (lead == 0xED)
    return within(at + 1, 0x80, 0x9F) && within(at + 2, 0x80, 0xBF) ? 3 : 0;
  if (lead == 0xF0)
    return within(at + 1, 0x90, 0xBF) && within(at + 2, 0x80, 0xBF) &&
                   within(at + 3, 0x80, 0xBF)
               ? 4
               : 0;
  if (lead >= 0xF1 && lead <= 0xF3)
    return within(at + 1, 0x80, 0xBF) && within(at + 2, 0x80, 0xBF) &&
                   within(at + 3, 0x80, 0xBF)
               ? 4
               : 0;
  if (lead == 0xF4)
    return within(at + 1, 0x80, 0x8F) && within(at + 2, 0x80, 0xBF) &&
                   within(at + 3, 0x80, 0xBF)
               ? 4
               : 0;
  // 0x80..0xC1 (a continuation, or the overlong leads C0 and C1) and
  // 0xF5..0xFF begin no sequence.
  return 0;
}

// The byte length of the sequence a lead byte begins, in a string already
// known to be well formed.
inline std::size_t knownSequenceLength(uint8_t lead) {
  return lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
}

// One validating pass over the whole string.
inline TextFacts classify(std::string_view text, metering::ScanTally* ingress = nullptr) {
  metering::ScanTally tally;
  auto* scan = ingress ? ingress : metering::Meter::current() ? &tally : nullptr;
  bool ascii = true;
  bool halves = false;
  bool afterHigh = false;
  int64_t count = 0;
  int64_t pairs = 0;
  std::size_t at = 0;
  while (at < text.size()) {
    if (static_cast<uint8_t>(text[at]) < 0x80) {
      if (scan) scan->examine();
      ++at;
      ++count;
      afterHigh = false;
      continue;
    }
    ascii = false;
    auto length = sequenceLength(text, at, scan);
    bool high = false;
    if (length == 0) {
      const bool half = static_cast<uint8_t>(text[at]) == 0xED && text.size() - at >= 3 &&
                        static_cast<uint8_t>(text[at + 1]) >= 0xA0 && isContinuation(static_cast<uint8_t>(text[at + 1])) &&
                        isContinuation(static_cast<uint8_t>(text[at + 2]));
      high = half && static_cast<uint8_t>(text[at + 1]) <= 0xAF;
      if (!half || (afterHigh && !high))
        return {TextShape::IllFormed, 0, -1};
      halves = true;
      length = 3;
    }
    afterHigh = high;
    pairs += length == 4;
    at += length;
    ++count;
  }
  // A string's byte length fits an i32 (the handlers check), so its counts do.
  return {ascii ? TextShape::Ascii : halves ? TextShape::WithHalves : TextShape::WellFormed, static_cast<int32_t>(count),
          static_cast<int32_t>(count + pairs)};
}

inline bool isBoundary(std::string_view text, std::size_t offset) {
  return offset == 0 || offset == text.size() ||
         (offset < text.size() && !isContinuation(static_cast<uint8_t>(text[offset])));
}

// @string_code_points(s, fromByte, toByte): the number of well-formed
// sequences that make up the bytes [fromByte, toByte) (INTRINSIC-STRING-015).
// `walked`, when given, receives the bytes the call reads past its checks,
// which is what it is charged for: none for an ASCII string
// or a well-formed string's whole range, the range otherwise.
inline Outcome codePoints(std::string_view text, TextFacts facts, int32_t fromByte, int32_t toByte,
                          std::size_t* walked = nullptr) {
  const auto size = static_cast<int64_t>(text.size());
  if (fromByte < 0 || toByte < 0 || fromByte > size || toByte > size)
    return Outcome::failure(kOutsideTheString);
  if (fromByte > toByte)
    return Outcome::failure(kReversedRange);
  const auto from = static_cast<std::size_t>(fromByte);
  const auto to = static_cast<std::size_t>(toByte);
  if (!isBoundary(text, from) || !isBoundary(text, to))
    return Outcome::failure(kNotABoundary);
  switch (facts.shape) {
    case TextShape::Ascii:
      return Outcome::success(toByte - fromByte);
    case TextShape::WellFormed: {
      if (from == 0 && to == text.size())
        return Outcome::success(facts.codePoints);
      // Between two boundaries of a well-formed string, every byte that is
      // not a continuation begins one sequence.
      PreparationWork::debit(to - from);
      if (walked)
        *walked = to - from;
      int32_t count = 0;
      for (auto at = from; at < to; ++at)
        if (!isContinuation(static_cast<uint8_t>(text[at])))
          ++count;
      metering::copyBytes(to - from);
      return Outcome::success(count);
    }
    case TextShape::Unknown:
    case TextShape::IllFormed:
    case TextShape::WithHalves:
      break;
  }
  int32_t count = 0;
  auto at = from;
  PreparationWork::debit(to - from);
  if (walked)
    *walked = to - from;
  metering::ScanTally scan;
  while (at < to) {
    const auto length = sequenceLength(text, at, &scan);
    // A sequence that would end beyond `to` cannot occur, since `to` is a
    // boundary; refusing it as well keeps the walk inside the range.
    if (length == 0 || length > to - at)
      return Outcome::failure(kIllFormed);
    at += length;
    ++count;
  }
  return Outcome::success(count);
}

// @string_advance(s, fromByte, count): the byte offset after `count`
// well-formed sequences from fromByte, or the byte length when the string
// ends first (INTRINSIC-STRING-016).
// `walked`, when given, receives the bytes the call steps over: none for an
// ASCII string, whose offsets are its positions.
inline Outcome advance(std::string_view text, TextFacts facts, int32_t fromByte, int32_t count,
                       std::size_t* walked = nullptr) {
  const auto size = static_cast<int64_t>(text.size());
  if (fromByte < 0 || fromByte > size)
    return Outcome::failure(kOutsideTheString);
  if (count < 0)
    return Outcome::failure(kNegativeCount);
  const auto from = static_cast<std::size_t>(fromByte);
  if (!isBoundary(text, from))
    return Outcome::failure(kNotABoundary);
  if (count == 0)
    return Outcome::success(fromByte);
  switch (facts.shape) {
    case TextShape::Ascii: {
      const auto end = static_cast<int64_t>(fromByte) + count;
      return Outcome::success(static_cast<int32_t>(end < size ? end : size));
    }
    case TextShape::WellFormed: {
      auto at = from;
      auto remaining = count;
      while (remaining > 0 && at < text.size()) {
        const auto length = knownSequenceLength(static_cast<uint8_t>(text[at]));
        PreparationWork::debit(length);
        at += length;
        --remaining;
      }
      metering::copyBytes(at - from);
      if (walked)
        *walked = at - from;
      return Outcome::success(static_cast<int32_t>(at));
    }
    case TextShape::Unknown:
    case TextShape::IllFormed:
    case TextShape::WithHalves:
      break;
  }
  auto at = from;
  auto remaining = count;
  metering::ScanTally scan;
  while (remaining > 0 && at < text.size()) {
    const auto length = sequenceLength(text, at, &scan);
    PreparationWork::debit(length == 0 ? 1 : length);
    if (length == 0) {
      if (walked)
        *walked = at - from + 1;
      return Outcome::failure(kIllFormed);
    }
    at += length;
    --remaining;
  }
  if (walked)
    *walked = at - from;
  return Outcome::success(static_cast<int32_t>(at));
}

// The least i >= from at which needle's bytes occur in text, or npos, in time
// linear in text.size() + needle.size() and constant space, whatever the
// bytes (INTRINSIC-007(2)). This is Crochemore and
// Perrin's two-way algorithm ("Two-way string-matching", J. ACM 38(3),
// 1991), in the form glibc's str-two-way.h and musl's memmem use, without
// their skip tables.
// std::string_view::find compares the needle at every offset, so a needle of
// m bytes over n bytes of text costs n * m in the worst case (a run of 'a'
// searched for a run of 'a' ended by 'b'), and one intrinsic call counts as
// one instruction. The answer is the least match, so it is the same on every
// host and for every algorithm; only the work differs. needle is not empty.
inline std::size_t findBytes(std::string_view text, std::string_view needle, std::size_t from) {
  constexpr auto npos = std::string_view::npos;
  const auto length = needle.size();
  if (length == 0 || from > text.size() || length > text.size() - from)
    return npos;
  PreparationWork::debit(metering::blocks(text.size() - from + uint64_t{length}));
  const auto n = [&](std::size_t index) { return static_cast<uint8_t>(needle[index]); };
  metering::ScanTally scan;
  const auto matches = [&](std::size_t needleIndex, std::size_t textIndex) {
    scan.examine();
    return n(needleIndex) == static_cast<uint8_t>(text[textIndex]);
  };

  // The critical factorization: the later of the maximal suffixes under the
  // byte order and under its reverse, with the period of that suffix. An
  // index of SIZE_MAX means "before the first byte"; the unsigned arithmetic
  // wraps as the standard defines.
  const auto maximalSuffix = [&](bool reversed, std::size_t& period) {
    auto suffix = static_cast<std::size_t>(-1);
    std::size_t j = 0;
    std::size_t k = 1;
    period = 1;
    while (j + k < length) {
      scan.examine();
      const auto a = n(j + k);
      const auto b = n(suffix + k);
      if (reversed ? b < a : a < b) {
        j += k;
        k = 1;
        period = j - suffix;
      } else if (a == b) {
        if (k != period) {
          ++k;
        } else {
          j += period;
          k = 1;
        }
      } else {
        suffix = j++;
        k = period = 1;
      }
    }
    return suffix;
  };
  std::size_t forwardPeriod = 1;
  std::size_t reversePeriod = 1;
  const auto forward = maximalSuffix(false, forwardPeriod);
  const auto reverse = maximalSuffix(true, reversePeriod);
  // `critical` is the first byte of the right half.
  std::size_t critical = reverse + 1;
  std::size_t period = reversePeriod;
  if (reverse + 1 < forward + 1) {
    critical = forward + 1;
    period = forwardPeriod;
  }

  std::size_t at = from;
  const auto samePrefix = [&] {
    const auto other = needle.substr(period, critical);
    if (other.size() != critical)
      return false;
    for (std::size_t index = 0; index < critical; ++index) {
      scan.examine();
      if (needle[index] != other[index])
        return false;
    }
    return true;
  };
  if (samePrefix()) {
    // The needle is periodic: after a whole match is refused by its left
    // half, a shift by one period keeps `memory` bytes of its prefix matched,
    // and they are not compared again.
    std::size_t memory = 0;
    while (length <= text.size() - at) {
      std::size_t i = critical > memory ? critical : memory;
      while (i < length && matches(i, at + i))
        ++i;
      if (i < length) {
        at += i - critical + 1;
        memory = 0;
        continue;
      }
      i = critical;
      while (i > memory && matches(i - 1, at + i - 1))
        --i;
      if (i <= memory)
        return at;
      at += period;
      memory = length - period;
    }
    return npos;
  }
  // Not periodic: a mismatch in the left half shifts past the longer half.
  const auto shift = (critical > length - critical ? critical : length - critical) + 1;
  while (length <= text.size() - at) {
    std::size_t i = critical;
    while (i < length && matches(i, at + i))
      ++i;
    if (i < length) {
      at += i - critical + 1;
      continue;
    }
    i = critical;
    while (i > 0 && matches(i - 1, at + i - 1))
      --i;
    if (i == 0)
      return at;
    at += shift;
  }
  return npos;
}

// @string_index_of(s, needle, fromByte): the least i >= fromByte at which
// needle's bytes occur in s, or -1 (INTRINSIC-STRING-017). A byte search: it checks no
// well-formedness, and its work is linear in the two lengths (findBytes).
inline Outcome indexOf(std::string_view text, std::string_view needle, int32_t fromByte) {
  const auto size = static_cast<int64_t>(text.size());
  if (fromByte < 0 || fromByte > size)
    return Outcome::failure(kOutsideTheString);
  const auto from = static_cast<std::size_t>(fromByte);
  if (needle.empty())
    return Outcome::success(fromByte);
  if (needle.size() > text.size() - from)
    return Outcome::success(-1);
  const auto found = findBytes(text, needle, from);
  return Outcome::success(found == std::string_view::npos ? -1 : static_cast<int32_t>(found));
}

// @string_cut(s, fromByte, toByte): whether the bytes [fromByte, toByte) may
// be cut out as a string of their own, and if so how many bytes that is
// (INTRINSIC-STRING-018). Both offsets must be inside the string, in order, and
// code-point boundaries, so a piece of well-formed text is itself well formed.
// The bytes between are not validated: that is the code-point intrinsics' job.
inline Outcome cut(std::string_view text, int32_t fromByte, int32_t toByte) {
  const auto size = static_cast<int64_t>(text.size());
  if (fromByte < 0 || toByte < 0 || fromByte > size || toByte > size)
    return Outcome::failure(kOutsideTheString);
  if (fromByte > toByte)
    return Outcome::failure(kReversedRange);
  if (!isBoundary(text, static_cast<std::size_t>(fromByte)) ||
      !isBoundary(text, static_cast<std::size_t>(toByte)))
    return Outcome::failure(kNotABoundary);
  return Outcome::success(toByte - fromByte);
}

} // namespace caldril::vm::utf8
