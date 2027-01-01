#include <doctest.h>

#include <algorithm>
#include <chrono>
#include <cfenv>
#include <future>
#include <ostream>
#include <string>
#include <thread>
#include <vector>

#include "common/source/source_manager.h"
#include "common/source/string_interner.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/isolate/error_propagation.h"
#include "runtime/vm/vm_traps.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_decode.h"
#include "runtime/vm/services/world_service.h"
#include "support/bytecode_builder.h"
#include "support/test_services.h"
#include "support/vm_test_helpers.h"

namespace caldril::vm {

// spec: VM-MACH-007(4), VM-FIBER-002(2)
TEST_CASE("step reports an outstanding timer while run waits for that work to finish") {
  BytecodeBuilder code;
  code.emitI32Const(1, 200);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TimerWait), 1);
  code.emitI32Const(0, 42);
  code.emitRet(0);
  std::vector<ModuleImage> images{test::buildModule({test::buildFunction("parked_timer", 2, 0, code)}, 0)};
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));
  auto session = VmSession::create(program, FuncRef{0, 0}, test::grantedConfig());
  VmStepInfo boundary;
  REQUIRE(session.step(boundary) == VmStepKind::Stepped);
  REQUIRE(session.step(boundary) == VmStepKind::Blocked);
  const auto start = std::chrono::steady_clock::now();
  CHECK(session.step(boundary) == VmStepKind::Blocked);
  CHECK(std::chrono::steady_clock::now() - start < std::chrono::milliseconds(100));
  auto running = std::async(std::launch::async, [&] { return session.run(); });
  CHECK(running.wait_for(std::chrono::milliseconds(20)) == std::future_status::timeout);
  const auto result = running.get();
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

// spec: VM-FIBER-003(1)
TEST_CASE("execution starts only entry fiber zero and reserves cancellation token zero") {
  BytecodeBuilder code;
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberCancelSourceNew), 0);
  code.emitRet(0);
  auto module = test::buildModule({test::buildFunction("entry", 1, 0, code)}, 0);
  std::vector<ModuleImage> images{module};
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));
  auto session = VmSession::create(program, FuncRef{0, 0});
  VmStepInfo info;
  CHECK(session.step(info) == VmStepKind::Stepped);
  CHECK(session.frameCount() == 1);
  CHECK(info.fiberId == 0);
  CHECK(info.frameDepth == 1);
  CHECK(session.run().value == 1); // First usable token follows reserved index zero.
  BytecodeBuilder invalid;
  invalid.emitI32Const(1, 0);
  invalid.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberIsCancelled), 1);
  invalid.emitRet(0);
  const auto result = exec(test::buildFunction("reserved_cancel", 2, 0, invalid));
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::InvalidIntrinsic);
}

// spec: VM-EXEC-003(2)
TEST_CASE("every decodable defined opcode reaches a registered execution handler") {
  for (size_t opcode = 0; opcode < opCount(); ++opcode) {
    if (!isValidOp(static_cast<uint8_t>(opcode)))
      continue;
    INFO(kOpInfo[opcode].name);
    VmFunction function;
    function.name = "dispatch_probe";
    function.regCount = 1;
    function.code.assign(16, 0);
    function.code[0] = static_cast<uint8_t>(opcode);
    uint32_t pc = 0;
    DecodedInst instruction;
    DecodeError error;
    REQUIRE(decodeInst(function.code, pc, instruction, error));
    // One step is bounded even for CALL self and branches. Invalid zero operands
    // may trap in the handler, but must never masquerade as a missing handler.
    // Load a valid entry point, then probe its interpreter with the decoded
    // opcode. The probe deliberately supplies no type patches or call sites.
    function.code.resize(pc);
    auto probe = std::move(function.code);
    BytecodeBuilder entry;
    entry.emitRet(0);
    function.code = entry.takeCode();
    std::vector<ModuleImage> images{test::buildModule({function}, 0)};
    LoadedProgram program;
    REQUIRE(loadProgram(images, program, nullptr));
    images[0].functions[0].code = std::move(probe);
    auto session = VmSession::create(program, FuncRef{0, 0});
    VmStepInfo boundary;
    const auto stop = session.step(boundary);
    if (stop == VmStepKind::Trapped || stop == VmStepKind::Faulted)
      CHECK(session.run().code != TrapCode::InvalidOpcode);
  }
}

// spec: VM-MACH-001(1), VM-MACH-001(2), VM-MACH-001(3), VM-MACH-007(1), VM-MACH-007(5)
TEST_CASE("single function module linked program and stepping agree on deterministic arithmetic") {
  BytecodeBuilder code;
  code.emitI32Const(0, 19);
  code.emitI32Const(1, 23);
  code.emitI32Add(2, 0, 1);
  code.emitRet(2);
  const auto function = test::buildFunction("main", 3, 0, code);
  std::vector<ModuleImage> images{test::buildModule({function}, 0)};
  LoadedProgram program;
  std::string error;
  REQUIRE(loadProgram(images, program, &error));
  const auto direct = exec(function);
  const auto module = exec(images[0], 0);
  const auto linked = exec(program, FuncRef{0, 0});
  auto session = VmSession::create(program, FuncRef{0, 0});
  VmStepInfo info;
  auto kind = VmStepKind::Stepped;
  for (int count = 0; count < 8 && kind == VmStepKind::Stepped; ++count)
    kind = session.step(info);
  REQUIRE(kind == VmStepKind::Finished);
  const auto stepped = session.run();
  for (const auto* result : {&direct, &module, &linked, &stepped}) {
    CHECK_FALSE(result->trapped);
    CHECK(result->value == 42);
    CHECK(result->code == TrapCode::None);
  }
}

// spec: VM-MACH-002(2), VM-MACH-002(3), VM-MACH-002(4)
TEST_CASE("an empty program reports the same invalid entry through run and step") {
  LoadedProgram program;
  const auto direct = exec(program, FuncRef{0, 0});
  REQUIRE(direct.trapped);
  CHECK(direct.code == TrapCode::InvalidEntry);
  CHECK(direct.trapMsg.find("invalid entry function") != std::string::npos);
  auto running = VmSession::create(program, FuncRef{0, 0});
  CHECK(running.frameCount() == 0u);
  const auto result = running.run();
  CHECK(result.trapped);
  CHECK(result.code == direct.code);
  CHECK(result.trapMsg == direct.trapMsg);
  auto stepping = VmSession::create(program, FuncRef{0, 0});
  VmStepInfo info;
  CHECK(stepping.step(info) == VmStepKind::Trapped);
  CHECK(stepping.frameCount() == 0u);
}

