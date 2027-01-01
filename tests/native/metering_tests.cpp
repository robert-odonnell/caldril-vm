// C0: an instruction charges its work to the step budget.
//
// Copies, graph visits and explicit collection use the shared primitives.

#include <string>
#include <vector>

#include "doctest.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/isolate/execution_context.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/module_loader.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace caldril::vm {
namespace {

// The units a counted drive charges a program from start to exit, and the
// value it returns.
struct Charged {
  uint64_t units = 0;
  int32_t value = 0;
};

Charged chargeOf(ModuleImage module, uint32_t gcThreshold = kDefaultGcAllocThreshold) {
  std::vector<ModuleImage> images{std::move(module)};
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));
  VmConfig config;
  config.gcAllocThreshold = gcThreshold;
  config.contexts = makeMachineDrivenExecutionContexts();
  auto session = VmSession::create(program, FuncRef{0, 0}, config);
  Charged out;
  VmDriveReport report;
  do {
    report = session.drive(1'000'000);
    out.units += report.stepsUsed;
  } while (report.state != VmDriveState::Exited);
  REQUIRE(session.driveResult() != nullptr);
  REQUIRE_FALSE(session.driveResult()->trapped);
  out.value = session.driveResult()->value;
  return out;
}

// spec: OPCODE-006(3), HOST-STEP-002(1)
TEST_CASE("a collection charges no units, however often the heap collects") {
  BytecodeBuilder code;
  for (int i = 0; i < 128; ++i)
    code.emitStringConst(1, 1);  // each replaces the one before
  code.emitStringConst(1, 1); // One reachable string.
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::StringByteLength), 1);
  code.emitRet(0);
  auto function = test::buildFunction("churn", 2, 0, code);
  function.regTypes = {VmValueType::I32, VmValueType::String};
  auto module = test::buildModule({std::move(function)}, 0);
  module.stringPool.push_back("x");
  const auto eager = chargeOf(module, 1);
  const auto deferred = chargeOf(std::move(module), 4096);
  CHECK(eager.value == 1);
  CHECK(deferred.value == 1);
  // Each string: 1 + A + B(1) = 10. Then the reachable string, its length and
  // the return.
  CHECK(eager.units == 128 * 10 + 10 + 1 + 1);
  CHECK(deferred.units == eager.units);
}

} // namespace

// spec: INTRINSIC-004(5), OPCODE-006(1), HOST-STEP-002(1)
TEST_CASE("string constants and concatenation charge the byte transfers they perform") {
  BytecodeBuilder code;
  code.emitStringConst(1, 1);  // 1 + A + B(100) = 16
  code.emitMov(2, 1);          // 1
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::StringConcat), 2);  // 1 + A + 2·B(200) = 35
  code.emitMov(1, 0);          // 1
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::StringByteLength), 1);  // 1
  code.emitRet(0);             // 1
  auto module = test::buildModule({test::buildFunction("concat", 3, 0, code)}, 0);
  module.stringPool.push_back(std::string(100, 'x'));
  const auto charged = chargeOf(std::move(module));
  CHECK(charged.value == 200);
  CHECK(charged.units == 16 + 1 + 35 + 1 + 1 + 1);
}

} // namespace caldril::vm
