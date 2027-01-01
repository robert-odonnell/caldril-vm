// @is_array and @array_get_object: an array read without knowing its element
// type. Portable: these run natively and in the WebAssembly build.

#include <bit>
#include <cstdint>
#include <functional>
#include <utility>

#include "doctest.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/vm_exec_internal.h"
#include "support/interface_main_fixture.h"

namespace {

using namespace caldril::vm;
using namespace caldril::vm::test;

constexpr uint32_t kF64 = 9, kI64 = 10, kSettlement = 11;   // the types this file adds to the fixture's
constexpr uint16_t kWide = 16;             // two f64 registers after the fixture's

VmExecResult runMain(Main& main, uint32_t gcAllocThreshold = 0) {
  main.code.emitI32Const(12, 0);
  main.code.emitRet(12);
  auto module = withMain(main);
  module.rmodTypes.push_back(ifaceBuiltIn(RmodBuiltInType::Float64));
  module.rmodTypes.push_back(ifaceBuiltIn(RmodBuiltInType::Int64));
  module.rmodTypes.push_back(ifaceBuiltIn(RmodBuiltInType::Settlement));
  for (auto r = kWide; r < kWide + 2; ++r) {
    module.functions[0].regTypes.push_back(VmValueType::F64);
    module.functions[0].regRoles.push_back(RmodValueSlotRole::Ordinary);
  }
  module.functions[0].regCount = kWide + 2;
  std::vector<ModuleImage> images{module};
  pinLinkerFixtures(images);
  VmConfig config;
  if (gcAllocThreshold != 0)
    config.gcAllocThreshold = gcAllocThreshold;
  return exec(images[0], 0, config);
}

void passes(Main& main, uint32_t gcAllocThreshold = 0) {
  const auto result = runMain(main, gcAllocThreshold);
  INFO(result.trapMsg);
  REQUIRE_FALSE(result.trapped);
  CHECK(result.value == 0);
}

void traps(Main& main, TrapCode code) {
  const auto result = runMain(main);
  CHECK(result.trapped);
  CHECK(result.code == code);
}

// r`into` = new array<element>(length), whose elements are references or not.
void newArray(Main& main, uint16_t into, uint32_t element, bool reference, int32_t length) {
  main.constTid(4, element);
  main.code.emitMov(1, 4);
  main.code.emitBoolConst(11, reference);
  main.code.emitMov(2, 11);
  main.code.emitI32Const(12, length);
  main.code.emitMov(3, 12);
  main.code.emitIntrinsic(intrinsic(IntrinsicId::ArrayNew), 3);
  main.code.emitMov(into, 0);
}

// r`array`[index] = the value already in r3.
void set(Main& main, uint16_t array, int32_t index) {
  main.code.emitMov(1, array);
  main.code.emitI32Const(12, index);
  main.code.emitMov(2, 12);
  main.code.emitIntrinsic(intrinsic(IntrinsicId::ArraySet), 3);
}

// r0 = @array_get_object(r`array`, index).
void get(Main& main, uint16_t array, int32_t index) {
  main.code.emitMov(1, array);
  main.code.emitI32Const(12, index);
  main.code.emitMov(2, 12);
  main.code.emitIntrinsic(intrinsic(IntrinsicId::ArrayGetObject), 2);
}

void isArray(Main& main, uint16_t value, bool expected, int32_t failure) {
  main.code.emitMov(1, value);
  main.code.emitIntrinsic(intrinsic(IntrinsicId::IsArray), 1);
  expect(main, expected, failure);
}

// Fails unless whether r`object` is a value of `type` is `expected`.
void isOf(Main& main, uint16_t object, uint32_t type, bool expected, int32_t failure) {
  main.typeOperation(Op::TYPE_TEST, object, type);
  expect(main, expected, failure);
}

void sameHandle(Main& main, uint16_t actual, uint16_t expected, int32_t failure) {
  main.code.emitI32Eq(11, actual, expected);
  main.code.emitMov(0, 11);
  expect(main, true, failure);
}

}  // namespace

// spec: VM-LAYOUT-011(1), INTRINSIC-CORE-015(1)
TEST_CASE("is_array holds for an array of every element type and for nothing else") {
  Main main;
  makeObjectsAndBoxes(main);
  int32_t failure = 1;
  for (const auto element : {kIfaceI32, kIfaceBool, kF64, kI64}) {
    newArray(main, 6, element, false, 1);
    isArray(main, 6, true, failure++);
  }
  for (const auto element : {kIfaceString, kIfaceObject, kIfaceC, kIfaceI}) {
    newArray(main, 6, element, true, 0);
    isArray(main, 6, true, failure++);
  }
  isArray(main, 5, false, failure++);   // a class instance
  isArray(main, 7, false, failure++);   // an interface box
  main.code.emitStringConst(6, 11);
  isArray(main, 6, false, failure++);
  for (const auto absent : {kUndefinedHandle, kNullHandle}) {
    main.code.emitI32Const(6, absent);
    isArray(main, 6, false, failure++);
  }
  main.constTid(4, kIfaceI32);
  main.code.emitMov(1, 4);
  main.code.emitI32Const(12, 42);
  main.code.emitMov(2, 12);
  main.code.emitIntrinsic(intrinsic(IntrinsicId::ToObject), 2);
  main.code.emitMov(6, 0);
  isArray(main, 6, false, failure++);
  passes(main);
}

