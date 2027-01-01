// The scheduler's index (VM-FIBER-012): a scheduling pass, and
// a root set, read the fibers that wait on a polled source or hold a root,
// not every fiber the isolate ever started, and give the same result as a
// walk of the whole table.

#include <doctest.h>

#include <functional>
#include <memory>
#include <vector>

#include "runtime/vm/timer_wheel.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_fibers.h"
#include "runtime/vm/vm_interpreter.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"
#include "support/frame_cells.h"

namespace caldril::vm {

namespace {

constexpr uint32_t kCellClass = 1;

struct SchedulerFixture {
  std::vector<ModuleImage> images; // the program points into these
  LoadedProgram program;
  GcMemoryManager memory;
  VmHost host;
  std::shared_ptr<IsolateRegistry> registry = std::make_shared<IsolateRegistry>();
  std::shared_ptr<Isolate> isolate;
  FiberTable fibers;
  std::vector<CancelSlot> cancelSlots{CancelSlot{}};
  ReadyQueue queue;
  FiberSchedulerState scheduler;

  explicit SchedulerFixture(ModuleImage image, VmConfig config = VmConfig{})
      : memory(config) {
    images.push_back(std::move(image));
    REQUIRE(loadProgram(images, program, nullptr));
    isolate = registry->get(registry->createIsolate());
    REQUIRE(isolate);
    REQUIRE(isolate->bindAuthority({}, nullptr));
  }

  const ModuleImage& image() const { return *program.modules[0].image; }

  // A fiber standing at `pc` of function `funcId`, with its registers.
  Fiber& addFiber(FiberStatus status, uint16_t funcId = 0, uint32_t pc = 0) {
    auto fiber = std::make_unique<Fiber>();
    fiber->id = static_cast<int32_t>(fibers.size());
    fiber->status = status;
    if (status != FiberStatus::Finished && status != FiberStatus::Faulted) {
      CallFrame frame;
      frame.funcId = funcId;
      frame.pc = pc;
      test::resizeCells(frame.regs, image().functions[funcId].regCount);
      test::resizeCells(frame.locals, image().functions[funcId].localCount);
      fiber->stack.push_back(std::move(frame));
    }
    fibers.push_back(std::move(fiber));
    return *fibers.back();
  }

  // The root set of exec(): from the scheduler's index, or from every fiber.
  RootSetView roots(bool fromIndex) const {
    RootSetView view;
    view.program = &program;
    const auto add = [&](const Fiber& fiber) {
      const auto result = cellI32(fiber.resultCell);
      if (result > 0) view.opaqueIdentities.push_back(result);
      for (const auto* exception : {&fiber.pending, &fiber.fault, &fiber.joinFault})
        if (*exception && (*exception)->payload > 0)
          view.opaqueIdentities.push_back(static_cast<int32_t>((*exception)->payload));
      for (const auto& frame : fiber.stack) {
        RootSetView::FrameView frameView{};
        frameView.fn = &image().functions[frame.funcId];
        frameView.regs = frame.regs;
        frameView.locals = frame.locals;
        view.frames.push_back(frameView);
      }
    };
    if (fromIndex) {
      scheduler.forEachRootedFiber(fibers, add);
    } else {
      for (const auto& fiber : fibers.live())
        if (fiber) add(*fiber);
    }
    return view;
  }

  VmStepKind step(int32_t& ran, uint64_t budget = 1) {
    VmStepInfo info;
    uint64_t used = 0;
    return scheduler.step(fibers, cancelSlots, queue, program, image(), image().functions[0],
        memory, [this] { return roots(true); }, host, *isolate, registry, info, budget,
        &used, &ran);
  }

