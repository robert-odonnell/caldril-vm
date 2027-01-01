// What writes a typed register keeps its type (// VM-VER-015, VM-VER-016,
// VM-VER-017). Portable: these run natively and, under
// Node, in the WebAssembly build, so both machines are held to the same cases.
//
// Three parts:
// - what the run-time handle checks do with a constant or an integer result
//   in an object register (exec runs an in-memory image without
//   verification, so this stays observable);
// - the verifier's kind rule for constants, the i32 and bool families,
//   string constants, construction, indirect and one-slot field access, and
//   closure-call results;
// - the loader's rule for field access, returns, call results, function
//   types and generic ABI cells, over an RMOD image.

#include <cstdint>
#include <functional>
#include <string>
#include <tuple>
#include <vector>

#include "doctest.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace {

using namespace caldril::vm;

// ---------------------------------------------------------------------------
// What the run-time checks do today.

// The handle of the first object an empty heap allocates: object tag 1,
// slot 1, generation 0 (VM-VAL-003(1)).
constexpr int32_t kFirstObject = (1 << 2) | 1;

// main: make an object of class 1 holding 42, then write `bits` into an
// object register, by a constant or as an integer sum, and read field 0
// through it.
ModuleImage bitsReadAsObject(int32_t bits, bool sum) {
  BytecodeBuilder code;
  code.emitNewObj(1, 1);
  code.emitI32Const(2, 42);
  code.emitStField(1, 0, 2);
  if (sum) {
    code.emitI32Const(2, bits - 1);
    code.emitI32Const(3, 1);
    code.emitI32Add(4, 2, 3);
  } else {
    code.emitI32Const(4, bits);
  }
  code.emitLdField(0, 4, 0);
  code.emitRet(0);
  auto fn = test::buildFunction("main", 5, 0, code);
  fn.regTypes = {VmValueType::I32, VmValueType::Object, VmValueType::I32,
                 VmValueType::I32, VmValueType::Object};
  auto module = test::buildModule({std::move(fn)}, 0);
  module.classLayouts.resize(2);
  auto& layout = module.classLayouts[1];
  layout.isValid = true;
  layout.headerSlots = VmModule::kObjectHeaderSlots;
  layout.fieldCount = 1;
  layout.fieldIsRef = {0};
  return module;
}

// spec: VM-VER-015(2), VM-VER-015(3), VM-VAL-003(3)
TEST_CASE("an integer written into an object register reads a live object without a trap") {
  for (const bool sum : {false, true}) {
    INFO(sum);
    const auto module = bitsReadAsObject(kFirstObject, sum);
    const auto result = exec(module, 0, VmConfig{});
    INFO(result.trapMsg);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 42);

    // A handle that names nothing traps at its use (VM-VAL-003(2)).
    const auto stale = exec(bitsReadAsObject((7 << 2) | 1, sum), 0, VmConfig{});
    CHECK(stale.trapped);
    CHECK(stale.code == TrapCode::InvalidHandle);

    // The verifier now refuses the write before anything runs.
    std::string error;
    CHECK_FALSE(verify(module, &error));
    CHECK(error.find(sum ? "i32_add cannot write object storage"
                         : "i32_const writes only 0 (undefined) or 4 (null) into object storage") !=
          std::string::npos);
  }
}

// ---------------------------------------------------------------------------
// The verifier's kind rule.

constexpr VmValueType kKinds[] = {
    VmValueType::I32, VmValueType::Bool, VmValueType::String, VmValueType::Array,
    VmValueType::Handle, VmValueType::Object, VmValueType::TypeId,
    VmValueType::Cap, VmValueType::U8, VmValueType::F32,
    VmValueType::I64, VmValueType::F64};

bool scalar32(VmValueType kind) {
  return kind == VmValueType::I32 || kind == VmValueType::Bool || kind == VmValueType::U8 ||
      kind == VmValueType::F32;
}

bool wide(VmValueType kind) {
  return kind == VmValueType::I64 || kind == VmValueType::F64;
}

// One instruction over registers r0..r3 of the given kinds (Ordinary unless
// `roles` says otherwise), then `ret` of r4, an i32.
bool verifyOne(const std::function<void(BytecodeBuilder&)>& emit,
               std::vector<VmValueType> kinds, std::string& error,
               std::vector<RmodValueSlotRole> roles = {},
               const std::function<void(VmFunction&)>& adjust = {}) {
  BytecodeBuilder code;
  emit(code);
  code.emitI32Const(4, 0);
  code.emitRet(4);
  kinds.resize(4, VmValueType::I32);
  kinds.push_back(VmValueType::I32);
  auto fn = test::buildFunction("producer", 5, 0, code);
  fn.regTypes = kinds;
  if (!roles.empty()) {
    roles.resize(5, RmodValueSlotRole::Ordinary);
    fn.regRoles = roles;
  }
  if (adjust)
    adjust(fn);
  auto module = test::buildModule({fn}, 0);
  module.stringPool.push_back("text");
  error.clear();
  return verify(module, &error);
}

