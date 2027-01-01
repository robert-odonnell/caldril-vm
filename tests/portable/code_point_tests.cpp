// The code-point string intrinsics (INTRINSIC-STRING-014 to
// INTRINSIC-STRING-017), table driven. The suite runs in the native build and, under
// Node, in the WebAssembly build (eng/build-wasm.sh --test), so passing in
// both shows the two machines answer every case alike.
//
// Each case is answered three ways: by utf8_text.h with the string's true
// shape (the warm cache), with the shape unknown (the cold, validating walk),
// and by the interpreter through CALL_INTRINSIC. They must agree, so the
// cache cannot change a result.

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "doctest.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/utf8_text.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace caldril::vm {
struct NativeStringTextTestAccess {
  static utf8::TextFacts facts(const GcMemoryManager& heap, uint32_t token) {
    const auto& slot = heap.stringHeap.at(refSlotIndex(token));
    return {slot.textShape, slot.codePoints};
  }
};
} // namespace caldril::vm

namespace {

using namespace caldril::vm;
namespace utf8 = caldril::vm::utf8;

// An expected answer: a value, or a trap (InvalidString).
struct Expect {
  bool traps;
  int32_t value;
};
constexpr Expect value(int32_t v) { return {false, v}; }
constexpr Expect traps() { return {true, 0}; }

// Runs @id(r1 = text, r2, r3) on the interpreter. r2 is the needle for
// @string_index_of and an i32 otherwise.
VmExecResult run(IntrinsicId id, const std::string& text, int32_t second, const std::string& needle, int32_t third) {
  BytecodeBuilder code;
  code.emitStringConst(1, 1);
  if (id == IntrinsicId::StringIndexOf)
    code.emitStringConst(2, 2);
  else
    code.emitI32Const(2, second);
  code.emitI32Const(3, third);
  code.emitIntrinsic(static_cast<uint16_t>(id), 3);
  code.emitRet(0);
  auto fn = test::buildFunction("code_points", 4, 0, code);
  auto module = test::buildModule({fn}, 0);
  module.stringPool = {"test", text, needle};
  return exec(module, 0);
}

void checkInterpreter(IntrinsicId id, const std::string& text, int32_t second, const std::string& needle,
                      int32_t third, Expect expected) {
  const auto result = run(id, text, second, needle, third);
  INFO(result.trapMsg);
  CHECK(result.trapped == expected.traps);
  if (expected.traps)
    CHECK(result.code == TrapCode::InvalidString);
  else
    CHECK(result.value == expected.value);
}

void checkOutcome(const utf8::Outcome& outcome, Expect expected) {
  CHECK(outcome.ok == !expected.traps);
  if (!expected.traps)
    CHECK(outcome.value == expected.value);
}

void codePointsCase(const std::string& text, int32_t from, int32_t to, Expect expected) {
  INFO("code_points(", text.size(), " bytes, ", from, ", ", to, ")");
  checkOutcome(utf8::codePoints(text, utf8::classify(text), from, to), expected);
  checkOutcome(utf8::codePoints(text, {}, from, to), expected);
  checkInterpreter(IntrinsicId::StringCodePoints, text, from, "", to, expected);
}

void advanceCase(const std::string& text, int32_t from, int32_t count, Expect expected) {
  INFO("advance(", text.size(), " bytes, ", from, ", ", count, ")");
  checkOutcome(utf8::advance(text, utf8::classify(text), from, count), expected);
  checkOutcome(utf8::advance(text, {}, from, count), expected);
  checkInterpreter(IntrinsicId::StringAdvance, text, from, "", count, expected);
}

// P-9. Expected bytes from Unicode 17.0.0 UnicodeData and SpecialCasing.
// spec: INTRINSIC-STRING-020(1), INTRINSIC-STRING-020(2), INTRINSIC-STRING-020(3)
TEST_CASE("Unicode default case conversion on the interpreter") {
  auto convert = [](IntrinsicId id, const std::string& input, const std::string& expected) {
    BytecodeBuilder code;
    code.emitStringConst(1, 1);
    code.emitIntrinsic(static_cast<uint16_t>(id), 1);
    code.emitMov(1, 0);
    code.emitStringConst(2, 2);
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::StringCompare), 2);
    code.emitRet(0);
    auto module = test::buildModule({test::buildFunction("case", 3, 0, code)}, 0);
    module.stringPool = {"app", input, expected};
    return exec(module, 0);
  };
  struct Example { const char *input, *upper, *lower; };
  const Example cases[] = {
    {"", "", ""}, {"Test", "TEST", "test"}, {"中😀12", "中😀12", "中😀12"},
    {"café ßŉﬀﬁﬃ", "CAFÉ SSʼNFFFIFFI", "café ßŉﬀﬁﬃ"},
    {"ΟΔΟΣ ΣΑΣ", "ΟΔΟΣ ΣΑΣ", "οδος σας"}, {"Σ", "Σ", "σ"},
    {"ÁΣ́ AΣ́B AΣΣ", "ÁΣ́ AΣ́B AΣΣ", "áς́ aσ́b aσς"},
    // U+02B0 and U+0345 are both cased and ignorable.
    {"1ʰΣ AΣʰ", "1ʰΣ AΣʰ", "1ʰσ aςʰ"},
    {"AʰʰΣ AΣʰʰB", "AʰʰΣ AΣʰʰB", "aʰʰς aσʰʰb"},
    {"\u0345Σ AΣ\u0345", "ΙΣ AΣΙ", "\u0345σ aς\u0345"},
    {"İı", "İI", "i̇ı"}, {"Ꭰꭰ Აა 𐐀𐐨", "ᎠᎠ ᲐᲐ 𐐀𐐀", "ꭰꭰ აა 𐐨𐐨"},
  };
  for (auto id : {IntrinsicId::StringToUpperCase, IntrinsicId::StringToLowerCase}) {
    for (auto row : cases) {
      INFO(row.input);
      const auto result = convert(id, row.input, id == IntrinsicId::StringToUpperCase ? row.upper : row.lower);
      INFO(result.trapMsg);
      CHECK_FALSE(result.trapped);
      CHECK(result.value == 0);
    }
    const auto invalid = convert(id, "\xff", "");
    CHECK(invalid.trapped);
    CHECK(invalid.code == TrapCode::InvalidString);
  }
}

