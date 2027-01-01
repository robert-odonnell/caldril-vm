// Register moves are type-checked (VM-VER-013, VM-VER-014).
// Portable: these run natively and, under Node, in the WebAssembly build, so
// both machines are held to the same cases.
//
// Three parts:
// - what the run-time handle checks do with a mistyped move, and with an
//   object of another class than its register, its array or its virtual
//   call's site assumes (exec runs an in-memory image without verification,
//   so this stays observable);
// - the verifier's kind rule, over every pair of kinds;
// - the loader's exact-type rule, over an RMOD image with classes, arrays and
//   generic ABI cells.

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "doctest.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace {

using namespace caldril::vm;

// ---------------------------------------------------------------------------
// What the run-time checks catch today.

// One legacy class per entry: 1 holds an i32 at field 0, 2 a reference.
ModuleImage withClasses(VmFunction fn) {
  auto module = test::buildModule({std::move(fn)}, 0);
  module.stringPool.push_back("text");
  module.classLayouts.resize(3);
  for (uint32_t type = 1; type <= 2; ++type) {
    auto& layout = module.classLayouts[type];
    layout.isValid = true;
    layout.headerSlots = VmModule::kObjectHeaderSlots;
    layout.fieldCount = 1;
    layout.fieldIsRef = {static_cast<uint8_t>(type == 2 ? 1 : 0)};
  }
  return module;
}

// main: make an object of class 1 holding 42, put `bits` in an f64 register,
// move it into an object register and read field 0 through it.
ModuleImage f64ReadAsObject(int64_t bits) {
  BytecodeBuilder code;
  code.emitNewObj(1, 1);
  code.emitI32Const(2, 42);
  code.emitStField(1, 0, 2);
  code.emitF64ConstBits(3, bits);
  code.emitMov(4, 3);
  code.emitLdField(0, 4, 0);
  code.emitRet(0);
  auto fn = test::buildFunction("main", 5, 0, code);
  fn.regTypes = {VmValueType::I32, VmValueType::Object, VmValueType::I32,
                 VmValueType::F64, VmValueType::Object};
  return withClasses(std::move(fn));
}

// The handle of the first object an empty heap allocates: object tag 1,
// slot 1, generation 0 (VM-VAL-003(1)).
constexpr int64_t kFirstObject = (1 << 2) | 1;

// spec: VM-VER-013(1), VM-VAL-003(2)
TEST_CASE("an f64 moved into an object register traps at its first use unless it names a live object") {
  struct Case {
    int64_t bits;
    TrapCode code;
  };
  double half = 1.5;  // low half zero: null
  int64_t halfBits = 0;
  std::memcpy(&halfBits, &half, sizeof(halfBits));
  for (const auto& item : {Case{halfBits, TrapCode::NullDeref},
                           Case{(1 << 2) | 3, TrapCode::InvalidHandle},   // an array tag
                           Case{(2 << 2) | 1, TrapCode::InvalidHandle},   // no such object
                           Case{(int64_t{1} << 32) | (2 << 2) | 1, TrapCode::InvalidHandle}}) {
    INFO(item.bits);
    const auto result = exec(f64ReadAsObject(item.bits), 0, VmConfig{});
    CHECK(result.trapped);
    CHECK(result.code == item.code);
  }
}

// spec: VM-VER-013(1), VM-VAL-003(3)
TEST_CASE("an f64 whose low half is a live object's handle reads that object without a trap") {
  const auto module = f64ReadAsObject(kFirstObject);
  const auto result = exec(module, 0, VmConfig{});
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);

  // The verifier now refuses the move before anything runs.
  std::string error;
  CHECK_FALSE(verify(module, &error));
  CHECK(error.find("mov cannot move f64 into object storage") != std::string::npos);
}

