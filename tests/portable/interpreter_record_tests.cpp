#include "doctest.h"
#include "runtime/vm/interpreter_records.h"
#include <tuple>

namespace {
using namespace caldril::vm;

auto fields(const DecodedInst& i) {
  return std::tie(i.op, i.opByte, i.hasOp, i.opValid, i.startPc, i.nextPc,
                  i.a, i.b, i.c, i.imm, i.imm64, i.uimm, i.messageIndex, i.imm8);
}

// OPCODE-003(1), VM-EXEC-001(2). Exercise the representation independently
// of verifier restrictions on register numbers and literal values.
TEST_CASE("Interpreter records preserve all decoded operands and byte PCs") {
  VmFunction fn;
  std::vector<DecodedInst> expected;
  for (unsigned byte = 0; byte < 256; ++byte) {
    const auto op = static_cast<uint8_t>(byte);
    if (!isValidOp(op))
      continue;
    uint32_t pc = static_cast<uint32_t>(fn.code.size());
    fn.code.push_back(op);
    fn.code.resize(pc + 16, 0xa5);
    const auto kind = static_cast<Op>(op);
    if (kind == Op::BR || kind == Op::BR_TRUE || kind == Op::BR_FALSE) {
      const auto offset = pc + (kind == Op::BR ? 1 : 3);
      const uint32_t toStart = 0u - (offset + 4);
      for (unsigned j = 0; j < 4; ++j)
        fn.code[offset + j] = static_cast<uint8_t>(toStart >> (8 * j));
    }
    DecodeError error{};
    REQUIRE(decodeInst(fn.code, pc, expected.emplace_back(), error));
    fn.code.resize(pc);
  }
  for (bool full : {false, true}) {
    InterpreterRecords::Stream stream;
    size_t bytes = 0;
    CHECK_FALSE(stream.build(fn, full, bytes));
    bytes = 1024 * 1024;
    InterpreterRecords::Stream admitted;
    REQUIRE(admitted.build(fn, full, bytes));
    RecordCursor cursor{&admitted};
    auto check = [&](const DecodedInst& decoded) {
      uint32_t pc = decoded.startPc;
      DecodedInst actual{};
      REQUIRE(cursor.read(pc, actual));
      CHECK(pc == decoded.nextPc);
      CHECK(fields(actual) == fields(decoded));
    };
    for (const auto& decoded : expected)
      check(decoded);
    for (auto it = expected.rbegin(); it != expected.rend(); ++it)
      check(*it);
  }
}
} // namespace