// Runs @string_cut(r1 = text, r2 = from, r3 = to), then compares the piece
// with `piece` (@string_compare): 0 when the cut gave exactly those bytes.
VmExecResult runCut(const std::string& text, int32_t from, int32_t to, const std::string& piece) {
  BytecodeBuilder code;
  code.emitStringConst(1, 1);
  code.emitI32Const(2, from);
  code.emitI32Const(3, to);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::StringCut), 3);
  code.emitMov(1, 0);
  code.emitStringConst(2, 2);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::StringCompare), 2);
  code.emitRet(0);
  auto fn = test::buildFunction("cut", 4, 0, code);
  auto module = test::buildModule({fn}, 0);
  module.stringPool = {"test", text, piece};
  return exec(module, 0);
}

// A cut that succeeds gives the bytes [from, to); one that fails traps
// InvalidString, the same as the outcome utf8_text.h gives.
void cutCase(const std::string& text, int32_t from, int32_t to, bool traps) {
  INFO("cut(", text.size(), " bytes, ", from, ", ", to, ")");
  const auto outcome = utf8::cut(text, from, to);
  CHECK(outcome.ok == !traps);
  const auto piece = traps ? std::string() : text.substr(static_cast<std::size_t>(from), static_cast<std::size_t>(to - from));
  if (!traps)
    CHECK(outcome.value == to - from);
  const auto result = runCut(text, from, to, piece);
  INFO(result.trapMsg);
  CHECK(result.trapped == traps);
  if (traps)
    CHECK(result.code == TrapCode::InvalidString);
  else
    CHECK(result.value == 0);
}