// spec: VM-LAYOUT-011(1), VM-LAYOUT-011(2), INTRINSIC-CORE-015(1)
TEST_CASE("is_array and array_get_object trap for an invalid handle") {
  for (const auto id : {IntrinsicId::IsArray, IntrinsicId::ArrayGetObject}) {
    BytecodeBuilder code;
    code.emitI32Const(1, -5);
    code.emitI32Const(2, 0);
    code.emitIntrinsic(intrinsic(id), id == IntrinsicId::IsArray ? 1 : 2);
    code.emitRet(0);
    auto module = buildModule({buildFunction("main", 3, 0, code)}, 0);
    module.stringPool = {"test"};
    const auto result = exec(module, 0);
    CHECK(result.trapped);
    CHECK(result.code == (id == IntrinsicId::IsArray ? TrapCode::InvalidHandle : TrapCode::InvalidArray));
  }
}

// spec: VM-LAYOUT-011(2), VM-LAYOUT-011(3)
TEST_CASE("array_get_object boxes a scalar under the array's own element type") {
  for (const uint32_t threshold : {0u, 1u}) {   // 1 collects at every allocation
    Main main;
    newArray(main, 5, kIfaceI32, false, 2);
    main.code.emitI32Const(12, 42);
    main.code.emitMov(3, 12);
    set(main, 5, 1);
    get(main, 5, 1);
    main.code.emitMov(6, 0);
    isOf(main, 6, kIfaceI32, true, 1);
    isOf(main, 6, kF64, false, 2);
    main.typeOperation(Op::CAST, 6, kIfaceI32, 12);
    main.code.emitMov(12, 0);
    main.code.emitI32Const(13, 42);
    main.code.emitI32Eq(11, 12, 13);
    main.code.emitMov(0, 11);
    expect(main, true, 3);

    // A wide element keeps both halves: a third has bits in each.
    newArray(main, 5, kF64, false, 1);
    main.code.emitF64ConstBits(kWide, std::bit_cast<uint64_t>(1.0 / 3.0));
    main.code.emitMov(3, kWide);
    set(main, 5, 0);
    get(main, 5, 0);
    main.code.emitMov(6, 0);
    isOf(main, 6, kF64, true, 4);
    isOf(main, 6, kI64, false, 5);
    main.typeOperation(Op::CAST, 6, kF64, 15);
    main.code.emitMov(kWide + 1, 0);
    main.code.emitTernary(Op::F64_EQ, 11, kWide, kWide + 1);
    main.code.emitMov(0, 11);
    expect(main, true, 6);
    passes(main, threshold);
  }
}

// spec: VM-LAYOUT-011(2), INTRINSIC-CORE-015(2)
TEST_CASE("array_get_object gives a reference as it is stored, and sees later writes") {
  Main main;
  makeObjectsAndBoxes(main);
  newArray(main, 8, kIfaceC, true, 2);
  main.code.emitMov(3, 5);
  set(main, 8, 0);
  get(main, 8, 0);
  main.code.emitMov(9, 0);
  sameHandle(main, 9, 5, 1);
  main.code.emitMov(3, 6);
  set(main, 8, 0);
  get(main, 8, 0);
  main.code.emitMov(9, 0);
  sameHandle(main, 9, 6, 2);
  // An empty slot, and a stored null, stay the absent values they are.
  int32_t failure = 3;
  for (const auto absent : {kUndefinedHandle, kNullHandle}) {
    main.code.emitI32Const(10, absent);
    main.code.emitMov(3, 10);
    set(main, 8, 1);
    get(main, 8, 1);
    main.code.emitMov(9, 0);
    sameHandle(main, 9, 10, failure++);
  }
  passes(main);
}

// spec: VM-LAYOUT-011(2), INTRINSIC-CORE-015(2)
TEST_CASE("array_get_object traps outside the array and on a value that is no array") {
  for (const auto index : {-1, 2}) {
    Main main;
    newArray(main, 5, kIfaceI32, false, 2);
    get(main, 5, index);
    traps(main, TrapCode::InvalidArray);
  }
  Main object;
  makeObjectsAndBoxes(object);
  get(object, 5, 0);
  traps(object, TrapCode::InvalidArray);
}

