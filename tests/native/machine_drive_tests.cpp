// The machine's budgeted drive (HOST-WASM-STEP).
//
// A host that owns the only thread advances the machine in slices rather than
// handing it one. These hold that drive to the same answer the thread-backed
// run reaches, and check that the budget is what bounds a slice.

#include <algorithm>
#include <memory>
#include <optional>
#include <vector>

#include "doctest.h"
#include "runtime/vm/isolate/execution_context.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/module_loader.h"
#include "runtime/vm/shutdown.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/test_services.h"
#include "support/vm_test_helpers.h"

namespace caldril::vm {

namespace {

// A straight run of `additions` increments, so the number of instruction
// boundaries a drive has to get through is known: two constants, one add per
// increment, and the return.
std::vector<ModuleImage> countingImages(int32_t additions) {
  BytecodeBuilder code;
  code.emitI32Const(0, 0);
  code.emitI32Const(1, 1);
  for (int32_t index = 0; index < additions; ++index)
    code.emitI32Add(0, 0, 1);
  code.emitRet(0);
  return {test::buildModule({test::buildFunction("counting", 2, 0, code)}, 0)};
}

VmConfig machineDrivenConfig() {
  VmConfig config;
  config.contexts = makeMachineDrivenExecutionContexts();
  return config;
}

} // namespace

// spec: HOST-STEP-002(1), HOST-STEP-002(2)
TEST_CASE("a budgeted drive reaches the same answer as a run") {
  auto images = countingImages(64);
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));

  auto session = VmSession::create(program, FuncRef{0, 0}, machineDrivenConfig());

  VmDriveReport report;
  uint64_t drives = 0;
  uint64_t boundaries = 0;
  do {
    report = session.drive(8);
    boundaries += report.stepsUsed;
    ++drives;
    REQUIRE(drives < 10000);
  } while (report.state != VmDriveState::Exited);

  const auto* result = session.driveResult();
  REQUIRE(result != nullptr);
  CHECK_FALSE(result->trapped);
  CHECK(result->value == 64);
  // Sixty-seven boundaries cannot fit in one drive of eight.
  CHECK(drives > 1);
  CHECK(boundaries == 67);
}

// spec: HOST-STEP-002(2), HOST-STEP-002(4)
TEST_CASE("a drive takes no more boundaries than its budget allows") {
  auto images = countingImages(64);
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));

  auto session = VmSession::create(program, FuncRef{0, 0}, machineDrivenConfig());
  const auto report = session.drive(4);
  CHECK(report.stepsUsed <= 4);
  CHECK(report.state != VmDriveState::Exited);
}

// spec: HOST-STEP-002(3)
TEST_CASE("a zero budget still makes progress") {
  auto images = countingImages(4);
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));

  auto session = VmSession::create(program, FuncRef{0, 0}, machineDrivenConfig());
  const auto report = session.drive(0);
  CHECK(report.stepsUsed >= 1);
}

// spec: HOST-STEP-002(2), HOST-STEP-002(5)
TEST_CASE("polling does not spend the first or last instruction credit") {
  auto images = countingImages(4);
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));
  auto session = VmSession::create(program, FuncRef{0, 0}, machineDrivenConfig());
  CHECK(session.poll().state == VmDriveState::Runnable);
  CHECK(session.drive(6).stepsUsed == 6);
  const auto beforeReturn = session.poll();
  CHECK(beforeReturn.state == VmDriveState::Runnable);
  CHECK(beforeReturn.stepsUsed == 0);
  REQUIRE(session.drive(1).state == VmDriveState::Exited);
  CHECK(session.poll().state == VmDriveState::Exited);
  REQUIRE(session.driveResult());
  CHECK(session.driveResult()->value == 4);

  auto badEntry = VmSession::create(program, FuncRef{0, 1}, machineDrivenConfig());
  CHECK(badEntry.driveResult() == nullptr);
  CHECK(badEntry.poll().state == VmDriveState::Exited);
  REQUIRE(badEntry.driveResult());
  CHECK(badEntry.driveResult()->code == TrapCode::InvalidEntry);
}

namespace {

// The clock request of the tests below, as charged units:
// I32_CONST 1; BoolToString 1 + A = 9; MOV 1; StringToUtf8 of "false" 14; MOV, I32_CONST,
// GrantLookup, MOV, I32_CONST, I32_CONST 1 each; ServiceRequest of a
// five-byte request 1. Completion pays one waiter visit, two allocations, two array
// passes and two fill units for the result object, for 21 units. The
// rest of the program seven instructions of one unit.
constexpr uint64_t kRequestUnits = 32;
constexpr uint64_t kResponseUnits = 21;
constexpr uint64_t kAfterResponseUnits = 7;

// The program, its images and the clock it asks, kept alive together: a
// loaded program points into its images.
struct ClockRequest {
  std::vector<ModuleImage> images;
  LoadedProgram program;
  std::shared_ptr<test::ScriptedService> clock = std::make_shared<test::ScriptedService>();
  std::optional<VmSession> session;
  std::vector<VmStepInfo> trace;