  VmExecResult run() {
    return scheduler.run(fibers, cancelSlots, queue, program, image(), image().functions[0],
        memory, [this] { return roots(true); }, host, *isolate, registry);
  }
};

ModuleImage returnsAtOnce() {
  BytecodeBuilder code;
  code.emitRet(0);
  return test::buildModule({test::buildFunction("returns", 1, 0, code)}, 0);
}

bool isWaiter(int32_t id) { return id == 1001 || id == 1501 || id == 1502 || id == 2400; }

} // namespace

// VM-FIBER-012(2)
TEST_CASE("expired timers with equal deadlines wake by fiber id") {
  SchedulerFixture fixture(returnsAtOnce());
  TimerWheel timers;
  const auto deadline = std::chrono::steady_clock::now();
  for (int id = 0; id < 4; ++id) {
    auto& fiber = fixture.addFiber(FiberStatus::Blocked);
    fiber.waitKind = FiberWaitKind::Timer;
    fiber.wakeDeadline = deadline;
    timers.add(fiber);
  }
  std::vector<int32_t> expected{0, 1, 2, 3};
  SUBCASE("all four are waiting") {}
  SUBCASE("cancelling a sleeper invalidates its entry") {
    auto& cancelled = *fixture.fibers[1];
    cancelled.status = FiberStatus::Runnable;
    cancelled.waitKind = FiberWaitKind::None;
    ++cancelled.waitGeneration;
    expected = {0, 2, 3};
  }
  SUBCASE("an interval re-arms after the other sleepers") {
    timers.wakeExpired(fixture.fibers, fixture.queue);
    REQUIRE(fixture.queue.ids() == expected);
    fixture.queue = {};
    // The original interval (fiber 0) parks last on its next tick.
    for (const int id : {1, 2, 3, 0}) {
      auto& fiber = *fixture.fibers[id];
      fiber.status = FiberStatus::Blocked;
      fiber.waitKind = FiberWaitKind::Timer;
      ++fiber.waitGeneration;
      timers.add(fiber);
    }
  }
  SUBCASE("the earlier deadline wins even with a higher id") {
    auto& earlier = *fixture.fibers[3];
    earlier.wakeDeadline -= std::chrono::milliseconds(1);
    ++earlier.waitGeneration;
    timers.add(earlier);
    expected = {3, 0, 1, 2};
  }
  SUBCASE("a stale expired generation cannot wake a new future sleep") {
    auto& rearmed = *fixture.fibers[1];
    rearmed.wakeDeadline += std::chrono::hours(1);
    ++rearmed.waitGeneration;
    timers.add(rearmed);
    expected = {0, 2, 3};
  }
  timers.wakeExpired(fixture.fibers, fixture.queue);
  CHECK(fixture.queue.ids() == expected);
}

// spec: VM-FIBER-012(2), VM-FIBER-001(2)
TEST_CASE("a pass wakes port waiters past finished fibers in the order the table walk does") {
  // Four receivers on one mailbox among 2,400 finished fibers, three queued
  // messages: the walk of the whole table wakes the first three receivers,
  // in id order. The indexed pass must wake the same three, in that order.
  const auto build = [](SchedulerFixture& fixture, PortId& port) {
    port = fixture.isolate->createPort();
    for (int i = 0; i < 3; ++i)
      REQUIRE(fixture.isolate->post(Message::makeBytes(port, ByteVec{{static_cast<uint8_t>(i)}})));
    for (int32_t id = 0; id <= 2400; ++id) {
      if (id == 0 || isWaiter(id)) {
        auto& fiber = fixture.addFiber(FiberStatus::Blocked);
        fiber.waitKind = id == 0 ? FiberWaitKind::Join : FiberWaitKind::Port;
        fiber.blockedOnPort = id == 0 ? kInvalidPortId : port;
      } else {
        fixture.addFiber(FiberStatus::Finished);
      }
    }
  };

  SchedulerFixture walked(returnsAtOnce());
  PortId walkedPort = kInvalidPortId;
  build(walked, walkedPort);
  REQUIRE(pumpIsolateMessages(*walked.isolate, walked.fibers, walked.queue) == 3);
  const std::vector<int32_t> expected{1001, 1501, 1502};
  REQUIRE(walked.queue.ids() == expected);

  SchedulerFixture indexed(returnsAtOnce());
  PortId indexedPort = kInvalidPortId;
  build(indexed, indexedPort);
  std::vector<int32_t> ran;
  for (int turn = 0; turn < 3; ++turn) {
    int32_t fiber = -1;
    const auto kind = indexed.step(fiber, 16);
    CHECK(kind == VmStepKind::Finished);
    ran.push_back(fiber);
  }
  CHECK(ran == expected);
  CHECK(indexed.fibers[0]->status == FiberStatus::Blocked);
}

// spec: VM-FIBER-012(1), VM-FIBER-005(1)
TEST_CASE("the scheduler's index forgets fibers once they stop") {
  // 5,000 children spawned and joined in turn, each with a fresh cell: the
  // table ends with 5,001 fibers, the index with a bounded few. (A child that
  // returned a positive value would stay listed for the root set, since its
  // result could name a slot.)
  constexpr int32_t kChildren = 5'000;
  BytecodeBuilder childCode;
  childCode.emitI32Const(0, 0);
  childCode.emitRet(0);
  auto child = test::buildFunction("child", 1, 1, childCode, 1);
  BytecodeBuilder mainCode;
  mainCode.emitI32Const(3, 0);
  mainCode.emitI32Const(4, kChildren);
  mainCode.emitI32Const(5, 0);
  mainCode.emitI32Const(6, 1);
  const auto loop = mainCode.newLabel();
  const auto done = mainCode.newLabel();
  mainCode.bind(loop);
  mainCode.emitI32Lt(7, 3, 4);
  mainCode.emitBrFalse(7, done);
  mainCode.emitNewObj(2, kCellClass);
  mainCode.emitMov(1, 2);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberSpawn), 1);
  mainCode.emitMov(1, 0);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberAwait), 1);
  mainCode.emitI32Add(5, 5, 6);
  mainCode.emitI32Add(3, 3, 6);
  mainCode.emitBr(loop);
  mainCode.bind(done);
  mainCode.emitRet(5);
  auto main = test::buildFunction("main", 8, 0, mainCode);
  main.regTypes = {VmValueType::I32, VmValueType::Handle, VmValueType::Object,
                   VmValueType::I32, VmValueType::I32, VmValueType::I32,
                   VmValueType::I32, VmValueType::Bool};
  auto module = test::buildModule({main, child}, 0);
  module.classLayouts.resize(2);
  module.classLayouts[kCellClass].isValid = true;
  module.classLayouts[kCellClass].headerSlots = VmModule::kObjectHeaderSlots;
  module.typeIsRef = {0, 1};
  module.closures.push_back(ModuleClosureInfo{kCellClass, 1});

  SchedulerFixture fixture(std::move(module));
  fixture.addFiber(FiberStatus::Runnable);
  fixture.queue.addTask(0);
  const auto result = fixture.run();
  INFO(result.trapMsg);
  REQUIRE_FALSE(result.trapped);
  CHECK(result.value == kChildren);
  CHECK(fixture.fibers.size() == kChildren + 1);
  // Each list is compacted when it doubles past 64 entries.
  CHECK(fixture.scheduler.indexedFiberCount() <= 4 * 64);
  CHECK(fixture.roots(true).frames.empty());
}