void indexOfCase(const std::string& text, const std::string& needle, int32_t from, Expect expected) {
  INFO("index_of(", text.size(), " bytes, ", needle.size(), " bytes, ", from, ")");
  checkOutcome(utf8::indexOf(text, needle, from), expected);
  checkInterpreter(IntrinsicId::StringIndexOf, text, 0, needle, from, expected);
}

const std::string kE_acute = "\xC3\xA9";          // U+00E9, 2 bytes
const std::string kEuro = "\xE2\x82\xAC";         // U+20AC, 3 bytes
const std::string kGrin = "\xF0\x9F\x98\x80";     // U+1F600, 4 bytes

// Every ill-formed class the record lists, each between two ASCII letters.
const std::vector<std::string> kIllFormed = {
    "\x80",             // a lone continuation
    "\xBF",             // another
    "\xC0\x80",         // C0: an overlong lead
    "\xC1\xBF",         // C1
    "\xE0\x80\x80",     // E0 80: overlong
    "\xE0\x9F\xBF",     // E0 9F: overlong
    "\xED\xA0\x80",     // ED A0: a surrogate
    "\xED\xBF\xBF",     // the last surrogate
    "\xF0\x80\x80\x80", // F0 80: overlong
    "\xF4\x90\x80\x80", // F4 90: beyond U+10FFFF
    "\xF5\x80\x80\x80", // F5..FF begin nothing
    "\xF8",
    "\xFF",
    "\xC3",             // a lead with no continuation
    "\xE2\x82",         // a 3-byte sequence one short
    "\xF0\x9F\x98",     // a 4-byte sequence one short
};

// Std.Utf8.decodeNextImpl (std/utf8.caldril), transcribed: the strict validator
// the intrinsics must agree with (INTRINSIC-STRING-014(1)). It is written
// as Std writes it, by decoding, not by utf8_text.h's byte ranges.
struct Decoded {
  bool ok;
  int32_t next;
};
Decoded decodeNext(std::string_view s, int32_t i) {
  const auto len = static_cast<int32_t>(s.size());
  if (i < 0 || i >= len) return {false, i};
  const auto at = [&](int32_t k) { return static_cast<int32_t>(static_cast<uint8_t>(s[static_cast<std::size_t>(k)])); };
  const auto isCont = [](int32_t b) { return b >= 128 && b <= 191; };
  const int32_t b0 = at(i);
  if (b0 < 128) return {true, i + 1};
  if (b0 >= 194 && b0 <= 223) {
    if (i + 1 >= len) return {false, i + 1};
    if (!isCont(at(i + 1))) return {false, i + 1};
    return {true, i + 2};
  }
  if (b0 >= 224 && b0 <= 239) {
    if (i + 2 >= len) return {false, i + 1};
    const int32_t b1 = at(i + 1), b2 = at(i + 2);
    if (!isCont(b1) || !isCont(b2)) return {false, i + 1};
    if (b0 == 224 && b1 < 160) return {false, i + 1};
    if (b0 == 237 && b1 >= 160) return {false, i + 1};
    const int32_t cp = ((b0 & 15) << 12) | ((b1 & 63) << 6) | (b2 & 63);
    if (cp >= 55296 && cp <= 57343) return {false, i + 1};
    return {true, i + 3};
  }
  if (b0 >= 240 && b0 <= 244) {
    if (i + 3 >= len) return {false, i + 1};
    const int32_t b1 = at(i + 1), b2 = at(i + 2), b3 = at(i + 3);
    if (!isCont(b1) || !isCont(b2) || !isCont(b3)) return {false, i + 1};
    if (b0 == 240 && b1 < 144) return {false, i + 1};
    if (b0 == 244 && b1 > 143) return {false, i + 1};
    const int32_t cp = ((b0 & 7) << 18) | ((b1 & 63) << 12) | ((b2 & 63) << 6) | (b3 & 63);
    if (cp > 1114111) return {false, i + 1};
    return {true, i + 4};
  }
  return {false, i + 1};
}

} // namespace