// spec: VM-MACH-002(1)
TEST_CASE("entry validation precedes the floating-point guard") {
  const int previous = std::fegetround();
  REQUIRE(previous != -1);
  struct RestoreRounding {
    int mode;
    ~RestoreRounding() { std::fesetround(mode); }
  } restore{previous};
  REQUIRE(std::fesetround(FE_UPWARD) == 0);
  CHECK(exec(LoadedProgram{}, FuncRef{0, 0}).code == TrapCode::InvalidEntry);
}

// spec: VM-EXEC-013(1), VM-EXEC-013(2)
TEST_CASE("the entry frame is charged to the isolate and counts toward peak depth") {
  BytecodeBuilder code;
  code.emitRet(0);
  std::vector<ModuleImage> images{test::buildModule({test::buildFunction("entry", 1, 0, code)}, 0)};
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));
  VmConfig config;
  config.rootBudget.maxCallDepth = 1;
  const auto direct = exec(program, FuncRef{0, 0}, config);
  auto session = VmSession::create(program, FuncRef{0, 0}, config);
  const auto stepped = session.run();
  for (const auto* result : {&direct, &stepped}) {
    REQUIRE_FALSE(result->trapped);
    CHECK(result->usage.peakCallDepth == 1);
    CHECK(result->usage.peakHeapBytes > 0);
  }

  config.rootBudget.maxHeapBytes = 1;
  CHECK(exec(program, FuncRef{0, 0}, config).code == TrapCode::BudgetExhausted);
  CHECK(VmSession::create(program, FuncRef{0, 0}, config).run().code == TrapCode::BudgetExhausted);
}

// spec: VM-MACH-002(1)
TEST_CASE("invalid module and function entry references never create a frame") {
  BytecodeBuilder code;
  code.emitRet(0);
  std::vector<ModuleImage> images{test::buildModule({test::buildFunction("entry", 1, 0, code)}, 0)};
  LoadedProgram program;
  std::string error;
  REQUIRE(loadProgram(images, program, &error));
  for (const auto entry : {FuncRef{1, 0}, FuncRef{0, 1}, FuncRef{65535, 65535}}) {
    const auto result = exec(program, entry);
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::InvalidEntry);
    CHECK(result.trapMsg.find("invalid entry function") != std::string::npos);
    auto session = VmSession::create(program, entry);
    CHECK(session.frameCount() == 0);
    VmStepInfo info;
    CHECK(session.step(info) == VmStepKind::Trapped);
    CHECK(session.frameCount() == 0);
  }
}

// spec: VM-EXEC-001(2), VM-EXEC-004(1), VM-EXEC-004(2), VM-EXEC-004(3), VM-EXEC-007(2), VM-VAL-001(6)
TEST_CASE("call frames zero initialize independent slots and restore caller locals") {
  BytecodeBuilder childCode;
  childCode.emitI32Const(0, 0);
  childCode.emitLdLocal(2, 0);
  childCode.emitRet(2);
  auto child = test::buildFunction("child", 3, 1, childCode);
  BytecodeBuilder mainCode;
  mainCode.emitI32Const(259, 123);
  mainCode.emitStLocal(0, 259);
  mainCode.emitCall(0);
  mainCode.emitLdLocal(1, 0);
  mainCode.emitRet(1);
  auto main = test::buildFunction("main", 260, 1, mainCode);
  std::vector<ModuleImage> images{test::buildModule({child, main}, 1)};
  LoadedProgram program;
  std::string error;
  REQUIRE(loadProgram(images, program, &error));
  auto session = VmSession::create(program, FuncRef{0, 1});
  VmStepInfo info;
  for (int step = 0; step != 3; ++step) REQUIRE(session.step(info) == VmStepKind::Stepped);
  REQUIRE(session.frameCount() == 2);
  uint32_t count = 0;
  REQUIRE(session.slotCount(0, VmSlotKind::Register, count));
  CHECK(count == 3);
  VmSlotValue slot;
  REQUIRE(session.slot(0, VmSlotKind::Local, 0, slot));
  CHECK(slot.bits == 0);
  REQUIRE(session.slot(0, VmSlotKind::Register, 2, slot));
  CHECK(slot.bits == 0);
  REQUIRE(session.slot(1, VmSlotKind::Local, 0, slot));
  CHECK(slot.bits == 123);
  REQUIRE(session.step(info) == VmStepKind::Stepped);
  CHECK(session.frameCount() == 2);
  const auto result = session.run();
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 123);
}

// spec: VM-MACH-007(2), VM-MACH-007(3), VM-EXEC-011(1), VM-EXEC-011(2), VM-DIAG-003(5), VM-DIAG-001(3)
TEST_CASE("trace and stepping report the same immutable instruction boundaries") {
  BytecodeBuilder code;
  code.emitI32Const(0, 17);
  code.emitI32Const(1, 25);
  code.emitI32Add(0, 0, 1);
  code.emitRet(0);
  auto fn = test::buildFunction("observed", 2, 0, code);
  std::vector<ModuleImage> images{test::buildModule({fn}, 0)};
  LoadedProgram program;
  std::string error;
  REQUIRE(loadProgram(images, program, &error));
  std::vector<VmStepInfo> trace;
  VmHost host;
  host.trace = [&](const VmStepInfo& boundary) { trace.push_back(boundary); };
  const auto traced = exec(program, FuncRef{0, 0}, VmConfig{}, host);
  REQUIRE_FALSE(traced.trapped);
  REQUIRE(trace.size() == 4);
  auto session = VmSession::create(program, FuncRef{0, 0});
  for (size_t index = 0; index != trace.size(); ++index) {
    VmStepInfo step;
    const auto kind = session.step(step);
    CHECK(kind == (index == 3 ? VmStepKind::Finished : VmStepKind::Stepped));
    CHECK(step.pc == trace[index].pc);
    CHECK(step.opcode == trace[index].opcode);
    CHECK(step.funcId == trace[index].funcId);
    CHECK(step.moduleIndex == trace[index].moduleIndex);
    CHECK(step.frameDepth == trace[index].frameDepth);
    trace[index].pc = 9999; // Mutating an observer-owned copy has no VM effect.
  }
  CHECK(session.run().value == traced.value);
}