  ClockRequest() {
    BytecodeBuilder code;
    test::emitServiceRequest(code, ServiceKind::Clock, 1);
    test::emitReturnFirstResponseByte(code);
    images.push_back(test::buildModule({test::buildFunction("read", 5, 0, code)}, 0));
    REQUIRE(loadProgram(images, program, nullptr));
    VmHost host;
    host.trace = [&](const VmStepInfo& step) { trace.push_back(step); };
    host.services = std::make_shared<ServiceDirectory>();
    test::addReservedService(*host.services, ServiceKind::Clock, clock);
    session.emplace(VmSession::create(program, FuncRef{0, 0}, test::grantedConfig(), host));
  }
};

} // namespace

// spec: HOST-STEP-002(2), HOST-STEP-002(5), HOST-STEP-004(2), VM-DIAG-001(4)
TEST_CASE("a parked request is charged at its first dispatch and its response in the poll that completes it") {
  ClockRequest run;
  auto& session = run.session;
  auto& clock = run.clock;
  const auto parked = session->drive(kRequestUnits);
  CHECK(parked.stepsUsed == kRequestUnits);
  CHECK(parked.state == VmDriveState::Blocked);
  const auto idle = session->drive(10);
  CHECK(idle.stepsUsed == 0);
  CHECK(idle.state == VmDriveState::Blocked);
  auto request = clock->takePending();
  REQUIRE(request);
  request->respond({42});
  const auto dispatches = run.trace.size();
  REQUIRE(dispatches > 0);
  VmStackFrame frame;
  REQUIRE(session->frame(0, frame));
  CHECK(frame.pc == run.trace.back().pc);
  CHECK(frame.resumePc > frame.pc);
  // A completion carries its own work and creates no dispatch trace row.
  const auto completed = session->poll();
  CHECK(completed.state == VmDriveState::Runnable);
  CHECK(completed.stepsUsed == kResponseUnits);
  CHECK(run.trace.size() == dispatches);
  const auto rest = session->drive(kAfterResponseUnits);
  CHECK(rest.stepsUsed == kAfterResponseUnits);
  REQUIRE(rest.state == VmDriveState::Exited);
  CHECK(session->driveResult()->value == 42);
}

// spec: HOST-STEP-002(2), HOST-STEP-002(3)
TEST_CASE("an instruction overdraws a partly spent step and completes in that step") {
  ClockRequest run;
  auto& session = run.session;
  auto& clock = run.clock;
  // I32_CONST spends one unit. The string starts with four left and
  // completes for nine more, stopping the slice at ten.
  const auto first = session->drive(5);
  CHECK(first.stepsUsed == 10);
  CHECK(first.state == VmDriveState::Runnable);
  const auto third = session->drive(1000);
  CHECK(third.stepsUsed == kRequestUnits - 10);
  CHECK(third.state == VmDriveState::Blocked);
  REQUIRE(clock->takePending());
}

// spec: HOST-STEP-004(1), HOST-STEP-004(3)
TEST_CASE("a drive that parks on a timer reports when to come back") {
  BytecodeBuilder code;
  code.emitI32Const(1, 50);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TimerWait), 1);
  code.emitI32Const(0, 7);
  code.emitRet(0);
  std::vector<ModuleImage> images{
      test::buildModule({test::buildFunction("parked", 2, 0, code)}, 0)};
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));

  auto session = VmSession::create(program, FuncRef{0, 0}, [] { auto config = machineDrivenConfig(); config.rootGrants = allServiceGrants(); return config; }());

  // Drive until the sleep parks the only fiber. Nothing else is runnable, so
  // the machine is waiting on time rather than on the host.
  VmDriveReport report;
  uint64_t drives = 0;
  do {
    report = session.drive(4);
    ++drives;
    REQUIRE(drives < 10000);
  } while (report.state == VmDriveState::Runnable);

  CHECK(report.state == VmDriveState::Idle);
  CHECK(report.deadlineMs >= 0);
  CHECK(report.deadlineMs <= 50);
}

