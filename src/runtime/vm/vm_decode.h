// VM Bytecode Decoder
//
// This header provides functions to decode VM bytecode instructions.
// The decoder reads encoded bytecode and extracts:
// - The opcode (operation)
// - Operands (registers, immediates, branch offsets)
// - Instruction boundaries for error reporting

#pragma once

#include <cstdint>
#include <vector>
#include "runtime/vm/bytecode_reader.h"
#include "runtime/vm/vm_opcodes.h"

namespace caldril::vm {

// Possible decode errors
enum class DecodeError : uint8_t { None, Truncated, InvalidOp };

// DecodedInst: Result of decoding a single VM instruction
// Contains the opcode and all extracted operands
struct DecodedInst {
  Op op{};                  // Decoded opcode
  uint8_t opByte = 0;       // Raw opcode byte
  bool hasOp = false;       // Whether an opcode was read
  bool opValid = false;     // Whether the opcode is valid
  uint32_t startPc = 0;     // PC at start of instruction
  uint32_t nextPc = 0;      // PC after instruction (for next read)
  uint16_t a = 0;           // First operand slot
  uint16_t b = 0;           // Second operand slot
  uint16_t c = 0;           // Third operand slot
  int32_t imm = 0;          // Signed 32-bit immediate
  int64_t imm64 = 0;        // Signed 64-bit immediate (U16_I64)
  uint32_t uimm = 0;        // Unsigned 32-bit immediate
  uint32_t messageIndex = 0; // CAST_NONNULL module string index
  uint8_t imm8 = 0;         // 8-bit immediate (for boolean)
};

// Decode a single VM instruction from bytecode at the given PC
// Returns true on success, false on error (check DecodeError)
// spec: OPCODE-003(1), VM-EXEC-001(2), VM-EXEC-003(1)
inline bool decodeInst(const std::vector<uint8_t>& code, uint32_t& pc, DecodedInst& out,
                       DecodeError& err) {
  const uint32_t start = pc;
  uint8_t opByte = 0;
  if (!readU8(code, pc, opByte)) {
    err = DecodeError::Truncated;
    out.startPc = start;
    return false;
  }
  out.hasOp = true;
  out.opByte = opByte;
  out.startPc = start;
  // A removed opcode falls to its layout below, so this stays one comparison.
  if (opByte >= opCount()) {
    err = DecodeError::InvalidOp;
    return false;
  }
  out.opValid = true;
  out.op = static_cast<Op>(opByte);
  auto truncated = [&]() -> bool {
    err = DecodeError::Truncated;
    return false;
  };
  const auto layout = opInfo(out.op).layout;
  switch (layout) {
    case OperandLayout::Removed:
      out.opValid = false;
      err = DecodeError::InvalidOp;
      return false;
    case OperandLayout::None:
      break;
    case OperandLayout::U16:
      if (!readU16(code, pc, out.a))
        return truncated();
      break;
    case OperandLayout::U16_U16:
      if (!readU16(code, pc, out.a) || !readU16(code, pc, out.b))
        return truncated();
      break;
    case OperandLayout::U16_U16_U16:
      if (!readU16(code, pc, out.a) || !readU16(code, pc, out.b) ||
          !readU16(code, pc, out.c)) {
        return truncated();
      }
      break;
    case OperandLayout::U16_U16_U32:
    case OperandLayout::U16_U16_U32_U32:
      if (!readU16(code, pc, out.a) || !readU16(code, pc, out.b) || !readU32(code, pc, out.uimm))
        return truncated();
      if (layout == OperandLayout::U16_U16_U32_U32 && !readU32(code, pc, out.messageIndex))
        return truncated();
      break;
    case OperandLayout::U16_U16_U16_U32:
      if (!readU16(code, pc, out.a) || !readU16(code, pc, out.b) ||
          !readU16(code, pc, out.c) || !readU32(code, pc, out.uimm)) {
        return truncated();
      }
      if (out.op == Op::TRY_ELEM || out.op == Op::TRY_UNIT)
        out.imm = static_cast<int32_t>(out.uimm);
      break;
    case OperandLayout::U16_I32:
      if (!readU16(code, pc, out.a) || !readI32(code, pc, out.imm))
        return truncated();
      break;
    case OperandLayout::U16_I64:
      if (!readU16(code, pc, out.a) || !readI64(code, pc, out.imm64))
        return truncated();
      break;
    case OperandLayout::U16_U8:
      if (!readU16(code, pc, out.a) || !readU8(code, pc, out.imm8))
        return truncated();
      break;
    case OperandLayout::U16_U32:
      if (!readU16(code, pc, out.a) || !readU32(code, pc, out.uimm))
        return truncated();
      break;
    case OperandLayout::I32:
      if (!readI32(code, pc, out.imm))
        return truncated();
      break;
  }
  out.nextPc = pc;
  err = DecodeError::None;
  return true;
}

} // namespace caldril::vm
