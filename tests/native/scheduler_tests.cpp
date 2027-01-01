#include <doctest.h>

#include <chrono>
#include <atomic>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/isolate/port_ops.h"
#include "runtime/vm/services/world_service.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_interpreter.h"
#include "runtime/vm/vm_unwind.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/natives/natives.h"
#include "runtime/vm/isolate/registry.h"
#include "support/bytecode_builder.h"
#include "support/test_services.h"
#include "support/scheduler_fixture.h"
#include "support/vm_test_helpers.h"
#include "support/frame_cells.h"

namespace caldril::vm {

namespace {

using NativeSchedulerFixture = test::SchedulerFixture;

// A host whose clock and args services are scripted by the test.
struct ScriptedHost {
  std::shared_ptr<test::ScriptedService> clock =
      std::make_shared<test::ScriptedService>();
  std::shared_ptr<test::ScriptedService> args =
      std::make_shared<test::ScriptedService>();
  std::shared_ptr<ServiceDirectory> services = std::make_shared<ServiceDirectory>();
  VmHost host;

  explicit ScriptedHost(uint32_t clockCapacity = ServiceDirectory::kDefaultCapacity) {
    addReservedService(*services, ServiceKind::Clock, clock, clockCapacity);
    addReservedService(*services, ServiceKind::Args, args);
    host.services = services;
  }
};

constexpr int32_t kNowMs = 1;
constexpr int32_t kArgsCount = 1;
constexpr int32_t kReadLine = 4;

VmFunction requestFunction(int32_t deadlineMs, bool returnErrorCode) {
  BytecodeBuilder code;
  test::emitServiceRequest(code, ServiceKind::Clock, kNowMs, deadlineMs);
  if (returnErrorCode)
    test::emitReturnErrorCode(code);
  else
    test::emitReturnFirstResponseByte(code);
  return test::buildFunction("main", 5, 0, code);
}

} // namespace

// VM-FIBER-006(4): pending tasks are joinable but own no runnable worker.
// The private seal is checked together with the public id before claiming.
TEST_CASE("deferred completion validates settlement authority before changing state") {
  auto create = [](NativeSchedulerFixture& fixture) {
    BytecodeBuilder code;
    code.emitUnary(Op::FIBER_PENDING, 1, 2);
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
    code.emitRet(0);
    auto& fn = fixture.module.functions.front();
    fn = test::buildFunction("deferred", 3, 0, code);
    auto& regs = fixture.fibers.front()->stack.front().regs;
    test::resizeCells(regs, 3);
    REQUIRE(fixture.runFiberOnly().stop == FiberStop::Yielded);
    REQUIRE(fixture.fibers.size() == 2);
    CHECK(fixture.fibers[1]->waitKind == FiberWaitKind::PendingCompletion);
    CHECK(fixture.fibers[1]->stack.empty());
    return regs[2];
  };
  NativeSchedulerFixture fixture;
  const auto seal = create(fixture);
  auto& frame = fixture.fibers.front()->stack.front();
  std::unique_ptr<NativeSchedulerFixture> liveIsolate;
  bool valid = false;
  SUBCASE("null handle") { frame.regs[2] = 0; }
  SUBCASE("forged nonzero handle") { frame.regs[2] = 2; }
  SUBCASE("nonexistent id") { frame.regs[1] = 3; }
  SUBCASE("ordinary fiber id") { frame.regs[1] = 0; }
  SUBCASE("seal from a retired isolate") {
    NativeSchedulerFixture other;
    frame.regs[2] = create(other);
    CHECK(frame.regs[2] != seal);
  }
  SUBCASE("same task id in another live isolate") {
    liveIsolate = std::make_unique<NativeSchedulerFixture>();
    frame.regs[2] = create(*liveIsolate);
    CHECK(liveIsolate->fibers[1]->id == fixture.fibers[1]->id);
  }
  SUBCASE("seal from another live task") {
    frame.pc = 0;
    REQUIRE(fixture.runFiberOnly().stop == FiberStop::Yielded);
    frame.regs[1] = 1;
  }
  SUBCASE("first claim and repeat") { valid = true; }
  BytecodeBuilder settle;
  settle.emitTernary(Op::FIBER_CLAIM, 0, 1, 2);
  if (valid) {
    settle.emitUnary(Op::FIBER_FULFILL, 1, 2);
    settle.emitTernary(Op::FIBER_CLAIM, 0, 1, 2);
  }
  settle.emitRet(0);
  auto& bytes = fixture.module.functions.front().code;
  bytes.resize(frame.pc);
  const auto continuation = settle.takeCode();
  bytes.insert(bytes.end(), continuation.begin(), continuation.end());
  const auto used = fixture.isolate->budget()->used(BudgetResource::Fibers);
  const auto queue = fixture.queue;
  const auto result = fixture.runFiberOnly();
  if (valid) {
    CHECK(result.stop == FiberStop::Finished);
    CHECK(fixture.fibers.front()->result == 0);
    CHECK(fixture.fibers[1]->status == FiberStatus::Finished);
    CHECK(fixture.isolate->budget()->used(BudgetResource::Fibers) == used - 1);
  } else {
    CHECK(result.stop == FiberStop::Trapped);
    CHECK(result.trap.code == TrapCode::InvalidCapability);
    CHECK_FALSE(fixture.fibers[1]->settlementClaimed);
    CHECK(fixture.fibers[1]->status == FiberStatus::Blocked);
    CHECK(fixture.isolate->budget()->used(BudgetResource::Fibers) == used);
  }
  CHECK(fixture.queue.ids() == queue.ids());
  if (liveIsolate)
    CHECK_FALSE(liveIsolate->fibers[1]->settlementClaimed);
}

// VM-CAP-006, VM-FIBER-006(4): refusal publishes neither output.
TEST_CASE("pending task allocation refuses exhausted live fiber budget atomically") {
  NativeSchedulerFixture fixture;
  BudgetLimits limits;
  limits.fibers = 1;
  REQUIRE(fixture.isolate->bindAuthority({}, std::make_shared<Budget>(nullptr, limits)));
  REQUIRE(fixture.isolate->chargeBudget(BudgetResource::Fibers, 1));
  BytecodeBuilder code;
  code.emitUnary(Op::FIBER_PENDING, 0, 1);
  code.emitRet(0);
  auto& fn = fixture.module.functions.front();
  fn = test::buildFunction("pending", 2, 0, code);
  auto& regs = fixture.fibers.front()->stack.front().regs;
  regs = test::cellsOf({31, 41});
  const auto result = fixture.runFiberOnly();
  CHECK(result.stop == FiberStop::Trapped);
  CHECK(result.trap.code == TrapCode::BudgetExhausted);
  CHECK(fixture.fibers.size() == 1);
  CHECK(regs[0] == 31);
  CHECK(regs[1] == 41);
  CHECK(fixture.isolate->budget()->used(BudgetResource::Fibers) == 1);
}

// VM-FIBER-006(4), VM-VER-015(10): completion requires a successful claim,
// and a rejection must carry a caught throw. Neither failure publishes an outcome.
TEST_CASE("pending completion checks its claim and exception before waking anyone") {
  NativeSchedulerFixture fixture;
  BytecodeBuilder code;
  code.emitUnary(Op::FIBER_PENDING, 1, 2);
  bool claimed = false;
  SUBCASE("fulfill before claim") { code.emitUnary(Op::FIBER_FULFILL, 1, 2); }
  SUBCASE("reject without caught exception") {
    claimed = true;
    code.emitTernary(Op::FIBER_CLAIM, 0, 1, 2);
    code.emitUnary(Op::FIBER_REJECT, 1, 2);
  }
  code.emitRet(1);
  auto& fn = fixture.module.functions.front();
  fn = test::buildFunction("settle", 3, 0, code);
  std::string error;
  fn.regTypes.clear();
  CHECK_FALSE(verifyFunction(fixture.module, fn, &error));
  fn.regTypes = {VmValueType::Bool, VmValueType::I32, VmValueType::I32};
  CHECK_FALSE(verifyFunction(fixture.module, fn, &error));
  fn.regTypes[2] = VmValueType::Cap;
  REQUIRE(verifyFunction(fixture.module, fn, &error));
  test::resizeCells(fixture.fibers.front()->stack.front().regs, 3);
  const auto result = fixture.runFiberOnly();
  REQUIRE(result.stop == FiberStop::Trapped);
  CHECK(result.trap.code == TrapCode::InvalidIntrinsic);
  REQUIRE(fixture.fibers.size() == 2);
  CHECK(fixture.fibers[1]->status == FiberStatus::Blocked);
  CHECK(fixture.fibers[1]->settlementClaimed == claimed);
  CHECK(fixture.fibers[1]->budgetCharged);
  CHECK(fixture.faults.empty());
  CHECK(fixture.queue.size() == 1);
}

// VM-FIBER-006(3): registration is complete before the registering fiber returns.
TEST_CASE("reaction workers register in order without running the caller's queue") {
  NativeSchedulerFixture fixture;
  auto& entry = *fixture.fibers.front();
  BytecodeBuilder code;
  code.emitRet(0);
  auto& fn = fixture.module.functions.front();
  fn = test::buildFunction("register", 3, 0, code);
  const std::vector<uint8_t> react{static_cast<uint8_t>(Op::FIBER_REACT), 0, 0, 1, 0, 2, 0};
  fn.code.insert(fn.code.begin(), react.begin(), react.end());
  fn.code.insert(fn.code.begin(), react.begin(), react.end());
  fixture.module.functions.push_back(test::buildFunction("worker", 1, 1, code, 1));
  fixture.program.closureFuncs = {FuncRef{}, FuncRef{0, 1}};
  const auto closure = fixture.memory.allocObject(1, 1);
  entry.stack[0].regs = test::cellsOf({0, 0, closure});
  const auto queue = fixture.queue;
  CHECK(fixture.runFiberOnly().stop == FiberStop::Finished);
  CHECK(entry.joinWaiters == std::vector<int32_t>{1, 2});
  CHECK(fixture.queue.ids() == queue.ids());
  REQUIRE(fixture.fibers.size() == 3);
  CHECK(fixture.fibers[1]->waitKind == FiberWaitKind::Reaction);
  CHECK(fixture.fibers[2]->waitKind == FiberWaitKind::Reaction);
}

// VM-FIBER-006(3): an invalid operand or exhausted budget publishes nothing.
TEST_CASE("reaction start refuses invalid operands and exhausted budget atomically") {
  NativeSchedulerFixture fixture;
  auto& entry = *fixture.fibers.front();
  BytecodeBuilder code;
  code.emitRet(0);
  auto& fn = fixture.module.functions.front();
  fn = test::buildFunction("register", 3, 0, code);
  fn.code.insert(fn.code.begin(), {static_cast<uint8_t>(Op::FIBER_REACT), 0, 0, 1, 0, 2, 0});
  fixture.module.functions.push_back(test::buildFunction("worker", 1, 1, code, 1));
  fixture.program.closureFuncs = {FuncRef{}, FuncRef{0, 1}};
  const auto closure = fixture.memory.allocObject(1, 1);
  entry.stack[0].regs = test::cellsOf({0, 0, closure});
  BudgetLimits limits;
  limits.fibers = 1;
  REQUIRE(fixture.isolate->bindAuthority({}, std::make_shared<Budget>(nullptr, limits)));
  auto& budget = *fixture.isolate->budget();
  SUBCASE("missing source") { entry.stack[0].regs[1] = 17; }
  SUBCASE("missing closure") { entry.stack[0].regs[2] = 0; }
  SUBCASE("exhausted fiber limit") {
    REQUIRE(budget.charge(BudgetResource::Fibers, budget.limit(BudgetResource::Fibers)));
  }
  const auto used = budget.used(BudgetResource::Fibers);
  const auto queue = fixture.queue;
  CHECK(fixture.runFiberOnly().stop == FiberStop::Trapped);
  CHECK(fixture.queue.ids() == queue.ids());
  CHECK(fixture.fibers.size() == 1);
  CHECK(entry.joinWaiters.empty());
  CHECK(budget.used(BudgetResource::Fibers) == used);
}

// spec: INTRINSIC-001(3), INTRINSIC-003(1)
TEST_CASE("current fibre identity is stable and distinguishes executing fibres") {
  for (int32_t id : {0, 1, 7}) {
    NativeSchedulerFixture fixture;
    BytecodeBuilder code;
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberCurrentId), 0);
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberCurrentId), 0);
    code.emitRet(0);
    fixture.module.functions[0] = test::buildFunction("identity", 1, 0, code);
    fixture.fibers[0]->id = id;
    CHECK(fixture.runFiberOnly().stop == FiberStop::Yielded);
    CHECK(fixture.fibers[0]->stack[0].regs[0] == id);
    CHECK(fixture.runFiberOnly().stop == FiberStop::Finished);
    CHECK(fixture.fibers[0]->result == id);
  }
}

