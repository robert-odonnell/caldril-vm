#include <doctest.h>

#include <bit>
#include <cmath>
#include "runtime/vm/source_number_format.h"
#include <limits>
#include <string>
#include "support/bytecode_builder.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_decode.h"
#include "runtime/vm/vm_opcodes.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/memory/array_storage.h"
#include "support/test_services.h"
#include "support/vm_test_helpers.h"

namespace caldril::vm {

using test::buildFunction;
using test::buildModule;

TEST_CASE("source number formatting uses shortest digits and JavaScript notation boundaries") {
  CHECK(formatSourceNumber(-0.0) == "0");
  CHECK(formatSourceNumber(std::numeric_limits<double>::infinity()) == "Infinity");
  CHECK(formatSourceNumber(-std::numeric_limits<double>::infinity()) == "-Infinity");
  CHECK(formatSourceNumber(std::numeric_limits<double>::quiet_NaN()) == "NaN");
  CHECK(formatSourceNumber(1e-6) == "0.000001");
  CHECK(formatSourceNumber(1e-7) == "1e-7");
  CHECK(formatSourceNumber(1e20) == "100000000000000000000");
  CHECK(formatSourceNumber(1e21) == "1e+21");
  CHECK(formatSourceNumber(1000000000000000128.0) == "1000000000000000100");
  CHECK(formatSourceNumber(std::numeric_limits<double>::denorm_min()) == "5e-324");
  CHECK(formatSourceNumber(std::numeric_limits<double>::max()) == "1.7976931348623157e+308");
  CHECK(formatSourceNumber(std::nextafter(1e-6, 0.0)) == "9.999999999999997e-7");
  CHECK(formatSourceNumber(std::nextafter(1e21, 0.0)) == "999999999999999900000");
  CHECK(formatSourceNumber(-12.125) == "-12.125");
}


// spec: VM-TRAP-004(1)
TEST_CASE("exception protected ranges include their start and exclude their end") {
  for (bool inside : {false, true}) {
    BytecodeBuilder code;
    code.emitI32Const(0, 0);
    code.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail));
    code.emitI32Const(0, 42);
    code.emitRet(0);
    auto fn = buildFunction("half_open_region", 1, 0, code);
    fn.handlers = {{VmFunction::HandlerKind::Catch, 10, static_cast<uint16_t>(TrapCode::AssertFail)}};
    fn.tryRegions = {{inside ? 7u : 0u, inside ? 10u : 7u, 0, 1}};
    const auto result = exec(fn);
    CHECK(result.trapped == !inside);
    if (inside) CHECK(result.value == 42);
    else CHECK(result.code == TrapCode::AssertFail);
  }
}

// spec: VM-TRAP-004(3), VM-TRAP-006(3)
TEST_CASE("duplicate protected ranges share one finally and exceptional resumption does not reenter it") {
  BytecodeBuilder code;
  const auto start = code.newLabel();
  const auto innerEnd = code.newLabel();
  const auto outerEnd = code.newLabel();
  const auto cleanup = code.newLabel();
  const auto caught = code.newLabel();
  code.emitI32Const(3, 0);
  code.emitI32Const(1, 1);
  code.bind(start);
  code.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail));
  code.bind(innerEnd);
  code.emitI32Const(2, 99);
  code.bind(outerEnd);
  code.emitRet(2);
  code.bind(cleanup);
  code.emitI32Add(3, 3, 1);
  code.emitEndFinally();
  code.bind(caught);
  code.emitRet(3);
  auto fn = buildFunction("duplicate_finally", 4, 0, code);
  fn.handlers = {
      {VmFunction::HandlerKind::Finally, fn.labelOffsets[cleanup.index], 0},
      {VmFunction::HandlerKind::Catch, fn.labelOffsets[caught.index], static_cast<uint16_t>(TrapCode::AssertFail)}};
  const VmFunction::VmTryRegion inner{fn.labelOffsets[start.index], fn.labelOffsets[innerEnd.index], 0, 1};
  fn.tryRegions = {inner, inner,
      {fn.labelOffsets[start.index], fn.labelOffsets[outerEnd.index], 1, 1}};
  const auto result = exec(fn);
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 1);
}

// spec: VM-VER-012(7)
TEST_CASE("generic wide field access rejects reference high halves and either capability half") {
  for (const auto op : {Op::LD_FIELD_WIDE, Op::ST_FIELD_WIDE}) {
    for (int violation = 0; violation < 3; ++violation) {
      BytecodeBuilder code;
      code.emitNewObj(1, 1);
      if (op == Op::LD_FIELD_WIDE) code.emitTernary(op, 2, 1, 0);
      else code.emitTernary(op, 1, 0, 2);
      code.emitRet(0);
      auto module = buildModule({buildFunction("invalid_wide_layout", 3, 0, code)}, 0);
      module.classLayouts.resize(2);
      auto& layout = module.classLayouts[1];
      layout.isValid = true;
      layout.headerSlots = VmModule::kObjectHeaderSlots;
      layout.fieldCount = 2;
      layout.fieldIsRef = {0, static_cast<uint8_t>(violation == 0)};
      layout.fieldIsCapability = {static_cast<uint8_t>(violation == 1), static_cast<uint8_t>(violation == 2)};
      const auto result = exec(module, 0);
      CHECK(result.trapped);
      CHECK(result.code == TrapCode::TypeMismatch);
    }
  }
}

// spec: VM-EXEC-009(1)
TEST_CASE("relative branches calculate from their end and reject either out of bounds direction") {
  for (auto opcode : {Op::BR, Op::BR_TRUE, Op::BR_FALSE}) {
    for (int32_t displacement : {-1000, 1000}) {
      VmFunction fn;
      fn.name = "bad_relative_branch";
      fn.regCount = 1;
      fn.code.push_back(static_cast<uint8_t>(opcode));
      if (opcode != Op::BR) {
        fn.code.push_back(0);
        fn.code.push_back(0);
      }
      for (int shift : {0, 8, 16, 24}) fn.code.push_back(static_cast<uint8_t>(static_cast<uint32_t>(displacement) >> shift));
      // BR_TRUE needs a nonzero condition; the other two branches take with zero.
      BytecodeBuilder prefix;
      prefix.emitI32Const(0, opcode == Op::BR_TRUE ? 1 : 0);
      auto prefixFn = buildFunction("prefix", 1, 0, prefix);
      fn.code.insert(fn.code.begin(), prefixFn.code.begin(), prefixFn.code.end());
      const auto result = exec(fn);
      CHECK(result.trapped);
      CHECK(result.code == TrapCode::BadBranch);
    }
  }
}

// spec: INTRINSIC-CORE-001(1)
TEST_CASE("retired intrinsic 73 traps for every former token index") {
  for (int32_t index : {-1, 0, 123456}) {
    BytecodeBuilder code;
    code.emitI32Const(1, index);
    code.emitIntrinsic(73, 1);
    code.emitRet(0);
    const auto result = exec(buildModule({buildFunction("token_metadata", 2, 0, code)}, 0), 0);
    CHECK(result.trapped);
    CHECK(result.trapMsg.find("73") != std::string::npos);
  }
}

// spec: INTRINSIC-CORE-001(1), RMOD-SECTIONS-010(3)
TEST_CASE("retired intrinsic 73 cannot read a provision declaration") {
  BytecodeBuilder code;
  code.emitI32Const(1, 0);
  code.emitIntrinsic(73, 1);
  code.emitRet(0);
  std::vector<ModuleImage> images{buildModule({buildFunction("provision_intrinsic", 2, 0, code)}, 0)};
  LoadedProgram program;
  images[0].tokens.resize(1);
  images[0].tokens[0].kind = RmodTokenKind::Provision;
  std::string error;
  CHECK_FALSE(verify(images[0], &error));
  CHECK(error.find("73") != std::string::npos);
  CHECK_FALSE(loadProgram(images, program, &error));
  CHECK(error.find("missing provision type evidence") != std::string::npos);
}

// spec: INTRINSIC-CORE-009(6), INTRINSIC-CORE-010(3)
TEST_CASE("generic equality hashing and object conversion reject invalid exact witnesses") {
  for (auto intrinsic : {IntrinsicId::EqualsBuiltin, IntrinsicId::HashBuiltin,
                         IntrinsicId::ToObject}) {
    for (int32_t witness : {-1, 0, 123456}) {
      BytecodeBuilder code;
      code.emitI32Const(1, witness);
      code.emitI32Const(2, 0);
      code.emitI32Const(3, 0);
      code.emitIntrinsic(static_cast<uint16_t>(intrinsic),
          intrinsic == IntrinsicId::EqualsBuiltin ? 3 : 2);
      code.emitRet(0);
      const auto result = exec(buildModule({buildFunction("bad_witness", 4, 0, code)}, 0), 0);
      CHECK(result.trapped);
      CHECK(result.code == TrapCode::TypeMismatch);
    }
  }
}

// spec: VM-PORT-007(1), VM-PORT-007(3)
TEST_CASE("mailbox creation accepts both capacity boundaries and rejects values outside them") {
  for (const int32_t capacity : {-1, 0, 1, 65536, 65537}) {
    BytecodeBuilder code;
    code.emitI32Const(1, capacity);
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::MailboxCreate), 1);
    code.emitRet(0);
    const auto result = exec(buildFunction("capacity", 2, 0, code));
    const bool valid = capacity >= 1 && capacity <= 65536;
    CHECK(result.trapped == !valid);
    if (valid) CHECK(result.value != 0);
    else CHECK(result.code == TrapCode::InvalidCallArgs);
  }
}

