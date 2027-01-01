// Runtime field lookup, on both VM targets.
#include "doctest.h"
#include "support/interface_main_fixture.h"
#include "runtime/vm/intrinsics/box_intrinsics.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/vm_unwind.h"

namespace {
using namespace caldril::vm;
using namespace caldril::vm::test;

ModuleImage row(Main& main) {
  main.code.emitI32Const(12, 0);
  main.code.emitRet(12);
  auto image = withMain(main);
  auto& layout = image.rmodTypeLayouts[0];
  layout.size = 12;
  layout.access = 7;
  layout.referenceOffsets = {4};
  layout.fields = {
      {4, 4, 4, true, false, kIfaceString, 11, 1, 0x80000000u, true},
      {8, 4, 4, false, false, kIfaceI32}};
  return image;
}

// spec: INTRINSIC-015, TS-RECORD-004(15)
TEST_CASE("layout lookup distinguishes undefined from absent and sees later writes") {
  Main main;
  main.typeHere(kIfaceC);
  main.code.emitNewObj(5);
  main.code.emitStringConst(6, 11);
  const auto lookup = [&](IntrinsicId id, bool inherited = false) {
    main.code.emitMov(1, 5);
    main.code.emitMov(2, 6);
    if (id == IntrinsicId::LayoutHas) {
      main.code.emitBoolConst(11, inherited);
      main.code.emitMov(3, 11);
    }
    main.code.emitIntrinsic(intrinsic(id), id == IntrinsicId::LayoutHas ? 3 : 2);
  };
  lookup(IntrinsicId::LayoutHas);
  expect(main, false, 1);
  main.code.emitI32Const(12, INT32_MIN);
  main.code.emitStField(5, 1, 12);
  lookup(IntrinsicId::LayoutHas, true);
  expect(main, true, 2);
  lookup(IntrinsicId::LayoutRead);
  main.code.emitMov(7, 0);
  main.code.emitI32Const(8, 0);
  main.code.emitI32Eq(11, 7, 8);
  main.code.emitMov(0, 11);
  expect(main, true, 3);
  main.code.emitI32Const(12, 0);
  main.code.emitStField(5, 1, 12);
  main.code.emitStField(5, 0, 6);
  lookup(IntrinsicId::LayoutHas);
  expect(main, true, 4);
  lookup(IntrinsicId::LayoutRead);
  main.code.emitMov(7, 0);
  main.code.emitI32Eq(11, 7, 6);
  main.code.emitMov(0, 11);
  expect(main, true, 5);
  const auto result = run(row(main));
  INFO(result.trapMsg);
  REQUIRE_FALSE(result.trapped);
  CHECK(result.value == 0);
}

// spec: VM-LOAD-019, VM-CAP-002
TEST_CASE("layout lookup refuses malformed names storage and presence at load") {
  Main main;
  auto image = row(main);
  auto& layout = image.rmodTypeLayouts[0];
  auto& field = layout.fields[0];
  SUBCASE("multiple bits") { field.presenceMask = 3; }
  SUBCASE("missing word") { field.presenceField = 2; }
  SUBCASE("reference word") { field.presenceField = 0; }
  SUBCASE("capability") { field.isCapability = true; }
  SUBCASE("integer advertised as reference") { field.typeIndex = kIfaceI32; }
  SUBCASE("missing name") { field.outputNameSid = UINT32_MAX; }
  SUBCASE("GC offset") { layout.referenceOffsets[0] = 8; }
  SUBCASE("no permission") { layout.access = 0; }
  SUBCASE("unknown flags") { layout.access = 128; }
  const auto result = run(image);
  INFO(result.trapMsg);
  CHECK(result.trapped);
}

// spec: VM-VAL-003, INTRINSIC-015
TEST_CASE("layout lookup traps on stale receivers and unsupported reads") {
  for (const auto id : {IntrinsicId::LayoutSupports, IntrinsicId::LayoutRead, IntrinsicId::LayoutHas}) {
    BytecodeBuilder code;
    code.emitI32Const(1, 0x400005); // slot one, wrong generation
    code.emitI32Const(2, 1);
    code.emitI32Const(3, 0);
    code.emitIntrinsic(intrinsic(id), id == IntrinsicId::LayoutHas ? 3 : 2);
    code.emitRet(0);
    auto module = buildModule({buildFunction("main", 4, 0, code)}, 0);
    module.stringPool = {"test"};
    const auto result = exec(module, 0);
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::InvalidHandle);
  }
  Main main;
  main.typeHere(kIfaceD);
  main.code.emitNewObj(5);
  main.code.emitStringConst(6, 11);
  main.code.emitMov(1, 5);
  main.code.emitMov(2, 6);
  main.code.emitIntrinsic(intrinsic(IntrinsicId::LayoutRead), 2);
  const auto result = run(row(main));
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::TypeMismatch);
}