// spec: VM-VER-017(6)
TEST_CASE("typed task instructions reject wrong kinds and bad modes") {
  using T = VmValueType;
  std::string error;
  for (auto kind : kKinds) {
    INFO(static_cast<int>(kind));
    const auto operation = [&](Op op, T first, T second) {
      return verifyOne([&](BytecodeBuilder& code) { code.emitUnary(op, 0, 1); }, {first, second}, error);
    };
    CHECK(operation(Op::TASK_START, kind, T::Handle) == (kind == T::Object));
    CHECK(operation(Op::TASK_START, T::Object, kind) == (kind == T::Handle));
    CHECK(operation(Op::TASK_VIEW, kind, T::Object) == (kind == T::Object));
    CHECK(operation(Op::TASK_VIEW, T::Object, kind) == (kind == T::Object));
    CHECK(operation(Op::TASK_ID, kind, T::Object) == (kind == T::I32));
    CHECK(operation(Op::TASK_ID, T::I32, kind) == (kind == T::Object));
    for (const auto mode : {0, 1, 2, 255}) {
      const auto accepted = verifyOne([](BytecodeBuilder& code) { code.emitBoolConst(0, true); },
          {kind}, error, {}, [&](VmFunction& fn) {
            fn.code[0] = static_cast<uint8_t>(Op::AWAIT);
            fn.code[3] = static_cast<uint8_t>(mode);
          });
      CHECK(accepted == (kind == T::Object && mode <= 1));
    }
  }
}

// spec: VM-VER-015(1), VM-VER-015(2)
TEST_CASE("a constant writes 32-bit scalar bits, and a reference register only an absent reference") {
  for (const auto kind : kKinds) {
    INFO(static_cast<int>(kind));
    std::string error;
    const bool zero = verifyOne([](BytecodeBuilder& code) { code.emitI32Const(0, 0); }, {kind}, error);
    const bool five = verifyOne([](BytecodeBuilder& code) { code.emitI32Const(0, 5); }, {kind}, error);
    const bool flag = verifyOne([](BytecodeBuilder& code) { code.emitBoolConst(0, true); }, {kind}, error);
    // The two absent references, undefined and null. A capability takes neither.
    const bool null = verifyOne([](BytecodeBuilder& code) { code.emitI32Const(0, 4); }, {kind}, error);
    const bool eight = verifyOne([](BytecodeBuilder& code) { code.emitI32Const(0, 8); }, {kind}, error);
    CHECK(zero == (scalar32(kind) || isRefValueType(kind)));
    CHECK(null == zero);
    CHECK(eight == scalar32(kind));
    CHECK(five == scalar32(kind));
    CHECK(flag == scalar32(kind));
    if (isRefValueType(kind)) {
      verifyOne([](BytecodeBuilder& code) { code.emitI32Const(0, 5); }, {kind}, error);
      CHECK(error.find("i32_const writes only 0 (undefined) or 4 (null)") != std::string::npos);
    }
    if (wide(kind)) {
      verifyOne([](BytecodeBuilder& code) { code.emitI32Const(0, 0); }, {kind}, error);
      CHECK(error.find("i32_const cannot write") != std::string::npos);
    }
  }
}

// spec: VM-VER-007(5)
TEST_CASE("is_absent reads a typed reference and writes a boolean") {
  for (const auto kind : kKinds) {
    INFO(static_cast<int>(kind));
    std::string error;
    CHECK(verifyOne([](BytecodeBuilder& code) { code.emitUnary(Op::IS_ABSENT, 0, 1); },
                    {VmValueType::Bool, kind}, error) == isRefValueType(kind));
    CHECK(verifyOne([](BytecodeBuilder& code) { code.emitUnary(Op::IS_ABSENT, 0, 1); },
                    {kind, VmValueType::Object}, error) == (kind == VmValueType::Bool));
  }
  std::string error;
  CHECK_FALSE(verifyOne([](BytecodeBuilder& code) { code.emitUnary(Op::IS_ABSENT, 0, 1); },
                        {VmValueType::Bool, VmValueType::Handle}, error,
                        {RmodValueSlotRole::Ordinary, RmodValueSlotRole::Transport}));
  CHECK(error.find("requires a typed reference source") != std::string::npos);
  CHECK_FALSE(verifyOne([](BytecodeBuilder& code) { code.emitUnary(Op::IS_ABSENT, 0, 9); },
                        {VmValueType::Bool, VmValueType::Handle}, error));
}

// spec: OPCODE-009(1), VM-VAL-003(1)
TEST_CASE("is_absent holds for undefined and null and for no other handle") {
  const auto absent = [](int32_t handle) {
    BytecodeBuilder code;
    code.emitI32Const(0, handle);
    code.emitUnary(Op::IS_ABSENT, 1, 0);
    code.emitRet(1);
    const auto result = exec(test::buildModule({test::buildFunction("main", 2, 0, code)}, 0), 0, VmConfig{});
    CHECK_FALSE(result.trapped);
    return result.value;
  };
  CHECK(absent(kUndefinedHandle) == 1);
  CHECK(absent(kNullHandle) == 1);
  for (const auto handle : {1, 2, 3, 5, 6, 7, 8, 12, -4, kFirstObject})
    CHECK(absent(handle) == 0);
}

