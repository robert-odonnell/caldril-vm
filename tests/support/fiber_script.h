#pragma once

// Small programs of cooperating fibers for the scheduler's tests. Each fiber
// appends decimal digits to one shared cell as it runs, so a program's result
// spells the order in which its segments ran.

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <doctest.h>

#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/isolate/execution_context.h"
#include "runtime/vm/module_loader.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/test_services.h"
#include "support/vm_test_helpers.h"

namespace caldril::vm::test {

inline constexpr uint32_t kCellClass = 1;
// Registers: r0 result, r1 argument, r2 the cell, r3 and r4 scratch, r5 a new
// closure, r6 to r9 fiber ids.
inline constexpr uint16_t kCell = 2, kClosure = 5, kFirst = 6, kSecond = 7;
// The cell's fields: the digits, and a fiber id one fiber leaves for another.
inline constexpr uint16_t kDigits = 0, kPublished = 1;

class Script {
public:
  BytecodeBuilder code;
  // Set for code that uses the registers for other kinds than function() declares.
  bool untyped = false;

  void intrinsic(IntrinsicId id, uint16_t arity) { code.emitIntrinsic(static_cast<uint16_t>(id), arity); }
  void log(int32_t digit) {
    code.emitLdField(3, kCell, kDigits);
    code.emitI32TimesTen(3, 4);
    code.emitI32Const(4, digit);
    code.emitI32Add(3, 3, 4);
    code.emitStField(kCell, kDigits, 3);
  }
  void closure(uint16_t body) {
    code.emitNewObj(kClosure, kCellClass + 1u + body);
    code.emitStField(kClosure, 0, kCell);
  }
  void spawn(uint16_t body, uint16_t into) {
    closure(body);
    code.emitMov(1, kClosure);
    intrinsic(IntrinsicId::FiberSpawn, 1);
    code.emitMov(into, 0);
  }
  // A reaction on `source`, which runs `body` once the source has stopped.
  void react(uint16_t body, uint16_t source, uint16_t into) {
    closure(body);
    code.emitTernary(Op::FIBER_REACT, into, source, kClosure);
  }
  void on(IntrinsicId id, uint16_t fiber) {
    code.emitMov(1, fiber);
    intrinsic(id, 1);
  }
  void start(uint16_t fiber) { on(IntrinsicId::FiberStart, fiber); }
  void call(uint16_t body, uint16_t into) {
    spawn(body, into);
    start(into);
  }
  void yield() { intrinsic(IntrinsicId::FiberYield, 0); }
  void turn() { intrinsic(IntrinsicId::FiberTurn, 0); }
  void timer(int32_t milliseconds) {
    code.emitI32Const(1, milliseconds);
    intrinsic(IntrinsicId::TimerWait, 1);
  }
  // A body's prologue: the cell, from the closure it was started with.
  void loadCell() {
    code.emitLdLocal(kClosure, 0);
    code.emitLdField(kCell, kClosure, 0);
  }
  // One request with no fields. It overwrites r0 to r4, so it reloads the cell.
  void request(ServiceKind service, int32_t operation) {
    untyped = true;
    emitServiceRequest(code, service, operation);
    loadCell();
  }
  void fail() { code.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail)); }
  void finish() {
    code.emitI32Const(0, 0);
    code.emitRet(0);
  }
};

using Part = std::function<void(Script&)>;

inline VmFunction function(std::string name, Script& script, uint16_t arguments) {
  auto fn = test::buildFunction(std::move(name), 10, arguments, script.code, arguments);
  if (script.untyped)
    return fn;
  fn.regTypes = {VmValueType::I32, VmValueType::Handle, VmValueType::Object, VmValueType::I32, VmValueType::I32,
                 VmValueType::Object, VmValueType::I32, VmValueType::I32, VmValueType::I32, VmValueType::I32};
  if (arguments)
    fn.localTypes = {VmValueType::Object};
  return fn;
}