// spec: VM-TRAP-001(1), VM-TRAP-001(2), VM-TRAP-001(4)
TEST_CASE("the closed trap taxonomy preserves every published name and authority ordinal") {
  const std::vector<std::string> expected{
      "None", "InvalidEntry", "FellOffEnd", "TruncatedInstruction", "InvalidOpcode",
      "InvalidReg", "InvalidLocal", "InvalidString", "InvalidArray", "NullDeref",
      "InvalidHandle", "TypeMismatch", "BadFieldIndex", "InvalidFunction", "InvalidCallArgs",
      "DivByZero", "BadBranch", "AssertFail", "InvalidIntrinsic", "CrossStoreRef",
      "IntegerOverflow", "InvalidTransfer", "InvalidCapability", "CapabilityWidening",
      "GrantMissing", "BudgetExhausted", "PeerTerminated", "ServiceFailed", "ServiceContractMismatch", "NativeFailed", "InvalidStore"};
  CHECK(static_cast<unsigned>(kLastTrapCode) == 30);
  for (size_t ordinal = 0; ordinal != expected.size(); ++ordinal)
    CHECK(trapCodeName(static_cast<TrapCode>(ordinal)) == expected[ordinal]);
  CHECK(static_cast<unsigned>(TrapCode::InvalidCapability) == 22);
  CHECK(static_cast<unsigned>(TrapCode::CapabilityWidening) == 23);
  CHECK(static_cast<unsigned>(TrapCode::GrantMissing) == 24);
  CHECK(static_cast<unsigned>(TrapCode::BudgetExhausted) == 25);
  CHECK(static_cast<unsigned>(TrapCode::PeerTerminated) == 26);
}

// spec: VM-DIAG-008(1), VM-DIAG-008(2), VM-DIAG-008(3)
TEST_CASE("isolate trap records and details agree on frame order and unknown locations") {
  LoadedProgram program;
  VmExecResult result;
  result.trapped = true;
  result.code = TrapCode::AssertFail;
  result.trapMsg = "vm.trap: assert failed at pc=0x002a";
  VmStackFrame inner;
  inner.funcName = "inner";
  inner.pc = 42;
  VmStackFrame outer;
  outer.pc = 3;
  result.stack = {inner, outer};
  const auto exit = captureIsolateTrap(result);
  CHECK_FALSE(exit.ok);
  CHECK(exit.code == result.code);
  std::string record;
  TrapStream stream{[](void* state, const char* json, size_t len) {
    *static_cast<std::string*>(state) = std::string(json, len);
  }, &record};
  stream.report(&program, result, 2, 1);
  const std::string prefix = R"({"type":"trap","isolate":2,"parent":1,)";
  REQUIRE(record.starts_with(prefix));
  const auto details = trapDetailsJson(program, result);
  CHECK(record == prefix + details.substr(1));
  CHECK(details.find(R"("function":"inner","pc":42,"source":null)") <
        details.find(R"("function":"<anon>","pc":3,"source":null)"));
  CHECK(details.find(R"("function":"<anon>","pc":3,"source":null)") != std::string::npos);
}

// spec: VM-DIAG-008(3)
TEST_CASE("isolate trap records escape function names and omit frames that exceed the bound") {
  LoadedProgram program;
  VmExecResult result;
  result.trapped = true;
  result.code = TrapCode::AssertFail;
  result.trapMsg = "vm.trap: assert failed at pc=0x0001";
  VmStackFrame frame;
  frame.funcName = std::string("in\tner") + std::string(300, 'x');
  frame.pc = 1;
  result.stack = {frame};
  std::string record;
  TrapStream stream{[](void* state, const char* json, size_t len) {
    *static_cast<std::string*>(state) = std::string(json, len);
  }, &record};
  stream.report(&program, result, 2, 1);
  CHECK(record.find(R"(in\u0009ner)") != std::string::npos);
  result.stack.front().funcName.resize(kTrapDetailsBytes, 'x');
  stream.report(&program, result, 2, 1);
  CHECK(record.size() <= kTrapDetailsBytes);
  CHECK(record.find(R"("frames":[])") != std::string::npos);
  CHECK(record.find(R"("truncated":true)") != std::string::npos);
}

// spec: VM-DIAG-002(2), VM-DIAG-002(3), VM-DIAG-011(7)
TEST_CASE("inspection is read only and ended sessions report no stale instruction depth") {
  BytecodeBuilder code;
  code.emitI32Const(0, 42);
  code.emitRet(0);
  std::vector<ModuleImage> images{test::buildModule({test::buildFunction("inspect", 1, 0, code)}, 0)};
  LoadedProgram program;
  std::string error;
  REQUIRE(loadProgram(images, program, &error));
  auto session = VmSession::create(program, FuncRef{0, 0});
  VmStepInfo info;
  REQUIRE(session.step(info) == VmStepKind::Stepped);
  for (int i = 0; i != 20; ++i) {
    VmSlotValue value;
    REQUIRE(session.slot(0, VmSlotKind::Register, 0, value));
    CHECK(value.bits == 42);
    VmStackFrame frame;
    CHECK(session.frame(0, frame));
  }
  CHECK(session.run().value == 42);
  for (int i = 0; i != 3; ++i) {
    info.frameDepth = 999;
    CHECK(session.step(info) == VmStepKind::Finished);
    CHECK(info.frameDepth == 0);
    CHECK(session.run().value == 42);
  }
}

namespace {

void attachSpan(VmFunction& fn, SourceSpan span) {
  fn.debug.spans.push_back(VmFunction::PcSpan{
      0, static_cast<uint32_t>(fn.code.size()), span});
}

} // namespace

// spec: VM-DIAG-002(1), VM-DIAG-003(1), VM-EXEC-001(1)
TEST_CASE("VmSession stepping reports monotonic bytecode positions and spans") {
  StringInterner strings;
  SourceManager sources;
  sources.strings = &strings;
  const auto source = sources.addBlob(strings.intern("debug"), "one plus two");

  BytecodeBuilder code;
  code.emitI32Const(0, 1);
  code.emitI32Const(1, 2);
  code.emitI32Add(2, 0, 1);
  code.emitRet(2);
  auto fn = test::buildFunction("main", 3, 0, code);
  attachSpan(fn, SourceSpan{source, 0, 12});

  std::vector<ModuleImage> images{test::buildModule({fn}, 0)};
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  auto session = VmSession::create(program, FuncRef{0, 0});
  std::vector<uint32_t> pcs;
  bool sawSpan = false;
  for (;;) {
    VmStepInfo info;
    const auto kind = session.step(info);
    if (kind == VmStepKind::Finished || kind == VmStepKind::Trapped ||
        kind == VmStepKind::Faulted)
      break;
    if (kind == VmStepKind::Stepped) {
      pcs.push_back(info.pc);
      sawSpan = sawSpan || info.span.has_value();
    }
  }

  CHECK_FALSE(pcs.empty());
  CHECK(std::is_sorted(pcs.begin(), pcs.end()));
  CHECK(sawSpan);
}

// --- Reading what a stopped program's handles point at ---

namespace {

// Step a session until one of its registers holds a reference, and report
// that handle. A debugger finds a value exactly this way: a slot reports a
// handle, and the handle is read through.
int32_t stepToHandle(VmSession& session, uint32_t reg) {
  for (int steps = 0; steps < 512; ++steps) {
    VmStepInfo info;
    const auto kind = session.step(info);
    if (kind != VmStepKind::Stepped)
      break;
    VmSlotValue slot;
    if (session.slot(0, VmSlotKind::Register, reg, slot) && slot.bits != 0)
      return static_cast<int32_t>(slot.bits);
  }
  return 0;
}

} // namespace

