#include <doctest.h>
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/module_loader.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/isolate/execution_context.h"
#include "runtime/vm/intrinsics/isolate_intrinsics.h"
#include "runtime/vm/natives/natives.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"
using namespace caldril::vm;

// spec: VM-CAP-006, VM-EXEC-013
TEST_CASE("recursive calls trap at a portable depth") {
  BytecodeBuilder code;
  code.emitCall(0);
  code.emitRet(0);
  auto module = test::buildModule({test::buildFunction("recursive", 1, 0, code)}, 0);
  VmConfig config;
  config.rootBudget.maxCallDepth = 16;
  const auto result = exec(module, 0, config);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::BudgetExhausted);
  CHECK(result.trapMsg.find("call depth budget exhausted") != std::string::npos);
}

// spec: VM-CAP-006
TEST_CASE("heap and single allocations fail before mutation and collection returns bytes") {
  VmConfig config;
  config.rootBudget.maxHeapBytes = 128;
  config.rootBudget.maxSingleAllocationBytes = 96;
  GcMemoryManager heap(config);
  auto budget = heap.allocationBudget();
  heap.allocString(std::string(32, 'x'));
  CHECK(budget->used == 64);
  try {
    constexpr char oversized[] = "xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx";
    heap.allocString(std::string_view(oversized, 65));
    FAIL("single allocation unexpectedly succeeded");
  } catch (const TrapException& error) {
    CHECK(error.code == TrapCode::BudgetExhausted);
    CHECK(error.reason == "single allocation byte budget exhausted");
  }
  CHECK(budget->used == 64);
  heap.allocObject(1, 8);
  CHECK(budget->used == 128);
  try {
    heap.allocObject(1, 0);
    FAIL("heap allocation unexpectedly succeeded");
  } catch (const TrapException& error) {
    CHECK(error.code == TrapCode::BudgetExhausted);
    CHECK(error.reason == "heap byte budget exhausted");
  }
  CHECK(budget->used == 128);
  heap.collect(RootSetView{});
  CHECK(budget->used == 0);
  CHECK_NOTHROW(heap.allocString("reused"));
}

// spec: VM-CAP-006
TEST_CASE("array backing storage is checked before constructing a large vector") {
  VmConfig config;
  config.rootBudget.maxSingleAllocationBytes = 1024;
  GcMemoryManager heap(config);
  AllocationScope scope(heap.allocationBudget().get());
  CHECK_THROWS_AS(ArrayStorage(8, 1000000), TrapException);
  CHECK(heap.allocationBudget()->used == 0);
}

// spec: VM-CAP-006
TEST_CASE("child heap quotas are reserved before either sibling allocates") {
  BudgetLimits limits;
  limits.maxHeapBytes = 128;
  auto root = std::make_shared<Budget>(nullptr, limits);
  limits.maxHeapBytes = 48;
  auto first = std::make_shared<Budget>(root, limits);
  auto second = std::make_shared<Budget>(root, limits);
  CHECK(root->used(BudgetResource::HeapBytes) == 96);
  CHECK(first->charge(BudgetResource::HeapBytes, 48));
  CHECK(second->charge(BudgetResource::HeapBytes, 48));
  CHECK_FALSE(first->charge(BudgetResource::HeapBytes, 1));
  CHECK_FALSE(second->charge(BudgetResource::HeapBytes, 1));
  CHECK(root->used(BudgetResource::HeapBytes) == 96);
  first->release(BudgetResource::HeapBytes, 48);
  second->release(BudgetResource::HeapBytes, 48);
  first.reset();
  CHECK(root->used(BudgetResource::HeapBytes) == 48);
  second.reset();
  CHECK(root->used(BudgetResource::HeapBytes) == 0);
}


// spec: VM-CAP-006
TEST_CASE("depth budget traps point at a nonzero call instruction") {
  BytecodeBuilder code;
  code.emitI32Const(0, 1);
  const auto callPc = uint32_t{7};
  code.emitCall(0);
  code.emitRet(0);
  auto module = test::buildModule({test::buildFunction("recursive", 1, 0, code)}, 0);
  VmConfig config;
  config.rootBudget.maxCallDepth = 2;
  auto result = exec(module, 0, config);
  REQUIRE(result.trapped);
  REQUIRE_FALSE(result.stack.empty());
  CHECK(result.stack.front().pc == callPc);
}


