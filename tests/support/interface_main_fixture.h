#pragma once
// Runtime type operations over interface_call_fixture.h's module.

#include <cstdint>
#include <vector>

#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/vm_exec.h"
#include "support/interface_call_fixture.h"
#include "support/vm_test_helpers.h"

namespace caldril::vm::test {

constexpr uint16_t intrinsic(IntrinsicId id) { return static_cast<uint16_t>(id); }

// The fixture's module (two classes C and D, interfaces I and J; C lists both)
// with `main` replaced. Its registers: r0 to r3 are the call window (Handle and
// Transport, as both compilers' transport slots are); r4 a type id; r5 to r10 objects;
// r11 a bool; r12 and r13 i32.
struct Main {
  BytecodeBuilder code;
  std::vector<RmodBodyPatchSite> patches;

  // The next instruction names this type.
  void typeHere(uint32_t typeIndex) {
    RmodBodyPatchSite patch{};
    patch.kind = RmodBodyPatchKind::ConstTid;
    patch.destination = RmodOperandLocation{static_cast<uint32_t>(code.code().size()), 1};
    patch.type = test::ifaceClosed(typeIndex);
    patches.push_back(patch);
  }
  void constTid(uint16_t rd, uint32_t typeIndex) {
    typeHere(typeIndex);
    code.emitConstTid(rd, 0);
  }
  // CAST or TYPE_TEST of r`source` against the type, then into r0. The answer of a test goes
  // through r11, that of a cast through r14 or the scalar register `through`.
  void typeOperation(Op op, uint16_t source, uint32_t typeIndex, uint16_t through = 14) {
    if (op == Op::TYPE_TEST)
      through = 11;
    typeHere(typeIndex);
    patches.back().destination.operandOrdinal = 2;
    code.emitTypeOperation(op, through, source);
    code.emitMov(0, through);
  }
};

inline ModuleImage withMain(Main& main) {
  auto image = test::interfaceCallModule();
  main.code.patchLabels();
  auto& function = image.functions[0];
  function.regCount = 16;
  function.regTypes = {VmValueType::Handle, VmValueType::Handle, VmValueType::Handle,
                       VmValueType::Handle, VmValueType::TypeId, VmValueType::Object,
                       VmValueType::Object, VmValueType::Object, VmValueType::Object,
                       VmValueType::Object, VmValueType::Object, VmValueType::Bool,
                       VmValueType::I32, VmValueType::I32, VmValueType::Object, VmValueType::F64};
  // The call window is Transport, as both compilers' is (VM-VER-013(3)).
  function.regRoles.assign(function.regCount, RmodValueSlotRole::Ordinary);
  for (uint16_t r = 0; r < 4; ++r)
    function.regRoles[r] = RmodValueSlotRole::Transport;
  function.code = main.code.takeCode();
  function.labelOffsets = main.code.labelOffsets();
  auto& record = image.rmodFunctions[0];
  record.body.codeSize = static_cast<uint32_t>(function.code.size());
  record.body.patches = main.patches;
  record.body.indirectCalls.clear();
  return image;
}

inline VmExecResult run(const ModuleImage& module) {
  std::vector<ModuleImage> images{module};
  test::pinLinkerFixtures(images);
  return exec(images[0], 0);
}

// r5 = a C, r6 = another C, r7 and r8 = two boxes of r5 at J, r9 = a box of
// r6 at J, r10 = a box of r5 at I.
inline void makeObjectsAndBoxes(Main& main) {
  main.typeHere(test::kIfaceC);
  main.code.emitNewObj(5);
  main.typeHere(test::kIfaceC);
  main.code.emitNewObj(6);
  main.constTid(4, test::kIfaceJ);
  main.code.emitMakeIface(7, 5, 4);
  main.code.emitMakeIface(8, 5, 4);
  main.code.emitMakeIface(9, 6, 4);
  main.constTid(4, test::kIfaceI);
  main.code.emitMakeIface(10, 5, 4);
}

// Returns `failure` from main unless the bool in r0 is `expected`.
inline void expect(Main& main, bool expected, int32_t failure) {
  const auto pass = main.code.newLabel();
  main.code.emitMov(11, 0);
  if (expected)
    main.code.emitBrTrue(11, pass);
  else
    main.code.emitBrFalse(11, pass);
  main.code.emitI32Const(12, failure);
  main.code.emitRet(12);
  main.code.bind(pass);
}

// @equals_builtin<witness>(a, b) into r0.
inline void equals(Main& main, uint32_t witness, uint16_t a, uint16_t b) {
  main.constTid(4, witness);
  main.code.emitMov(1, 4);
  main.code.emitMov(2, a);
  main.code.emitMov(3, b);
  main.code.emitIntrinsic(intrinsic(IntrinsicId::EqualsBuiltin), 3);
}

// @hash_builtin<witness>(value) into r0.
inline void hash(Main& main, uint32_t witness, uint16_t value) {
  main.constTid(4, witness);
  main.code.emitMov(1, 4);
  main.code.emitMov(2, value);
  main.code.emitIntrinsic(intrinsic(IntrinsicId::HashBuiltin), 2);
}

}  // namespace caldril::vm::test
