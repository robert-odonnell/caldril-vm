// VM Bytecode Disassembler
//
// This file implements the disassembler that converts bytecode back into
// human-readable assembly format. This is useful for debugging, inspecting
// compiled code, and understanding how the VM interprets instructions.

#include "runtime/vm/vm_disasm.h"
#include "runtime/vm/error_codes.h"
#include "runtime/vm/source_number_format.h"
#include "runtime/vm/vm_traps.h"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>
#include <map>
#include "runtime/vm/vm_decode.h"
#include "runtime/vm/vm_opcodes.h"

namespace caldril::vm {

namespace {

// Format a value as a 4-digit hex string
std::string hexOffset(uint32_t value) {
  std::ostringstream out;
  out << std::hex << std::nouppercase << std::setw(4) << std::setfill('0') << value;
  return out.str();
}

// Format a branch target as a hex string with sign
// Handles both positive and negative offsets for branch instructions
std::string hexTarget(int64_t value) {
  std::ostringstream out;
  if (value < 0) {
    out << "-0x";
    value = -value;
  } else {
    out << "0x";
  }
  out << std::hex << std::nouppercase << std::setw(4) << std::setfill('0')
      << static_cast<uint64_t>(value);
  return out.str();
}

// Find the source span for a given program counter within a function
// Returns nullptr if no span information exists for this PC
// spec: VM-DIAG-005(1)
const SourceSpan* spanForPc(const VmFunction& fn, uint32_t pc) {
  for (const auto& entry : fn.debug.spans) {
    if (pc >= entry.pcStart && pc < entry.pcEnd)
      return &entry.span;
  }
  return nullptr;
}

// Format a source span as a human-readable "file:line:col" string
// Used for showing source location in disassembly output
std::string formatSpan(const SourceManager& sources, const SourceSpan& span) {
  std::ostringstream out;
  const auto& code = sources.sources[span.source];
  std::string_view name = "<source>";
  if (sources.strings && code.pathOrName)
    name = sources.strings->view(code.pathOrName);
  uint32_t line = 0;
  uint32_t col = 0;
  if (!code.lineStarts.empty()) {
    const auto it = std::upper_bound(code.lineStarts.begin(), code.lineStarts.end(), span.start);
    const auto index = static_cast<uint32_t>(
        it == code.lineStarts.begin() ? 0 : static_cast<uint32_t>(it - code.lineStarts.begin() - 1));
    line = index + 1;
    col = span.start - code.lineStarts[index] + 1;
  }
  out << name << ":" << line << ":" << col;
  return out.str();
}

// Extract a slot value from a decoded instruction
// Instructions encode operands in slots a, b, c - this returns the value for the given slot
uint16_t slotValue(const DecodedInst& inst, uint8_t slot) {
  switch (slot) {
    case 0: return inst.a;
    case 1: return inst.b;
    default: return inst.c;
  }
}

// Append a single operand to the disassembly output based on its kind
// Formats the operand appropriately (registers as "rN", locals as "lN", etc.)
// Increments slotIndex for multi-slot operands
void appendOperand(std::ostringstream& out, OperandKind kind, const DecodedInst& inst,
                   uint8_t& slotIndex) {
  switch (kind) {
    case OperandKind::ResultRegister:
      if (slotValue(inst, slotIndex) == kNoCallResult) {
        ++slotIndex;
        out << "void";
        break;
      }
      [[fallthrough]];
    case OperandKind::WindowBase:
    case OperandKind::Reg:
      out << "r" << slotValue(inst, slotIndex++);
      break;
    case OperandKind::Local:
      out << "l" << slotValue(inst, slotIndex++);
      break;
    case OperandKind::Func:
      out << "f" << slotValue(inst, slotIndex++);
      break;
    case OperandKind::Import:
      out << "i" << slotValue(inst, slotIndex++);
      break;
    case OperandKind::Intrinsic:
      out << slotValue(inst, slotIndex++);
      break;
    case OperandKind::ArgCount:
      out << slotValue(inst, slotIndex++);
      break;
    case OperandKind::FieldIndex:
      out << slotValue(inst, slotIndex++);
      break;
    case OperandKind::ImmI32:
      out << inst.imm;
      break;
    case OperandKind::ImmI64:
      if (inst.op == Op::F64_CONST) {
        const double value = std::bit_cast<double>(inst.imm64);
        out << (value == 0.0 && std::signbit(value) ? "-0" : formatSourceNumber(value));
      } else {
        out << inst.imm64;
      }
      break;
    case OperandKind::ImmU32:
      out << (inst.op == Op::CAST_NONNULL ? inst.messageIndex : inst.uimm);
      break;
    case OperandKind::ImmU8:
      out << static_cast<int>(inst.imm8 != 0);
      break;
    case OperandKind::ImmU16:
      out << slotValue(inst, slotIndex++);
      break;
    case OperandKind::FlagsU16:
      out << slotValue(inst, slotIndex++);
      break;
    case OperandKind::TypeId:
      out << "type " << inst.uimm;
      break;
    case OperandKind::TokenIndex:
      out << "t#" << inst.uimm;
      break;
    case OperandKind::BranchRel: {
      const auto target = static_cast<int64_t>(inst.nextPc) + inst.imm;
      out << (inst.imm >= 0 ? "+" : "") << inst.imm << " (-> " << hexTarget(target)
          << ")";
      break;
    }
    case OperandKind::IfaceMethodSlot:
      out << "imethod " << inst.uimm;
      break;
    case OperandKind::VtableSlot:
      out << "vmethod " << inst.uimm;
      break;
    case OperandKind::None:
      break;
  }
}

// Core implementation of the disassembler
// Decodes each instruction and produces human-readable assembly output
// Optionally includes source location information and token type details
// spec: VM-DIAG-005(1), VM-DIAG-005(2)
std::string disasmImpl(const VmFunction& fn, const ModuleImage* module,
                       const SourceManager* sources, const RmodFunctionBody* body = nullptr) {
  std::map<uint32_t, uint32_t> types;
  if (body) {
    for (const auto& patch : body->patches)
      if (patch.kind == RmodBodyPatchKind::ConstTid && patch.type.kind == RmodTypeReferenceKind::Closed)
        types.emplace(patch.destination.instructionOffset, patch.type.closedType.typeIndex);
  }
  std::ostringstream out;
  out << "vm.fn " << (fn.name.empty() ? "<anon>" : fn.name);
  
  // Show namespace if present
  if (!fn.namespacePath.empty() && module) {
    out << " ns[";
    for (std::size_t i = 0; i < fn.namespacePath.size(); ++i) {
      if (i > 0) out << ".";
      const auto sid = fn.namespacePath[i];
      if (sid.raw() < module->stringPool.size()) {
        out << module->stringPool[sid.raw()];
      } else {
        out << sid.raw();
      }
    }
    out << "]";
  }
  
  out << " regs=" << fn.regCount;
  out << " locals=" << fn.localCount;
  out << " bytes=" << fn.code.size();
  out << "\n";

  uint32_t pc = 0;
  while (pc < fn.code.size()) {
    const auto startPc = pc;
    DecodedInst inst{};
    DecodeError decodeError = DecodeError::None;
    if (!decodeInst(fn.code, pc, inst, decodeError)) {
      if (decodeError == DecodeError::InvalidOp) {
        out << "**** DISASM ERROR: invalid opcode 0x" << hexOffset(inst.opByte)
            << " at pc=0x" << hexOffset(startPc) << " (" << invalidOpText(inst.opByte) << ")\n";
        break;
      }
      out << "\n**** DISASM ERROR: truncated ";
      if (inst.opValid)
        out << opName(inst.op);
      else
        out << "instruction";
      out << " at pc=0x" << hexOffset(startPc) << "\n";
      return out.str();
    }
    if (const auto type = types.find(startPc); type != types.end())
      inst.uimm = type->second;
    const auto op = inst.op;
    if (sources) {
      if (const auto* span = spanForPc(fn, startPc)) {
        out << "; " << formatSpan(*sources, *span) << "\n";
      }
    }
    const auto& info = opInfo(op);
    out << hexOffset(startPc) << ": " << info.name;
    if (info.operandCount > 0) {
      out << " ";
      uint8_t slotIndex = 0;
      for (uint8_t i = 0; i < info.operandCount; ++i) {
        if (i > 0)
          out << ", ";
        appendOperand(out, info.operands[i], inst, slotIndex);
      }
    }
    if (op == Op::PROVIDERS && module && inst.uimm < module->tokens.size()) {
      out << " type=" << module->tokens[inst.uimm].serviceTypeId;
    }
    // spec: VM-DIAG-004(2) — THROW names its code.
    if (op == Op::THROW) {
      out << " ; " << (module ? codeOperandText(*module, static_cast<uint16_t>(inst.a))
                              : std::string(inst.a <= static_cast<uint16_t>(kLastTrapCode) && inst.a != 0
                                                ? trapCodeName(static_cast<TrapCode>(inst.a))
                                                : "error code"));
    }
    // The dispatching calls print their operands by kind; another opcode of
    // this layout packs flags beside its immediate.
    if (op == Op::FIBER_FORWARD_FAULT)
      out << ", flags=" << inst.c << ", uimm=" << inst.uimm;

    out << "\n";
  }

  return out.str();
}

} // namespace

// Disassemble a single VM function to human-readable format
// Includes source location information if a SourceManager is provided
std::string disasm(const VmFunction& fn, const SourceManager* sources) {
  return disasmImpl(fn, nullptr, sources);
}

// Disassemble a VM function with module context
// The ModuleImage is used to look up token type information for PROVIDERS instructions
std::string disasm(const VmFunction& fn, const ModuleImage& module,
                   const SourceManager* sources) {
  return disasmImpl(fn, &module, sources);
}

// Disassemble a module image: one summary line with its token count. The
// instructions are listed one function at a time (spec: VM-DIAG-006).
std::string disasm(const ModuleImage& image) {
  std::ostringstream out;
  out << "vm.module";
  out << " tokens=" << image.rmodTokens.size() << "\n";
  return out.str();
}

// spec: VM-VER-007(3). A file contains placeholders until link time.
std::string disasmRmodFunction(const ModuleImage& image, size_t index) {
  return disasmImpl(image.functions.at(index), &image, nullptr, &image.rmodFunctions.at(index).body);
}

} // namespace caldril::vm