// Class confusion: an object of class 2 (a reference at field 0) used where
// the program means class 1 (an i32 at field 0). Field access resolves
// against the object's own class; now
// the value register's storage is checked against that class's slot, so the
// confusion traps before anything moves. Before, the reference field read as
// its handle's bits, and an integer that named a live object was stored as a
// reference.
// spec: VM-VER-014(3), VM-VAL-007(2), VM-VAL-009(1)
TEST_CASE("field access through a register of the wrong class traps on the object's own slot") {
  auto confused = [](int32_t stored) {
    BytecodeBuilder code;
    code.emitNewObj(1, 2);
    code.emitStringConst(2, 1);
    code.emitStField(1, 0, 2);
    code.emitMov(3, 1);  // the program treats r3 as class 1
    if (stored == 0) {
      code.emitLdField(0, 3, 0);  // class 1's i32 field: the string's handle bits
    } else {
      code.emitI32Const(4, stored);
      code.emitStField(3, 0, 4);  // an integer into class 2's reference field
      code.emitI32Const(0, 1);
    }
    code.emitRet(0);
    auto fn = test::buildFunction("main", 5, 0, code);
    fn.regTypes = {VmValueType::I32, VmValueType::Object, VmValueType::String,
                   VmValueType::Object, VmValueType::I32};
    return withClasses(std::move(fn));
  };

  SUBCASE("a reference field is not read into an integer register") {
    const auto result = exec(confused(0), 0, VmConfig{});
    INFO(result.trapMsg);
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::TypeMismatch);
    CHECK(result.trapMsg.find("ld_field cannot move t#2's field slot 0 (reference) into scalar storage") !=
          std::string::npos);
  }
  SUBCASE("an integer is not stored into a reference field, whether or not it names an object") {
    for (const auto stored : {int32_t{12345 << 2}, static_cast<int32_t>(kFirstObject)}) {
      const auto result = exec(confused(stored), 0, VmConfig{});
      INFO(result.trapMsg);
      CHECK(result.trapped);
      CHECK(result.code == TrapCode::TypeMismatch);
      CHECK(result.trapMsg.find("st_field cannot move scalar into t#2's field slot 0 (reference)") !=
            std::string::npos);
    }
  }
}

// ---------------------------------------------------------------------------
// What the run-time checks do when a move agreement is false.
//
// A type-narrowing move leaves the object unchanged. Array writes and
// virtual dispatch check the runtime class at the point of use.

uint16_t intrinsic(IntrinsicId id) { return static_cast<uint16_t>(id); }

// Classes 1 and 2 hold one i32 field, class 3 four.
void withThreeClasses(ModuleImage& module) {
  module.classLayouts.resize(4);
  for (uint32_t type = 1; type <= 3; ++type) {
    auto& layout = module.classLayouts[type];
    layout.isValid = true;
    layout.headerSlots = VmModule::kObjectHeaderSlots;
    layout.fieldCount = type == 3 ? 4 : 1;
    layout.fieldIsRef.assign(layout.fieldCount, 0);
  }
  module.typeIsRef = {0, 1, 1, 1};
}

// Classes 1 and 2 are base and derived. Class 3 is unrelated.
ModuleImage writeClassArray(uint16_t elementClass, uint16_t actualClass) {
  BytecodeBuilder code;
  code.emitConstTid(1, elementClass);
  code.emitBoolConst(2, true);
  code.emitI32Const(3, 1);
  code.emitIntrinsic(intrinsic(IntrinsicId::ArrayNew), 3);
  code.emitMov(4, 0);
  if (actualClass != 0)
    code.emitNewObj(5, actualClass);
  else
    code.emitI32Const(5, 0);
  code.emitMov(1, 4);
  code.emitI32Const(2, 0);
  code.emitMov(3, 5);
  code.emitIntrinsic(intrinsic(IntrinsicId::ArraySet), 3);
  code.emitMov(1, 4);
  code.emitI32Const(2, 0);
  code.emitIntrinsic(intrinsic(IntrinsicId::ArrayGet), 2);
  code.emitRet(0);
  auto module = test::buildModule({test::buildFunction("main", 7, 0, code)}, 0);
  withThreeClasses(module);
  module.classVtables.resize(4);
  module.classVtables[1] = ModuleClassVtable{true, 0, {}};
  module.classVtables[2] = ModuleClassVtable{true, 1, {}};
  module.classVtables[3] = ModuleClassVtable{true, 0, {}};
  return module;
}

