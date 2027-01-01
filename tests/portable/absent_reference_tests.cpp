// The two absent references, undefined (0) and null (4), in every place the VM
// reads one: both are accepted where a reference may be absent, both trap
// NullDeref where one is needed, and neither turns into the other.
// Portable: these run natively and in the WebAssembly build.

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "doctest.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/vm_exec_internal.h"
#include "support/interface_main_fixture.h"

namespace {

using namespace caldril::vm;
using namespace caldril::vm::test;

constexpr int32_t kAbsent[] = {kUndefinedHandle, kNullHandle};

int32_t other(int32_t absent) { return absent == kNullHandle ? kUndefinedHandle : kNullHandle; }

// Returns `failure` from main unless r`actual` holds the same handle as r`expected`.
void expectSame(Main& main, uint16_t actual, uint16_t expected, int32_t failure) {
  main.code.emitI32Eq(11, actual, expected);
  main.code.emitMov(0, 11);
  expect(main, true, failure);
}

void finish(Main& main) {
  main.code.emitI32Const(12, 0);
  main.code.emitRet(12);
}

void passes(Main& main) {
  finish(main);
  const auto result = run(withMain(main));
  INFO(result.trapMsg);
  REQUIRE_FALSE(result.trapped);
  CHECK(result.value == 0);
}

// intrinsic<witness>(r`value`) into r0.
void typed(Main& main, IntrinsicId id, uint32_t witness, uint16_t value) {
  main.constTid(4, witness);
  main.code.emitMov(1, 4);
  main.code.emitMov(2, value);
  main.code.emitIntrinsic(intrinsic(id), 2);
}

// A module of one function over class 1: field 0 an i32, field 1 a reference.
VmExecResult runBody(const std::function<void(BytecodeBuilder&)>& body) {
  BytecodeBuilder code;
  body(code);
  auto fn = buildFunction("main", 6, 0, code);
  fn.regTypes.assign(6, VmValueType::Object);
  fn.regTypes[0] = VmValueType::I32;
  auto module = buildModule({std::move(fn)}, 0);
  module.stringPool = {"test", "text"};
  module.classLayouts.resize(2);
  auto& layout = module.classLayouts[1];
  layout.isValid = true;
  layout.headerSlots = VmModule::kObjectHeaderSlots;
  layout.fieldCount = 2;
  layout.fieldIsRef = {0, 1};
  module.typeIsRef = {0, 1};
  VmConfig config;
  config.gcAllocThreshold = 1;  // collect at every allocation
  return exec(module, 0, config);
}

}  // namespace

// spec: VM-VAL-003(1)
TEST_CASE("a cast of an absent reference gives the one it was given") {
  for (const auto absent : kAbsent) {
    INFO(absent);
    Main main;
    main.code.emitI32Const(5, absent);
    int32_t failure = 1;
    for (const auto type : {kIfaceObject, kIfaceC, kIfaceI, kIfaceString}) {
      main.typeOperation(Op::CAST, 5, type);
      main.code.emitMov(6, 0);
      expectSame(main, 6, 5, failure++);
      main.typeOperation(Op::TYPE_TEST, 5, type);
      expect(main, false, failure++);
    }
    main.constTid(4, kIfaceI);
    main.code.emitMakeIface(6, 5, 4);
    expectSame(main, 6, 5, failure++);
    typed(main, IntrinsicId::ToObject, kIfaceC, 5);
    main.code.emitMov(6, 0);
    expectSame(main, 6, 5, failure++);
    main.code.emitMov(1, 5);
    main.code.emitIntrinsic(intrinsic(IntrinsicId::IsClosure), 1);
    expect(main, false, failure++);
    // A scalar has no absent value, so neither handle may become a number.
    main.typeOperation(Op::CAST, 5, kIfaceI32);
    main.code.emitMov(12, 0);
    main.code.emitI32Const(13, 0);
    main.code.emitI32Eq(11, 12, 13);
    main.code.emitMov(0, 11);
    expect(main, true, failure++);
    passes(main);
  }
}

