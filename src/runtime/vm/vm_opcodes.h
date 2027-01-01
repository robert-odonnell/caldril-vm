// VM Opcode Definitions
//
// This file defines all VM opcodes (instructions) and their metadata.
// Each instruction has:
// - A name (for disassembly)
// - An operand layout (how operands are encoded in bytecode)
// - Operand kinds (what each operand represents: register, local, immediate, etc.)
//
// The VM uses a stack-based execution model with:
// - Registers: r0, r1, ... for temporary values
// - Locals: l0, l1, ... for function-local variables
// - Immediate values encoded directly in instructions
// - Branch targets as relative offsets

#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include "runtime/vm/intrinsic_abi.h"

namespace caldril::vm {

// Op: All VM opcodes (instructions)
// Each opcode maps to a specific operation the VM can perform
// A gap in the table is an invalid instruction byte.
enum class Op : uint8_t {
  // Constant loading
  I32_CONST,      // Load 32-bit integer immediate: i32_const rd, value
  BOOL_CONST,     // Load boolean immediate: bool_const rd, value
  STRING_CONST,   // Load string constant by index: string_const rd, stringId

  // Local variable access
  LD_LOCAL,       // Load from local: ld_local rd, local
  ST_LOCAL,       // Store to local: st_local local, rs

  // Integer arithmetic
  I32_ADD = 12,        // Add: i32_add rd, ra, rb
  I32_AND = 17,        // Bitwise AND: i32_and rd, ra, rb
  I32_OR,         // Bitwise OR: i32_or rd, ra, rb
  I32_XOR,        // Bitwise XOR: i32_xor rd, ra, rb
  I32_SHL,        // Shift left: i32_shl rd, ra, rb
  I32_SHR,        // Shift right: i32_shr rd, ra, rb

  // Comparisons
  I32_EQ,         // Integer equality: i32_eq rd, ra, rb
  I32_NE,         // Integer inequality: i32_ne rd, ra, rb
  STR_EQ,         // String equality: str_eq rd, ra, rb
  I32_LT,         // Less than: i32_lt rd, ra, rb

  // Unary operations
  BOOL_NOT = 31,       // Boolean not: bool_not rd, ra
  BOOL_AND,       // Boolean and: bool_and rd, ra, rb
  BOOL_OR,        // Boolean or: bool_or rd, ra, rb

  // Move and calls
  MOV,            // Move register: mov rd, rs
  CALL,           // Direct function call: call funcId
  CALL_IMPORT,    // The loader's own form of a generic CALL into another module: call_import importIndex
  CALL_INTRINSIC = 38, // Intrinsic function call: intrinsic id, argCount

  // Type and object operations
  CONST_TID = 40,      // Load type ID constant: const_tid rd, typeId
  NEW_OBJ = 42,   // Allocate object with immediate type: new_obj rd, typeId
  LD_FIELD,       // Load field from object: ld_field rd, obj, fieldIndex
  ST_FIELD,       // Store field to object: st_field obj, fieldIndex, src

  // Control flow
  BR,             // Unconditional branch: br offset
  BR_TRUE,        // Branch if true: br_true cond, offset
  BR_FALSE,       // Branch if false: br_false cond, offset
  RET,            // Return: ret rs

  // Exception handling
  THROW,          // Throw exception: throw code
  ENTER_FINALLY = 51, // Enter finally for normal control-flow: enter_finally resumeOffset
  END_FINALLY,    // End of finally clause: end_finally

  // Interface boxes
  MAKE_IFACE,     // Wrap object as interface value: make_iface rd, objReg, exactIfaceTypeReg

  RETHROW_HANDLER = 61,// Rethrow the exception caught by a lexical handler
  ISOLATE_SPAWN,  // Spawn closure in a new isolate: r0 <- spawn(r1, r2, r3 grant manifest)

  // Numeric conversions
  U8_WRAP = 77,        // Keep the low byte: u8_wrap rd, ra