// spec: VM-PORT-004(3), VM-PORT-005(3), VM-PORT-006(1), VM-PORT-008(2)
TEST_CASE("mailbox operations enforce attenuated rights before accessing payload or waiting") {
  for (const auto operation : {IntrinsicId::MailboxSend, IntrinsicId::MailboxReceive,
                               IntrinsicId::MailboxClose,
                               IntrinsicId::MailboxAttenuate}) {
    BytecodeBuilder code;
    code.emitI32Const(1, 1);
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::MailboxCreate), 1);
    code.emitMov(1, 0);
    code.emitI32Const(2, 0);
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::MailboxAttenuate), 2);
    code.emitMov(1, 0);
    code.emitI32Const(2, operation == IntrinsicId::MailboxAttenuate ? 1 : 0);
    code.emitIntrinsic(static_cast<uint16_t>(operation),
                       operation == IntrinsicId::MailboxSend || operation == IntrinsicId::MailboxAttenuate ? 2 : 1);
    code.emitRet(0);
    const auto result = exec(buildFunction("rights", 3, 0, code));
    CHECK(result.trapped);
    CHECK(result.code == (operation == IntrinsicId::MailboxAttenuate
                           ? TrapCode::CapabilityWidening : TrapCode::InvalidCapability));
  }
}

// spec: VM-CAP-001(2)
TEST_CASE("an empty grant set computes but grant lookup cannot reach any reserved world service") {
  for (int32_t service = 1; service <= 5; ++service) {
    BytecodeBuilder code;
    code.emitI32Const(1, service);
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::GrantRights), 1);
    code.emitRet(0);
    const auto result = exec(buildFunction("rights", 2, 0, code));
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 0);
    BytecodeBuilder lookup;
    lookup.emitI32Const(1, service);
    lookup.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::GrantLookup), 1);
    lookup.emitRet(0);
    const auto denied = exec(buildFunction("lookup", 2, 0, lookup));
    CHECK(denied.trapped);
    CHECK(denied.code == TrapCode::GrantMissing);
  }
}

// spec: VM-EXEC-007(1), VM-EXEC-010(1), VM-EXEC-010(2), VM-TRAP-008(2), VM-DIAG-007(2)
TEST_CASE("invalid intrinsic windows and register operands report named runtime traps") {
  for (int variant = 0; variant != 5; ++variant) {
    BytecodeBuilder code;
    if (variant == 0) code.emitIntrinsic(65535, 0);
    if (variant == 1) code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::Assert), 0);
    if (variant == 2) code.emitI32Const(1, 7);
    if (variant == 3) code.emitRet(1);
    if (variant == 4) code.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail));
    code.emitRet(0);
    const auto result = exec(buildFunction("bad_operand", 1, 0, code));
    REQUIRE(result.trapped);
    const auto expected = variant == 0 ? TrapCode::InvalidIntrinsic
        : variant == 1 ? TrapCode::InvalidCallArgs
        : variant == 4 ? TrapCode::AssertFail : TrapCode::InvalidReg;
    CHECK(result.code == expected);
    CHECK(result.trapMsg.starts_with("vm.trap: "));
    CHECK(result.trapMsg.find(" at pc=0x") != std::string::npos);
    if (variant == 4) CHECK(result.trapMsg.find("assert failed") != std::string::npos);
  }
}

// spec: VM-VAL-001(2)
TEST_CASE("register moves and scalar locals preserve every bit of a full cell") {
  BytecodeBuilder code;
  constexpr uint64_t bits = 0x12345678FEDCBA98ULL;
  code.emitF64ConstBits(0, bits);
  code.emitMov(1, 0);
  code.emitStLocal(0, 1);
  code.emitF64ConstBits(1, 0);
  code.emitLdLocal(2, 0);
  code.emitTernary(Op::F64_EQ, 3, 2, 0);
  code.emitRet(3);
  const auto result = exec(buildFunction("cell_copy", 4, 1, code));
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 1);
}

// spec: VM-VAL-001(3)
TEST_CASE("every 32-bit consumer reads a cell's low half beside stale high bits") {
  BytecodeBuilder code;
  code.emitF64ConstBits(0, 0xDEADBEEF00000007ULL);
  code.emitF64ConstBits(1, 0xFEEDFACE00000001ULL);
  code.emitI32Add(2, 0, 1);  // 8
  code.emitNewObj(3, 1);
  code.emitStField(3, 0, 0);
  code.emitLdField(4, 3, 0);
  code.emitI32Add(2, 2, 4);  // 15
  code.emitI32Const(4, 7);
  code.emitI32Eq(4, 4, 0);
  code.emitBoolAnd(4, 4, 1);
  code.emitI32Add(2, 2, 4);  // 16
  code.emitF64ConstBits(1, 0xFEEDFACE00000000ULL);
  const auto done = code.newLabel();
  code.emitBrFalse(1, done);
  code.emitI32Const(2, -1);
  code.bind(done);
  code.emitRet(2);
  auto module = buildModule({buildFunction("low_half", 5, 0, code)}, 0);
  module.classLayouts.resize(2);
  auto& layout = module.classLayouts[1];
  layout.isValid = true;
  layout.headerSlots = VmModule::kObjectHeaderSlots;
  layout.fieldCount = 1;
  layout.fieldIsRef = {0};
  const auto result = exec(module, 0);
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 16);
}

// spec: VM-VAL-001(2), VM-LAYOUT-003(5), VM-VER-012(5)
TEST_CASE("wide object fields put the low word first and reject reference flagged halves") {
  for (const int referenceSlot : {-1, 0, 1}) {
    BytecodeBuilder code;
    code.emitNewObj(0, 1);
    code.emitF64ConstBits(1, 0x1234567876543210ULL);
    code.emitTernary(Op::ST_FIELD64, 0, 0, 1);
    code.emitLdField(2, 0, 0);
    code.emitLdField(3, 0, 1);
    code.emitI32Const(4, 0x76543210);
    code.emitI32Eq(2, 2, 4);
    code.emitI32Const(4, 0x12345678);
    code.emitI32Eq(3, 3, 4);
    code.emitBoolAnd(4, 2, 3);
    code.emitRet(4);
    auto module = buildModule({buildFunction("wide_layout", 5, 0, code)}, 0);
    module.classLayouts.resize(2);
    auto& layout = module.classLayouts[1];
    layout.isValid = true;
    layout.headerSlots = VmModule::kObjectHeaderSlots;
    layout.fieldCount = 2;
    layout.fieldIsRef = {0, 0};
    if (referenceSlot >= 0) layout.fieldIsRef[referenceSlot] = 1;
    const auto result = exec(module, 0);
    CHECK(result.trapped == (referenceSlot >= 0));
    if (referenceSlot >= 0) CHECK(result.code == TrapCode::TypeMismatch);
    else CHECK(result.value == 1);
  }
}

