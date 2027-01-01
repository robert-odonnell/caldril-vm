// The verifier's stricter checks.
// Portable: these run natively and, under Node, in the WebAssembly build, so
// both machines are held to the same cases.
//
// Two parts:
// - a closure call's site signature: Closure evidence, which every
//   CALL_CLOSURE carries (owner, 14 item 64), checked structurally and at
//   load (VM-LOAD-015(1), VM-VER-019), and the closure each call receives,
//   at run time (VM-EXEC-017);
// - field access through any base, checked at run time against the object's
//   own slot (VM-VAL-009).

#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include "doctest.h"
#include "runtime/vm/interface_call_sites.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_opcodes.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace {

using namespace caldril::vm;

// ---------------------------------------------------------------------------
// An RMOD image with classes, a closure and function types.

// TYPES of the image.
enum : uint32_t {
  tI32, tObject, tF64, tBase, tOther, tString, tHandle, tVoid, tEnv, tTypeId, tPair,
  tFnI32F64,     // (i32) -> f64, the closure's own type
  tFnI32Base,    // (i32) -> Base
  tFnI32Object,  // (i32) -> object
  tFnF64F64,     // (f64) -> f64
  tFnI32Void,    // (i32) -> void
  tFnNone,       // () -> f64
};

enum : uint32_t { sEmpty, sModule, sApi, sBase, sOther, sMain, sEnv, sClosure, sPair, sMake, sText };

RmodTypeRecord builtIn(RmodBuiltInType kind) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::BuiltIn;
  type.builtInKind = kind;
  return type;
}

RmodTypeRecord nominal(uint32_t nameSid) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::Nominal;
  type.moduleIdentitySid = sModule;
  type.namespacePath = {sApi};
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
  return type >= tFnI32F64;
}

RmodTypeReference closedType(uint32_t index) {
  RmodTypeReference reference{};
  reference.kind = RmodTypeReferenceKind::Closed;
  reference.closedType = RmodClosedTypeUse{index, RmodNullability::NonNullable};
  return reference;
}

struct SlotSpec {
  uint32_t type;
  RmodValueSlotRole role = RmodValueSlotRole::Ordinary;
};

RmodValueSlotDescriptor descriptor(const SlotSpec& slot, VmValueType& kind) {
  RmodValueSlotDescriptor out{};
  out.semanticType = RmodClosedTypeUse{slot.type, RmodNullability::NonNullable};
  out.role = slot.role;
  if (slot.type == tTypeId) {
    out.kind = RmodCompilerValueKind::TypeWitness;
    kind = VmValueType::TypeId;
    return out;
  }
  if (slot.role != RmodValueSlotRole::Ordinary || slot.type == tHandle || isFunctionType(slot.type)) {
    out.kind = RmodCompilerValueKind::Handle;
    kind = VmValueType::Handle;
    return out;
  }
  switch (slot.type) {
    case tI32: out.kind = RmodCompilerValueKind::I32; kind = VmValueType::I32; break;
    case tF64: out.kind = RmodCompilerValueKind::F64; kind = VmValueType::F64; break;
    case tString: out.kind = RmodCompilerValueKind::Reference; kind = VmValueType::String; break;
    default: out.kind = RmodCompilerValueKind::Reference; kind = VmValueType::Object; break;
  }
  return out;
}

