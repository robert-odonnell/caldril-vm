// Bytecode Emitter
//
// This file implements the bytecode builder that encodes VM instructions into
// their binary representation. The BytecodeBuilder class provides a fluent API
// for emitting instructions, managing labels for branches, and building the
// final bytecode function.

#include "support/bytecode_builder.h"

#include <cassert>
#include <limits>

namespace caldril::vm {

namespace {

constexpr uint32_t kUnboundLabel = std::numeric_limits<uint32_t>::max();

} // namespace

// Create a new label that can be bound later
LabelId BytecodeBuilder::newLabel() {
  labelOffsets_.push_back(kUnboundLabel);
  return LabelId{static_cast<uint32_t>(labelOffsets_.size() - 1)};
}

// Bind a label to the current bytecode position
void BytecodeBuilder::bind(LabelId label) {
  assert(label.index < labelOffsets_.size());
  assert(labelOffsets_[label.index] == kUnboundLabel);
  labelOffsets_[label.index] = static_cast<uint32_t>(code_.size());
}

// Constant loading instructions

// Emit an i32 constant instruction: i32_const rd, value
void BytecodeBuilder::emitI32Const(uint16_t rd, int32_t value) {
  emitOp(Op::I32_CONST);
  emitU16(rd);
  emitI32(value);
}

void BytecodeBuilder::emitF64ConstBits(uint16_t rd, uint64_t bits) {
  emitWideConstant(Op::F64_CONST, rd, bits);
}

void BytecodeBuilder::emitWideConstant(Op op, uint16_t rd, uint64_t bits) {
  emitOp(op);
  emitU16(rd);
  emitI32(static_cast<int32_t>(static_cast<uint32_t>(bits)));
  emitI32(static_cast<int32_t>(static_cast<uint32_t>(bits >> 32)));
}

void BytecodeBuilder::emitBoolConst(uint16_t rd, bool value) {
  emitOp(Op::BOOL_CONST);
  emitU16(rd);
  emitU8(static_cast<uint8_t>(value ? 1 : 0));
}

// Emit a string constant instruction: string_const rd, stringId
void BytecodeBuilder::emitStringConst(uint16_t rd, uint32_t sid) {
  emitOp(Op::STRING_CONST);
  emitU16(rd);
  emitU32(sid);
}

// Local variable access instructions

// Emit a local load instruction: ld_local rd, local
void BytecodeBuilder::emitLdLocal(uint16_t rd, uint16_t local) {
  emitOp(Op::LD_LOCAL);
  emitU16(rd);
  emitU16(local);
}

// Emit a local store instruction: st_local local, rs
void BytecodeBuilder::emitStLocal(uint16_t local, uint16_t rs) {
  emitOp(Op::ST_LOCAL);
  emitU16(local);
  emitU16(rs);
}

// Memory access instructions

// Store/Arena management instructions

// Arithmetic and logic instructions

// Emit an i32 add instruction: i32_add rd, ra, rb
void BytecodeBuilder::emitI32Add(uint16_t rd, uint16_t ra, uint16_t rb) {
  emitOp(Op::I32_ADD);
  emitU16(rd);
  emitU16(ra);
  emitU16(rb);
}

void BytecodeBuilder::emitI32TimesTen(uint16_t rd, uint16_t scratch) {
  emitI32Add(rd, rd, rd);
  emitMov(scratch, rd);
  emitI32Add(rd, rd, rd);
  emitI32Add(rd, rd, rd);
  emitI32Add(rd, rd, scratch);
}

void BytecodeBuilder::emitI32And(uint16_t rd, uint16_t ra, uint16_t rb) {
  emitOp(Op::I32_AND);
  emitU16(rd);
  emitU16(ra);
  emitU16(rb);
}

void BytecodeBuilder::emitI32Or(uint16_t rd, uint16_t ra, uint16_t rb) {
  emitOp(Op::I32_OR);
  emitU16(rd);
  emitU16(ra);
  emitU16(rb);
}

void BytecodeBuilder::emitI32Shl(uint16_t rd, uint16_t ra, uint16_t rb) {
  emitOp(Op::I32_SHL);
  emitU16(rd);
  emitU16(ra);
  emitU16(rb);
}

void BytecodeBuilder::emitI32Shr(uint16_t rd, uint16_t ra, uint16_t rb) {
  emitOp(Op::I32_SHR);
  emitU16(rd);
  emitU16(ra);
  emitU16(rb);
}

void BytecodeBuilder::emitI32Eq(uint16_t rd, uint16_t ra, uint16_t rb) {
  emitOp(Op::I32_EQ);
  emitU16(rd);
  emitU16(ra);
  emitU16(rb);
}

void BytecodeBuilder::emitI32Ne(uint16_t rd, uint16_t ra, uint16_t rb) {
  emitOp(Op::I32_NE);
  emitU16(rd);
  emitU16(ra);
  emitU16(rb);
}

void BytecodeBuilder::emitStrEq(uint16_t rd, uint16_t ra, uint16_t rb) {
  emitOp(Op::STR_EQ);
  emitU16(rd);
  emitU16(ra);
  emitU16(rb);
}

void BytecodeBuilder::emitI32Lt(uint16_t rd, uint16_t ra, uint16_t rb) {
  emitOp(Op::I32_LT);
  emitU16(rd);
  emitU16(ra);
  emitU16(rb);
}

void BytecodeBuilder::emitTernary(Op op, uint16_t rd, uint16_t ra, uint16_t rb) {
  emitOp(op);
  emitU16(rd);
  emitU16(ra);
  emitU16(rb);
}

void BytecodeBuilder::emitUnary(Op op, uint16_t rd, uint16_t ra) {
  emitOp(op);
  emitU16(rd);
  emitU16(ra);
}

void BytecodeBuilder::emitBoolNot(uint16_t rd, uint16_t ra) {
  emitOp(Op::BOOL_NOT);
  emitU16(rd);
  emitU16(ra);
}

void BytecodeBuilder::emitBoolAnd(uint16_t rd, uint16_t ra, uint16_t rb) {
  emitOp(Op::BOOL_AND);
  emitU16(rd);
  emitU16(ra);
  emitU16(rb);
}

void BytecodeBuilder::emitBoolOr(uint16_t rd, uint16_t ra, uint16_t rb) {
  emitOp(Op::BOOL_OR);
  emitU16(rd);
  emitU16(ra);
  emitU16(rb);
}

void BytecodeBuilder::emitMov(uint16_t rd, uint16_t rs) {
  emitOp(Op::MOV);
  emitU16(rd);
  emitU16(rs);
}

void BytecodeBuilder::emitCallNative(uint16_t importIndex, uint16_t arity) {
  emitOp(Op::CALL_NATIVE);
  emitU16(importIndex);
  emitU16(arity);
}

void BytecodeBuilder::emitCall(uint16_t funcId) {
  emitOp(Op::CALL);
  emitU16(funcId);
}

void BytecodeBuilder::emitCallImportWindow(uint16_t importIndex, uint16_t base, uint16_t result) {
  emitOp(Op::CALL_IMPORT_WINDOW);
  emitU16(importIndex);
  emitU16(base);
  emitU16(result);
}

void BytecodeBuilder::emitCallClosureWindow(uint16_t base, uint16_t result) {
  emitOp(Op::CALL_CLOSURE_WINDOW);
  emitU16(base);
  emitU16(result);
}

void BytecodeBuilder::emitMakeIface(uint16_t rd, uint16_t objReg, uint16_t exactIfaceTypeReg) {
  emitOp(Op::MAKE_IFACE);
  emitU16(rd);
  emitU16(objReg);
  emitU16(exactIfaceTypeReg);
}

void BytecodeBuilder::emitCallIfaceWindow(uint16_t base, uint16_t result, uint16_t flags, uint32_t ifaceMethodSlot) {
  emitOp(Op::CALL_IFACE_WINDOW);
  emitU16(base);
  emitU16(result);
  emitU16(flags);
  emitU32(ifaceMethodSlot);
}

void BytecodeBuilder::emitCallVirtWindow(uint16_t base, uint16_t result, uint16_t flags, uint32_t vtableSlot) {
  emitOp(Op::CALL_VIRT_WINDOW);
  emitU16(base);
  emitU16(result);
  emitU16(flags);
  emitU32(vtableSlot);
}

void BytecodeBuilder::emitIntrinsic(uint16_t id, uint16_t argCount) {
  emitOp(Op::CALL_INTRINSIC);
  emitU16(id);
  emitU16(argCount);
}

void BytecodeBuilder::emitProviders(uint16_t rd, uint32_t tokenIndex) {
  emitOp(Op::PROVIDERS);
  emitU16(rd);
  emitU32(tokenIndex);
}

void BytecodeBuilder::emitTypeOperation(Op op, uint16_t dest, uint16_t source, uint32_t messageIndex,
                                        uint32_t typeId) {
  assert(isTypedCast(op));
  emitOp(op);
  emitU16(dest);
  emitU16(source);
  emitU32(typeId);
  if (op == Op::CAST_NONNULL)
    emitU32(messageIndex);
}

void BytecodeBuilder::emitSomeBytes() {
  emitI32Const(1, 0);
  emitIntrinsic(static_cast<uint16_t>(IntrinsicId::BoolToString), 1);
  emitMov(1, 0);
  emitIntrinsic(static_cast<uint16_t>(IntrinsicId::StringToUtf8), 1);
}

void BytecodeBuilder::emitConstTid(uint16_t rd, uint32_t typeId) {
  emitOp(Op::CONST_TID);
  emitU16(rd);
  emitU32(typeId);
}

void BytecodeBuilder::emitNewObj(uint16_t rd, uint32_t typeId) {
  emitOp(Op::NEW_OBJ);
  emitU16(rd);
  emitU32(typeId);
}

void BytecodeBuilder::emitLdField(uint16_t rd, uint16_t ro, uint16_t fieldIndex) {
  emitOp(Op::LD_FIELD);
  emitU16(rd);
  emitU16(ro);
  emitU16(fieldIndex);
}

void BytecodeBuilder::emitStField(uint16_t ro, uint16_t fieldIndex, uint16_t rs) {
  emitOp(Op::ST_FIELD);
  emitU16(ro);
  emitU16(fieldIndex);
  emitU16(rs);
}

void BytecodeBuilder::emitBr(LabelId target) {
  emitOp(Op::BR);
  emitBranchPlaceholder(target);
}

void BytecodeBuilder::emitBrTrue(uint16_t cond, LabelId target) {
  emitOp(Op::BR_TRUE);
  emitU16(cond);
  emitBranchPlaceholder(target);
}

void BytecodeBuilder::emitBrFalse(uint16_t cond, LabelId target) {
  emitOp(Op::BR_FALSE);
  emitU16(cond);
  emitBranchPlaceholder(target);
}

void BytecodeBuilder::emitRet(uint16_t rs) {
  emitOp(Op::RET);
  emitU16(rs);
}

void BytecodeBuilder::emitThrow(uint16_t code) {
  emitOp(Op::THROW);
  emitU16(code);
}

void BytecodeBuilder::emitRethrowHandler(LabelId catchHandler) {
  emitOp(Op::RETHROW_HANDLER);
  emitBranchPlaceholder(catchHandler);
}

void BytecodeBuilder::emitEnterFinally(LabelId resumeTarget) {
  emitOp(Op::ENTER_FINALLY);
  emitBranchPlaceholder(resumeTarget);
}

void BytecodeBuilder::emitEndFinally() {
  emitOp(Op::END_FINALLY);
}

void BytecodeBuilder::patchLabels() {
  for (const auto& patch : patches_) {
    assert(patch.label.index < labelOffsets_.size());
    const auto target = labelOffsets_[patch.label.index];
    assert(target != kUnboundLabel);
    const auto rel = static_cast<int64_t>(target) - static_cast<int64_t>(patch.offset + 4);
    assert(rel >= std::numeric_limits<int32_t>::min());
    assert(rel <= std::numeric_limits<int32_t>::max());
    writeI32At(patch.offset, static_cast<int32_t>(rel));
  }
}

void BytecodeBuilder::emitOp(Op op) {
  emitU8(static_cast<uint8_t>(op));
}

void BytecodeBuilder::emitU8(uint8_t value) {
  code_.push_back(value);
}

void BytecodeBuilder::emitU16(uint16_t value) {
  code_.push_back(static_cast<uint8_t>(value & 0xFFu));
  code_.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
}

void BytecodeBuilder::emitI32(int32_t value) {
  const auto v = static_cast<uint32_t>(value);
  code_.push_back(static_cast<uint8_t>(v & 0xFFu));
  code_.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
  code_.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
  code_.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

void BytecodeBuilder::emitU32(uint32_t value) {
  code_.push_back(static_cast<uint8_t>(value & 0xFFu));
  code_.push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
  code_.push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
  code_.push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
}

void BytecodeBuilder::writeI32At(std::size_t offset, int32_t value) {
  const auto v = static_cast<uint32_t>(value);
  assert(offset + 4 <= code_.size());
  code_[offset] = static_cast<uint8_t>(v & 0xFFu);
  code_[offset + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
  code_[offset + 2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
  code_[offset + 3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

void BytecodeBuilder::emitBranchPlaceholder(LabelId label) {
  const auto offset = code_.size();
  emitI32(0);
  patches_.push_back(Patch{offset, label});
}

} // namespace caldril::vm