// spec: INTRINSIC-007(3)
TEST_CASE("undefined and null are each equal to themselves and to nothing else") {
  for (const auto absent : kAbsent) {
    INFO(absent);
    Main main;
    main.typeHere(kIfaceC);
    main.code.emitNewObj(7);
    main.code.emitStringConst(8, 11);
    main.code.emitI32Const(5, absent);
    main.code.emitI32Const(6, other(absent));
    int32_t failure = 1;
    for (const auto type : {kIfaceObject, kIfaceC, kIfaceI, kIfaceString}) {
      const uint16_t present = type == kIfaceString ? 8 : 7;
      equals(main, type, 5, 5);
      expect(main, true, failure++);
      for (const uint16_t unequal : {uint16_t{6}, present}) {
        equals(main, type, 5, unequal);
        expect(main, false, failure++);
        equals(main, type, unequal, 5);
        expect(main, false, failure++);
      }
      // Both hash alike, whatever the type.
      hash(main, type, 5);
      main.code.emitMov(12, 0);
      main.code.emitI32Const(13, 0);
      main.code.emitI32Eq(11, 12, 13);
      main.code.emitMov(0, 11);
      expect(main, true, failure++);
    }
    // 4 under a scalar's witness is a number.
    main.code.emitI32Const(12, 4);
    main.code.emitI32Const(13, 0);
    equals(main, kIfaceI32, 12, 13);
    expect(main, false, failure++);
    hash(main, kIfaceI32, 12);
    main.code.emitMov(12, 0);
    main.code.emitI32Eq(11, 12, 13);
    main.code.emitMov(0, 11);
    expect(main, false, failure++);
    passes(main);
  }
}

// spec: VM-GC-005(1), VM-VAL-003(1)
TEST_CASE("a field, a register and a collection keep which absent reference it is") {
  for (const auto absent : kAbsent) {
    INFO(absent);
    const auto result = runBody([&](BytecodeBuilder& code) {
      code.emitNewObj(1, 1);
      code.emitI32Const(2, absent);
      code.emitStField(1, 1, 2);
      code.emitNewObj(3, 1);  // collects
      code.emitStField(3, 1, 1);
      code.emitNewObj(4, 1);
      code.emitLdField(5, 3, 1);
      code.emitLdField(5, 5, 1);
      code.emitI32Eq(0, 5, 2);
      code.emitRet(0);
    });
    INFO(result.trapMsg);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 1);
  }
}

// spec: VM-VAL-003(2)
TEST_CASE("using an absent reference as an object, string or array traps NullDeref") {
  using Emit = std::function<void(BytecodeBuilder&)>;
  const Emit uses[] = {
      [](BytecodeBuilder& code) { code.emitLdField(0, 1, 0); },
      [](BytecodeBuilder& code) { code.emitStField(1, 1, 2); },
      [](BytecodeBuilder& code) { code.emitStrEq(0, 1, 3); },
      [](BytecodeBuilder& code) { code.emitStrEq(0, 3, 1); },
      [](BytecodeBuilder& code) { code.emitIntrinsic(intrinsic(IntrinsicId::StringCompare), 2); },
      [](BytecodeBuilder& code) { code.emitTernary(Op::ARR_GET_I32, 0, 1, 0); },
      [](BytecodeBuilder& code) { code.emitUnary(Op::ARR_LEN_F64, 0, 1); },
  };
  for (std::size_t index = 0; index < std::size(uses); ++index) {
    for (const auto absent : kAbsent) {
      INFO(index << " with " << absent);
      const auto result = runBody([&](BytecodeBuilder& code) {
        code.emitI32Const(0, 0);
        code.emitI32Const(1, absent);
        code.emitI32Const(2, absent);
        code.emitStringConst(3, 1);
        uses[index](code);
        code.emitI32Const(0, 0);
        code.emitRet(0);
      });
      CHECK(result.trapped);
      INFO(result.trapMsg);
      CHECK(result.code == TrapCode::NullDeref);
    }
  }
}

// spec: VM-VAL-003(1), VM-VER-014(7), VM-GC-007(2)
TEST_CASE("the heap takes either absent reference and holds nothing for it") {
  GcMemoryManager memory{VmConfig{}};
  const auto text = memory.allocString("kept");
  LoadedProgram program;
  for (const auto absent : kAbsent) {
    INFO(absent);
    CHECK(memory.isLiveReference(absent));
    CHECK(memory.identityNumber(absent) == 0);
    memory.pinHandle(absent);
    memory.unpinHandle(absent);
    HandleError error{};
    CHECK(checkReferenceWrite(&memory, absent, true, error));
    CHECK(checkArrayElementClass(program, memory, 1, absent, error));
    uint32_t token = 0;
    CHECK_FALSE(parseObjectHandle(absent, token, error));
    CHECK(error.code == TrapCode::NullDeref);
    CHECK_FALSE(parseStringHandle(absent, token, error));
    CHECK(error.code == TrapCode::NullDeref);
    CHECK_FALSE(parseArrayHandle(absent, token, error));
    CHECK(error.code == TrapCode::NullDeref);
  }
  CHECK(memory.isLiveReference(text));
  // Tag 0 with any other payload is still no handle at all.
  uint32_t token = 0;
  HandleError error{};
  CHECK_FALSE(memory.isLiveReference(8));
  CHECK_FALSE(parseObjectHandle(8, token, error));
  CHECK(error.code == TrapCode::InvalidHandle);
}