// VM-FIBER-006(7), VM-DIAG-013(7). A receipt outlives its worker.
TEST_CASE("a stopped session reads only its own bound task after worker retirement") {
  BytecodeBuilder code;
  code.emitNewObj(1, 2);
  code.emitUnary(Op::FIBER_PENDING, 1, 2);
  code.emitTernary(Op::FIBER_CLAIM, 0, 1, 2);
  code.emitUnary(Op::FIBER_FULFILL, 1, 2);
  code.emitNewObj(1, 2);  // Drop the last program root and collect.
  code.emitRet(0);
  auto fn = test::buildFunction("task", 3, 0, code);
  fn.regTypes = {VmValueType::Bool, VmValueType::Object, VmValueType::Cap};
  fn.regSlotTypes.resize(3);
  fn.regSlotTypes[1].typeId = 2;
  auto module = test::buildModule({std::move(fn)}, 0);
  LoadedProgram program{};
  LoadedModule loaded{};
  loaded.image = &module;
  program.modules.push_back(std::move(loaded));
  program.classLayouts.resize(3);
  program.classLayouts[2].isValid = true;
  program.classLayouts[2].headerSlots = VmModule::kObjectHeaderSlots;
  program.runtimeTypes.resize(3);
  program.runtimeTypes[2].kind = RuntimeTypeKind::Class;
  program.runtimeTypes[2].role = RmodIntrinsicTypeRole::Task;
  auto session = VmSession::create(program, FuncRef{0, 0}, test::collectAtEveryAllocation());
  const auto handle = stepToHandle(session, 1);
  REQUIRE(handle > 0);
  VmTaskState task;
  VmSlotValue result;
  CHECK_FALSE(session.taskObject(handle, task, result));  // not bound yet
  VmStepInfo step;
  REQUIRE(session.step(step) == VmStepKind::Stepped);
  REQUIRE(session.taskObject(handle, task, result));
  CHECK(task.kind == VmTaskKind::Running);
  CHECK_FALSE(result.hasType);
  CHECK(session.taskState(1, task));
  auto other = VmSession::create(program, FuncRef{0, 0});
  REQUIRE(other.step(step) == VmStepKind::Stepped);
  REQUIRE(other.step(step) == VmStepKind::Stepped);
  CHECK_FALSE(other.taskObject(handle, task, result));
  REQUIRE(session.step(step) == VmStepKind::Stepped);
  REQUIRE(session.step(step) == VmStepKind::Stepped);
  CHECK_FALSE(session.taskState(1, task));
  REQUIRE(session.taskObject(handle, task, result));
  CHECK(task.kind == VmTaskKind::Completed);
  CHECK_FALSE(result.hasType);
  REQUIRE(session.step(step) == VmStepKind::Stepped);
  VmValueInfo old;
  REQUIRE(session.valueInfo(handle, old));
  CHECK_FALSE(old.alive);
  CHECK_FALSE(session.taskObject(handle, task, result));
  CHECK(session.run().value == 1);
}

// spec: VM-LAYOUT-001(3), VM-VAL-003(3)
TEST_CASE("stopped session rejects a collected handle after its slot is reused") {
  BytecodeBuilder code;
  code.emitStringConst(1, 1);
  code.emitStLocal(0, 1);
  code.emitI32Const(1, 0);
  code.emitI32Const(1, 0); // Pause while the old handle is still rooted locally.
  code.emitI32Const(2, 0);
  code.emitStLocal(0, 2); // Drop the final root.
  code.emitNewObj(3, 1);  // collects, without touching the string slots
  code.emitStringConst(1, 2);
  code.emitRet(0);
  auto fn = test::buildFunction("debug_reuse", 4, 1, code);
  fn.regTypes = {VmValueType::I32, VmValueType::String, VmValueType::String, VmValueType::Object};
  fn.localTypes = {VmValueType::String};
  auto module = test::buildModule({fn}, 0);
  module.classLayouts.resize(2);
  module.classLayouts[1].isValid = true;
  module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
  module.stringPool.emplace_back("old");
  module.stringPool.emplace_back("replacement");
  LoadedProgram program;
  std::vector<ModuleImage> images{module};
  std::string error;
  REQUIRE(loadProgram(images, program, &error));
  auto session = VmSession::create(program, FuncRef{0, 0}, test::collectAtEveryAllocation());
  const auto old = stepToHandle(session, 1);
  REQUIRE(old > 0);
  VmStepInfo step;
  // Execute store-local and the register clearing instruction.
  REQUIRE(session.step(step) == VmStepKind::Stepped);
  REQUIRE(session.step(step) == VmStepKind::Stepped);
  const auto replacement = stepToHandle(session, 1);
  REQUIRE(replacement > 0);
  REQUIRE(replacement != old);
  CHECK((static_cast<uint32_t>(old) >> 2 & 0xFFFFFu) ==
        (static_cast<uint32_t>(replacement) >> 2 & 0xFFFFFu));
  VmValueInfo info;
  REQUIRE(session.valueInfo(old, info));
  CHECK_FALSE(info.alive);
  REQUIRE(session.valueInfo(replacement, info));
  CHECK(info.alive);
  std::string text;
  uint32_t total = 0;
  CHECK_FALSE(session.stringBytes(old, 0, 64, text, total));
  REQUIRE(session.stringBytes(replacement, 0, 64, text, total));
  CHECK(text == "replacement");
}

// spec: VM-DIAG-013(2), VM-DIAG-013(3)
TEST_CASE("A stopped session reads a string's bytes through its handle") {
  BytecodeBuilder code;
  code.emitStringConst(1, 1);
  code.emitI32Const(0, 0);
  code.emitRet(0);
  auto fn = test::buildFunction("main", 2, 0, code);

  auto module = test::buildModule({std::move(fn)}, 0);
  module.stringPool.emplace_back("hello, world");

  LoadedProgram program;
  std::string error;
  std::vector<ModuleImage> images{std::move(module)};
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  auto session = VmSession::create(program, FuncRef{0, 0});
  const auto handle = stepToHandle(session, 1);
  REQUIRE(handle != 0);

  VmValueInfo info;
  REQUIRE(session.valueInfo(handle, info));
  CHECK(info.kind == VmRefKind::String);
  CHECK(info.alive);
  CHECK(info.length == 12);

  std::string text;
  uint32_t total = 0;
  REQUIRE(session.stringBytes(handle, 0, 64, text, total));
  CHECK(text == "hello, world");
  CHECK(total == 12);

  // A window into it, and a window past its end.
  REQUIRE(session.stringBytes(handle, 7, 3, text, total));
  CHECK(text == "wor");
  CHECK(total == 12);
  REQUIRE(session.stringBytes(handle, 12, 8, text, total));
  CHECK(text.empty());

  // A handle that names no value is not read, and neither is a number.
  CHECK_FALSE(session.stringBytes(0, 0, 8, text, total));
  CHECK_FALSE(session.valueInfo(0, info));
  VmSlotValue element;
  CHECK_FALSE(session.arrayElement(handle, 0, element));
}