// spec: INTRINSIC-015, VM-GC-011(2)
ModuleImage writableRow(Main& main) {
  auto image = row(main);
  auto& layout = image.rmodTypeLayouts[0];
  RmodTypeRecord array{};
  array.kind = RmodTypeKind::Array;
  array.element = {kIfaceString, RmodNullability::NonNullable};
  const auto order = static_cast<uint32_t>(image.rmodTypes.size());
  image.rmodTypes.push_back(array);
  layout.access |= 16;
  layout.fields[0].typeIndex = kIfaceObject;
  layout.fields[0].writePrefix = 2;
  layout.fields.push_back({12, 4, 4, true, false, kIfaceString, 9});
  layout.fields.push_back({16, 4, 4, true, false, order});
  layout.referenceOffsets = {4, 12, 16};
  layout.size = 20;
  layout.orderField = 3;
  return image;
}

void writeField(Main& main, int32_t ordinal, uint16_t value) {
  main.code.emitMov(1, 5);
  main.code.emitMov(3, value);
  main.code.emitI32Const(12, ordinal);
  main.code.emitMov(2, 12);
  main.code.emitIntrinsic(intrinsic(IntrinsicId::LayoutWrite), 3);
}

// spec: TS-RECORD-004(14), VM-GC-003(2)
TEST_CASE("layout write retains the receiver value and fresh order across every allocation") {
  Main main;
  main.typeHere(kIfaceC);
  main.code.emitNewObj(5);
  main.code.emitStringConst(6, 11);
  writeField(main, 0, 6);
  main.code.emitLdField(7, 5, 0);
  main.code.emitI32Eq(11, 6, 7);
  main.code.emitMov(0, 11);
  expect(main, true, 1);
  main.code.emitLdField(8, 5, 3);
  main.code.emitI32Const(9, 0);
  writeField(main, 0, 9);
  main.code.emitLdField(10, 5, 3);
  main.code.emitI32Eq(11, 8, 10);
  main.code.emitMov(0, 11);
  expect(main, true, 2);
  main.code.emitMov(1, 5);
  main.code.emitMov(2, 6);
  main.code.emitBoolConst(11, false);
  main.code.emitMov(3, 11);
  main.code.emitIntrinsic(intrinsic(IntrinsicId::LayoutHas), 3);
  expect(main, true, 3);
  for (int32_t i = 0; i < 2; ++i) {
    main.code.emitMov(1, 8);
    main.code.emitI32Const(12, i);
    main.code.emitMov(2, 12);
    main.code.emitIntrinsic(intrinsic(IntrinsicId::ArrayGetObject), 2);
    main.code.emitMov(7, 0);
    main.code.emitStringConst(6, i == 0 ? 9 : 11);
    equals(main, kIfaceString, 7, 6);
    expect(main, true, 4 + i);
  }
  std::vector<ModuleImage> images{writableRow(main)};
  pinLinkerFixtures(images);
  VmConfig config{};
  config.gcAllocThreshold = 1;
  const auto result = exec(images[0], 0, config);
  INFO(result.trapMsg);
  REQUIRE_FALSE(result.trapped);
  CHECK(result.value == 0);
}