// spec: VM-CAP-006
TEST_CASE("completed children discard execution storage before publishing") {
  BytecodeBuilder code;
  code.emitLdLocal(0, 0);
  code.emitRet(0);
  auto module = test::buildModule({test::buildFunction("child", 1, 1, code, 1)}, 0);
  std::vector<ModuleImage> images{module};
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));
  auto registry = std::make_shared<IsolateRegistry>();
  IsolateConfig config;
  config.program = &program;
  config.isolates = registry;
  config.contexts = makeMachineDrivenExecutionContexts();
  config.budget = std::make_shared<Budget>(nullptr, BudgetLimits{});
  auto id = registry->createStartedIsolate(config, ByteVec{std::vector<uint8_t>{1,2,3}});
  auto child = registry->get(id);
  REQUIRE(child->beginMachineDrive());
  uint64_t used = 0;
  child->driveSlice(100, used);
  child->endMachineDrive();
  CHECK(child->isDone());
  CHECK(child->exit().ok);
  CHECK(child->exit().result.bytes == std::vector<uint8_t>{1,2,3});
  CHECK_FALSE(child->machineDriveStarted());
  CHECK(config.budget->used(BudgetResource::HeapBytes) == 3);
  registry->shutdown();
}

// spec: VM-CAP-006
TEST_CASE("preparation budget failures preserve the VM trap in every drive") {
  BytecodeBuilder code;
  code.emitLdLocal(0, 0);
  code.emitRet(0);
  auto module = test::buildModule({test::buildFunction("child", 1, 1, code, 1)}, 0);
  std::vector<ModuleImage> images{module};
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));
  for (bool driven : {true, false}) {
#ifdef __EMSCRIPTEN__
    if (!driven) continue;
#endif
    auto registry = std::make_shared<IsolateRegistry>();
    IsolateConfig config;
    config.program = &program;
    config.isolates = registry;
    config.contexts = driven ? makeMachineDrivenExecutionContexts() : makeThreadExecutionContexts();
    BudgetLimits limits;
    limits.maxSingleAllocationBytes = 16;
    config.budget = std::make_shared<Budget>(nullptr, limits);
    auto id = registry->createStartedIsolate(config, ByteVec{std::vector<uint8_t>{1,2,3}});
    auto child = registry->get(id);
    if (driven) {
      CHECK_NOTHROW(child->beginMachineDrive());
      child->endMachineDrive();
    }
    child->join();
    CHECK(child->isDone());
    CHECK_FALSE(child->exit().ok);
    CHECK(child->exit().code == TrapCode::BudgetExhausted);
    CHECK(child->exit().trapMessage == "BudgetExhausted: single allocation byte budget exhausted");
    registry->shutdown();
  }
}

// spec: VM-CAP-006
TEST_CASE("array buffers reserve the heap before constructing storage") {
  VmConfig config;
  config.rootBudget.maxHeapBytes = 64;
  config.rootBudget.maxSingleAllocationBytes = 1024;
  GcMemoryManager heap(config);
  AllocationScope scope(heap.allocationBudget().get());
  CHECK_THROWS_AS(ArrayStorage(1, 33), TrapException);
  CHECK(heap.allocationBudget()->used == 0);
  {
    ArrayStorage storage(1, 32);
    CHECK(heap.allocationBudget()->used == 64);
  }
  CHECK(heap.allocationBudget()->used == 0);
}

// spec: VM-CAP-006
TEST_CASE("default live allocation count is explicit before handle slot exhaustion") {
  GcMemoryManager heap(VmConfig{});
  bool trapped = false;
  try {
    for (uint32_t i = 0; i <= BudgetLimits{}.maxLiveAllocations; ++i) heap.allocObject(1, 0);
  } catch (const TrapException& error) {
    trapped = error.code == TrapCode::BudgetExhausted &&
              error.reason == "live allocation count budget exhausted";
  }
  CHECK(trapped);
}