// spec: INTRINSIC-STRING-014(1), INTRINSIC-STRING-014(2), INTRINSIC-STRING-015(1), INTRINSIC-STRING-015(2)
TEST_CASE("code points count well-formed sequences between boundaries") {
  const auto mixed = "a" + kE_acute + kEuro + kGrin + "z"; // 11 bytes, 5 code points
  SUBCASE("ASCII and 2-, 3- and 4-byte sequences") {
    codePointsCase("hello", 0, 5, value(5));
    codePointsCase("hello", 1, 4, value(3));
    codePointsCase(kE_acute, 0, 2, value(1));
    codePointsCase(kEuro, 0, 3, value(1));
    codePointsCase(kGrin, 0, 4, value(1));
    codePointsCase(mixed, 0, 11, value(5));
    codePointsCase(mixed, 1, 10, value(3));
    codePointsCase(mixed, 3, 6, value(1));
    codePointsCase(mixed, 6, 11, value(2));
  }
  SUBCASE("the empty string, an empty range and the end") {
    codePointsCase("", 0, 0, value(0));
    codePointsCase("abc", 2, 2, value(0));
    codePointsCase("abc", 3, 3, value(0));
    codePointsCase(mixed, 11, 11, value(0));
    codePointsCase(mixed, 10, 11, value(1));
  }
  SUBCASE("offsets outside the string, reversed or inside a sequence trap") {
    codePointsCase("abc", -1, 2, traps());
    codePointsCase("abc", 0, 4, traps());
    codePointsCase("abc", 4, 4, traps());
    codePointsCase("abc", 2, 1, traps());
    codePointsCase(mixed, 2, 11, traps()); // inside é
    codePointsCase(mixed, 0, 2, traps());
    codePointsCase(mixed, 0, 5, traps()); // inside €
    codePointsCase(mixed, 6, 9, traps()); // inside 😀
  }
  SUBCASE("every ill-formed class traps, and a range that avoids it does not") {
    for (const auto& bad : kIllFormed) {
      const auto text = "ab" + bad + "cd";
      const auto end = static_cast<int32_t>(text.size());
      INFO("ill-formed bytes ", bad.size());
      codePointsCase(text, 0, end, traps());
      codePointsCase(text, 0, 1, value(1));
      codePointsCase(text, end - 2, end, value(2));
      // Offset 2 is a boundary unless the ill-formed bytes begin with a
      // continuation byte.
      const bool continuation = utf8::isContinuation(static_cast<uint8_t>(bad[0]));
      codePointsCase(text, 0, 2, continuation ? traps() : value(2));
      CHECK_FALSE(utf8::isUtf8(utf8::classify(text).shape));
    }
    // A sequence truncated by the end of the string.
    codePointsCase("ab\xE2\x82", 0, 4, traps());
    codePointsCase("ab\xE2\x82", 0, 2, value(2));
    // Ill-formed bytes elsewhere do not matter to a range of well-formed ones.
    codePointsCase("\xFF" + kE_acute + "\xFF", 1, 3, value(1));
  }
}