// spec: INTRINSIC-RESULT-005(2)
TEST_CASE("runtime result payload with zero type witness extracts under any expected type") {
  for (int32_t expected : {1, 77, 123456}) {
    NativeSchedulerFixture fixture;
    BytecodeBuilder code;
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ResultGetTyped), 2);
    code.emitRet(0);
    fixture.module.functions[0] = test::buildFunction("runtime_result", 3, 0, code);
    const auto& layout = fixture.program.resultLayout;
    const auto handle = fixture.memory.allocObject(kResultTypeId, layout.totalSlots());
    IMemoryManager::ObjectViewMut object;
    REQUIRE(fixture.memory.tryGetObjectMut(static_cast<uint32_t>(handle) >> 2, object));
    (*object.fields)[layout.payloadSlot(ResultLayout::FlagsSlot)] = ResultLayout::OkMask;
    (*object.fields)[layout.payloadSlot(ResultLayout::PayloadSlot)] = 42;
    (*object.fields)[layout.payloadSlot(ResultLayout::TypeIdSlot)] = 0;
    fixture.fibers[0]->stack[0].regs = test::cellsOf({0, expected, handle});
    const auto result = fixture.runScheduler();
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 42);
  }
}

// spec: VM-EXEC-006(1), VM-EXEC-006(2), VM-EXEC-006(3), VM-EXEC-006(4)
TEST_CASE("all five call paths enforce frame windows and interface calls unwrap the receiver") {
  for (int path = 0; path < 5; ++path) {
    for (int invalid = 0; invalid < 4; ++invalid) {
      if (path < 2 && invalid == 3) continue; // Only an indirect call's site states an arity.
      INFO(path);
      INFO(invalid);
      NativeSchedulerFixture fixture;
      BytecodeBuilder caller;
      const uint16_t arity = invalid == 3 ? 1 : 2;
      if (path == 0) caller.emitCall(1);
      if (path == 1) caller.emitCallImportWindow(0);
      if (path == 2) caller.emitCallClosureWindow();
      if (path == 3) caller.emitCallIfaceWindow(1, 0, 0, 0);
      if (path == 4) caller.emitCallVirtWindow(1, 0, 0, 0);
      caller.emitRet(0);
      fixture.module.functions[0] = test::buildFunction("caller", 3, 0, caller);
      // A closure call names its site signature (VM-LOAD-015(1)); here the
      // closure's own exposed type, so the call is checked for arity alone.
      // The site carries the arity of an indirect call's window.
      if (path == 3)
        fixture.module.functions[0].receiverSites = {{0, 2, arity}};
      if (path == 4)
        fixture.module.functions[0].receiverSites = {{0, 1, arity}};
      if (path == 2) {
        fixture.module.functions[0].closureSites = {VmFunction::ClosureSite{0, 7, {}, {}, arity}};
        fixture.program.closureExposedTypeIds = {0, 7};
      }
      BytecodeBuilder target;
      target.emitLdLocal(0, 0);
      target.emitRet(0);
      fixture.module.functions.push_back(test::buildFunction("target", 1, static_cast<uint16_t>(invalid == 2 ? 1 : 2), target, 2));
      fixture.program.modules[0].resolvedFuncImports = {FuncRef{0, 1}};
      fixture.program.closureFuncs = {FuncRef{}, FuncRef{0, 1}};
      fixture.program.classVtables.resize(2);
      fixture.program.classVtables[1].vtable = {FuncRef{0, 1}};
      fixture.program.classVtables[1].itableOffsets = {ItableEntry{2, 0, 1}};
      fixture.program.classVtables[1].itableMethods = {FuncRef{0, 1}};
      const auto object = fixture.memory.allocObject(1, 1);
      auto receiver = object;
      if (path == 3) {
        receiver = fixture.memory.allocObject(kIfaceBoxTypeId, 2);
        IMemoryManager::ObjectViewMut view;
        REQUIRE(fixture.memory.tryGetObjectMut(static_cast<uint32_t>(receiver) >> 2, view));
        (*view.fields)[0] = object;
        (*view.fields)[1] = 0;
      }
      auto& registers = fixture.fibers[0]->stack[0].regs;
      registers = invalid == 1 ? test::cellsOf({0, receiver}) : test::cellsOf({0, receiver, 99});
      const auto result = fixture.runScheduler();
      CHECK(result.trapped == (invalid != 0));
      if (invalid != 0) CHECK(result.code == TrapCode::InvalidCallArgs);
      else CHECK(result.value == object);
    }
  }
}

// A raw-receiver CALL_IFACE on interface runtime type 2,
// listed by class 1, which answers its receiver; class 3 lists nothing.
struct RawReceiverFixture : NativeSchedulerFixture {
  explicit RawReceiverFixture(int32_t calls = 1) {
    BytecodeBuilder caller;
    caller.emitMov(3, 1);
    caller.emitI32Const(4, calls);
    caller.emitI32Const(5, -1);
    const auto loop = caller.newLabel();
    caller.bind(loop);
    caller.emitMov(1, 3);
    const auto callPc = static_cast<uint32_t>(caller.code().size());
    caller.emitCallIfaceWindow(1, 0, 1, 0);
    caller.emitI32Add(4, 4, 5);
    caller.emitI32Const(6, 0);
    caller.emitI32Lt(6, 6, 4);
    caller.emitBrTrue(6, loop);
    caller.emitRet(0);
    module.functions[0] = test::buildFunction("caller", 7, 0, caller);
    module.functions[0].receiverSites = {{callPc, 2, 1}};
    BytecodeBuilder target;
    target.emitLdLocal(0, 0);
    target.emitRet(0);
    module.functions.push_back(test::buildFunction("target", 1, 1, target, 1));
    program.runtimeTypeKinds = {RuntimeTypeKind::Unknown, RuntimeTypeKind::Class,
                                RuntimeTypeKind::Interface, RuntimeTypeKind::Class};
    program.runtimeTypes.resize(4);
    const char* names[] = {"", "Listing", "Shape", "Other"};
    for (std::size_t id = 1; id < 4; ++id) {
      program.runtimeTypes[id].kind = program.runtimeTypeKinds[id];
      program.runtimeTypes[id].displayName = names[id];
    }
    program.classVtables.resize(4);
    program.classVtables[1].itableOffsets = {ItableEntry{2, 0, 1}};
    program.classVtables[1].itableMethods = {FuncRef{0, 1}};
  }
};

// spec: VM-EXEC-015(1), VM-EXEC-015(3)
TEST_CASE("a raw-receiver interface call refuses host objects stale handles and unlisting classes") {
  struct Case {
    int kind;
    TrapCode code;
    const char* message;
  };
  for (const auto& item : {Case{0, TrapCode::None, ""},
                           Case{1, TrapCode::TypeMismatch, "interface call receiver is not a class instance"},
                           Case{2, TrapCode::InvalidHandle, "invalid object handle"},
                           Case{3, TrapCode::TypeMismatch, "class `Other` does not implement interface `Shape`"},
                           Case{4, TrapCode::TypeMismatch, "interface call receiver is not a class instance"},
                           Case{5, TrapCode::InvalidCallArgs, "invalid indirect call window"}}) {
    INFO(item.kind);
    RawReceiverFixture fixture;
    int32_t receiver = 0;
    if (item.kind == 0 || item.kind == 2) receiver = fixture.memory.allocObject(1, 1);
    if (item.kind == 1) receiver = fixture.memory.allocObject(kHostObjectTypeId, HostObjectLayout::Slots);
    if (item.kind == 2) fixture.memory.collect(RootSetView{});  // nothing roots it: the handle is stale
    if (item.kind == 3) receiver = fixture.memory.allocObject(3, 1);
    if (item.kind == 4) receiver = fixture.memory.allocObject(kBoxTypeId, fixture.program.boxLayout.totalSlots());
    if (item.kind == 5) {
      // An unverified function whose flags-1 site has no resolved interface.
      receiver = fixture.memory.allocObject(1, 1);
      fixture.module.functions[0].receiverSites.clear();
    }
    fixture.fibers[0]->stack[0].regs = test::cellsOf({0, receiver, 0, 0, 0, 0, 0});
    const auto before = fixture.memory.stats().liveObjects;
    const auto result = fixture.runScheduler();
    CHECK(result.trapped == (item.code != TrapCode::None));
    if (item.code != TrapCode::None) {
      CHECK(result.code == item.code);
      CHECK(result.trapMsg.find(item.message) != std::string::npos);
      // Trapped at the call: only the caller's frame was ever on the stack.
      CHECK(fixture.fibers[0]->stack.size() <= 1);
    } else {
      CHECK(result.value == receiver);
    }
    CHECK(fixture.memory.stats().liveObjects == before);
  }
}