// spec: VM-CAP-006, VM-ISO-002(1)
TEST_CASE("mailbox payload charges follow enqueue receive rejection and copies") {
  VmConfig config;
  config.rootBudget.maxHeapBytes = 256;
  GcMemoryManager heap(config);
  LoadedProgram program;
  program.u8TypeId = 1;
  program.typeIsRef = {0,0};
  auto handle = allocByteArray(heap, program, std::vector<uint8_t>(16, 7));
  auto budget = heap.allocationBudget();
  const auto initial = budget->used;
  Isolate destination(9);
  auto port = destination.createPort(1);
  {
    ByteVec bytes;
    HandleError error;
    REQUIRE(intrinsics::arrayToByteVec(heap, program, handle, bytes, error));
    CHECK(budget->used == initial + 16);
    {
      ByteVec copied = bytes;
      CHECK(budget->used == initial + 32);
    }
    CHECK(destination.post(Message::makeBytes(port, std::move(bytes))));
    CHECK(budget->used == initial + 16);
    ByteVec rejected;
    REQUIRE(intrinsics::arrayToByteVec(heap, program, handle, rejected, error));
    CHECK_FALSE(destination.post(Message::makeBytes(port, std::move(rejected))));
    CHECK(budget->used == initial + 16);
    destination.processInbound();
    {
      auto received = destination.takeMessage(port);
      REQUIRE(received);
      CHECK(received->bytes.bytes.size() == 16);
      CHECK(budget->used == initial + 16);
    }
    CHECK(budget->used == initial);
    ByteVec abandoned;
    REQUIRE(intrinsics::arrayToByteVec(heap, program, handle, abandoned, error));
    REQUIRE(destination.post(Message::makeBytes(port, std::move(abandoned))));
    CHECK(budget->used == initial + 16);
    destination.destroyPort(port);
    CHECK(budget->used == initial);
  }
}


// spec: VM-CAP-006
TEST_CASE("live allocation counts combine all kinds and collection returns slots") {
  VmConfig config;
  config.rootBudget.maxLiveAllocations = 3;
  GcMemoryManager heap(config);
  heap.allocString("one");
  heap.allocObject(1, 0);
  heap.allocArray(1, false, ArrayStorage(1, 0));
  CHECK(heap.allocationBudget()->liveAllocations == 3);
  CHECK_THROWS_AS(heap.allocString("four"), TrapException);
  CHECK(heap.allocationBudget()->liveAllocations == 3);
  heap.collect(RootSetView{});
  CHECK(heap.allocationBudget()->liveAllocations == 0);
  CHECK_NOTHROW(heap.allocObject(1, 0));
  CHECK(heap.allocationBudget()->peakLiveAllocations == 3);
}


namespace {
int32_t allocHostObject(GcMemoryManager& heap, uint32_t library, uint32_t id) {
  const auto handle = heap.allocObject(kHostObjectTypeId, HostObjectLayout::Slots);
  uint32_t index = 0;
  HandleError error;
  REQUIRE(parseObjectHandle(handle, index, error));
  IMemoryManager::ObjectViewMut view;
  REQUIRE(heap.tryGetObjectMut(index, view));
  (*view.fields)[HostObjectLayout::LibrarySlot] = static_cast<int32_t>(library);
  (*view.fields)[HostObjectLayout::IdLowSlot] = static_cast<int32_t>(id);
  (*view.fields)[HostObjectLayout::IdHighSlot] = 0;
  return handle;
}
} // namespace

// spec: VM-NATIVE-006(1)
TEST_CASE("host results use the declared return type's reference storage") {
  GcMemoryManager heap(VmConfig{});
  const auto handle = allocHostObject(heap, 3, 17);
  ModuleImage image;
  image.rmodFunctions.resize(1);
  LoadedProgram program;
  program.modules.resize(1);
  program.modules[0].image = &image;
  program.modules[0].rmodTypeRuntimeIds = {1, 2};
  program.typeIsRef = {0, 1, 0};
  for (const auto builtin : {RmodBuiltInType::Object, RmodBuiltInType::Int32}) {
    RmodTypeRecord declared;
    declared.kind = RmodTypeKind::BuiltIn;
    declared.builtInKind = builtin;
    image.rmodTypes.push_back(declared);
  }

  for (const uint32_t returnType : {0, 1}) {
    image.rmodFunctions[0].signature.returnType.typeIndex = returnType;
    VmExecResult result;
    result.returnCell = handle;
    noteHostResult(program, FuncRef{0, 0}, heap, result);
    CHECK(result.hasHostResult == (returnType == 0));
    if (result.hasHostResult) {
      CHECK(result.hostResultLibrary == 3);
      CHECK(result.hostResultId == 17);
    }
  }
}