// spec: VM-FIBER-012(3), VM-GC-004(3)
TEST_CASE("a root set read through the index equals one read from the whole table") {
  BytecodeBuilder code;
  code.emitRet(0);
  auto fn = test::buildFunction("frame", 2, 1, code);
  fn.regTypes = {VmValueType::I32, VmValueType::Object};
  fn.localTypes = {VmValueType::Object};
  SchedulerFixture fixture(test::buildModule({fn}, 0));
  for (int32_t id = 0; id < 600; ++id) {
    switch (id % 6) {
      case 0: fixture.addFiber(FiberStatus::Finished); break;
      case 1: fixture.addFiber(FiberStatus::Finished).resultCell = static_cast<VmCell>(0x45); break;
      case 2: {
        auto& fiber = fixture.addFiber(FiberStatus::Faulted);
        fiber.fault = VmException{};
        fiber.fault->payload = 0x49;
        break;
      }
      case 3: fixture.addFiber(FiberStatus::Runnable); break;
      case 4: fixture.addFiber(FiberStatus::Blocked).waitKind = FiberWaitKind::Join; break;
      default: fixture.addFiber(FiberStatus::Faulted); break;
    }
  }
  // Admit and compact, as passes do.
  (void)fixture.scheduler.pendingTimeoutMs(fixture.fibers);
  const auto whole = fixture.roots(false);
  const auto viaIndex = fixture.roots(true);
  CHECK(viaIndex.opaqueIdentities == whole.opaqueIdentities);
  REQUIRE(viaIndex.frames.size() == whole.frames.size());
  for (std::size_t i = 0; i < whole.frames.size(); ++i)
    CHECK(viaIndex.frames[i].regs.data() == whole.frames[i].regs.data());
  // Fibers created after the last pass are read at once.
  fixture.addFiber(FiberStatus::Runnable);
  CHECK(fixture.roots(true).frames.size() == whole.frames.size() + 1);
}

// spec: VM-GC-003(4), VM-GC-003(2)
TEST_CASE("an allocation builds a root set only when a collection is due") {
  for (const uint32_t threshold : {4096u, 16u}) {
    CAPTURE(threshold);
    BytecodeBuilder code;
    for (int i = 0; i < 64; ++i)
      code.emitNewObj(1, kCellClass);
    code.emitRet(0);
    auto fn = test::buildFunction("allocate", 2, 0, code);
    fn.regTypes = {VmValueType::I32, VmValueType::Object};
    auto module = test::buildModule({fn}, 0);
    module.classLayouts.resize(2);
    module.classLayouts[kCellClass].isValid = true;
    module.classLayouts[kCellClass].headerSlots = VmModule::kObjectHeaderSlots;
    module.typeIsRef = {0, 1};
    VmConfig config;
    config.gcAllocThreshold = threshold;
    SchedulerFixture fixture(std::move(module), config);
    fixture.addFiber(FiberStatus::Runnable);
    int builds = 0;
    InterpreterContext context{fixture.program, fixture.image(), fixture.image().functions[0],
        fixture.memory,
        [&] { ++builds; return fixture.roots(false); }, fixture.host, *fixture.isolate,
        fixture.registry, 0, nullptr, nullptr, fixture.fibers, fixture.cancelSlots, fixture.queue};
    const auto result = runFiber(*fixture.fibers[0], context);
    CHECK(result.stop == FiberStop::Finished);
    // One build per collection: none below the threshold, 64 / 16 above it.
    CHECK(builds == (threshold > 64 ? 0 : 4));
  }
}

} // namespace caldril::vm