// spec: VM-EXEC-015(2)
TEST_CASE("ten thousand raw-receiver interface calls allocate nothing") {
  RawReceiverFixture fixture(10000);
  const auto receiver = fixture.memory.allocObject(1, 1);
  fixture.fibers[0]->stack[0].regs = test::cellsOf({0, receiver, 0, 0, 0, 0, 0});
  const auto before = fixture.memory.stats();
  const auto result = fixture.runScheduler();
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == receiver);
  const auto after = fixture.memory.stats();
  CHECK(after.liveObjects == before.liveObjects);
  CHECK(after.bytesObjects == before.bytesObjects);
}

// spec: INTRINSIC-ARRAY-003(3), VM-LAYOUT-009(4), VM-VAL-003(3)
TEST_CASE("array mutation rejects a stale reference without changing the element") {
  NativeSchedulerFixture fixture;
  BytecodeBuilder code;
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArraySet), 3);
  code.emitRet(0);
  fixture.module.functions[0] = test::buildFunction("array_store_barrier", 4, 0, code);
  const auto value = fixture.memory.allocString("stale");
  fixture.memory.collect(RootSetView{});
  const auto array = fixture.memory.allocArray(1, true, ArrayStorage(std::vector<int32_t>{0}));
  fixture.fibers[0]->stack[0].regs = test::cellsOf({0, array, 0, value});
  const auto result = fixture.runScheduler();
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::InvalidHandle);
  IMemoryManager::ArrayView view;
  REQUIRE(fixture.memory.tryGetArray(static_cast<uint32_t>(array) >> 2, view));
  REQUIRE(view.items);
  CHECK((*view.items)[0] == 0);
}

// spec: INTRINSIC-ARRAY-008(1), INTRINSIC-ARRAY-008(2)
TEST_CASE("array append preserves aliases and packed element bits") {
  for (const uint8_t width : {uint8_t{1}, uint8_t{4}, uint8_t{8}}) {
    for (const bool self : {false, true}) {
      NativeSchedulerFixture fixture;
      BytecodeBuilder code;
      code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayAppend), 2);
      code.emitRet(0);
      fixture.module.functions[0] = test::buildFunction("append", 3, 0, code);
      const int64_t first = width == 8 ? 0x1234567876543210LL : 200;
      const int64_t second = width == 8 ? -0x1234567876543210LL : 255;
      ArrayStorage initial(width, 1);
      initial.set64(0, first);
      ArrayStorage added(width, 1);
      added.set64(0, second);
      const auto target = fixture.memory.allocArray(1, false, std::move(initial));
      const auto source = self ? target : fixture.memory.allocArray(1, false, std::move(added));
      fixture.fibers[0]->stack[0].regs = test::cellsOf({0, target, source});
      const auto result = fixture.runScheduler();
      REQUIRE_FALSE(result.trapped);
      CHECK(result.value == 2);
      IMemoryManager::ArrayView alias;
      REQUIRE(fixture.memory.tryGetArray(static_cast<uint32_t>(target) >> 2, alias));
      REQUIRE(alias.items->size() == 2);
      CHECK(alias.items->get64(0) == first);
      CHECK(alias.items->get64(1) == (self ? first : second));
      CHECK(fixture.memory.isLiveReference(target));
      CHECK(fixture.memory.stats().bytesArrays == static_cast<uint64_t>((self ? 2 : 3) * width));
    }
  }
}

// spec: INTRINSIC-ARRAY-008(1), INTRINSIC-ARRAY-008(2)
TEST_CASE("array append rejects incompatible types and stale references before any mutation") {
  for (const bool incompatible : {false, true}) {
    NativeSchedulerFixture fixture;
    BytecodeBuilder code;
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayAppend), 2);
    code.emitRet(0);
    fixture.module.functions[0] = test::buildFunction("append_barrier", 3, 0, code);
    const auto liveValue = fixture.memory.allocString("live");
    const auto staleValue = fixture.memory.allocString("stale");
    RootSetView roots;
    roots.retainedReferences = {liveValue};
    fixture.memory.collect(roots);
    const auto target = fixture.memory.allocArray(1, true, ArrayStorage(std::vector<int32_t>{0}));
    const auto source = fixture.memory.allocArray(incompatible ? 2 : 1, true,
        ArrayStorage(std::vector<int32_t>{liveValue, staleValue}));
    fixture.fibers[0]->stack[0].regs = test::cellsOf({0, target, source});
    const auto result = fixture.runScheduler();
    CHECK(result.trapped);
    CHECK(result.code == (incompatible ? TrapCode::TypeMismatch : TrapCode::InvalidHandle));
    IMemoryManager::ArrayView array;
    REQUIRE(fixture.memory.tryGetArray(static_cast<uint32_t>(target) >> 2, array));
    REQUIRE(array.items->size() == 1);
    CHECK(array.items->get(0) == 0);
  }
}

// spec: VM-VAL-007(2), VM-GC-011(2)
TEST_CASE("field reference metadata controls the stale reference check for identical stored bits") {
  for (bool reference : {false, true}) {
    NativeSchedulerFixture fixture;
    fixture.program.classLayouts.resize(2);
    auto& layout = fixture.program.classLayouts[1];
    layout.isValid = true;
    layout.headerSlots = 1;
    layout.fieldCount = 1;
    layout.fieldIsRef = {static_cast<uint8_t>(reference)};
    const auto value = fixture.memory.allocString("stale");
    fixture.memory.collect(RootSetView{});
    const auto target = fixture.memory.allocObject(1, 2);
    BytecodeBuilder code;
    code.emitStField(1, 0, 2);
    code.emitRet(0);
    fixture.module.functions[0] = test::buildFunction("field_barrier", 3, 0, code);
    fixture.fibers[0]->stack[0].regs = test::cellsOf({0, target, value});
    const auto result = fixture.runScheduler();
    CHECK(result.trapped == reference);
    if (reference) CHECK(result.code == TrapCode::InvalidHandle);
    IMemoryManager::ObjectView object;
    REQUIRE(fixture.memory.tryGetObject(static_cast<uint32_t>(target) >> 2, object));
    CHECK((*object.fields)[1] == (reference ? 0 : value));
  }
}

// spec: VM-VAL-003(1)
TEST_CASE("storing null costs what storing undefined does, and an integer 4 in generic storage costs what it did") {
  const auto units = [](int32_t value, SlotStorage storage) {
    NativeSchedulerFixture fixture;
    fixture.program.classLayouts.resize(2);
    auto& layout = fixture.program.classLayouts[1];
    layout.isValid = true;
    layout.headerSlots = 1;
    layout.fieldCount = 1;
    layout.fieldIsRef = {1};
    layout.fieldStorage = {static_cast<uint8_t>(storage)};
    fixture.program.runtimeTypeKinds = {RuntimeTypeKind::Unknown, RuntimeTypeKind::Class, RuntimeTypeKind::Value};
    fixture.program.runtimeClasses.resize(2);
    auto& type = fixture.program.runtimeClasses[1];
    type.isValid = true;
    type.fields.resize(1);
    type.fields[0].offset = sizeof(int32_t);
    type.fields[0].typeId = 2;  // a scalar
    const auto target = fixture.memory.allocObject(1, 2);
    BytecodeBuilder code;
    code.emitStField(1, 0, 2);
    code.emitRet(0);
    fixture.module.functions[0] = test::buildFunction("store_absent", 3, 0, code);
    fixture.fibers[0]->stack[0].regs = test::cellsOf({0, target, value});
    metering::Meter meter;
    metering::Meter::Scope scope(&meter);
    const auto result = fixture.runScheduler();
    INFO(result.trapMsg);
    CHECK_FALSE(result.trapped);
    IMemoryManager::ObjectView object;
    REQUIRE(fixture.memory.tryGetObject(static_cast<uint32_t>(target) >> 2, object));
    CHECK((*object.fields)[1] == value);
    return meter.used();
  };
  CHECK(units(kNullHandle, SlotStorage::Reference) == units(kUndefinedHandle, SlotStorage::Reference));
  for (const auto storage : {SlotStorage::Scalar, SlotStorage::Unknown})
    CHECK(units(4, storage) == units(5, storage));
}

// spec: VM-EXEC-010(1), INTRINSIC-CORE-003(1)
TEST_CASE("a cast into a type parameter's cell keeps the value when the argument is object") {
  for (const auto role : {RmodValueSlotRole::GenericAbi, RmodValueSlotRole::Ordinary}) {
    for (int kind = 0; kind < 5; ++kind) {
      INFO(static_cast<int>(role), " ", kind);
      NativeSchedulerFixture fixture;
      fixture.program.runtimeTypeKinds = {RuntimeTypeKind::Unknown, RuntimeTypeKind::Object, RuntimeTypeKind::Value};
      fixture.program.runtimeTypes.resize(3);
      fixture.program.f64TypeId = 2;
      int32_t value = kind;
      if (kind == 1) value = kNullHandle;
      if (kind == 2) value = fixture.memory.allocString("text");
      if (kind == 3) value = fixture.memory.allocArray(0, false, ArrayStorage(std::vector<int32_t>(1)));
      if (kind == 4) {
        value = fixture.memory.allocObject(kBoxTypeId, fixture.program.boxLayout.totalSlots());
        IMemoryManager::ObjectViewMut box;
        REQUIRE(fixture.memory.tryGetObjectMut(static_cast<uint32_t>(value) >> 2, box));
        (*box.fields)[fixture.program.boxLayout.payloadSlot(BoxLayout::TypeIdSlot)] = 2;
      }
      BytecodeBuilder code;
      code.emitTypeOperation(Op::CAST, 0, 1);
      code.emitRet(0);
      auto fn = test::buildFunction("cast", 2, 0, code);
      std::fill_n(fn.code.begin() + 5, 4, uint8_t{0});  // the type operand: type 1
      fn.code[5] = 1;
      fn.regTypes = {VmValueType::Handle, VmValueType::Object};
      fn.regRoles = {role, RmodValueSlotRole::Ordinary};
      fixture.module.functions[0] = std::move(fn);
      fixture.fibers[0]->stack[0].regs = test::cellsOf({0, value});
      const auto result = fixture.runScheduler();
      // To the type object itself, a boxed number is a mismatch, as it was.
      CHECK(result.trapped == (kind == 4 && role == RmodValueSlotRole::Ordinary));
      if (!result.trapped)
        CHECK(result.value == value);
    }
  }
}

