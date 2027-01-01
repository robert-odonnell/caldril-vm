#include <doctest.h>

#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/vm_exec_internal.h"
#include "support/interface_main_fixture.h"

namespace {
using namespace caldril::vm;
using namespace caldril::vm::test;

uint32_t token(int32_t handle) { return static_cast<uint32_t>(handle) >> 2; }

// spec: VM-GC-003(2)
TEST_CASE("live data in the heap reserve does not force a scan per allocation") {
  VmConfig config{};
  config.rootBudget.maxHeapBytes = 1024;
  GcMemoryManager heap(config);
  RootSetView roots{};
  roots.retainedReferences = {heap.allocString(std::string(480, 'a'))};
  REQUIRE(heap.collectionDue());
  heap.maybeCollect(roots);
  for (int i = 0; i < 3; ++i) {
    heap.allocString(std::string(32, 'b'));
    CHECK_FALSE(heap.collectionDue());
  }
  heap.allocString(std::string(32, 'b'));
  CHECK(heap.collectionDue());
}

// spec: VM-GC-003(2). Large payloads can reach the growth floor
// well before the usual number of slots. The host can fix the count.
TEST_CASE("collection weighs large payloads between slot checks") {
  VmConfig config{};
  bool automatic = true;
  SUBCASE("automatic") {}
  SUBCASE("fixed by host") {
    config.gcAllocThreshold = 33;
    automatic = false;
  }
  GcMemoryManager heap(config);
  std::string payload(3072, 'p');
  for (int i = 0; i < 31; ++i) {
    heap.allocString(payload);
    CHECK_FALSE(heap.collectionDue());
  }
  heap.allocString(payload);
  CHECK(heap.collectionDue() == automatic);
  if (!automatic) {
    heap.allocString("a");
    CHECK(heap.collectionDue());
  }
}

// spec: VM-GC-002(1), VM-GC-002(2), CONTRACT-NATIVES-008(3)
TEST_CASE("a string batch starts with its own text and element facts") {
  LoadedProgram program{};
  program.runtimeTypeKinds = {RuntimeTypeKind::Unknown, RuntimeTypeKind::Value, RuntimeTypeKind::String};
  program.runtimeTypes.resize(3);
  program.runtimeTypes[1].kind = RuntimeTypeKind::Value;
  program.runtimeTypes[2].kind = RuntimeTypeKind::String;
  program.f64TypeId = 1;
  program.stringTypeId = 2;
  GcMemoryManager heap(VmConfig{});
  RootSetView roots{};
  roots.program = &program;
  IMemoryManager::ArrayView array{};
  utf16::Text text{};
  int32_t oldString = 0, oldArray = 0;
  SUBCASE("fresh slots") {}
  SUBCASE("a scalar array and an indexed string left their slots") {
    oldString = heap.allocString("\xc3\xa9" "bcdef");
    REQUIRE(heap.tryGetStringUnits(token(oldString), text));
    REQUIRE(text.units() == 6);
    REQUIRE(utf16::unitAt(text, 2).value == 'c');
    REQUIRE(text.last->byte == 3);
    oldArray = heap.allocArray(1, false, ArrayStorage(8, 1));
    REQUIRE(heap.tryGetArray(token(oldArray), array));
    REQUIRE(elementKind(program, array) == IMemoryManager::ElementKind::Scalar);
    heap.collect(roots);
  }
  SUBCASE("a sealed array left its slot") {
    oldArray = heap.allocArray(2, true, ArrayStorage(4, 1));
    REQUIRE(heap.sealProviderArray(token(oldArray), 7));
    heap.collect(roots);
  }

  const std::size_t lengths[] = {1, 4};
  CHECK_THROWS_AS(heap.allocStringArray(2, "x\xff" "abc", lengths), TrapException);
  CHECK(heap.allocationBudget()->used == 0);
  CHECK(heap.allocationBudget()->liveAllocations == 0);
  const auto batch = heap.allocStringArray(2, "x\xc3\xa9" "ab", lengths);
  if (oldArray) {
    CHECK(refSlotIndex(token(batch)) == refSlotIndex(token(oldArray)));
    CHECK_FALSE(heap.tryGetArray(token(oldArray), array));
  }
  REQUIRE(heap.tryGetArray(token(batch), array));
  CHECK(elementKind(program, array) == classifyElement(program, array.elemTypeId));
  const auto first = array.items->get(0);
  if (oldString) {
    CHECK(refSlotIndex(token(first)) == refSlotIndex(token(oldString)));
    CHECK_FALSE(heap.tryGetStringUnits(token(oldString), text));
  }
  REQUIRE(heap.tryGetStringUnits(token(first), text));
  CHECK(text.bytes == "x");
  CHECK(text.units() == 1);
  CHECK(text.last->unit == 0);
  CHECK(text.last->byte == 0);

  IMemoryManager::ArrayViewMut writable{};
  REQUIRE(heap.tryGetArrayMut(token(batch), writable));
  HandleError error{};
  if (oldString)
    CHECK_FALSE(storeArrayElement(program, heap, writable, 0, oldString, error));
  CHECK(array.items->get(0) == first);
  REQUIRE(storeArrayElement(program, heap, writable, 0, array.items->get(1), error));
  roots.retainedReferences.push_back(batch);
  heap.collect(roots);
  REQUIRE(heap.tryGetArray(token(batch), array));
  REQUIRE(heap.tryGetStringUnits(token(array.items->get(0)), text));
  CHECK(text.units() == 3);
  CHECK(utf16::unitAt(text, 2).value == 'b');
  CHECK_FALSE(heap.tryGetStringUnits(token(first), text));
}

// spec: VM-GC-003(2), VM-GC-006(1)
TEST_CASE("replacing an interface box collects its predecessors and keeps the target") {
  for (auto op : {Op::MAKE_IFACE, Op::CAST, Op::CAST_NONNULL}) {
    Main main;
    main.typeHere(kIfaceC);
    main.code.emitNewObj(5);
    main.constTid(4, kIfaceI);
    for (int i = 0; i < 100; ++i) {
      if (op == Op::MAKE_IFACE) {
        main.code.emitMakeIface(6, 5, 4);
      } else {
        main.typeHere(kIfaceI);
        main.patches.back().destination.operandOrdinal = 2;
        main.code.emitTypeOperation(op, 6, 5);
      }
    }
    // Leave only the box pointing at the original C across the next collection.
    main.typeHere(kIfaceC);
    main.code.emitNewObj(5);
    main.typeOperation(Op::TYPE_TEST, 6, kIfaceC);
    expect(main, true, 1);
    main.code.emitI32Const(12, 42);
    main.code.emitRet(12);
    std::vector<ModuleImage> images{withMain(main)};
    pinLinkerFixtures(images);
    for (auto limit : {10240u, 1024u, 64u}) {
      CAPTURE(static_cast<int>(op));
      CAPTURE(limit);
      VmConfig config{};
      config.gcAllocThreshold = 1;
      config.rootBudget.maxHeapBytes = limit;
      const auto result = exec(images[0], 0, config);
      INFO(result.trapMsg);
      if (limit == 64) {
        CHECK(result.trapped);
        CHECK(result.code == TrapCode::BudgetExhausted);
      } else {
        CHECK_FALSE(result.trapped);
        CHECK(result.value == 42);
      }
    }
  }
}
// spec: VM-GC-003(2)
TEST_CASE("a small heap checks pressure only after publication and respects the host threshold") {
  VmConfig config{};
  config.rootBudget.maxHeapBytes = 100;
  for (const auto threshold : {0, 3}) {
    config.gcAllocThreshold = threshold;
    GcMemoryManager heap(config);
    RootSetView roots{};
    auto first = heap.allocString("abc");
    roots.retainedReferences = {first};
    heap.maybeCollect(roots);
    heap.allocString("abc");
    heap.maybeCollect(roots);
    if (threshold) {
      CHECK(heap.allocationBudget()->used == 70);
      CHECK_THROWS_AS(heap.allocString("abc"), TrapException);
    } else {
      CHECK(heap.allocationBudget()->used == 35);
      auto third = heap.allocString("abc");
      roots.retainedReferences.push_back(third);
      heap.maybeCollect(roots);
      CHECK_THROWS_AS(heap.allocString("abc"), TrapException);
    }
  }
}

// spec: INTRINSIC-ARRAY-009(3), VM-CAP-008(6)
TEST_CASE("shrinking an array returns backing space and a failed copy leaves aliases unchanged") {
  VmConfig config{};
  config.rootBudget.maxHeapBytes = 100000;
  GcMemoryManager heap(config);
  const auto id = token(heap.allocArray(1, false, ArrayStorage(4, 24000)));
  IMemoryManager::ArrayView alias{};
  REQUIRE(heap.tryGetArray(id, alias));
  CHECK_THROWS_AS(heap.truncateArray(id, 2000), TrapException);
  CHECK(alias.items->size() == 24000);
  CHECK(heap.allocationBudget()->used == 96032);
  REQUIRE(heap.truncateArray(id, 400));
  CHECK(alias.items->reservedBytes() == 3200);
  REQUIRE(heap.appendArray(id, *alias.items));
  CHECK(alias.items->size() == 800);
  REQUIRE(heap.truncateArray(id, 0));
  CHECK(alias.items->reservedBytes() == 0);
  CHECK(heap.allocationBudget()->used == 32);
  for (int i = 0; i < 3; ++i) {
    REQUIRE(heap.appendArray(id, ArrayStorage(4, 24000)));
    CHECK_THROWS_AS(heap.appendElement(id, 1), TrapException);
    CHECK(alias.items->size() == 24000);
    REQUIRE(heap.truncateArray(id, 0));
  }
}

// spec: VM-CAP-008(6). Restoring the logical charge alone would
// admit the second array while the first still holds its old storage.
TEST_CASE("a restored array returns its backing reservation on sweep or emptying") {
  VmConfig config{};
  config.rootBudget.maxHeapBytes = 70000;
  GcMemoryManager source(config), restored(config);
  const auto handle = source.allocArray(1, false, ArrayStorage(4, 15000));
  REQUIRE(source.truncateArray(token(handle), 1000));
  auto snapshot = source.takeInitializationHeap();
  restored.allocationBudget()->chargeBatch(4032, 1);
  restored.installInitializationHeap(std::move(snapshot));
  CHECK_THROWS_AS(restored.allocArray(1, false, ArrayStorage(4, 3000)), TrapException);
  CHECK(restored.allocationBudget()->used == 4032);
  CHECK(restored.allocationBudget()->liveAllocations == 1);
  SUBCASE("sweep") { restored.collect({}); }
  SUBCASE("truncate") { REQUIRE(restored.truncateArray(token(handle), 0)); }
  CHECK_NOTHROW(restored.allocArray(1, false, ArrayStorage(4, 15000)));
}

// spec: VM-GC-006(1)
TEST_CASE("a uniform page is read again after every change") {
  GcMemoryManager heap(VmConfig{});
  auto first = heap.allocString("first");
  auto array = heap.allocArray(1, true, ArrayStorage(std::vector<int32_t>(513, first)));
  RootSetView roots{};
  roots.retainedReferences = {array};
  heap.collect(roots);
  IMemoryManager::ArrayViewMut view{};
  REQUIRE(heap.tryGetArrayMut(token(array), view));
  auto second = heap.allocString("second");
  view.items->set(255, second);
  heap.collect(roots);
  std::string_view text;
  CHECK(heap.tryGetString(token(second), text));
  CHECK(heap.tryGetString(token(first), text));
  for (std::size_t i = 0; i < view.items->size(); ++i)
    view.items->set(i, second);
  heap.collect(roots);
  CHECK_FALSE(heap.tryGetString(token(first), text));
  CHECK(heap.tryGetString(token(second), text));
  REQUIRE(heap.truncateArray(token(array), 0));
  heap.collect(roots);
  CHECK_FALSE(heap.tryGetString(token(second), text));
}
} // namespace
