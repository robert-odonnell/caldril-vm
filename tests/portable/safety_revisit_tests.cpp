// The safety revisits of note 14, item 31 (points 2 to 4): the closure test,
// the exact result of string comparison and
// the identity of an interface value. The suite runs in the
// native build and, under Node, in the WebAssembly build (eng/build-wasm.sh
// --test), so both machines are held to the same answers: before string comparison
// returned exactly -1, 0 or 1, they disagreed on @string_compare's magnitude.

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "doctest.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/interface_main_fixture.h"
#include "support/vm_test_helpers.h"

namespace {

using namespace caldril::vm;
using namespace caldril::vm::test;

// ---- @string_compare --------------------------------------------------------

VmExecResult compare(const std::string& left, const std::string& right) {
  BytecodeBuilder code;
  code.emitStringConst(1, 1);
  code.emitStringConst(2, 2);
  code.emitIntrinsic(intrinsic(IntrinsicId::StringCompare), 2);
  code.emitRet(0);
  auto fn = test::buildFunction("compare", 3, 0, code);
  auto module = test::buildModule({fn}, 0);
  module.stringPool = {"test", left, right};
  return exec(module, 0);
}

// ---- @is_closure on a module with a closure --------------------------------

// Type 1 is a closure environment whose body is function 1; type 2 is an
// ordinary class with no body. main makes the probe in r1 and asks.
enum class Probe { Closure, Instance, Null, Text, Forged };

VmExecResult isClosure(Probe probe) {
  BytecodeBuilder body;
  body.emitI32Const(0, 7);
  body.emitRet(0);
  auto closureBody = test::buildFunction("closure", 2, 1, body, 1);

  BytecodeBuilder code;
  switch (probe) {
    case Probe::Closure: code.emitNewObj(1, 1); break;
    case Probe::Instance: code.emitNewObj(1, 2); break;
    case Probe::Null: code.emitI32Const(1, 0); break;
    case Probe::Text: code.emitStringConst(1, 1); break;
    case Probe::Forged: code.emitI32Const(1, -5); break;
  }
  code.emitIntrinsic(intrinsic(IntrinsicId::IsClosure), 1);
  code.emitRet(0);
  auto main = test::buildFunction("main", 2, 0, code);

  auto module = test::buildModule({main, closureBody}, 0);
  module.stringPool = {"test", "text"};
  module.classLayouts.resize(3);
  for (const auto type : {1, 2}) {
    module.classLayouts[type].isValid = true;
    module.classLayouts[type].headerSlots = VmModule::kObjectHeaderSlots;
  }
  module.typeIsRef = {0, 1, 1};
  module.closures.push_back(ModuleClosureInfo{1, 1});
  return exec(module, 0);
}

} // namespace

// spec: INTRINSIC-STRING-005(1), INTRINSIC-STRING-005(2)
TEST_CASE("string comparison returns exactly -1, 0 or 1 on every machine") {
  // libstdc++ returned the length difference for a proper prefix (-2 for "ab"
  // against "abcd") where libc++ returns -1, and both returned the byte
  // difference otherwise (-25 for "a" against "z").
  const std::vector<std::pair<std::pair<std::string, std::string>, int32_t>> cases = {
      {{"a", "b"}, -1},       {{"b", "a"}, 1},          {{"a", "a"}, 0},
      {{"a", "z"}, -1},       {{"z", "a"}, 1},          {{"ab", "abcd"}, -1},
      {{"abcd", "ab"}, 1},    {{"", "abc"}, -1},        {{"abc", ""}, 1},
      {{"", ""}, 0},          {{"\xC3\xA9", "z"}, 1},   {{"z", "\xC3\xA9"}, -1},
      {{"\xEF\xBF\xBF", "\xF0\x9F\x98\x80"}, -1},
      {{std::string(300, 'x'), "x"}, 1}};
  for (const auto& [pair, expected] : cases) {
    const auto result = compare(pair.first, pair.second);
    INFO(pair.first, " against ", pair.second, ": ", result.trapMsg);
    REQUIRE_FALSE(result.trapped);
    CHECK(result.value == expected);
  }
}

// spec: VM-LAYOUT-010(4), INTRINSIC-CORE-014(1)
TEST_CASE("is_closure is true for a closure and false for every other value") {
  const auto closure = isClosure(Probe::Closure);
  INFO(closure.trapMsg);
  REQUIRE_FALSE(closure.trapped);
  CHECK(closure.value == 1);
  for (const auto probe : {Probe::Instance, Probe::Null, Probe::Text}) {
    const auto result = isClosure(probe);
    INFO(static_cast<int>(probe), ": ", result.trapMsg);
    REQUIRE_FALSE(result.trapped);
    CHECK(result.value == 0);
  }
}