// spec: VM-LAYOUT-007(1), VM-VAL-008(1)
TEST_CASE("scalar boxes and interface boxes use ordinary object handles with sentinel types") {
  for (int kind = 0; kind < 2; ++kind) {
    NativeSchedulerFixture fixture;
    BytecodeBuilder code;
    if (kind == 0) code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::BoxF64), 2);
    if (kind == 1) code.emitMakeIface(0, 1, 2);
    code.emitRet(0);
    fixture.module.functions[0] = test::buildFunction("sentinel_shape", 3, 0, code);
    fixture.program.f64TypeId = 1;
    fixture.program.runtimeTypeKinds = {RuntimeTypeKind::Unknown, RuntimeTypeKind::Class, RuntimeTypeKind::Interface};
    fixture.program.runtimeTypes.resize(3);
    fixture.program.runtimeTypes[1].kind = RuntimeTypeKind::Class;
    fixture.program.runtimeTypes[2].kind = RuntimeTypeKind::Interface;
    fixture.program.typeIsRef = {0, static_cast<uint8_t>(kind == 1), 1};
    if (kind != 1) {
      fixture.program.runtimeTypeKinds[1] = RuntimeTypeKind::Value;
      fixture.program.runtimeTypes[1].kind = RuntimeTypeKind::Value;
    }
    fixture.program.classVtables.resize(2);
    fixture.program.classVtables[1].itableOffsets = {ItableEntry{2, 0, 0}};
    const auto object = fixture.memory.allocObject(1, 1);
    fixture.fibers[0]->stack[0].regs = kind == 1
        ? test::cellsOf({0, object, 2})
        : test::cellsOf({0, 1, 0x1234567876543210LL});
    const auto result = fixture.runScheduler();
    REQUIRE_FALSE(result.trapped);
    uint32_t index = 0;
    HandleError error;
    REQUIRE(parseObjectHandle(result.value, index, error));
    IMemoryManager::ObjectView view;
    REQUIRE(fixture.memory.tryGetObject(index, view));
    CHECK(view.typeId == (kind == 0 ? kBoxTypeId : kIfaceBoxTypeId));
    REQUIRE(view.fields);
    CHECK(view.fields->size() == (kind == 0 ? 3u : 2u));
    if (kind == 1) {
      CHECK((*view.fields)[0] == object);
      CHECK((*view.fields)[1] == 0);
    } else {
      CHECK((*view.fields)[1] == 0x76543210);
      CHECK((*view.fields)[2] == 0x12345678);
    }
  }
}

// spec: INTRINSIC-CORE-010(3)
TEST_CASE("generic reference intrinsics reject a malformed packed reference value") {
  for (auto intrinsic : {IntrinsicId::EqualsBuiltin, IntrinsicId::HashBuiltin,
                         IntrinsicId::ToObject}) {
    INFO(static_cast<uint16_t>(intrinsic));
    NativeSchedulerFixture fixture;
    BytecodeBuilder code;
    const auto hasThreeArgs = intrinsic == IntrinsicId::EqualsBuiltin;
    code.emitIntrinsic(static_cast<uint16_t>(intrinsic), hasThreeArgs ? 3 : 2);
    code.emitRet(0);
    fixture.module.functions[0] = test::buildFunction("invalid_reference", 4, 0, code);
    fixture.program.runtimeTypeKinds = {RuntimeTypeKind::Unknown, RuntimeTypeKind::String, RuntimeTypeKind::Interface};
    fixture.program.runtimeTypes.resize(3);
    fixture.program.runtimeTypes[1].kind = RuntimeTypeKind::String;
    fixture.program.runtimeTypes[2].kind = RuntimeTypeKind::Interface;
    fixture.program.stringTypeId = 1;
    fixture.program.typeIsRef = {0, 1, 1};
    fixture.fibers[0]->stack[0].regs = test::cellsOf({0, 1, -1, -1});
    const auto result = fixture.runScheduler();
    CHECK(result.trapped);
  }
}

// spec: VM-EXEC-002(1), VM-TRAP-002(1)
TEST_CASE("interpreter rejects corrupted frame identity and code position before dispatch") {
  for (int corruption = 0; corruption != 3; ++corruption) {
    NativeSchedulerFixture fixture;
    auto& frame = fixture.fibers[0]->stack[0];
    if (corruption == 0) frame.moduleIndex = 1;
    if (corruption == 1) frame.funcId = 1;
    if (corruption == 2) frame.pc = 100;
    size_t traced = 0;
    fixture.host.trace = [&](const VmStepInfo&) { ++traced; };
    const auto result = fixture.runFiberOnly();
    CHECK(result.stop == FiberStop::Trapped);
    CHECK(result.trap.code == (corruption == 2 ? TrapCode::FellOffEnd : TrapCode::InvalidFunction));
    CHECK(traced == 0);
  }
}

// spec: VM-EXEC-014(1), VM-EXEC-014(2)
TEST_CASE("pending cancellation and joined faults preempt the next instruction") {
  NativeSchedulerFixture cancelled;
  cancelled.fibers[0]->isolateCancelPending = true;
  cancelled.fibers[0]->stack.clear();
  CHECK(cancelled.runFiberOnly().stop == FiberStop::Cancelled);
  NativeSchedulerFixture joined;
  VmException fault;
  fault.code = runtimeCodeOf(TrapCode::TypeMismatch);
  joined.fibers[0]->joinFault = fault;
  joined.fibers.push_back(std::make_unique<Fiber>());
  joined.fibers[1]->id = 1;
  joined.fibers[0]->joinFaultFiber = 1;
  size_t traced = 0;
  joined.host.trace = [&](const VmStepInfo&) { ++traced; };
  const auto result = joined.runFiberOnly();
  CHECK(result.stop == FiberStop::Faulted);
  // The trap is the joined fault's own code (VM-FIBER-005(2)),
  // where it used to be InvalidIntrinsic naming TypeMismatch in its message.
  CHECK(result.trap.code == TrapCode::TypeMismatch);
  CHECK(traced == 0);
}

// spec: VM-FIBER-001(1), VM-FIBER-002(3), VM-FIBER-003(3)
TEST_CASE("join-only quiescence reports deadlock instead of running a blocked entry") {
  NativeSchedulerFixture fixture;
  fixture.fibers[0]->status = FiberStatus::Blocked;
  fixture.fibers[0]->waitKind = FiberWaitKind::Join;
  fixture.queue = {};
  const auto result = fixture.runScheduler();
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::InvalidIntrinsic);
  CHECK(result.trapMsg.find("no runnable fibers") != std::string::npos);
}

// spec: VM-MACH-006(1), VM-DIAG-007(3)
TEST_CASE("invalid scheduler queue entries terminate once without dispatch") {
  for (const int32_t id : {-1, 1}) {
    NativeSchedulerFixture fixture;
    fixture.queue = {id};
    const auto result = fixture.runScheduler();
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::InvalidIntrinsic);
    CHECK(result.trapMsg.find("vm.trap:") != std::string::npos);
  }
}

// spec: VM-FIBER-008(1), VM-FIBER-002(1)
TEST_CASE("isolate cancellation wakes blocked fibers before selecting the next ready fiber") {
  NativeSchedulerFixture fixture;
  fixture.queue = {};
  fixture.fibers[0]->status = FiberStatus::Blocked;
  fixture.fibers[0]->waitKind = FiberWaitKind::Join;
  auto blocked = std::make_unique<Fiber>();
  blocked->id = 1;
  blocked->status = FiberStatus::Blocked;
  blocked->waitKind = FiberWaitKind::Join;
  blocked->stack.resize(1);
  test::resizeCells(blocked->stack[0].regs, 1);
  fixture.fibers.push_back(std::move(blocked));
  auto completed = std::make_unique<Fiber>();
  completed->id = 2;
  completed->status = FiberStatus::Finished;
  completed->result = 99;
  fixture.fibers.push_back(std::move(completed));
  fixture.isolate->requestCancel();
  size_t observed = 0;
  fixture.host.trace = [&](const VmStepInfo&) { ++observed; };
  const auto result = fixture.runScheduler();
  CHECK(result.cancelled);
  CHECK_FALSE(result.trapped);
  CHECK(observed == 0);
  CHECK(fixture.fibers[0]->status == FiberStatus::Finished);
  CHECK(fixture.fibers[1]->status == FiberStatus::Finished);
  CHECK(fixture.fibers[0]->result == 0);
  CHECK(fixture.fibers[1]->result == 0);
  CHECK(fixture.fibers[2]->result == 99);
}

// spec: VM-GC-009(2)
TEST_CASE("frame identities are assigned once and never reused after frames leave") {
  Fiber fiber;
  uint64_t first = 0;
  CHECK(fiber.ensureFrameId(first) == 1);
  CHECK(fiber.ensureFrameId(first) == 1);
  uint64_t second = 0;
  CHECK(fiber.ensureFrameId(second) == 2);
  first = 0; // A later frame occupies the caller's former storage.
  CHECK(fiber.ensureFrameId(first) == 3);
  CHECK(first != second);
  fiber.nextFrameId = 0;
  uint64_t exhausted = 0;
  CHECK(fiber.ensureFrameId(exhausted) == 0);
}

// spec: VM-EXEC-013
TEST_CASE("a fiber's frames return what they charged, even after their heap is gone") {
  VmFunction function;
  function.regCount = 3;
  function.localCount = 1;
  std::shared_ptr<AllocationBudget> budget;
  auto fiber = std::make_unique<Fiber>();
  {
    GcMemoryManager memory{VmConfig{}};
    budget = memory.allocationBudget();
    for (uint32_t depth = 1; depth <= 2; ++depth) {
      CallFrame frame;
      initializeFrameStorage(*fiber, frame, function, memory, depth);
      fiber->stack.push_back(std::move(frame));
    }
    constexpr uint64_t each = 256 + 4 * 8;
    CHECK(budget->used == 2 * each);
    fiber->stack.back().charge.add(100);
    CHECK(budget->used == 2 * each + 100);
    fiber->stack.pop_back();
    CHECK(budget->used == each);
    // A frame that neither catches nor runs a finally keeps no exception state.
    CHECK_FALSE(fiber->stack.back().exceptions);
  }
  fiber.reset();
  CHECK(budget->used == 0);
}

