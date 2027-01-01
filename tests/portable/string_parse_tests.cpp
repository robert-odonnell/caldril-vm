// @string_parse_f64_or_nan, the method String.parse_f64_or_nan()
// (INTRINSIC-STRING-019), table driven. The suite
// runs in the native build and, under Node, in the WebAssembly build
// (eng/build-wasm.sh --test), where the parse is the fallback of parse_float.h
// rather than the standard library's, so passing in both shows the two
// machines give every case the same bits.

#include <bit>
#include <cstdint>
#include <string>

#include "doctest.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace {

using namespace caldril::vm;

constexpr std::uint64_t kQuietNaN = 0x7FF8000000000000ull;

// Runs @string_parse_f64_or_nan(r1 = text) on the interpreter and returns the
// whole result cell.
VmExecResult run(const std::string& text) {
  BytecodeBuilder code;
  code.emitStringConst(1, 1);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::StringParseF64OrNan), 1);
  code.emitRet(0);
  auto fn = test::buildFunction("parse_f64_or_nan", 2, 0, code);
  fn.regTypes = {VmValueType::F64, VmValueType::String};
  auto module = test::buildModule({fn}, 0);
  module.stringPool = {"test", text};
  return exec(module, 0);
}

void gives(const std::string& text, double expected) {
  const auto result = run(text);
  INFO("parse_f64_or_nan(\"", text, "\") ", result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(static_cast<std::uint64_t>(result.returnCell) == std::bit_cast<std::uint64_t>(expected));
}

void givesNaN(const std::string& text) {
  const auto result = run(text);
  INFO("parse_f64_or_nan(\"", text, "\") ", result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(static_cast<std::uint64_t>(result.returnCell) == kQuietNaN);
}

} // namespace

// spec: INTRINSIC-STRING-019(1)
TEST_CASE("parse_f64_or_nan gives the value @string_parse_f64 gives") {
  gives("0", 0.0);
  gives("-0", -0.0);
  gives("1", 1.0);
  gives("-1.5", -1.5);
  gives(".5", 0.5);
  gives("5.", 5.0);
  gives("2.5e10", 2.5e10);
  gives("1.25E-3", 1.25e-3);
  gives("1E+20", 1e20);
  gives("0.1", 0.1);
  gives("0.30000000000000004", 0.30000000000000004);
  // Rounded to nearest, ties to even: 2^53 + 1 is not a binary64 value.
  gives("9007199254740993", 9007199254740992.0);
  gives("9007199254740995", 9007199254740996.0);
  // The ends of the range, and subnormal values.
  gives("1.7976931348623157e308", 1.7976931348623157e308);
  gives("2.2250738585072014e-308", 2.2250738585072014e-308);
  gives("5e-324", 5e-324);
  gives("1e-323", 1e-323);
  // A zero is a value however large its exponent.
  gives("0e400", 0.0);
  gives("-0.000e-999", -0.0);
  // The parse's words for the infinities.
  gives("inf", std::bit_cast<double>(std::uint64_t{0x7FF0000000000000ull}));
  gives("-Infinity", std::bit_cast<double>(std::uint64_t{0xFFF0000000000000ull}));
}

// spec: INTRINSIC-STRING-019(2)
TEST_CASE("parse_f64_or_nan gives the one quiet NaN where the parse fails, and for the text nan") {
  SUBCASE("text that is not a number") {
    for (const auto* text : {"", " ", "+1", " 1", "1 ", "1x", "0x10", "1e", "1e+", "1.5.5", "-", ".", "e5", "Infinityx", "1_000"})
      givesNaN(text);
  }
  SUBCASE("a number outside the f64 range, either way") {
    for (const auto* text : {"1e309", "-1e309", "1.7976931348623159e308", "1e400", "1e-400", "-1e-400", "2e-324"})
      givesNaN(text);
  }
  SUBCASE("the parse's own NaN, whatever its sign or payload") {
    for (const auto* text : {"nan", "NaN", "-nan", "nan(1)"})
      givesNaN(text);
  }
}

// spec: INTRINSIC-STRING-019(3)
TEST_CASE("parse_f64_or_nan traps for a null string handle as every string intrinsic does") {
  BytecodeBuilder code;
  code.emitI32Const(1, 0);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::StringParseF64OrNan), 1);
  code.emitRet(0);
  auto fn = test::buildFunction("null_text", 2, 0, code);
  const auto result = exec(fn);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::NullDeref);
}
