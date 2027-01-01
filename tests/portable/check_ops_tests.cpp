#include <bit>
#include <limits>
#include "doctest.h"
#include "runtime/vm/miss_edges.h"
#include "runtime/vm/template_checks.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/vm_exec.h"
#include "support/vm_test_helpers.h"

namespace {
using namespace caldril::vm;
using Kind = VmValueType;

ModuleImage checkBody(std::vector<Kind> types, std::vector<uint8_t> bytes) {
  VmFunction fn;
  fn.name = "main";
  fn.regCount = static_cast<uint16_t>(types.size());
  fn.regTypes = std::move(types);
  fn.code = std::move(bytes);
  auto image = test::buildModule({std::move(fn)}, 0);
  image.stringPool = {"check.ts", "InRange", "\xf0\x9f\x98\x80"};
  image.sites.push_back({0, 3, 2, 3, 5, 1, TrapCode::InvalidArray});
  return image;
}

bool accepted(const ModuleImage& image) {
  std::string error;
  return verify(image, &error);
}

// spec: OPCODE-010(8)
TEST_CASE("i32_test checks exact operands and tests any masked bit") {
  auto image = checkBody({Kind::Bool, Kind::I32}, {
      0,1,0,1,0,0,128, 188,0,0,1,0,2,0,0,0, 48,0,0});
  auto& fn = image.functions[0];
  REQUIRE(accepted(image));
  CHECK(exec(image, 0).value == 0);
  fn.code[12] = 0;
  fn.code[15] = 128;
  CHECK(exec(image, 0).value == 1);
  for (int i = 12; i <= 15; ++i)
    fn.code[i] = 255;
  CHECK(exec(image, 0).value == 1);
  fn.code[3] = fn.code[6] = 0;
  CHECK(exec(image, 0).value == 0);
  fn.regTypes[0] = Kind::I32;
  CHECK_FALSE(accepted(image));
  fn.regTypes[0] = Kind::Bool;
  fn.regTypes[1] = Kind::Bool;
  CHECK_FALSE(accepted(image));
  fn.regTypes[1] = Kind::I32;
  fn.code[10] = 2;
  CHECK_FALSE(accepted(image));
}

// spec: OPCODE-010(8)
TEST_CASE("i32_test also checks an uninstantiated template") {
  ModuleImage module;
  module.rmodTypes.resize(2);
  module.rmodTypes[0].builtInKind = RmodBuiltInType::Boolean;
  module.rmodTypes[1].builtInKind = RmodBuiltInType::Int32;
  RmodTemplateFunctionBody body;
  auto& regs = body.frame.registers;
  regs.resize(2);
  regs[0].kind = RmodCompilerValueKind::Bool;
  regs[1].semanticType.closedType.typeIndex = 1;
  DecodedInst inst{};
  inst.op = Op::I32_TEST;
  inst.b = 1;
  REQUIRE(validTemplateChecks(module, body, {inst}));
  regs[1].kind = RmodCompilerValueKind::U8;
  CHECK_FALSE(validTemplateChecks(module, body, {inst}));
  regs[1].kind = RmodCompilerValueKind::I32;
  regs[1].semanticType.closedType.nullability = RmodNullability::Nullable;
  CHECK_FALSE(validTemplateChecks(module, body, {inst}));
  regs[1].semanticType = {};
  CHECK_FALSE(validTemplateChecks(module, body, {inst}));
  inst.b = 2;
  CHECK_FALSE(validTemplateChecks(module, body, {inst}));
}

// spec: OPCODE-010(2), RMOD-SECTIONS-012(2)
TEST_CASE("guard reports the obligation at its own pc") {
  auto image = checkBody({Kind::Bool}, {1,0,0,0, 171,0,0,0,0,0,0, 48,0,0});
  REQUIRE(accepted(image));
  auto result = exec(image, 0, VmConfig{});
  REQUIRE(result.trapped);
  CHECK(result.trapMsg.find("check.ts:3:2: InRange") != std::string::npos);
  auto& fn = image.functions[0];
  fn.code[3] = 1;
  CHECK(exec(image, 0, VmConfig{}).value == 1);
  fn.code[7] = 1;
  CHECK_FALSE(accepted(image));
  fn.code[7] = 0;
  fn.regTypes[0] = Kind::I32;
  CHECK_FALSE(accepted(image));
  fn.regTypes[0] = Kind::Bool;
  image.sites[0].code = TrapCode::InvalidHandle;
  CHECK_FALSE(accepted(image));
  image.sites.clear();
  CHECK_FALSE(accepted(image));
}

// spec: RMOD-SECTIONS-012(2)
TEST_CASE("guard short sites give the complete message only to GUARD") {
  auto image = checkBody({Kind::Bool}, {1,0,0,0, 171,0,0,0,0,0,0, 48,0,0});
  image.sites[0] = {0, 0, 0, 0, 0, 1, TrapCode::InvalidArray, true};
  REQUIRE(accepted(image));
  const auto result = exec(image, 0);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::InvalidArray);
  CHECK(result.trapMsg.find("InRange") != std::string::npos);
  CHECK(result.trapMsg.find("check.ts") == std::string::npos);
  auto element = checkBody({Kind::String, Kind::Array, Kind::I32},
                           {173,0,0,1,0,2,0,0,0,0,0, 48,0,0});
  REQUIRE(accepted(element));
  element.sites = image.sites;
  CHECK_FALSE(accepted(element));
}