namespace {

using BinaryEmitter = void (BytecodeBuilder::*)(uint16_t, uint16_t, uint16_t);

VmExecResult executeBinary(int32_t lhs, int32_t rhs, BinaryEmitter emit) {
  BytecodeBuilder builder;
  builder.emitI32Const(0, lhs);
  builder.emitI32Const(1, rhs);
  (builder.*emit)(2, 0, 1);
  builder.emitRet(2);
  return exec(buildFunction("main", 3, 0, builder));
}

VmExecResult executeOp(Op op, int32_t value) {
  BytecodeBuilder builder;
  builder.emitI32Const(0, value);
  builder.emitUnary(op, 1, 0);
  builder.emitRet(1);
  return exec(buildFunction("main", 2, 0, builder));
}

// Runs `op` over 64-bit cells and returns 1 when the result has the bits of
// `expected`, since a program's exit value is 32-bit. An object's two slots
// show the halves, so a NaN is compared too.
VmExecResult executeWide(Op op, uint64_t lhs, std::optional<uint64_t> rhs, uint64_t expected) {
  BytecodeBuilder builder;
  builder.emitF64ConstBits(0, lhs);
  if (rhs) {
    builder.emitF64ConstBits(1, *rhs);
    builder.emitTernary(op, 2, 0, 1);
  } else {
    builder.emitUnary(op, 2, 0);
  }
  builder.emitNewObj(3, 1);
  builder.emitTernary(Op::ST_FIELD64, 3, 0, 2);
  for (uint16_t half = 0; half < 2; ++half) {
    builder.emitLdField(4, 3, half);
    builder.emitI32Const(5, static_cast<int32_t>(expected >> (32 * half)));
    builder.emitI32Eq(static_cast<uint16_t>(6 + half), 4, 5);
  }
  builder.emitBoolAnd(0, 6, 7);
  builder.emitRet(0);
  auto module = buildModule({buildFunction("main", 8, 0, builder)}, 0);
  module.classLayouts.resize(2);
  auto& layout = module.classLayouts[1];
  layout.isValid = true;
  layout.headerSlots = VmModule::kObjectHeaderSlots;
  layout.fieldCount = 2;
  layout.fieldIsRef = {0, 0};
  return exec(module, 0);
}

uint64_t f64Bits(double value) {
  return std::bit_cast<uint64_t>(value);
}

constexpr uint32_t kObjectRuntimeType = 1;
constexpr uint32_t kBaseRuntimeType = 2;
constexpr uint32_t kDerivedRuntimeType = 3;
constexpr uint32_t kOtherRuntimeType = 4;
constexpr uint32_t kSupportedInterfaceRuntimeType = 5;
constexpr uint32_t kOtherInterfaceRuntimeType = 6;
constexpr uint32_t kMissingRuntimeType = 7;

void addRuntimeTypeMetadata(ModuleImage& module) {
  // Keep an in-range, absent layout slot to prove that a sparse metadata hole
  // is not accepted as a runtime type witness.
  module.classLayouts.resize(kMissingRuntimeType + 1);
  module.typeIsRef.assign(kOtherInterfaceRuntimeType + 1, 1);
  for (const auto typeId : {
           kObjectRuntimeType,
           kBaseRuntimeType,
           kDerivedRuntimeType,
           kOtherRuntimeType}) {
    auto& layout = module.classLayouts[typeId];
    layout.isValid = true;
    layout.headerSlots = VmModule::kObjectHeaderSlots;
    layout.fieldCount = 0;
  }

  module.classVtables.resize(kOtherInterfaceRuntimeType + 1);
  module.classVtables[kObjectRuntimeType].isValid = true;
  module.classVtables[kObjectRuntimeType].baseTypeId = 0;
  module.classVtables[kBaseRuntimeType].isValid = true;
  module.classVtables[kBaseRuntimeType].baseTypeId = kObjectRuntimeType;
  module.classVtables[kDerivedRuntimeType].isValid = true;
  module.classVtables[kDerivedRuntimeType].baseTypeId = kBaseRuntimeType;
  module.classVtables[kOtherRuntimeType].isValid = true;
  module.classVtables[kOtherRuntimeType].baseTypeId = kObjectRuntimeType;

  module.interfaces.push_back(
      ModuleInterfaceSpec{kSupportedInterfaceRuntimeType});
  module.interfaces.push_back(
      ModuleInterfaceSpec{kOtherInterfaceRuntimeType});
  module.classItables.resize(kOtherInterfaceRuntimeType + 1);
  auto& derivedInterfaces = module.classItables[kDerivedRuntimeType];
  derivedInterfaces.isValid = true;
  derivedInterfaces.entries.push_back(
      ModuleClassItableEntry{kSupportedInterfaceRuntimeType, 0, 0});

  // A runtime type witness is a type ID, never an index into this table.
  module.tokens.resize(kOtherInterfaceRuntimeType + 1);
  module.tokens[kSupportedInterfaceRuntimeType].serviceTypeId =
      kOtherInterfaceRuntimeType;
}

// Runs function 0 of a module without RMOD records. Such a module cannot patch the type operand
// of a TYPE_TEST or a CAST, so the loader takes a body without one and the function goes in after.
VmExecResult execAfterLoad(ModuleImage module) {
  BytecodeBuilder empty;
  empty.emitI32Const(0, 0);
  empty.emitRet(0);
  auto probe = std::exchange(module.functions[0], buildFunction("probe", 1, 0, empty));
  std::vector<ModuleImage> images{std::move(module)};
  LoadedProgram program;
  std::string error;
  REQUIRE_MESSAGE(loadProgram(images, program, &error), error);
  images[0].functions[0] = std::move(probe);
  return exec(program, FuncRef{0, 0});
}

VmExecResult executeRuntimeTypeOperation(
    Op operation,
    uint32_t targetType,
    uint32_t sourceType,
    bool sourceIsNull = false) {
  BytecodeBuilder builder;
  if (sourceIsNull) {
    builder.emitLdLocal(2, 0);
  } else {
    builder.emitNewObj(2, sourceType);
  }
  builder.emitTypeOperation(operation, 0, 2, 0, targetType);
  builder.emitRet(0);

  auto fn = buildFunction("runtime_type", 4, sourceIsNull ? 1 : 0, builder);
  fn.regTypes = {
      operation == Op::TYPE_TEST ? VmValueType::Bool : VmValueType::Object,
      VmValueType::TypeId,
      VmValueType::Object,
      VmValueType::TypeId};
  if (sourceIsNull)
    fn.localTypes = {VmValueType::Object};

  auto module = buildModule({fn}, 0);
  addRuntimeTypeMetadata(module);
  return execAfterLoad(std::move(module));
}

VmExecResult executeInterfaceCastThen(
    Op second,
    uint32_t secondTargetType) {
  BytecodeBuilder builder;
  builder.emitNewObj(2, kDerivedRuntimeType);
  builder.emitTypeOperation(Op::CAST, 2, 2, 0, kSupportedInterfaceRuntimeType);
  builder.emitTypeOperation(second, 0, 2, 0, secondTargetType);
  builder.emitRet(0);

  auto fn = buildFunction("interface_round_trip", 4, 0, builder);
  fn.regTypes = {
      second == Op::TYPE_TEST ? VmValueType::Bool : VmValueType::Object,
      VmValueType::TypeId,
      VmValueType::Object,
      VmValueType::TypeId};
  auto module = buildModule({fn}, 0);
  addRuntimeTypeMetadata(module);
  return execAfterLoad(std::move(module));
}

VmExecResult executeMakeInterface(
    uint32_t interfaceType,
    bool testUnwrappedBaseType) {
  BytecodeBuilder builder;
  builder.emitNewObj(2, kDerivedRuntimeType);
  builder.emitConstTid(4, interfaceType);
  builder.emitMakeIface(5, 2, 4);
  if (testUnwrappedBaseType) {
    builder.emitTypeOperation(Op::TYPE_TEST, 0, 5, 0, kBaseRuntimeType);
    builder.emitRet(0);
  } else {
    builder.emitRet(5);
  }

  auto fn = buildFunction("make_interface", 6, 0, builder);
  fn.regTypes = {
      testUnwrappedBaseType ? VmValueType::Bool : VmValueType::Object,
      VmValueType::TypeId,
      VmValueType::Object,
      VmValueType::TypeId,
      VmValueType::TypeId,
      VmValueType::Object};
  auto module = buildModule({fn}, 0);
  addRuntimeTypeMetadata(module);
  return execAfterLoad(std::move(module));
}

VmExecResult executeMakeInterfaceFromNull() {
  BytecodeBuilder builder;
  builder.emitConstTid(1, kMissingRuntimeType);
  builder.emitMakeIface(0, 2, 1);
  builder.emitRet(0);

  auto fn = buildFunction("make_null_interface", 3, 0, builder);
  fn.regTypes = {
      VmValueType::Object,
      VmValueType::TypeId,
      VmValueType::Object};
  auto module = buildModule({fn}, 0);
  addRuntimeTypeMetadata(module);
  return execAfterLoad(std::move(module));
}

VmExecResult executeMakeInterfaceFromInterface() {
  BytecodeBuilder builder;
  builder.emitNewObj(2, kDerivedRuntimeType);
  builder.emitConstTid(4, kSupportedInterfaceRuntimeType);
  builder.emitMakeIface(5, 2, 4);
  builder.emitMakeIface(0, 5, 4);
  builder.emitI32Eq(1, 0, 5);
  builder.emitRet(1);

  auto fn = buildFunction("rewrap_interface", 6, 0, builder);
  fn.regTypes = {
      VmValueType::Object,
      VmValueType::Bool,
      VmValueType::Object,
      VmValueType::TypeId,
      VmValueType::TypeId,
      VmValueType::Object};
  auto module = buildModule({fn}, 0);
  addRuntimeTypeMetadata(module);
  return execAfterLoad(std::move(module));
}

enum class RmodReferenceSource {
  String,
  Array,
  Function };

ModuleImage rmodReferenceModule(
    RmodReferenceSource source,
    uint32_t targetTypeIndex,
    Op operation) {
  constexpr uint32_t i32Index = 0;
  constexpr uint32_t closureIndex = 6;

  ModuleImage module;
  module.stringPool = {
      "reference.types", "hello", "result", "Closure", "reference_test",
      "closure_body"};
  module.moduleNameSid = 0;
  auto addBuiltIn = [&](RmodBuiltInType kind) {
    RmodTypeRecord type{};
    type.kind = RmodTypeKind::BuiltIn;
    type.builtInKind = kind;
    module.rmodTypes.push_back(type);
  };
  addBuiltIn(RmodBuiltInType::Int32);
  addBuiltIn(RmodBuiltInType::String);
  addBuiltIn(RmodBuiltInType::Object);
  addBuiltIn(RmodBuiltInType::Handle);
  RmodTypeRecord array{};
  array.kind = RmodTypeKind::Array;
  array.element = RmodClosedTypeUse{
      i32Index, RmodNullability::NonNullable};
  module.rmodTypes.push_back(array);
  RmodTypeRecord function{};
  function.kind = RmodTypeKind::Function;
  function.returnType = RmodClosedTypeUse{
      i32Index, RmodNullability::NonNullable};
  module.rmodTypes.push_back(function);
  auto addNominal = [&](uint32_t nameSid) {
    RmodTypeRecord type{};
    type.kind = RmodTypeKind::Nominal;
    type.moduleIdentitySid = 0;
    type.nameSid = nameSid;
    module.rmodTypes.push_back(type);
  };
  addNominal(3);
  addNominal(2);
  module.rmodI32TypeIndex = i32Index;

  RmodModuleTypeLayout closureLayout{};
  closureLayout.typeIndex = closureIndex;
  closureLayout.kind = RmodModuleLayoutKind::HeapObject;
  closureLayout.headerSize = 4;
  closureLayout.size = 4;
  closureLayout.alignment = 4;
  module.rmodTypeLayouts.push_back(closureLayout);

  BytecodeBuilder mainCode;
  std::vector<uint32_t> patchTypes;
  // r0 to r3 are the call window, r4 the value, r5 a type, r6 a number, r7 and r8 the answers.
  switch (source) {
    case RmodReferenceSource::String:
      mainCode.emitStringConst(4, 1);
      break;
    case RmodReferenceSource::Array:
      mainCode.emitConstTid(5, std::numeric_limits<uint32_t>::max());
      patchTypes.push_back(i32Index);
      mainCode.emitMov(1, 5);
      mainCode.emitI32Const(6, 0);
      mainCode.emitMov(2, 6);
      mainCode.emitMov(3, 6);
      mainCode.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayNew), 3);
      mainCode.emitMov(4, 0);
      break;
    case RmodReferenceSource::Function:
      mainCode.emitNewObj(4);
      patchTypes.push_back(closureIndex);
      break;
  }
  patchTypes.push_back(targetTypeIndex);
  const uint16_t answer = operation == Op::TYPE_TEST ? 7 : 8;
  mainCode.emitTypeOperation(operation, answer, 4);
  mainCode.emitMov(0, answer);
  mainCode.emitRet(0);
  auto main = buildFunction("reference_test", 9, 0, mainCode);
  main.regTypes = {VmValueType::Handle, VmValueType::Handle, VmValueType::Handle, VmValueType::Handle,
                   VmValueType::Object, VmValueType::TypeId, VmValueType::I32, VmValueType::Bool,
                   VmValueType::Object};
  main.regRoles.assign(main.regCount, RmodValueSlotRole::Ordinary);
  std::fill_n(main.regRoles.begin(), 4, RmodValueSlotRole::Transport);

  BytecodeBuilder closureCode;
  closureCode.emitI32Const(0, 0);
  closureCode.emitRet(0);
  auto closure = buildFunction("closure_body", 1, 1, closureCode, 1);
  module.functions = {main, closure};

  RmodFunctionRecord rmodMain{};
  rmodMain.identity.ownerModuleSid = 0;
  rmodMain.identity.nameSid = 4;
  rmodMain.signature.returnType = RmodClosedTypeUse{
      operation == Op::TYPE_TEST ? i32Index : targetTypeIndex,
      RmodNullability::NonNullable};
  rmodMain.body.codeSize = static_cast<uint32_t>(main.code.size());
  uint32_t pc = 0;
  std::size_t patchIndex = 0;
  while (pc < main.code.size()) {
    DecodedInst instruction{};
    DecodeError decodeError{};
    REQUIRE(decodeInst(main.code, pc, instruction, decodeError));
    if (instruction.op != Op::CONST_TID && instruction.op != Op::NEW_OBJ && !isTypedCast(instruction.op))
      continue;
    REQUIRE(patchIndex < patchTypes.size());
    RmodBodyPatchSite patch{};
    patch.kind = RmodBodyPatchKind::ConstTid;
    patch.destination = RmodOperandLocation{instruction.startPc,
                                            static_cast<uint8_t>(isTypedCast(instruction.op) ? 2 : 1)};
    patch.type.kind = RmodTypeReferenceKind::Closed;
    patch.type.closedType = RmodClosedTypeUse{
        patchTypes[patchIndex++], RmodNullability::NonNullable};
    rmodMain.body.patches.push_back(patch);
  }
  REQUIRE(patchIndex == patchTypes.size());

  RmodFunctionRecord rmodClosure{};
  rmodClosure.identity.ownerModuleSid = 0;
  rmodClosure.identity.nameSid = 5;
  rmodClosure.signature.parameters.push_back(RmodParameterType{
      RmodClosedTypeUse{
          closureIndex, RmodNullability::NonNullable},
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  rmodClosure.signature.returnType = RmodClosedTypeUse{
      i32Index, RmodNullability::NonNullable};
  rmodClosure.body.codeSize = static_cast<uint32_t>(closure.code.size());
  module.rmodFunctions = {rmodMain, rmodClosure};
  module.rmodClosures.push_back(
      RmodClosureDefinition{closureIndex, 1});
  return module;
}

} // namespace

