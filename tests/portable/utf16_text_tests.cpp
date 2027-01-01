// Text by UTF-16 units (INTRINSIC-STRING-021 to INTRINSIC-STRING-024). Each operation is held against the plain one on a list of units,
// for texts made of what makes a difference: one, two and three bytes, pairs, halves of pairs, and U+E000 and up, which come after every
// pair by units and before it by code points. The suite runs in the native build and in the WebAssembly one.

#include <algorithm>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "doctest.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/utf16_text.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace {

using namespace caldril::vm;

std::string made(const std::u16string& units) {
  std::string out;
  for (const auto unit : units) {
    std::string next;
    utf16::append(next, unit);
    out = utf16::joined(out, next);
  }
  return out;
}

struct Held {
  std::string bytes;
  utf16::Place last;
  utf16::Text text;
  explicit Held(const std::u16string& units) : bytes(made(units)) { text = {bytes, utf8::classify(bytes), &last}; }
  Held(const Held&) = delete;
};

const std::u16string kAlphabet = u"ab\u00e9\u4e2d\xd83d\xde00\xd83d\xdc00\ue000\uffff";

std::u16string random(std::mt19937& generator, std::size_t most) {
  std::u16string out;
  const auto length = generator() % (most + 1);
  while (out.size() < length)
    out.push_back(kAlphabet[generator() % kAlphabet.size()]);
  return out;
}

int32_t sign(int value) { return value < 0 ? -1 : value > 0 ? 1 : 0; }

// Runs @id on the interpreter. Texts are the constants 1 and 2; what is not a text is a number.
VmExecResult run(IntrinsicId id, const std::string& text, const std::string& other, bool isOther, int32_t second, int32_t third, uint16_t arguments) {
  BytecodeBuilder code;
  if (id == IntrinsicId::StringFromUnit)
    code.emitI32Const(1, second);
  else
    code.emitStringConst(1, 1);
  if (isOther)
    code.emitStringConst(2, 2);
  else
    code.emitI32Const(2, second);
  code.emitI32Const(3, third);
  code.emitIntrinsic(static_cast<uint16_t>(id), arguments);
  code.emitRet(0);
  auto fn = test::buildFunction("units", 4, 0, code);
  auto module = test::buildModule({fn}, 0);
  module.stringPool = {"test", text, other};
  return exec(module, 0);
}

} // namespace

// spec: INTRINSIC-STRING-021(1), INTRINSIC-STRING-021(2)
TEST_CASE("a text of units keeps every unit, and equal units are equal bytes") {
  std::mt19937 generator(1);
  for (int round = 0; round < 4000; ++round) {
    const auto units = random(generator, 9);
    const auto cut = units.empty() ? 0 : generator() % (units.size() + 1);
    const auto whole = made(units);
    CHECK(utf16::joined(made(units.substr(0, cut)), made(units.substr(cut))) == whole);
    const auto facts = utf8::classify(whole);
    REQUIRE(facts.shape != utf8::TextShape::IllFormed);
    CHECK(facts.units == static_cast<int32_t>(units.size()));
    const bool halves = [&] {
      for (std::size_t at = 0; at < units.size(); ++at) {
        if (utf16::isHigh(units[at]) && at + 1 < units.size() && utf16::isLow(units[at + 1]))
          ++at;
        else if (utf16::isHigh(units[at]) || utf16::isLow(units[at]))
          return true;
      }
      return false;
    }();
    CHECK((facts.shape == utf8::TextShape::WithHalves) == halves);
  }
  // A high half right before a low one is not how a pair is written.
  CHECK(utf8::classify("\xED\xA0\xBD\xED\xB8\x80").shape == utf8::TextShape::IllFormed);
  CHECK(utf8::classify("\xED\xB8\x80\xED\xA0\xBD").shape == utf8::TextShape::WithHalves);
  CHECK(utf8::classify("\xED\xA0").shape == utf8::TextShape::IllFormed);
}

// spec: INTRINSIC-STRING-022(1), INTRINSIC-STRING-022(2)
TEST_CASE("units are read and cut where they are, in any order") {
  std::mt19937 generator(2);
  for (int round = 0; round < 4000; ++round) {
    const auto units = random(generator, 12);
    const Held held(units);
    const auto size = static_cast<int32_t>(units.size());
    for (int each = 0; each < 6; ++each) {
      const auto index = static_cast<int32_t>(generator() % (units.size() + 2));
      const auto unit = utf16::unitAt(held.text, index);
      CHECK(unit.ok == (index < size));
      if (unit.ok)
        CHECK(unit.value == units[static_cast<std::size_t>(index)]);
      const auto from = static_cast<int32_t>(generator() % (units.size() + 1)), to = static_cast<int32_t>(generator() % (units.size() + 1));
      std::string piece;
      CHECK(utf16::slice(held.text, from, to, piece) == (from <= to));
      if (from <= to)
        CHECK(piece == made(units.substr(static_cast<std::size_t>(from), static_cast<std::size_t>(to - from))));
    }
    std::string piece;
    CHECK_FALSE(utf16::slice(held.text, 0, size + 1, piece));
    CHECK_FALSE(utf16::slice(held.text, -1, 0, piece));
  }
}