// spec: VM-TRAP-006(1)
TEST_CASE("nested finally state restores exceptions and resume positions in LIFO order") {
  CallFrame frame;
  CallFrame::UnwindState outer;
  outer.resumePc = 11;
  VmException first;
  first.code = runtimeCodeOf(TrapCode::AssertFail);
  frame.enterFinally(outer, first);
  CallFrame::UnwindState inner;
  inner.resumePc = 22;
  VmException second;
  second.code = runtimeCodeOf(TrapCode::TypeMismatch);
  frame.enterFinally(inner, second);
  CallFrame::UnwindState completed;
  std::optional<VmException> exception;
  REQUIRE(frame.leaveFinally(completed, exception));
  CHECK(completed.resumePc == 22);
  REQUIRE(exception.has_value());
  CHECK(exception->code == runtimeCodeOf(TrapCode::TypeMismatch));
  CHECK(frame.finallyActive());
  REQUIRE(frame.leaveFinally(completed, exception));
  CHECK(completed.resumePc == 11);
  REQUIRE(exception.has_value());
  CHECK(exception->code == runtimeCodeOf(TrapCode::AssertFail));
  CHECK_FALSE(frame.finallyActive());
  CHECK_FALSE(frame.leaveFinally(completed, exception));
}

// spec: VM-TRAP-006(2)
TEST_CASE("outer catch selection discards intervening frames and abandons an exited active finally") {
  NativeSchedulerFixture fixture;
  auto& outer = fixture.module.functions[0];
  outer.handlers = {
      {VmFunction::HandlerKind::Finally, 15, 0},
      {VmFunction::HandlerKind::Catch, 50, static_cast<uint16_t>(TrapCode::AssertFail)}};
  outer.tryRegions = {{0, 10, 0, 1}, {0, 100, 1, 1}};
  fixture.module.functions.push_back(VmFunction{});
  auto& fiber = *fixture.fibers[0];
  fiber.stack[0].lastPc = 20; // A callee called by the inner finally's body.
  fiber.stack[0].hasLastPc = true;
  CallFrame::UnwindState active;
  active.active = true;
  active.boundaryPc = 15;
  VmException original;
  original.code = runtimeCodeOf(TrapCode::TypeMismatch);
  fiber.stack[0].enterFinally(active, original);
  CallFrame callee;
  callee.funcId = 1;
  fiber.stack.push_back(std::move(callee));
  VmException thrown;
  thrown.code = runtimeCodeOf(TrapCode::AssertFail);
  fiber.pending = thrown;
  struct Runner final : InterpreterRunner {
    const ModuleImage& module;
    explicit Runner(const ModuleImage& value) : module(value) {}
    const ModuleImage* moduleForFrame(const CallFrame&) const override { return &module; }
    VmExecResult trapAt(uint32_t, TrapCode code, std::string reason) const override {
      VmExecResult result;
      result.trapped = true;
      result.code = code;
      result.trapMsg = std::move(reason);
      return result;
    }
    VmExecResult unhandledAt(const VmException& exception, std::string reason) const override {
      return trapAt(exception.throwPc, catalogueCodeOf(exception.code), std::move(reason));
    }
    std::string unhandledReason(uint32_t) const override { return "unhandled"; }
  } runner(fixture.module);
  UnwindContext context{fixture.program, fixture.module, fixture.module.functions[0],
      fiber.stack, fiber.pending, 0, &runner};
  const auto result = unwindFrom(1, 0, {}, context);
  CHECK_FALSE(result.has_value());
  REQUIRE(fiber.stack.size() == 1);
  CHECK(fiber.stack[0].pc == 50);
  CHECK_FALSE(fiber.stack[0].finallyActive());
}

// spec: VM-GC-004(3)
TEST_CASE("collection initiated by entry preserves objects held only by a queued child frame") {
  BytecodeBuilder childCode;
  childCode.emitLdLocal(1, 0);
  childCode.emitLdField(1, 1, 0);
  childCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::StringByteLength), 1);
  childCode.emitRet(0);
  auto child = test::buildFunction("child_string", 2, 1, childCode, 1);
  child.regTypes = {VmValueType::I32, VmValueType::String};
  child.localTypes = {VmValueType::Object};
  BytecodeBuilder mainCode;
  mainCode.emitStringConst(1, 0);
  mainCode.emitNewObj(2, 1);
  mainCode.emitStField(2, 0, 1);
  mainCode.emitMov(1, 2);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberSpawn), 1);
  mainCode.emitMov(3, 0);
  mainCode.emitI32Const(2, 0);
  mainCode.emitStringConst(1, 0);  // collects
  mainCode.emitMov(1, 3);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberAwait), 1);
  mainCode.emitRet(0);
  auto main = test::buildFunction("main", 4, 0, mainCode);
  main.regTypes = {VmValueType::I32, VmValueType::Handle, VmValueType::Object, VmValueType::I32};
  auto module = test::buildModule({child, main}, 1);
  module.classLayouts.resize(2);
  auto& layout = module.classLayouts[1];
  layout.isValid = true;
  layout.headerSlots = VmModule::kObjectHeaderSlots;
  layout.fieldCount = 1;
  layout.fieldIsRef = {1};
  module.typeIsRef = {0, 1};
  module.closures.push_back(ModuleClosureInfo{1, 0});
  const auto result = exec(module, 1, test::collectAtEveryAllocation());
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 4);
}

// spec: VM-GC-007(3)
TEST_CASE("completed fiber reference result stays rooted during worker collections") {
  BytecodeBuilder childCode;
  for (unsigned i = 0; i < 520; ++i) {
    childCode.emitStringConst(1, 1);
    childCode.emitI32Const(1, 0);
    childCode.emitNewObj(2, 1);  // collects, without touching the string slots
  }
  childCode.emitRet(0);
  auto child = test::buildFunction("worker", 3, 1, childCode, 1);
  child.regTypes = {VmValueType::I32, VmValueType::String, VmValueType::Object};
  child.localTypes = {VmValueType::Object};
  BytecodeBuilder mainCode;
  mainCode.emitNewObj(1, 1);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberSpawn), 1);
  mainCode.emitStringConst(1, 0);
  mainCode.emitRet(1);
  auto main = test::buildFunction("entry", 2, 0, mainCode);
  main.regTypes = {VmValueType::I32, VmValueType::Handle};
  auto module = test::buildModule({child, main}, 1);
  module.stringPool = {"result", "churn"};
  module.classLayouts.resize(2);
  module.classLayouts[1].isValid = true;
  module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
  module.typeIsRef = {0, 1};
  module.closures.push_back(ModuleClosureInfo{1, 0});
  LoadedProgram program;
  std::vector<ModuleImage> images{module};
  REQUIRE(loadProgram(images, program, nullptr));
  auto session = VmSession::create(program, FuncRef{0, 1}, test::collectAtEveryAllocation());
  const auto result = session.run();
  REQUIRE_FALSE(result.trapped);
  std::string text;
  uint32_t total = 0;
  INFO("result=" << result.value << " cell=" << result.returnCell);
  VmValueInfo info;
  REQUIRE(session.valueInfo(result.value, info));
  INFO("alive=" << info.alive);
  REQUIRE(session.stringBytes(result.value, 0, 64, text, total));
  CHECK(text == "result");
}

// A task fault is scoped: the entry and every other fiber run to the end. It
// is not lost: with nobody joining the task, it is the run's outcome once
// nothing can run, where it used to leave the entry's 42.
// spec: VM-FIBER-001(2), VM-FIBER-003(2), VM-FIBER-004(1), VM-FIBER-004(2), VM-TRAP-011(1), VM-TRAP-011(2), VM-TRAP-002(5), VM-FIBER-011(1)
TEST_CASE("spawned fibers finish after entry return with faults scoped and hard traps terminal") {
  for (int outcome = 0; outcome != 3; ++outcome) {
    BytecodeBuilder childCode;
    childCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
    if (outcome == 1) childCode.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail));
    if (outcome == 2) {
      childCode.emitI32Const(1, 0);
      childCode.emitLdField(0, 1, 0);
    }
    childCode.emitI32Const(0, 73);
    childCode.emitRet(0);
    auto child = test::buildFunction("child", 2, 1, childCode, 1);
    BytecodeBuilder mainCode;
    mainCode.emitNewObj(1, 1);
    mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberSpawn), 1);
    mainCode.emitI32Const(0, 42);
    mainCode.emitRet(0);
    auto main = test::buildFunction("main", 2, 0, mainCode);
    auto module = test::buildModule({child, main}, 1);
    module.classLayouts.resize(2);
    module.classLayouts[1].isValid = true;
    module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
    module.typeIsRef = {0, 1};
    module.closures.push_back(ModuleClosureInfo{1, 0});
    std::vector<uint16_t> dispatched;
    VmHost host;
    host.trace = [&](const VmStepInfo& step) { dispatched.push_back(step.funcId); };
    const auto result = exec(module, 1, VmConfig{}, host);
    REQUIRE(dispatched.size() >= 6);
    for (size_t i = 0; i != 4; ++i) CHECK(dispatched[i] == 1);
    CHECK(dispatched[4] == 0);
    CHECK(dispatched.back() == 0);
    CHECK(result.trapped == (outcome != 0));
    if (outcome == 2) CHECK(result.code == TrapCode::NullDeref);
    if (outcome == 1) {
      CHECK(result.code == TrapCode::AssertFail);
      REQUIRE(result.notes.size() == 1);
      CHECK(result.notes[0].text == "fiber 1 faulted and was never joined");
    }
    if (outcome == 0) CHECK(result.value == 42);
  }
}

// spec: VM-FIBER-007(2), VM-FIBER-006(2)
TEST_CASE("a pre-cancelled fiber token is advisory and observable by the spawned worker") {
  BytecodeBuilder childCode;
  childCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
  childCode.emitLdLocal(1, 1);
  childCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberIsCancelled), 1);
  childCode.emitRet(0);
  auto child = test::buildFunction("cancel_observer", 2, 2, childCode, 2);
  BytecodeBuilder mainCode;
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberCancelSourceNew), 0);
  mainCode.emitMov(2, 0);
  mainCode.emitMov(1, 0);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberCancel), 1);
  mainCode.emitNewObj(1, 1);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberSpawnWithCancel), 2);
  mainCode.emitMov(1, 0);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberAwait), 1);
  mainCode.emitRet(0);
  auto main = test::buildFunction("main", 3, 0, mainCode);
  auto module = test::buildModule({child, main}, 1);
  module.classLayouts.resize(2);
  module.classLayouts[1].isValid = true;
  module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
  module.typeIsRef = {0, 1};
  module.closures.push_back(ModuleClosureInfo{1, 0});
  const auto result = exec(module, 1);
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK_FALSE(result.cancelled);
  CHECK(result.value == 1);
}