RmodFunctionRecord record(uint32_t nameSid, std::vector<uint32_t> parameters, uint32_t result) {
  RmodFunctionRecord out{};
  out.identity.ownerModuleSid = sModule;
  out.identity.namespacePath = {sApi};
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

// A closure site signature: the function type `type`, whose signature is
// `parameters` -> `result`.
RmodIndirectCallEvidence closureSite(uint32_t pc, uint32_t type, std::vector<uint32_t> parameters,
                                     uint32_t result) {
  RmodIndirectCallEvidence evidence{};
  evidence.instructionOffset = pc;
  evidence.kind = RmodIndirectCallDispatchKind::Closure;
  evidence.dispatchType = closedType(type);
  for (const auto parameter : parameters)
    evidence.signature.parameters.push_back(
        RmodContractParameter{closedType(parameter), RmodPassStyle::Value, RmodMutability::Immutable});
  evidence.signature.returnType = closedType(result);
  return evidence;
}

// Classes Base and Other; a closure whose environment is Env and whose body,
// function 1, has type (i32) -> f64. Function 0, `main`, makes an Env, stages
// it in r1 and 5 in r2, and calls it with a window from r1, then returns 42.
// `site` names the call's site signature, by default the closure's own type
// (i32) -> f64; an empty `site` names none, which the loader refuses. r0, r1
// and r2 are `window`: the result, the closure and the argument. r3 is the
// witness, r4 the Env, r5 an i32 and r6 a Transport register, which the closure
// and the argument pass through, so the loader does not see what they hold.
struct ClosureCall {
  std::vector<SlotSpec> window{{tF64}, {tFnI32F64}, {tI32}};
  uint16_t result = 0;  // kNoCallResult at a void site
  std::function<RmodIndirectCallEvidence(uint32_t pc)> site = [](uint32_t pc) {
    return closureSite(pc, tFnI32F64, {tI32}, tF64);
  };
  bool stageClosure = true;  // r1 <- the Env; otherwise r1 <- r5, an integer
};

ModuleImage closureModule(const ClosureCall& call) {
  ModuleImage image;
  image.moduleNameSid = sModule;
  image.stringPool = {"", "stricter.checks", "Api", "Base", "Other", "main", "Env", "<>closure",
                      "Pair", "make", "text"};
  image.rmodTypes = {builtIn(RmodBuiltInType::Int32), builtIn(RmodBuiltInType::Object),
                     builtIn(RmodBuiltInType::Float64), nominal(sBase), nominal(sOther),
                     builtIn(RmodBuiltInType::String), builtIn(RmodBuiltInType::Handle),
                     builtIn(RmodBuiltInType::Void), nominal(sEnv),
                     builtIn(RmodBuiltInType::RuntimeTypeId), nominal(sPair),
                     function({tI32}, tF64), function({tI32}, tBase), function({tI32}, tObject),
                     function({tF64}, tF64), function({tI32}, tVoid), function({}, tF64)};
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
  RmodModuleTypeLayout pair{};
  pair.typeIndex = tPair;
  pair.kind = RmodModuleLayoutKind::Struct;
  pair.size = 8;
  pair.alignment = 4;
  pair.fields = {RmodModuleFieldLayout{0, 4, 4, false, false, tI32},
                 RmodModuleFieldLayout{4, 4, 4, false, false, tI32}};
  image.rmodTypeLayouts = {heap(tBase, {{4, 4, 4, false, false, tI32}}),
                           heap(tOther, {{4, 4, 4, true, false, tOther}}), heap(tEnv, {}), pair};
  for (const auto type : {tBase, tOther, tEnv}) {
    RmodModuleClassDispatch dispatch{};
    dispatch.classTypeIndex = type;
    image.rmodDispatchTables.push_back(dispatch);
  }
  image.rmodClosures.push_back(RmodClosureDefinition{tEnv, 1});

  BytecodeBuilder mainCode;
  RmodBodyPatchSite witness{};
  witness.kind = RmodBodyPatchKind::ConstTid;
  witness.destination = RmodOperandLocation{static_cast<uint32_t>(mainCode.code().size()), 1};
  witness.type = closedType(tEnv);
  mainCode.emitNewObj(4);
  mainCode.emitI32Const(5, 1000);  // names no object
  mainCode.emitMov(6, call.stageClosure ? 4 : 5);
  mainCode.emitMov(1, 6);
  if (call.window[2].type == tI32)
    mainCode.emitMov(2, 5);
  const auto pc = static_cast<uint32_t>(mainCode.code().size());
  mainCode.emitCallClosureWindow(1, call.result);
  mainCode.emitI32Const(5, 42);
  mainCode.emitRet(5);
  auto registers = call.window;
  for (const auto& slot : std::vector<SlotSpec>{{tTypeId}, {tEnv}, {tI32}, {tHandle, RmodValueSlotRole::Transport}})
    registers.push_back(slot);
  auto main = record(sMain, {}, tI32);
  main.body.patches.push_back(witness);
  if (call.site)
    main.body.indirectCalls.push_back(call.site(pc));
  addFunction(image, main, "main", registers, {}, mainCode);

  BytecodeBuilder closureCode;
  closureCode.emitF64ConstBits(0, 0);
  closureCode.emitRet(0);
  addFunction(image, record(sClosure, {tEnv, tI32}, tF64), "<>closure", {{tF64}}, {{tEnv}, {tI32}},
              closureCode);
  // The reader records every site's pc; a hand-built image does it here.
  for (const auto& evidence : image.rmodFunctions[0].body.indirectCalls) {
    if (evidence.kind == RmodIndirectCallDispatchKind::Closure) {
      VmFunction::ClosureSite site;
      site.pc = evidence.instructionOffset;
      site.argumentCount = static_cast<uint16_t>(evidence.signature.parameters.size() + 1);
      image.functions[0].closureSites.push_back(site);
    }
  }
  return image;
}

struct Loaded {
  bool ok = false;
  std::string error;
  std::vector<ModuleImage> images;
  LoadedProgram program;
};

void load(Loaded& loaded, ModuleImage image) {
  loaded.images.push_back(std::move(image));
  loaded.ok = test::loadPinnedFixtures(loaded.images, loaded.program, &loaded.error);
}

// ---------------------------------------------------------------------------
// A closure call's site signature.

// spec: VM-LOAD-015(1)
TEST_CASE("closure evidence names a CALL_CLOSURE, slot 0, with a signature that takes its arguments") {
  BytecodeBuilder code;
  code.emitCallClosureWindow();
  code.emitRet(0);
  const auto bytes = code.takeCode();
  auto evidence = closureSite(0, tFnI32F64, {tI32}, tF64);
  CHECK_FALSE(indirectCallEvidenceIsValid(bytes, {}));  // every closure call names its signature
  CHECK(indirectCallEvidenceIsValid(bytes, {evidence}));
  auto slot = evidence;
  slot.slot = 1;
  CHECK_FALSE(indirectCallEvidenceIsValid(bytes, {slot}));
  CHECK_FALSE(indirectCallEvidenceIsValid(bytes, {evidence, evidence}));                 // a duplicate
  auto stray = evidence;
  stray.instructionOffset = 5;  // the RET
  CHECK_FALSE(indirectCallEvidenceIsValid(bytes, {stray}));
  auto kind = evidence;
  kind.kind = RmodIndirectCallDispatchKind::Virtual;
  CHECK_FALSE(indirectCallEvidenceIsValid(bytes, {kind}));
}

// spec: VM-VER-019(1), VM-VER-019(2), VM-VER-019(3), VM-VER-019(4), VM-VER-015(7)
TEST_CASE("a closure call is held to its site signature at load") {
  struct Case {
    const char* what;
    ClosureCall call;
    const char* refusal;  // nullptr when it loads
  };
  const auto f64Site = [](uint32_t pc) { return closureSite(pc, tFnI32F64, {tI32}, tF64); };
  ClosureCall typedResult;
  typedResult.site = f64Site;
  ClosureCall wrongResult;
  wrongResult.window[0] = {tI32};
  wrongResult.site = f64Site;
  // r1 has the Env's own function type, which the site's disagrees with.
  ClosureCall typedClosure;
  typedClosure.site = [](uint32_t pc) { return closureSite(pc, tFnI32Base, {tI32}, tBase); };
  ClosureCall notAFunction;
  notAFunction.site = [](uint32_t pc) { return closureSite(pc, tBase, {tI32}, tF64); };
  ClosureCall otherSignature;
  otherSignature.site = [](uint32_t pc) { return closureSite(pc, tFnI32F64, {tI32}, tBase); };
  ClosureCall voidSite;
  voidSite.window[1] = {tFnI32Void};
  voidSite.result = kNoCallResult;
  voidSite.site = [](uint32_t pc) { return closureSite(pc, tFnI32Void, {tI32}, tVoid); };
  ClosureCall voidResult = voidSite;
  voidResult.result = 0;
  ClosureCall wrongArity;
  wrongArity.site = [](uint32_t pc) { return closureSite(pc, tFnI32F64, {}, tF64); };
  ClosureCall staged;
  staged.window[1] = {tHandle, RmodValueSlotRole::Transport};
  staged.site = f64Site;
  ClosureCall unnamed;
  unnamed.site = nullptr;
  for (const auto& item : {
           Case{"an untyped closure register", staged, "indirect call receiver disagrees with its dispatch type"},
           Case{"no site signature", unnamed, "indirect-call evidence is invalid"},
           Case{"a typed result of the site's type", typedResult, nullptr},
           Case{"a void site names no result", voidSite, nullptr},
           Case{"a void site with a result register", voidResult, "void indirect call requires the no-result sentinel"},
           Case{"a typed result of another type", wrongResult,
                "indirect call destination disagrees with its site's result (f64)"},
           Case{"a typed closure of a type that disagrees", typedClosure,
                "indirect call receiver disagrees with its dispatch type"},
           Case{"a dispatch type that is no function type", notAFunction, ", which is not a function type"},
           Case{"a signature that is not its function type's", otherSignature,
                "call_closure's site signature is not its function type"},
           Case{"a signature of another arity", wrongArity,
                "call_closure's site signature is not its function type"}}) {
    INFO(item.what);
    Loaded loaded;
    load(loaded, closureModule(item.call));
    INFO(loaded.error);
    CHECK(loaded.ok == (item.refusal == nullptr));
    if (item.refusal != nullptr)
      CHECK(loaded.error.find(item.refusal) != std::string::npos);
  }
}

// spec: VM-VER-008(2), VM-VER-015(7), VM-VER-019(4)
TEST_CASE("the verifier lets a closure call write a typed r0, and refuses one with no site signature") {
  auto named = closureModule(ClosureCall{});
  std::string error;
  CHECK(verifyFunction(named, named.functions[0], &error));
  INFO(error);
  for (const auto role : {RmodValueSlotRole::Transport, RmodValueSlotRole::Ordinary}) {
    ClosureCall unnamedCall;
    unnamedCall.window[0] = {role == RmodValueSlotRole::Transport ? tHandle : tF64, role};
    unnamedCall.site = nullptr;
    auto unnamed = closureModule(unnamedCall);
    error.clear();
    CHECK_FALSE(verifyFunction(unnamed, unnamed.functions[0], &error));
    CHECK(error.find("closure window has no resolved site") != std::string::npos);
  }
}

// spec: VM-EXEC-017(1), VM-EXEC-017(2), VM-EXEC-017(3)
TEST_CASE("a closure call calls only a closure its site's function type could be") {
  struct Case {
    const char* what;
    uint32_t type;
    std::vector<uint32_t> parameters;
    uint32_t result;
    bool runs;
  };
  for (const auto& item : {Case{"the closure's own type", tFnI32F64, {tI32}, tF64, true},
                           Case{"a void result, never read", tFnI32Void, {tI32}, tVoid, true},
                           Case{"a reference result from an f64 closure", tFnI32Base, {tI32}, tBase, false},
                           Case{"an f64 argument to an i32 closure", tFnF64F64, {tF64}, tF64, false}}) {
    INFO(item.what);
    ClosureCall call;
    call.window = {{item.result == tVoid ? tF64 : item.result}, {item.type}, {item.parameters[0]}};
    call.result = item.result == tVoid ? kNoCallResult : 0;
    call.site = [&](uint32_t pc) { return closureSite(pc, item.type, item.parameters, item.result); };
    Loaded loaded;
    load(loaded, closureModule(call));
    INFO(loaded.error);
    REQUIRE(loaded.ok);
    // The verifier accepts the module: the closure passed through Transport.
    std::string error;
    CHECK(verifyFunction(loaded.images[0], loaded.images[0].functions[0], &error));
    INFO(error);
    const auto result = exec(loaded.program, FuncRef{0, 0});
    INFO(result.trapMsg);
    CHECK(result.trapped == !item.runs);
    if (item.runs) {
      CHECK(result.value == 42);
    } else {
      CHECK(result.code == TrapCode::TypeMismatch);
      CHECK(result.trapMsg.find("call_closure's site signature ") != std::string::npos);
      CHECK(result.trapMsg.find(" cannot call a closure of ") != std::string::npos);
    }
  }
  // A site with no resolved signature cannot load; should one execute (its
  // site table emptied after loading), it traps before any frame is pushed.
  Loaded unnamed;
  load(unnamed, closureModule(ClosureCall{}));
  REQUIRE(unnamed.ok);
  CHECK(exec(unnamed.program, FuncRef{0, 0}).value == 42);
  unnamed.images[0].functions[0].closureSites.clear();
  const auto unresolved = exec(unnamed.program, FuncRef{0, 0});
  CHECK(unresolved.trapped);
  CHECK(unresolved.code == TrapCode::InvalidCallArgs);
  CHECK(unresolved.trapMsg.find("invalid indirect call window") != std::string::npos);
  // An object that is no closure still traps as it did.
  ClosureCall integer;
  integer.stageClosure = false;
  integer.site = [](uint32_t pc) { return closureSite(pc, tFnI32F64, {tI32}, tF64); };
  Loaded staged;
  load(staged, closureModule(integer));
  REQUIRE(staged.ok);
  CHECK(exec(staged.program, FuncRef{0, 0}).trapped);
}

// ---------------------------------------------------------------------------
// Field and indirect access at run time, over in-memory images: exec runs
// them without verification, and the loader names each slot's storage from
// its declared kind and role.

// Class 1: field 0 an i32, field 1 a reference. Types 2 (a reference) and 3
// (a scalar) are array element types.
ModuleImage withClass(VmFunction fn) {
  auto module = test::buildModule({std::move(fn)}, 0);
  module.stringPool.push_back("text");
  module.classLayouts.resize(2);
  auto& layout = module.classLayouts[1];
  layout.isValid = true;
  layout.headerSlots = VmModule::kObjectHeaderSlots;
  layout.fieldCount = 2;
  layout.fieldIsRef = {0, 1};
  module.typeIsRef = {0, 1, 1, 0};
  return module;
}

// Registers: r0 to r3 the intrinsic window (Transport cells), r4 the object,
// r5 a string, r6 an i32, r7 the object through an erased handle register,
// r8 a Transport cell, r9 the result (an i32). `access` runs after the object
// holds 7 and "text", and main then returns r9. Every such module verifies:
// these are the accesses the verifier cannot see.
ModuleImage accessModule(const std::function<void(BytecodeBuilder&)>& access) {
  BytecodeBuilder code;
  code.emitNewObj(4, 1);
  code.emitStringConst(5, 1);
  code.emitStField(4, 1, 5);
  code.emitI32Const(6, 7);
  code.emitStField(4, 0, 6);
  code.emitMov(7, 4);
  code.emitI32Const(9, 1);
  access(code);
  code.emitRet(9);
  auto fn = test::buildFunction("main", 10, 0, code);
  fn.regTypes = {VmValueType::Handle, VmValueType::Handle, VmValueType::Handle, VmValueType::Handle,
                 VmValueType::Object, VmValueType::String, VmValueType::I32, VmValueType::Handle,
                 VmValueType::Handle, VmValueType::I32};
  fn.regRoles.assign(10, RmodValueSlotRole::Ordinary);
  for (const uint16_t staged : std::initializer_list<uint16_t>{0, 1, 2, 3, 8})
    fn.regRoles[staged] = RmodValueSlotRole::Transport;
  return withClass(std::move(fn));
}

struct Access {
  const char* what;
  std::function<void(BytecodeBuilder&)> emit;
  const char* trap;  // nullptr when it runs
};

void runAccesses(const std::vector<Access>& accesses) {
  for (const auto& access : accesses) {
    INFO(access.what);
    const auto module = accessModule(access.emit);
    std::string error;
    CHECK(verify(module, &error));
    INFO(error);
    const auto result = exec(module, 0, VmConfig{});
    INFO(result.trapMsg);
    CHECK(result.trapped == (access.trap != nullptr));
    if (access.trap != nullptr) {
      CHECK(result.code == TrapCode::TypeMismatch);
      CHECK(result.trapMsg.find(access.trap) != std::string::npos);
    }
  }
}

// spec: VM-VAL-009(1), VM-VAL-009(3), VM-VAL-009(4), VM-VAL-007(2), VM-VER-016(4)
TEST_CASE("a field access through an erased base keeps the object's slot storage at run time") {
  runAccesses({
      {"an i32 field into an i32 register", [](BytecodeBuilder& code) { code.emitLdField(9, 7, 0); }, nullptr},
      {"a reference field into a string register", [](BytecodeBuilder& code) { code.emitLdField(5, 7, 1); },
       nullptr},
      {"a reference field into an i32 register", [](BytecodeBuilder& code) { code.emitLdField(9, 7, 1); },
       "ld_field cannot move t#1's field slot 1 (reference) into scalar storage"},
      {"an i32 field into a string register", [](BytecodeBuilder& code) { code.emitLdField(5, 7, 0); },
       "ld_field cannot move t#1's field slot 0 (scalar) into reference storage"},
      {"an i32 into a reference field", [](BytecodeBuilder& code) { code.emitStField(7, 1, 6); },
       "st_field cannot move scalar into t#1's field slot 1 (reference)"},
      {"a string into an i32 field", [](BytecodeBuilder& code) { code.emitStField(7, 0, 5); },
       "st_field cannot move reference into t#1's field slot 0 (scalar)"},
      // A Transport cell is untyped staging: nothing is checked through it.
      {"a reference field into a Transport cell", [](BytecodeBuilder& code) { code.emitLdField(8, 7, 1); },
       nullptr},
      // A Transport base resolves against the object's own class too.
      {"a reference field through a Transport base into an i32 register",
       [](BytecodeBuilder& code) {
         code.emitMov(8, 4);
         code.emitLdField(9, 8, 1);
       },
       "ld_field cannot move t#1's field slot 1 (reference) into scalar storage"},
  });
}

}  // namespace