// spec: VM-VER-015(1), VM-VER-015(3)
TEST_CASE("the i32 and bool families write and read 32-bit scalars") {
  const auto add = [](BytecodeBuilder& code) { code.emitI32Add(0, 1, 2); };
  const auto less = [](BytecodeBuilder& code) { code.emitI32Lt(0, 1, 2); };
  const auto equal = [](BytecodeBuilder& code) { code.emitI32Eq(0, 1, 2); };
  const auto text = [](BytecodeBuilder& code) { code.emitStrEq(0, 1, 2); };
  const auto bools = [](BytecodeBuilder& code) { code.emitBoolNot(0, 1); };
  for (const auto kind : kKinds) {
    // Type ids and capabilities keep VM-VER-006 and VM-VER-011's own
    // checks and messages.
    if (kind == VmValueType::TypeId || kind == VmValueType::Cap)
      continue;
    INFO(static_cast<int>(kind));
    std::string error;
    // As a destination.
    CHECK(verifyOne(add, {kind}, error) == scalar32(kind));
    if (!scalar32(kind))
      CHECK(error.find("i32_add cannot write ") != std::string::npos);
    CHECK(verifyOne(bools, {kind, VmValueType::Bool}, error) == scalar32(kind));
    // As an operand.
    CHECK(verifyOne(add, {VmValueType::I32, kind}, error) == scalar32(kind));
    if (!scalar32(kind))
      CHECK(error.find("i32_add cannot read ") != std::string::npos);
    CHECK(verifyOne(less, {VmValueType::Bool, VmValueType::I32, kind}, error) == scalar32(kind));
    // Equality also compares references, by identity and against null.
    CHECK(verifyOne(equal, {VmValueType::Bool, kind, kind}, error) ==
          (scalar32(kind) || isRefValueType(kind)));
    CHECK(verifyOne(text, {VmValueType::Bool, kind, VmValueType::String}, error) ==
          (scalar32(kind) || isRefValueType(kind)));
  }
}

// spec: VM-VER-015(4)
TEST_CASE("a string constant writes a reference and a new object an object register") {
  for (const auto kind : kKinds) {
    if (kind == VmValueType::TypeId || kind == VmValueType::Cap)
      continue;
    INFO(static_cast<int>(kind));
    std::string error;
    CHECK(verifyOne([](BytecodeBuilder& code) { code.emitStringConst(0, 1); }, {kind}, error) ==
          isRefValueType(kind));
    if (!isRefValueType(kind))
      CHECK(error.find("string_const cannot write ") != std::string::npos);
    CHECK(verifyOne([](BytecodeBuilder& code) { code.emitNewObj(0, 1); }, {kind}, error) ==
          (kind == VmValueType::Object));
  }
}

// spec: VM-VER-015(6)
TEST_CASE("a one-slot field access moves no 64-bit register") {
  for (const auto kind : {VmValueType::I32, VmValueType::Object, VmValueType::F32,
                          VmValueType::I64, VmValueType::F64}) {
    INFO(static_cast<int>(kind));
    std::string error;
    CHECK(verifyOne([](BytecodeBuilder& code) { code.emitLdField(0, 1, 0); },
                    {kind, VmValueType::Object}, error) == !wide(kind));
    CHECK(verifyOne([](BytecodeBuilder& code) { code.emitStField(1, 0, 0); },
                    {kind, VmValueType::Object}, error) == !wide(kind));
  }
}

// spec: VM-VER-008(2), VM-VER-015(7), VM-VER-017(4)
TEST_CASE("a closure call's result register is left to its site signature") {
  const auto call = [](BytecodeBuilder& code) { code.emitCallClosureWindow(); };
  const auto site = [](VmFunction& fn) { fn.closureSites = {VmFunction::ClosureSite{0, 0, {}, {}, 1}}; };
  std::string error;
  // r0 is the result, r1 the closure. Every site names its signature, and the
  // loader holds a typed r0 to its result (VM-VER-019(3)), so the verifier
  // accepts any r0 here.
  for (const auto role : {RmodValueSlotRole::Transport, RmodValueSlotRole::Ordinary,
                          RmodValueSlotRole::GenericAbi}) {
    INFO(static_cast<int>(role));
    CHECK(verifyOne(call, {VmValueType::I32, VmValueType::Handle}, error,
                    {role, RmodValueSlotRole::Transport}, site));
  }
  CHECK(verifyOne(call, {VmValueType::I32, VmValueType::Handle}, error, {}, site));
  // A closure call the verifier has no site for is refused, whatever its r0.
  CHECK_FALSE(verifyOne(call, {VmValueType::Handle, VmValueType::Handle}, error,
                        {RmodValueSlotRole::Transport, RmodValueSlotRole::Transport}));
  CHECK(error.find("closure window has no resolved site") != std::string::npos);
  CHECK_FALSE(verifyOne(call, {VmValueType::I32, VmValueType::Handle}, error));
}