// spec: VM-VER-010(5), OPCODE-010(6)
TEST_CASE("a branch table checks every entry including the default") {
  auto image = checkBody({Kind::I32}, {
      0,0,0,0,0,0,0, 183,0,0,1,0,0,0,
      45,5,0,0,0, 45,10,0,0,0,
      0,0,0,42,0,0,0, 48,0,0, 0,0,0,7,0,0,0, 48,0,0});
  REQUIRE(accepted(image));
  CHECK(exec(image, 0, VmConfig{}).value == 42);
  auto& code = image.functions[0].code;
  code[3] = 1;
  CHECK(exec(image, 0, VmConfig{}).value == 7);
  code[6] = 128;
  CHECK(exec(image, 0, VmConfig{}).value == 7);
  for (const auto byte : {11, 14, 15, 19, 20}) {
    const auto saved = code[byte];
    code[byte] = 255;
    CHECK_FALSE(accepted(image));
    code[byte] = saved;
  }
  code[10] = 0;
  CHECK_FALSE(accepted(image));
}

// spec: VM-VER-010(6). If the operation throws, its result has not
// replaced the killed register. A handler must write before reading it.
TEST_CASE("a miss follows handlers before a successful result write") {
  for (const auto op : {Op::AWAIT, Op::PROVIDER_CREATE}) {
    VmFunction fn;
    fn.code = op == Op::AWAIT
        ? std::vector<uint8_t>{static_cast<uint8_t>(op), 1, 0, 0}
        : std::vector<uint8_t>{static_cast<uint8_t>(op), 0, 0, 1, 0, 2, 0};
    fn.code.insert(fn.code.end(), {static_cast<uint8_t>(Op::RET), 2, 0}); // normal return
    const auto handler = static_cast<uint32_t>(fn.code.size());
    fn.handlers.push_back({VmFunction::HandlerKind::Catch, handler, static_cast<uint16_t>(TrapCode::AssertFail)});
    fn.code.insert(fn.code.end(), {static_cast<uint8_t>(Op::RET), 0, 0});
    const auto valid = [&] {
      MissEdges edges;
      DecodedInst miss{};
      miss.op = Op::TRY_ELEM;
      miss.a = 0;
      edges.add(miss); // miss target at the start of the fragment
      return edges.valid(fn);
    };
    CHECK_FALSE(valid());
    fn.code.insert(fn.code.begin() + handler, {static_cast<uint8_t>(Op::MOV), 0, 0, 1, 0});
    CHECK(valid());
  }
}

// spec: VM-VER-010(6)
TEST_CASE("a miss kills an earlier definition including on a back edge") {
  for (uint8_t op : {uint8_t{172}, uint8_t{174}}) {
    auto image = checkBody({Kind::String, op == 172 ? Kind::Array : Kind::String, Kind::I32},
                           {2,0,0,0,0,0,0, op,0,0,1,0,2,0,3,0,0,0, 48,0,0, 48,2,0});
    REQUIRE(accepted(image));
    auto& fn = image.functions[0];
    fn.code[22] = 0;
    CHECK_FALSE(accepted(image));
    fn.code.resize(21);
    fn.code.insert(fn.code.end(), {45,248,255,255,255}); // back to the hit return
    CHECK_FALSE(accepted(image));
    fn.code[22] = 230; // back to STRING_CONST
    CHECK(accepted(image));
    fn.code[14] = 1;
    CHECK_FALSE(accepted(image));
    fn.code[14] = 3;
    fn.code[8] = 1;
    CHECK_FALSE(accepted(image));
  }
}

// spec: OPCODE-010(4), OPCODE-010(7), VM-GC-003(2)
TEST_CASE("unit reads preserve lone halves and a miss yields no unit") {
  for (double key : {-0.0, 1.0, -1.0, 0.25, 2.0, std::numeric_limits<double>::infinity(),
                     std::numeric_limits<double>::quiet_NaN()}) {
    BytecodeBuilder prefix;
    prefix.emitStringConst(1, 2);
    prefix.emitF64ConstBits(2, std::bit_cast<uint64_t>(key));
    auto image = checkBody({Kind::String, Kind::String, Kind::F64, Kind::F64, Kind::Bool}, prefix.code());
    auto& bytes = image.functions[0].code;
    // On hit compare the first code of the returned string to the original.
    // On miss compare to the original key. An out-of-range key never equals NaN.
    bytes.insert(bytes.end(), {187,3,0,1,0,2,0, 174,0,0,1,0,2,0,18,0,0,0});
    BytecodeBuilder hit;
    hit.emitF64ConstBits(2, 0);
    bytes.insert(bytes.end(), hit.code().begin(), hit.code().end());
    bytes.insert(bytes.end(), {187,2,0,0,0,2,0, 104,4,0,3,0,2,0, 48,4,0});
    REQUIRE(accepted(image));
    VmConfig config{};
    config.gcAllocThreshold = 1;
    const auto result = exec(image, 0, config);
    INFO(result.trapMsg);
    REQUIRE_FALSE(result.trapped);
    CHECK(result.value == static_cast<int>(key == 0 || key == 1));
  }
}
} // namespace

namespace {
// spec: OPCODE-010(7)
TEST_CASE("unit code truncates fractions and treats NaN as zero") {
  for (double key : {-0.9, 0.99, 1.25, std::numeric_limits<double>::quiet_NaN()}) {
    BytecodeBuilder prefix;
    prefix.emitStringConst(1, 2);
    prefix.emitF64ConstBits(2, std::bit_cast<uint64_t>(key));
    prefix.emitF64ConstBits(3, std::bit_cast<uint64_t>(key >= 1 ? 56832.0 : 55357.0));
    auto image = checkBody({Kind::Bool, Kind::String, Kind::F64, Kind::F64}, prefix.code());
    auto& bytes = image.functions[0].code;
    bytes.insert(bytes.end(), {187,2,0,1,0,2,0, 104,0,0,3,0,2,0, 48,0,0});
    REQUIRE(accepted(image));
    CHECK(exec(image, 0, VmConfig{}).value == 1);
  }
}
} // namespace