// spec: VM-CONF-006(4), VM-EXEC-019(2)
TEST_CASE("vm_exec narrowing to a byte keeps the low eight bits") {
  CHECK(executeOp(Op::U8_WRAP, 300).value == 44);
  CHECK(executeOp(Op::U8_WRAP, -1).value == 255);
}

// spec: VM-VAL-001(1), VM-LAYOUT-003(3), VM-LAYOUT-009(2)
TEST_CASE("array storage packs u8 elements into single bytes") {
  ArrayStorage bytes(1, 3);
  bytes.set(0, 7);
  bytes.set(1, 300);
  bytes.set(2, 255);
  CHECK(bytes.byteSize() == 3);
  CHECK(bytes.values() == std::vector<int32_t>{7, 44, 255});

  const auto grown = bytes.resized(5);
  CHECK(grown.width() == 1);
  CHECK(grown.values() == std::vector<int32_t>{7, 44, 255, 0, 0});
  CHECK(bytes.slice(1, 2).values() == std::vector<int32_t>{44, 255});

  ArrayStorage words(std::vector<int32_t>{-1, 70000});
  CHECK(words.width() == 4);
  CHECK(words.byteSize() == 8);
  words.assign({1, 2, 3});
  CHECK(words.values() == std::vector<int32_t>{1, 2, 3});
}

// spec: VM-CONF-006(3), VM-CONF-006(4), VM-EXEC-019(6)
TEST_CASE("vm_exec f64 arithmetic canonicalizes NaN and conversions saturate") {
  const auto inf = f64Bits(std::numeric_limits<double>::infinity());
  CHECK(executeWide(Op::F64_ADD, f64Bits(0.1), f64Bits(0.2), f64Bits(0.1 + 0.2)).value == 1);
  CHECK(executeWide(Op::F64_SUB, inf, inf, 0x7FF8000000000000LL).value == 1);
  CHECK(executeWide(Op::I64_TO_F64, 9007199254740993, {}, f64Bits(9007199254740992.0)).value == 1);
  CHECK(executeOp(Op::F64_TO_I32, 0).value == 0);
}

// spec: VM-EXEC-008(1)
TEST_CASE("vm_exec returns constant") {
  BytecodeBuilder builder;
  builder.emitI32Const(0, 123);
  builder.emitRet(0);

  auto fn = buildFunction("main", 1, 0, builder);
  const auto result = exec(fn);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 123);
}

TEST_CASE("vm_exec arithmetic returns 42") {
  BytecodeBuilder builder;
  builder.emitI32Const(0, 40);
  builder.emitI32Const(1, 2);
  builder.emitI32Add(2, 0, 1);
  builder.emitRet(2);

  auto fn = buildFunction("main", 3, 0, builder);
  const auto result = exec(fn);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

// spec: VM-CONF-006(1)
TEST_CASE("vm_exec i32 add wraps without signed overflow") {
  const auto result = executeBinary(
      std::numeric_limits<int32_t>::max(), 1, &BytecodeBuilder::emitI32Add);

  CHECK_FALSE(result.trapped);
  CHECK(result.value == std::numeric_limits<int32_t>::min());
}

// spec: VM-CONF-006(1)
TEST_CASE("vm_exec i32 shift left wraps and masks the count") {
  SUBCASE("positive overflow") {
    const auto result = executeBinary(
        std::numeric_limits<int32_t>::max(), 1, &BytecodeBuilder::emitI32Shl);

    CHECK_FALSE(result.trapped);
    CHECK(result.value == -2);
  }

  SUBCASE("negative input") {
    const auto result = executeBinary(-1, 1, &BytecodeBuilder::emitI32Shl);

    CHECK_FALSE(result.trapped);
    CHECK(result.value == -2);
  }

  SUBCASE("count is masked by 31") {
    const auto result = executeBinary(1, 33, &BytecodeBuilder::emitI32Shl);

    CHECK_FALSE(result.trapped);
    CHECK(result.value == 2);
  }
}

// spec: VM-CONF-006(1)
TEST_CASE("vm_exec i32 shift right is explicitly sign extending and masks the count") {
  SUBCASE("negative input is sign extended") {
    const auto result = executeBinary(
        std::numeric_limits<int32_t>::min(), 1, &BytecodeBuilder::emitI32Shr);

    CHECK_FALSE(result.trapped);
    CHECK(result.value == -1073741824);
  }

  SUBCASE("all sign bits remain set") {
    const auto result = executeBinary(-1, 31, &BytecodeBuilder::emitI32Shr);

    CHECK_FALSE(result.trapped);
    CHECK(result.value == -1);
  }

  SUBCASE("count is masked by 31") {
    const auto result = executeBinary(
        std::numeric_limits<int32_t>::min(), 33, &BytecodeBuilder::emitI32Shr);

    CHECK_FALSE(result.trapped);
    CHECK(result.value == -1073741824);
  }
}

TEST_CASE("vm_exec rejects a retired token value") {
  BytecodeBuilder builder;
  builder.emitProviders(0, 1);
  builder.emitStLocal(0, 0);
  builder.emitLdLocal(1, 0);
  builder.emitRet(1);

  auto fn = buildFunction("main", 2, 1, builder);
  fn.code[0] = 39;

  auto module = buildModule({fn}, 0);
  module.tokens.resize(2);
  module.tokens[1].serviceTypeId = 99;
  const auto result = exec(module, 0);
  CHECK(result.trapped);
  CHECK(result.trapMsg.find("opcode 39") != std::string::npos);
}

// spec: OPCODE-008(2), VM-VER-021(2)
TEST_CASE("PROVIDER_CREATE refuses ordinary arrays even when their text describes a linked provider") {
  struct Forgery {
    const char* name;
    std::vector<const char*> data;
    int32_t index = 0;
    bool strings = true;
  };
  const auto digest = std::string(64, '0');
  const std::vector<Forgery> cases{
    {"wrong token name", {"App", "Missing", "App", digest.c_str(), "First"}},
    {"wrong count", {"App", "Parts", "App", digest.c_str(), "First", "App", digest.c_str(), "Second"}},
    {"wrong digest", {"App", "Parts", "App", "tampered digest", "First"}},
    {"wrong type", {"App", "Parts", "App", digest.c_str(), "Wrong"}},
    {"negative index", {"App", "Parts", "App", digest.c_str(), "First"}, -1},
    {"out-of-range index", {"App", "Parts", "App", digest.c_str(), "First"}, 1},
    {"null element", {"App", "Parts", "App", nullptr, "First"}},
    {"non-string element type", {nullptr, nullptr, nullptr, nullptr, nullptr}, 0, false},
    {"another token's provider under Parts", {"App", "Parts", "App", digest.c_str(), "Second"}},
    {"the exact private provider of another token", {"App", "Private", "App", digest.c_str(), "Second"}},
  };
  for (const auto& forgery : cases) {
    INFO(forgery.name);
    BytecodeBuilder code;
    code.emitI32Const(1, forgery.strings ? 1 : 2);
    code.emitI32Const(2, forgery.strings ? 1 : 0);
    code.emitI32Const(3, static_cast<int32_t>(forgery.data.size()));
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayNew), 3);
    code.emitMov(4, 0);
    std::vector<std::string> strings{"App", "Parts", "Private"};
    for (std::size_t i = 0; i < forgery.data.size(); ++i) {
      if (!forgery.data[i]) continue;
      code.emitMov(1, 4);
      code.emitI32Const(2, static_cast<int32_t>(i));
      code.emitStringConst(3, static_cast<uint32_t>(strings.size()));
      strings.emplace_back(forgery.data[i]);
      code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArraySet), 3);
    }
    code.emitI32Const(5, forgery.index);
    const auto pc = code.code().size();
    code.emitRet(0);
    auto fn = buildFunction("forge", 6, 0, code);
    fn.code.insert(fn.code.begin() + pc, {static_cast<uint8_t>(Op::PROVIDER_CREATE), 0, 0, 4, 0, 5, 0});
    auto module = buildModule({fn}, 0);
    module.stringPool = std::move(strings);
    module.moduleNameSid = 0;
    module.typeIsRef = {0, 1, 0};
    std::vector<ModuleImage> images{std::move(module)};
    LoadedProgram program;
    std::string error;
    REQUIRE_MESSAGE(loadProgram(images, program, &error), error);
    program.stringTypeId = 1;
    program.tokens.resize(2);
    program.tokens[0].kind = RmodTokenKind::Provision;
    program.tokens[1].kind = RmodTokenKind::Provision;
    program.tokenDefModules = {0, 0};
    images[0].tokens = program.tokens;
    images[0].tokens[1].globalIndex = 1;
    images[0].rmodTokens.resize(2);
    images[0].rmodTokens[0].identity.nameSid = 1;
    images[0].rmodTokens[1].identity.nameSid = 2;
    images[0].rmodTokens[0].kind = RmodTokenKind::Provision;
    images[0].rmodTokens[1].kind = RmodTokenKind::Provision;
    program.providers[0].push_back({0, 0, images[0].moduleNameSid, images[0].contentDigest, "First"});
    program.providers[1].push_back({0, 1, images[0].moduleNameSid, images[0].contentDigest, "Second"});
    const auto result = exec(program, FuncRef{0, 0});
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::InvalidArray);
    CHECK_MESSAGE(result.trapMsg.find("expected a VM-issued provider collection") != std::string::npos, result.trapMsg);
  }
}