// spec: VM-CAP-006
// A host finaliser runs while the collector is sweeping. Allocating from it
// could grow the slot vectors under the sweep, and collecting from it could
// reclaim the same slot twice; both are refused or deferred instead.
TEST_CASE("host finalisers cannot grow the heap or reenter a collection") {
  GcMemoryManager heap(VmConfig{});
  auto budget = heap.allocationBudget();
  int calls = 0;
  bool allocationRefused = false;
  heap.setHostObjectFinalizer([&](uint32_t, uint64_t) {
    if (++calls > 8) return;  // See the bounded finaliser below.
    try {
      for (int i = 0; i < 4096; ++i)
        heap.allocObject(1, 1);
    } catch (const TrapException& error) {
      allocationRefused = error.code == TrapCode::InvalidHandle;
    }
    heap.collect(RootSetView{});
  });
  allocHostObject(heap, 1, 7);
  heap.collect(RootSetView{});
  CHECK(calls == 1);
  CHECK(allocationRefused);
  CHECK(budget->liveAllocations == 0);
  CHECK(budget->used == 0);
  // The heap still allocates and collects normally afterwards.
  allocHostObject(heap, 1, 8);
  CHECK(budget->liveAllocations == 1);
  heap.collect(RootSetView{});
  CHECK(calls == 2);
  CHECK(budget->liveAllocations == 0);
  CHECK(budget->used == 0);
}

// spec: VM-CAP-006
TEST_CASE("a finaliser that only reenters collection is counted once") {
  GcMemoryManager heap(VmConfig{});
  auto budget = heap.allocationBudget();
  int calls = 0;
  heap.setHostObjectFinalizer([&](uint32_t, uint64_t) {
    // Bounded so that a sweep which re-finalises a still-live slot reports
    // the repeated calls instead of overflowing the stack.
    if (++calls > 8) return;
    heap.collect(RootSetView{});
  });
  allocHostObject(heap, 1, 7);
  allocHostObject(heap, 1, 9);
  heap.collect(RootSetView{});
  INFO("finaliser calls: " << calls << ", live count: " << budget->liveAllocations
       << ", bytes: " << budget->used);
  CHECK(calls == 2);
  CHECK(budget->liveAllocations == 0);
  CHECK(budget->used == 0);
}

// spec: VM-CAP-006
TEST_CASE("finalisers run at heap destruction cannot allocate into the dying heap") {
  int calls = 0;
  bool allocationRefused = false;
  {
    GcMemoryManager heap(VmConfig{});
    heap.setHostObjectFinalizer([&](uint32_t, uint64_t) {
      ++calls;
      try {
        for (int i = 0; i < 4096; ++i)
          heap.allocObject(1, 1);
      } catch (const TrapException& error) {
        allocationRefused = error.code == TrapCode::InvalidHandle;
      }
    });
    allocHostObject(heap, 1, 7);
    allocHostObject(heap, 1, 8);
  }
  CHECK(calls == 2);
  CHECK(allocationRefused);
}

// VM-CAP-008(3), VM-CAP-008(4)
TEST_CASE("slot admission preserves partial peaks and releases a retired child quota") {
  VmConfig config;
  config.rootBudget.maxSingleAllocationBytes = 64;
  config.rootBudget.maxLiveAllocations = 2;
  GcMemoryManager heap(config);
  auto budget = heap.allocationBudget();
  auto parent = std::make_shared<Budget>(nullptr, config.rootBudget);
  BudgetLimits limits;
  limits.maxHeapBytes = 80;
  auto child = std::make_shared<Budget>(parent, limits);
  budget->attach(child);
  constexpr auto bytes = BudgetResource::HeapBytes;
  const auto refused = [&](std::size_t size, const char* reason) {
    try {
      heap.allocString(std::string(size, 'x'));
      FAIL("allocation succeeded");
    } catch (const TrapException& error) {
      CHECK(error.code == TrapCode::BudgetExhausted);
      CHECK(error.reason == reason);
    }
  };
  refused(33, "single allocation byte budget exhausted");
  CHECK(budget->liveAllocations == 0);
  CHECK(budget->peakLiveAllocations == 1);
  CHECK(budget->peak == 0);
  heap.allocObject(1, 4);
  refused(1, "heap byte budget exhausted");
  CHECK(budget->liveAllocations == 1);
  CHECK(budget->peakLiveAllocations == 2);
  CHECK(budget->peak == 48);
  CHECK(child->used(bytes) == 48);
  CHECK(parent->used(bytes) == 80);
  heap.allocString("");
  refused(33, "live allocation count budget exhausted");
  CHECK(budget->peakLiveAllocations == 2);
  CHECK(budget->peak == 80);
  child->retireHeapQuota();
  heap.collect({});
  CHECK(child->used(bytes) == 0);
  CHECK(parent->used(bytes) == 0);
  refused(1, "heap byte budget exhausted");
  CHECK(budget->used == 0);
  CHECK(budget->liveAllocations == 0);
  CHECK(parent->used(bytes) == 0);
}

