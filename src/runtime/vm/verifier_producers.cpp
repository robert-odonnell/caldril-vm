// What writes a typed register keeps its kind (// VM-VER-015). See the header.

#include "runtime/vm/verifier_producers.h"

#include <cctype>

#include "runtime/vm/memory/handles.h"
#include "runtime/vm/vm_opcodes.h"

namespace caldril::vm {

namespace {

const char* kindName(VmValueType kind) {
  switch (kind) {
    case VmValueType::I32: return "i32";
    case VmValueType::Bool: return "bool";
    case VmValueType::String: return "string";
    case VmValueType::Array: return "array";
    case VmValueType::Handle: return "handle";
    case VmValueType::Object: return "object";
    case VmValueType::TypeId: return "typeid";
    case VmValueType::Cap: return "cap";
    case VmValueType::U8: return "u8";
    case VmValueType::F32: return "f32";
    case VmValueType::I64: return "i64";
    case VmValueType::F64: return "f64";
  }
  return "unknown";
}

// The 32-bit scalars: what the i32 and bool opcodes write and read. An i32
// opcode runs u8 arithmetic, and reading f32 bits as an integer is a wrong
// value but not an unsafe one (VM-VER-012(6)).
bool isScalar32(VmValueType kind) {
  return kind == VmValueType::I32 || kind == VmValueType::Bool ||
      kind == VmValueType::U8 || kind == VmValueType::F32;
}

bool isWide(VmValueType kind) {
  return kind == VmValueType::I64 || kind == VmValueType::F64;
}

std::string lower(const char* name) {
  std::string text(name);
  for (auto& character : text)
    character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
  return text;
}

struct Registers {
  const VmFunction& fn;

  // A register held to its kind: declared, and neither a Transport staging
  // cell nor a GenericAbi cell.
  bool ordinary(uint16_t reg) const {
    if (reg >= fn.regTypes.size())
      return false;
    return fn.regRoles.empty() || reg >= fn.regRoles.size() ||
        fn.regRoles[reg] == RmodValueSlotRole::Ordinary;
  }
  VmValueType kind(uint16_t reg) const { return fn.regTypes[reg]; }
};

std::string writes(Op op, VmValueType kind) {
  return lower(opName(op)) + " cannot write " + kindName(kind) + " storage";
}

std::string reads(Op op, VmValueType kind) {
  return lower(opName(op)) + " cannot read " + kindName(kind) + " storage";
}

}  // namespace

std::optional<std::string> producerKindError(const VmFunction& fn, const DecodedInst& inst) {
  if (fn.regTypes.empty())
    return std::nullopt;
  const Registers regs{fn};
  const auto op = inst.op;

  // Whether `reg`, when it is held to its kind, passes `accepts`.
  auto destination = [&](uint16_t reg, bool (*accepts)(VmValueType)) -> std::optional<std::string> {
    if (regs.ordinary(reg) && !accepts(regs.kind(reg)))
      return writes(op, regs.kind(reg));
    return std::nullopt;
  };
  auto source = [&](uint16_t reg, bool (*accepts)(VmValueType)) -> std::optional<std::string> {
    if (regs.ordinary(reg) && !accepts(regs.kind(reg)))
      return reads(op, regs.kind(reg));
    return std::nullopt;
  };
  constexpr auto scalar32 = [](VmValueType kind) { return isScalar32(kind); };
  constexpr auto reference = [](VmValueType kind) { return isRefValueType(kind); };
  constexpr auto narrow = [](VmValueType kind) { return !isWide(kind); };
  // i32_eq and i32_ne also compare references (identity, and a test against
  // null) and two type ids or two tokens (VM-VER-006(2)); str_eq reads
  // strings through any reference register.
  constexpr auto equality = [](VmValueType kind) {
    return isScalar32(kind) || isRefValueType(kind) || kind == VmValueType::TypeId;
  };
  constexpr auto text = [](VmValueType kind) { return isScalar32(kind) || isRefValueType(kind); };

  switch (op) {
    // spec: VM-VER-015(2) — a constant writes 32-bit
    // scalar bits; a reference register takes only an absent
    // reference, 0 (undefined) or 4 (null).
    case Op::I32_CONST:
      if (regs.ordinary(inst.a) && isRefValueType(regs.kind(inst.a))) {
        if (!isAbsentHandle(inst.imm))
          return std::string("i32_const writes only 0 (undefined) or 4 (null) into ") +
              kindName(regs.kind(inst.a)) + " storage";
        return std::nullopt;
      }
      return destination(inst.a, scalar32);
    case Op::BOOL_CONST:
      return destination(inst.a, scalar32);

    // spec: VM-VER-015(3) — the i32 and bool families
    // write a 32-bit scalar and read 32-bit scalars.
    case Op::I32_ADD: 
    case Op::I32_AND: case Op::I32_OR: case Op::I32_XOR:
    case Op::I32_SHL: case Op::I32_SHR: case Op::I32_LT: 
    case Op::BOOL_AND: case Op::BOOL_OR:
      if (auto error = destination(inst.a, scalar32))
        return error;
      if (auto error = source(inst.b, scalar32))
        return error;
      return source(inst.c, scalar32);
    case Op::I32_EQ: case Op::I32_NE: case Op::STR_EQ:
      if (auto error = destination(inst.a, scalar32))
        return error;
      if (auto error = source(inst.b, op == Op::STR_EQ ? text : equality))
        return error;
      return source(inst.c, op == Op::STR_EQ ? text : equality);
    case Op::BOOL_NOT:
      if (auto error = destination(inst.a, scalar32))
        return error;
      return source(inst.b, scalar32);

    // spec: VM-VER-015(4) — a string constant and a
    // new object are references.
    case Op::STRING_CONST:
    case Op::NEW_OBJ:
      return destination(inst.a, reference);

    // spec: VM-VER-015(6) — a field access moves one 32-bit slot.
    case Op::LD_FIELD: return destination(inst.a, narrow);
    case Op::ST_FIELD: return source(inst.c, narrow);

    // spec: VM-VER-015(7) — a closure call's r0 may be typed: every site
    // names its signature (VM-VER-008(2)), and the loader holds a typed r0 to
    // the signature's result (VM-VER-019).
    default:
      return std::nullopt;
  }
}

}  // namespace caldril::vm