// spec: INTRINSIC-STRING-016(1), INTRINSIC-STRING-016(2), INTRINSIC-STRING-014(2)
TEST_CASE("advance steps over well-formed sequences and saturates at the end") {
  const auto mixed = "a" + kE_acute + kEuro + kGrin + "z"; // offsets 0 1 3 6 10 11
  SUBCASE("steps of each width") {
    advanceCase(mixed, 0, 1, value(1));
    advanceCase(mixed, 1, 1, value(3));
    advanceCase(mixed, 3, 1, value(6));
    advanceCase(mixed, 6, 1, value(10));
    advanceCase(mixed, 0, 4, value(10));
    advanceCase(mixed, 1, 3, value(10));
    advanceCase("hello", 1, 3, value(4));
  }
  SUBCASE("count zero, the end and saturation") {
    advanceCase(mixed, 3, 0, value(3));
    advanceCase(mixed, 11, 0, value(11));
    advanceCase(mixed, 11, 5, value(11));
    advanceCase(mixed, 0, 5, value(11));
    advanceCase(mixed, 0, 1000, value(11));
    advanceCase("hello", 2, 2147483647, value(5));
    advanceCase("", 0, 3, value(0));
  }
  SUBCASE("a negative count, an offset outside or inside a sequence traps") {
    advanceCase("abc", 0, -1, traps());
    advanceCase("abc", -1, 1, traps());
    advanceCase("abc", 4, 0, traps());
    advanceCase(mixed, 2, 1, traps());
    advanceCase(mixed, 2, 0, traps());
    advanceCase(mixed, 7, 1, traps());
  }
  SUBCASE("an ill-formed sequence it walks traps; one it does not reach does not") {
    for (const auto& bad : kIllFormed) {
      const auto text = "ab" + bad + "cd";
      INFO("ill-formed bytes ", bad.size());
      advanceCase(text, 0, 3, traps());
      advanceCase(text, 2, 1, traps());
      advanceCase(text, 0, 2, value(2));
      advanceCase(text, static_cast<int32_t>(text.size()) - 2, 9, value(static_cast<int32_t>(text.size())));
    }
    // A sequence cut short by the end is ill-formed, even when saturating.
    advanceCase("ab\xE2\x82", 0, 9, traps());
    advanceCase("ab\xF0\x9F\x98", 2, 1, traps());
  }
}

// spec: INTRINSIC-STRING-017(1), INTRINSIC-STRING-017(2)
TEST_CASE("index_of is the least byte match at or after the start") {
  indexOfCase("hello", "", 0, value(0));
  indexOfCase("hello", "", 3, value(3));
  indexOfCase("hello", "", 5, value(5));
  indexOfCase("", "", 0, value(0));
  indexOfCase("hello", "hello!", 0, value(-1));
  indexOfCase("hi", "x", 2, value(-1));
  indexOfCase("hello", "he", 0, value(0));
  indexOfCase("hello", "lo", 0, value(3));
  indexOfCase("hello", "lo", 3, value(3));
  indexOfCase("hello", "lo", 4, value(-1));
  indexOfCase("hello", "l", 3, value(3));
  indexOfCase("aaa", "aa", 1, value(1));
  indexOfCase("aaa", "aa", 2, value(-1));
  indexOfCase("a" + kE_acute + kEuro + "b" + kEuro, kEuro, 0, value(3));
  indexOfCase("a" + kE_acute + kEuro + "b" + kEuro, kEuro, 4, value(7));
  // Bytes of an ill-formed string are searched as bytes, even mid-sequence.
  indexOfCase("a\xFF\xC3z", "\xC3z", 0, value(2));
  indexOfCase(kE_acute, "\xA9", 0, value(1));
  // Only the start offset is checked.
  indexOfCase("hello", "l", -1, traps());
  indexOfCase("hello", "l", 6, traps());
  indexOfCase("hello", "", 6, traps());
}

