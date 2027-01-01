// Task faults (VM-FIBER-003(3), VM-FIBER-004(1), VM-FIBER-005,
// VM-FIBER-011, VM-TRAP-011(1)). The suite runs in the native build and,
// under Node, in the WebAssembly build (eng/build-wasm.sh --test), so both
// machines are held to the same outcomes, through the straight run and
// through the budgeted drive that is the browser host's only one.
//
// A fiber's unhandled exception faults that fiber. A join that names it
// delivers the fault as a hard trap with the fault's own code, message and
// report; a fault no join delivers fails the run once nothing can run, with
// its report and a line saying it was never joined.

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "doctest.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/isolate/execution_context.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/module_loader.h"
#include "runtime/vm/shutdown.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_traps.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace {

using namespace caldril::vm;

constexpr uint16_t kMessage = 1; // string pool index of "lost task"

enum class Body { Throws, ThrowsAfterYield, HardTraps, Returns };

// A fiber body: optionally yield once, then throw `code` (with the message
// when `withMessage`), divide by zero, or return 73.
VmFunction body(std::string name, Body kind, TrapCode code = TrapCode::AssertFail, bool withMessage = true) {
  BytecodeBuilder b;
  if (kind == Body::ThrowsAfterYield)
    b.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
  if (kind == Body::Throws || kind == Body::ThrowsAfterYield) {
    if (withMessage) {
      b.emitStringConst(1, kMessage);
      b.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TrapSetMessage), 1);
    }
    b.emitThrow(static_cast<uint16_t>(code));
  }
  if (kind == Body::HardTraps) {
    b.emitI32Const(1, 0);
    b.emitLdField(0, 1, 0);
  }
  b.emitI32Const(0, 73);
  b.emitRet(0);
  return caldril::vm::test::buildFunction(std::move(name), 2, 1, b, 1);
}

// main spawns each body in order, keeping fiber i + 1's id in r(3 + i), then
// runs `rest` and returns r0. Bodies are functions 0..n-1 and main is n.
ModuleImage program(std::vector<VmFunction> bodies, const std::function<void(BytecodeBuilder&)>& rest) {
  BytecodeBuilder main;
  for (uint16_t index = 0; index < bodies.size(); ++index) {
    main.emitNewObj(1, static_cast<uint16_t>(index + 1));
    main.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberSpawn), 1);
    main.emitMov(static_cast<uint16_t>(3 + index), 0);
  }
  rest(main);
  const auto count = bodies.size();
  bodies.push_back(caldril::vm::test::buildFunction("main", static_cast<uint16_t>(3 + count), 0, main));
  auto module = caldril::vm::test::buildModule(std::move(bodies), static_cast<uint32_t>(count));
  module.stringPool = {"test", "lost task"};
  module.classLayouts.resize(count + 1);
  module.typeIsRef.assign(count + 1, 1);
  module.typeIsRef[0] = 0;
  for (uint16_t index = 0; index < count; ++index) {
    module.classLayouts[index + 1].isValid = true;
    module.classLayouts[index + 1].headerSlots = VmModule::kObjectHeaderSlots;
    module.closures.push_back(ModuleClosureInfo{static_cast<uint32_t>(index + 1), index});
  }
  return module;
}

uint16_t entryOf(const ModuleImage& module) {
  return static_cast<uint16_t>(module.functions.size() - 1);
}

void returns42(BytecodeBuilder& main) {
  main.emitI32Const(0, 42);
  main.emitRet(0);
}

void yieldsThenReturns42(BytecodeBuilder& main) {
  main.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
  returns42(main);
}

// Join fiber 1 (its id in r3), returning what the join gives.
void joinsFirst(BytecodeBuilder& main) {
  main.emitMov(1, 3);
  main.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberAwait), 1);
  main.emitRet(0);
}

std::string report(const ModuleImage& module, const VmExecResult& result) {
  LoadedProgram loaded;
  LoadedModule entry;
  entry.image = &module;
  loaded.modules.push_back(entry);
  return formatTrap(loaded, result);
}

// The same program through the budgeted drive, at the given budget.
VmExecResult drive(const ModuleImage& module, uint64_t budget, const std::shared_ptr<ShutdownSignal>& shutdown = {},
                   uint64_t shutdownAfterDrives = 0) {
  std::vector<ModuleImage> images{module};
  LoadedProgram loaded;
  REQUIRE(loadProgram(images, loaded, nullptr));
  VmConfig config;
  config.contexts = makeMachineDrivenExecutionContexts();
  config.shutdown = shutdown;
  auto session = VmSession::create(loaded, FuncRef{0, entryOf(module)}, config);
  VmDriveReport state;
  uint64_t drives = 0;
  do {
    if (shutdown && drives == shutdownAfterDrives)
      shutdown->request();
    state = session.drive(budget);
    REQUIRE(++drives < 100000);
  } while (state.state != VmDriveState::Exited);
  const auto* result = session.driveResult();
  REQUIRE(result != nullptr);
  return *result;
}