// spec: VM-DIAG-013(2), VM-DIAG-013(3)
TEST_CASE("A stopped session reads an array's elements through its handle") {
  BytecodeBuilder code;
  code.emitConstTid(1, 1);
  code.emitBoolConst(2, false);
  code.emitI32Const(3, 2);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayNew), 3);
  code.emitMov(4, 0);
  code.emitI32Const(2, 0);
  code.emitI32Const(3, 41);
  code.emitMov(1, 4);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArraySet), 3);
  code.emitMov(1, 4);
  code.emitI32Const(2, 1);
  code.emitI32Const(3, 42);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArraySet), 3);
  code.emitI32Const(0, 0);
  code.emitRet(0);
  auto fn = test::buildFunction("main", 5, 0, code);

  auto module = test::buildModule({std::move(fn)}, 0);
  module.typeIsRef = {0, 0};

  LoadedProgram program;
  std::string error;
  std::vector<ModuleImage> images{std::move(module)};
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  auto session = VmSession::create(program, FuncRef{0, 0});
  // Run the stores out, then read the array the register still holds.
  int32_t handle = 0;
  for (int steps = 0; steps < 512; ++steps) {
    VmStepInfo info;
    const auto kind = session.step(info);
    VmSlotValue slot;
    if (session.slot(0, VmSlotKind::Register, 4, slot) && slot.bits != 0)
      handle = static_cast<int32_t>(slot.bits);
    if (kind != VmStepKind::Stepped)
      break;
  }
  REQUIRE(handle != 0);

  VmValueInfo info;
  REQUIRE(session.valueInfo(handle, info));
  CHECK(info.kind == VmRefKind::Array);
  CHECK(info.alive);
  CHECK(info.length == 2);

  VmSlotValue element;
  REQUIRE(session.arrayElement(handle, 0, element));
  CHECK(element.bits == 41);
  REQUIRE(session.arrayElement(handle, 1, element));
  CHECK(element.bits == 42);
  // An index past the end reports nothing rather than reading on.
  CHECK_FALSE(session.arrayElement(handle, 2, element));
}

// spec: VM-DIAG-013(4), VM-DIAG-013(5), VM-DIAG-013(6)
TEST_CASE("A stopped session reads an object's fields by the names its class gives them") {
  BytecodeBuilder code;
  code.emitNewObj(4, 2);
  code.emitI32Const(3, 7);
  code.emitStField(4, 0, 3);
  code.emitStringConst(3, 1);
  code.emitStField(4, 1, 3);
  code.emitI32Const(0, 0);
  code.emitRet(0);
  auto fn = test::buildFunction("main", 5, 0, code);

  auto module = test::buildModule({std::move(fn)}, 0);
  module.stringPool.emplace_back("ada");
  module.classLayouts.resize(3);
  auto& layout = module.classLayouts[2];
  layout.isValid = true;
  layout.headerSlots = VmModule::kObjectHeaderSlots;
  layout.fieldCount = 2;
  layout.fieldIsRef = {0, 1};

  // A program the loader would have built: a class with two declared fields.
  LoadedProgram program{};
  LoadedModule loaded{};
  loaded.image = &module;
  program.modules.push_back(std::move(loaded));
  program.classLayouts = module.classLayouts;
  program.typeIsRef = {0, 0, 1};
  program.runtimeTypeKinds = {
      RuntimeTypeKind::Unknown, RuntimeTypeKind::Value, RuntimeTypeKind::Class};
  program.runtimeTypes.resize(3);
  program.runtimeTypes[1].kind = RuntimeTypeKind::Value;
  program.runtimeTypes[1].displayName = "i32";
  program.runtimeTypes[2].kind = RuntimeTypeKind::Class;
  program.runtimeTypes[2].displayName = "test.Person";
  program.runtimeClasses.resize(3);
  auto& runtimeClass = program.runtimeClasses[2];
  runtimeClass.isValid = true;
  RuntimeClassTemplateField age{};
  age.typeId = 1;
  age.storage = RmodCompilerValueKind::I32;
  age.slot = 0;
  age.name = "age";
  runtimeClass.fields.push_back(age);
  RuntimeClassTemplateField name{};
  name.typeId = 0;
  name.storage = RmodCompilerValueKind::Reference;
  name.slot = 1;
  name.isReference = true;
  name.name = "name";
  runtimeClass.fields.push_back(name);

  auto session = VmSession::create(program, FuncRef{0, 0});
  int32_t handle = 0;
  for (int steps = 0; steps < 512; ++steps) {
    VmStepInfo info;
    const auto kind = session.step(info);
    VmSlotValue slot;
    if (session.slot(0, VmSlotKind::Register, 4, slot) && slot.bits != 0)
      handle = static_cast<int32_t>(slot.bits);
    if (kind != VmStepKind::Stepped)
      break;
  }
  REQUIRE(handle != 0);

  VmValueInfo info;
  REQUIRE(session.valueInfo(handle, info));
  CHECK(info.kind == VmRefKind::Object);
  CHECK(info.alive);
  CHECK(info.typeId == 2);
  CHECK(info.typeName == "test.Person");
  CHECK(info.length == 2);
  CHECK(session.typeName(2) == "test.Person");

  VmFieldValue field;
  REQUIRE(session.objectField(handle, 0, field));
  CHECK(field.name == "age");
  CHECK(field.value.bits == 7);
  CHECK(field.value.type == VmValueType::I32);

  // A reference field comes back as a handle, which is read the same way.
  REQUIRE(session.objectField(handle, 1, field));
  CHECK(field.name == "name");
  std::string text;
  uint32_t total = 0;
  REQUIRE(session.stringBytes(static_cast<int32_t>(field.value.bits), 0, 32, text, total));
  CHECK(text == "ada");

  CHECK_FALSE(session.objectField(handle, 2, field));
}

// spec: VM-DIAG-003(2), VM-DIAG-003(3)
TEST_CASE("VmSession stepping retains timer state and terminal results") {
  BytecodeBuilder code;
  code.emitI32Const(1, 5);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TimerWait), 1);
  code.emitI32Const(0, 42);
  code.emitRet(0);
  auto fn = test::buildFunction("main", 2, 0, code);

  std::vector<ModuleImage> images{test::buildModule({fn}, 0)};
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  auto session = VmSession::create(program, FuncRef{0, 0}, test::grantedConfig());
  VmStepInfo info;
  CHECK(session.step(info) == VmStepKind::Stepped);
  CHECK(session.step(info) == VmStepKind::Blocked);
  CHECK(session.step(info) == VmStepKind::Blocked);

  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(session.step(info) == VmStepKind::Stepped);
  CHECK(session.step(info) == VmStepKind::Finished);
  CHECK(session.step(info) == VmStepKind::Finished);

  const auto result = session.run();
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