  // Numbers (IEEE 754 binary64) in whole cells
  F64_ADD = 99,
  F64_SUB,
  F64_MUL,
  F64_DIV,
  F64_NEG,
  F64_EQ,
  F64_NE,
  F64_LT,
  F64_LE,
  F64_GT,
  F64_GE,
  I64_TO_F64 = 111,
  I32_TO_F64,
  F64_TO_I32 = 115,
  LD_FIELD64 = 122,
  ST_FIELD64,
  LD_FIELD_WIDE,
  ST_FIELD_WIDE,
  // A host native: call_native importIndex, argCount. The
  // intrinsic convention: arguments in r1..rN (a method's receiver in r1),
  // the result in r0. The import is a Native IMPORTS entry bound at load.
  CALL_NATIVE,
  F64_CONST,
  F64_REM,
  ARR_GET_I32,
  ARR_GET_F64,
  ARR_SET_I32,
  ARR_SET_F64,
  ARR_LEN_F64,
  F64_TO_I32_WRAP,
  I32_SHR_U,
  U32_TO_F64,
  // 137 to 153 were unsigned operations no compiler produced.
  CALL_WINDOW = 154,
  CALL_IMPORT_WINDOW,
  CALL_CLOSURE_WINDOW,
  CALL_IFACE_WINDOW,
  CALL_VIRT_WINDOW,
  TYPE_TEST,
  CAST,
  CAST_NONNULL,
  PROVIDERS,
  PROVIDER_CREATE,
  FIBER_REACT,
  FIBER_PENDING,
  FIBER_CLAIM,
  FIBER_FULFILL,
  FIBER_REJECT,
  FIBER_FORWARD_FAULT,
  IS_ABSENT,      // Whether a reference is null or undefined: is_absent rd, rs
  GUARD = 171,
  TRY_ELEM = 172,
  ELEM_AT = 173,
  TRY_UNIT = 174,
  SET_OR_APPEND = 175,
  ARRAY_VIEW = 177,
  TASK_START = 178,
  TASK_VIEW = 179,
  TASK_ID = 180,
  AWAIT = 181,
  CALL_ADAPTED = 182,
  BR_TABLE = 183,
  UNIT_CODE = 187,
  I32_TEST = 188,
};

constexpr bool isTypedCast(Op op) {
  return op == Op::TYPE_TEST || op == Op::ARRAY_VIEW || op == Op::CAST || op == Op::CAST_NONNULL;
}

constexpr bool isIndirectWindow(Op op) {
  return op == Op::CALL_ADAPTED || op == Op::CALL_CLOSURE_WINDOW || op == Op::CALL_IFACE_WINDOW || op == Op::CALL_VIRT_WINDOW;
}

// OperandLayout: Describes how operands are encoded in bytecode
// Each layout corresponds to a specific byte-level encoding pattern
enum class OperandLayout : uint8_t {
  None,             // No operands
  U16,              // Single 16-bit operand (e.g., funcId)
  U16_U16,          // Two 16-bit operands (e.g., rd, rs)
  U16_U16_U16,      // Three 16-bit operands (e.g., rd, ra, rb)
  U16_I32,          // 16-bit operand + 32-bit immediate (e.g., rd + value)
  U16_U8,           // 16-bit operand + 8-bit immediate
  U16_U32,          // 16-bit operand + 32-bit immediate
  I32,              // Single 32-bit immediate (branch offset)
  U16_U16_U16_U32,  // Three 16-bit operands + 32-bit immediate
  U16_U16_U32,
  U16_U16_U32_U32,
  U16_I64,          // 16-bit operand + 64-bit immediate (e.g., rd + value)
  Removed,          // No longer an instruction
};

// OperandKind: Describes the semantic meaning of an operand
// Different from OperandLayout which describes encoding
enum class OperandKind : uint8_t {
  None,        // No operand (placeholder)
  Reg,         // Register index (r0, r1, ...)
  Local,       // Local variable index (l0, l1, ...)
  ImmI32,      // 32-bit signed integer immediate
  ImmI64,      // 64-bit signed integer immediate
  ImmU32,      // 32-bit unsigned integer immediate
  ImmU8,       // 8-bit unsigned immediate (used for boolean)
  ImmU16,      // 16-bit unsigned immediate (used for field indices)
  FlagsU16,    // 16-bit unsigned immediate (used for flags)
  Func,        // Direct function index within module
  Import,      // Imported function index
  Intrinsic,   // Intrinsic function ID
  TypeId,      // Type ID for type-related operations
  TokenIndex,  // Token index for P26 token operations
  FieldIndex,  // Field index within an object
  BranchRel,   // Relative branch offset
  WindowBase,  // First argument register (the window may be empty)
  ResultRegister, // Caller destination or kNoCallResult
  ArgCount,    // Argument count for calls
  IfaceMethodSlot,  // Interface method slot index (for CALL_IFACE)
  VtableSlot,  // Virtual table slot index (for CALL_VIRT)
};

// OpInfo: Metadata for a single opcode
// Contains all information needed to encode/decode and disassemble an instruction
struct OpInfo {
  const char* name;                // Human-readable mnemonic name
  OperandLayout layout;            // How operands are encoded in bytecode
  std::array<OperandKind, 4> operands;  // Semantic meaning of each operand (max 4)
  uint8_t operandCount = 0;        // Number of operands (0-4)
};

inline constexpr uint16_t kNoCallResult = UINT16_MAX;

// Return the total number of opcodes defined
constexpr std::size_t opCount() {
  return static_cast<std::size_t>(Op::I32_TEST) + 1;
}

// Opcode metadata table: maps each Op to its OpInfo
// Indexed by the enum value, so kOpInfo[static_cast<size_t>(Op::I32_ADD)]
// gives the metadata for the I32_ADD instruction
// spec: OPCODE-003(2)
constexpr std::array<OpInfo, opCount()> kOpInfo = {{
  {"I32_CONST", OperandLayout::U16_I32, {OperandKind::Reg, OperandKind::ImmI32, OperandKind::None, OperandKind::None}, 2},
  {"BOOL_CONST", OperandLayout::U16_U8, {OperandKind::Reg, OperandKind::ImmU8, OperandKind::None, OperandKind::None}, 2},
  {"STRING_CONST", OperandLayout::U16_U32, {OperandKind::Reg, OperandKind::ImmU32, OperandKind::None, OperandKind::None}, 2},
  {"LD_LOCAL", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Local, OperandKind::None, OperandKind::None}, 2},
  {"ST_LOCAL", OperandLayout::U16_U16, {OperandKind::Local, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"I32_ADD", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"I32_AND", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"I32_OR", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"I32_XOR", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"I32_SHL", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"I32_SHR", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"I32_EQ", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"I32_NE", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"STR_EQ", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"I32_LT", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"BOOL_NOT", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"BOOL_AND", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"BOOL_OR", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"MOV", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"CALL", OperandLayout::U16, {OperandKind::Func, OperandKind::None, OperandKind::None, OperandKind::None}, 1},
  {"CALL_IMPORT", OperandLayout::U16, {OperandKind::Import, OperandKind::None, OperandKind::None, OperandKind::None}, 1},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"CALL_INTRINSIC", OperandLayout::U16_U16, {OperandKind::Intrinsic, OperandKind::ArgCount, OperandKind::None, OperandKind::None}, 2},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"CONST_TID", OperandLayout::U16_U32, {OperandKind::Reg, OperandKind::TypeId, OperandKind::None, OperandKind::None}, 2},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"NEW_OBJ", OperandLayout::U16_U32, {OperandKind::Reg, OperandKind::TypeId, OperandKind::None, OperandKind::None}, 2},
  {"LD_FIELD", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::FieldIndex, OperandKind::None}, 3},
  {"ST_FIELD", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::FieldIndex, OperandKind::Reg, OperandKind::None}, 3},
  {"BR", OperandLayout::I32, {OperandKind::BranchRel, OperandKind::None, OperandKind::None, OperandKind::None}, 1},
  {"BR_TRUE", OperandLayout::U16_I32, {OperandKind::Reg, OperandKind::BranchRel, OperandKind::None, OperandKind::None}, 2},
  {"BR_FALSE", OperandLayout::U16_I32, {OperandKind::Reg, OperandKind::BranchRel, OperandKind::None, OperandKind::None}, 2},
  {"RET", OperandLayout::U16, {OperandKind::Reg, OperandKind::None, OperandKind::None, OperandKind::None}, 1},
  {"THROW", OperandLayout::U16, {OperandKind::ImmU16, OperandKind::None, OperandKind::None, OperandKind::None}, 1},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"ENTER_FINALLY", OperandLayout::I32, {OperandKind::BranchRel, OperandKind::None, OperandKind::None, OperandKind::None}, 1},
  {"END_FINALLY", OperandLayout::None, {OperandKind::None, OperandKind::None, OperandKind::None, OperandKind::None}, 0},
  {"MAKE_IFACE", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"RETHROW_HANDLER", OperandLayout::I32, {OperandKind::BranchRel, OperandKind::None, OperandKind::None, OperandKind::None}, 1},
  {"ISOLATE_SPAWN", OperandLayout::None, {OperandKind::None, OperandKind::None, OperandKind::None, OperandKind::None}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"U8_WRAP", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"F64_ADD", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"F64_SUB", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"F64_MUL", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"F64_DIV", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"F64_NEG", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"F64_EQ", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"F64_NE", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"F64_LT", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"F64_LE", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"F64_GT", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"F64_GE", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"I64_TO_F64", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"I32_TO_F64", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"F64_TO_I32", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"LD_FIELD64", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::FieldIndex, OperandKind::None}, 3},
  {"ST_FIELD64", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::FieldIndex, OperandKind::Reg, OperandKind::None}, 3},
  {"LD_FIELD_WIDE", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::FieldIndex, OperandKind::None}, 3},
  {"ST_FIELD_WIDE", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::FieldIndex, OperandKind::Reg, OperandKind::None}, 3},
  {"CALL_NATIVE", OperandLayout::U16_U16, {OperandKind::Import, OperandKind::ArgCount, OperandKind::None, OperandKind::None}, 2},
  {"F64_CONST", OperandLayout::U16_I64, {OperandKind::Reg, OperandKind::ImmI64, OperandKind::None, OperandKind::None}, 2},
  {"F64_REM", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"ARR_GET_I32", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"ARR_GET_F64", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"ARR_SET_I32", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"ARR_SET_F64", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"ARR_LEN_F64", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"F64_TO_I32_WRAP", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"I32_SHR_U", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"U32_TO_F64", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"CALL_WINDOW", OperandLayout::U16_U16_U16, {OperandKind::Func, OperandKind::WindowBase, OperandKind::ResultRegister, OperandKind::None}, 3},
  {"CALL_IMPORT_WINDOW", OperandLayout::U16_U16_U16, {OperandKind::Import, OperandKind::WindowBase, OperandKind::ResultRegister, OperandKind::None}, 3},
  {"CALL_CLOSURE_WINDOW", OperandLayout::U16_U16, {OperandKind::WindowBase, OperandKind::ResultRegister, OperandKind::None, OperandKind::None}, 2},
  {"CALL_IFACE_WINDOW", OperandLayout::U16_U16_U16_U32, {OperandKind::WindowBase, OperandKind::ResultRegister, OperandKind::FlagsU16, OperandKind::IfaceMethodSlot}, 4},
  {"CALL_VIRT_WINDOW", OperandLayout::U16_U16_U16_U32, {OperandKind::WindowBase, OperandKind::ResultRegister, OperandKind::FlagsU16, OperandKind::VtableSlot}, 4},
  {"TYPE_TEST", OperandLayout::U16_U16_U32, {OperandKind::Reg, OperandKind::Reg, OperandKind::TypeId, OperandKind::None}, 3},
  {"CAST", OperandLayout::U16_U16_U32, {OperandKind::Reg, OperandKind::Reg, OperandKind::TypeId, OperandKind::None}, 3},
  {"CAST_NONNULL", OperandLayout::U16_U16_U32_U32, {OperandKind::Reg, OperandKind::Reg, OperandKind::TypeId, OperandKind::ImmU32}, 4},
  {"PROVIDERS", OperandLayout::U16_U32, {OperandKind::Reg, OperandKind::TokenIndex, OperandKind::None, OperandKind::None}, 2},
  {"PROVIDER_CREATE", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"FIBER_REACT", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"FIBER_PENDING", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"FIBER_CLAIM", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::None}, 3},
  {"FIBER_FULFILL", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"FIBER_REJECT", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"FIBER_FORWARD_FAULT", OperandLayout::U16_U16_U16_U32, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::ImmU32}, 4},
  {"IS_ABSENT", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"GUARD", OperandLayout::U16_U32, {OperandKind::Reg, OperandKind::ImmU32}, 2},
  {"TRY_ELEM", OperandLayout::U16_U16_U16_U32, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::BranchRel}, 4},
  {"ELEM_AT", OperandLayout::U16_U16_U16_U32, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::ImmU32}, 4},
  {"TRY_UNIT", OperandLayout::U16_U16_U16_U32, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::BranchRel}, 4},
  {"SET_OR_APPEND", OperandLayout::U16_U16_U16_U32, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg, OperandKind::ImmU32}, 4},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"ARRAY_VIEW", OperandLayout::U16_U16_U32, {OperandKind::Reg, OperandKind::Reg, OperandKind::TypeId, OperandKind::None}, 3},
  {"TASK_START", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"TASK_VIEW", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"TASK_ID", OperandLayout::U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::None, OperandKind::None}, 2},
  {"AWAIT", OperandLayout::U16_U8, {OperandKind::Reg, OperandKind::ImmU8, OperandKind::None, OperandKind::None}, 2},
  {"CALL_ADAPTED", OperandLayout::U16_U16, {OperandKind::WindowBase, OperandKind::ResultRegister, OperandKind::None, OperandKind::None}, 2},
  {"BR_TABLE", OperandLayout::U16_U32, {OperandKind::Reg, OperandKind::ImmU32}, 2},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"INVALID", OperandLayout::Removed, {}, 0},
  {"UNIT_CODE", OperandLayout::U16_U16_U16, {OperandKind::Reg, OperandKind::Reg, OperandKind::Reg}, 3},
  {"I32_TEST", OperandLayout::U16_U16_U32, {OperandKind::Reg, OperandKind::Reg, OperandKind::ImmU32}, 3},
}};