// A host that drives the machine can also ask it to stop. The run path
// attaches the shutdown signal for the length of the run; a driven machine has
// no such moment, so the session holds the attachment instead. Without it a
// page could ask a program to stop and be ignored, which is what a browser
// host's stop button is.
// spec: VM-MACH-008(2)
TEST_CASE("a driven machine stops when the host asks it to") {
  // A loop long enough that it cannot finish before the request arrives.
  BytecodeBuilder code;
  const auto loop = code.newLabel();
  code.emitI32Const(0, 1000000);
  code.emitI32Const(1, -1);
  code.bind(loop);
  code.emitI32Add(0, 0, 1);
  code.emitBrTrue(0, loop);
  code.emitI32Const(0, 99);
  code.emitRet(0);
  std::vector<ModuleImage> images{
      test::buildModule({test::buildFunction("busy", 2, 0, code)}, 0)};
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));

  auto config = machineDrivenConfig();
  config.shutdown = std::make_shared<ShutdownSignal>();
  auto session = VmSession::create(program, FuncRef{0, 0}, config);

  VmDriveReport report = session.drive(64);
  REQUIRE(report.state != VmDriveState::Exited);

  config.shutdown->request();

  uint64_t drives = 0;
  do {
    report = session.drive(64);
    ++drives;
    REQUIRE(drives < 10000);
  } while (report.state != VmDriveState::Exited);

  const auto* result = session.driveResult();
  REQUIRE(result != nullptr);
  CHECK(result->cancelled);
  CHECK_FALSE(result->trapped);
}

// The same for a program parked in a yield loop rather than busy with work,
// which is what a program waiting for someone to type looks like.
// spec: VM-MACH-008(2)
TEST_CASE("a driven machine that is parked stops when the host asks it to") {
  BytecodeBuilder code;
  const auto loop = code.newLabel();
  code.bind(loop);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
  code.emitI32Const(0, 1);
  code.emitBrTrue(0, loop);
  code.emitI32Const(0, 7);
  code.emitRet(0);
  std::vector<ModuleImage> images{
      test::buildModule({test::buildFunction("parked", 2, 0, code)}, 0)};
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));

  auto config = machineDrivenConfig();
  config.shutdown = std::make_shared<ShutdownSignal>();
  auto session = VmSession::create(program, FuncRef{0, 0}, config);

  VmDriveReport report = session.drive(64);
  REQUIRE(report.state != VmDriveState::Exited);

  config.shutdown->request();

  uint64_t drives = 0;
  do {
    report = session.drive(64);
    ++drives;
    REQUIRE(drives < 10000);
  } while (report.state != VmDriveState::Exited);

  const auto* result = session.driveResult();
  REQUIRE(result != nullptr);
  CHECK(result->cancelled);
  CHECK_FALSE(result->trapped);
}

TEST_CASE("a budgeted drive waits for the joining fiber after its worker stops") {
  for (const bool faulted : {false, true}) {
    BytecodeBuilder childCode;
    childCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
    if (faulted)
      childCode.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail));
    childCode.emitI32Const(0, 73);
    childCode.emitRet(0);
    auto child = test::buildFunction("worker", 1, 1, childCode, 1);
    child.regTypes = {VmValueType::I32};
    child.localTypes = {VmValueType::Object};

    BytecodeBuilder mainCode;
    mainCode.emitNewObj(2, 1);
    mainCode.emitMov(1, 2);
    mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberSpawn), 1);
    mainCode.emitMov(1, 0);
    mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberAwait), 1);
    mainCode.emitI32Const(1, 1);
    mainCode.emitI32Add(0, 0, 1);
    mainCode.emitRet(0);
    auto main = test::buildFunction("joiner", 3, 0, mainCode);
    main.regTypes = {VmValueType::I32, VmValueType::Handle, VmValueType::Object};
    auto module = test::buildModule({child, main}, 1);
    module.classLayouts.resize(2);
    module.classLayouts[1].isValid = true;
    module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
    module.typeIsRef = {0, 1};
    module.closures.push_back(ModuleClosureInfo{1, 0});
    const auto expected = exec(module, 1);
    if (!faulted) REQUIRE(expected.value == 74);

    std::vector<ModuleImage> images{module};
    LoadedProgram program;
    REQUIRE(loadProgram(images, program, nullptr));
    for (const uint64_t budget : {1, 4, 100}) {
      auto session = VmSession::create(program, FuncRef{0, 1}, machineDrivenConfig());
      VmDriveReport report;
      uint64_t drives = 0;
      do {
        report = session.drive(budget);
        REQUIRE(++drives < 10000);
      } while (report.state != VmDriveState::Exited);
      const auto* actual = session.driveResult();
      REQUIRE(actual != nullptr);
      CHECK(actual->trapped == expected.trapped);
      CHECK(actual->code == expected.code);
      CHECK(actual->value == expected.value);

      IsolateConfig childConfig;
      childConfig.program = &program;
      childConfig.isolates = std::make_shared<IsolateRegistry>();
      childConfig.entryFuncId = 1;
      childConfig.contexts = makeMachineDrivenExecutionContexts();
      Isolate childIsolate(1);
      childIsolate.start(childConfig, ByteVec{});
      REQUIRE(childIsolate.beginMachineDrive());
      VmStepKind childKind;
      drives = 0;
      do {
        uint64_t used = 0;
        childKind = childIsolate.driveSlice(budget, used);
        // A spawn can finish its frame fill and publication on a partly
        // spent slice. These fixtures use at most 12 units in one operation.
        CHECK(used <= budget + 12);
        REQUIRE(++drives < 10000);
      } while (childKind == VmStepKind::Stepped ||
               childKind == VmStepKind::Yielded ||
               childKind == VmStepKind::Blocked);
      childIsolate.endMachineDrive();
      // A driven child publishes completion on this thread, without waiting
      // for the host thread to exit. Its scalar return crosses the bytes-only
      // isolate ABI only after the joiner has resumed and completed.
      CHECK(childIsolate.isDone());
      CHECK_FALSE(childIsolate.exit().ok);
      CHECK(childIsolate.exit().code ==
            (faulted ? expected.code : TrapCode::InvalidArray));
      childIsolate.join();
    }
  }
}