// VM-CAP-008(4), VM-GC-003(1)
TEST_CASE("slot rollback after admission and failed array transfer leave no charge") {
  VmConfig config;
  config.rootBudget.maxLiveAllocations = 1;
  GcMemoryManager heap(config);
  auto budget = heap.allocationBudget();
  {
    PreparationWork probe;
    PreparationWork::debit(PreparationWork::limit);
    CHECK_THROWS_AS(heap.allocString("abc"), PreparationWorkExhausted);
  }
  CHECK(budget->liveAllocations == 0);
  CHECK(budget->used == 0);
  CHECK(budget->peak == 35);
  CHECK(budget->peakLiveAllocations == 1);
  AllocationScope scope(budget.get());
  heap.allocArray(1, false, ArrayStorage(4, 2));
  CHECK(budget->used == 40);
  CHECK_THROWS_AS(heap.allocArray(1, false, ArrayStorage(4, 3)), TrapException);
  CHECK(budget->peak == 84);
  CHECK(budget->used == 40);
  CHECK(budget->liveAllocations == 1);
  heap.collect({});
  CHECK(budget->used == 0);
}

// VM-ISO-011(1), VM-GC-004(2), VM-VAL-003(4)
TEST_CASE("restored sparse regions preserve live slots and free-list order") {
  GcMemoryManager source({}), restored({});
  RootSetView roots;
  int32_t last = 0;
  for (int i = 0; i < 513; ++i)
    last = source.allocString("x");
  roots.retainedReferences.push_back(last);
  source.collect(roots);
  const auto snapshot = source.takeInitializationHeap();
  auto copy = snapshot;
  restored.allocationBudget()->chargeBatch(33, 1);
  restored.installInitializationHeap(std::move(copy));
  restored.collect(roots);
  CHECK(restored.isLiveReference(last));
  CHECK(restored.allocString("y") == encodeRef(RefTag::Str, 512, 1));
  restored.collect({});
  CHECK(restored.allocationBudget()->used == 0);
  CHECK(restored.allocString("z") == encodeRef(RefTag::Str, 513, 1));
}

// VM-GC-005(1)
TEST_CASE("the module loader prepares root scans for verified typed functions") {
  BytecodeBuilder code;
  code.emitRet(0);
  auto fn = test::buildFunction("typed", 2, 0, code);
  fn.regTypes = {VmValueType::I32, VmValueType::String};
  ModuleLoadResult result;
  REQUIRE(linkAndVerifyModules({test::buildModule({fn}, 0)}, result));
  REQUIRE_FALSE(result.program.modules[0].image->functions[0].rootScan.empty());
}

// VM-GC-003(2), VM-VAL-003(3), VM-ISO-011(1)
TEST_CASE("a snapshot keeps literal bytes alive until the restored slot dies") {
  GcMemoryManager restored({});
  std::weak_ptr<const ModuleImage> witness;
  int32_t first = 0;
  {
    GcMemoryManager source({});
    auto image = std::make_shared<ModuleImage>();
    image->stringPool.emplace_back(1024, 'x');
    witness = image;
    const std::shared_ptr<const std::string> text(image, &image->stringPool.front());
    metering::Meter meter;
    metering::Meter::Scope scope(&meter);
    first = source.allocStringLiteral(text);
    const auto second = source.allocStringLiteral(text);
    CHECK(first != second);
    CHECK(meter.used() == 2 * (metering::allocationUnits + metering::blocks(1024)));
    CHECK(source.allocationBudget()->used == 2112);
    std::string_view view;
    REQUIRE(source.tryGetString(static_cast<uint32_t>(first) >> 2, view));
    CHECK(view.data() == text->data());
    RootSetView roots;
    roots.retainedReferences.push_back(first);
    source.collect(roots);
    auto snapshot = source.takeInitializationHeap();
    auto copy = snapshot;
    restored.allocationBudget()->chargeBatch(1056, 1);
    restored.installInitializationHeap(std::move(copy));
  }
  REQUIRE_FALSE(witness.expired());
  std::string_view view;
  utf8::TextFacts facts;
  REQUIRE(restored.tryGetStringText(static_cast<uint32_t>(first) >> 2, view, facts));
  CHECK(view == std::string(1024, 'x'));
  CHECK(facts.codePoints == 1024);
  restored.collect({});
  CHECK(witness.expired());
  CHECK(restored.allocationBudget()->used == 0);
}