// spec: VM-VER-015(1)
TEST_CASE("Transport and GenericAbi registers are left to their own rules") {
  for (const auto role : {RmodValueSlotRole::Transport, RmodValueSlotRole::GenericAbi}) {
    INFO(static_cast<int>(role));
    std::string error;
    CHECK(verifyOne([](BytecodeBuilder& code) { code.emitI32Const(0, 5); }, {VmValueType::Handle},
                    error, {role}));
    CHECK(verifyOne([](BytecodeBuilder& code) { code.emitI32Add(0, 1, 1); }, {VmValueType::Handle},
                    error, {role}));
    CHECK(verifyOne([](BytecodeBuilder& code) { code.emitI32Add(1, 0, 0); },
                    {VmValueType::Handle, VmValueType::I32}, error, {role}));
  }
}

// ---------------------------------------------------------------------------
// The loader's rule.

// TYPES of the RMOD image.
enum : uint32_t {
  tI32, tObject, tF64, tBase, tDerived, tOther, tString, tHandle, tVoid, tEnv,
  tFnI32F64,     // (i32) -> f64, the closure's own type
  tFnI32Base,    // (i32) -> Base
  tFnI32Object,  // (i32) -> object
  tFnI32Derived, // (i32) -> Derived
  tFnF64F64,     // (f64) -> f64
  tFnI32Void,    // (i32) -> void
  tFnNone,       // () -> f64
  tBool,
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

RmodTypeRecord function(std::vector<uint32_t> parameters, uint32_t result) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::Function;
  type.returnType = RmodClosedTypeUse{result, RmodNullability::NonNullable};
  for (const auto parameter : parameters)
    type.parameters.push_back(RmodParameterType{
        RmodClosedTypeUse{parameter, RmodNullability::NonNullable}, RmodPassStyle::Value,
        RmodMutability::Immutable});
  return type;
}

bool isFunctionType(uint32_t type) {
  return type >= tFnI32F64 && type <= tFnNone;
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
  if (slot.role != RmodValueSlotRole::Ordinary || slot.type == tHandle || isFunctionType(slot.type)) {
    out.kind = RmodCompilerValueKind::Handle;
    kind = VmValueType::Handle;
    return out;
  }
  switch (slot.type) {
    case tI32: out.kind = RmodCompilerValueKind::I32; kind = VmValueType::I32; break;
    case tBool: out.kind = RmodCompilerValueKind::Bool; kind = VmValueType::Bool; break;
    case tF64: out.kind = RmodCompilerValueKind::F64; kind = VmValueType::F64; break;
    case tString: out.kind = RmodCompilerValueKind::Reference; kind = VmValueType::String; break;
    default: out.kind = RmodCompilerValueKind::Reference; kind = VmValueType::Object; break;
  }
  return out;
}

RmodFunctionRecord record(uint32_t nameSid, std::vector<uint32_t> parameters, uint32_t result) {
  RmodFunctionRecord out{};
  out.identity.ownerModuleSid = 1;
  out.identity.namespacePath = {2};
  out.identity.nameSid = nameSid;
  for (const auto parameter : parameters)
    out.signature.parameters.push_back(RmodParameterType{
        RmodClosedTypeUse{parameter, RmodNullability::NonNullable}, RmodPassStyle::Value,
        RmodMutability::Immutable});
  out.signature.returnType = RmodClosedTypeUse{result, RmodNullability::NonNullable};
  return out;
}

void addFunction(ModuleImage& image, RmodFunctionRecord rmod, const std::string& name,
                 const std::vector<SlotSpec>& registers, const std::vector<SlotSpec>& locals,
                 BytecodeBuilder& code) {
  VmFunction fn;
  fn.name = name;
  fn.regCount = static_cast<uint16_t>(registers.size());
  fn.localCount = static_cast<uint16_t>(locals.size());
  fn.argCount = static_cast<uint16_t>(rmod.signature.parameters.size());
  rmod.frame.registerCount = fn.regCount;
  rmod.frame.localCount = fn.localCount;
  rmod.frame.argumentCount = fn.argCount;
  rmod.frame.localStorage.resize(locals.size());
  for (const auto& spec : registers) {
    VmValueType kind{};
    rmod.frame.registers.push_back(descriptor(spec, kind));
    fn.regTypes.push_back(kind);
    fn.regRoles.push_back(spec.role);
  }
  for (const auto& spec : locals) {
    VmValueType kind{};
    rmod.frame.locals.push_back(descriptor(spec, kind));
    fn.localTypes.push_back(kind);
    fn.localRoles.push_back(spec.role);
  }
  fn.code = code.takeCode();
  rmod.body.codeSize = static_cast<uint32_t>(fn.code.size());
  image.functions.push_back(std::move(fn));
  image.rmodFunctions.push_back(std::move(rmod));
}

