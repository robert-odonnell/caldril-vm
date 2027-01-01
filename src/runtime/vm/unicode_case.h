#pragma once

#include "unicode_case.generated.h"
#include "utf8_text.h"
#include "vm_traps.h"
#include <array>
#include <span>
#include <string>

namespace caldril::vm::unicode {

// Each triple maps an inclusive range by a constant displacement.
inline int32_t lookup(std::span<const int32_t> ranges, int32_t cp, int32_t missing = -1) {
  std::size_t lo = 0, hi = ranges.size() / 3;
  while (lo < hi) {
    const auto mid = (lo + hi) / 2;
    const auto i = mid * 3;
    if (cp < ranges[i]) hi = mid;
    else if (cp > ranges[i + 1]) lo = mid + 1;
    else return ranges[i + 2] + cp - ranges[i];
  }
  return missing;
}

// INTRINSIC-012(2). A simple fold is idempotent. Test the canonical
// member and its at most three other spellings, even for a huge range.
inline bool foldedRange(int32_t cp, int32_t first, int32_t last) {
  const auto key = lookup(Fold, cp, cp);
  if (first == last) return key == lookup(Fold, first, first);
  auto inside = [&](int32_t c) { return first <= c && c <= last; };
  return inside(key) || inside(lookup(Reverse0, key)) ||
         inside(lookup(Reverse1, key)) || inside(lookup(Reverse2, key));
}

// INTRINSIC-014(3). The spellings that count as one with the flag i, in ECMAScript: by simple case folding with the flag u, and by the
// uppercase of one unit without it.
inline std::array<int32_t, 4> spellings(int32_t cp, bool byUnit) {
  const std::span<const int32_t> fold = byUnit ? std::span<const int32_t>(UnitFold) : Fold;
  const std::span<const int32_t> reverse[] = {byUnit ? std::span<const int32_t>(UnitReverse0) : Reverse0,
                                              byUnit ? std::span<const int32_t>(UnitReverse1) : Reverse1,
                                              byUnit ? std::span<const int32_t>(UnitReverse2) : Reverse2};
  const auto key = lookup(fold, cp, cp);
  std::array<int32_t, 4> out{key, -1, -1, -1};
  for (std::size_t rank = 0; rank < 3; ++rank)
    out[rank + 1] = lookup(reverse[rank], key);
  return out;
}

// INTRINSIC-STRING-020. Size before reserving scratch. Both passes walk the original
// scalars once. A provisional final sigma can be corrected in place since
// U+03C2 and U+03C3 have the same UTF-8 width and differ only in the last byte.
inline uint64_t convert(std::string_view text, bool upper, bool ascii, std::string* out) {
  PreparationWork::debit(text.size());
  metering::copyBytes(text.size());
  if (ascii) {
    if (out) {
      const char first = upper ? 'a' : 'A';
      for (char c : text)
        out->push_back(c >= first && c <= first + 25 ? static_cast<char>(c ^ 32) : c);
    }
    return text.size();
  }

  uint64_t size = 0;
  auto emit = [&](int32_t cp) {
    const int width = cp < 128 ? 1 : cp < 2048 ? 2 : cp < 65536 ? 3 : 4;
    size += width;
    if (!out) return;
    const int lead[] = {0, 0, 0xc0, 0xe0, 0xf0};
    out->push_back(static_cast<char>(lead[width] | (cp >> (6 * (width - 1)))));
    for (int shift = 6 * (width - 2); shift >= 0; shift -= 6)
      out->push_back(static_cast<char>(0x80 | ((cp >> shift) & 63)));
  };
  bool precedingCased = false;
  std::size_t pending = 0;
  for (std::size_t at = 0; at < text.size();) {
    const auto width = utf8::sequenceLength(text, at);
    if (!width) throw TrapException(0, TrapCode::InvalidString, utf8::kIllFormed);
    int32_t cp = static_cast<uint8_t>(text[at++]);
    if (width > 1) cp &= 0x7f >> width;
    for (std::size_t i = 1; i < width; ++i) cp = (cp << 6) | (text[at++] & 63);

    // spec: INTRINSIC-STRING-020(2). Skip the entire ignorable run
    // on either side of sigma, even characters that are also cased.
    if (!upper && lookup(CaseIgnorable, cp) < 0) {
      const bool cased = lookup(Cased, cp) >= 0;
      if (pending && cased) (*out)[pending] = static_cast<char>(0x83);
      pending = 0;
      const bool sigma = cp == 0x3a3 && precedingCased;
      precedingCased = cased;
      if (sigma) {
        emit(0x3c2);
        if (out) pending = out->size() - 1;
        continue;
      }
    }
    const int32_t index = upper ? lookup(UpperFull, cp) : lookup(LowerFull, cp);
    if (index < 0) {
      emit(upper ? lookup(Upper, cp, cp) : lookup(Lower, cp, cp));
    } else {
      const auto* expansion = (upper ? UpperText : LowerText) + index;
      emit(expansion[0]);
      emit(expansion[1]);
      if (expansion[2]) emit(expansion[2]);
    }
  }
  return size;
}
} // namespace caldril::vm::unicode
