// Async scaling (VM-FIBER-012): a program that starts far more fibers, one
// after another, than a 16-bit count could name. The suite runs in the native build and, under Node, in the
// WebAssembly build (eng/build-wasm.sh --test), so both machines are held to
// the same cases.

#include <cstdint>

#include "doctest.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace {

using namespace caldril::vm;

constexpr int32_t kFibers = 100'000;

constexpr uint32_t kCellClass = 1; // one i32 field

void addCellClass(ModuleImage& module) {
  module.classLayouts.resize(2);
  auto& layout = module.classLayouts[kCellClass];
  layout.isValid = true;
  layout.headerSlots = VmModule::kObjectHeaderSlots;
  layout.fieldCount = 1;
  layout.fieldIsRef = {0};
  module.typeIsRef = {0, 1};
}

// Registers: r0 result, r1 the argument, r2 the cell, r3 i, r4 the limit,
// r5 the count, r6 one, r7 a condition.
VmFunction loopFunction(const char* name, BytecodeBuilder& code) {
  auto fn = test::buildFunction(name, 8, 0, code);
  fn.regTypes = {VmValueType::I32, VmValueType::Handle, VmValueType::Object,
                 VmValueType::I32, VmValueType::I32, VmValueType::I32,
                 VmValueType::I32, VmValueType::Bool};
  return fn;
}

// for (i = 0; i < limit; ++i) { body } then return r5.
template <class Body>
void emitCountedLoop(BytecodeBuilder& code, int32_t limit, Body body) {
  code.emitI32Const(3, 0);
  code.emitI32Const(4, limit);
  code.emitI32Const(5, 0);
  code.emitI32Const(6, 1);
  const auto loop = code.newLabel();
  const auto done = code.newLabel();
  code.bind(loop);
  code.emitI32Lt(7, 3, 4);
  code.emitBrFalse(7, done);
  body();
  code.emitI32Add(3, 3, 6);
  code.emitBr(loop);
  code.bind(done);
}

} // namespace

// spec: VM-FIBER-012(1)
TEST_CASE("a hundred thousand sequential spawns and joins run") {
  // The child returns its cell's value; main spawns one child per iteration
  // with a fresh cell, joins it, and counts the results that match.
  BytecodeBuilder childCode;
  childCode.emitLdLocal(1, 0);
  childCode.emitLdField(0, 1, 0);
  childCode.emitRet(0);
  auto child = test::buildFunction("child", 2, 1, childCode, 1);
  child.regTypes = {VmValueType::I32, VmValueType::Object};
  child.localTypes = {VmValueType::Object};

  BytecodeBuilder main;
  emitCountedLoop(main, kFibers, [&] {
    main.emitNewObj(2, kCellClass);
    main.emitStField(2, 0, 3);
    main.emitMov(1, 2);
    main.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberSpawn), 1);
    main.emitMov(1, 0);
    main.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberAwait), 1);
    const auto mismatch = main.newLabel();
    main.emitI32Eq(7, 0, 3);
    main.emitBrFalse(7, mismatch);
    main.emitI32Add(5, 5, 6);
    main.bind(mismatch);
  });
  main.emitRet(5);
  auto module = test::buildModule({child, loopFunction("main", main)}, 1);
  addCellClass(module);
  module.closures.push_back(ModuleClosureInfo{kCellClass, 0});

  const auto result = exec(module, 1);
  INFO(result.trapMsg);
  REQUIRE_FALSE(result.trapped);
  CHECK(result.value == kFibers);
}