void requireNeverJoined(const VmExecResult& result, TrapCode code, const std::string& message, int32_t fiber) {
  INFO(result.trapMsg);
  REQUIRE(result.trapped);
  CHECK_FALSE(result.cancelled);
  CHECK(result.code == code);
  CHECK(extractTrapMessage(result.trapMsg) == message);
  REQUIRE_FALSE(result.notes.empty());
  CHECK(result.notes[0].text == "fiber " + std::to_string(fiber) + " faulted and was never joined");
  CHECK_FALSE(result.notes[0].at.has_value());
}

} // namespace

// spec: VM-FIBER-011(1), VM-FIBER-011(2), VM-FIBER-011(4), VM-FIBER-003(3), VM-FIBER-004(1), VM-TRAP-011(1)
TEST_CASE("an unjoined faulted fiber fails the run with its code, message and report") {
  const auto module = program({body("lost", Body::Throws)}, returns42);
  const auto result = exec(module, entryOf(module));
  requireNeverJoined(result, TrapCode::AssertFail, "lost task", 1);
  CHECK(result.notes.size() == 1);
  // The fault's own report: where it was raised, in the faulted fiber.
  REQUIRE_FALSE(result.stack.empty());
  CHECK(result.stack.front().funcName == "lost");
  // Fiber 0's return value is not the outcome.
  CHECK(result.value == 0);
  const auto text = report(module, result);
  INFO(text);
  CHECK(text.rfind("trap AssertFail: lost task\nstack:\n  at lost pc=0x", 0) == 0);
  CHECK(text.find("\nfiber 1 faulted and was never joined\n") != std::string::npos);

  // A fault with no message reports the reason its code implies.
  const auto bare = program({body("bare", Body::Throws, TrapCode::TypeMismatch, false)}, returns42);
  requireNeverJoined(exec(bare, entryOf(bare)), TrapCode::TypeMismatch, "unhandled exception", 1);

  // The drive reaches the same outcome at every budget.
  for (const uint64_t budget : {1, 3, 1000}) {
    INFO(budget);
    const auto driven = drive(module, budget);
    requireNeverJoined(driven, TrapCode::AssertFail, "lost task", 1);
    CHECK(report(module, driven) == text);
  }
}

// spec: VM-FIBER-011(3)
TEST_CASE("with several unjoined faults the first is reported and the rest are counted") {
  const auto two = program({body("first", Body::Throws), body("second", Body::Throws, TrapCode::TypeMismatch, false)}, returns42);
  const auto result = exec(two, entryOf(two));
  requireNeverJoined(result, TrapCode::AssertFail, "lost task", 1);
  REQUIRE(result.notes.size() == 2);
  CHECK(result.notes[1].text == "(1 more unjoined fault)");

  // Faults are listed in the order they happened, which the FIFO ready
  // queue decides: here fiber 2 faults first, because fiber 1 yields once
  // before it throws. (A drive whose budget ends a fiber's turn sends it to
  // the back of the queue too, so the drive here has a budget the program
  // never exhausts.)
  const auto three = program({body("late", Body::ThrowsAfterYield), body("early", Body::Throws, TrapCode::TypeMismatch, false),
                              body("third", Body::Throws, TrapCode::ServiceFailed, false)}, returns42);
  for (const auto& outcome : {exec(three, entryOf(three)), drive(three, 1000)}) {
    requireNeverJoined(outcome, TrapCode::TypeMismatch, "unhandled exception", 2);
    REQUIRE(outcome.notes.size() == 2);
    CHECK(outcome.notes[1].text == "(2 more unjoined faults)");
  }
}

// spec: VM-FIBER-005(1), VM-FIBER-005(2), VM-FIBER-005(3), VM-FIBER-011(1)
TEST_CASE("a join delivers the fault with its own code, message and report, and where it was joined") {
  // Joined after it faulted (the join finds it Faulted), and joined while
  // parked on it (the fault wakes the joiner).
  const auto after = program({body("lost", Body::Throws)}, [](BytecodeBuilder& main) {
    main.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
    joinsFirst(main);
  });
  const auto parked = program({body("lost", Body::ThrowsAfterYield)}, joinsFirst);
  for (const auto* module : {&after, &parked}) {
    for (const auto& result : {exec(*module, entryOf(*module)), drive(*module, 1), drive(*module, 1000)}) {
      INFO(result.trapMsg);
      REQUIRE(result.trapped);
      CHECK(result.code == TrapCode::AssertFail);
      CHECK(extractTrapMessage(result.trapMsg) == "lost task");
      REQUIRE_FALSE(result.stack.empty());
      CHECK(result.stack.front().funcName == "lost");
      // Observed: delivered by the join, never "never joined".
      CHECK(result.notes.empty());
      REQUIRE(result.stack.size() == 2);
      CHECK(result.stack[1].funcName == "main");
      const auto text = report(*module, result);
      INFO(text);
      CHECK(text.rfind("trap AssertFail: lost task\n", 0) == 0);
      CHECK(text.find("never joined") == std::string::npos);
    }
  }

  // The code is the fault's own, whatever it is: never InvalidIntrinsic.
  const auto typed = program({body("typed", Body::Throws, TrapCode::TypeMismatch, false)}, [](BytecodeBuilder& main) {
    main.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
    joinsFirst(main);
  });
  const auto result = exec(typed, entryOf(typed));
  REQUIRE(result.trapped);
  CHECK(result.code == TrapCode::TypeMismatch);
  CHECK(extractTrapMessage(result.trapMsg) == "unhandled exception");
}