// spec: VM-VER-014(7), VM-LAYOUT-004(3)
TEST_CASE("class-element arrays check the stored value against the allocated element class") {
  for (uint16_t actual : std::initializer_list<uint16_t>{0, 1, 2, 3}) {
    const auto result = exec(writeClassArray(1, actual), 0, VmConfig{});
    INFO(result.trapMsg);
    if (actual == 3) {
      CHECK(result.code == TrapCode::TypeMismatch);
      CHECK(result.trapped);
    } else {
      CHECK_FALSE(result.trapped);
      CHECK((result.value == 0) == (actual == 0));
    }
  }
  const auto narrowing = exec(writeClassArray(2, 1), 0, VmConfig{});
  CHECK(narrowing.trapped);
  CHECK(narrowing.code == TrapCode::TypeMismatch);
}

// spec: VM-VER-014(7), VM-VAL-003(3)
TEST_CASE("an integer that names no object is not stored into a reference-element array") {
  BytecodeBuilder code;
  code.emitConstTid(1, 3);
  code.emitBoolConst(2, true);
  code.emitI32Const(3, 1);
  code.emitIntrinsic(intrinsic(IntrinsicId::ArrayNew), 3);
  code.emitMov(1, 0);
  code.emitI32Const(2, 0);
  code.emitI32Const(3, (12345 << 2) | 1);  // an object tag naming no object
  code.emitIntrinsic(intrinsic(IntrinsicId::ArraySet), 3);
  code.emitI32Const(0, 1);
  code.emitRet(0);
  auto module = test::buildModule({test::buildFunction("main", 4, 0, code)}, 0);
  withThreeClasses(module);
  const auto result = exec(module, 0, VmConfig{});
  INFO(result.trapMsg);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::InvalidHandle);
  CHECK(result.trapMsg.find("invalid reference in store write") != std::string::npos);
}

// The base and derived class each implement slot zero. An unrelated class
// deliberately implements the same slot and arity.
ModuleImage virtualReceiver(uint16_t receiverClass) {
  BytecodeBuilder caller;
  caller.emitNewObj(1, receiverClass);
  const auto site = static_cast<uint32_t>(caller.code().size());
  caller.emitCallVirtWindow(1, 0, 0, 0);
  caller.emitRet(0);
  auto main = test::buildFunction("main", 2, 0, caller);
  main.receiverSites = {{site, 1, 1}};
  BytecodeBuilder base;
  base.emitI32Const(0, 10);
  base.emitRet(0);
  BytecodeBuilder derived;
  derived.emitI32Const(0, 20);
  derived.emitRet(0);
  auto module = test::buildModule({std::move(main), test::buildFunction("Base.m", 1, 1, base, 1),
                                  test::buildFunction("Derived.m", 1, 1, derived, 1)}, 0);
  withThreeClasses(module);
  module.classVtables.resize(4);
  module.classVtables[1] = ModuleClassVtable{true, 0, {1}};
  module.classVtables[2] = ModuleClassVtable{true, 1, {2}};
  module.classVtables[3] = ModuleClassVtable{true, 0, {2}};
  return module;
}

// spec: VM-VER-014(7)
TEST_CASE("virtual dispatch checks its receiver against the site's class before choosing the slot") {
  for (uint16_t actual : std::initializer_list<uint16_t>{1, 2, 3}) {
    const auto result = exec(virtualReceiver(actual), 0, VmConfig{});
    INFO(result.trapMsg);
    if (actual == 3) {
      CHECK(result.trapped);
      CHECK(result.code == TrapCode::TypeMismatch);
    } else {
      CHECK_FALSE(result.trapped);
      CHECK(result.value == (actual == 1 ? 10 : 20));
    }
  }
}

// ---------------------------------------------------------------------------
// The verifier's kind rule.

constexpr VmValueType kKinds[] = {
    VmValueType::I32, VmValueType::Bool, VmValueType::String, VmValueType::Array,
    VmValueType::Handle, VmValueType::Object, VmValueType::TypeId,
    VmValueType::U8, VmValueType::F32, VmValueType::I64, VmValueType::F64};

bool movable(VmValueType destination, VmValueType source) {
  return destination == source ||
      (isRefValueType(destination) && isRefValueType(source)) ||
      (destination == VmValueType::I32 &&
       (source == VmValueType::U8 || source == VmValueType::I64));
}