// spec: VM-LAYOUT-011(3), VM-CAP-002
TEST_CASE("array_get_object does not box a capability") {
  Main main;
  newArray(main, 5, kSettlement, false, 1);
  isArray(main, 5, true, 1);
  get(main, 5, 0);
  const auto result = runMain(main);
  INFO(result.trapMsg);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::TypeMismatch);
  CHECK(result.trapMsg.find("has no object form") != std::string::npos);
}

// spec: VM-EXEC-010
TEST_CASE("an array of scalars read into a reference register gives each element in a box") {
  for (const uint32_t threshold : {0u, 1u}) {
    Main main;
    newArray(main, 5, kF64, false, 1);
    main.code.emitF64ConstBits(kWide, std::bit_cast<uint64_t>(1.0 / 3.0));
    main.code.emitMov(3, kWide);
    set(main, 5, 0);
    main.code.emitI32Const(12, 0);
    main.code.emitTernary(Op::ARR_GET_I32, 6, 5, 12);
    isOf(main, 6, kF64, true, 1);
    main.typeOperation(Op::CAST, 6, kF64, 15);
    main.code.emitMov(kWide + 1, 0);
    main.code.emitTernary(Op::F64_EQ, 11, kWide, kWide + 1);
    main.code.emitMov(0, 11);
    expect(main, true, 2);
    passes(main, threshold);
  }
  Main outside;
  newArray(outside, 5, kF64, false, 1);
  outside.code.emitI32Const(12, 1);
  outside.code.emitTernary(Op::ARR_GET_I32, 6, 5, 12);
  traps(outside, TrapCode::InvalidArray);
  Main capability;
  newArray(capability, 5, kSettlement, false, 1);
  capability.code.emitI32Const(12, 0);
  capability.code.emitTernary(Op::ARR_GET_I32, 6, 5, 12);
  traps(capability, TrapCode::TypeMismatch);
}

// spec: INTRINSIC-ARRAY-008(1)
TEST_CASE("append reads the elements of a narrower type as the array's own") {
  const auto append = [](Main& main, uint16_t target, uint16_t source) {
    main.code.emitMov(1, target);
    main.code.emitMov(2, source);
    main.code.emitIntrinsic(intrinsic(IntrinsicId::ArrayAppend), 2);
  };
  for (const uint32_t threshold : {0u, 1u}) {
    Main main;
    newArray(main, 5, kIfaceI32, false, 2);
    main.code.emitI32Const(12, 42);
    main.code.emitMov(3, 12);
    set(main, 5, 1);
    newArray(main, 6, kIfaceObject, true, 0);
    append(main, 6, 5);
    get(main, 6, 1);
    main.code.emitMov(7, 0);
    isOf(main, 7, kIfaceI32, true, 1);
    main.typeOperation(Op::CAST, 7, kIfaceI32, 12);
    main.code.emitMov(12, 0);
    main.code.emitI32Const(13, 42);
    main.code.emitI32Eq(11, 12, 13);
    main.code.emitMov(0, 11);
    expect(main, true, 2);
    passes(main, threshold);
  }
  Main objects;
  makeObjectsAndBoxes(objects);
  newArray(objects, 8, kIfaceC, true, 1);
  objects.code.emitMov(3, 5);
  set(objects, 8, 0);
  newArray(objects, 9, kIfaceObject, true, 0);
  append(objects, 9, 8);
  get(objects, 9, 0);
  objects.code.emitMov(10, 0);
  sameHandle(objects, 10, 5, 1);
  passes(objects);

  // The other way round, and between two scalars, nothing is converted.
  for (const auto& [target, source] : {std::pair{kIfaceI32, kIfaceObject}, {kIfaceC, kIfaceObject}, {kIfaceString, kIfaceC}, {kF64, kI64}, {kIfaceC, kIfaceI32}}) {
    const auto reference = [](uint32_t type) { return type != kIfaceI32 && type != kF64 && type != kI64; };
    Main main;
    newArray(main, 5, target, reference(target), 0);
    newArray(main, 6, source, reference(source), 1);
    append(main, 5, 6);
    traps(main, TrapCode::TypeMismatch);
  }
}

// spec: VM-LAYOUT-011(4)
TEST_CASE("the verifier holds the array intrinsics to their registers") {
  for (const auto id : {IntrinsicId::IsArray, IntrinsicId::ArrayGetObject}) {
    BytecodeBuilder code;
    code.emitI32Const(1, 0);
    code.emitI32Const(2, 0);
    code.emitIntrinsic(intrinsic(id), id == IntrinsicId::IsArray ? 1 : 2);
    code.emitI32Const(0, 0);
    code.emitRet(0);
    auto fn = buildFunction("main", 3, 0, code);
    fn.regTypes.assign(3, VmValueType::I32);   // r1 is no reference
    auto module = buildModule({std::move(fn)}, 0);
    module.stringPool = {"test"};
    std::string error;
    CHECK_FALSE(verify(module, &error));
    INFO(error);
    CHECK(error.find(id == IntrinsicId::IsArray ? "is_array" : "array_get_object") != std::string::npos);
  }
}
