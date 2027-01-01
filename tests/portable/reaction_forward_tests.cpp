#include "runtime/vm/fiber_faults.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/module_initialization.h"
#include "runtime/vm/verifier.h"
#include "support/scheduler_fixture.h"
#include "support/frame_cells.h"

namespace caldril::vm {

// VM-FIBER-006(5), VM-VER-015. Allocate a real opaque pair, then run one
// instruction against the source recorded by reaction registration.
TEST_CASE("reaction fault forwarding validates before claiming or observing") {
  auto setup = [](test::SchedulerFixture& f) {
    BytecodeBuilder code;
    code.emitUnary(Op::FIBER_PENDING, 1, 2);
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
    code.emitRet(0);
    f.module.functions[0] = test::buildFunction("reaction", 3, 0, code);
    test::resizeCells(f.fibers.front()->stack.front().regs, 3);
    REQUIRE(f.runFiberOnly().stop == FiberStop::Yielded);
  };
  test::SchedulerFixture fixture;
  setup(fixture);
  auto& worker = *fixture.fibers[0];
  auto& frame = worker.stack.front();
  auto& target = *fixture.fibers[1];
  auto& source = *fixture.fibers.emplace_back(std::make_unique<Fiber>());
  source.id = 2;
  source.status = FiberStatus::Faulted;
  auto& fault = source.fault.emplace();
  fault.code = static_cast<uint32_t>(TrapCode::AssertFail);
  fault.message = std::make_shared<const std::string>("private message");
  fault.payload = 13;
  fault.throwPc = 43;
  VmExecResult report;
  report.trapMsg = "original report";
  source.faultReport = std::make_shared<const VmExecResult>(std::move(report));
  worker.reactionSource = source.id;
  frame.regs[0] = 37;
  uint8_t mode = 0;
  auto handled = TrapCode::TypeMismatch;
  bool valid = false;
  bool forwarded = true;
  bool won = false;
  std::optional<test::SchedulerFixture> other;

  SUBCASE("first claim") { valid = won = true; }
  SUBCASE("outstanding claim") { valid = won = target.settlementClaimed = true; mode = 1; }
  SUBCASE("valid losing reaction") { valid = target.settlementClaimed = true; }
  SUBCASE("handled code goes through join") { valid = true; forwarded = false; handled = TrapCode::AssertFail; }
  SUBCASE("ordinary worker or spent reaction") { worker.reactionSource = -1; }
  SUBCASE("same source and target") { worker.reactionSource = 1; }
  SUBCASE("unfinished source") { source.status = FiberStatus::Blocked; }
  SUBCASE("outstanding mode requires claim") { mode = 1; }
  SUBCASE("completed claim cannot settle again") {
    mode = 1;
    target.status = FiberStatus::Finished;
    target.waitKind = FiberWaitKind::None;
    target.settlementClaimed = true;
  }
  SUBCASE("wrong seal") { frame.regs[2] = 0; }
  SUBCASE("another isolate with same public id") {
    setup(other.emplace());
    frame.regs[2] = other->fibers[0]->stack.front().regs[2];
  }
  SUBCASE("reserved mode bits") { mode = 2; }
  SUBCASE("unresolved code") { handled = static_cast<TrapCode>(0); }

  auto& fn = fixture.module.functions.front();
  fn.code.resize(frame.pc);
  fn.code.insert(fn.code.end(), {static_cast<uint8_t>(Op::FIBER_FORWARD_FAULT), 0,0, 1,0, 2,0,
                                static_cast<uint8_t>(handled), 0, mode, 0});
  BytecodeBuilder yield;
  yield.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
  yield.emitRet(0);
  fn.code.insert(fn.code.end(), yield.code().begin(), yield.code().end());
  fn.regTypes = {VmValueType::Bool, VmValueType::I32, VmValueType::Cap};
  std::string why;
  CHECK(verifyFunction(fixture.module, fn, &why) == (mode <= 1 && static_cast<uint8_t>(handled) != 0));
  const auto used = fixture.isolate->budget()->used(BudgetResource::Fibers);
  const auto queue = fixture.queue;
  const auto claimed = target.settlementClaimed;
  const auto status = target.status;
  const auto association = worker.reactionSource;
  const auto result = fixture.runFiberOnly();
  CHECK(result.stop == (valid ? FiberStop::Yielded : FiberStop::Trapped));
  CHECK(frame.regs[0] == (valid ? (forwarded ? 1 : 0) : 37));
  CHECK(worker.reactionSource == (valid ? -1 : association));
  CHECK(source.faultObserved == (valid && forwarded));
  CHECK(source.fault->throwPc == 43);
  CHECK(target.settlementClaimed == (won || claimed));
  CHECK(target.status == (won ? FiberStatus::Faulted : status));
  CHECK(fixture.queue.ids() == queue.ids());
  CHECK(fixture.isolate->budget()->used(BudgetResource::Fibers) == used - (won ? 1 : 0));
  REQUIRE(fixture.faults.size() == (won ? 1u : 0u));
  if (won) {
    REQUIRE(target.fault);
    CHECK(target.fault->code == fault.code);
    CHECK(target.fault->message == fault.message);
    CHECK(target.fault->payload == fault.payload);
    CHECK(target.fault->throwPc == fault.throwPc);
    REQUIRE(target.faultReport == source.faultReport);
    CHECK(target.faultReport->trapMsg == "original report");
  }
}

// VM-FIBER-006(5), VM-TRAP-011(3). An invalid forward during cancellation is
// retained as a cleanup failure. The rest of the runnable cleanup still runs.
TEST_CASE("a forwarding trap during cancellation preserves cleanup precedence") {
  test::SchedulerFixture fixture;
  BytecodeBuilder failure;
  failure.emitRet(0);
  auto fn = test::buildFunction("failed_cleanup", 3, 0, failure);
  fn.code.insert(fn.code.begin(), {static_cast<uint8_t>(Op::FIBER_FORWARD_FAULT),
                 0,0, 1,0, 2,0, static_cast<uint8_t>(TrapCode::AssertFail),0,0,0});
  fixture.module.functions.push_back(std::move(fn));
  auto cleanup = std::make_unique<Fiber>();
  cleanup->id = 1;
  cleanup->isolateCancelUnwinding = true;
  CallFrame frame;
  frame.funcId = 1;
  test::resizeCells(frame.regs, 3);
  cleanup->stack.push_back(std::move(frame));
  fixture.fibers.push_back(std::move(cleanup));
  fixture.queue = {1, 0};
  fixture.fibers[0]->isolateCancelUnwinding = true;
  fixture.isolate->requestCancel();
  const auto result = fixture.runScheduler();
  CHECK(result.trapped);
  CHECK_FALSE(result.cancelled);
  CHECK(result.code == TrapCode::InvalidCapability);
  CHECK(fixture.fibers[0]->result == 37);
}

// CONTRACT-HOST-012(1). Preparation ends before dispatching a reached forward.
TEST_CASE("preparation names the fault forwarding instruction and its location") {
  DecodedInst instruction{};
  instruction.op = Op::FIBER_FORWARD_FAULT;
  try {
    checkInitializationInstruction(instruction, "initializer", 21);
    FAIL("preparation dispatched FIBER_FORWARD_FAULT");
  } catch (const InitializationRefusal& refusal) {
    CHECK(refusal.reason == "reached FIBER_FORWARD_FAULT in initializer at pc 21");
  }
}

} // namespace caldril::vm
