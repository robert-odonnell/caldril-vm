// Bytecode Emitter
//
// This file provides the BytecodeBuilder class, which is used to generate
// VM bytecode programmatically. The emitter provides a fluent API for
// emitting instructions, managing labels for branches, and building the
// final bytecode function.
//
// Usage example:
//   BytecodeBuilder builder;
//   builder.emitI32Const(0, 42);  // Load 42 into r0
//   builder.emitRet(0);            // Return r0
//   auto fn = buildFunction("main", 1, 0, builder);

#pragma once
#include <cstdint>
#include <limits>
#include <vector>
#include "runtime/vm/vm_opcodes.h"

namespace caldril::vm {

// LabelId: Identifier for a branch target label
//
// Labels are created with newLabel() and bound to a specific bytecode
// position with bind(). The emitter tracks the label position and patches
// branch instructions during the patchLabels() phase.
struct LabelId {
  uint32_t index = 0;
};

// BytecodeBuilder: Builder for generating VM bytecode
//
// Provides methods for emitting all VM instructions. The builder manages:
// - The bytecode buffer (code_)
// - Label tracking and binding (labelOffsets_)
// - Branch target patching (patches_)
//
// Typical workflow:
// 1. Create labels for branch targets
// 2. Emit instructions (forward branches use unbound labels)
// 3. Bind labels to their target positions
// 4. Call patchLabels() to resolve all forward branches
// 5. Take the final bytecode with takeCode()
class BytecodeBuilder {
 public:
  // Create a new label that can be bound later
  LabelId newLabel();

  // Bind a label to the current bytecode position
  // All future references to this label will resolve to this position
  void bind(LabelId label);

  // === Constant loading ===

  void emitI32Const(uint16_t rd, int32_t value);
  void emitF64ConstBits(uint16_t rd, uint64_t bits);
  void emitBoolConst(uint16_t rd, bool value);
  void emitStringConst(uint16_t rd, uint32_t sid);

  // === Local variable access ===

  void emitLdLocal(uint16_t rd, uint16_t local);
  void emitStLocal(uint16_t local, uint16_t rs);

  // === Memory access and indirection ===


  // === Store/Arena management ===


  // === Arithmetic ===

  void emitI32Add(uint16_t rd, uint16_t ra, uint16_t rb);
  void emitI32TimesTen(uint16_t rd, uint16_t scratch);  // no instruction multiplies integers
  void emitI32And(uint16_t rd, uint16_t ra, uint16_t rb);
  void emitI32Or(uint16_t rd, uint16_t ra, uint16_t rb);
  void emitI32Shl(uint16_t rd, uint16_t ra, uint16_t rb);
  void emitI32Shr(uint16_t rd, uint16_t ra, uint16_t rb);

  // === Comparisons ===

  void emitI32Eq(uint16_t rd, uint16_t ra, uint16_t rb);
  void emitI32Ne(uint16_t rd, uint16_t ra, uint16_t rb);
  void emitStrEq(uint16_t rd, uint16_t ra, uint16_t rb);
  void emitI32Lt(uint16_t rd, uint16_t ra, uint16_t rb);

  // === Unary operations ===

  void emitBoolNot(uint16_t rd, uint16_t ra);
  void emitBoolAnd(uint16_t rd, uint16_t ra, uint16_t rb);
  void emitBoolOr(uint16_t rd, uint16_t ra, uint16_t rb);

  // Register-only instructions by opcode: rd, ra, rb and rd, ra.
  void emitTernary(Op op, uint16_t rd, uint16_t ra, uint16_t rb);
  void emitUnary(Op op, uint16_t rd, uint16_t ra);

  // === Move and calls ===

  void emitMov(uint16_t rd, uint16_t rs);
  void emitCall(uint16_t funcId);
  void emitCallNative(uint16_t importIndex, uint16_t arity);
  // A window call: its arguments from r1 and its result in r0 unless told otherwise.
  void emitCallImportWindow(uint16_t importIndex, uint16_t base = 1, uint16_t result = 0);
  void emitCallClosureWindow(uint16_t base = 1, uint16_t result = 0);