// VM-GC-003(2), VM-GC-005(1), VM-VAL-003(3)
TEST_CASE("verified string constants have fresh handles and survive threshold collection") {
  BytecodeBuilder code;
  code.emitStringConst(1, 1);
  code.emitStringConst(2, 1);
  code.emitRet(0);
  auto fn = test::buildFunction("literals", 3, 0, code);
  fn.regTypes = {VmValueType::I32, VmValueType::String, VmValueType::String};
  auto image = test::buildModule({fn}, 0);
  image.stringPool.emplace_back(1024, 'x');
  ModuleLoadResult result;
  REQUIRE(linkAndVerifyModules({image}, result));
  VmConfig config;
  config.gcAllocThreshold = 1;
  auto session = VmSession::create(result.program, {0, 0}, config);
  VmStepInfo step;
  REQUIRE(session.step(step) == VmStepKind::Stepped);
  REQUIRE(session.step(step) == VmStepKind::Stepped);
  VmSlotValue first, second;
  REQUIRE(session.slot(0, VmSlotKind::Register, 1, first));
  REQUIRE(session.slot(0, VmSlotKind::Register, 2, second));
  CHECK(first.bits != second.bits);
  std::string text;
  uint32_t total = 0;
  REQUIRE(session.stringBytes(static_cast<int32_t>(first.bits), 1016, 16, text, total));
  CHECK(total == 1024);
  CHECK(text == "xxxxxxxx");
  const auto execution = session.run();
  CHECK_FALSE(execution.trapped);
  CHECK(execution.usage.peakLiveAllocations == 2);
}

// VM-GC-002(1), VM-VAL-003(3)
TEST_CASE("only long constants in owned images retain the pool until heap teardown") {
  BytecodeBuilder code;
  code.emitStringConst(1, 1);
  code.emitStringConst(2, 2);
  code.emitRet(0);
  auto fn = test::buildFunction("cutoff", 3, 0, code);
  fn.regTypes = {VmValueType::I32, VmValueType::String, VmValueType::String};
  auto image = test::buildModule({fn}, 0);
  image.stringPool.emplace_back(15, 'a');
  image.stringPool.emplace_back(16, 'b');
  ModuleLoadResult result;
  REQUIRE(linkAndVerifyModules({image}, result));
  const auto& owner = result.program.ownedImages;
  REQUIRE(owner);
  const auto initial = owner.use_count();
  {
    auto session = VmSession::create(result.program, {0, 0});
    VmStepInfo step;
    const auto before = owner.use_count();
    REQUIRE(session.step(step) == VmStepKind::Stepped);
    CHECK(owner.use_count() == before);
    REQUIRE(session.step(step) == VmStepKind::Stepped);
    CHECK(owner.use_count() == before + 1);
  }
  CHECK(owner.use_count() == initial);

  std::vector<ModuleImage> borrowed{image};
  LoadedProgram program;
  REQUIRE(loadProgram(borrowed, program, nullptr));
  auto session = VmSession::create(program, {0, 0});
  VmStepInfo step;
  REQUIRE(session.step(step) == VmStepKind::Stepped);
  REQUIRE(session.step(step) == VmStepKind::Stepped);
  borrowed[0].stringPool[2][0] = 'z';
  VmSlotValue slot;
  REQUIRE(session.slot(0, VmSlotKind::Register, 2, slot));
  std::string text;
  uint32_t total = 0;
  REQUIRE(session.stringBytes(static_cast<int32_t>(slot.bits), 0, 16, text, total));
  CHECK(text == std::string(16, 'b'));
}