// spec: VM-DIAG-003(3), VM-DIAG-003(4)
TEST_CASE("VmSession run resumes a timer registered by step") {
  BytecodeBuilder code;
  code.emitI32Const(1, 5);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TimerWait), 1);
  code.emitI32Const(0, 42);
  code.emitRet(0);
  auto fn = test::buildFunction("main", 2, 0, code);

  std::vector<ModuleImage> images{test::buildModule({fn}, 0)};
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  auto session = VmSession::create(program, FuncRef{0, 0}, test::grantedConfig());
  VmStepInfo info;
  CHECK(session.step(info) == VmStepKind::Stepped);
  CHECK(session.step(info) == VmStepKind::Blocked);

  const auto result = session.run();
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

// spec: VM-DIAG-003(3), VM-DIAG-003(4)
TEST_CASE("VmSession stepping and run resume a parked service request") {
  BytecodeBuilder code;
  test::emitServiceRequest(code, ServiceKind::Clock, 1);
  test::emitReturnFirstResponseByte(code);
  auto fn = test::buildFunction("main", 5, 0, code);

  std::vector<ModuleImage> images{test::buildModule({fn}, 0)};
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  const auto stepUntil = [](VmSession& session, VmStepKind wanted) {
    VmStepInfo info;
    for (int32_t step = 0; step < 64; ++step) {
      const auto kind = session.step(info);
      if (kind == wanted)
        return true;
      if (kind != VmStepKind::Stepped)
        return false;
    }
    return false;
  };

  auto steppedClock = std::make_shared<test::ScriptedService>();
  VmHost steppedHost;
  steppedHost.services = std::make_shared<ServiceDirectory>();
  addReservedService(*steppedHost.services, ServiceKind::Clock, steppedClock);
  auto stepped = VmSession::create(
      program, FuncRef{0, 0}, test::grantedConfig(), steppedHost);
  REQUIRE(stepUntil(stepped, VmStepKind::Blocked));
  auto parked = steppedClock->takePending();
  REQUIRE(parked);
  parked->respond({42});
  CHECK(stepUntil(stepped, VmStepKind::Finished));
  CHECK(stepped.run().value == 42);

  auto runClock = std::make_shared<test::ScriptedService>();
  std::thread completer;
  runClock->handler = [&completer](std::shared_ptr<ServiceCall> call) {
    completer = std::thread([call] {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      call->respond({42});
    });
  };
  VmHost runHost;
  runHost.services = std::make_shared<ServiceDirectory>();
  addReservedService(*runHost.services, ServiceKind::Clock, runClock);
  auto resumed = VmSession::create(
      program, FuncRef{0, 0}, test::grantedConfig(), runHost);
  REQUIRE(stepUntil(resumed, VmStepKind::Blocked));
  const auto result = resumed.run();
  completer.join();
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

// spec: VM-DIAG-003(2), VM-DIAG-003(4)
TEST_CASE("VmSession retains a terminal trap across step and run") {
  BytecodeBuilder code;
  code.emitBoolConst(1, false);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::Assert), 1);
  code.emitI32Const(0, 0);
  code.emitRet(0);
  auto fn = test::buildFunction("main", 2, 0, code);

  std::vector<ModuleImage> images{test::buildModule({fn}, 0)};
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  auto session = VmSession::create(program, FuncRef{0, 0});
  VmStepInfo info;
  CHECK(session.step(info) == VmStepKind::Stepped);
  CHECK(session.step(info) == VmStepKind::Faulted);
  CHECK(session.step(info) == VmStepKind::Faulted);

  const auto result = session.run();
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::AssertFail);
}

// spec: VM-DIAG-003(3)
TEST_CASE("VmSession stepping resumes a fiber parked on a timer") {
  BytecodeBuilder mainCode;
  mainCode.emitI32Const(1, 5);
  mainCode.emitIntrinsic(
      static_cast<uint16_t>(IntrinsicId::TimerWait), 1);
  mainCode.emitI32Const(0, 7);
  mainCode.emitRet(0);
  auto main = test::buildFunction("main", 2, 0, mainCode);

  std::vector<ModuleImage> images{test::buildModule({main}, 0)};
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  auto session = VmSession::create(program, FuncRef{0, 0}, test::grantedConfig());
  bool blocked = false;
  bool finished = false;
  for (int attempt = 0; attempt < 200; ++attempt) {
    VmStepInfo info;
    const auto kind = session.step(info);
    if (kind == VmStepKind::Finished) {
      finished = true;
      break;
    }
    if (kind == VmStepKind::Trapped) {
      const auto result = session.run();
      FAIL(result.trapMsg);
    }
    REQUIRE(kind != VmStepKind::Faulted);
    if (kind == VmStepKind::Blocked) {
      blocked = true;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
  }

  CHECK(blocked);
  CHECK(finished);
}

// spec: VM-DIAG-010(2), VM-DIAG-010(3), VM-DIAG-010(4), VM-DIAG-011(3), VM-DIAG-011(6), VM-MACH-003
TEST_CASE("A resume stops before the instruction a breakpoint names") {
  BytecodeBuilder code;
  code.emitI32Const(0, 1);
  code.emitI32Const(1, 2);
  const auto addPc = static_cast<uint32_t>(code.code().size());
  code.emitI32Add(2, 0, 1);
  code.emitRet(2);
  auto fn = test::buildFunction("main", 3, 0, code);
  fn.regTypes = {VmValueType::I32, VmValueType::I32, VmValueType::I32};

  std::vector<ModuleImage> images{test::buildModule({fn}, 0)};
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  auto session = VmSession::create(program, FuncRef{0, 0});
  session.breakpoints().add(0, 0, addPc);

  VmStepInfo info;
  REQUIRE(session.resume(info) == VmStepKind::Stepped);
  CHECK(info.atBreakpoint);
  CHECK(info.pc == addPc);
  CHECK(info.frameDepth == 1);

  // The two constants ahead of the breakpoint have run; the add it names has not.
  VmSlotValue slot;
  REQUIRE(session.slot(0, VmSlotKind::Register, 0, slot));
  CHECK(slot.bits == 1);
  CHECK(slot.hasType);
  CHECK(slot.type == VmValueType::I32);
  REQUIRE(session.slot(0, VmSlotKind::Register, 1, slot));
  CHECK(slot.bits == 2);
  REQUIRE(session.slot(0, VmSlotKind::Register, 2, slot));
  CHECK(slot.bits == 0);

  uint32_t registerCount = 0;
  REQUIRE(session.slotCount(0, VmSlotKind::Register, registerCount));
  CHECK(registerCount == 3);
  CHECK_FALSE(session.slot(0, VmSlotKind::Register, 3, slot));
  CHECK_FALSE(session.slot(1, VmSlotKind::Register, 0, slot));

  // Resuming makes progress rather than stopping on the same boundary again.
  CHECK(session.resume(info) == VmStepKind::Finished);
  const auto result = session.run();
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 3);
}

