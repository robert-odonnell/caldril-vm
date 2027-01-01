#include "bigint_intrinsics.h"

#include <bit>
#include <cmath>

#include "result_intrinsics.h"

namespace caldril::vm::intrinsics {

bigint::View BigIntHandler::operand(uint16_t argument) {
  const auto handle = v.arg(argument);
  uint32_t index = 0;
  HandleError error{};
  if (!parseObjectHandle(handle, index, error))
    trap(error.code, error.reason);
  IMemoryManager::ObjectView object{};
  if (!v.memory.tryGetObject(index, object))
    trap(TrapCode::InvalidHandle, "invalid bigint handle");
  bigint::View value;
  if (!v.memory.tryGetBigInt(index, value))
    trap(TrapCode::TypeMismatch, "operand is not a bigint");
  return value;
}

int32_t BigIntHandler::allocate(bigint::View value) {
  const auto handle = v.memory.allocBigInt(value);
  if (!handle)
    trap(TrapCode::InvalidHandle, "failed to allocate bigint");
  return handle;
}

void BigIntHandler::returnCell(VmCell value) {
  if (!v.setResult64(value))
    trap(TrapCode::InvalidReg, "invalid reg r0");
}

// INTRINSIC-011(2), OPCODE-006: a domain failure answers null, or a result
// carrier from parsing. Heap quota, bad handles and unknown operations keep their normal hard traps.
Step BigIntHandler::execute() {
  const auto id = static_cast<IntrinsicId>(v.args.id);
  bigint::Scratch scratch(*v.memory.allocationBudget());
  if (!v.program.bigIntTypeId)
    trap(TrapCode::TypeMismatch, "bigint type is missing");
  const auto number = [&](uint16_t n) { return std::bit_cast<double>(v.arg64(n)); };
  const auto succeed = [&](bigint::View result) {
    returnCell(allocate(result));
    v.memory.maybeCollect(v.buildRoots);
  };
  try {
    switch (id) {
      case IntrinsicId::BigIntFromF64:
        succeed(bigint::fromF64(number(0), &scratch));
        break;
      case IntrinsicId::BigIntToF64:
        returnCell(std::bit_cast<VmCell>(bigint::toF64(operand(0))));
        break;
      case IntrinsicId::BigIntParse: {
        std::string_view text;
        HandleError error{};
        if (!getStringView(&v.memory, v.arg(0), text, error))
          trap(error.code, error.reason);
        makeOk(v, c, v.program.bigIntTypeId, allocate(bigint::parse(text, v.arg(1), &scratch)));
        break;
      }
      case IntrinsicId::BigIntFormat: {
        const auto value = operand(0);
        const auto radix = std::trunc(number(1));
        if (!(radix >= 2 && radix <= 36))
          throw bigint::Error::Range;
        const auto text = bigint::format(value, static_cast<int>(radix), &scratch);
        const auto handle = v.memory.allocString({text.data(), text.size()},
            {utf8::TextShape::Ascii, static_cast<int32_t>(text.size())});
        returnCell(handle);
        v.memory.maybeCollect(v.buildRoots);
        break;
      }
      case IntrinsicId::BigIntUnary: {
        const auto operation = static_cast<bigint::Unary>(v.arg(1));
        if (operation < bigint::Unary::Negate || operation > bigint::Unary::Not)
          trap(TrapCode::InvalidCallArgs, "unknown bigint unary operation");
        succeed(bigint::unary(operation, operand(0), &scratch));
        break;
      }
      case IntrinsicId::BigIntBinary: {
        const auto operation = static_cast<bigint::Binary>(v.arg(2));
        if (operation < bigint::Binary::Add || operation > bigint::Binary::RightShift)
          trap(TrapCode::InvalidCallArgs, "unknown bigint binary operation");
        const auto left = operand(0);
        const auto right = operand(1);
        succeed(bigint::binary(operation, left, right, &scratch));
        break;
      }
      case IntrinsicId::BigIntCompare: {
        const auto left = operand(0);
        const auto right = operand(1);
        returnCell(bigint::compare(left, right));
        break;
      }
      case IntrinsicId::BigIntCompareNumber:
        returnCell(bigint::compareNumber(operand(0), number(1), &scratch));
        break;
      case IntrinsicId::BigIntNarrow:
        succeed(bigint::narrow(number(0), operand(1), v.arg(2) != 0, &scratch));
        break;
      default:
        trap(TrapCode::InvalidIntrinsic, "unknown bigint intrinsic");
    }
  } catch (bigint::Error error) {
    // Only text has two ways to fail; the rest answer null when out of range.
    if (id == IntrinsicId::BigIntParse)
      makeFail(v, c, static_cast<int32_t>(error));
    else
      returnCell(0);
  }
  return Step::Continue;
}

} // namespace caldril::vm::intrinsics