namespace {

constexpr uint32_t kProviderProbeStringType = kMissingRuntimeType + 1;
constexpr uint32_t kProviderProbeArrayType = kProviderProbeStringType + 1;

VmExecResult executeProviderProbe(VmFunction probe, std::string digest, uint32_t declaration = 0) {
  BytecodeBuilder constructor;
  constructor.emitLdLocal(0, 0);
  constructor.emitI32Const(1, 42);
  constructor.emitStField(0, 0, 1);
  constructor.emitRet(1);
  auto witnessConstructor = buildFunction("constructor", 2, 1, constructor, 1);
  witnessConstructor.regTypes = {VmValueType::Object, VmValueType::I32};
  witnessConstructor.localTypes = {VmValueType::Object};

  // The module has no RMOD records, so TYPE_TEST could not have its type patched at load.
  auto probeCode = std::exchange(probe.code, {static_cast<uint8_t>(Op::RET), 0, 0});
  auto module = buildModule({std::move(probe), std::move(witnessConstructor)}, 0);
  module.stringPool = {"App", "Parts", std::move(digest), "Generators/Widget"};
  addRuntimeTypeMetadata(module);
  module.tokens.clear();
  module.typeIsRef.resize(kProviderProbeStringType + 1, 1);
  auto& layout = module.classLayouts[kDerivedRuntimeType];
  layout.fieldCount = 1;
  layout.fieldIsRef = {0};
  module.interfaceConformances.push_back({0, 0, 0, 1, {}});
  std::vector<ModuleImage> images{std::move(module)};
  LoadedProgram program;
  std::string error;
  REQUIRE_MESSAGE(loadProgram(images, program, &error), error);

  // Give these interpreter probes the same declaration and witness projections as the linker.
  program.stringTypeId = kProviderProbeStringType;
  program.runtimeTypeKinds.resize(kProviderProbeArrayType + 1, RuntimeTypeKind::Unknown);
  program.runtimeTypeKinds[kProviderProbeStringType] = RuntimeTypeKind::String;
  program.runtimeTypeKinds[kProviderProbeArrayType] = RuntimeTypeKind::Array;
  program.runtimeTypes.resize(kProviderProbeArrayType + 1);
  program.runtimeTypes[kProviderProbeArrayType].kind = RuntimeTypeKind::Array;
  program.runtimeTypes[kProviderProbeArrayType].elementTypeId = kProviderProbeStringType;
  program.tokens.resize(declaration + 1);
  program.tokens[declaration].kind = RmodTokenKind::Provision;
  program.tokens[declaration].globalIndex = declaration;
  program.tokenDefModules.resize(declaration + 1, 0);
  images[0].tokens = program.tokens;
  images[0].rmodTokens.resize(declaration + 1);
  images[0].rmodTokens[declaration].kind = RmodTokenKind::Provision;
  images[0].rmodTokens[declaration].identity.nameSid = 1;
  program.modules[0].rmodTypeRuntimeIds = {kDerivedRuntimeType};
  program.providers[declaration].push_back({0, 0, images[0].moduleNameSid, images[0].contentDigest, "Generators/Widget"});
  images[0].functions[0].code = std::move(probeCode);
  return exec(program, FuncRef{0, 0});
}

} // namespace

// spec: CMP-TOKEN-003(5), OPCODE-008(1), OPCODE-008(2)
TEST_CASE("PROVIDER_CREATE constructs the witness class from a VM-issued collection") {
  BytecodeBuilder code;
  code.emitProviders(3, 0); // PROVIDERS has the same operand layout.
  code.emitI32Const(4, 0);
  const auto createPc = code.code().size();
  code.emitTypeOperation(Op::TYPE_TEST, 0, 2, 0, kDerivedRuntimeType);
  const auto wrongClass = code.newLabel();
  code.emitBrFalse(0, wrongClass);
  code.emitLdField(4, 2, 0);
  code.emitRet(4);
  code.bind(wrongClass);
  code.emitI32Const(4, -1);
  code.emitRet(4);

  auto probe = buildFunction("construct", 5, 0, code);
  probe.regTypes = {VmValueType::Bool, VmValueType::TypeId, VmValueType::Object,
                    VmValueType::Array, VmValueType::I32};
  probe.code.front() = static_cast<uint8_t>(Op::PROVIDERS);
  probe.code.insert(probe.code.begin() + createPc,
                    {static_cast<uint8_t>(Op::PROVIDER_CREATE), 2, 0, 3, 0, 4, 0});
  const auto result = executeProviderProbe(std::move(probe), std::string(64, '0'));
  REQUIRE_MESSAGE(!result.trapped, result.trapMsg);
  CHECK(result.value == 42);
}

// spec: CMP-TOKEN-003(4), INTRINSIC-008(2), VM-TRAP-001(10)
TEST_CASE("provider_not_found raises ProviderNotFound only for a verified exact-key miss") {
  struct Case {
    const char* name;
    bool sealed;
    char digestDigit;
    TrapCode trap;
    const char* message;
  };
  for (const auto& test : {
           Case{"sealed collection with a different digest", true, '1', TrapCode::ProviderNotFound,
                "for App:Parts"},
           Case{"unsealed array", false, '1', TrapCode::InvalidArray,
                "expected a VM-issued provider collection"},
           Case{"sealed collection with an exact match", true, '0', TrapCode::InvalidIntrinsic,
                "provider_not_found requires an exact-key miss"}}) {
    INFO(test.name);
    BytecodeBuilder code;
    if (test.sealed) {
      code.emitProviders(1, 0); // Replaced with PROVIDERS below.
    } else {
      code.emitI32Const(1, kProviderProbeStringType);
      code.emitI32Const(2, 1);
      code.emitI32Const(3, 0);
      code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayNew), 3);
      code.emitMov(1, 0);
    }
    code.emitStringConst(2, 0);
    code.emitStringConst(3, 2);
    code.emitStringConst(4, 3);
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ProviderNotFound), 4);
    code.emitRet(0);
    auto probe = buildFunction("lookup_miss", 5, 0, code);
    if (test.sealed)
      probe.code.front() = static_cast<uint8_t>(Op::PROVIDERS);
    const std::string digest(64, test.digestDigit);
    const auto result = executeProviderProbe(std::move(probe), digest);
    REQUIRE(result.trapped);
    CHECK(result.code == test.trap);
    CHECK_MESSAGE(result.trapMsg.find(test.message) != std::string::npos, result.trapMsg);
    if (test.trap == TrapCode::ProviderNotFound) {
      CHECK_MESSAGE(result.trapMsg.find("App@" + digest + ":Generators/Widget") != std::string::npos,
                    result.trapMsg);
    }
  }
}

// The three traps a body can raise before any handler runs. `exec` drives the
// interpreter with no verifier pass in front of it, so what these reach is the
// VM's own decode-time and frame-state checks on a module it is executing --
// not a build-time refusal to produce one.

// spec: VM-EXEC-003(1)
TEST_CASE("vm_exec traps InvalidOpcode on a byte no opcode is numbered") {
  REQUIRE_FALSE(isValidOp(0xFF));

  BytecodeBuilder builder;
  builder.emitI32Const(0, 7);
  const auto badPc = static_cast<uint32_t>(builder.code().size());
  builder.emitRet(0);

  auto fn = buildFunction("main", 1, 0, builder);
  fn.code[badPc] = 0xFF;

  const auto result = exec(fn);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::InvalidOpcode);
  REQUIRE_FALSE(result.stack.empty());
  CHECK(result.stack.front().pc == badPc);
}

// spec: VM-EXEC-003(1)
TEST_CASE("vm_exec traps TruncatedInstruction on a short operand stream") {
  BytecodeBuilder builder;
  builder.emitI32Const(0, 7);
  const auto shortPc = static_cast<uint32_t>(builder.code().size());
  builder.emitRet(0);

  auto fn = buildFunction("main", 1, 0, builder);
  // RET is one opcode byte plus a u16 register operand.
  REQUIRE(fn.code.size() == shortPc + 3u);
  fn.code.pop_back();

  const auto result = exec(fn);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::TruncatedInstruction);
  REQUIRE_FALSE(result.stack.empty());
  CHECK(result.stack.front().pc == shortPc);
}

// spec: VM-EXEC-002(2)
TEST_CASE("vm_exec traps FellOffEnd when the pc runs past the last instruction") {
  BytecodeBuilder builder;
  builder.emitI32Const(0, 7);
  // No `ret`: the const handler advances the pc to the end of the code, and the
  // next loop iteration finds the frame's pc past that end.

  auto fn = buildFunction("main", 1, 0, builder);
  const auto end = static_cast<uint32_t>(fn.code.size());

  const auto result = exec(fn);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::FellOffEnd);
  REQUIRE_FALSE(result.stack.empty());
  CHECK(result.stack.front().pc == end);
}