  // === Interface and virtual dispatch ===

  // Wrap object as interface value
  // rd: destination register for interface value
  // objReg: register containing the object to wrap
  // exactIfaceTypeReg: register containing the loader-owned interface type ID
  void emitMakeIface(uint16_t rd, uint16_t objReg, uint16_t exactIfaceTypeReg);

  // Dynamic dispatch through interface value
  // argCount: number of arguments (must be > 0)
  // ifaceReg: register containing interface value
  // flags: reserved for future use (must be 0)
  // ifaceMethodSlot: interface method slot index
  void emitCallIfaceWindow(uint16_t base, uint16_t result, uint16_t flags, uint32_t ifaceMethodSlot);

  // Dynamic dispatch through class vtable
  // argCount: number of arguments (must be > 0)
  // objReg: register containing object
  // flags: reserved for future use (must be 0)
  // vtableSlot: virtual table slot index
  void emitCallVirtWindow(uint16_t base, uint16_t result, uint16_t flags, uint32_t vtableSlot);

  // === Intrinsics ===

  void emitIntrinsic(uint16_t id, uint16_t argCount);

  // === Type and object operations ===

  void emitProviders(uint16_t rd, uint32_t tokenIndex);
  void emitConstTid(uint16_t rd, uint32_t typeId);
  void emitTypeOperation(Op op, uint16_t dest, uint16_t source, uint32_t messageIndex = 0,
                         uint32_t typeId = UINT32_MAX);  // the default is for a patch to resolve
  // r0 = the bytes of a short string, for a test that needs some array<u8>.
  void emitSomeBytes();
  void emitNewObj(uint16_t rd, uint32_t typeId = UINT32_MAX);  // the default is for a patch to resolve
  void emitLdField(uint16_t rd, uint16_t ro, uint16_t fieldIndex);
  void emitStField(uint16_t ro, uint16_t fieldIndex, uint16_t rs);

  // === Control flow ===

  // Unconditional branch to label
  void emitBr(LabelId target);

  // Branch if register is true/non-zero
  void emitBrTrue(uint16_t cond, LabelId target);

  // Branch if register is false/zero
  void emitBrFalse(uint16_t cond, LabelId target);

  // Return with value
  void emitRet(uint16_t rs);

  // === Exception handling ===

  // Throw exception with code
  void emitThrow(uint16_t code);

  // Rethrow current exception

  // Rethrow the exception caught by a specific lexical handler
  void emitRethrowHandler(LabelId catchHandler);

  // Enter a finally handler for normal control-flow
  // Resumes at resumeTarget after END_FINALLY
  // Typical pattern:
  //   emitEnterFinally(resume);
  //   emitBr(finallyHandler);
  void emitEnterFinally(LabelId resumeTarget);

  // End of finally clause
  void emitEndFinally();

  // === Finalization ===

  // Patch all branch targets to their bound label positions
  // Must be called after all labels are bound
  void patchLabels();

  // Accessors

  const std::vector<uint8_t>& code() const { return code_; }

  std::vector<uint8_t> takeCode() { return std::move(code_); }

  const std::vector<uint32_t>& labelOffsets() const { return labelOffsets_; }

 private:
  // Patch: Records a branch that needs to be patched
  struct Patch {
    std::size_t offset = 0;  // Offset of the branch operand in code_
    LabelId label{};          // Label to patch in
  };

  // Low-level emission functions

  void emitOp(Op op);
  void emitWideConstant(Op op, uint16_t rd, uint64_t bits);
  void emitU8(uint8_t value);
  void emitU16(uint16_t value);
  void emitI32(int32_t value);
  void emitU32(uint32_t value);
  void writeI32At(std::size_t offset, int32_t value);
  void emitBranchPlaceholder(LabelId label);

  std::vector<uint8_t> code_;           // Bytecode buffer
  std::vector<uint32_t> labelOffsets_;   // Label positions
  std::vector<Patch> patches_;           // Unresolved branches
};

} // namespace caldril::vm
