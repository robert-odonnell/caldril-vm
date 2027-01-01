#include <bit>
#include <limits>

#include <doctest.h>

#include "runtime/vm/bigint.h"
#include "runtime/vm/memory/allocation_budget.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/work_meter.h"

namespace {
using namespace caldril::vm;
namespace big = caldril::vm::bigint;

struct BinaryVector { int operation; const char* left; const char* right; const char* result; };
struct NumberVector { const char* integer; uint64_t bits; };
struct RadixVector { const char* integer; int radix; const char* text; };
#include "fixtures/bigint-vectors.inc"

std::string_view text(const big::Buffer<char>& value) {
  return {value.data(), value.size()};
}

struct Arithmetic {
  AllocationBudget budget{BudgetLimits{}};
  big::Scratch scratch{budget};

  big::Value parse(std::string_view source, int radix = 0) { return big::parse(source, radix, &scratch); }
  big::Value op(big::Binary operation, big::View left, big::View right) {
    return big::binary(operation, left, right, &scratch);
  }
};
}

// These vectors are exercised natively and in wasm.
// spec: INTRINSIC-011(3)
TEST_CASE("bigint limb arithmetic matches recorded vectors") {
  Arithmetic vm;
  for (const auto& vector : binaryVectors) {
    CAPTURE(vector.operation);
    CAPTURE(vector.left);
    CAPTURE(vector.right);
    const auto left = vm.parse(vector.left);
    const auto right = vm.parse(vector.right);
    const auto expected = vm.parse(vector.result);
    const auto result = vm.op(static_cast<big::Binary>(vector.operation), left, right);
    CHECK(big::compare(result, expected) == 0);
  }
}

// spec: INTRINSIC-011(1), INTRINSIC-011(2)
TEST_CASE("bigint radix, binary64 rounding and width conversion agree with source semantics") {
  Arithmetic vm;
  for (const auto& vector : numberVectors) {
    CAPTURE(vector.integer);
    CHECK(std::bit_cast<uint64_t>(big::toF64(vm.parse(vector.integer))) == vector.bits);
  }
  for (const auto& vector : radixVectors) {
    CAPTURE(vector.radix);
    const auto value = vm.parse(vector.integer);
    const auto formatted = big::format(value, vector.radix, &vm.scratch);
    CHECK(text(formatted) == vector.text);
    CHECK(big::compare(vm.parse(vector.text, vector.radix), value) == 0);
  }
  const auto zero = vm.parse(" \t\xef\xbb\xbf ");
  CHECK(zero.limbs.empty());
  CHECK_FALSE(vm.parse("-000").negative);
  CHECK(big::compare(vm.parse(" 0xFFFF "), vm.parse("0o177777")) == 0);
  CHECK(big::compare(vm.parse("0b1111111111111111"), vm.parse("65535")) == 0);
  CHECK_THROWS_AS(vm.parse("-0x10"), big::Error);
  CHECK_THROWS_AS(vm.parse("1_0"), big::Error);
  CHECK_THROWS_AS(big::fromF64(1.5, &vm.scratch), big::Error);
  const auto large = vm.parse("9007199254740993");
  CHECK(big::compareNumber(large, 9007199254740992., &vm.scratch) == 1);
  CHECK(big::compareNumber(large, std::numeric_limits<double>::quiet_NaN(), &vm.scratch) == big::unordered);
  CHECK(big::compareNumber(vm.parse("-3"), -3.25, &vm.scratch) == 1);
  CHECK(big::compare(big::narrow(32, vm.parse("-1"), false, &vm.scratch), vm.parse("4294967295")) == 0);
  CHECK(big::compare(big::narrow(32, vm.parse("2147483648"), true, &vm.scratch), vm.parse("-2147483648")) == 0);
  CHECK(big::compare(big::unary(big::Unary::Not, large, &vm.scratch), vm.parse("-9007199254740994")) == 0);
  CHECK(big::compare(big::unary(big::Unary::Negate, large, &vm.scratch), vm.parse("-9007199254740993")) == 0);

  int64_t signedWord = 0;
  uint64_t unsignedWord = 0;
  CHECK(big::toI64(vm.parse("-9223372036854775808"), signedWord));
  CHECK(signedWord == INT64_MIN);
  CHECK_FALSE(big::toI64(vm.parse("9223372036854775808"), signedWord));
  CHECK(big::toU64(vm.parse("18446744073709551615"), unsignedWord));
  CHECK(unsignedWord == UINT64_MAX);
  CHECK_FALSE(big::toU64(vm.parse("-1"), unsignedWord));
}

// spec: INTRINSIC-011(3), VM-VAL-008(2)
TEST_CASE("bigint magnitude and work are bounded and heap charges precede allocation") {
  Arithmetic vm;
  const auto one = vm.parse("1");
  const auto zero = vm.parse("0");
  const auto shift = big::fromU64(big::maxBits - 1, &vm.scratch);
  const auto atLimit = vm.op(big::Binary::LeftShift, one, shift);
  REQUIRE(atLimit.limbs.size() == big::maxLimbs);
  CHECK_THROWS_AS(vm.op(big::Binary::LeftShift, atLimit, one), big::Error);
  CHECK_THROWS_AS(vm.op(big::Binary::Add, atLimit, atLimit), big::Error);
  CHECK_THROWS_AS(vm.op(big::Binary::Multiply, atLimit, vm.parse("2")), big::Error);
  CHECK_THROWS_AS(vm.op(big::Binary::Divide, atLimit, zero), big::Error);
  CHECK_THROWS_AS(vm.op(big::Binary::Power, zero, vm.parse("-1")), big::Error);
  CHECK(big::compare(vm.op(big::Binary::Multiply, atLimit, one), atLimit) == 0);
  CHECK(big::compare(vm.op(big::Binary::RightShift, atLimit, shift), one) == 0);

  const auto small = vm.parse("0xfffff");
  const auto large = vm.parse("0xffffffffffffffffffffffffffffffff");
  metering::Meter tally;
  {
    metering::Meter::Scope meter(&tally);
    CHECK(vm.op(big::Binary::Multiply, small, small).limbs.size() == 2);
  }
  metering::Meter largeTally;
  {
    metering::Meter::Scope meter(&largeTally);
    CHECK(vm.op(big::Binary::Multiply, large, large).limbs.size() == 8);
  }
  CHECK(largeTally.used() >= tally.used() + 15);

  VmConfig config;
  config.rootBudget.maxHeapBytes = 40;
  GcMemoryManager heap(config);
  CHECK_THROWS_AS(heap.allocBigInt(large), TrapException);
  CHECK(heap.allocationBudget()->used == 0);
  const auto handle = heap.allocBigInt(one);
  CHECK(heap.allocationBudget()->used == 36);
  auto index = uint32_t{0};
  HandleError invalid{};
  REQUIRE(parseObjectHandle(handle, index, invalid));
  big::View reading;
  REQUIRE(heap.tryGetBigInt(index, reading));
  CHECK(big::compare(reading, one) == 0);
  IMemoryManager::ObjectView object{};
  REQUIRE(heap.tryGetObject(index, object));
  CHECK(object.fields->empty());
}