// spec: VM-EXEC-009(2)
TEST_CASE("vm_exec if/else") {
  BytecodeBuilder builder;
  const auto thenLabel = builder.newLabel();
  const auto elseLabel = builder.newLabel();

  builder.emitI32Const(0, 1);
  builder.emitBrTrue(0, thenLabel);
  builder.emitBr(elseLabel);

  builder.bind(elseLabel);
  builder.emitI32Const(3, 222);
  builder.emitRet(3);

  builder.bind(thenLabel);
  builder.emitI32Const(3, 111);
  builder.emitRet(3);

  auto fn = buildFunction("main", 4, 0, builder);
  const auto result = exec(fn);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 111);
}

// spec: VM-EXEC-009(2)
TEST_CASE("vm_exec while loop") {
  BytecodeBuilder builder;
  const auto header = builder.newLabel();
  const auto body = builder.newLabel();
  const auto exit = builder.newLabel();

  builder.emitI32Const(0, 0);
  builder.emitStLocal(0, 0);
  builder.emitBr(header);

  builder.bind(header);
  builder.emitLdLocal(1, 0);
  builder.emitI32Const(2, 10);
  builder.emitI32Lt(3, 1, 2);
  builder.emitBrTrue(3, body);
  builder.emitBr(exit);

  builder.bind(body);
  builder.emitLdLocal(4, 0);
  builder.emitI32Const(5, 1);
  builder.emitI32Add(6, 4, 5);
  builder.emitStLocal(0, 6);
  builder.emitBr(header);

  builder.bind(exit);
  builder.emitLdLocal(7, 0);
  builder.emitRet(7);

  auto fn = buildFunction("main", 8, 1, builder);
  const auto result = exec(fn);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 10);
}

// spec: VM-EXEC-005, VM-EXEC-008(1)
TEST_CASE("vm_exec call returns 42") {
  BytecodeBuilder addBuilder;
  addBuilder.emitLdLocal(0, 0);
  addBuilder.emitLdLocal(1, 1);
  addBuilder.emitI32Add(2, 0, 1);
  addBuilder.emitRet(2);

  BytecodeBuilder mainBuilder;
  mainBuilder.emitI32Const(1, 40);
  mainBuilder.emitI32Const(2, 2);
  mainBuilder.emitCall(0);
  mainBuilder.emitRet(0);

  auto module = buildModule(
      {buildFunction("add", 3, 2, addBuilder, 2),
       buildFunction("main", 3, 0, mainBuilder)},
      1);

  const auto result = exec(module, 1);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

TEST_CASE("vm_exec traps on a NEW_OBJ of no class") {
  BytecodeBuilder builder;
  builder.emitNewObj(1, 0);
  builder.emitRet(1);

  auto fn = buildFunction("main", 2, 0, builder);
  auto module = buildModule({fn}, 0);

  const auto result = exec(module, 0);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::TypeMismatch);
}

// spec: VM-EXEC-005, VM-EXEC-008(1)
TEST_CASE("vm_exec nested calls") {
  BytecodeBuilder gBuilder;
  gBuilder.emitLdLocal(0, 0);
  gBuilder.emitLdLocal(1, 1);
  gBuilder.emitI32Add(2, 0, 1);
  gBuilder.emitRet(2);

  BytecodeBuilder fBuilder;
  fBuilder.emitLdLocal(0, 0);
  fBuilder.emitRet(0);

  BytecodeBuilder mainBuilder;
  mainBuilder.emitI32Const(1, 40);
  mainBuilder.emitI32Const(2, 2);
  mainBuilder.emitCall(0);
  mainBuilder.emitMov(1, 0);
  mainBuilder.emitCall(1);
  mainBuilder.emitRet(0);

  auto module = buildModule(
      {buildFunction("g", 3, 2, gBuilder, 2),
       buildFunction("f", 2, 1, fBuilder, 1),
       buildFunction("main", 3, 0, mainBuilder)},
      2);

  const auto result = exec(module, 2);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

// spec: VM-TRAP-004(2), VM-TRAP-005(2), VM-CONF-006(5)
TEST_CASE("vm_exec unwinds equal-range handlers in stable inner-to-outer order") {
  BytecodeBuilder builder;
  const auto protectedStart = builder.newLabel();
  const auto nestedEnd = builder.newLabel();
  const auto catchEnd = builder.newLabel();
  const auto innerFinally = builder.newLabel();
  const auto outerFinally = builder.newLabel();
  const auto catchHandler = builder.newLabel();

  builder.emitI32Const(2, 0);
  builder.emitI32Const(3, 10);
  builder.bind(protectedStart);
  builder.emitThrow(static_cast<uint16_t>(TrapCode::DivByZero));
  builder.bind(nestedEnd);
  builder.emitI32Const(4, -1);
  builder.bind(catchEnd);
  builder.emitI32Const(2, -1);
  builder.emitRet(2);

  builder.bind(innerFinally);
  builder.emitI32TimesTen(2, 4);
  builder.emitI32Const(4, 1);
  builder.emitI32Add(2, 2, 4);
  builder.emitEndFinally();

  builder.bind(outerFinally);
  builder.emitI32TimesTen(2, 4);
  builder.emitI32Const(4, 2);
  builder.emitI32Add(2, 2, 4);
  builder.emitEndFinally();

  builder.bind(catchHandler);
  builder.emitRet(2);

  auto fn = buildFunction("nested_finally", 5, 0, builder);
  fn.handlers = {
      {VmFunction::HandlerKind::Finally,
       fn.labelOffsets[innerFinally.index], 0},
      {VmFunction::HandlerKind::Finally,
       fn.labelOffsets[outerFinally.index], 0},
      {VmFunction::HandlerKind::Catch,
       fn.labelOffsets[catchHandler.index],
       static_cast<uint16_t>(TrapCode::DivByZero)}};
  fn.tryRegions = {
      {fn.labelOffsets[protectedStart.index],
       fn.labelOffsets[nestedEnd.index], 0, 1},
      {fn.labelOffsets[protectedStart.index],
       fn.labelOffsets[nestedEnd.index], 1, 1},
      {fn.labelOffsets[protectedStart.index],
       fn.labelOffsets[catchEnd.index], 2, 1}};

  const auto result = exec(fn);
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 12);
}

// spec: VM-TRAP-004(2), VM-TRAP-005(1), VM-TRAP-005(2)
TEST_CASE("vm_exec continues from a nonmatching inner catch to an outer catch") {
  BytecodeBuilder builder;
  const auto outerStart = builder.newLabel();
  const auto innerStart = builder.newLabel();
  const auto innerEnd = builder.newLabel();
  const auto outerEnd = builder.newLabel();
  const auto innerCatch = builder.newLabel();
  const auto outerCatch = builder.newLabel();

  builder.bind(outerStart);
  builder.emitI32Const(2, 42);
  builder.bind(innerStart);
  builder.emitThrow(static_cast<uint16_t>(TrapCode::DivByZero));
  builder.bind(innerEnd);
  builder.emitI32Const(2, -1);
  builder.bind(outerEnd);
  builder.emitRet(2);

  builder.bind(innerCatch);
  builder.emitI32Const(2, 1);
  builder.emitRet(2);

  builder.bind(outerCatch);
  builder.emitRet(2);

  auto fn = buildFunction("nested_catch", 3, 0, builder);
  fn.handlers = {
      {VmFunction::HandlerKind::Catch,
       fn.labelOffsets[innerCatch.index],
       static_cast<uint16_t>(TrapCode::IntegerOverflow)},
      {VmFunction::HandlerKind::Catch,
       fn.labelOffsets[outerCatch.index],
       static_cast<uint16_t>(TrapCode::DivByZero)}};
  fn.tryRegions = {
      {fn.labelOffsets[innerStart.index],
       fn.labelOffsets[innerEnd.index], 0, 1},
      {fn.labelOffsets[outerStart.index],
       fn.labelOffsets[outerEnd.index], 1, 1}};

  const auto result = exec(fn);
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

// spec: VM-TRAP-003(1), VM-TRAP-005(2)
TEST_CASE("vm_exec rethrows a caught exception through a finally handler") {
  BytecodeBuilder builder;
  const auto throwStart = builder.newLabel();
  const auto throwEnd = builder.newLabel();
  const auto catchHandler = builder.newLabel();
  const auto catchEnd = builder.newLabel();
  const auto finallyHandler = builder.newLabel();
  const auto outerCatch = builder.newLabel();

  builder.emitI32Const(2, 0);
  builder.emitI32Const(3, 10);
  builder.bind(throwStart);
  builder.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail));
  builder.bind(throwEnd);
  builder.emitI32Const(2, -1);
  builder.emitRet(2);

  builder.bind(catchHandler);
  builder.emitI32Const(2, 4);
  builder.emitRethrowHandler(catchHandler);
  builder.bind(catchEnd);
  builder.emitI32Const(2, -1);
  builder.emitRet(2);

  builder.bind(finallyHandler);
  builder.emitI32TimesTen(2, 4);
  builder.emitI32Const(4, 1);
  builder.emitI32Add(2, 2, 4);
  builder.emitEndFinally();

  builder.bind(outerCatch);
  builder.emitI32TimesTen(2, 4);
  builder.emitI32Const(4, 2);
  builder.emitI32Add(2, 2, 4);
  builder.emitRet(2);

  auto fn = buildFunction("rethrow", 5, 0, builder);
  fn.handlers = {
      {VmFunction::HandlerKind::Catch,
       fn.labelOffsets[catchHandler.index],
       static_cast<uint16_t>(TrapCode::AssertFail)},
      {VmFunction::HandlerKind::Finally,
       fn.labelOffsets[finallyHandler.index], 0},
      {VmFunction::HandlerKind::Catch,
       fn.labelOffsets[outerCatch.index],
       static_cast<uint16_t>(TrapCode::AssertFail)}};
  fn.tryRegions = {
      {fn.labelOffsets[throwStart.index],
       fn.labelOffsets[throwEnd.index], 0, 1},
      {fn.labelOffsets[catchHandler.index],
       fn.labelOffsets[catchEnd.index], 1, 1},
      {fn.labelOffsets[catchHandler.index],
       fn.labelOffsets[catchEnd.index], 2, 1}};

  const auto result = exec(fn);
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 412);
}