static_assert(kOpInfo.size() == opCount(), "opcode table out of date");

// Check if a numeric value is a valid opcode: a removed one is not
// spec: OPCODE-003(1)
constexpr bool isValidOp(uint8_t value) {
  return value < opCount() && kOpInfo[value].layout != OperandLayout::Removed;
}

// CALL_IMPORT is the loader's: a generic CALL has room for no wider
// instruction when its target turns out to be in another module. A module file
// never holds one.
constexpr bool isFileOp(Op op) {
  return op != Op::CALL_IMPORT;
}

// Why a byte is no instruction of a module file, for the message that refuses it.
inline std::string invalidOpText(uint8_t value) {
  const auto number = "opcode " + std::to_string(value);
  if (value == static_cast<uint8_t>(Op::CALL_IMPORT))
    return number + ", reserved for the loader";
  return number + ", which does not exist";
}

// kOpInfo is aggregate-initialized, so rows missing from the end are
// value-initialized rather than rejected, and size() alone cannot see that.
// Pin the last row: a short table then fails to compile instead of leaving a
// nameless instruction behind.
static_assert(
    kOpInfo[opCount() - 1].name != nullptr,
    "kOpInfo has fewer rows than Op has opcodes");

// Get the OpInfo for a given opcode
inline const OpInfo& opInfo(Op op) {
  const auto index = static_cast<std::size_t>(op);
  return kOpInfo[index];
}

// Get the human-readable name for an opcode
// Returns "UNKNOWN" for invalid opcodes
inline const char* opName(Op op) {
  if (static_cast<std::size_t>(op) >= opCount())
    return "UNKNOWN";
  return opInfo(op).name;
}

} // namespace caldril::vm