// op 0: mov r0, r1; op 1: ld_local r0, l0; op 2: st_local l0, r0.
bool verifyMove(int op, VmValueType destination, VmValueType source,
                RmodValueSlotRole destinationRole, RmodValueSlotRole sourceRole,
                std::string& error) {
  BytecodeBuilder code;
  if (op == 0) code.emitMov(0, 1);
  if (op == 1) code.emitLdLocal(0, 0);
  if (op == 2) code.emitStLocal(0, 0);
  code.emitI32Const(2, 0);
  code.emitRet(2);
  auto fn = test::buildFunction("move", 3, 1, code);
  fn.regTypes = {VmValueType::I32, VmValueType::I32, VmValueType::I32};
  fn.regRoles.assign(3, RmodValueSlotRole::Ordinary);
  fn.localTypes = {VmValueType::I32};
  fn.localRoles = {RmodValueSlotRole::Ordinary};
  if (op == 0) {
    fn.regTypes[0] = destination;
    fn.regRoles[0] = destinationRole;
    fn.regTypes[1] = source;
    fn.regRoles[1] = sourceRole;
  } else if (op == 1) {
    fn.regTypes[0] = destination;
    fn.regRoles[0] = destinationRole;
    fn.localTypes[0] = source;
    fn.localRoles[0] = sourceRole;
  } else {
    fn.localTypes[0] = destination;
    fn.localRoles[0] = destinationRole;
    fn.regTypes[0] = source;
    fn.regRoles[0] = sourceRole;
  }
  return verify(test::buildModule({fn}, 0), &error);
}

// spec: VM-VER-013(1), VM-VER-013(2)
TEST_CASE("a move between ordinary slots keeps its value's kind") {
  const char* names[] = {"mov", "ld_local", "st_local"};
  for (int op = 0; op != 3; ++op) {
    for (const auto destination : kKinds) {
      for (const auto source : kKinds) {
        std::string error;
        const bool verified = verifyMove(op, destination, source, RmodValueSlotRole::Ordinary,
                                         RmodValueSlotRole::Ordinary, error);
        INFO(names[op] << " " << static_cast<int>(source) << " -> "
                       << static_cast<int>(destination) << ": " << error);
        CHECK(verified == movable(destination, source));
        if (!verified)
          CHECK(error.find(std::string(names[op]) + " cannot move ") != std::string::npos);
      }
    }
  }
}

// spec: VM-VER-013(3)
TEST_CASE("Transport and GenericAbi slots are left to the staging and exact-type rules") {
  for (const auto role : {RmodValueSlotRole::Transport, RmodValueSlotRole::GenericAbi}) {
    for (const auto other : {VmValueType::F64, VmValueType::I32, VmValueType::Object}) {
      INFO(static_cast<int>(role) << " " << static_cast<int>(other));
      std::string error;
      // The role is on a handle register (VM-VAL-005(2)), the other kind on
      // the other side: into it, out of it, and through a local.
      CHECK(verifyMove(0, VmValueType::Handle, other, role, RmodValueSlotRole::Ordinary, error));
      CHECK(verifyMove(0, other, VmValueType::Handle, RmodValueSlotRole::Ordinary, role, error));
      CHECK(verifyMove(1, VmValueType::Handle, other, role, RmodValueSlotRole::Ordinary, error));
      CHECK(verifyMove(2, other, VmValueType::Handle, RmodValueSlotRole::Ordinary, role, error));
    }
  }
}

// ---------------------------------------------------------------------------
// The loader's exact-type rule.

// TYPES of the RMOD image.
enum : uint32_t {
  tI32, tObject, tF64, tBase, tDerived, tOther, tString, tArrayI32, tArrayString,
  tArrayBase, tArrayDerived, tHandle,
};

RmodTypeRecord builtIn(RmodBuiltInType kind) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::BuiltIn;
  type.builtInKind = kind;
  return type;
}

RmodTypeRecord nominal(uint32_t nameSid) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::Nominal;
  type.moduleIdentitySid = 1;
  type.namespacePath = {2};
  type.nameSid = nameSid;
  return type;
}

RmodTypeRecord arrayOf(uint32_t element) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::Array;
  type.element = RmodClosedTypeUse{element, RmodNullability::NonNullable};
  return type;
}

struct SlotSpec {
  uint32_t type;
  RmodValueSlotRole role = RmodValueSlotRole::Ordinary;
  bool nullable = false;
};