// spec: VM-TRAP-007(1)
TEST_CASE("vm_exec keeps a caller catch context across a nested caught call") {
  BytecodeBuilder calleeBuilder;
  const auto calleeThrow = calleeBuilder.newLabel();
  const auto calleeThrowEnd = calleeBuilder.newLabel();
  const auto calleeCatch = calleeBuilder.newLabel();
  calleeBuilder.bind(calleeThrow);
  calleeBuilder.emitThrow(static_cast<uint16_t>(TrapCode::DivByZero));
  calleeBuilder.bind(calleeThrowEnd);
  calleeBuilder.emitI32Const(0, -1);
  calleeBuilder.emitRet(0);
  calleeBuilder.bind(calleeCatch);
  calleeBuilder.emitI32Const(0, 0);
  calleeBuilder.emitRet(0);

  auto callee = buildFunction("nested_catch", 2, 0, calleeBuilder);
  callee.handlers = {
      {VmFunction::HandlerKind::Catch,
       callee.labelOffsets[calleeCatch.index],
       static_cast<uint16_t>(TrapCode::DivByZero)}};
  callee.tryRegions = {
      {callee.labelOffsets[calleeThrow.index],
       callee.labelOffsets[calleeThrowEnd.index], 0, 1}};

  BytecodeBuilder callerBuilder;
  const auto callerThrow = callerBuilder.newLabel();
  const auto callerThrowEnd = callerBuilder.newLabel();
  const auto callerCatch = callerBuilder.newLabel();
  const auto callerCatchEnd = callerBuilder.newLabel();
  const auto outerCatch = callerBuilder.newLabel();
  callerBuilder.emitI32Const(2, 42);
  callerBuilder.bind(callerThrow);
  callerBuilder.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail));
  callerBuilder.bind(callerThrowEnd);
  callerBuilder.emitI32Const(2, -1);
  callerBuilder.emitRet(2);
  callerBuilder.bind(callerCatch);
  callerBuilder.emitCall(0);
  callerBuilder.emitRethrowHandler(callerCatch);
  callerBuilder.bind(callerCatchEnd);
  callerBuilder.emitI32Const(2, -1);
  callerBuilder.emitRet(2);
  callerBuilder.bind(outerCatch);
  callerBuilder.emitRet(2);

  auto caller = buildFunction("caller", 3, 0, callerBuilder);
  caller.handlers = {
      {VmFunction::HandlerKind::Catch,
       caller.labelOffsets[callerCatch.index],
       static_cast<uint16_t>(TrapCode::AssertFail)},
      {VmFunction::HandlerKind::Catch,
       caller.labelOffsets[outerCatch.index],
       static_cast<uint16_t>(TrapCode::AssertFail)}};
  caller.tryRegions = {
      {caller.labelOffsets[callerThrow.index],
       caller.labelOffsets[callerThrowEnd.index], 0, 1},
      {caller.labelOffsets[callerCatch.index],
       caller.labelOffsets[callerCatchEnd.index], 1, 1}};

  const auto result = exec(buildModule({callee, caller}, 1), 1);
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

// spec: VM-TRAP-007(2)
TEST_CASE("vm_exec targeted rethrow preserves an outer catch across a nested catch") {
  BytecodeBuilder builder;
  const auto outerThrow = builder.newLabel();
  const auto outerThrowEnd = builder.newLabel();
  const auto outerCatch = builder.newLabel();
  const auto innerThrow = builder.newLabel();
  const auto innerThrowEnd = builder.newLabel();
  const auto innerCatch = builder.newLabel();
  const auto afterInnerCatch = builder.newLabel();
  const auto outerCatchEnd = builder.newLabel();
  const auto divByZeroCatch = builder.newLabel();
  const auto assertFailCatch = builder.newLabel();

  builder.bind(outerThrow);
  builder.emitThrow(static_cast<uint16_t>(TrapCode::DivByZero));
  builder.bind(outerThrowEnd);
  builder.emitI32Const(0, -1);
  builder.emitRet(0);

  builder.bind(outerCatch);
  builder.bind(innerThrow);
  builder.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail));
  builder.bind(innerThrowEnd);
  builder.emitBr(afterInnerCatch);
  builder.bind(innerCatch);
  builder.emitBr(afterInnerCatch);
  builder.bind(afterInnerCatch);
  builder.emitRethrowHandler(outerCatch);
  builder.bind(outerCatchEnd);
  builder.emitI32Const(0, -2);
  builder.emitRet(0);

  builder.bind(divByZeroCatch);
  builder.emitI32Const(0, 42);
  builder.emitRet(0);
  builder.bind(assertFailCatch);
  builder.emitI32Const(0, 2);
  builder.emitRet(0);

  auto fn = buildFunction("targeted_nested_rethrow", 2, 0, builder);
  fn.handlers = {
      {VmFunction::HandlerKind::Catch,
       fn.labelOffsets[outerCatch.index],
       static_cast<uint16_t>(TrapCode::DivByZero)},
      {VmFunction::HandlerKind::Catch,
       fn.labelOffsets[innerCatch.index],
       static_cast<uint16_t>(TrapCode::AssertFail)},
      {VmFunction::HandlerKind::Catch,
       fn.labelOffsets[divByZeroCatch.index],
       static_cast<uint16_t>(TrapCode::DivByZero)},
      {VmFunction::HandlerKind::Catch,
       fn.labelOffsets[assertFailCatch.index],
       static_cast<uint16_t>(TrapCode::AssertFail)}};
  fn.tryRegions = {
      {fn.labelOffsets[outerThrow.index],
       fn.labelOffsets[outerThrowEnd.index], 0, 1},
      {fn.labelOffsets[innerThrow.index],
       fn.labelOffsets[innerThrowEnd.index], 1, 1},
      {fn.labelOffsets[outerCatch.index],
       fn.labelOffsets[outerCatchEnd.index], 2, 2}};

  const auto result = exec(fn);
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

// spec: VM-VAL-003(2), VM-LAYOUT-001(2)
TEST_CASE("vm_exec array length decodes its handle, rejecting null and a mistag") {
  // One instruction, three inputs. The only thing that differs is the value in
  // the handle register, so the three outcomes are the decode's own.
  auto lengthOfConstant = [](int32_t handle) {
    BytecodeBuilder builder;
    builder.emitI32Const(1, handle);
    builder.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayLength), 1);
    builder.emitRet(0);
    auto fn = buildFunction("main", 2, 0, builder);
    return exec(fn);
  };

  SUBCASE("a real array decodes and reports its length") {
    BytecodeBuilder builder;
    builder.emitI32Const(1, 1);
    builder.emitI32Const(2, 1);
    builder.emitI32Const(3, 4);
    builder.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayNew), 3);
    builder.emitMov(1, 0);
    builder.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayLength), 1);
    builder.emitRet(0);

    auto fn = buildFunction("main", 4, 0, builder);
    auto module = buildModule({fn}, 0);
    module.typeIsRef.resize(2);
    module.typeIsRef[1] = 1;

    const auto result = exec(module, 0);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 4);
  }

  SUBCASE("the null handle is NullDeref, not the array trap") {
    const auto result = lengthOfConstant(0);
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::NullDeref);
  }

  SUBCASE("a live string handle read as an array is InvalidArray") {
    BytecodeBuilder builder;
    builder.emitStringConst(1, 0);
    builder.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayLength), 1);
    builder.emitRet(0);

    auto fn = buildFunction("main", 2, 0, builder);
    const auto result = exec(fn);
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::InvalidArray);
  }
}

// spec: VM-LAYOUT-009(1), INTRINSIC-ARRAY-002(1), INTRINSIC-ARRAY-004
TEST_CASE("vm_exec array_new consumes the compiler supplied layout contract") {
  BytecodeBuilder builder;
  builder.emitI32Const(1, 1);
  builder.emitI32Const(2, 1);
  builder.emitI32Const(3, 4);
  builder.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayNew), 3);
  builder.emitMov(1, 0);
  builder.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayLength), 1);
  builder.emitRet(0);

  auto fn = buildFunction("main", 4, 0, builder);
  auto module = buildModule({fn}, 0);
  module.typeIsRef.resize(2);
  module.typeIsRef[1] = 1;

  const auto result = exec(module, 0);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 4);
}

// spec: VM-LAYOUT-009(1), INTRINSIC-ARRAY-002(1)
TEST_CASE("vm_exec array_new rejects a false scan flag for a reference type") {
  BytecodeBuilder builder;
  builder.emitI32Const(1, 1);
  builder.emitI32Const(2, 0);
  builder.emitI32Const(3, 1);
  builder.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayNew), 3);
  builder.emitRet(0);

  auto fn = buildFunction("main", 4, 0, builder);
  auto module = buildModule({fn}, 0);
  module.typeIsRef.resize(2);
  module.typeIsRef[1] = 1;

  const auto result = exec(module, 0);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::TypeMismatch);
}

// spec: VM-LAYOUT-004(3)
TEST_CASE("vm_exec new_obj allocates class instance") {
  BytecodeBuilder builder;
  builder.emitNewObj(1, 1);
  builder.emitI32Const(2, 7);
  builder.emitStField(1, 0, 2);
  builder.emitLdField(3, 1, 0);
  builder.emitRet(3);

  auto fn = buildFunction("main", 4, 0, builder);
  fn.regTypes = {VmValueType::TypeId, VmValueType::Object, VmValueType::I32,
                 VmValueType::I32};

  auto module = buildModule({fn}, 0);
  module.classLayouts.resize(2);
  module.classLayouts[1].isValid = true;
  module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
  module.classLayouts[1].fieldCount = 1;
  module.classLayouts[1].fieldIsRef = {0};
  module.typeIsRef.resize(2);
  module.typeIsRef[1] = 1;

  const auto result = exec(module, 0);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 7);
}