// Bodies are functions 0..n-1, each a fiber's entry whose closure holds the
// cell. main is function n: it makes the cell, and unless it returns first,
// gives the digits.
inline ModuleImage program(const Part& main, const std::vector<Part>& bodies, uint16_t mainArguments = 0) {
  std::vector<VmFunction> functions;
  for (const auto& body : bodies) {
    Script script;
    script.loadCell();
    body(script);
    script.finish();
    functions.push_back(function("body" + std::to_string(functions.size()), script, 1));
  }
  Script entry;
  entry.code.emitNewObj(kCell, kCellClass);
  main(entry);
  entry.code.emitLdField(0, kCell, kDigits);
  entry.code.emitRet(0);
  functions.push_back(function("main", entry, mainArguments));

  const auto count = bodies.size();
  auto module = test::buildModule(std::move(functions), static_cast<uint32_t>(count));
  module.classLayouts.resize(kCellClass + 1 + count);
  module.typeIsRef.assign(kCellClass + 1 + count, 1);
  module.typeIsRef[0] = 0;
  for (uint32_t type = kCellClass; type < module.classLayouts.size(); ++type) {
    auto& layout = module.classLayouts[type];
    layout.isValid = true;
    layout.headerSlots = VmModule::kObjectHeaderSlots;
    layout.fieldCount = type == kCellClass ? 2 : 1;
    layout.fieldIsRef = type == kCellClass ? std::vector<uint8_t>{0, 0} : std::vector<uint8_t>{1};
    if (type > kCellClass)
      module.closures.push_back(ModuleClosureInfo{type, static_cast<uint16_t>(type - kCellClass - 1)});
  }
  return module;
}

// Makes a new host for each run of a program.
using HostFactory = VmHost (*)();

inline VmExecResult run(const ModuleImage& module, HostFactory host = nullptr) {
  return exec(module, static_cast<uint16_t>(module.functions.size() - 1), grantedConfig(), host ? host() : VmHost{});
}

// A budgeted run of one program, kept with what it points into.
struct DrivenProgram {
  std::vector<ModuleImage> images;
  LoadedProgram loaded;
  std::optional<VmSession> session;

  explicit DrivenProgram(const ModuleImage& module, const VmHost& host = {}, VmConfig config = grantedConfig())
      : images{module} {
    std::string error;
    REQUIRE_MESSAGE(loadProgram(images, loaded, &error), error);
    config.contexts = makeMachineDrivenExecutionContexts();
    session.emplace(VmSession::create(
        loaded, FuncRef{0, static_cast<uint16_t>(module.functions.size() - 1)}, config, host));
  }

  VmExecResult finish(uint64_t budget, bool polls = false) {
    // A drive that finds every fiber parked on a timer returns at once.
    for (uint64_t drives = 0; drives < 50'000'000; ++drives) {
      if (session->drive(budget).state == VmDriveState::Exited)
        return *session->driveResult();
      if (polls)
        session->poll();
    }
    FAIL("the drive did not end");
    return {};
  }
};

// Straight, in slices, and in slices with a poll between them.
inline std::vector<VmExecResult> everyDrive(const ModuleImage& module, HostFactory host = nullptr) {
  std::vector<VmExecResult> results{run(module, host)};
  for (const uint64_t budget : {1, 2, 5, 1000})
    results.push_back(DrivenProgram(module, host ? host() : VmHost{}).finish(budget));
  results.push_back(DrivenProgram(module, host ? host() : VmHost{}).finish(3, true));
  return results;
}

inline void requireOrder(const ModuleImage& module, int32_t digits, HostFactory host = nullptr) {
  for (const auto& result : everyDrive(module, host)) {
    INFO(result.trapMsg);
    REQUIRE_FALSE(result.trapped);
    CHECK(result.value == digits);
  }
}

inline Part logs(int32_t digit) {
  return [=](Script& body) { body.log(digit); };
}

} // namespace caldril::vm::test
