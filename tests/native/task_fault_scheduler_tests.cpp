// Task faults where the scheduler state or an isolate is set
// up directly: a deadlock beside an unjoined fault, and a child isolate whose
// task faults with nobody joining it. The portable cases, run natively and in
// WebAssembly, are in tests/portable/task_fault_tests.cpp.

#include <doctest.h>

#include <memory>
#include <string>
#include <vector>

#include "runtime/vm/exception_roots.h"
#include "runtime/vm/fiber_faults.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/isolate/execution_context.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/module_loader.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_interpreter.h"
#include "runtime/vm/vm_traps.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"
#include "support/frame_cells.h"

namespace caldril::vm {

namespace {

constexpr uint16_t kLostMessage = 1; // string pool index of "lost task"

// Throws AssertFail with the message "lost task".
VmFunction lostTask() {
  BytecodeBuilder code;
  code.emitStringConst(1, kLostMessage);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TrapSetMessage), 1);
  code.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail));
  code.emitI32Const(0, 73);
  code.emitRet(0);
  return test::buildFunction("lost", 2, 1, code, 1);
}

} // namespace
// spec: VM-GC-007(4), VM-FIBER-011(8)
TEST_CASE("a queued delivery or live task keeps the rejection across collection") {
  GcMemoryManager heap(VmConfig{});
  FiberTable fibers;
  ReadyQueue jobs;
  auto& waiter = *fibers.emplace_back(std::make_unique<Fiber>());
  waiter.id = 0;
  waiter.status = FiberStatus::Blocked;
  waiter.waitKind = FiberWaitKind::Join;
  waiter.waitOwnerFiber = 1;
  auto& worker = *fibers.emplace_back(std::make_unique<Fiber>());
  worker.id = 1;
  worker.joinWaiters.push_back(0);
  worker.status = FiberStatus::Faulted;
  const auto payload = heap.allocString("reject");
  worker.fault = VmException{};
  worker.fault->payload = payload;
  worker.faultReport = std::make_shared<const VmExecResult>();
  worker.task = std::make_shared<TaskState>();
  worker.task->id = 1;
  const auto handle = heap.allocObject(1, 0);
  *heap.taskSlot(handle >> 2) = worker.task;
  fibers.publish(worker);
  wakeJoiners(worker, true, fibers, jobs);
  fibers.retire(worker);
  REQUIRE(waiter.joinFault);
  REQUIRE(waiter.joinedTask);
  RootSetView roots{};
  SUBCASE("only the queued delivery survives") {
    appendFiberRoots(waiter, roots);
  }
  SUBCASE("the live task can replay an observed fault") {
    fibers.unobserved.erase(1);
    roots.retainedReferences.push_back(handle);
  }
  heap.collect(roots);
  std::string_view text;
  REQUIRE(heap.tryGetString(payload >> 2, text));
  CHECK(text == "reject");
  waiter.joinFault.reset();
  waiter.joinedTask.reset();
  roots.retainedReferences.clear();
  heap.collect(roots);
  CHECK_FALSE(heap.tryGetString(payload >> 2, text));
  CHECK_FALSE(heap.taskSlot(handle >> 2));
}


// spec: VM-FIBER-012(4), VM-FIBER-011(8)
TEST_CASE("a completed typed task leaves no worker and only unobserved reports stay") {
  FiberTable fibers;
  std::vector<int32_t> order;
  fibers.push_back(std::make_unique<Fiber>());
  for (int id = 1; id <= 10000; ++id) {
    auto worker = std::make_unique<Fiber>();
    worker->id = id;
    auto state = std::make_shared<TaskState>();
    state->id = id;
    worker->task = state;
    worker->status = FiberStatus::Faulted;
    worker->fault = VmException{};
    worker->faultReport = std::make_shared<const VmExecResult>();
    fibers.push_back(std::move(worker));
    fibers.record(order, id);
    fibers.publish(*fibers[id]);
    fibers.retire(*fibers[id]);
    REQUIRE(state->settled);
    REQUIRE(state->fault);
    REQUIRE_FALSE(fibers[id]);
    if (id != 2) fibers.unobserved.erase(id);
  }
  CHECK(fibers.retained() == 1);
  CHECK(fibers.unobserved.size() == 1);
  CHECK(order.size() <= 64);
  const auto outcome = unjoinedFaultOutcome(order, fibers);
  REQUIRE(outcome);
  REQUIRE_FALSE(outcome->notes.empty());
  fibers.unobserved.erase(2);
  CHECK_FALSE(unjoinedFaultOutcome(order, fibers));
}