// spec: RMOD-SECTIONS-006(1)
TEST_CASE("vm_exec wide field access moves a whole cell across a field's two slots") {
  // A class whose field 0 is typed by a template parameter: it spans two
  // slots, and the loader gives the second one a scalar field entry of its own.
  auto moduleWithWideField = [](VmFunction fn) {
    auto module = buildModule({std::move(fn)}, 0);
    module.classLayouts.resize(2);
    module.classLayouts[1].isValid = true;
    module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
    module.classLayouts[1].fieldCount = 2;
    module.classLayouts[1].fieldIsRef = {0, 0};
    module.typeIsRef.resize(2);
    module.typeIsRef[1] = 1;
    return module;
  };

  SUBCASE("ld_field_wide reads the two slots as one 64-bit cell") {
    BytecodeBuilder builder;
    builder.emitNewObj(1, 1);
    builder.emitI32Const(2, 0x11111111);
    builder.emitStField(1, 0, 2);
    builder.emitI32Const(3, 0x22222222);
    builder.emitStField(1, 1, 3);
    builder.emitTernary(Op::LD_FIELD_WIDE, 4, 1, 0);
    builder.emitF64ConstBits(5, 0x2222222211111111ULL);
    builder.emitTernary(Op::F64_EQ, 6, 4, 5);
    builder.emitRet(6);

    auto fn = buildFunction("main", 7, 0, builder);
    fn.regTypes = {VmValueType::TypeId, VmValueType::Object, VmValueType::I32,
                   VmValueType::I32,    VmValueType::F64,    VmValueType::F64,
                   VmValueType::Bool};

    const auto result = exec(moduleWithWideField(std::move(fn)), 0);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 1);
  }

  SUBCASE("st_field_wide writes the low slot and clears the high one") {
    BytecodeBuilder builder;
    builder.emitNewObj(1, 1);
    builder.emitI32Const(2, -1);
    builder.emitStField(1, 1, 2);
    builder.emitI32Const(3, 0x5A5A5A5A);
    builder.emitTernary(Op::ST_FIELD_WIDE, 1, 0, 3);
    builder.emitLdField(4, 1, 0);
    builder.emitLdField(5, 1, 1);
    builder.emitI32Const(6, 0x5A5A5A5A);
    builder.emitI32Eq(7, 4, 6);
    builder.emitI32Const(8, 0);
    builder.emitI32Eq(9, 5, 8);
    builder.emitBoolAnd(10, 7, 9);
    builder.emitRet(10);

    auto fn = buildFunction("main", 11, 0, builder);
    fn.regTypes = {VmValueType::TypeId, VmValueType::Object, VmValueType::I32,
                   VmValueType::I32,    VmValueType::I32,    VmValueType::I32,
                   VmValueType::I32,    VmValueType::Bool,   VmValueType::I32,
                   VmValueType::Bool,   VmValueType::Bool};

    // The high slot held -1 before the wide store; an ordinary st_field would
    // have left it there.
    const auto result = exec(moduleWithWideField(std::move(fn)), 0);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 1);
  }
}

// spec: VM-LAYOUT-008(2), VM-LAYOUT-008(3), INTRINSIC-CORE-004
TEST_CASE("TYPE_TEST returns compatibility without trapping on mismatches") {
  SUBCASE("exact class") {
    const auto result = executeRuntimeTypeOperation(
        Op::TYPE_TEST, kBaseRuntimeType, kBaseRuntimeType);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 1);
  }

  SUBCASE("subclass") {
    const auto result = executeRuntimeTypeOperation(
        Op::TYPE_TEST, kBaseRuntimeType, kDerivedRuntimeType);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 1);
  }

  SUBCASE("base is not subclass") {
    const auto result = executeRuntimeTypeOperation(
        Op::TYPE_TEST, kDerivedRuntimeType, kBaseRuntimeType);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 0);
  }

  SUBCASE("implemented interface") {
    const auto result = executeRuntimeTypeOperation(
        Op::TYPE_TEST,
        kSupportedInterfaceRuntimeType,
        kDerivedRuntimeType);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 1);
  }

  SUBCASE("unimplemented interface") {
    const auto result = executeRuntimeTypeOperation(
        Op::TYPE_TEST,
        kOtherInterfaceRuntimeType,
        kDerivedRuntimeType);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 0);
  }

  SUBCASE("null") {
    const auto result = executeRuntimeTypeOperation(
        Op::TYPE_TEST, kBaseRuntimeType, kDerivedRuntimeType, true);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 0);
  }

  SUBCASE("invalid in-range type witness") {
    const auto result = executeRuntimeTypeOperation(
        Op::TYPE_TEST, kMissingRuntimeType, kDerivedRuntimeType);
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::TypeMismatch);
  }
}

// spec: VM-LAYOUT-008(3), INTRINSIC-CORE-003(1), VM-VAL-003(1)
TEST_CASE("CAST returns null or a compatible class and traps on mismatch") {
  SUBCASE("subclass to base") {
    const auto result = executeRuntimeTypeOperation(
        Op::CAST, kBaseRuntimeType, kDerivedRuntimeType);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == encodeRef(RefTag::Obj, 1));
  }

  SUBCASE("null") {
    const auto result = executeRuntimeTypeOperation(
        Op::CAST, kBaseRuntimeType, kDerivedRuntimeType, true);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 0);
  }

  SUBCASE("unrelated class") {
    const auto result = executeRuntimeTypeOperation(
        Op::CAST, kOtherRuntimeType, kDerivedRuntimeType);
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::TypeMismatch);
  }
}

// spec: VM-LAYOUT-008(1), VM-LAYOUT-008(2), INTRINSIC-CORE-003(2), INTRINSIC-CORE-004
TEST_CASE("CAST and TYPE_TEST use interface metadata and unwrap interface values") {
  SUBCASE("cast to implemented interface uses the type witness, not the token table") {
    const auto result = executeRuntimeTypeOperation(
        Op::CAST,
        kSupportedInterfaceRuntimeType,
        kDerivedRuntimeType);
    CHECK_FALSE(result.trapped);
    CHECK(result.value != 0);
    CHECK(result.value != encodeRef(RefTag::Obj, 1));
  }

  SUBCASE("cast to unimplemented interface traps") {
    const auto result = executeRuntimeTypeOperation(
        Op::CAST,
        kOtherInterfaceRuntimeType,
        kDerivedRuntimeType);
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::TypeMismatch);
  }

  SUBCASE("type test unwraps an interface value") {
    const auto result = executeInterfaceCastThen(
        Op::TYPE_TEST,
        kBaseRuntimeType);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 1);
  }

  SUBCASE("cast unwraps an interface value back to its class") {
    const auto result = executeInterfaceCastThen(
        Op::CAST,
        kBaseRuntimeType);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == encodeRef(RefTag::Obj, 1));
  }
}

// spec: VM-LAYOUT-008(1), VM-LAYOUT-008(2)
TEST_CASE("make_iface consumes an exact loader-owned interface type witness") {
  SUBCASE("implemented interface produces a usable interface value") {
    const auto result = executeMakeInterface(
        kSupportedInterfaceRuntimeType,
        true);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 1);
  }

  SUBCASE("a class type witness is rejected") {
    const auto result = executeMakeInterface(kDerivedRuntimeType, false);
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::TypeMismatch);
  }

  SUBCASE("an unimplemented interface is rejected") {
    const auto result = executeMakeInterface(
        kOtherInterfaceRuntimeType,
        false);
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::TypeMismatch);
  }

  SUBCASE("null remains null without requiring materialized interface metadata") {
    const auto result = executeMakeInterfaceFromNull();
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 0);
  }

  SUBCASE("an existing value for the same interface is preserved") {
    const auto result = executeMakeInterfaceFromInterface();
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 1);
  }
}

// spec: INTRINSIC-CORE-003(2), INTRINSIC-CORE-004
TEST_CASE("reference kinds support exact object-top and handle type tests") {
  struct ReferenceCase {
    RmodReferenceSource source;
    uint32_t exactTypeIndex;
    const char* name;
  };
  const ReferenceCase cases[] = {
      {RmodReferenceSource::String, 1, "string"},
      {RmodReferenceSource::Array, 4, "array"},
      {RmodReferenceSource::Function, 5, "function"},
  };
  for (const auto& value : cases) {
    INFO(value.name);
    for (const auto target : {value.exactTypeIndex, 2u, 3u}) {
      const auto result = exec(rmodReferenceModule(
          value.source, target, Op::TYPE_TEST), 0);
      CHECK_FALSE(result.trapped);
      CHECK(result.value == 1);
    }
    const auto cast = exec(rmodReferenceModule(
        value.source, value.exactTypeIndex, Op::CAST), 0);
    CHECK_FALSE(cast.trapped);
    CHECK(cast.value != 0);
  }
}

// spec: INTRINSIC-CORE-003(1)
TEST_CASE("a CAST mismatch names the witness") {
  const auto result = exec(rmodReferenceModule(
      RmodReferenceSource::String, 4, Op::CAST), 0);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::TypeMismatch);
  CHECK(result.trapMsg.find("array<i32>") != std::string::npos);
}

// spec: VM-EXEC-013(1)
TEST_CASE("recursive calls retain and return through thousands of distinct frames") {
  BytecodeBuilder recursive;
  const auto bottom = recursive.newLabel();
  recursive.emitLdLocal(1, 0);
  recursive.emitI32Const(2, 0);
  recursive.emitI32Eq(3, 1, 2);
  recursive.emitBrTrue(3, bottom);
  recursive.emitI32Const(2, -1);
  recursive.emitI32Add(1, 1, 2);
  recursive.emitCall(0);
  recursive.emitI32Const(1, 1);
  recursive.emitI32Add(0, 0, 1);
  recursive.emitRet(0);
  recursive.bind(bottom);
  recursive.emitI32Const(0, 0);
  recursive.emitRet(0);
  auto function = buildFunction("recurse", 4, 1, recursive, 1);
  for (const int32_t depth : {256, 4096}) {
    BytecodeBuilder entry;
    entry.emitI32Const(1, depth);
    entry.emitCall(0);
    entry.emitRet(0);
    const auto module = buildModule({function, buildFunction("entry", 2, 0, entry)}, 1);
    VmConfig config;
    config.rootBudget.maxCallDepth = 8192;
    const auto result = exec(module, 1, config);
    INFO(result.trapMsg);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == depth);
  }
}

} // namespace caldril::vm