// spec: INTRINSIC-CORE-014(1)
TEST_CASE("is_closure traps for an invalid handle, as TYPE_TEST does") {
  const auto result = isClosure(Probe::Forged);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::InvalidHandle);
}

// spec: INTRINSIC-CORE-014(1)
TEST_CASE("is_closure is false for a class instance, an interface box and a boxed scalar") {
  Main main;
  makeObjectsAndBoxes(main);
  for (const uint16_t probe : std::initializer_list<uint16_t>{5, 7}) {
    main.code.emitMov(1, probe);
    main.code.emitIntrinsic(intrinsic(IntrinsicId::IsClosure), 1);
    expect(main, false, probe);
  }
  main.constTid(4, test::kIfaceI32);
  main.code.emitMov(1, 4);
  main.code.emitI32Const(12, 42);
  main.code.emitMov(2, 12);
  main.code.emitIntrinsic(intrinsic(IntrinsicId::ToObject), 2);
  main.code.emitMov(1, 0);
  main.code.emitIntrinsic(intrinsic(IntrinsicId::IsClosure), 1);
  expect(main, false, 20);
  main.code.emitI32Const(12, 0);
  main.code.emitRet(12);
  const auto result = run(withMain(main));
  INFO(result.trapMsg);
  REQUIRE_FALSE(result.trapped);
  CHECK(result.value == 0);
}

// spec: INTRINSIC-CORE-009(2)
TEST_CASE("builtin equality compares the object an interface value addresses") {
  Main main;
  makeObjectsAndBoxes(main);
  // The two boxes are two handles: a plain handle comparison tells them apart.
  main.code.emitI32Eq(11, 7, 8);
  main.code.emitMov(0, 11);
  expect(main, false, 1);
  // Under `object`, two boxes of one object are equal, and equal to it.
  equals(main, test::kIfaceObject, 7, 8);
  expect(main, true, 2);
  equals(main, test::kIfaceObject, 7, 5);
  expect(main, true, 3);
  equals(main, test::kIfaceObject, 5, 8);
  expect(main, true, 4);
  // Boxes at different interfaces address the same object.
  equals(main, test::kIfaceObject, 7, 10);
  expect(main, true, 5);
  // Boxes of different objects are not equal, nor is a box and another object.
  equals(main, test::kIfaceObject, 7, 9);
  expect(main, false, 6);
  equals(main, test::kIfaceObject, 7, 6);
  expect(main, false, 7);
  // Under the interface's own witness, as generic code over J compares.
  equals(main, test::kIfaceJ, 7, 8);
  expect(main, true, 8);
  equals(main, test::kIfaceJ, 7, 9);
  expect(main, false, 9);
  // Null equals only null.
  // A null is I32_CONST 0 written straight into the reference register, as both
  // compilers emit it; an i32 register's zero may not be moved there (VM-VER-013).
  main.code.emitI32Const(6, 0);
  equals(main, test::kIfaceObject, 7, 6);
  expect(main, false, 10);
  main.code.emitI32Const(12, 0);
  main.code.emitRet(12);
  const auto result = run(withMain(main));
  INFO(result.trapMsg);
  REQUIRE_FALSE(result.trapped);
  CHECK(result.value == 0);
}

// spec: INTRINSIC-CORE-009(3)
TEST_CASE("builtin hashing agrees: every box of one object hashes as the object") {
  Main main;
  makeObjectsAndBoxes(main);
  hash(main, test::kIfaceObject, 5);
  main.code.emitMov(13, 0);
  for (const uint16_t box : std::initializer_list<uint16_t>{7, 8, 10}) {
    hash(main, test::kIfaceObject, box);
    main.code.emitMov(12, 0);
    main.code.emitI32Eq(11, 12, 13);
    main.code.emitMov(0, 11);
    expect(main, true, box);
  }
  hash(main, test::kIfaceJ, 8);
  main.code.emitMov(12, 0);
  main.code.emitI32Eq(11, 12, 13);
  main.code.emitMov(0, 11);
  expect(main, true, 20);
  main.code.emitI32Const(12, 0);
  main.code.emitRet(12);
  const auto result = run(withMain(main));
  INFO(result.trapMsg);
  REQUIRE_FALSE(result.trapped);
  CHECK(result.value == 0);
}