// Classes Base (field slot 0 an i32, slot 1 a Base), Derived (based on
// Base) and Other (slot 0 an Other, slot 1 an i32); a closure whose
// environment is Env and whose body, function 1, has type (i32) -> f64; and
// function 2, `callee`, which returns an f64. Function 0, `main`, runs `body`
// over `registers` and declares `result`.
ModuleImage flowModule(const std::vector<SlotSpec>& registers,
                       const std::function<void(BytecodeBuilder&)>& body,
                       uint32_t result = tI32) {
  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {"", "flow.module", "Api", "Base", "Derived", "Other", "main", "Env",
                      "<>closure", "callee", "text"};
  image.rmodTypes = {builtIn(RmodBuiltInType::Int32), builtIn(RmodBuiltInType::Object),
                     builtIn(RmodBuiltInType::Float64), nominal(3), nominal(4), nominal(5),
                     builtIn(RmodBuiltInType::String), builtIn(RmodBuiltInType::Handle),
                     builtIn(RmodBuiltInType::Void), nominal(7),
                     function({tI32}, tF64), function({tI32}, tBase), function({tI32}, tObject),
                     function({tI32}, tDerived), function({tF64}, tF64),
                     function({tI32}, tVoid), function({}, tF64),
                     builtIn(RmodBuiltInType::Boolean)};
  image.rmodI32TypeIndex = tI32;
  auto heap = [](uint32_t type, std::vector<RmodModuleFieldLayout> fields) {
    RmodModuleTypeLayout layout{};
    layout.typeIndex = type;
    layout.kind = RmodModuleLayoutKind::HeapObject;
    layout.headerSize = 4;
    layout.size = 4 + 4 * static_cast<uint32_t>(fields.size());
    layout.alignment = 4;
    for (const auto& field : fields) {
      if (field.isReference)
        layout.referenceOffsets.push_back(field.offset);
    }
    layout.fields = std::move(fields);
    return layout;
  };
  const RmodModuleFieldLayout i32At4{4, 4, 4, false, false, tI32};
  const RmodModuleFieldLayout baseAt8{8, 4, 4, true, false, tBase};
  image.rmodTypeLayouts = {heap(tBase, {i32At4, baseAt8}), heap(tDerived, {i32At4, baseAt8}),
                           heap(tOther, {{4, 4, 4, true, false, tOther}, {8, 4, 4, false, false, tI32}}),
                           heap(tEnv, {})};
  for (const auto type : {tBase, tDerived, tOther, tEnv}) {
    RmodModuleClassDispatch dispatch{};
    dispatch.classTypeIndex = type;
    if (type == tDerived)
      dispatch.baseTypeIndex = tBase;
    image.rmodDispatchTables.push_back(dispatch);
  }
  image.rmodClosures.push_back(RmodClosureDefinition{tEnv, 1});

  BytecodeBuilder mainCode;
  body(mainCode);
  addFunction(image, record(6, {}, result), "main", registers, {{tI32}}, mainCode);

  BytecodeBuilder closureCode;
  closureCode.emitF64ConstBits(0, 0);
  closureCode.emitRet(0);
  addFunction(image, record(8, {tEnv, tI32}, tF64), "<>closure", {{tF64}}, {{tEnv}, {tI32}},
              closureCode);

  BytecodeBuilder calleeCode;
  calleeCode.emitF64ConstBits(0, 0);
  calleeCode.emitRet(0);
  addFunction(image, record(9, {}, tF64), "callee", {{tF64}}, {}, calleeCode);
  return image;
}

bool loads(ModuleImage module, std::string& error) {
  std::vector<ModuleImage> images{std::move(module)};
  LoadedProgram program;
  error.clear();
  return test::loadPinnedFixtures(images, program, &error);
}

// spec: VM-VER-007(4)
TEST_CASE("the loader checks the exact scalar or reference written by a cast") {
  for (const auto& [dest, target, valid] : {
           std::tuple{tF64, tF64, true}, std::tuple{tF64, tI32, false},
           std::tuple{tOther, tBase, false}, std::tuple{tBase, tBase, true}}) {
    auto image = flowModule({{tI32}, {dest}, {tObject}},
        [](BytecodeBuilder& code) { code.emitI32Const(0, 0); code.emitRet(0); });
    auto& bytes = image.functions[0].code;
    bytes.insert(bytes.begin(), {static_cast<uint8_t>(Op::CAST), 1, 0, 2, 0, 255, 255, 255, 255});
    auto& body = image.rmodFunctions[0].body;
    body.codeSize = static_cast<uint32_t>(bytes.size());
    RmodBodyPatchSite patch;
    patch.destination = {0, 2};
    patch.type.kind = RmodTypeReferenceKind::Closed;
    patch.type.closedType = {target, RmodNullability::NonNullable};
    body.patches.push_back(patch);
    std::string error;
    const auto accepted = loads(std::move(image), error);
    INFO(error);
    CHECK(accepted == valid);
    if (!valid)
      CHECK(error.find("disagrees with exact target") != std::string::npos);
  }
}

// spec: VM-VER-017(6)
TEST_CASE("a class without the task role cannot witness a task") {
  for (auto op : {Op::TASK_ID, Op::TASK_VIEW, Op::AWAIT}) {
    auto image = flowModule({{tI32}, {tBase}, {tBase}}, [op](BytecodeBuilder& code) {
      if (op == Op::AWAIT) code.emitBoolConst(1, true);
      else code.emitUnary(op, op == Op::TASK_ID ? 0 : 1, 2);
      code.emitI32Const(0, 0);
      code.emitRet(0);
    });
    image.functions[0].code[0] = static_cast<uint8_t>(op);
    std::string error;
    CHECK_FALSE(loads(image, error));
    CHECK((error.find("task") != std::string::npos || error.find("await") != std::string::npos));
  }
}