// spec: VM-LOAD-019, RMOD-SECTIONS-007
TEST_CASE("layout write rejects incomplete authority and narrower storage") {
  Main main;
  auto image = writableRow(main);
  auto& layout = image.rmodTypeLayouts[0];
  SUBCASE("no write permission") { layout.access = 7; }
  SUBCASE("no writable field") { layout.fields[0].writePrefix = 0; }
  SUBCASE("prefix beyond names") { layout.fields[0].writePrefix = 3; }
  SUBCASE("wrong value type") { layout.fields[0].typeIndex = kIfaceString; }
  SUBCASE("absent order") { layout.orderField = UINT32_MAX; }
  SUBCASE("aliased order") { layout.orderField = 0; }
  SUBCASE("wrong order type") { layout.fields[3].typeIndex = kIfaceObject; }
  CHECK(run(image).trapped);
}

// spec: INTRINSIC-015, VM-VAL-003
TEST_CASE("layout write rejects stale values and lookup-only destinations") {
  Main main;
  main.typeHere(kIfaceC);
  main.code.emitNewObj(5);
  main.code.emitI32Const(12, 0x400005);
  auto expected = TrapCode::TypeMismatch;
  SUBCASE("stale value") { writeField(main, 0, 12); expected = TrapCode::InvalidHandle; }
  SUBCASE("output only") { writeField(main, 2, 12); }
  SUBCASE("order") { writeField(main, 3, 12); }
  SUBCASE("outside") { writeField(main, -1, 12); }
  const auto result = run(writableRow(main));
  REQUIRE(result.trapped);
  CHECK(result.code == expected);
}

// spec: VM-GC-011(2), VM-CAP-006, INTRINSIC-015
TEST_CASE("layout write publishes nothing on refusal or an exhausted allocation budget") {
  VmConfig config{};
  // The receiver and the two strings fit. Publishing their array cannot.
  config.rootBudget.maxLiveAllocations = 3;
  GcMemoryManager memory(config);
  LoadedProgram program;
  ModuleImage image;
  image.stringPool = {"first", "last"};
  program.classFields.resize(2);
  auto& table = program.classFields[1];
  table.isValid = true;
  table.access = 16;
  table.writeModule = 0;
  table.orderSlot = 3;
  table.orderNames = {0, 1};
  table.fields.resize(1);
  auto& field = table.fields[0];
  field.isReference = true;
  field.slot = 1;
  field.presenceSlot = 2;
  field.presenceMask = 1;
  field.writePrefix = 2;
  field.nameRank = 1;

  const auto receiver = memory.allocObject(1, 4);
  HandleError error{};
  uint32_t index = 0;
  REQUIRE(parseObjectHandle(receiver, index, error));
  IMemoryManager::ObjectView object{};
  REQUIRE(memory.tryGetObject(index, object));
  const auto before = *object.fields;

  VmFunction function;
  VmHost host{};
  Isolate isolate{kRootIsolateId};
  Fiber fiber;
  CallFrame frame;
  frame.moduleIndex = 0;
  std::vector<CallFrame> frames;
  std::optional<VmException> pending;
  UnwindContext unwind{program, image, function, frames, pending, 0, nullptr};
  FiberTable fibers;
  std::vector<CancelSlot> cancelSlots;
  ReadyQueue runQueue;
  FiberRunResult result;
  ControlContext control{result, fiber, frame, image, function, 0, {}, {}, unwind, fibers, cancelSlots, runQueue};
  VmCell cells[] = {0, receiver, 0, 0};
  IntrinsicArgs window{intrinsic(IntrinsicId::LayoutWrite), 3, 0, cells, 4};
  ValueContext values{window, program, image, function, memory, host, isolate, {},
                      [] { return RootSetView{}; }, cells, 4};
  auto code = TrapCode::BudgetExhausted;
  SUBCASE("order allocation") {}
  SUBCASE("foreign caller") { frame.moduleIndex = 1; code = TrapCode::TypeMismatch; }
  SUBCASE("stale reference") { cells[3] = 0x400005; code = TrapCode::InvalidHandle; }
  SUBCASE("stale receiver") { cells[1] = 0x400005; code = TrapCode::InvalidHandle; }
  try {
    (void)intrinsics::LayoutWriteHandler(values, control).execute();
    FAIL("expected write refusal");
  } catch (const TrapException& trap) {
    CHECK(trap.code == code);
  }
  REQUIRE(memory.tryGetObject(index, object));
  CHECK(*object.fields == before);
}
} // namespace
