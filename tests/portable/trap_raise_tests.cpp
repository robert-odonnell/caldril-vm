// @trap_raise, a frontend-raised hard trap (VM-TRAP-002(6),
// VM-TRAP-013). The suite runs in the native build and, under Node, in the
// WebAssembly build (eng/build-wasm.sh --test), so both machines are held to
// the same cases.
//
// Each case is set against THROW of the same code in the same place: the
// handler or finally that the throw reaches is exactly what the trap passes
// by.

#include <cstdint>
#include <algorithm>
#include <string>

#include "doctest.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_traps.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace {

using namespace caldril::vm;

enum class Raise { TrapRaise, Throw };
enum class Guard { Catch, Finally };

constexpr uint16_t kPendingMessage = 1; // string pool index of "the message"

// main: set the pending message, then raise NullDeref inside a region whose
// handler, a catch of NullDeref or a finally, returns 2.
ModuleImage guarded(Raise how, Guard guard, bool withMessage) {
  BytecodeBuilder code;
  const auto start = code.newLabel();
  const auto end = code.newLabel();
  const auto handler = code.newLabel();
  if (withMessage) {
    code.emitStringConst(1, kPendingMessage);
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TrapSetMessage), 1);
  }
  code.emitI32Const(1, static_cast<int32_t>(TrapCode::NullDeref));
  code.bind(start);
  if (how == Raise::TrapRaise)
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TrapRaise), 1);
  else
    code.emitThrow(static_cast<uint16_t>(TrapCode::NullDeref));
  code.bind(end);
  code.emitI32Const(0, 1);
  code.emitRet(0);
  code.bind(handler);
  code.emitI32Const(0, 2);
  code.emitRet(0);
  auto fn = test::buildFunction("main", 2, 0, code);
  const auto kind = guard == Guard::Catch ? VmFunction::HandlerKind::Catch : VmFunction::HandlerKind::Finally;
  fn.handlers = {{kind, fn.labelOffsets[handler.index],
                  guard == Guard::Catch ? static_cast<uint16_t>(TrapCode::NullDeref) : uint16_t(0)}};
  fn.tryRegions = {{fn.labelOffsets[start.index], fn.labelOffsets[end.index], 0, 1}};
  auto module = test::buildModule({fn}, 0);
  module.stringPool = {"test", "the message"};
  return module;
}

VmExecResult raiseCode(int32_t raised) {
  BytecodeBuilder code;
  code.emitI32Const(1, raised);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TrapRaise), 1);
  code.emitI32Const(0, 1);
  code.emitRet(0);
  return exec(test::buildFunction("raise", 2, 0, code));
}

} // namespace

// spec: VM-TRAP-002(6), VM-TRAP-013(2)
TEST_CASE("trap_raise is caught by no handler, even one naming its code") {
  const auto thrown = exec(guarded(Raise::Throw, Guard::Catch, true), 0);
  INFO(thrown.trapMsg);
  CHECK_FALSE(thrown.trapped);
  CHECK(thrown.value == 2);

  const auto raised = exec(guarded(Raise::TrapRaise, Guard::Catch, true), 0);
  INFO(raised.trapMsg);
  CHECK(raised.trapped);
  CHECK(raised.code == TrapCode::NullDeref);
}

// spec: VM-TRAP-002(6), VM-TRAP-013(2)
TEST_CASE("trap_raise runs no finally") {
  const auto thrown = exec(guarded(Raise::Throw, Guard::Finally, true), 0);
  INFO(thrown.trapMsg);
  CHECK_FALSE(thrown.trapped);
  CHECK(thrown.value == 2);

  const auto raised = exec(guarded(Raise::TrapRaise, Guard::Finally, true), 0);
  INFO(raised.trapMsg);
  CHECK(raised.trapped);
  CHECK(raised.code == TrapCode::NullDeref);
}

// spec: VM-TRAP-013(1)
TEST_CASE("trap_raise reports the pending message as its reason") {
  const auto raised = exec(guarded(Raise::TrapRaise, Guard::Catch, true), 0);
  CHECK(raised.trapped);
  CHECK(raised.code == TrapCode::NullDeref);
  CHECK(raised.trapMsg.find("the message") != std::string::npos);
  REQUIRE_FALSE(raised.stack.empty());
  CHECK(raised.stack.front().funcName == "main");

  const auto silent = exec(guarded(Raise::TrapRaise, Guard::Catch, false), 0);
  CHECK(silent.trapped);
  CHECK(silent.code == TrapCode::NullDeref);
  CHECK(silent.trapMsg.find("trap raised without a message") != std::string::npos);
}

// spec: VM-TRAP-013(1)
TEST_CASE("trap_raise raises every catalogue code other than None") {
  for (int32_t raised = 1; raised <= static_cast<int32_t>(kLastTrapCode); ++raised) {
    const auto result = raiseCode(raised);
    INFO(raised);
    CHECK(result.trapped);
    CHECK(static_cast<int32_t>(result.code) == raised);
  }
}

// spec: VM-TRAP-013(3)
TEST_CASE("trap_raise of None or a code outside the catalogue traps InvalidIntrinsic") {
  for (const int32_t raised : {0, -1, static_cast<int32_t>(kLastTrapCode) + 1, 256, 0x7FFFFFFF}) {
    const auto result = raiseCode(raised);
    INFO(raised);
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::InvalidIntrinsic);
  }
}