// spec: VM-DIAG-010(3), VM-DIAG-010(5), VM-EXEC-001(1)
TEST_CASE("A step past a breakpoint dispatches the instruction it names") {
  BytecodeBuilder code;
  code.emitI32Const(0, 1);
  code.emitI32Const(1, 2);
  const auto addPc = static_cast<uint32_t>(code.code().size());
  code.emitI32Add(2, 0, 1);
  code.emitRet(2);
  auto fn = test::buildFunction("main", 3, 0, code);

  std::vector<ModuleImage> images{test::buildModule({fn}, 0)};
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  auto session = VmSession::create(program, FuncRef{0, 0});
  session.breakpoints().add(0, 0, addPc);

  VmStepInfo info;
  REQUIRE(session.resume(info) == VmStepKind::Stepped);
  REQUIRE(info.atBreakpoint);

  // A single step from a breakpoint stop runs the instruction it names.
  REQUIRE(session.step(info) == VmStepKind::Stepped);
  CHECK(info.pc == addPc);
  CHECK_FALSE(info.atBreakpoint);
  VmSlotValue slot;
  REQUIRE(session.slot(0, VmSlotKind::Register, 2, slot));
  CHECK(slot.bits == 3);
}

// spec: VM-DIAG-010(4)
TEST_CASE("A breakpoint inside a loop stops on every arrival") {
  BytecodeBuilder code;
  code.emitI32Const(0, 0);  // counter
  code.emitI32Const(1, 1);  // step
  code.emitI32Const(2, 3);  // limit
  const auto bodyPc = static_cast<uint32_t>(code.code().size());
  const auto body = code.newLabel();
  code.bind(body);
  code.emitI32Add(0, 0, 1);
  code.emitI32Lt(3, 0, 2);
  code.emitBrTrue(3, body);
  code.emitRet(0);
  auto fn = test::buildFunction("main", 4, 0, code);

  std::vector<ModuleImage> images{test::buildModule({fn}, 0)};
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  auto session = VmSession::create(program, FuncRef{0, 0});
  session.breakpoints().add(0, 0, bodyPc);

  std::vector<int64_t> countersSeen;
  VmStepInfo info;
  for (int attempt = 0; attempt < 8; ++attempt) {
    const auto kind = session.resume(info);
    if (kind != VmStepKind::Stepped)
      break;
    REQUIRE(info.atBreakpoint);
    CHECK(info.pc == bodyPc);
    VmSlotValue slot;
    REQUIRE(session.slot(0, VmSlotKind::Register, 0, slot));
    countersSeen.push_back(slot.bits);
  }

  CHECK(countersSeen == std::vector<int64_t>{0, 1, 2});
  CHECK(session.run().value == 3);
}

// spec: VM-DIAG-010(1), VM-DIAG-010(6)
TEST_CASE("Removing a breakpoint lets a resume run past it") {
  BytecodeBuilder code;
  code.emitI32Const(0, 7);
  const auto retPc = static_cast<uint32_t>(code.code().size());
  code.emitRet(0);
  auto fn = test::buildFunction("main", 1, 0, code);

  std::vector<ModuleImage> images{test::buildModule({fn}, 0)};
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  auto session = VmSession::create(program, FuncRef{0, 0});
  session.breakpoints().add(0, 0, retPc);
  CHECK(session.breakpoints().contains(0, 0, retPc));
  CHECK(session.breakpoints().remove(0, 0, retPc));
  CHECK(session.breakpoints().empty());

  VmStepInfo info;
  CHECK(session.resume(info) == VmStepKind::Finished);
  CHECK(session.run().value == 7);
}

// spec: VM-DIAG-011(1), VM-DIAG-011(2)
TEST_CASE("A stopped session reports its frames innermost first") {
  BytecodeBuilder boomCode;
  boomCode.emitI32Const(0, 5);
  const auto boomRetPc = static_cast<uint32_t>(boomCode.code().size());
  boomCode.emitRet(0);
  auto boom = test::buildFunction("boom", 1, 0, boomCode);

  BytecodeBuilder midCode;
  midCode.emitCall(0);
  midCode.emitRet(0);
  auto mid = test::buildFunction("mid", 1, 0, midCode);

  BytecodeBuilder mainCode;
  mainCode.emitCall(1);
  mainCode.emitRet(0);
  auto main = test::buildFunction("main", 1, 0, mainCode);

  std::vector<ModuleImage> images{test::buildModule({boom, mid, main}, 2)};
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  auto session = VmSession::create(program, FuncRef{0, 2});
  session.breakpoints().add(0, 0, boomRetPc);

  VmStepInfo info;
  REQUIRE(session.resume(info) == VmStepKind::Stepped);
  REQUIRE(info.atBreakpoint);
  CHECK(info.frameDepth == 3);
  REQUIRE(session.frameCount() == 3);

  VmStackFrame frame;
  REQUIRE(session.frame(0, frame));
  CHECK(frame.funcName == "boom");
  CHECK(frame.pc == boomRetPc);
  REQUIRE(session.frame(1, frame));
  CHECK(frame.funcName == "mid");
  REQUIRE(session.frame(2, frame));
  CHECK(frame.funcName == "main");
  CHECK_FALSE(session.frame(3, frame));

  CHECK(session.run().value == 5);
}

// spec: VM-DIAG-010(6), VM-MACH-007
TEST_CASE("A resume with no breakpoints reaches the same outcome as a run") {
  BytecodeBuilder code;
  code.emitI32Const(0, 11);
  code.emitRet(0);
  auto fn = test::buildFunction("main", 1, 0, code);

  std::vector<ModuleImage> images{test::buildModule({fn}, 0)};
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  auto resumed = VmSession::create(program, FuncRef{0, 0});
  VmStepInfo info;
  CHECK(resumed.resume(info) == VmStepKind::Finished);
  CHECK(resumed.run().value == 11);

  auto ran = VmSession::create(program, FuncRef{0, 0});
  CHECK(ran.run().value == 11);
}

// spec: VM-DIAG-003(2), VM-DIAG-010(6)
TEST_CASE("A resume reports a fault without a breakpoint stop") {
  BytecodeBuilder code;
  code.emitBoolConst(1, false);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::Assert), 1);
  code.emitI32Const(0, 0);
  code.emitRet(0);
  auto fn = test::buildFunction("main", 2, 0, code);

  std::vector<ModuleImage> images{test::buildModule({fn}, 0)};
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  auto session = VmSession::create(program, FuncRef{0, 0});
  VmStepInfo info;
  CHECK(session.resume(info) == VmStepKind::Faulted);
  CHECK(session.resume(info) == VmStepKind::Faulted);
  const auto result = session.run();
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::AssertFail);
}

