#include <doctest.h>

#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace {
using namespace caldril::vm;

constexpr auto maxBytes = 16 * 1024 * 1024;

struct Run {
  VmExecResult result;
  uint64_t codecUnits;
};

Run run(std::string input, VmConfig config = {}) {
  constexpr uint32_t witness = 250;
  BytecodeBuilder code;
  code.emitStringConst(1, 1);
  code.emitI32Const(2, 0);
  code.emitStringConst(3, 2);
  code.emitI32Const(4, 0);
  code.emitF64ConstBits(5, 0);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::RenderValue), 5);
  code.emitMov(1, 0);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::StringByteLength), 1);
  code.emitRet(0);
  auto image = test::buildModule({test::buildFunction("json", 6, 0, code)}, 0);
  image.functions.front().regTypes.assign(6, VmValueType::Object);
  image.stringPool = {"app", std::move(input), ""};
  LoadedProgram program;
  std::vector<ModuleImage> images;
  images.push_back(std::move(image));
  REQUIRE(loadProgram(images, program, nullptr));
  program.runtimeTypes.resize(witness + 1);
  program.typeIsRef.resize(witness + 1);
  program.typeIsRef[witness] = 1;
  program.stringTypeId = witness;
  auto vm = VmSession::create(program, FuncRef{0, 0}, config);
  const uint32_t prefix = 5;
  for (uint32_t i = 0; i < prefix; ++i)
    REQUIRE(vm.drive(1).state == VmDriveState::Runnable);
  const auto call = vm.drive(1);
  // The first boundary after the call is the next instruction or a trap.
  CHECK((call.state == VmDriveState::Runnable || call.state == VmDriveState::Exited));
  while (!vm.driveResult())
    REQUIRE(vm.drive(1000).state == VmDriveState::Exited);
  return {*vm.driveResult(), call.stepsUsed};
}

} // namespace

// spec: INTRINSIC-010(3). Escaped controls count as six output bytes.
TEST_CASE("JSON render measures escaped text and accepts the logical byte limit") {
  auto escaped = run(std::string(200, '\0'));
  REQUIRE_MESSAGE(!escaped.result.trapped, escaped.result.trapMsg);
  CHECK(escaped.result.value == 1202);
  auto full = run(std::string(maxBytes - 5, 'x'));
  REQUIRE_MESSAGE(!full.result.trapped, full.result.trapMsg);
  CHECK(full.result.value == maxBytes - 3);
}

// spec: INTRINSIC-004(5), INTRINSIC-010(5)
TEST_CASE("JSON render charges work and traps on low allocation budget") {
  const auto large = std::string(2048, 'x');
  CHECK(run(large).codecUnits > run("x").codecUnits + 128);
  VmConfig config;
  config.rootBudget.maxHeapBytes = 5600;
  const auto refused = run(large, config);
  CHECK_MESSAGE(refused.result.code == TrapCode::BudgetExhausted, refused.result.trapMsg);
}