RmodValueSlotDescriptor descriptor(const SlotSpec& slot, VmValueType& kind) {
  RmodValueSlotDescriptor out{};
  out.semanticType = RmodClosedTypeUse{
      slot.type, slot.nullable ? RmodNullability::Nullable : RmodNullability::NonNullable};
  out.role = slot.role;
  if (slot.role != RmodValueSlotRole::Ordinary) {
    out.kind = RmodCompilerValueKind::Handle;
    kind = VmValueType::Handle;
    return out;
  }
  switch (slot.type) {
    case tI32: out.kind = RmodCompilerValueKind::I32; kind = VmValueType::I32; break;
    case tF64: out.kind = RmodCompilerValueKind::F64; kind = VmValueType::F64; break;
    case tHandle: out.kind = RmodCompilerValueKind::Handle; kind = VmValueType::Handle; break;
    case tString: out.kind = RmodCompilerValueKind::Reference; kind = VmValueType::String; break;
    case tArrayI32: case tArrayString: case tArrayBase: case tArrayDerived:
      out.kind = RmodCompilerValueKind::Reference;
      kind = VmValueType::Array;
      break;
    default: out.kind = RmodCompilerValueKind::Reference; kind = VmValueType::Object; break;
  }
  return out;
}

// main: one move from `source` into `destination` (op as in verifyMove; for
// a local operand the local is the slot named), then return 0.
ModuleImage moveModule(int op, const SlotSpec& destination, const SlotSpec& source) {
  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {"", "moves.module", "Api", "Base", "Derived", "Other", "main"};
  image.rmodTypes = {builtIn(RmodBuiltInType::Int32), builtIn(RmodBuiltInType::Object),
                     builtIn(RmodBuiltInType::Float64), nominal(3), nominal(4), nominal(5),
                     builtIn(RmodBuiltInType::String), arrayOf(tI32), arrayOf(tString),
                     arrayOf(tBase), arrayOf(tDerived), builtIn(RmodBuiltInType::Handle)};
  image.rmodI32TypeIndex = tI32;
  for (const auto type : {tBase, tDerived, tOther}) {
    RmodModuleTypeLayout layout{};
    layout.typeIndex = type;
    layout.kind = RmodModuleLayoutKind::HeapObject;
    layout.headerSize = 4;
    layout.size = 4;
    layout.alignment = 4;
    image.rmodTypeLayouts.push_back(layout);
    RmodModuleClassDispatch dispatch{};
    dispatch.classTypeIndex = type;
    if (type == tDerived)
      dispatch.baseTypeIndex = tBase;
    image.rmodDispatchTables.push_back(dispatch);
  }

  BytecodeBuilder code;
  if (op == 0) code.emitMov(1, 2);
  if (op == 1) code.emitLdLocal(1, 0);
  if (op == 2) code.emitStLocal(0, 1);
  code.emitI32Const(0, 0);
  code.emitRet(0);

  // r0 is the result; r1 and r2, or r1 and l0, are the two sides.
  const SlotSpec result{tI32};
  const SlotSpec registerSpecs[] = {
      result, op == 2 ? source : destination, op == 0 ? source : SlotSpec{tI32}};
  const SlotSpec localSpec = op == 1 ? source : op == 2 ? destination : SlotSpec{tI32};

  VmFunction fn;
  fn.name = "main";
  fn.regCount = 3;
  fn.localCount = 1;
  RmodFunctionRecord record{};
  record.identity.ownerModuleSid = 1;
  record.identity.namespacePath = {2};
  record.identity.nameSid = 6;
  record.signature.returnType = RmodClosedTypeUse{tI32, RmodNullability::NonNullable};
  record.frame.registerCount = 3;
  record.frame.localCount = 1;
  record.frame.localStorage.resize(1);
  for (const auto& spec : registerSpecs) {
    VmValueType kind{};
    record.frame.registers.push_back(descriptor(spec, kind));
    fn.regTypes.push_back(kind);
    fn.regRoles.push_back(spec.role);
  }
  VmValueType localKind{};
  record.frame.locals.push_back(descriptor(localSpec, localKind));
  fn.localTypes = {localKind};
  fn.localRoles = {localSpec.role};
  fn.code = code.takeCode();
  record.body.codeSize = static_cast<uint32_t>(fn.code.size());
  image.functions.push_back(std::move(fn));
  image.rmodFunctions.push_back(std::move(record));
  return image;
}

