// The numbers of Math.random (TS-TEXT-009), which a seed fixes in every build.
// Portable: these run natively and in the WebAssembly build.

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

#include "doctest.h"
#include "runtime/vm/random.h"
#include "runtime/vm/vm_exec_internal.h"
#include "support/interface_main_fixture.h"

namespace {

using namespace caldril::vm;
using namespace caldril::vm::test;

VmExecResult draw(std::optional<uint64_t> seed) {
  constexpr uint16_t wide = 16;  // an f64 register after the fixture's
  Main main;
  main.code.emitIntrinsic(intrinsic(IntrinsicId::RandomNext), 0);
  main.code.emitI32Const(12, 0);
  main.code.emitRet(12);
  auto module = withMain(main);
  module.rmodTypes.push_back(ifaceBuiltIn(RmodBuiltInType::Float64));
  module.functions[0].regTypes.push_back(VmValueType::F64);
  module.functions[0].regRoles.push_back(RmodValueSlotRole::Ordinary);
  module.functions[0].regCount = wide + 1;
  std::vector<ModuleImage> images{module};
  pinLinkerFixtures(images);
  VmConfig config;
  config.randomSeed = seed;
  return exec(images[0], 0, config);
}

}  // namespace

// The expected values come from an implementation of the two published
// algorithms outside this repository.
TEST_CASE("a seed fixes the random numbers") {
  CHECK(RandomNumbers(0).nextBits() == 0x99ec5f36cb75f2b4);
  RandomNumbers numbers(1);
  CHECK(numbers.next() == 0.7029218331588505);
  CHECK(numbers.next() == 0.5204366199388569);
  CHECK(numbers.next() == 0.5741057000197225);
}

TEST_CASE("the seeds of the isolates do not depend on the numbers drawn") {
  RandomNumbers parent(1);
  CHECK(RandomNumbers(parent.nextSeed()).next() == 0.0878645436097566);
  parent.next();
  CHECK(RandomNumbers(parent.nextSeed()).next() == 0.8911822336464305);
  CHECK(parent.next() == 0.5204366199388569);
}

TEST_CASE("a random number needs a seed from the host") {
  const auto seeded = draw(7);
  INFO(seeded.trapMsg);
  CHECK_FALSE(seeded.trapped);
  const auto unseeded = draw(std::nullopt);
  REQUIRE(unseeded.trapped);
  CHECK(unseeded.code == TrapCode::GrantMissing);
  CHECK(unseeded.trapMsg.find("--seed") != std::string::npos);
}
