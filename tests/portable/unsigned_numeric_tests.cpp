#include <bit>
#include <cstdint>
#include <limits>

#include "doctest.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/verifier.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace {
using namespace caldril::vm;

void checkBits(Op op, int64_t operand, int64_t expected, std::optional<int64_t> rhs = {}) {
  BytecodeBuilder code;
  const auto load = [&](uint16_t reg, int64_t value, bool floating) {
    if (floating)
      code.emitF64ConstBits(reg, static_cast<uint64_t>(value));
    else
      code.emitI32Const(reg, static_cast<int32_t>(value));
  };
  const bool floatingResult = op == Op::U32_TO_F64;
  load(0, operand, op == Op::F64_TO_I32_WRAP);
  if (rhs) {
    load(1, *rhs, false);
    code.emitTernary(op, 0, 0, 1);
  } else {
    code.emitUnary(op, 0, 0);
  }
  load(1, expected, floatingResult);
  code.emitTernary(floatingResult ? Op::F64_EQ : Op::I32_EQ, 2, 0, 1);
  code.emitRet(2);
  const auto result = exec(test::buildFunction("checkBits", 3, 0, code));
  INFO(opName(op), " input ", operand, " expected ", expected);
  REQUIRE_FALSE(result.trapped);
  CHECK(result.value == 1);
}

int64_t bits(double value) {
  return std::bit_cast<int64_t>(value);
}

// spec: VM-CONF-006(2)
TEST_CASE("an unsigned shift fills with zeros and masks its count") {
  checkBits(Op::I32_SHR_U, INT32_MIN, 1, 63);
  checkBits(Op::I32_SHR_U, -1, -1, 32);
}

// spec: OPCODE-003(1)
TEST_CASE("a module that uses a removed opcode is refused by byte") {
  BytecodeBuilder code;
  code.emitRet(0);
  auto fn = test::buildFunction("old", 1, 0, code);
  // Every number without an instruction, so none can come back with another meaning.
  int removed = 0;
  for (uint16_t number = 0; number <= UINT8_MAX; ++number) {
    if (number < kOpInfo.size() && kOpInfo[number].layout != OperandLayout::Removed) {
      CHECK(isValidOp(static_cast<uint8_t>(number)));
      continue;
    }
    ++removed;
    CHECK_FALSE(isValidOp(static_cast<uint8_t>(number)));
    fn.code.insert(fn.code.begin(), static_cast<uint8_t>(number));
    std::string error;
    CHECK_FALSE(verify(test::buildModule({fn}, 0), &error));
    INFO(error);
    CHECK(error.find("opcode " + std::to_string(number) + ", which does not exist") !=
          std::string::npos);
    fn.code.erase(fn.code.begin());
  }
  CHECK(removed == 256 - 97);
}

// spec: VM-CONF-006(4)
TEST_CASE("wrapping and unsigned numeric conversions preserve their boundary semantics") {
  const auto infinity = std::numeric_limits<double>::infinity();
  const auto nan = std::numeric_limits<double>::quiet_NaN();
  for (double input : {0., -0., -0.9, infinity, -infinity, nan, 0x1p84})
    checkBits(Op::F64_TO_I32_WRAP, bits(input), 0);
  checkBits(Op::F64_TO_I32_WRAP, bits(4294967295.75), -1);
  checkBits(Op::F64_TO_I32_WRAP, bits(-4294967297.75), -1);
  checkBits(Op::F64_TO_I32_WRAP, bits(0x1.0000000000001p52), 1);
  checkBits(Op::F64_TO_I32_WRAP, bits(0x1.0000000000001p83), INT32_MIN);
  checkBits(Op::U32_TO_F64, -1, bits(4294967295.0));
}

// spec: VM-VER-012(6)
TEST_CASE("unsigned instructions require the declared operand widths and result kinds") {
  BytecodeBuilder code;
  code.emitUnary(Op::F64_TO_I32_WRAP, 1, 0);
  code.emitTernary(Op::I32_SHR_U, 2, 1, 1);
  code.emitRet(2);
  auto fn = test::buildFunction("types", 3, 0, code);
  fn.regTypes = {VmValueType::F64, VmValueType::I32, VmValueType::I32};
  auto module = test::buildModule({fn}, 0);
  std::string error;
  REQUIRE(verify(module, &error));
  module.functions[0].regTypes[0] = VmValueType::Object;
  CHECK_FALSE(verify(module, &error));
  module.functions[0].regTypes = {VmValueType::F64, VmValueType::I32, VmValueType::Bool};
  CHECK_FALSE(verify(module, &error));
}
} // namespace
