// The floating-point from_chars fallback (parse_float.h) only runs where the
// standard library has no such overload, which today means the WebAssembly
// build. Nothing in that build is covered by this suite, so the fallback is
// held here to the native std::from_chars instead: every case runs both and
// requires the same answer.

#include <charconv>
#include <cmath>
// CAPTURE streams the case it is given, and a string_view's inserter is only
// declared where basic_ostream is complete.
#include <ostream>
#include <string_view>
#include <system_error>

#include "doctest.h"
#include "runtime/vm/intrinsics/parse_float.h"

namespace {

using caldril::vm::intrinsics::detail::parseFloatFallback;

// The strings that decide the grammar and the range edges. INTRINSIC-STRING-007(6) and
// (7) name the forms that must parse and the ones that must not.
constexpr std::string_view kCases[] = {
    // Ordinary numbers.
    "0", "-0", "0.5", "-0.5", "2.5e10", "1.25E-3", ".5", "5.", "-.5",
    "3.14159265358979", "1e20", "1E+20", "123456789",
    // Rejected forms: a leading sign or space, a radix prefix, empty text.
    "", "+1.0", " 1.0", "\t1", "-", ".", "-.", "e5", "0x1p3", "0X10",
    // Partial matches: the number stops before the rest of the text.
    "12abc", "1.0e", "1e+", "1e-", "1.5.5", "1 2", "0.5x",
    // Non-finite spellings.
    "inf", "-inf", "INF", "Inf", "infinity", "-INFINITY", "infin",
    "nan", "NaN", "-nan", "nan(1)", "nan(abc_1)", "nan(", "nan()",
    // Overflow and underflow against both widths.
    "1e400", "-1e400", "1e-400", "1e309", "1e-309", "5e-324", "1e-323",
    "1e39", "-1e39", "1e-46", "3.4e38", "3.5e38", "1.4e-45",
    // Zero is not an underflow, however it is spelled.
    "0e-400", "0.0000e-999", "-0e400",
};

template <typename T>
void agreesWithStandardLibrary(std::string_view text) {
  const char* const first = text.data();
  const char* const last = first + text.size();

  T expectedValue{};
  const auto expected = std::from_chars(first, last, expectedValue);
  T actualValue{};
  const auto actual = parseFloatFallback(first, last, actualValue);

  CAPTURE(text);
  CHECK(actual.ec == expected.ec);
  CHECK(actual.ptr - first == expected.ptr - first);
  if (expected.ec == std::errc()) {
    if (std::isnan(expectedValue))
      CHECK(std::isnan(actualValue));
    else
      CHECK(actualValue == expectedValue);
  }
}

} // namespace

TEST_CASE("the float fallback answers as std::from_chars does") {
  for (const auto text : kCases)
    agreesWithStandardLibrary<float>(text);
}

TEST_CASE("the double fallback answers as std::from_chars does") {
  for (const auto text : kCases)
    agreesWithStandardLibrary<double>(text);
}

// spec: INTRINSIC-STRING-007(7), INTRINSIC-STRING-007(8)
TEST_CASE("the fallback separates an out-of-range number from an invalid one") {
  double value = 0;
  CHECK(parseFloatFallback("1e400", "1e400" + 5, value).ec ==
        std::errc::result_out_of_range);
  CHECK(parseFloatFallback("1e-400", "1e-400" + 6, value).ec ==
        std::errc::result_out_of_range);
  CHECK(parseFloatFallback("", "", value).ec == std::errc::invalid_argument);
  CHECK(parseFloatFallback("+1.0", "+1.0" + 4, value).ec ==
        std::errc::invalid_argument);
  CHECK(parseFloatFallback(" 1.0", " 1.0" + 4, value).ec ==
        std::errc::invalid_argument);
}