// spec: INTRINSIC-STRING-014(1), INTRINSIC-STRING-015(2), INTRINSIC-STRING-016(2)
TEST_CASE("the intrinsics agree with Std.Utf8.decodeNext over generated byte strings") {
  // Exhaustive to four bytes over an alphabet that reaches every boundary of
  // Table 3-7, so every ill-formed class and every lead meets every follower.
  const std::vector<uint8_t> alphabet = {0x00, 0x41, 0x7F, 0x80, 0x8F, 0x90, 0x9F, 0xA0, 0xBF,
                                         0xC0, 0xC1, 0xC2, 0xDF, 0xE0, 0xE1, 0xEC, 0xED, 0xEE,
                                         0xEF, 0xF0, 0xF1, 0xF3, 0xF4, 0xF5, 0xFF};
  std::size_t strings = 0;
  std::size_t wellFormed = 0;
  std::string text;
  std::vector<std::size_t> digits;
  for (std::size_t length = 0; length <= 4; ++length) {
    digits.assign(length, 0);
    while (true) {
      text.assign(length, '\0');
      for (std::size_t i = 0; i < length; ++i)
        text[i] = static_cast<char>(alphabet[digits[i]]);
      ++strings;
      // decodeNext from 0: how many steps, and whether every step is ok.
      int32_t steps = 0;
      bool ok = true;
      std::vector<int32_t> offsets{0};
      for (int32_t at = 0; at < static_cast<int32_t>(length);) {
        const auto step = decodeNext(text, at);
        if (!step.ok) {
          ok = false;
          break;
        }
        at = step.next;
        ++steps;
        offsets.push_back(at);
      }
      const auto facts = utf8::classify(text);
      for (const auto shape : {facts, utf8::TextFacts{}}) {
        const auto counted = utf8::codePoints(text, shape, 0, static_cast<int32_t>(length));
        CHECK(counted.ok == ok);
        if (ok)
          CHECK(counted.value == steps);
        if (ok) {
          // Each prefix of k steps is an advance of k, and its count is k.
          for (int32_t k = 0; k <= steps; ++k) {
            const auto advanced = utf8::advance(text, shape, 0, k);
            REQUIRE(advanced.ok);
            CHECK(advanced.value == offsets[static_cast<std::size_t>(k)]);
            CHECK(utf8::codePoints(text, shape, 0, advanced.value).value == k);
          }
          CHECK(utf8::advance(text, shape, 0, steps + 1).value == static_cast<int32_t>(length));
        } else {
          CHECK_FALSE(utf8::advance(text, shape, 0, static_cast<int32_t>(length)).ok);
        }
      }
      CHECK(utf8::isUtf8(facts.shape) == ok);
      if (ok)
        ++wellFormed;
      std::size_t position = 0;
      while (position < length && ++digits[position] == alphabet.size())
        digits[position++] = 0;
      if (position == length)
        break;
    }
  }
  CHECK(strings == 1 + 25 + 625 + 15625 + 390625);
  CHECK(wellFormed > 0);
}

// spec: INTRINSIC-STRING-014(3), VM-LAYOUT-003(1)
TEST_CASE("the text shape cache is computed once, reset on slot reuse, and changes no result") {
  GcMemoryManager heap(VmConfig{});
  LoadedProgram program;
  RootSetView roots;
  roots.program = &program;
  const auto token = [](int32_t handle) { return static_cast<uint32_t>(handle) >> 2; };

  const auto first = heap.allocString("a" + kE_acute);
  std::string_view text;
  utf8::TextFacts cold{};
  REQUIRE(heap.tryGetStringText(token(first), text, cold));
  CHECK(cold.shape == utf8::TextShape::WellFormed);
  CHECK(cold.codePoints == 2);
  utf8::TextFacts warm{};
  REQUIRE(heap.tryGetStringText(token(first), text, warm));
  CHECK(warm.shape == cold.shape);
  CHECK(warm.codePoints == cold.codePoints);
  CHECK(utf8::codePoints(text, warm, 0, 3).value == utf8::codePoints(text, {}, 0, 3).value);

  // The slot is reclaimed, then reused by an ill-formed string: the shape is
  // computed afresh for the new value, not inherited.
  heap.collect(roots);
  const auto second = heap.allocString("a\xC3");
  CHECK((static_cast<uint32_t>(second) >> 2 & kRefIndexMask) == (static_cast<uint32_t>(first) >> 2 & kRefIndexMask));
  CHECK_FALSE(heap.tryGetStringText(token(first), text, warm));
  utf8::TextFacts reused{};
  REQUIRE(heap.tryGetStringText(token(second), text, reused));
  CHECK(reused.shape == utf8::TextShape::IllFormed);
  CHECK_FALSE(utf8::codePoints(text, reused, 0, 2).ok);
  CHECK(utf8::codePoints(text, reused, 0, 1).value == 1);

  const auto ascii = heap.allocString("plain");
  utf8::TextFacts plain{};
  REQUIRE(heap.tryGetStringText(token(ascii), text, plain));
  CHECK(plain.shape == utf8::TextShape::Ascii);
  CHECK(plain.codePoints == 5);
}

