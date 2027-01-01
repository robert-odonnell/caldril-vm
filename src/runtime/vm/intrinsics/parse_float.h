#pragma once

#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <string>
#include <system_error>
#include <type_traits>

namespace caldril::vm::intrinsics {

namespace detail {

// The floating-point half of std::from_chars, for the standard libraries that
// do not have it. libc++ still declares those overloads deleted, so the
// WebAssembly build would otherwise lose
// @string_parse_f64_or_nan (INTRINSIC-STRING-007).
//
// This reproduces chars_format::general, which is what the intrinsics ask for:
//
//   [-] ( digit+ [ . digit* ] | . digit+ ) [ (e|E) [+|-] digit+ ]
//   [-] ( inf | infinity | nan | nan(alnum*) )          case-insensitive
//
// A leading '+', leading whitespace, and a hexadecimal prefix are all rejected
// by not being in that grammar, which is what INTRINSIC-STRING-007(7) requires. An
// incomplete exponent is not an error: the longest valid prefix wins, and the
// caller decides what unconsumed input means.
//
// `parseFloatFallback` is compiled on every platform, not only where it is
// used, so `ParseFloatFallbackTests` can hold it to what the native
// std::from_chars does.

inline bool isDigit(char value) {
  return value >= '0' && value <= '9';
}

inline char lower(char value) {
  return static_cast<char>(
      std::tolower(static_cast<unsigned char>(value)));
}

// Advances `cursor` past `word` when the text matches it, ignoring case.
inline bool consumeWord(const char*& cursor, const char* last, const char* word) {
  const char* probe = cursor;
  for (const char* letter = word; *letter != '\0'; ++letter, ++probe) {
    if (probe == last || lower(*probe) != *letter)
      return false;
  }
  cursor = probe;
  return true;
}

// The longest prefix of [first, last) that is a general-format number, or
// `first` when the text does not start with one.
inline const char* scanNumber(const char* first, const char* last) {
  const char* cursor = first;
  if (cursor != last && *cursor == '-')
    ++cursor;

  if (consumeWord(cursor, last, "inf")) {
    // "infinity" extends "inf"; anything else leaves the shorter match.
    const char* afterInf = cursor;
    if (!consumeWord(cursor, last, "inity"))
      cursor = afterInf;
    return cursor;
  }

  if (consumeWord(cursor, last, "nan")) {
    // A NaN may carry an implementation-defined payload in parentheses.
    const char* afterNan = cursor;
    if (cursor != last && *cursor == '(') {
      const char* probe = cursor + 1;
      while (probe != last && (std::isalnum(static_cast<unsigned char>(*probe)) != 0 ||
                               *probe == '_')) {
        ++probe;
      }
      if (probe != last && *probe == ')')
        cursor = probe + 1;
      else
        cursor = afterNan;
    }
    return cursor;
  }

  const char* const mantissa = cursor;
  while (cursor != last && isDigit(*cursor))
    ++cursor;
  const bool hasIntegerDigits = cursor != mantissa;
  bool hasFractionDigits = false;
  if (cursor != last && *cursor == '.') {
    ++cursor;
    const char* const fraction = cursor;
    while (cursor != last && isDigit(*cursor))
      ++cursor;
    hasFractionDigits = cursor != fraction;
  }
  if (!hasIntegerDigits && !hasFractionDigits)
    return first;

  // An exponent counts only when it has at least one digit. "1e+" is the
  // number 1 followed by unconsumed text, not a malformed number.
  const char* const afterMantissa = cursor;
  if (cursor != last && (*cursor == 'e' || *cursor == 'E')) {
    const char* probe = cursor + 1;
    if (probe != last && (*probe == '+' || *probe == '-'))
      ++probe;
    if (probe != last && isDigit(*probe)) {
      while (probe != last && isDigit(*probe))
        ++probe;
      cursor = probe;
    } else {
      cursor = afterMantissa;
    }
  }
  return cursor;
}

// True when the matched text carries a significant digit, which is what
// separates a genuine underflow from a number that is simply zero.
inline bool hasNonZeroDigit(const char* first, const char* last) {
  for (const char* cursor = first; cursor != last; ++cursor) {
    if (*cursor == 'e' || *cursor == 'E')
      return false;
    if (*cursor >= '1' && *cursor <= '9')
      return true;
  }
  return false;
}

inline bool isInfinityText(const char* first, const char* last) {
  const char* cursor = first;
  if (cursor != last && *cursor == '-')
    ++cursor;
  return consumeWord(cursor, last, "inf");
}

template <typename T>
inline std::from_chars_result parseFloatFallback(
    const char* first, const char* last, T& value) {
  static_assert(
      std::is_same_v<T, float> || std::is_same_v<T, double>,
      "Only the float and double parses have a fallback.");

  const char* const matchEnd = scanNumber(first, last);
  if (matchEnd == first)
    return {first, std::errc::invalid_argument};

  // strtod needs a terminator, and the matched text is exactly the grammar it
  // reads, so it consumes all of the copy and no more.
  const std::string text(first, static_cast<std::size_t>(matchEnd - first));
  T parsed{};
  if constexpr (std::is_same_v<T, float>)
    parsed = std::strtof(text.c_str(), nullptr);
  else
    parsed = std::strtod(text.c_str(), nullptr);

  // errno is not consulted: whether a subnormal result sets ERANGE is left to
  // the C library, and the native std::from_chars accepts every subnormal it
  // can represent. The result itself says what happened. An infinity that the
  // text did not spell overflowed, and a zero that the text did not spell
  // underflowed.
  if (std::isinf(parsed) && !isInfinityText(first, matchEnd)) {
    value = parsed;
    return {matchEnd, std::errc::result_out_of_range};
  }
  if (parsed == T{} && hasNonZeroDigit(first, matchEnd)) {
    value = parsed;
    return {matchEnd, std::errc::result_out_of_range};
  }

  value = parsed;
  return {matchEnd, std::errc()};
}

} // namespace detail

// std::from_chars for a float or a double, through the standard library where
// it has one.
template <typename T>
inline std::from_chars_result parseFloat(const char* first, const char* last, T& value) {
#if defined(__cpp_lib_to_chars)
  return std::from_chars(first, last, value);
#else
  return detail::parseFloatFallback(first, last, value);
#endif
}

} // namespace caldril::vm::intrinsics