// spec: VM-VER-014(10)
TEST_CASE("an array read view requires its own exact target and a reference") {
  constexpr uint32_t view = tBool + 1;
  auto image = flowModule({{tI32}, {view}, {tObject}}, [](BytecodeBuilder& code) {
    code.emitTypeOperation(Op::ARRAY_VIEW, 1, 2);
    code.emitI32Const(0, 0);
    code.emitRet(0);
  });
  RmodTypeRecord array{};
  array.kind = RmodTypeKind::Array;
  array.element = {tObject, RmodNullability::Nullable};
  image.rmodTypes.push_back(array);
  image.functions[0].regTypes[1] = VmValueType::Array;
  auto& patches = image.rmodFunctions[0].body.patches;
  RmodBodyPatchSite patch;
  patch.destination = {0, 2};
  patch.type.kind = RmodTypeReferenceKind::Closed;
  patch.type.closedType = {view, RmodNullability::NonNullable};
  patches.push_back(patch);
  std::string error;
  const bool accepted = loads(image, error);
  INFO(error);
  REQUIRE(accepted);
  // spec: VM-LAYOUT-011(5). The expected id comes from the
  // resolved element, not from the register or the local type index.
  std::vector<ModuleImage> images{image};
  LoadedProgram program;
  REQUIRE(test::loadPinnedFixtures(images, program, &error));
  const auto& elements = program.modules[0].image->functions[0].arrayElements;
  REQUIRE(elements.size() == 3);
  CHECK(elements[0] == 0);
  CHECK(elements[1] == program.objectTypeId);
  CHECK(elements[2] == 0);
  auto& code = image.functions[0].code;
  for (const auto byte : {1, 3, 5}) {
    const auto old = code[byte];
    code[byte] = 0;
    CHECK_FALSE(loads(image, error));
    code[byte] = old;
  }
  patches[0].type.closedType.typeIndex = tObject;
  code[1] = 2;
  CHECK_FALSE(loads(image, error));
  patches[0] = patch;
  code[1] = 1;
  patches[0].destination.operandOrdinal = 1;
  CHECK_FALSE(loads(image, error));
  patches.clear();
  CHECK_FALSE(loads(image, error));
}

// main's tail: return r0, an i32.
void returnZero(BytecodeBuilder& code) {
  code.emitI32Const(0, 0);
  code.emitRet(0);
}

// spec: VM-VER-016(1), VM-VER-016(2), VM-VER-016(3)
TEST_CASE("a field load and store keep the field's storage and type") {
  struct Case {
    uint32_t base;
    uint16_t field;
    SlotSpec value;
    bool loads;
  };
  // r1 is the value, r2 the base.
  for (const bool load : {true, false}) {
    for (const auto& item : {Case{tBase, 0, {tI32}, true},
                             Case{tBase, 1, {tBase}, true},
                             Case{tBase, 1, {tDerived}, true},  // a narrowing the compiler proved
                             Case{tDerived, 1, {tBase}, true},  // an inherited field
                             Case{tBase, 1, {tOther}, false},   // no object is both
                             Case{tBase, 1, {tI32}, false},     // a reference as integer bits
                             Case{tBase, 0, {tBase}, false},    // integer bits as a reference
                             Case{tOther, 0, {tBase}, false},
                             Case{tBase, 1, {tObject}, true},
                             Case{tBase, 1, {tBase, RmodValueSlotRole::GenericAbi}, true},
                             Case{tBase, 1, {tF64, RmodValueSlotRole::GenericAbi}, false},
                             Case{tBase, 0, {tI32, RmodValueSlotRole::GenericAbi}, true},
                             Case{tBase, 1, {tHandle, RmodValueSlotRole::Transport}, true}}) {
      std::string error;
      const bool loaded = loads(
          flowModule({{tI32}, item.value, {item.base}},
                     [&](BytecodeBuilder& code) {
                       if (load)
                         code.emitLdField(1, 2, item.field);
                       else
                         code.emitStField(2, item.field, 1);
                       returnZero(code);
                     }),
          error);
      INFO((load ? "ld_field " : "st_field ") << item.base << "." << item.field << " "
                                              << item.value.type << ": " << error);
      CHECK(loaded == item.loads);
      if (!item.loads)
        CHECK(error.find(load ? "ld_field cannot move " : "st_field cannot move ") !=
              std::string::npos);
    }
  }
}

// spec: VM-VER-016(1), VM-VER-016(4)
TEST_CASE("a field access names a field of its base's class, or is left to the run time") {
  std::string error;
  auto access = [&](SlotSpec base, uint16_t field) {
    return loads(flowModule({{tI32}, {tI32}, base},
                            [&](BytecodeBuilder& code) {
                              code.emitLdField(1, 2, field);
                              returnZero(code);
                            }),
                 error);
  };
  CHECK_FALSE(access({tBase}, 5));
  INFO(error);
  CHECK(error.find("ld_field names field slot 5, which flow.module.Api.Base does not have") != std::string::npos);
  // An erased base resolves against the object's own class at run time.
  CHECK(access({tObject}, 1));
  CHECK(access({tHandle, RmodValueSlotRole::Transport}, 1));
}