// spec: INTRINSIC-STRING-023(1), INTRINSIC-STRING-023(2)
TEST_CASE("a search finds the units, also half of a pair") {
  std::mt19937 generator(3);
  for (int round = 0; round < 12000; ++round) {
    const auto units = random(generator, 12);
    auto wanted = random(generator, 3);
    if (!units.empty() && generator() % 2 != 0)
      wanted = units.substr(generator() % units.size(), generator() % 4);
    const Held held(units), needle(wanted);
    const auto from = generator() % (units.size() + 1);
    const auto first = units.find(wanted, from), last = units.rfind(wanted, from);
    const auto forward = utf16::indexOf(held.text, needle.text, static_cast<int32_t>(from));
    const auto backward = utf16::lastIndexOf(held.text, needle.text, static_cast<int32_t>(from));
    REQUIRE(forward.ok);
    REQUIRE(backward.ok);
    CHECK(forward.value == (first == std::u16string::npos ? -1 : static_cast<int32_t>(first)));
    CHECK(backward.value == (last == std::u16string::npos ? -1 : static_cast<int32_t>(last)));
  }
}

// spec: INTRINSIC-STRING-025(1)
TEST_CASE("a text that leaves has no half of a pair in it") {
  std::mt19937 generator(5);
  for (int round = 0; round < 4000; ++round) {
    auto units = random(generator, 9);
    const auto given = utf16::wellFormed(made(units));
    CHECK(utf8::isUtf8(utf8::classify(given).shape));
    for (std::size_t at = 0; at < units.size(); ++at) {
      if (utf16::isHigh(units[at]) && at + 1 < units.size() && utf16::isLow(units[at + 1]))
        ++at;
      else if (utf16::isHigh(units[at]) || utf16::isLow(units[at]))
        units[at] = u'\ufffd';
    }
    CHECK(given == made(units));
  }
}

// spec: INTRINSIC-STRING-024(1)
TEST_CASE("texts are in the order of their units") {
  std::mt19937 generator(4);
  for (int round = 0; round < 12000; ++round) {
    const auto left = random(generator, 5);
    auto right = random(generator, 5);
    if (generator() % 2 != 0)
      right = left.substr(0, generator() % (left.size() + 1)) + right;
    CHECK(utf16::compare(made(left), made(right)) == sign(left.compare(right)));
  }
}

// spec: INTRINSIC-STRING-021(3), INTRINSIC-STRING-022(3)
TEST_CASE("the unit intrinsics give the same on the interpreter, and stop outside the text") {
  const std::string text = "a\xF0\x9F\x98\x80\xC3\xA9";   // a, a pair, é
  const auto gives = [&](IntrinsicId id, const std::string& other, bool isOther, int32_t second, int32_t third, uint16_t arguments, int32_t expected) {
    const auto result = run(id, text, other, isOther, second, third, arguments);
    INFO(result.trapMsg);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == expected);
  };
  gives(IntrinsicId::StringUnitLength, "", false, 0, 0, 1, 4);
  gives(IntrinsicId::StringUnitAt, "", false, 1, 0, 2, 0xD83D);
  gives(IntrinsicId::StringUnitAt, "", false, 2, 0, 2, 0xDE00);
  gives(IntrinsicId::StringUnitAt, "", false, 3, 0, 2, 0xE9);
  gives(IntrinsicId::StringUnitIndexOf, "\xED\xB8\x80", true, 0, 0, 3, 2);
  gives(IntrinsicId::StringUnitLastIndexOf, "\xED\xA0\xBD", true, 0, 4, 3, 1);
  gives(IntrinsicId::StringUnitCompare, "a\xEE\x80\x80", true, 0, 0, 2, -1);
  const auto stops = [&](IntrinsicId id, const std::string& from, int32_t second, int32_t third, uint16_t arguments) {
    const auto result = run(id, from, "", false, second, third, arguments);
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::InvalidString);
  };
  stops(IntrinsicId::StringUnitAt, text, 4, 0, 2);
  stops(IntrinsicId::StringUnitAt, text, -1, 0, 2);
  stops(IntrinsicId::StringUnitSlice, text, 2, 1, 3);
  stops(IntrinsicId::StringUnitSlice, text, 0, 5, 3);
  stops(IntrinsicId::StringFromUnit, text, 65536, 0, 1);
  stops(IntrinsicId::StringFromUnit, text, -1, 0, 1);
  stops(IntrinsicId::StringUnitLength, "\xFF", 0, 0, 1);
}