bool loads(const ModuleImage& module, std::string& error) {
  std::vector<ModuleImage> images{module};
  LoadedProgram program;
  return test::loadPinnedFixtures(images, program, &error);
}

// spec: VM-VER-014(1), VM-VER-014(3), VM-VER-014(5)
TEST_CASE("class slots take only the same class, an ancestor or a descendant") {
  struct Case {
    uint32_t destination, source;
    bool loads;
  };
  for (int op = 0; op != 3; ++op) {
    for (const auto& item : {Case{tBase, tDerived, true},    // upcast
                             Case{tDerived, tBase, true},    // narrowing the compiler proved
                             Case{tBase, tBase, true},
                             Case{tBase, tOther, false},     // no object is both
                             Case{tOther, tDerived, false},
                             Case{tOther, tObject, true},    // out of the erased object
                             Case{tObject, tOther, true},
                             Case{tOther, tHandle, true}}) {
      std::string error;
      const bool loaded = loads(moveModule(op, {item.destination}, {item.source}), error);
      INFO(op << " " << item.source << " -> " << item.destination << ": " << error);
      CHECK(loaded == item.loads);
      if (!item.loads) {
        CHECK(error.find("cannot move") != std::string::npos);
        CHECK(error.find("Other") != std::string::npos);
      }
    }
  }
}

// spec: VM-VER-014(1), VM-VER-014(4), VM-VER-014(5)
TEST_CASE("array slots take only arrays whose elements can hold the same values") {
  struct Case {
    uint32_t destination, source;
    bool loads;
  };
  for (const auto& item : {Case{tArrayBase, tArrayDerived, true},
                           Case{tArrayDerived, tArrayBase, true},
                           Case{tArrayI32, tArrayString, false},
                           Case{tArrayString, tArrayI32, false},
                           Case{tArrayString, tArrayBase, true},  // left to the handle checks
                           Case{tObject, tArrayI32, true}}) {
    std::string error;
    const bool loaded = loads(moveModule(0, {item.destination}, {item.source}), error);
    INFO(item.source << " -> " << item.destination << ": " << error);
    CHECK(loaded == item.loads);
  }
}

// spec: VM-VER-014(1), VM-VER-014(2)
TEST_CASE("a generic ABI cell moves only to or from a slot of its own representation") {
  constexpr auto generic = RmodValueSlotRole::GenericAbi;
  struct Case {
    SlotSpec destination, source;
    bool loads;
  };
  for (const auto& item : {
           Case{{tI32}, {tI32, generic}, true},
           Case{{tI32, generic}, {tI32}, true},
           Case{{tF64}, {tI32, generic}, false},            // another scalar's bits
           Case{{tArrayI32}, {tF64, generic}, false},       // a scalar's bits as a reference
           Case{{tF64, generic}, {tArrayI32}, false},
           Case{{tHandle}, {tF64, generic}, false},
           Case{{tHandle}, {tF64, generic, true}, true},    // a nullable scalar is a box
           Case{{tF64, generic, true}, {tHandle}, true},
           Case{{tBase}, {tDerived, generic}, true},
           Case{{tOther}, {tBase, generic}, false},
           Case{{tBase, generic}, {tBase, generic}, true}}) {
    std::string error;
    const bool loaded = loads(moveModule(0, item.destination, item.source), error);
    INFO(item.source.type << " -> " << item.destination.type << ": " << error);
    CHECK(loaded == item.loads);
    if (!item.loads)
      CHECK(error.find("(generic ABI)") != std::string::npos);
  }
}

// spec: VM-VER-014(1), VM-VER-005(1)
TEST_CASE("a Transport register stays an untyped staging cell") {
  constexpr auto transport = RmodValueSlotRole::Transport;
  for (const auto& spec : {SlotSpec{tOther}, SlotSpec{tF64}, SlotSpec{tArrayI32}}) {
    std::string error;
    INFO(spec.type << ": " << error);
    CHECK(loads(moveModule(0, {tHandle, transport}, spec), error));
    CHECK(loads(moveModule(0, spec, {tHandle, transport}), error));
  }
}

}  // namespace