// spec: VM-VER-017(1)
TEST_CASE("a function returns its declared type") {
  struct Case {
    uint32_t result;
    SlotSpec value;
    bool loads;
  };
  for (const auto& item : {Case{tBase, {tDerived}, true},
                           Case{tBase, {tOther}, false},
                           Case{tString, {tI32}, false},
                           Case{tF64, {tI32}, false},
                           Case{tF64, {tF64}, true},
                           Case{tI32, {tI32}, true},
                           Case{tVoid, {tOther}, true},  // a void result is never read
                           Case{tBase, {tHandle, RmodValueSlotRole::Transport}, true},
                           Case{tBase, {tF64, RmodValueSlotRole::GenericAbi}, false}}) {
    std::string error;
    const bool loaded = loads(flowModule({{tI32}, item.value},
                                         [](BytecodeBuilder& code) { code.emitRet(1); },
                                         item.result),
                              error);
    INFO(item.value.type << " from " << item.result << ": " << error);
    CHECK(loaded == item.loads);
    if (!item.loads)
      CHECK(error.find("ret cannot return ") != std::string::npos);
  }
}

// spec: VM-VER-017(2)
TEST_CASE("a call's result written into a typed r0 is its callee's declared type") {
  for (const auto& item : {std::pair{SlotSpec{tF64}, true}, std::pair{SlotSpec{tBase}, false},
                           std::pair{SlotSpec{tI32}, false},
                           std::pair{SlotSpec{tHandle, RmodValueSlotRole::Transport}, true}}) {
    std::string error;
    const bool loaded = loads(flowModule({item.first, {tI32}},
                                         [](BytecodeBuilder& code) {
                                           code.emitCall(2);
                                           code.emitI32Const(1, 0);
                                           code.emitRet(1);
                                         }),
                              error);
    INFO(item.first.type << ": " << error);
    CHECK(loaded == item.second);
    if (!item.second)
      CHECK(error.find("call cannot write its callee's f64") != std::string::npos);
  }
}

// spec: VM-EXEC-005, VM-EXEC-008
TEST_CASE("call windows preserve other caller registers across nested and void calls") {
  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {"", "windows", "Api", "main", "sum", "wrapper", "pause"};
  image.rmodTypes = {builtIn(RmodBuiltInType::Int32), builtIn(RmodBuiltInType::Void)};
  image.rmodI32TypeIndex = tI32;
  constexpr uint32_t voidType = 1;

  BytecodeBuilder main;
  main.emitI32Const(0, 100);
  main.emitI32Const(2, 19);
  main.emitI32Const(3, 23);
  main.emitTernary(Op::CALL_WINDOW, 2, 2, 3);
  main.emitTernary(Op::CALL_WINDOW, 3, 4, kNoCallResult);
  main.emitI32Add(0, 0, 3);
  main.emitRet(0);
  addFunction(image, record(3, {}, tI32), "main", std::vector<SlotSpec>(4, {tI32}), {}, main);

  BytecodeBuilder sum;
  sum.emitLdLocal(0, 0);
  sum.emitLdLocal(1, 1);
  sum.emitI32Add(1, 0, 1);
  sum.emitRet(1);
  addFunction(image, record(4, {tI32, tI32}, tI32), "sum", {{tI32}, {tI32}}, {{tI32}, {tI32}}, sum);

  BytecodeBuilder wrapper;
  wrapper.emitLdLocal(1, 0);
  wrapper.emitLdLocal(2, 1);
  wrapper.emitTernary(Op::CALL_WINDOW, 1, 1, 1);
  wrapper.emitRet(1);
  addFunction(image, record(5, {tI32, tI32}, tI32), "wrapper",
              {{tI32}, {tI32}, {tI32}}, {{tI32}, {tI32}}, wrapper);

  BytecodeBuilder pause;
  pause.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberYield), 0);
  pause.emitI32Const(0, 17);
  pause.emitRet(0);
  addFunction(image, record(6, {}, voidType), "pause", {{tI32}}, {}, pause);

  const auto result = exec(image, 0);
  INFO(result.trapMsg);
  REQUIRE_FALSE(result.trapped);
  CHECK(result.value == 142);
}

// spec: VM-VER-008(4), VM-VER-017(2)
TEST_CASE("the loader verifies explicit call windows against the target signature") {
  auto check = [](uint16_t target, uint16_t first, uint16_t result) {
    std::string error;
    const bool ok = loads(flowModule({{tI32}, {tEnv}, {tI32}, {tF64}},
        [&](BytecodeBuilder& code) {
          code.emitTernary(Op::CALL_WINDOW, target, first, result);
          returnZero(code);
        }), error);
    INFO(target << " " << first << " " << result << ": " << error);
    return ok;
  };
  CHECK(check(1, 1, 3));
  CHECK_FALSE(check(1, 2, 3)); // first argument does not hold an environment
  CHECK_FALSE(check(1, 3, 3)); // window extends beyond the frame
  CHECK(check(2, 4, 3));       // zero arguments at the end of the frame
  CHECK_FALSE(check(2, 5, 3));
  CHECK_FALSE(check(2, 0, 0)); // destination has the wrong type
  CHECK_FALSE(check(2, 0, kNoCallResult));
}