// spec: VM-FIBER-011(5), VM-FIBER-003(3)
TEST_CASE("an unjoined fault outranks a host-requested shutdown") {
  // main lets the task fault, then spins until the host asks it to stop.
  const auto spin = [](BytecodeBuilder& main) {
    main.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
    const auto loop = main.newLabel();
    main.emitI32Const(0, 1000000);
    main.emitI32Const(1, -1);
    main.bind(loop);
    main.emitI32Add(0, 0, 1);
    main.emitBrTrue(0, loop);
    returns42(main);
  };
  for (const bool faults : {false, true}) {
    INFO(faults);
    const auto module = program({body("task", faults ? Body::Throws : Body::Returns)}, spin);
    VmConfig config;
    config.shutdown = std::make_shared<ShutdownSignal>();
    size_t boundaries = 0;
    VmHost host;
    host.trace = [&](const VmStepInfo&) {
      if (++boundaries == 200)
        config.shutdown->request();
    };
    const auto ran = exec(module, entryOf(module), config, host);
    const auto driven = drive(module, 64, std::make_shared<ShutdownSignal>(), 3);
    for (const auto& result : {ran, driven}) {
      if (faults) {
        // The exit is TRAPPED with the fault, not SHUTDOWN (14, item 27).
        requireNeverJoined(result, TrapCode::AssertFail, "lost task", 1);
      } else {
        CHECK(result.cancelled);
        CHECK_FALSE(result.trapped);
      }
    }
  }
}

// spec: VM-FIBER-004(1), VM-FIBER-004(2), VM-TRAP-011(1), VM-TRAP-011(2)
TEST_CASE("an entry fault and a hard trap still end the run at once") {
  // The entry fiber's own fault is the outcome, as before, even with a task
  // fault nobody joined: it ends the run before quiescence.
  const auto entry = program({body("lost", Body::Throws)}, [](BytecodeBuilder& main) {
    main.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
    main.emitThrow(static_cast<uint16_t>(TrapCode::TypeMismatch));
  });
  const auto byEntry = exec(entry, entryOf(entry));
  REQUIRE(byEntry.trapped);
  CHECK(byEntry.code == TrapCode::TypeMismatch);
  CHECK(byEntry.notes.empty());

  // A hard trap in a task ends the run from that task, ahead of an earlier
  // fault that is still waiting for a join: bugs trap at once.
  const auto hard = program({body("lost", Body::Throws), body("bug", Body::HardTraps)}, yieldsThenReturns42);
  for (const auto& result : {exec(hard, entryOf(hard)), drive(hard, 1)}) {
    REQUIRE(result.trapped);
    CHECK(result.code == TrapCode::NullDeref);
    CHECK(result.notes.empty());
  }

  // A task that finishes leaves the run its entry's result.
  const auto fine = program({body("fine", Body::Returns)}, returns42);
  const auto finished = exec(fine, entryOf(fine));
  CHECK_FALSE(finished.trapped);
  CHECK(finished.value == 42);
}

// spec: VM-FIBER-005(4), VM-FIBER-011(1), VM-EXEC-014(2)
TEST_CASE("fiber await searches the awaiter's handlers and keeps the raise site") {
  for (const bool late : {false, true}) {
    uint32_t start = 0, handler = 0;
    auto module = program({body("producer", Body::Throws)}, [&](BytecodeBuilder& main) {
      if (late)
        main.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
      main.emitMov(1, 3);
      start = static_cast<uint32_t>(main.code().size());
      main.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberAwait), 1);
      main.emitRet(0);
      handler = static_cast<uint32_t>(main.code().size());
      returns42(main);
    });
    auto& entry = module.functions.back();
    entry.tryRegions.push_back({start, handler, 0, 1});
    entry.handlers.push_back({VmFunction::HandlerKind::Catch, handler, static_cast<uint16_t>(TrapCode::TypeMismatch)});
    for (const auto& run : {exec(module, entryOf(module)), drive(module, 1)}) {
      REQUIRE(run.trapped);
      CHECK(run.code == TrapCode::AssertFail);
      CHECK(extractTrapMessage(run.trapMsg) == "lost task");
      CHECK(run.notes.empty());
      REQUIRE(run.stack.size() == 2);
      CHECK(run.stack[0].funcName == "producer");
      CHECK(run.stack[1].funcName == "main");
      CHECK(run.stack[1].pc == start);
    }
    entry.handlers[0].catchCode = static_cast<uint16_t>(TrapCode::AssertFail);
    for (const auto& run : {exec(module, entryOf(module)), drive(module, 1)}) {
      CHECK_FALSE(run.trapped);
      CHECK(run.value == 42);
    }
  }
}