// spec: VM-EXEC-012(1), VM-TRAP-008(1), VM-TRAP-008(3), VM-DIAG-007(1), VM-MACH-009(1), VM-MACH-009(2)
TEST_CASE("Trap results retain source spans and inner-to-outer stack order") {
  StringInterner strings;
  SourceManager sources;
  sources.strings = &strings;
  const auto source = sources.addBlob(strings.intern("debug"), "assert(false)");
  const SourceSpan assertSpan{source, 0, 13};

  BytecodeBuilder boomCode;
  boomCode.emitBoolConst(1, false);
  boomCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::Assert), 1);
  boomCode.emitI32Const(0, 0);
  boomCode.emitRet(0);
  auto boom = test::buildFunction("boom", 2, 0, boomCode);
  attachSpan(boom, assertSpan);

  BytecodeBuilder midCode;
  midCode.emitCall(0);
  midCode.emitRet(0);
  auto mid = test::buildFunction("mid", 1, 0, midCode);
  attachSpan(mid, assertSpan);

  BytecodeBuilder mainCode;
  mainCode.emitCall(1);
  mainCode.emitRet(0);
  auto main = test::buildFunction("main", 1, 0, mainCode);
  attachSpan(main, assertSpan);

  std::vector<ModuleImage> images{test::buildModule({boom, mid, main}, 2)};
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(loadProgram(images, program, &error));

  const auto result = exec(program, FuncRef{0, 2});
  REQUIRE(result.trapped);
  CHECK(result.code == TrapCode::AssertFail);
  REQUIRE(result.stack.size() == 3);
  CHECK(result.stack[0].funcName == "boom");
  CHECK(result.stack[1].funcName == "mid");
  CHECK(result.stack[2].funcName == "main");
  REQUIRE(result.span.has_value());
  CHECK(sources.view(*result.span) == "assert(false)");

  const auto formatted = formatTrap(program, result, &sources);
  CHECK(formatted.find("stack:") != std::string::npos);
  CHECK(formatted.find("boom") != std::string::npos);
  CHECK(formatted.find("mid") != std::string::npos);
  CHECK(formatted.find("main") != std::string::npos);
}

// spec: VM-EXEC-012(2)
TEST_CASE("trap stack uses the faulting PC and callers last executed call PCs") {
  BytecodeBuilder leafCode;
  leafCode.emitI32Const(0, 42);
  leafCode.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail));
  auto leaf = test::buildFunction("leaf", 1, 0, leafCode);
  BytecodeBuilder callerCode;
  callerCode.emitI32Const(0, 11);
  callerCode.emitI32Const(0, 22);
  callerCode.emitCall(0);
  callerCode.emitRet(0);
  auto caller = test::buildFunction("caller", 1, 0, callerCode);
  const auto result = exec(test::buildModule({leaf, caller}, 1), 1);
  REQUIRE(result.trapped);
  REQUIRE(result.stack.size() == 2);
  CHECK(result.stack[0].pc == 7);
  CHECK(result.stack[1].pc == 14);
}

// spec: VM-DIAG-001(2)
TEST_CASE("nested trace snapshots identify the exact module function fiber depth and covered span") {
  StringInterner strings;
  SourceManager sources;
  sources.strings = &strings;
  const auto source = sources.addBlob(strings.intern("trace.caldril"), "return 42");
  BytecodeBuilder innerCode;
  innerCode.emitI32Const(0, 42);
  innerCode.emitRet(0);
  auto inner = test::buildFunction("inner", 1, 0, innerCode);
  inner.debug.spans.push_back({0, 7, SourceSpan{source, 0, 9}});
  BytecodeBuilder outerCode;
  outerCode.emitCall(0);
  outerCode.emitRet(0);
  auto outer = test::buildFunction("outer", 1, 0, outerCode);
  auto module = test::buildModule({inner, outer}, 1);
  std::vector<VmStepInfo> seen;
  VmHost host;
  host.trace = [&](const VmStepInfo& info) { seen.push_back(info); };
  CHECK(exec(module, 1, VmConfig{}, host).value == 42);
  REQUIRE(seen.size() == 4);
  for (const auto& info : seen) {
    CHECK(info.moduleIndex == 0);
    CHECK(info.fiberId == 0);
  }
  CHECK(seen[0].funcId == 1);
  CHECK(seen[0].frameDepth == 1);
  CHECK(seen[1].funcId == 0);
  CHECK(seen[1].frameDepth == 2);
  CHECK(seen[1].pc == 0);
  CHECK(seen[1].opcode == static_cast<uint16_t>(Op::I32_CONST));
  REQUIRE(seen[1].span.has_value());
  CHECK(sources.view(*seen[1].span) == "return 42");
  CHECK_FALSE(seen[2].span.has_value());
  CHECK(seen[3].frameDepth == 1);
}

// spec: VM-VAL-003(4), VM-GC-007(3), CONTRACT-HOST-008(6)
TEST_CASE("debugger exported handle pins its slot past generation exhaustion") {
  BytecodeBuilder code;
  for (unsigned i = 0; i < 513; ++i) {
    code.emitStringConst(1, 1);
    code.emitI32Const(1, 0);
    code.emitNewObj(2, 1);  // collects, without touching the string slots
  }
  code.emitStringConst(1, 1);
  code.emitRet(0);
  auto fn = test::buildFunction("debug_retirement", 3, 0, code);
  fn.regTypes = {VmValueType::I32, VmValueType::String, VmValueType::Object};
  auto module = test::buildModule({fn}, 0);
  module.classLayouts.resize(2);
  module.classLayouts[1].isValid = true;
  module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
  module.stringPool.emplace_back("churn");
  LoadedProgram program;
  std::vector<ModuleImage> images{module};
  REQUIRE(loadProgram(images, program, nullptr));
  auto session = VmSession::create(program, FuncRef{0, 0}, test::collectAtEveryAllocation());
  const auto old = stepToHandle(session, 1);
  REQUIRE(old > 0);
  // Do not inspect intermediate handles: only the first identity is exported.
  VmStepInfo step;
  for (unsigned i = 1; i < 513 * 3; ++i)
    REQUIRE(session.step(step) == VmStepKind::Stepped);
  const auto replacement = stepToHandle(session, 1);
  CHECK((static_cast<uint32_t>(replacement) >> 2 & 0xFFFFFu) == 2);
  VmValueInfo info;
  REQUIRE(session.valueInfo(old, info));
  CHECK_FALSE(info.alive);
}

} // namespace caldril::vm