// spec: VM-VER-017(3)
TEST_CASE("a function-typed slot holds only closures its type can call") {
  struct Case {
    uint32_t destination, source;
    bool loads;
  };
  for (const auto& item : {Case{tFnI32Object, tFnI32Base, true},   // a wider result
                           Case{tFnI32Derived, tFnI32Base, true},  // a narrowing the compiler proved
                           Case{tFnI32Base, tFnI32F64, false},     // f64 bits as a Base
                           Case{tFnF64F64, tFnI32F64, false},      // an i32 argument read as f64
                           // A closure of () -> f64 is callable through (i32) -> f64, so
                           // one slot may hold what the other does: the widening, and the
                           // narrowing the compiler proved.
                           Case{tFnI32F64, tFnNone, true},
                           Case{tFnNone, tFnI32F64, true},
                           Case{tFnNone, tFnI32Base, false},       // neither: f64 or Base
                           Case{tFnI32Void, tFnI32F64, true},      // the result is never read
                           Case{tFnI32F64, tEnv, true},            // the closure's own type
                           Case{tFnI32Base, tEnv, false},
                           Case{tEnv, tFnI32Object, false},
                           Case{tFnI32F64, tOther, false},         // a class that is no closure
                           Case{tFnI32F64, tObject, true}}) {      // out of the erased object
    std::string error;
    const bool loaded = loads(flowModule({{tI32}, {item.destination}, {item.source}},
                                         [](BytecodeBuilder& code) {
                                           code.emitMov(1, 2);
                                           returnZero(code);
                                         }),
                              error);
    INFO(item.source << " -> " << item.destination << ": " << error);
    CHECK(loaded == item.loads);
    if (!item.loads)
      CHECK(error.find("mov cannot move ") != std::string::npos);
  }
}

// spec: VM-VER-015(8)
TEST_CASE("a generic ABI cell takes only bits of its own representation") {
  constexpr auto generic = RmodValueSlotRole::GenericAbi;
  struct Case {
    SlotSpec destination;
    std::function<void(BytecodeBuilder&)> write;
    bool loads;
  };
  for (const auto& item : {
           Case{{tBase, generic}, [](BytecodeBuilder& code) { code.emitI32Const(1, 0); }, true},
           Case{{tBase, generic}, [](BytecodeBuilder& code) { code.emitI32Const(1, 4); }, true},
           Case{{tF64, generic, true}, [](BytecodeBuilder& code) { code.emitI32Const(1, 4); }, true},
           Case{{tBase, generic}, [](BytecodeBuilder& code) { code.emitI32Const(1, 8); }, false},
           Case{{tBase, generic}, [](BytecodeBuilder& code) { code.emitI32Const(1, 5); }, false},
           Case{{tI32, generic}, [](BytecodeBuilder& code) { code.emitI32Const(1, 5); }, true},
           Case{{tBase, generic}, [](BytecodeBuilder& code) { code.emitI32Add(1, 0, 0); }, false},
           Case{{tF64, generic, true}, [](BytecodeBuilder& code) { code.emitBoolConst(1, true); }, false},
           Case{{tI32, generic}, [](BytecodeBuilder& code) { code.emitI32Add(1, 0, 0); }, true},
           Case{{tI32, generic}, [](BytecodeBuilder& code) { code.emitStringConst(1, 10); }, false},
           Case{{tString, generic}, [](BytecodeBuilder& code) { code.emitStringConst(1, 10); }, true}}) {
    std::string error;
    const bool loaded = loads(flowModule({{tI32}, item.destination},
                                         [&](BytecodeBuilder& code) {
                                           code.emitI32Const(0, 1);
                                           item.write(code);
                                           returnZero(code);
                                         }),
                              error);
    INFO(item.destination.type << ": " << error);
    CHECK(loaded == item.loads);
    if (!item.loads)
      CHECK(error.find("(generic ABI) storage") != std::string::npos);
  }
}

// spec: VM-VER-007(5)
TEST_CASE("is_absent refuses a generic ABI cell whose bits are a scalar") {
  constexpr auto generic = RmodValueSlotRole::GenericAbi;
  for (const auto& [source, accepted] : std::vector<std::pair<SlotSpec, bool>>{
           {{tBase, generic}, true}, {{tF64, generic, true}, true},
           {{tF64, generic}, false}, {{tI32, generic}, false}, {{tHandle}, true}}) {
    std::string error;
    auto registers = std::vector<SlotSpec>{{tI32}, source, {tBool}};
    const bool loaded = loads(flowModule(registers, [](BytecodeBuilder& code) {
                                code.emitI32Const(1, 0);
                                code.emitUnary(Op::IS_ABSENT, 2, 1);
                                returnZero(code);
                              }), error);
    INFO(source.type << ": " << error);
    CHECK(loaded == accepted);
    if (!accepted)
      CHECK(error.find("is_absent requires a typed reference source") != std::string::npos);
  }
}

}  // namespace