// spec: CONTRACT-NATIVES-008(3), INTRINSIC-004(5)
TEST_CASE("a native string array publishes validated text facts with its bytes") {
  GcMemoryManager heap(VmConfig{});
  const std::size_t lengths[] = {1, 3};
  const auto handle = heap.allocStringArray(0, "xa" + kE_acute, lengths);
  IMemoryManager::ArrayView array;
  REQUIRE(heap.tryGetArray(static_cast<uint32_t>(handle) >> 2, array));

  const auto asciiToken = static_cast<uint32_t>(array.items->get(0)) >> 2;
  const auto mixedToken = static_cast<uint32_t>(array.items->get(1)) >> 2;
  // Read the slot facts before any query can fill an unknown cache.
  const auto ascii = NativeStringTextTestAccess::facts(heap, asciiToken);
  const auto mixed = NativeStringTextTestAccess::facts(heap, mixedToken);
  CHECK(ascii.shape == utf8::TextShape::Ascii);
  CHECK(ascii.codePoints == 1);
  CHECK(mixed.shape == utf8::TextShape::WellFormed);
  CHECK(mixed.codePoints == 2);
}

// spec: INTRINSIC-STRING-018(1), INTRINSIC-STRING-018(2), INTRINSIC-STRING-018(3)
TEST_CASE("cut copies the bytes between two code-point boundaries and refuses any other range") {
  const auto mixed = "a" + kE_acute + kEuro + kGrin + "z"; // 11 bytes: a=0, é=1, €=3, 😀=6, z=10
  SUBCASE("ASCII, every range in order") {
    cutCase("hello", 0, 5, false);
    cutCase("hello", 1, 4, false);
    cutCase("hello", 2, 2, false);
    cutCase("hello", 5, 5, false);
    cutCase("", 0, 0, false);
  }
  SUBCASE("between boundaries of 2-, 3- and 4-byte sequences") {
    cutCase(mixed, 0, 11, false);
    cutCase(mixed, 1, 3, false);
    cutCase(mixed, 3, 6, false);
    cutCase(mixed, 6, 10, false);
    cutCase(mixed, 1, 10, false);
    cutCase(mixed, 10, 11, false);
  }
  SUBCASE("an offset inside a sequence is refused") {
    cutCase(mixed, 2, 3, true);
    cutCase(mixed, 1, 2, true);
    cutCase(mixed, 4, 6, true);
    cutCase(mixed, 6, 7, true);
    cutCase(mixed, 6, 9, true);
    cutCase(kGrin, 0, 3, true);
  }
  SUBCASE("outside the string or reversed is refused") {
    cutCase("hello", -1, 2, true);
    cutCase("hello", 0, 6, true);
    cutCase("hello", 6, 6, true);
    cutCase("hello", 3, 2, true);
    cutCase(mixed, 6, 3, true);
  }
  SUBCASE("ill-formed bytes between two boundaries are not validated") {
    // A lone continuation byte is never a boundary, so it cannot start or end
    // a cut; an overlong lead is a boundary, and cutting around it copies it.
    for (const auto& bad : kIllFormed) {
      const auto text = "a" + bad + "b";
      cutCase(text, 0, static_cast<int32_t>(text.size()), false);
    }
    cutCase("a\x80" "b", 1, 3, true);
    cutCase("a\x80" "b", 0, 1, true);
    cutCase("a\x80" "b", 2, 3, false);
  }
}