// spec: VM-TRAP-013(2), VM-TRAP-011(2), VM-FIBER-011(1)
TEST_CASE("trap_raise in a spawned fiber ends the run, where a throw faults that fiber only") {
  // Not named `raise`: doctest breaks into a debugger with raise(SIGTRAP).
  for (const auto how : {Raise::Throw, Raise::TrapRaise}) {
    BytecodeBuilder childCode;
    childCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
    childCode.emitI32Const(1, static_cast<int32_t>(TrapCode::TypeMismatch));
    if (how == Raise::TrapRaise)
      childCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TrapRaise), 1);
    else
      childCode.emitThrow(static_cast<uint16_t>(TrapCode::TypeMismatch));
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
    const auto result = exec(module, 1);
    INFO(result.trapMsg);
    // Both end the run with TypeMismatch. The hard trap ends it from the
    // fiber, at once; the throw only faults the fiber, and since nobody
    // joins it, that fault is the run's outcome once nothing can run
    // (VM-FIBER-011), where it used to leave the entry's 42.
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::TypeMismatch);
    if (how == Raise::TrapRaise) {
      CHECK(result.notes.empty());
    } else {
      REQUIRE(result.notes.size() == 1);
      CHECK(result.notes[0].text == "fiber 1 faulted and was never joined");
    }
  }
}

// spec: CONTRACT-HOST-004(6), CONTRACT-HOST-004(7), VM-DIAG-007(4)
TEST_CASE("a trap report lists at most 64 frames and 16 notes, and fixes the names it prints") {
  LoadedProgram program;
  VmExecResult result;
  result.trapped = true;
  result.code = TrapCode::BudgetExhausted;
  result.trapMsg = "vm.trap: call depth budget exhausted at pc=0x0000";
  for (int depth = 0; depth < 4096; ++depth) {
    VmStackFrame frame;
    frame.funcName = depth == 0 ? std::string("deep\nname") : "f" + std::to_string(depth);
    result.stack.push_back(frame);
  }
  for (int fiber = 1; fiber <= 20; ++fiber)
    result.notes.push_back({"fiber " + std::to_string(fiber) + " faulted and was never joined", std::nullopt});
  const auto report = formatTrap(program, result);
  std::vector<std::string> lines;
  std::size_t start = 0;
  for (auto end = report.find('\n'); end != std::string::npos; end = report.find('\n', start)) {
    lines.push_back(report.substr(start, end - start));
    start = end + 1;
  }
  // The trap, "stack:", 48 frames, the gap, 16 frames, 16 notes and their gap.
  REQUIRE(lines.size() == 2 + 48 + 1 + 16 + 16 + 1);
  CHECK(lines[0] == "trap BudgetExhausted: call depth budget exhausted");
  CHECK(lines[2] == "  at deep\\x0Aname pc=0x0000 <unknown>");
  CHECK(lines[49] == "  at f47 pc=0x0000 <unknown>");
  CHECK(lines[50] == "  ... 4032 frames omitted");
  CHECK(lines[51] == "  at f4080 pc=0x0000 <unknown>");
  CHECK(lines[66] == "  at f4095 pc=0x0000 <unknown>");
  CHECK(lines[67] == "fiber 1 faulted and was never joined");
  CHECK(lines[83] == "... 4 notes omitted");

  const auto details = trapDetailsJson(program, result);
  CHECK(details.ends_with("\"truncated\":true}"));
  CHECK(std::count(details.begin(), details.end(), '{') == 65);
  CHECK(details.find("\"function\":\"f63\"") != std::string::npos);

  for (auto& frame : result.stack)
    frame.funcName.assign(4096, 'x');
  const auto capped = trapDetailsJson(program, result);
  CHECK(capped.ends_with("\"truncated\":true}"));
  CHECK(capped.size() <= kTrapDetailsBytes);
  CHECK(std::count(capped.begin(), capped.end(), '{') == 4);
}


// spec: CONTRACT-HOST-004(7)
TEST_CASE("trap details keep the exit name and message with JSON escaping and the report bound") {
  using namespace caldril::vm;
  LoadedProgram program;
  VmExecResult result;
  result.trapped = true;
  result.code = TrapCode::ProgramCode;
  result.codeName = "failure\"";
  result.trapMsg = "vm.trap: \"café\"\t at pc=0x0000";
  const auto details = trapDetailsJson(program, result);
  CHECK(details.ends_with(",\"name\":\"failure\\\"\",\"code\":31,\"message\":\"\\\"café\\\"\\\\x09\",\"joined\":null,\"truncated\":false}"));
  result.trapMsg = "vm.trap: " + std::string(8192, '\\') + " at pc=0x0000";
  for (std::size_t i = 0; i < 64; ++i) {
    VmStackFrame frame;
    frame.funcName.assign(1024, 'f');
    result.stack.push_back(std::move(frame));
  }
  const auto bounded = trapDetailsJson(program, result);
  CHECK(bounded.size() <= kTrapDetailsBytes);
  CHECK(bounded.ends_with("\"truncated\":true}"));
}