// The scheduler's order puts an unjoined fault ahead of a deadlock: the run
// reports the failure that was lost, not the wait it left behind.
// spec: VM-FIBER-003(3), VM-FIBER-011(1)
TEST_CASE("a deadlock beside an unjoined fault reports the fault") {
  ModuleImage module;
  BytecodeBuilder entry;
  entry.emitI32Const(0, 37);
  entry.emitRet(0);
  module = test::buildModule({test::buildFunction("entry", 1, 0, entry), lostTask()}, 0);
  module.stringPool = {"test", "lost task"};
  LoadedProgram program;
  LoadedModule loaded;
  loaded.image = &module;
  program.modules.push_back(loaded);
  GcMemoryManager memory{VmConfig{}};
  auto registry = std::make_shared<IsolateRegistry>();
  auto isolate = registry->get(registry->createIsolate());
  REQUIRE(isolate);
  REQUIRE(isolate->bindAuthority({}, nullptr));
  VmHost host;
  std::vector<CancelSlot> cancelSlots{CancelSlot{}};

  for (const bool withFault : {false, true}) {
    INFO(withFault);
    FiberTable fibers;
    // Fiber 0 waits in a join nothing will end.
    fibers.push_back(std::make_unique<Fiber>());
    CallFrame entryFrame;
    test::resizeCells(entryFrame.regs, 1);
    fibers[0]->stack.push_back(std::move(entryFrame));
    fibers[0]->status = FiberStatus::Blocked;
    fibers[0]->waitKind = FiberWaitKind::Join;
    ReadyQueue queue;
    if (withFault) {
      auto task = std::make_unique<Fiber>();
      task->id = 1;
      CallFrame frame;
      frame.funcId = 1;
      test::resizeCells(frame.regs, 2);
      test::resizeCells(frame.locals, 1);
      task->stack.push_back(std::move(frame));
      fibers.push_back(std::move(task));
      queue.addTask(1);
    }
    const auto result = runFiberScheduler(fibers, cancelSlots, queue, program, module, module.functions[0],
        memory, [] { return RootSetView{}; }, host, *isolate, registry);
    INFO(result.trapMsg);
    REQUIRE(result.trapped);
    if (withFault) {
      CHECK(result.code == TrapCode::AssertFail);
      CHECK(extractTrapMessage(result.trapMsg) == "lost task");
      REQUIRE(result.notes.size() == 1);
      CHECK(result.notes[0].text == "fiber 1 faulted and was never joined");
    } else {
      CHECK(result.code == TrapCode::InvalidIntrinsic);
      CHECK(result.trapMsg.find("no runnable fibers") != std::string::npos);
    }
  }
}

// A child isolate runs the same scheduler, so its unjoined fault makes its
// exit failed, with the fault's code and message, which a join of the child
// then traps with (VM-ISO-006(3)).
// spec: VM-FIBER-011(6)
TEST_CASE("a child isolate whose task faults unjoined exits failed with the fault") {
  for (const bool faults : {false, true}) {
    INFO(faults);
    // The child's entry spawns the task, then returns its own arguments.
    BytecodeBuilder entry;
    entry.emitNewObj(1, 1);
    entry.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberSpawn), 1);
    entry.emitLdLocal(0, 0);
    entry.emitRet(0);
    auto child = test::buildFunction("child", 2, 1, entry, 1);
    child.regTypes = {VmValueType::Handle, VmValueType::Object};
    child.localTypes = {VmValueType::Handle};
    BytecodeBuilder fine;
    fine.emitI32Const(0, 73);
    fine.emitRet(0);
    auto module = test::buildModule({faults ? lostTask() : test::buildFunction("fine", 1, 1, fine, 1), child}, 1);
    module.stringPool = {"test", "lost task"};
    module.classLayouts.resize(2);
    module.classLayouts[1].isValid = true;
    module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
    module.typeIsRef = {0, 1};
    module.closures.push_back(ModuleClosureInfo{1, 0});
    std::vector<ModuleImage> images{module};
    LoadedProgram program;
    REQUIRE(loadProgram(images, program, nullptr));

    IsolateConfig config;
    config.program = &program;
    config.isolates = std::make_shared<IsolateRegistry>();
    config.entryFuncId = 1;
    config.contexts = makeMachineDrivenExecutionContexts();
    Isolate isolate(1);
    isolate.start(config, ByteVec{std::vector<uint8_t>{7, 8}});
    REQUIRE(isolate.beginMachineDrive());
    VmStepKind kind;
    uint64_t drives = 0;
    do {
      uint64_t used = 0;
      kind = isolate.driveSlice(100, used);
      REQUIRE(++drives < 10000);
    } while (kind == VmStepKind::Stepped || kind == VmStepKind::Yielded || kind == VmStepKind::Blocked);
    isolate.endMachineDrive();
    REQUIRE(isolate.isDone());
    INFO(isolate.exit().trapMessage);
    if (faults) {
      CHECK_FALSE(isolate.exit().ok);
      CHECK(isolate.exit().code == TrapCode::AssertFail);
      CHECK(isolate.exit().trapMessage.find("lost task") != std::string::npos);
    } else {
      CHECK(isolate.exit().ok);
    }
    isolate.join();
  }
}

} // namespace caldril::vm