// spec: VM-FIBER-009(1), INTRINSIC-004(3)
TEST_CASE("the dispatch checks @timer_wait_ms's declared clock grant before its handler runs") {
  // The grant is the table's (caldril-contracts/intrinsics.json); the handler no
  // longer checks it, so this is the generated check, with one text.
  BytecodeBuilder code;
  code.emitI32Const(1, 0);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TimerWait), 1);
  code.emitI32Const(0, 42);
  code.emitRet(0);
  const auto fn = test::buildFunction("sleep", 2, 0, code);
  VmConfig config;
  for (const auto rights : {0u, service_rights::kDelegate}) {
    if (rights != 0)
      config.rootGrants = {{ServiceKind::Clock, rights}};
    const auto refused = exec(fn, config);
    CHECK(refused.trapped);
    CHECK(refused.code == TrapCode::GrantMissing);
    CHECK(refused.trapMsg.find("timer_wait_ms requires clock:invoke") != std::string::npos);
  }
  config.rootGrants = {{ServiceKind::Clock, service_rights::kInvoke}};
  const auto result = exec(fn, config);
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

// spec: VM-MACH-008(2), VM-FIBER-010(2), VM-FIBER-010(3), VM-FIBER-010(4), VM-FIBER-008(2), VM-TRAP-010(3)
TEST_CASE("shutdown cancels a bounded busy loop without requiring a yield") {
  BytecodeBuilder code;
  const auto loop = code.newLabel();
  code.emitI32Const(0, 10000);
  code.emitI32Const(1, -1);
  code.bind(loop);
  code.emitI32Add(0, 0, 1);
  code.emitBrTrue(0, loop);
  code.emitI32Const(0, 99);
  code.emitRet(0);
  auto fn = test::buildFunction("busy", 2, 0, code);
  VmConfig config;
  config.shutdown = std::make_shared<ShutdownSignal>();
  size_t boundaries = 0;
  VmHost host;
  host.trace = [&](const VmStepInfo&) {
    if (++boundaries == 10) {
      std::thread requester([&] { config.shutdown->request(); });
      requester.join();
    }
  };
  const auto result = exec(fn, config, host);
  CHECK_FALSE(result.trapped);
  CHECK(result.cancelled);
  CHECK(result.value == 0);
  CHECK(boundaries <= 10 + kCancelPollInstructions);
  CHECK(boundaries < 20000);
}

// spec: VM-TRAP-011(3)
TEST_CASE("cancellation cleanup failure is retained until other runnable cleanup finishes") {
  for (bool hardTrap : {false, true}) {
    NativeSchedulerFixture fixture;
    BytecodeBuilder failure;
    if (hardTrap) failure.emitLdField(0, 0, 0);
    else failure.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail));
    fixture.module.functions.push_back(test::buildFunction("failed_cleanup", 1, 0, failure));
    auto cleanup = std::make_unique<Fiber>();
    cleanup->id = 1;
    cleanup->isolateCancelUnwinding = true;
    CallFrame frame;
    frame.funcId = 1;
    frame.regs = test::cellsOf({0});
    cleanup->stack.push_back(std::move(frame));
    fixture.fibers.push_back(std::move(cleanup));
    fixture.queue = {1, 0};
    fixture.fibers[0]->isolateCancelUnwinding = true;
    fixture.isolate->requestCancel();
    bool entryRan = false;
    fixture.host.trace = [&](const VmStepInfo& info) {
      entryRan = entryRan || info.fiberId == 0;
    };
    const auto result = fixture.runScheduler();
    CHECK(entryRan);
    CHECK(result.trapped);
    CHECK_FALSE(result.cancelled);
    CHECK(result.code == (hardTrap ? TrapCode::NullDeref : TrapCode::AssertFail));
    CHECK(fixture.fibers[0]->result == 37);
  }
}

// spec: VM-FIBER-010(5), VM-TRAP-010(1), VM-TRAP-010(2), VM-FIBER-008(3)
TEST_CASE("shutdown inside an active finally waits for cleanup and bypasses catch handlers") {
  BytecodeBuilder code;
  const auto done = code.newLabel();
  const auto loop = code.newLabel();
  code.emitEnterFinally(done);
  const auto finallyPc = static_cast<uint32_t>(code.code().size());
  code.emitI32Const(0, 2000);
  code.emitI32Const(1, -1);
  code.bind(loop);
  code.emitI32Add(0, 0, 1);
  code.emitBrTrue(0, loop);
  const auto endFinallyPc = static_cast<uint32_t>(code.code().size());
  code.emitEndFinally();
  code.bind(done);
  code.emitI32Const(0, 99);
  code.emitRet(0);
  const auto catchPc = static_cast<uint32_t>(code.code().size());
  code.emitI32Const(0, 88);
  code.emitRet(0);
  auto fn = test::buildFunction("cleanup", 2, 0, code);
  fn.handlers.push_back({VmFunction::HandlerKind::Catch, catchPc,
                         static_cast<uint16_t>(TrapCode::AssertFail)});
  fn.tryRegions.push_back({0, catchPc, 0, 1});
  VmConfig config;
  config.shutdown = std::make_shared<ShutdownSignal>();
  bool reachedEndFinally = false;
  bool reachedCatch = false;
  VmHost host;
  host.trace = [&](const VmStepInfo& boundary) {
    if (boundary.pc == finallyPc) config.shutdown->request();
    reachedEndFinally = reachedEndFinally || boundary.pc == endFinallyPc;
    reachedCatch = reachedCatch || boundary.pc == catchPc;
  };
  const auto result = exec(fn, config, host);
  INFO(result.trapMsg);
  CHECK(reachedEndFinally);
  CHECK_FALSE(reachedCatch);
  CHECK_FALSE(result.trapped);
  CHECK(result.cancelled);
  CHECK(result.value == 0);
}

// spec: CONTRACT-SERVICE-001(1), CONTRACT-SERVICE-001(2), CONTRACT-SERVICE-001(3), CONTRACT-SERVICE-003(4)
TEST_CASE("service completions target only their admitted record and release their queue slot once") {
  ScriptedHost scripted(2);
  auto registration = scripted.services->find(ServiceKind::Clock);
  REQUIRE(registration);
  auto signal = std::make_shared<SchedulerSignal>();
  ServiceRequest request;
  request.service = ServiceKind::Clock;
  request.op = kNowMs;
  request.bytes = {11};
  REQUIRE(registration->admit());
  auto first = std::make_shared<ServiceCallState>(registration, request, signal);
  REQUIRE(registration->admit());
  auto second = std::make_shared<ServiceCallState>(registration, request, signal);
  CHECK_FALSE(registration->admit());
  auto firstHandle = std::make_shared<ServiceCall>(first);
  auto secondHandle = std::make_shared<ServiceCall>(second);
  CHECK(secondHandle->respond({22}));
  CHECK_FALSE(first->completed());
  REQUIRE(second->completed());
  CHECK(second->take().response == std::vector<uint8_t>{22});
  CHECK(registration->inflight() == 1);
  CHECK_FALSE(secondHandle->respond({99}));
  CHECK_FALSE(first->completed());
  CHECK(firstHandle->respond({33}));
  CHECK(first->take().response == std::vector<uint8_t>{33});
  CHECK(registration->inflight() == 0);
  firstHandle.reset();
  secondHandle.reset();
  first.reset();
  second.reset();
  CHECK(registration->inflight() == 0);
  CHECK(registration->admit());
  registration->release();
}

// spec: VM-FIBER-009(3), VM-CONF-007(1)
TEST_CASE("Scheduler signals wake only their own waiter") {
  SchedulerSignal first;
  SchedulerSignal second;

  auto waiter = std::async(std::launch::async, [&] { first.wait(10000); });

  second.notify();
  CHECK(waiter.wait_for(std::chrono::milliseconds(20)) ==
        std::future_status::timeout);

  first.notify();
  REQUIRE(waiter.wait_for(std::chrono::seconds(1)) ==
          std::future_status::ready);
  waiter.get();
}

// spec: VM-FIBER-009(1)
TEST_CASE("Time sleep parks on the VM timer with a clock grant") {
  BytecodeBuilder code;
  code.emitI32Const(1, 2);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TimerWait), 1);
  code.emitI32Const(0, 42);
  code.emitRet(0);
  auto fn = test::buildFunction("main", 2, 0, code);

  const auto result = exec(fn, test::grantedConfig());

  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

// spec: CONTRACT-SERVICE-002
TEST_CASE("A service that answers inline completes the request without parking") {
  ScriptedHost scripted;
  scripted.clock->handler = [](std::shared_ptr<ServiceCall> call) {
    CHECK(call->request().op == static_cast<uint32_t>(kNowMs));
    CHECK(call->request().service == ServiceKind::Clock);
    call->respond({42, 0, 0, 0});
  };

  const auto result = exec(
      requestFunction(0, false), test::grantedConfig(), scripted.host);

  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

// spec: VM-CONF-007(1), VM-FIBER-013(1), CONTRACT-SERVICE-004(15)
TEST_CASE("A waiting request parks its fiber while another fiber runs") {
  // The child fiber's args request completes the main fiber's parked line
  // read, so the answer can only arrive if main parked and child ran.
  BytecodeBuilder childCode;
  test::emitServiceRequest(childCode, ServiceKind::Args, kArgsCount);
  childCode.emitI32Const(0, 0);
  childCode.emitRet(0);
  auto child = test::buildFunction("completer", 5, 1, childCode, 1);

  BytecodeBuilder mainCode;
  mainCode.emitNewObj(4, 1);
  mainCode.emitMov(1, 4);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberSpawn), 1);
  test::emitServiceRequest(mainCode, ServiceKind::Console, kReadLine);
  test::emitReturnFirstResponseByte(mainCode);
  auto main = test::buildFunction("main", 5, 0, mainCode);

  auto module = test::buildModule({child, main}, 1);
  module.classLayouts.resize(2);
  module.classLayouts[1].isValid = true;
  module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
  module.typeIsRef = {0, 1};
  module.closures.push_back(ModuleClosureInfo{1, 0});

  ScriptedHost scripted;
  auto console = std::make_shared<test::ScriptedService>();
  test::addReservedService(*scripted.services, ServiceKind::Console, console);
  scripted.args->handler = [&](std::shared_ptr<ServiceCall> call) {
    const auto parked = console->takePending();
    REQUIRE(parked);
    parked->respond({73});
    call->respond({0, 0, 0, 0});
  };
  const auto result = exec(module, 1, test::grantedConfig(), scripted.host);

  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 73);
}

