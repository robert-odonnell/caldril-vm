#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <string>

namespace caldril::vm {

// ECMAScript Number::toString, radix 10. Scientific shortest-round-trip
// conversion chooses the significant digits; source notation places the point
// at the -6/21 thresholds without rounding or expanding the binary integer.
inline std::string formatSourceNumber(double value) {
  if (std::isnan(value)) return "NaN";
  if (value == 0) return "0";
  if (std::isinf(value)) return value < 0 ? "-Infinity" : "Infinity";
  const bool negative = value < 0;
  char buffer[64];
  const auto converted = std::to_chars(buffer, buffer + sizeof(buffer),
      negative ? -value : value, std::chars_format::scientific);
  if (converted.ec != std::errc{}) return {};
  const auto exponentAt = std::find(buffer, converted.ptr, 'e');
  if (exponentAt == converted.ptr) return {};
  auto exponentStart = exponentAt + 1;
  if (*exponentStart == '+') ++exponentStart;
  int exponent = 0;
  const auto parsed = std::from_chars(exponentStart, converted.ptr, exponent);
  if (parsed.ec != std::errc{} || parsed.ptr != converted.ptr) return {};
  std::string digits;
  for (auto at = buffer; at != exponentAt; ++at)
    if (*at != '.') digits.push_back(*at);
  const auto point = exponent + 1;
  std::string result = negative ? "-" : "";
  if (point > 0 && point <= 21) {
    if (static_cast<std::size_t>(point) >= digits.size()) {
      result += digits;
      result.append(static_cast<std::size_t>(point) - digits.size(), '0');
    } else {
      result.append(digits, 0, static_cast<std::size_t>(point));
      result.push_back('.');
      result.append(digits, static_cast<std::size_t>(point));
    }
  } else if (point <= 0 && point > -6) {
    result += "0.";
    result.append(static_cast<std::size_t>(-point), '0');
    result += digits;
  } else {
    result.push_back(digits[0]);
    if (digits.size() > 1) {
      result.push_back('.');
      result.append(digits, 1);
    }
    result.push_back('e');
    if (exponent >= 0) result.push_back('+');
    result += std::to_string(exponent);
  }
  return result;
}

} // namespace caldril::vm