// spec: INTRINSIC-STRING-014(3), INTRINSIC-STRING-018(3)
TEST_CASE("the code-point intrinsics trap for a null string handle as every string intrinsic does") {
  for (const auto id : {IntrinsicId::StringCodePoints, IntrinsicId::StringAdvance, IntrinsicId::StringIndexOf,
                        IntrinsicId::StringCut}) {
    BytecodeBuilder code;
    code.emitI32Const(1, 0);
    code.emitI32Const(2, 0);
    code.emitI32Const(3, 0);
    code.emitIntrinsic(static_cast<uint16_t>(id), 3);
    code.emitRet(0);
    auto fn = test::buildFunction("null_text", 4, 0, code);
    const auto result = exec(fn);
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::NullDeref);
  }
}

// spec: INTRINSIC-007(2), INTRINSIC-STRING-017(1)
TEST_CASE("index_of is linear and agrees with the definition on every needle") {
  // The definition, compared at every offset: the least match or -1.
  const auto naive = [](const std::string& text, const std::string& needle, std::size_t from) -> int32_t {
    for (auto at = from; at + needle.size() <= text.size(); ++at)
      if (text.compare(at, needle.size(), needle) == 0)
        return static_cast<int32_t>(at);
    return -1;
  };
  // Every needle up to six bytes over a two-letter alphabet, which reaches
  // periodic and non-periodic needles and every critical factorization they
  // have, against texts built from the same letters, from every start.
  uint32_t seed = 0x2545F491u;
  const auto next = [&] {
    seed ^= seed << 13;
    seed ^= seed >> 17;
    seed ^= seed << 5;
    return seed;
  };
  std::vector<std::string> texts;
  for (int count = 0; count < 40; ++count) {
    std::string text;
    const auto length = next() % 40;
    for (uint32_t i = 0; i < length; ++i)
      text.push_back((next() & 3) == 0 ? 'b' : 'a');
    texts.push_back(text);
  }
  texts.push_back(std::string(30, 'a'));
  texts.push_back("abaabaaabaaaab" "abaabaaabaaaab");
  std::size_t checked = 0;
  for (std::size_t length = 1; length <= 6; ++length) {
    for (uint32_t bits = 0; bits < (1u << length); ++bits) {
      std::string needle;
      for (std::size_t i = 0; i < length; ++i)
        needle.push_back((bits >> i) & 1 ? 'b' : 'a');
      for (const auto& text : texts) {
        for (std::size_t from = 0; from <= text.size(); ++from) {
          const auto found = utf8::indexOf(text, needle, static_cast<int32_t>(from));
          REQUIRE(found.ok);
          if (found.value != naive(text, needle, from)) {
            INFO("text '", text, "', needle '", needle, "', from ", from);
            CHECK(found.value == naive(text, needle, from));
          }
          ++checked;
        }
      }
    }
  }
  CHECK(checked > 100000);

  // The worst case of a search that compares the needle at every offset: a
  // run of 'a' searched for a long run of 'a' ended by 'b'. At 4 MiB of text
  // and a 2 MiB needle that is about 4 * 10^12 byte comparisons; the two-way
  // search makes at most twice the text's length. Through the interpreter as
  // well, so both machines run the same search.
  const std::string text(4u << 20, 'a');
  const std::string needle = std::string(2u << 20, 'a') + "b";
  indexOfCase(text, needle, 0, value(-1));
  indexOfCase(text + "b", needle, 0, value(static_cast<int32_t>(text.size() - (2u << 20))));
  // The same with the 'b' first, which is not periodic.
  const std::string reversed = "b" + std::string(2u << 20, 'a');
  indexOfCase(text, reversed, 0, value(-1));
  indexOfCase("b" + text, reversed, 0, value(0));
}