// spec: CONTRACT-SERVICE-002
TEST_CASE("A completion from another thread wakes the parked scheduler") {
  ScriptedHost scripted;
  std::thread completer;
  scripted.clock->handler = [&](std::shared_ptr<ServiceCall> call) {
    completer = std::thread([call] {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      call->respond({55});
    });
  };

  const auto result = exec(
      requestFunction(0, false), test::grantedConfig(), scripted.host);
  completer.join();

  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 55);
}

// spec: CONTRACT-SERVICE-002
TEST_CASE("A deadline ends a request the service never answers") {
  ScriptedHost scripted;

  const auto result = exec(
      requestFunction(20, true), test::grantedConfig(), scripted.host);

  INFO(result.trapMsg);
  REQUIRE_FALSE(result.trapped);
  CHECK(result.value == service_result::kDeadlineExceeded);
  CHECK(scripted.clock->cancelled == std::vector<uint32_t>{static_cast<uint32_t>(kNowMs)});

  // The service answers too late: the response is discarded, not delivered.
  const auto late = scripted.clock->takePending();
  REQUIRE(late);
  CHECK(late->isEnded());
  CHECK_FALSE(late->respond({9}));
  REQUIRE(scripted.clock->discarded.size() == 1);
  CHECK(scripted.clock->discarded.front() == std::vector<uint8_t>{9});
}

// spec: CONTRACT-SERVICE-002, VM-FIBER-007(1)
TEST_CASE("Fiber cancellation ends a waiting service request") {
  BytecodeBuilder childCode;
  test::emitServiceRequest(childCode, ServiceKind::Console, kReadLine);
  test::emitReturnErrorCode(childCode);
  auto child = test::buildFunction("child", 5, 2, childCode, 2);

  BytecodeBuilder mainCode;
  mainCode.emitIntrinsic(
      static_cast<uint16_t>(IntrinsicId::FiberCancelSourceNew), 0);
  mainCode.emitMov(2, 0);
  mainCode.emitNewObj(1, 1);
  mainCode.emitIntrinsic(
      static_cast<uint16_t>(IntrinsicId::FiberSpawnWithCancel), 2);
  mainCode.emitMov(3, 0);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
  mainCode.emitMov(1, 2);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberCancel), 1);
  mainCode.emitMov(1, 3);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberAwait), 1);
  mainCode.emitRet(0);
  auto main = test::buildFunction("main", 5, 0, mainCode);

  auto module = test::buildModule({child, main}, 1);
  module.classLayouts.resize(2);
  module.classLayouts[1].isValid = true;
  module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
  module.typeIsRef.resize(2);
  module.typeIsRef[1] = 1;
  module.closures.push_back(ModuleClosureInfo{1, 0});

  ScriptedHost scripted;
  auto console = std::make_shared<test::ScriptedService>();
  test::addReservedService(*scripted.services, ServiceKind::Console, console);
  const auto result = exec(module, 1, test::grantedConfig(), scripted.host);

  INFO(result.trapMsg);
  REQUIRE_FALSE(result.trapped);
  CHECK(result.value == service_result::kCancelled);
  CHECK(console->cancelled.size() == 1);
  console->pending.clear();
}

// spec: HOST-NATIVE-004(2), VM-FIBER-008(1)
TEST_CASE("shutdown from another thread ends the requests a finally waits on") {
  // The first request is pending when the shutdown arrives, and ends. Cleanup
  // goes on to make the second, which the second shutdown ends.
  BytecodeBuilder code;
  const auto done = code.newLabel();
  code.emitEnterFinally(done);
  test::emitServiceRequest(code, ServiceKind::Clock, kNowMs);
  test::emitServiceRequest(code, ServiceKind::Clock, kNowMs);
  code.emitEndFinally();
  code.bind(done);
  code.emitI32Const(0, 99);
  code.emitRet(0);

  ScriptedHost scripted;
  auto config = test::grantedConfig();
  config.shutdown = std::make_shared<ShutdownSignal>();
  std::vector<std::thread> hosts;
  scripted.clock->handler = [&](std::shared_ptr<ServiceCall> call) {
    hosts.emplace_back([&, call] {
      config.shutdown->request();
      while (!call->isEnded())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    });
  };
  const auto result = exec(test::buildFunction("cleanup", 5, 0, code), config, scripted.host);
  for (auto& host : hosts)
    host.join();

  INFO(result.trapMsg);
  CHECK(result.cancelled);
  CHECK_FALSE(result.trapped);
  CHECK(scripted.clock->requests == 2);
  CHECK(scripted.clock->cancelled.size() == 2);
}

// spec: CONTRACT-SERVICE-002
TEST_CASE("A service that drops a call ends the request as a terminated peer") {
  ScriptedHost scripted;
  scripted.clock->handler = [](std::shared_ptr<ServiceCall>) {};

  const auto result = exec(
      requestFunction(0, true), test::grantedConfig(), scripted.host);

  CHECK(result.trapped);
  CHECK(result.code == TrapCode::PeerTerminated);
}

// spec: CONTRACT-SERVICE-002
TEST_CASE("A service that throws ends the request as a terminated peer") {
  ScriptedHost scripted;
  scripted.clock->handler = [](std::shared_ptr<ServiceCall>) {
    throw std::runtime_error("clock failed");
  };

  const auto result = exec(
      requestFunction(0, true), test::grantedConfig(), scripted.host);

  CHECK(result.trapped);
  CHECK(result.code == TrapCode::PeerTerminated);
}

// spec: CONTRACT-SERVICE-002, CONTRACT-SERVICE-003(1)
TEST_CASE("Terminating a service ends its live requests and refuses new ones") {
  ScriptedHost scripted;
  std::thread terminator;
  scripted.clock->handler = [&](std::shared_ptr<ServiceCall> call) {
    scripted.clock->pending.push_back(call);  // keep it live
    terminator = std::thread([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      scripted.services->terminate(ServiceKind::Clock);
    });
  };

  const auto live = exec(
      requestFunction(0, true), test::grantedConfig(), scripted.host);
  terminator.join();
  CHECK(live.trapped);
  CHECK(live.code == TrapCode::PeerTerminated);

  const auto refused = exec(
      requestFunction(0, true), test::grantedConfig(), scripted.host);
  CHECK(refused.trapped);
  CHECK(refused.code == TrapCode::PeerTerminated);
  scripted.clock->pending.clear();
}

// spec: CONTRACT-SERVICE-003(2), CONTRACT-SERVICE-003(3), VM-CAP-006
TEST_CASE("Admission rejects busy services and exhausted budgets without starting work") {
  ScriptedHost busy(0);
  const auto rejected = exec(
      requestFunction(0, true), test::grantedConfig(), busy.host);
  REQUIRE_FALSE(rejected.trapped);
  CHECK(rejected.value == service_result::kBusy);
  CHECK(busy.clock->requests == 0);

  ScriptedHost scripted;
  auto config = test::grantedConfig();
  config.rootBudget.inflightRequests = 0;
  const auto exhausted = exec(requestFunction(0, true), config, scripted.host);
  REQUIRE_FALSE(exhausted.trapped);
  CHECK(exhausted.value == service_result::kBudgetExhausted);
  CHECK(scripted.clock->requests == 0);
}

// spec: CONTRACT-SERVICE-003(1), CONTRACT-SERVICE-003(3), VM-CAP-004, VM-MACH-008(1)
TEST_CASE("Service requests trap on missing authority, unknown operations, and absent services") {
  ScriptedHost scripted;
  scripted.clock->handler = [](std::shared_ptr<ServiceCall> call) { call->respond({1}); };

  const auto ungranted = exec(requestFunction(0, true), VmConfig{}, scripted.host);
  CHECK(ungranted.trapped);
  CHECK(ungranted.code == TrapCode::GrantMissing);

  VmConfig delegateOnly;
  delegateOnly.rootGrants = {
      ServiceGrant{ServiceKind::Clock, service_rights::kDelegate}};
  const auto withoutRight = exec(requestFunction(0, true), delegateOnly, scripted.host);
  CHECK(withoutRight.trapped);
  CHECK(withoutRight.code == TrapCode::GrantMissing);

  BytecodeBuilder unknownOp;
  test::emitServiceRequest(unknownOp, ServiceKind::Clock, 99);
  test::emitReturnErrorCode(unknownOp);
  const auto unknown = exec(
      test::buildFunction("main", 5, 0, unknownOp), test::grantedConfig(), scripted.host);
  CHECK(unknown.trapped);
  CHECK(unknown.code == TrapCode::InvalidCallArgs);

  const auto noServices = exec(requestFunction(0, true), test::grantedConfig());
  CHECK(noServices.trapped);
  CHECK(noServices.code == TrapCode::PeerTerminated);
  CHECK(scripted.clock->requests == 0);
}