// spec: HOST-STEP-002(1), VM-FIBER-001(3)
// A spent step budget is not a scheduling point. The caller spawns a worker,
// then runs past several budgets before it writes the shared field and joins;
// the worker must not run in between, so every budget reaches the run's answer.
TEST_CASE("a spent step budget does not let a spawned fiber run first") {
  BytecodeBuilder childCode;
  childCode.emitLdLocal(1, 0);
  childCode.emitLdField(0, 1, 0);
  childCode.emitI32TimesTen(0, 2);
  childCode.emitI32Const(2, 2);
  childCode.emitI32Add(0, 0, 2);
  childCode.emitStField(1, 0, 0);
  childCode.emitRet(0);
  auto child = test::buildFunction("worker", 3, 1, childCode, 1);
  child.regTypes = {VmValueType::I32, VmValueType::Object, VmValueType::I32};
  child.localTypes = {VmValueType::Object};

  BytecodeBuilder mainCode;
  mainCode.emitNewObj(2, 1);
  mainCode.emitMov(1, 2);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberSpawn), 1);
  // Work that outlasts every budget below before the caller pauses.
  mainCode.emitI32Const(3, 0);
  mainCode.emitI32Const(4, 1);
  for (int index = 0; index < 64; ++index)
    mainCode.emitI32Add(3, 3, 4);
  mainCode.emitLdField(3, 2, 0);
  mainCode.emitI32TimesTen(3, 4);
  mainCode.emitI32Const(4, 1);
  mainCode.emitI32Add(3, 3, 4);
  mainCode.emitStField(2, 0, 3);
  mainCode.emitMov(1, 0);
  mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberAwait), 1);
  mainCode.emitLdField(0, 2, 0);
  mainCode.emitRet(0);
  auto main = test::buildFunction("caller", 5, 0, mainCode);
  main.regTypes = {VmValueType::I32, VmValueType::Handle, VmValueType::Object,
                   VmValueType::I32, VmValueType::I32};
  auto module = test::buildModule({child, main}, 1);
  module.classLayouts.resize(2);
  module.classLayouts[1].isValid = true;
  module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
  module.classLayouts[1].fieldCount = 1;
  module.classLayouts[1].fieldIsRef = {0};
  module.typeIsRef = {0, 1};
  module.closures.push_back(ModuleClosureInfo{1, 0});

  // The caller writes first (1), then the worker (12).
  const auto expected = exec(module, 1);
  INFO(expected.trapMsg);
  REQUIRE_FALSE(expected.trapped);
  REQUIRE(expected.value == 12);

  std::vector<ModuleImage> images{module};
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));
  for (const uint64_t budget : {1, 4, 8, 100}) {
    INFO("budget " << budget);
    auto session = VmSession::create(program, FuncRef{0, 1}, machineDrivenConfig());
    VmDriveReport report;
    uint64_t drives = 0;
    do {
      report = session.drive(budget);
      REQUIRE(++drives < 10000);
    } while (report.state != VmDriveState::Exited);
    const auto* actual = session.driveResult();
    REQUIRE(actual != nullptr);
    CHECK_FALSE(actual->trapped);
    CHECK(actual->value == 12);
  }
}

} // namespace caldril::vm
