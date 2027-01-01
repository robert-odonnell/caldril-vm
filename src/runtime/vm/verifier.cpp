// VM Bytecode Verifier
//
// This file implements verification of VM bytecode before execution.
// The verifier checks that:
// - All function metadata is valid (reg counts, local counts, etc.)
// - Try/catch regions and exception handlers are well-formed
// - Local memory ranges don't overlap
// - All opcodes are valid and have correct operands
// - Register types match opcode constraints when type hints are provided
//
// Verification rejects malformed or unsafe module input before execution.

#include "runtime/vm/verifier.h"
#include "runtime/vm/miss_edges.h"
#include "runtime/vm/load_details.h"
#include "common/base/trap_code.h"

#include <algorithm>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/vm_decode.h"
#include "runtime/vm/verifier_producers.h"
#include "runtime/vm/vm_opcodes.h"

namespace caldril::vm {

namespace {

// Format a program counter value as a 4-digit hex string for error messages
std::string hexPc(uint32_t pc) {
  std::ostringstream out;
  out << std::hex << std::nouppercase << std::setw(4) << std::setfill('0') << pc;
  return out.str();
}

// Convert a VmValueType enum to its string representation for error messages
const char* valueTypeName(VmValueType type) {
  switch (type) {
    case VmValueType::I32:
      return "i32";
    case VmValueType::Bool:
      return "bool";
    case VmValueType::String:
      return "string";
    case VmValueType::Array:
      return "array";
    case VmValueType::Handle:
      return "handle";
    case VmValueType::Object:
      return "object";
    case VmValueType::TypeId:
      return "typeid";
    case VmValueType::Cap:
      return "cap";
    case VmValueType::U8:
      return "u8";
    case VmValueType::F32:
      return "f32";
    case VmValueType::I64:
      return "i64";
    case VmValueType::F64:
      return "f64";
  }
  return "unknown";
}

// Helper function to set an error message with function name and PC context
bool fail(std::string* outError, const VmFunction& fn, uint32_t pc, std::string_view msg) {
  if (outError) {
    std::string out;
    out += "vm.verify: fn ";
    out += fn.name.empty() ? "<anon>" : fn.name;
    out += " ";
    out += std::string(msg);
    out += " at pc=0x";
    out += hexPc(pc);
    *outError = std::move(out);
  }
  return false;
}

// The kind a letter of an intrinsic's register signature names.
VmValueType signatureKind(char letter) {
  switch (letter) {
    case 'a': return VmValueType::Array;
    case 's': return VmValueType::String;
    case 'h': return VmValueType::Handle;
    case 'c': return VmValueType::Cap;
    case 't': return VmValueType::TypeId;
    case 'i': return VmValueType::I32;
    case 'u': return VmValueType::U8;
    case 'l': return VmValueType::I64;
    case 'b': return VmValueType::Bool;
    case 'f': return VmValueType::F32;
    case 'd': return VmValueType::F64;
    default: return VmValueType::Object;
  }
}

// Verify a single function's bytecode for correctness.
bool validGenericVirtualSite(const VmFunction& fn, uint32_t pc, uint32_t ordinal) {
  const auto site = std::lower_bound(fn.genericVirtualCallSites.begin(), fn.genericVirtualCallSites.end(), pc,
      [](const VmFunction::GenericVirtualCallSite& candidate, uint32_t offset) { return candidate.pc < offset; });
  return site != fn.genericVirtualCallSites.end() && site->pc == pc && site->site == ordinal;
}

// This is the main verification routine that checks all aspects of a function.
// spec: OPCODE-003(1), VM-VER-004(1), VM-VER-004(2), VM-VER-004(3), VM-VER-007(1), VM-VER-007(2)
// spec: VM-VER-007(4)
bool verifyFunctionInternal(const ModuleImage& module, const VmFunction& fn, std::string* outError,
                            LoadDetails* = nullptr, VerificationNotes* notes = nullptr) {
  // Validate function metadata tables have correct sizes
  // spec: VM-VER-006(1)
  const auto invalidKind = [](VmValueType kind) {
    const auto byte = static_cast<uint8_t>(kind);
    return byte == 6 || byte == 8 || byte > static_cast<uint8_t>(VmValueType::F64);
  };
  if (std::any_of(fn.regTypes.begin(), fn.regTypes.end(), invalidKind) ||
      std::any_of(fn.localTypes.begin(), fn.localTypes.end(), invalidKind))
    return fail(outError, fn, 0, "invalid frame value kind");
  if (!fn.regTypes.empty() && fn.regTypes.size() != fn.regCount)
    return fail(outError, fn, 0, "invalid reg type table");
  if (!fn.localTypes.empty() && fn.localTypes.size() != fn.localCount)
    return fail(outError, fn, 0, "invalid local type table");
  if (!fn.regRoles.empty() && fn.regRoles.size() != fn.regCount)
    return fail(outError, fn, 0, "invalid reg role table");
  if (!fn.localRoles.empty() && fn.localRoles.size() != fn.localCount)
    return fail(outError, fn, 0, "invalid local role table");
  // spec: VM-VER-010(4) — where each instruction starts, so that every
  // transfer of control lands on one. A target inside an instruction would
  // run bytes as code that none of the checks below ever saw. Code that does
  // not decode is refused by the pass below, at the instruction that fails.
  MissEdges misses;
  std::vector<uint32_t> instructionStarts;
  bool decodes = true;
  for (uint32_t scan = 0; scan < fn.code.size();) {
    const auto start = scan;
    DecodedInst skipped{};
    DecodeError skippedError = DecodeError::None;
    if (!decodeInst(fn.code, scan, skipped, skippedError)) {
      decodes = false;
      break;
    }
    instructionStarts.push_back(start);
  }
  const auto startsInstruction = [&](int64_t target) {
    return !decodes || std::binary_search(instructionStarts.begin(), instructionStarts.end(),
                                          static_cast<uint32_t>(target));
  };

  std::vector<uint32_t> catchHandlerPcs;
  for (const auto& handler : fn.handlers) {
    if (handler.handlerPc >= fn.code.size())
      return fail(outError, fn, handler.handlerPc, "invalid handler pc");
    if (!startsInstruction(handler.handlerPc))
      return fail(outError, fn, handler.handlerPc, "handler pc is inside an instruction");
    if (handler.kind == VmFunction::HandlerKind::Catch)
      catchHandlerPcs.push_back(handler.handlerPc);
  }
  // Sorted once: a duplicate is then two neighbours, and `rethrow_handler`
  // finds its handler by bisection, where a search of the handlers for each
  // would be quadratic in a function that has many.
  std::sort(catchHandlerPcs.begin(), catchHandlerPcs.end());
  if (const auto duplicate = std::adjacent_find(catchHandlerPcs.begin(), catchHandlerPcs.end());
      duplicate != catchHandlerPcs.end()) {
    return fail(outError, fn, *duplicate, "duplicate catch handler pc");
  }
  for (const auto& region : fn.tryRegions) {
    if (region.startPc >= region.endPc || region.endPc > fn.code.size())
      return fail(outError, fn, region.startPc, "invalid try region");
    const auto handlerStart = static_cast<std::size_t>(region.handlerStart);
    const auto handlerEnd = handlerStart + region.handlerCount;
    if (handlerEnd > fn.handlers.size())
      return fail(outError, fn, region.startPc, "invalid try handlers");
  }

  // Decode and verify each instruction in the function
  uint32_t pc = 0;
  while (pc < fn.code.size()) {
    const auto instPc = pc;
    DecodedInst inst{};
    DecodeError decodeError = DecodeError::None;
    if (!decodeInst(fn.code, pc, inst, decodeError)) {
      if (decodeError == DecodeError::InvalidOp)
        return fail(outError, fn, instPc, "invalid opcode: " + invalidOpText(inst.opByte));
      return fail(outError, fn, instPc, "truncated opcode");
    }

    // Helper lambdas for type checking registers when type hints are available
    auto expectRegType = [&](uint16_t reg, VmValueType expected,
                             std::string_view context) -> bool {
      if (fn.regTypes.empty() || reg >= fn.regTypes.size())
        return true;
      if (notes) notes->note(instPc, reg, valueTypeName(expected));
      if (fn.regTypes[reg] != expected) {
        std::string msg = std::string(context);
        msg += " expects ";
        msg += valueTypeName(expected);
        msg += " reg r";
        msg += std::to_string(reg);
        return fail(outError, fn, instPc, msg);
      }
      return true;
    };
    auto numericRegisters = [&](VmValueType result, VmValueType operand) {
      const bool binary = opInfo(inst.op).layout == OperandLayout::U16_U16_U16;
      if (inst.a >= fn.regCount || inst.b >= fn.regCount || (binary && inst.c >= fn.regCount))
        return fail(outError, fn, instPc, "invalid reg");
      const auto source = [&](uint16_t reg) {
        return (operand == VmValueType::I32 && !fn.regTypes.empty() && fn.regTypes[reg] == VmValueType::U8) ||
               expectRegType(reg, operand, opName(inst.op));
      };
      return expectRegType(inst.a, result, opName(inst.op)) && source(inst.b) && (!binary || source(inst.c));
    };
    auto rejectTypeIdReg = [&](uint16_t reg, std::string_view context) -> bool {
      if (fn.regTypes.empty() || reg >= fn.regTypes.size())
        return true;
      if (notes) notes->note(instPc, reg, "exclude typeid");
      if (fn.regTypes[reg] == VmValueType::TypeId) {
        std::string msg = std::string(context);
        msg += " does not accept typeid reg r";
        msg += std::to_string(reg);
        return fail(outError, fn, instPc, msg);
      }
      return true;
    };
    auto rejectCapabilityReg = [&](uint16_t reg, std::string_view context) -> bool {
      if (fn.regTypes.empty() || reg >= fn.regTypes.size())
        return true;
      if (notes) notes->note(instPc, reg, "exclude cap");
      if (fn.regTypes[reg] == VmValueType::Cap) {
        std::string msg = std::string(context);
        msg += " does not accept cap reg r";
        msg += std::to_string(reg);
        return fail(outError, fn, instPc, msg);
      }
      return true;
    };
    auto requireCapabilityAgreement = [&](VmValueType destination,
                                           RmodValueSlotRole destinationRole,
                                           VmValueType source,
                                           RmodValueSlotRole sourceRole,
                                           std::string_view context) -> bool {
      // A capability flows only between capability slots or through generic ABI
      // slots; reinterpreting integer bits never produces authority.
      if (destination != source &&
          ((destination == VmValueType::Cap &&
            sourceRole != RmodValueSlotRole::GenericAbi &&
            sourceRole != RmodValueSlotRole::Transport) ||
           (source == VmValueType::Cap &&
            destinationRole != RmodValueSlotRole::GenericAbi &&
            destinationRole != RmodValueSlotRole::Transport))) {
        std::string msg = std::string(context);
        msg += " cannot move cap through mismatched storage";
        return fail(outError, fn, instPc, msg);
      }
      return true;
    };
    // spec: VM-VER-013(1) — a move between two declared slots, neither a
    // Transport staging cell nor a GenericAbi cell, keeps its value's kind.
    // The capability rule runs first.
    auto requireMoveAgreement = [&](VmValueType destination,
                                    RmodValueSlotRole destinationRole,
                                    VmValueType source,
                                    RmodValueSlotRole sourceRole,
                                    std::string_view context) -> bool {
      if (!requireCapabilityAgreement(destination, destinationRole, source,
                                       sourceRole, context))
        return false;
      if (destination == source ||
          destinationRole != RmodValueSlotRole::Ordinary ||
          sourceRole != RmodValueSlotRole::Ordinary)
        return true;
      // spec: VM-VER-013(2) — references move among the reference kinds
      // (the run-time handle tag keeps their heaps apart, VM-VAL-003); an i32
      // slot takes a u8 (zero-extended) or an i64's low half (VM-VAL-001(3)).
      if (isRefValueType(destination) && isRefValueType(source))
        return true;
      if (destination == VmValueType::I32 &&
          (source == VmValueType::U8 || source == VmValueType::I64))
        return true;
      std::string msg = std::string(context);
      msg += " cannot move ";
      msg += valueTypeName(source);
      msg += " into ";
      msg += valueTypeName(destination);
      msg += " storage";
      return fail(outError, fn, instPc, msg);
    };

    // Verify the instruction based on its opcode
    const auto op = inst.op;
    switch (op) {
      case Op::TYPE_TEST:
      case Op::IS_ABSENT:
      case Op::ARRAY_VIEW: case Op::CAST:
      case Op::CAST_NONNULL: {
        if (inst.a >= fn.regCount || inst.b >= fn.regCount || fn.regTypes.empty())
          return fail(outError, fn, instPc, "type operation requires typed registers");
        const auto role = [&](uint16_t index) {
          return fn.regRoles.empty() ? RmodValueSlotRole::Ordinary : fn.regRoles[index];
        };
        if (role(inst.b) == RmodValueSlotRole::Transport || !isRefValueType(fn.regTypes[inst.b]))
          return fail(outError, fn, instPc, "type operation requires a typed reference source");
        if (op == Op::TYPE_TEST || op == Op::IS_ABSENT) {
          if (role(inst.a) != RmodValueSlotRole::Ordinary || fn.regTypes[inst.a] != VmValueType::Bool)
            return fail(outError, fn, instPc, op == Op::IS_ABSENT
                ? "is_absent requires a boolean destination" : "type test requires a boolean destination");
        } else if (role(inst.a) == RmodValueSlotRole::Transport ||
                   fn.regTypes[inst.a] == VmValueType::TypeId ||
                   fn.regTypes[inst.a] == VmValueType::Cap) {
          return fail(outError, fn, instPc, "cast requires a typed value destination");
        }
        if (op == Op::CAST_NONNULL && inst.messageIndex >= module.stringPool.size())
          return fail(outError, fn, instPc, "cast null message string index is out of range");
        break;
      }
      case Op::I32_CONST:
      case Op::BOOL_CONST:
      case Op::CONST_TID:
        if (inst.a >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (op == Op::CONST_TID) {
          if (!expectRegType(inst.a, VmValueType::TypeId, "const.tid"))
            return false;
        } else {
          const auto context = op == Op::I32_CONST ? "i32_const" : "bool_const";
          if (!rejectTypeIdReg(inst.a, context) ||
              !rejectCapabilityReg(inst.a, context))
            return false;
        }
        break;
      // spec: VM-VER-021(1), VM-VER-021(2)
      case Op::PROVIDERS:
        if (inst.a >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (!expectRegType(inst.a, VmValueType::Array, "providers destination"))
          return false;
        if (!fn.importedTokenAt(instPc)) {
          const auto count = module.rmodTokens.empty() ? module.tokens.size() : module.rmodTokens.size();
          if (inst.uimm >= count)
            return fail(outError, fn, instPc, "invalid token index");
          const auto kind = module.rmodTokens.empty() ? module.tokens[inst.uimm].kind
                                                     : module.rmodTokens[inst.uimm].kind;
          if (kind != RmodTokenKind::Provision)
            return fail(outError, fn, instPc, "PROVIDERS requires a provision token");
        }
        break;
      // spec: VM-VER-017(6). The linker checks the exact task role.
      case Op::TASK_START: case Op::TASK_VIEW: case Op::TASK_ID: case Op::AWAIT:
        if (fn.regTypes.empty() || inst.a >= fn.regCount ||
            (op == Op::AWAIT ? inst.imm8 > 1 : inst.b >= fn.regCount))
          return fail(outError, fn, instPc, "invalid task register or await mode");
        if (!expectRegType(inst.a, op == Op::TASK_ID ? VmValueType::I32 : VmValueType::Object, "task operand") ||
            (op != Op::AWAIT && !expectRegType(inst.b, op == Op::TASK_START ? VmValueType::Handle : VmValueType::Object, "task source")))
          return false;
        break;
      // VM-FIBER-006(4): settlement authority can only occupy a capability slot.
      case Op::FIBER_PENDING: case Op::FIBER_FULFILL: case Op::FIBER_REJECT:
      case Op::FIBER_FORWARD_FAULT: case Op::FIBER_CLAIM: {
        const bool claim = inst.op == Op::FIBER_CLAIM || inst.op == Op::FIBER_FORWARD_FAULT;
        // VM-VER-015(11): low 16 bits use THROW's local code domain. Bit 16 selects an outstanding claim.
        if (inst.op == Op::FIBER_FORWARD_FAULT) {
          const auto code = inst.uimm & 0xffffu;
          const bool catalogue = code > 0 && code <= static_cast<uint32_t>(kLastTrapCode);
          const bool program = code >= kFirstProgramCodeOperand && code - kFirstProgramCodeOperand < module.rmodErrorCodes.size();
          if (inst.uimm > 0x1ffffu || (!catalogue && !program))
            return fail(outError, fn, instPc, "invalid FIBER_FORWARD_FAULT mode or error code");
        }
        if (fn.regTypes.empty() || inst.a >= fn.regCount || inst.b >= fn.regCount || (claim && inst.c >= fn.regCount))
          return fail(outError, fn, instPc, "invalid deferred task register");
        if ((fn.regTypes[claim ? inst.b : inst.a] != VmValueType::Object &&
             !expectRegType(claim ? inst.b : inst.a, VmValueType::I32, "deferred task id")) ||
            !expectRegType(claim ? inst.c : inst.b, VmValueType::Cap, "settlement capability") ||
            (claim && !expectRegType(inst.a, VmValueType::Bool, "claim result")))
          return false;
        break;
      }
      case Op::FIBER_REACT:
        if (inst.a >= fn.regCount || inst.b >= fn.regCount || inst.c >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reaction register");
        if (fn.regTypes.empty() || (fn.regTypes[inst.a] != VmValueType::Object &&
            !expectRegType(inst.a, VmValueType::I32, "reaction destination")) ||
            !expectRegType(inst.b, fn.regTypes[inst.a], "reaction source") ||
            !expectRegType(inst.c, VmValueType::Handle, "reaction closure"))
          return false;
        break;
      case Op::PROVIDER_CREATE:
        if (inst.a >= fn.regCount || inst.b >= fn.regCount || inst.c >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (!expectRegType(inst.a, VmValueType::Object, "provider_create destination") ||
            !expectRegType(inst.b, VmValueType::Array, "provider_create collection") ||
            !expectRegType(inst.c, VmValueType::I32, "provider_create index"))
          return false;
        break;
      case Op::STRING_CONST:
        if (inst.a >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (inst.uimm >= module.stringPool.size())
          return fail(outError, fn, instPc, "invalid string id");
        break;
      case Op::LD_LOCAL:
        if (inst.a >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (inst.b >= fn.localCount)
          return fail(outError, fn, instPc, "invalid local");
        if (!fn.regTypes.empty() && !fn.localTypes.empty() &&
            !requireMoveAgreement(
                fn.regTypes[inst.a],
                fn.regRoles.empty() ? RmodValueSlotRole::Ordinary
                                    : fn.regRoles[inst.a],
                fn.localTypes[inst.b],
                fn.localRoles.empty() ? RmodValueSlotRole::Ordinary
                                      : fn.localRoles[inst.b],
                "ld_local")) {
          return false;
        }
        break;
      case Op::ST_LOCAL:
        if (inst.b >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (inst.a >= fn.localCount)
          return fail(outError, fn, instPc, "invalid local");
        if (!fn.regTypes.empty() && !fn.localTypes.empty() &&
            !requireMoveAgreement(
                fn.localTypes[inst.a],
                fn.localRoles.empty() ? RmodValueSlotRole::Ordinary
                                      : fn.localRoles[inst.a],
                fn.regTypes[inst.b],
                fn.regRoles.empty() ? RmodValueSlotRole::Ordinary
                                    : fn.regRoles[inst.b],
                "st_local")) {
          return false;
        }
        break;
      // spec: VM-VER-010(4), OPCODE-010(1)
      case Op::GUARD: case Op::BR_TABLE: case Op::I32_TEST:
      case Op::TRY_ELEM: case Op::ELEM_AT: case Op::SET_OR_APPEND:
      case Op::TRY_UNIT: case Op::UNIT_CODE: {
        auto ordinary = [&](uint16_t reg) {
          return reg < fn.regTypes.size() &&
              (fn.regRoles.empty() || fn.regRoles[reg] == RmodValueSlotRole::Ordinary);
        };
        if (!ordinary(inst.a))
          return fail(outError, fn, instPc, "check requires an ordinary register");
        if (op == Op::I32_TEST) {
          if (!ordinary(inst.b) || fn.regTypes[inst.a] != VmValueType::Bool || fn.regTypes[inst.b] != VmValueType::I32)
            return fail(outError, fn, instPc, "i32_test requires bool destination and i32 source");
          break;
        }
        if (op == Op::BR_TABLE) {
          if (fn.regTypes[inst.a] != VmValueType::I32 || !inst.uimm || inst.uimm > 65535 ||
              (fn.code.size() - inst.nextPc) / 5 <= inst.uimm)
            return fail(outError, fn, instPc, "invalid branch table index or extent");
          for (uint32_t i = 0; i <= inst.uimm; ++i)
            if (fn.code[inst.nextPc + i * 5] != static_cast<uint8_t>(Op::BR))
              return fail(outError, fn, instPc, "branch table entry is not a branch");
          break;
        }
        if (op == Op::GUARD || op == Op::ELEM_AT || op == Op::SET_OR_APPEND) {
          if (inst.uimm >= module.sites.size() || !module.sites[inst.uimm].valid(module.stringPool) ||
              (op != Op::GUARD && (module.sites[inst.uimm].unpositioned || module.sites[inst.uimm].code != TrapCode::InvalidArray)))
            return fail(outError, fn, instPc, "invalid check site");
        }
        if (op == Op::GUARD) {
          if (fn.regTypes[inst.a] != VmValueType::Bool)
            return fail(outError, fn, instPc, "guard requires bool");
          break;
        }
        if (!ordinary(inst.b) || !ordinary(inst.c))
          return fail(outError, fn, instPc, "indexing requires ordinary registers");
        const bool set = op == Op::SET_OR_APPEND;
        const auto index = fn.regTypes[set ? inst.b : inst.c];
        if (index != VmValueType::F64 && (index != VmValueType::I32 || op == Op::UNIT_CODE))
          return fail(outError, fn, instPc, "invalid key type");
        if (op == Op::TRY_UNIT || op == Op::UNIT_CODE) {
          if (fn.regTypes[inst.b] != VmValueType::String ||
              fn.regTypes[inst.a] != (op == Op::TRY_UNIT ? VmValueType::String : VmValueType::F64))
            return fail(outError, fn, instPc, "invalid text or result type");
        } else {
          const auto value = set ? inst.c : inst.a;
          if (!isRefValueType(fn.regTypes[set ? inst.a : inst.b]) ||
              !rejectCapabilityReg(value, "indexed value") || !rejectTypeIdReg(value, "indexed value"))
            return fail(outError, fn, instPc, "invalid array or element register");
        }
        if (op == Op::TRY_UNIT || op == Op::TRY_ELEM) {
          const auto target = static_cast<int64_t>(inst.nextPc) + inst.imm;
          if (inst.a == inst.b || inst.a == inst.c || inst.nextPc >= fn.code.size() ||
              target < 0 || target >= static_cast<int64_t>(fn.code.size()) || !startsInstruction(target))
            return fail(outError, fn, instPc, "invalid optional read destination or edge");
          misses.add(inst);
        }
        break;
      }
      case Op::ARR_GET_I32: case Op::ARR_GET_F64:
      case Op::ARR_SET_I32: case Op::ARR_SET_F64:
      case Op::ARR_LEN_F64: {
        const bool set = inst.op == Op::ARR_SET_I32 || inst.op == Op::ARR_SET_F64;
        const bool length = inst.op == Op::ARR_LEN_F64;
        if (inst.a >= fn.regCount || inst.b >= fn.regCount || (!length && inst.c >= fn.regCount))
          return fail(outError, fn, instPc, "invalid array opcode register");
        const auto array = set ? inst.a : inst.b;
        auto ordinary = [&](uint16_t reg) {
          return fn.regRoles.empty() || fn.regRoles[reg] == RmodValueSlotRole::Ordinary;
        };
        if (fn.regTypes.empty() || !ordinary(array) || !isRefValueType(fn.regTypes[array]))
          // VM-VER-002(2): typed array operations require positive type evidence.
          return fail(outError, fn, instPc, "array opcode requires a typed array register");
        if (length) {
          if (!ordinary(inst.a) || fn.regTypes[inst.a] != VmValueType::F64)
            return fail(outError, fn, instPc, "array length requires an f64 destination");
        } else {
          const auto index = set ? inst.b : inst.c;
          const auto value = set ? inst.c : inst.a;
          const bool floating = inst.op == Op::ARR_GET_F64 || inst.op == Op::ARR_SET_F64;
          if (!ordinary(index) || fn.regTypes[index] != (floating ? VmValueType::F64 : VmValueType::I32))
            return fail(outError, fn, instPc, "array index register has the wrong kind");
          if ((!fn.regRoles.empty() && fn.regRoles[value] == RmodValueSlotRole::Transport) ||
              !rejectCapabilityReg(value, "array element") || !rejectTypeIdReg(value, "array element"))
            return fail(outError, fn, instPc, "array element requires a typed value register");
        }
        break;
      }
      case Op::I32_EQ:
      case Op::I32_NE:
        if (inst.a >= fn.regCount || inst.b >= fn.regCount || inst.c >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (!rejectTypeIdReg(inst.a, "binary op")) {
          return false;
        }
        if (!rejectCapabilityReg(inst.a, "binary op"))
          return false;
        if (!fn.regTypes.empty()) {
          const bool lhsTypeId = fn.regTypes[inst.b] == VmValueType::TypeId;
          const bool rhsTypeId = fn.regTypes[inst.c] == VmValueType::TypeId;
          if (lhsTypeId != rhsTypeId) {
            return fail(outError, fn, instPc, "binary op type-id operand mismatch");
          }
          if (fn.regTypes[inst.b] == VmValueType::Cap ||
              fn.regTypes[inst.c] == VmValueType::Cap) {
            return fail(outError, fn, instPc, "binary op does not compare capabilities");
          }
        }
        break;
      case Op::I32_ADD:
      case Op::I32_AND:
      case Op::I32_OR:
      case Op::I32_XOR:
      case Op::I32_SHL:
      case Op::I32_SHR:
      case Op::STR_EQ:
      case Op::I32_LT:
      case Op::BOOL_AND:
      case Op::BOOL_OR:
        if (inst.a >= fn.regCount || inst.b >= fn.regCount || inst.c >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (!rejectTypeIdReg(inst.a, "binary op") || !rejectTypeIdReg(inst.b, "binary op") ||
            !rejectTypeIdReg(inst.c, "binary op") || !rejectCapabilityReg(inst.a, "binary op") ||
            !rejectCapabilityReg(inst.b, "binary op") || !rejectCapabilityReg(inst.c, "binary op")) {
          return false;
        }
        break;
      case Op::BOOL_NOT:
      case Op::MOV:
        if (inst.a >= fn.regCount || inst.b >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (op != Op::MOV) {
          if (!rejectTypeIdReg(inst.a, "bool_not") || !rejectTypeIdReg(inst.b, "bool_not") ||
              !rejectCapabilityReg(inst.a, "bool_not") || !rejectCapabilityReg(inst.b, "bool_not")) {
            return false;
          }
        } else if (!fn.regTypes.empty() &&
                   !requireMoveAgreement(
                       fn.regTypes[inst.a],
                       fn.regRoles.empty() ? RmodValueSlotRole::Ordinary
                                           : fn.regRoles[inst.a],
                       fn.regTypes[inst.b],
                       fn.regRoles.empty() ? RmodValueSlotRole::Ordinary
                                           : fn.regRoles[inst.b],
                       "mov")) {
          return false;
        }
        break;
      case Op::CALL:
      case Op::CALL_WINDOW: {
        if (inst.a >= module.functions.size())
          return fail(outError, fn, instPc, "invalid function");
        // spec: VM-VER-018(2) — only the VM runs a
        // module's initializer, once per isolate.
        if (module.moduleInitialization && inst.a == module.moduleInitialization->initializer)
          return fail(outError, fn, instPc, "calls its module's initializer");
        const auto& callee = module.functions[inst.a];
        if (callee.argCount > callee.localCount)
          return fail(outError, fn, instPc, "invalid callee locals");
        if (static_cast<uint32_t>(op == Op::CALL_WINDOW ? inst.b : 1) + callee.argCount > fn.regCount)
          return fail(outError, fn, instPc, "invalid call args");
        if (op == Op::CALL_WINDOW && inst.c != kNoCallResult && inst.c >= fn.regCount)
          return fail(outError, fn, instPc, "invalid call destination");
        break;
      }
      case Op::CALL_IMPORT:
      case Op::CALL_IMPORT_WINDOW: {
        if (inst.a >= module.imports.size())
          return fail(outError, fn, instPc, "invalid import");
        const auto& imp = module.imports[inst.a];
        if (imp.kind != ModuleSymbolKind::Func)
          return fail(outError, fn, instPc, "invalid import kind");
        if (imp.sigIndex >= module.funcSigs.size())
          return fail(outError, fn, instPc, "invalid import signature");
        const auto& sig = module.funcSigs[imp.sigIndex];
        if (static_cast<uint32_t>(op == Op::CALL_IMPORT_WINDOW ? inst.b : 1) + sig.argCount > fn.regCount)
          return fail(outError, fn, instPc, "invalid import args");
        if (op == Op::CALL_IMPORT_WINDOW && inst.c != kNoCallResult && inst.c >= fn.regCount)
          return fail(outError, fn, instPc, "invalid call destination");
        break;
      }
      case Op::MAKE_IFACE: {
        // make_iface rd, objReg, exactIfaceTypeReg
        if (inst.a >= fn.regCount || inst.b >= fn.regCount || inst.c >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (!expectRegType(inst.a, VmValueType::Object, "make_iface destination") ||
            !expectRegType(inst.b, VmValueType::Object, "make_iface source") ||
            !expectRegType(inst.c, VmValueType::TypeId, "make_iface exact type")) {
          return false;
        }
        break;
      }
      case Op::CALL_ADAPTED: case Op::CALL_CLOSURE_WINDOW:
      case Op::CALL_IFACE_WINDOW:
      case Op::CALL_VIRT_WINDOW: {
        uint32_t count = 0;
        if (op == Op::CALL_ADAPTED || op == Op::CALL_CLOSURE_WINDOW) {
          // spec: VM-VER-008(2) — the loader holds the call to its
          // signature (VM-VER-019).
          const auto* site = findClosureSite(fn, instPc);
          if (!site)
            return fail(outError, fn, instPc, "closure window has no resolved site");
          count = site->argumentCount;
        } else {
          const auto* site = findReceiverSite(fn, instPc);
          if (!site)
            return fail(outError, fn, instPc, "method window has no resolved site");
          count = site->argumentCount;
          // spec: VM-VER-008(3), VM-CONF-005(1) — an interface call's flags 0
          // is a boxed receiver, flags 1 a raw one; a virtual call's flags 1 a
          // generic slot; bits 1 to 15 are reserved.
          if (inst.c > 1)
            return fail(outError, fn, instPc, "flags must be 0 or 1");
          if (op == Op::CALL_VIRT_WINDOW && inst.c == 1 && !validGenericVirtualSite(fn, instPc, inst.uimm))
            return fail(outError, fn, instPc, "generic call_virt has no resolved site");
        }
        if (!count || static_cast<uint32_t>(inst.a) + count > fn.regCount)
          return fail(outError, fn, instPc, "indirect call window exceeds the caller frame");
        if (inst.b != kNoCallResult && inst.b >= fn.regCount)
          return fail(outError, fn, instPc, "invalid indirect call destination");
        break;
      }
      case Op::CALL_NATIVE: {
        if (inst.a >= module.rmodImports.size() ||
            module.rmodImports[inst.a].kind != RmodImportKind::Native)
          return fail(outError, fn, instPc, "invalid native import");
        const auto& native = module.rmodImports[inst.a];
        const auto arity = native.signature.parameters.size() + native.native.receiverCount();
        if (inst.b != arity)
          return fail(outError, fn, instPc, "invalid native args");
        if (fn.regCount <= inst.b)
          return fail(outError, fn, instPc, "invalid native args");
        break;
      }
      case Op::CALL_INTRINSIC:
        // spec: INTRINSIC-002(5) — by name, whatever its arguments are.
        if (isRetiredIntrinsicId(inst.a))
          return fail(outError, fn, instPc, "retired intrinsic " + std::string(intrinsicName(inst.a)) +
                      " (" + std::to_string(inst.a) + "); recompile the module");
        if (fn.regCount <= inst.b)
          return fail(outError, fn, instPc, "invalid intrinsic args");
        if (const auto argumentCount = intrinsicArgumentCountFromId(inst.a)) {
          if (inst.b != *argumentCount)
            return fail(outError, fn, instPc, "invalid intrinsic args");
        } else {
          return fail(outError, fn, instPc, "invalid intrinsic");
        }
        // The special cases are the table's flags (caldril-contracts/intrinsics.json).
        // spec: VM-VER-018(1) — module state exists
        // only for a module that carries MODULE_INIT.
        if (intrinsicNeedsModuleInit(inst.a) && !module.moduleInitialization) {
          return fail(outError, fn, instPc, "module state intrinsic in a module without MODULE_INIT");
        }
        if (intrinsicIsOpcodeOnly(inst.a)) {
          const auto opcode = [&] {
            switch (static_cast<IntrinsicId>(inst.a)) {
              case IntrinsicId::Cast: return "CAST";
              case IntrinsicId::TypeTest: return "TYPE_TEST";
              case IntrinsicId::F64Remainder: return "F64_REM";
              case IntrinsicId::ProviderCreate: return "PROVIDER_CREATE";
              default: return "ISOLATE_SPAWN";
            }
          }();
          return fail(outError, fn, instPc,
                      std::string(intrinsicName(inst.a)) + " intrinsic must use " + opcode);
        }
        // spec: VM-TRAP-012(2) — a payload is a reference: a scalar can never
        // be smuggled in as a handle (item 4).
        if (const auto reg = intrinsicReferenceOperand(inst.a);
            reg && (fn.regTypes.size() <= *reg || !isRefValueType(fn.regTypes[*reg]))) {
          return fail(outError, fn, instPc,
                      std::string(intrinsicName(inst.a)) + " expects a reference-typed reg r" +
                          std::to_string(*reg));
        }
        if (const auto handles = intrinsicHandleRegisters(inst.a); handles != 0) {
          for (uint16_t reg = 0; reg < 32; ++reg) {
            if ((handles & (1u << reg)) != 0 &&
                !expectRegType(reg, VmValueType::Handle, intrinsicName(inst.a)))
              return false;
          }
        }
        // spec: VM-VER-009(3). The loader types every register of a module's functions.
        if (const auto* signature = intrinsicRegisterSignature(inst.a); signature && !fn.regTypes.empty()) {
          if (fn.regTypes.size() <= inst.b)
            return fail(outError, fn, instPc, std::string(intrinsicName(inst.a)) + " requires typed registers");
          for (uint16_t reg = 0; signature[reg]; ++reg) {
            if (signature[reg] == '-' || signature[reg] == '*')
              continue;
            const auto role = fn.regRoles.empty() ? RmodValueSlotRole::Ordinary : fn.regRoles[reg];
            if (role == RmodValueSlotRole::Transport)
              continue;
            const auto kind = signatureKind(signature[reg]);
            if (role != RmodValueSlotRole::Ordinary)
              return fail(outError, fn, instPc, std::string(intrinsicName(inst.a)) +
                              " expects an ordinary or transport reg r" + std::to_string(reg));
            if (isRefValueType(kind) && (fn.regTypes[reg] == VmValueType::Handle ||
                (kind == VmValueType::Handle && isRefValueType(fn.regTypes[reg]))))
              continue;
            if (!expectRegType(reg, kind, intrinsicName(inst.a)))
              return false;
          }
        }
        break;
      case Op::ISOLATE_SPAWN:
        if (fn.regCount < 4)
          return fail(outError, fn, instPc, "isolate spawn requires r0..r3");
        if (!expectRegType(0, VmValueType::Handle,
                           "isolate spawn destination") ||
            !expectRegType(1, VmValueType::Handle,
                           "isolate spawn closure") ||
            !expectRegType(2, VmValueType::Handle,
                           "isolate spawn arguments") ||
            !expectRegType(3, VmValueType::Handle,
                           "isolate spawn grant manifest")) {
          return false;
        }
        break;
      case Op::NEW_OBJ:
        if (inst.a >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (!expectRegType(inst.a, VmValueType::Object, "new_obj"))
          return false;
        if (!module.classLayouts.empty()) {
          if (inst.uimm >= module.classLayouts.size() ||
              !module.classLayouts[inst.uimm].isValid) {
            return fail(outError, fn, instPc, "invalid class type");
          }
        }
        break;
      case Op::LD_FIELD:
        if (inst.a >= fn.regCount || inst.b >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        break;
      case Op::ST_FIELD:
        if (inst.a >= fn.regCount || inst.c >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        break;
      case Op::LD_FIELD64:
        if (inst.a >= fn.regCount || inst.b >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (!fn.regTypes.empty() &&
            fn.regTypes[inst.a] != VmValueType::I64 &&
            fn.regTypes[inst.a] != VmValueType::F64) {
          return fail(outError, fn, instPc, "ld_field64 expects an i64 or f64 destination");
        }
        break;
      case Op::ST_FIELD64:
        if (inst.a >= fn.regCount || inst.c >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (!fn.regTypes.empty() &&
            fn.regTypes[inst.c] != VmValueType::I64 &&
            fn.regTypes[inst.c] != VmValueType::F64) {
          return fail(outError, fn, instPc, "st_field64 expects an i64 or f64 source");
        }
        break;
      case Op::LD_FIELD_WIDE:
        if (inst.a >= fn.regCount || inst.b >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        break;
      case Op::ST_FIELD_WIDE:
        if (inst.a >= fn.regCount || inst.c >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        break;
      case Op::F64_CONST: {
        if (inst.a >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (!fn.regTypes.empty() && fn.regTypes[inst.a] != VmValueType::F64)
          return fail(outError, fn, instPc, "constant destination kind does not match opcode");
        break;
      }
      case Op::BR: {
        const auto target = static_cast<int64_t>(inst.nextPc) + inst.imm;
        if (target < 0 || target >= static_cast<int64_t>(fn.code.size()))
          return fail(outError, fn, instPc, "invalid branch target");
        if (!startsInstruction(target))
          return fail(outError, fn, instPc, "branch target is inside an instruction");
        break;
      }
      case Op::BR_TRUE:
      case Op::BR_FALSE: {
        if (inst.a >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (!rejectTypeIdReg(inst.a, "branch") || !rejectCapabilityReg(inst.a, "branch"))
          return false;
        const auto target = static_cast<int64_t>(inst.nextPc) + inst.imm;
        if (target < 0 || target >= static_cast<int64_t>(fn.code.size()))
          return fail(outError, fn, instPc, "invalid branch target");
        if (!startsInstruction(target))
          return fail(outError, fn, instPc, "branch target is inside an instruction");
        break;
      }
      case Op::RET:
        if (inst.a >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        break;
      case Op::ENTER_FINALLY: {
        // ENTER_FINALLY stores a resume PC computed relative to the next PC.
        const auto target = static_cast<int64_t>(inst.nextPc) + inst.imm;
        if (target < 0 || target >= static_cast<int64_t>(fn.code.size()))
          return fail(outError, fn, instPc, "invalid resume target");
        if (!startsInstruction(target))
          return fail(outError, fn, instPc, "resume target is inside an instruction");
        break;
      }
      case Op::RETHROW_HANDLER: {
        const auto target = static_cast<int64_t>(inst.nextPc) + inst.imm;
        if (target < 0 || target >= static_cast<int64_t>(fn.code.size()))
          return fail(outError, fn, instPc, "invalid rethrow handler target");
        const auto isCatchHandler = std::binary_search(
            catchHandlerPcs.begin(), catchHandlerPcs.end(), static_cast<uint32_t>(target));
        if (!isCatchHandler)
          return fail(outError, fn, instPc, "rethrow target is not a catch handler");
        break;
      }
      case Op::THROW: {
        // spec: VM-TRAP-016(1) — a catalogue code 1..30, or 0x8000 + an
        // ERROR_CODES index of this module.
        const auto operand = static_cast<uint32_t>(inst.a);
        const bool catalogue = operand != 0 && operand <= static_cast<uint32_t>(kLastTrapCode);
        const bool program = operand >= kFirstProgramCodeOperand &&
            operand - kFirstProgramCodeOperand < module.rmodErrorCodes.size();
        if (!catalogue && !program)
          return fail(outError, fn, instPc, "THROW names no error code");
        break;
      }
      case Op::END_FINALLY:
        break;
      case Op::F64_ADD:
      case Op::F64_SUB:
      case Op::F64_MUL:
      case Op::F64_DIV:
      case Op::F64_REM:
      case Op::F64_EQ:
      case Op::F64_NE:
      case Op::F64_LT:
      case Op::F64_LE:
      case Op::F64_GT:
      case Op::F64_GE: {
        if (inst.a >= fn.regCount || inst.b >= fn.regCount || inst.c >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        const auto name = std::string_view(opName(op));
        const auto operand = VmValueType::F64;
        const bool comparison = name.ends_with("_EQ") || name.ends_with("_NE") ||
            name.ends_with("_LT") || name.ends_with("_LE") ||
            name.ends_with("_GT") || name.ends_with("_GE");
        if (!expectRegType(inst.a, comparison ? VmValueType::Bool : operand, opName(op)) ||
            !expectRegType(inst.b, operand, opName(op)) ||
            !expectRegType(inst.c, operand, opName(op)))
          return false;
        break;
      }
      case Op::F64_NEG:
      case Op::I32_TO_F64:
      case Op::I64_TO_F64:
      case Op::F64_TO_I32:
      {
        if (inst.a >= fn.regCount || inst.b >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (fn.regTypes.empty())
          break;
        // Destination and source kinds; an i32 source also accepts u8.
        struct Shape { VmValueType destination; VmValueType source; };
        const Shape shape = [&]() -> Shape {
          switch (op) {
            case Op::F64_NEG: return {VmValueType::F64, VmValueType::F64};
            case Op::I32_TO_F64: return {VmValueType::F64, VmValueType::I32};
            case Op::I64_TO_F64: return {VmValueType::F64, VmValueType::I64};
            case Op::F64_TO_I32: return {VmValueType::I32, VmValueType::F64};
            default: return {VmValueType::I64, VmValueType::F32};
          }
        }();
        const auto source = fn.regTypes[inst.b];
        const bool sourceOk = source == shape.source ||
            (shape.source == VmValueType::I32 && source == VmValueType::U8);
        // VM-VER-001: preserve the first failing operand's diagnostic.
        if (!expectRegType(inst.a, shape.destination, opName(op)))
          return false;
        if (!sourceOk) {
          return fail(outError, fn, instPc,
                      std::string(opName(op)) + " has a source reg of the wrong kind");
        }
        break;
      }
      case Op::F64_TO_I32_WRAP:
        if (!numericRegisters(VmValueType::I32, VmValueType::F64))
          return false;
        break;
      case Op::I32_SHR_U:
        if (!numericRegisters(VmValueType::I32, VmValueType::I32))
          return false;
        break;
      case Op::U32_TO_F64:
        if (!numericRegisters(VmValueType::F64, VmValueType::I32))
          return false;
        break;
      case Op::U8_WRAP:
        // spec: VM-VER-001(1) — any integer kind narrows to a byte.
        if (inst.a >= fn.regCount || inst.b >= fn.regCount)
          return fail(outError, fn, instPc, "invalid reg");
        if (!expectRegType(inst.a, VmValueType::U8, opName(op)))
          return false;
        if (!fn.regTypes.empty() && fn.regTypes[inst.b] != VmValueType::I32 &&
            fn.regTypes[inst.b] != VmValueType::U8 && fn.regTypes[inst.b] != VmValueType::I64) {
          return fail(outError, fn, instPc,
                      std::string(opName(op)) + " expects an integer source reg");
        }
        break;
    }

    // spec: VM-VER-015(1) — what writes or reads a
    // register keeps its kind, after
    // the opcode's own checks above.
    if (auto message = producerKindError(fn, inst))
      return fail(outError, fn, instPc, *message);
    if (notes) {
      if (notes->accepted.size() < 65536) notes->accepted.push_back(instPc);
      else notes->truncated = true;
    }
  }
  return misses.valid(fn, [notes](uint32_t at, uint16_t reg, bool killed) {
    if (notes) notes->note(at, reg, killed ? "miss: redefined" : "miss: unavailable");
  }) || fail(outError, fn, 0, "unproven register after an optional read miss");
}

} // namespace

bool verifyFunction(const ModuleImage& module, const VmFunction& fn, std::string* outError, LoadDetails* details) {
  return verifyFunctionInternal(module, fn, outError, details);
}

bool explainFunction(const ModuleImage& module, const VmFunction& fn,
                     std::string* error, VerificationNotes& notes) {
  return verifyFunctionInternal(module, fn, error, nullptr, &notes);
}

// Verify all functions in a module image.
// Returns true if all functions pass verification, false on first error.
bool verify(const ModuleImage& module, std::string* outError) {
  for (const auto& fn : module.functions) {
    if (!verifyFunctionInternal(module, fn, outError))
      return false;
  }
  return true;
}

} // namespace caldril::vm