// spec: VM-FIBER-005(1), VM-FIBER-005(2), VM-FIBER-006(1)
TEST_CASE("Async task protocol spawns, polls, yields, joins, and reads the value") {
  BytecodeBuilder workerCode;
  workerCode.emitLdLocal(1, 0);
  workerCode.emitLdField(2, 1, 0);
  workerCode.emitLdField(3, 1, 1);
  workerCode.emitI32Const(5, 42);
  workerCode.emitStField(3, 0, 5);
  workerCode.emitStField(2, 2, 3);
  workerCode.emitBoolConst(4, true);
  workerCode.emitStField(2, 1, 4);
  workerCode.emitI32Const(0, 0);
  workerCode.emitRet(0);
  auto worker = test::buildFunction("async_worker", 6, 1, workerCode, 1);
  worker.regTypes = {
      VmValueType::I32,
      VmValueType::Object,
      VmValueType::Object,
      VmValueType::Object,
      VmValueType::Bool,
      VmValueType::I32};
  worker.localTypes = {VmValueType::Object};

  BytecodeBuilder mainCode;
  const auto poll = mainCode.newLabel();
  const auto done = mainCode.newLabel();
  mainCode.emitNewObj(4, 1);
  mainCode.emitNewObj(5, 2);
  // Allocate the result in the parent store so the worker can publish it.
  mainCode.emitNewObj(6, 3);
  mainCode.emitStField(5, 0, 4);
  mainCode.emitStField(5, 1, 6);
  mainCode.emitMov(1, 5);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberSpawn), 1);
  mainCode.emitStField(4, 0, 0);
  mainCode.bind(poll);
  mainCode.emitLdField(2, 4, 1);
  mainCode.emitBrTrue(2, done);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
  mainCode.emitBr(poll);
  mainCode.bind(done);
  mainCode.emitLdField(1, 4, 0);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberAwait), 1);
  mainCode.emitLdField(6, 4, 2);
  mainCode.emitLdField(7, 6, 0);
  mainCode.emitRet(7);
  auto main = test::buildFunction("main", 8, 0, mainCode);
  main.regTypes = {
      VmValueType::Handle,
      VmValueType::Handle,
      VmValueType::Bool,
      VmValueType::Handle,
      VmValueType::Object,
      VmValueType::Object,
      VmValueType::Object,
      VmValueType::I32};
  // r0 and r1 stage the intrinsics' results and arguments, a fiber id or the
  // environment, as compiled call windows do.
  main.regRoles.assign(8, RmodValueSlotRole::Ordinary);
  main.regRoles[0] = RmodValueSlotRole::Transport;
  main.regRoles[1] = RmodValueSlotRole::Transport;

  auto module = test::buildModule({worker, main}, 1);
  module.classLayouts.resize(4);
  auto& taskLayout = module.classLayouts[1];
  taskLayout.isValid = true;
  taskLayout.headerSlots = VmModule::kObjectHeaderSlots;
  taskLayout.fieldCount = 3;
  taskLayout.fieldIsRef = {0, 0, 1};
  auto& environmentLayout = module.classLayouts[2];
  environmentLayout.isValid = true;
  environmentLayout.headerSlots = VmModule::kObjectHeaderSlots;
  environmentLayout.fieldCount = 2;
  environmentLayout.fieldIsRef = {1, 1};
  auto& resultLayout = module.classLayouts[3];
  resultLayout.isValid = true;
  resultLayout.headerSlots = VmModule::kObjectHeaderSlots;
  resultLayout.fieldCount = 1;
  resultLayout.fieldIsRef = {0};
  module.typeIsRef = {0, 1, 1, 1};
  module.closures.push_back(ModuleClosureInfo{2, 0});

  const auto result = exec(module, 1);

  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

// spec: VM-CONF-008(1), VM-GC-002(1)
TEST_CASE("an object a task publishes outlives the task's fiber") {
  BytecodeBuilder workerCode;
  workerCode.emitLdLocal(1, 0);
  workerCode.emitLdField(2, 1, 0);
  workerCode.emitNewObj(3, 3);
  workerCode.emitStField(2, 2, 3);
  workerCode.emitBoolConst(4, true);
  workerCode.emitStField(2, 1, 4);
  workerCode.emitI32Const(0, 0);
  workerCode.emitRet(0);
  auto worker = test::buildFunction("reference_worker", 5, 1, workerCode, 1);
  worker.regTypes = {
      VmValueType::I32,
      VmValueType::Object,
      VmValueType::Object,
      VmValueType::Object,
      VmValueType::Bool};
  worker.localTypes = {VmValueType::Object};

  BytecodeBuilder mainCode;
  mainCode.emitNewObj(3, 1);
  mainCode.emitNewObj(4, 2);
  mainCode.emitStField(4, 0, 3);
  mainCode.emitMov(1, 4);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberSpawn), 1);
  mainCode.emitStField(3, 0, 0);
  mainCode.emitMov(1, 0);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberAwait), 1);
  mainCode.emitRet(0);
  auto main = test::buildFunction("main", 5, 0, mainCode);
  main.regTypes = {
      VmValueType::I32,
      VmValueType::Handle,
      VmValueType::Handle,
      VmValueType::Object,
      VmValueType::Object};

  auto module = test::buildModule({worker, main}, 1);
  module.classLayouts.resize(4);
  auto& taskLayout = module.classLayouts[1];
  taskLayout.isValid = true;
  taskLayout.headerSlots = VmModule::kObjectHeaderSlots;
  taskLayout.fieldCount = 3;
  taskLayout.fieldIsRef = {0, 0, 1};
  auto& environmentLayout = module.classLayouts[2];
  environmentLayout.isValid = true;
  environmentLayout.headerSlots = VmModule::kObjectHeaderSlots;
  environmentLayout.fieldCount = 1;
  environmentLayout.fieldIsRef = {1};
  auto& resultLayout = module.classLayouts[3];
  resultLayout.isValid = true;
  resultLayout.headerSlots = VmModule::kObjectHeaderSlots;
  module.typeIsRef = {0, 1, 1, 1};
  module.closures.push_back(ModuleClosureInfo{2, 0});

  const auto result = exec(module, 1);

  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 0);
}

// spec: VM-FIBER-005(1), VM-FIBER-005(2)
TEST_CASE("Fiber join parks until a yielded child publishes its result") {
  BytecodeBuilder childCode;
  childCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
  childCode.emitI32Const(0, 73);
  childCode.emitRet(0);
  auto child = test::buildFunction("child", 1, 1, childCode, 1);
  child.regTypes = {VmValueType::I32};
  child.localTypes = {VmValueType::Object};

  BytecodeBuilder mainCode;
  mainCode.emitNewObj(2, 1);
  mainCode.emitMov(1, 2);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberSpawn), 1);
  mainCode.emitMov(1, 0);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberAwait), 1);
  mainCode.emitRet(0);
  auto main = test::buildFunction("main", 3, 0, mainCode);
  main.regTypes = {
      VmValueType::I32,
      VmValueType::Handle,
      VmValueType::Object};

  auto module = test::buildModule({child, main}, 1);
  module.classLayouts.resize(2);
  module.classLayouts[1].isValid = true;
  module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
  module.typeIsRef = {0, 1};
  module.closures.push_back(ModuleClosureInfo{1, 0});

  const auto result = exec(module, 1);

  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 73);
}

// spec: VM-FIBER-007(1)
TEST_CASE("Cancellation wakes a fiber parked on a timer") {
  BytecodeBuilder childCode;
  childCode.emitI32Const(1, 10000);
  childCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TimerWait), 1);
  childCode.emitI32Const(0, 7);
  childCode.emitRet(0);
  auto child = test::buildFunction("child", 2, 2, childCode, 2);

  BytecodeBuilder mainCode;
  mainCode.emitIntrinsic(
      static_cast<uint16_t>(IntrinsicId::FiberCancelSourceNew), 0);
  mainCode.emitMov(2, 0);
  mainCode.emitNewObj(1, 1);
  mainCode.emitIntrinsic(
      static_cast<uint16_t>(IntrinsicId::FiberSpawnWithCancel), 2);
  mainCode.emitMov(3, 0);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
  mainCode.emitMov(1, 2);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberCancel), 1);
  mainCode.emitMov(1, 3);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberAwait), 1);
  mainCode.emitRet(0);
  auto main = test::buildFunction("main", 4, 0, mainCode);

  auto module = test::buildModule({child, main}, 1);
  module.classLayouts.resize(2);
  module.classLayouts[1].isValid = true;
  module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
  module.typeIsRef.resize(2);
  module.typeIsRef[1] = 1;
  module.closures.push_back(ModuleClosureInfo{1, 0});

  const auto result = exec(module, 1, test::grantedConfig());

  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 7);
}

// spec: VM-MACH-004(1), VM-MACH-005(2), CONTRACT-SERVICE-002
TEST_CASE("independent execution scopes survive a closed global registry and release pending work") {
  struct GlobalRegistryReset {
    ~GlobalRegistryReset() { globalIsolateRegistry().clear(); }
  } reset;
  globalIsolateRegistry().shutdown();
  REQUIRE(globalIsolateRegistry().isShuttingDown());

  auto module = test::buildModule({requestFunction(0, false)}, 0);
  LoadedProgram program;
  LoadedModule loaded;
  loaded.image = &module;
  program.modules.push_back(loaded);
  ScriptedHost firstHost;
  ScriptedHost secondHost;
  auto first = std::make_unique<VmSession>(VmSession::create(
      program, FuncRef{0, 0}, test::grantedConfig(), firstHost.host));
  auto second = VmSession::create(
      program, FuncRef{0, 0}, test::grantedConfig(), secondHost.host);
  const auto park = [](VmSession& session) {
    VmStepInfo boundary;
    for (int step = 0; step < 100; ++step) {
      const auto kind = session.step(boundary);
      if (kind != VmStepKind::Stepped) return kind;
    }
    return VmStepKind::Stepped;
  };
  REQUIRE(park(*first) == VmStepKind::Blocked);
  REQUIRE(park(second) == VmStepKind::Blocked);
  auto firstCall = firstHost.clock->takePending();
  auto secondCall = secondHost.clock->takePending();
  REQUIRE(firstCall);
  REQUIRE(secondCall);
  CHECK(firstCall->request().client != kInvalidIsolateId);
  CHECK(secondCall->request().client != kInvalidIsolateId);
  CHECK(globalIsolateRegistry().size() == 0);

  first.reset();
  CHECK(firstCall->isEnded());
  CHECK_FALSE(firstCall->respond({99}));
  CHECK(firstHost.clock->cancelled.size() == 1);
  CHECK_FALSE(secondCall->isEnded());
  REQUIRE(secondCall->respond({42}));
  const auto result = second.run();
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
  CHECK(globalIsolateRegistry().size() == 0);
}

// spec: VM-FIBER-005(1), VM-FIBER-008(3)
TEST_CASE("fiber await returns zero for a cancelled target before or after parking") {
  for (const bool parked : {true, false}) {
    NativeSchedulerFixture fixture;
    BytecodeBuilder code;
    code.emitI32Const(1, 1);
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberAwait), 1);
    code.emitRet(0);
    fixture.module.functions[0] = test::buildFunction("await_cancelled", 2, 0, code);
    fixture.fibers[0]->stack[0].regs = test::cellsOf({99, 0});
    auto target = std::make_unique<Fiber>();
    target->id = 1;
    target->isolateCancelPending = true;
    fixture.fibers.push_back(std::move(target));
    fixture.queue = parked ? ReadyQueue{0, 1} : ReadyQueue{1, 0};
    const auto result = fixture.runScheduler();
    CHECK_FALSE(result.trapped);
    CHECK_FALSE(result.cancelled);
    CHECK(result.value == 0);
  }
}

} // namespace caldril::vm
