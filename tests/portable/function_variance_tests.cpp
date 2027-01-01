// Function-type variance with identity preserved.
// Portable: these run natively and, under Node, in the WebAssembly build, so
// both machines are held to the same cases.
//
// A closure is callable through a function type that passes more arguments
// (the extras dropped) or wants no result (the result discarded), and its
// parameters and result agree with that type's as two GenericAbi cells would
// (VM-VER-017(3)). Nothing converts it: the closure that a slot of the wider
// type holds is the same object, so identity holds. The cases:
// - the load-time relation between function types, and between a closure's
//   class and a function type (VM-VER-017(3));
// - a CALL_CLOSURE with a site signature: arguments dropped, a result
//   discarded, and the closures it refuses (VM-EXEC-017);
// - a site without a signature does not load (VM-LOAD-015(1), item 64), and a
//   site may pass exactly as many arguments as the closure takes (VM-EXEC-006(3));
// - a type test and a cast against a function type (VM-LAYOUT-010(5)).

#include <cstdint>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "doctest.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_opcodes.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace {

using namespace caldril::vm;

// TYPES of the image.
enum : uint32_t {
  tI32, tF64, tHandle, tVoid, tTypeId,
  tEnvNone,      // closure "none":  () -> i32, returns 7
  tEnvOne,       // closure "one":   (i32) -> i32, returns x + 100
  tEnvTwo,       // closure "two":   (i32, i32) -> i32, returns x + y
  tEnvQuiet,     // closure "quiet": () -> void
  tFnNoneI32,    // () -> i32
  tFnI32I32,     // (i32) -> i32
  tFnI32I32I32,  // (i32, i32) -> i32
  tFnNoneVoid,   // () -> void
  tFnI32I32Void, // (i32, i32) -> void
  tFnI32F64,     // (i32) -> f64
  tFnI32Void,    // (i32) -> void
  tBool,
};

enum : uint32_t { sEmpty, sModule, sApi, sMain, sNone, sOne, sTwo, sQuiet, sEnv };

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
  return type >= tFnNoneI32 && type <= tFnI32Void;
}

bool isEnvironment(uint32_t type) {
  return type >= tEnvNone && type <= tEnvQuiet;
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
  if (slot.type == tBool) {
    out.kind = RmodCompilerValueKind::Bool;
    kind = VmValueType::Bool;
    return out;
  }
  if (slot.type == tTypeId) {
    out.kind = RmodCompilerValueKind::TypeWitness;
    kind = VmValueType::TypeId;
    return out;
  }
  if (slot.role != RmodValueSlotRole::Ordinary || slot.type == tHandle || isFunctionType(slot.type) ||
      slot.type > tBool + 4) {
    out.kind = RmodCompilerValueKind::Handle;
    kind = VmValueType::Handle;
    return out;
  }
  if (isEnvironment(slot.type) || (slot.type > tBool && slot.type <= tBool + 4)) {  // objects, shapes and "self"
    out.kind = RmodCompilerValueKind::Reference;
    kind = VmValueType::Object;
    return out;
  }
  if (slot.type == tF64) {
    out.kind = RmodCompilerValueKind::F64;
    kind = VmValueType::F64;
    return out;
  }
  out.kind = RmodCompilerValueKind::I32;
  kind = VmValueType::I32;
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

RmodBodyPatchSite witnessAt(const BytecodeBuilder& code, uint32_t type) {
  RmodBodyPatchSite witness{};
  witness.kind = RmodBodyPatchKind::ConstTid;
  witness.destination = RmodOperandLocation{static_cast<uint32_t>(code.code().size()), 1};
  witness.type = closedType(type);
  return witness;
}

const std::vector<SlotSpec> kTransport4{{tHandle, RmodValueSlotRole::Transport},
                                        {tHandle, RmodValueSlotRole::Transport},
                                        {tHandle, RmodValueSlotRole::Transport},
                                        {tHandle, RmodValueSlotRole::Transport}};

// The image's TYPES, layouts and the four closures, functions 1 to 4; `main`
// (function 0) is the caller's to add first.
ModuleImage baseImage() {
  ModuleImage image;
  image.moduleNameSid = sModule;
  image.stringPool = {"", "function.variance", "Api", "main", "<>none", "<>one", "<>two",
                      "<>quiet", "Env"};
  image.rmodTypes = {builtIn(RmodBuiltInType::Int32), builtIn(RmodBuiltInType::Float64),
                     builtIn(RmodBuiltInType::Handle), builtIn(RmodBuiltInType::Void),
                     builtIn(RmodBuiltInType::RuntimeTypeId),
                     nominal(sNone), nominal(sOne), nominal(sTwo), nominal(sQuiet),
                     function({}, tI32), function({tI32}, tI32), function({tI32, tI32}, tI32),
                     function({}, tVoid), function({tI32, tI32}, tVoid), function({tI32}, tF64),
                     function({tI32}, tVoid), builtIn(RmodBuiltInType::Boolean)};
  image.rmodI32TypeIndex = tI32;
  for (const auto type : {tEnvNone, tEnvOne, tEnvTwo, tEnvQuiet}) {
    RmodModuleTypeLayout layout{};
    layout.typeIndex = type;
    layout.kind = RmodModuleLayoutKind::HeapObject;
    layout.headerSize = 4;
    layout.size = 4;
    layout.alignment = 4;
    image.rmodTypeLayouts.push_back(layout);
    RmodModuleClassDispatch dispatch{};
    dispatch.classTypeIndex = type;
    image.rmodDispatchTables.push_back(dispatch);
  }
  return image;
}

void addClosures(ModuleImage& image) {
  const auto first = static_cast<uint32_t>(image.functions.size());
  image.rmodClosures.push_back(RmodClosureDefinition{tEnvNone, first});
  image.rmodClosures.push_back(RmodClosureDefinition{tEnvOne, first + 1});
  image.rmodClosures.push_back(RmodClosureDefinition{tEnvTwo, first + 2});
  image.rmodClosures.push_back(RmodClosureDefinition{tEnvQuiet, first + 3});

  BytecodeBuilder none;
  none.emitI32Const(0, 7);
  none.emitRet(0);
  addFunction(image, record(sNone, {tEnvNone}, tI32), "<>none", {{tI32}}, {{tEnvNone}}, none);

  BytecodeBuilder one;
  one.emitLdLocal(0, 1);
  one.emitI32Const(1, 100);
  one.emitI32Add(0, 0, 1);
  one.emitRet(0);
  addFunction(image, record(sOne, {tEnvOne, tI32}, tI32), "<>one", {{tI32}, {tI32}},
              {{tEnvOne}, {tI32}}, one);

  BytecodeBuilder two;
  two.emitLdLocal(0, 1);
  two.emitLdLocal(1, 2);
  two.emitI32Add(0, 0, 1);
  two.emitRet(0);
  addFunction(image, record(sTwo, {tEnvTwo, tI32, tI32}, tI32), "<>two", {{tI32}, {tI32}},
              {{tEnvTwo}, {tI32}, {tI32}}, two);

  BytecodeBuilder quiet;
  quiet.emitI32Const(0, 99);
  quiet.emitRet(0);
  addFunction(image, record(sQuiet, {tEnvQuiet}, tVoid), "<>quiet", {{tI32}}, {{tEnvQuiet}}, quiet);
}

// The reader records the sites that name a signature; a hand-built image
// does it here.
void recordSites(ModuleImage& image) {
  for (std::size_t index = 0; index < image.rmodFunctions.size(); ++index) {
    for (const auto& evidence : image.rmodFunctions[index].body.indirectCalls) {
      if (evidence.kind == RmodIndirectCallDispatchKind::Closure) {
        VmFunction::ClosureSite site;
        site.pc = evidence.instructionOffset;
        image.functions[index].closureSites.push_back(site);
      }
    }
  }
}

struct Call {
  uint32_t environment;          // the closure called
  uint16_t arguments;            // staged in r2.., 5 then 9
  bool named = true;             // the site names its signature
  uint32_t site = tFnI32I32I32;  // its function type
  std::vector<uint32_t> parameters{tI32, tI32};
  uint32_t result = tI32;
};

// main: r0 <- 1234, makes the closure, stages it in r1 and the arguments in
// r2.., calls it and returns r0. r1 has the site's function type, r4 is the
// witness, r5 the closure and r6 an i32. The closure passes through r7, a
// Transport register, so the loader does not see what r1 holds. r8 takes an
// f64 result.
ModuleImage callModule(const Call& call) {
  auto image = baseImage();
  BytecodeBuilder code;
  auto main = record(sMain, {}, tI32);
  code.emitI32Const(6, 1234);
  code.emitMov(0, 6);
  main.body.patches.push_back(witnessAt(code, call.environment));
  code.emitNewObj(5);
  code.emitMov(7, 5);
  code.emitMov(1, 7);
  for (uint16_t index = 0; index < call.arguments; ++index) {
    code.emitI32Const(6, index == 0 ? 5 : 9);
    code.emitMov(static_cast<uint16_t>(2 + index), 6);
  }
  const auto pc = static_cast<uint32_t>(code.code().size());
  code.emitCallClosureWindow(1, call.result == tVoid ? kNoCallResult : call.result == tF64 ? 8 : 0);
  code.emitRet(0);
  if (call.named)
    main.body.indirectCalls.push_back(closureSite(pc, call.site, call.parameters, call.result));
  const std::vector<SlotSpec> registers{{tI32}, {call.site}, {tI32}, {tI32}, {tTypeId}, {call.environment},
                                        {tI32}, {tHandle, RmodValueSlotRole::Transport}, {tF64}};
  addFunction(image, main, "main", registers, {}, code);
  addClosures(image);
  recordSites(image);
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

// main: moves the closure of `environment` into a register of exact type
// `destination` (a function type), then from it into one of `back`.
ModuleImage moveModule(uint32_t environment, uint32_t destination, uint32_t back) {
  auto image = baseImage();
  BytecodeBuilder code;
  auto main = record(sMain, {}, tI32);
  main.body.patches.push_back(witnessAt(code, environment));
  code.emitNewObj(2);
  code.emitMov(3, 2);
  code.emitMov(4, 3);
  code.emitI32Const(0, 1);
  code.emitRet(0);
  addFunction(image, main, "main", {{tI32}, {tTypeId}, {environment}, {destination}, {back}}, {},
              code);
  addClosures(image);
  return image;
}

// ---------------------------------------------------------------------------
// The load-time relation.

// spec: VM-VER-008(4), VM-VER-019
TEST_CASE("the loader checks typed closure windows and their result destination") {
  for (auto op : {Op::CALL_CLOSURE_WINDOW, Op::CALL_ADAPTED}) {
    for (auto [first, dest, argument, expected] : {
         std::tuple{1, 2, tI32, true}, std::tuple{1, 2, tF64, false},
         std::tuple{1, 1, tI32, false}, std::tuple{1, 65535, tI32, false},
         std::tuple{2, 0, tI32, false}, std::tuple{3, 0, tI32, false}}) {
      auto image = baseImage();
      auto main = record(sMain, {}, tI32);
      BytecodeBuilder code;
      code.emitUnary(op, static_cast<uint16_t>(first), static_cast<uint16_t>(dest));
      code.emitRet(0);
      main.body.indirectCalls.push_back(closureSite(0, tFnI32I32, {tI32}, tI32));
      addFunction(image, main, "main", {{tI32}, {tFnI32I32}, {argument}}, {}, code);
      addClosures(image);
      recordSites(image);
      Loaded loaded;
      load(loaded, std::move(image));
      INFO(first << ", " << dest << ": " << loaded.error);
      CHECK(loaded.ok == expected);
    }
  }
}

// spec: VM-EXEC-017(4), VM-VER-017(3)
TEST_CASE("only adapted calls supply omitted nullable arguments") {
  for (const auto op : {Op::CALL_ADAPTED, Op::CALL_CLOSURE_WINDOW}) {
    auto image = baseImage();
    BytecodeBuilder code;
    auto main = record(sMain, {}, tI32);
    main.body.patches.push_back(witnessAt(code, tEnvOne));
    code.emitNewObj(2);
    const auto pc = static_cast<uint32_t>(code.code().size());
    code.emitUnary(op, 2, 0);
    main.body.indirectCalls.push_back(closureSite(pc, tFnNoneI32, {}, tI32));
    code.emitRet(0);
    addFunction(image, main, "main", {{tI32}, {tTypeId}, {tEnvOne}}, {}, code);
    auto closure = record(sOne, {tEnvOne, tEnvTwo}, tI32);
    closure.signature.parameters[1].type.nullability = RmodNullability::Nullable;
    auto signature = function({tEnvTwo}, tI32);
    signature.parameters[0].type.nullability = RmodNullability::Nullable;
    image.rmodTypes.push_back(signature);
    image.rmodClosures.push_back(RmodClosureDefinition{tEnvOne, 1});
    BytecodeBuilder body;
    body.emitI32Const(0, 27);
    body.emitRet(0);
    addFunction(image, closure, "<>one", {{tI32}}, {{tEnvOne}, {tEnvTwo}}, body);
    image.rmodFunctions.back().frame.locals[1].semanticType.nullability = RmodNullability::Nullable;
    recordSites(image);
    Loaded loaded;
    load(loaded, std::move(image));
    INFO(loaded.error);
    REQUIRE(loaded.ok);
    const auto result = exec(loaded.program, FuncRef{0, 0});
    INFO(result.trapMsg);
    if (op == Op::CALL_ADAPTED) {
      CHECK_FALSE(result.trapped);
      CHECK(result.value == 27);
    } else {
      CHECK(result.trapped);
      CHECK(result.code == TrapCode::TypeMismatch);
    }
  }
}

// spec: VM-EXEC-017(4), VM-EXEC-017(5)
TEST_CASE("closure windows drop extra arguments and preserve caller registers") {
  for (auto op : {Op::CALL_CLOSURE_WINDOW, Op::CALL_ADAPTED}) {
    for (const bool discard : {false, true}) {
      auto image = baseImage();
      BytecodeBuilder code;
      auto main = record(sMain, {}, tI32);
      main.body.patches.push_back(witnessAt(code, tEnvOne));
      code.emitNewObj(2);
      code.emitI32Const(0, 1000);
      code.emitI32Const(3, 5);
      code.emitI32Const(4, 9);
      const auto pc = static_cast<uint32_t>(code.code().size());
      code.emitUnary(op, 2, discard ? kNoCallResult : 3);
      main.body.indirectCalls.push_back(closureSite(pc, discard ? tFnI32I32Void : tFnI32I32I32,
                                                    {tI32, tI32}, discard ? tVoid : tI32));
      code.emitI32Add(0, 0, 3);
      code.emitRet(0);
      addFunction(image, main, "main", {{tI32}, {tTypeId}, {tEnvOne}, {tI32}, {tI32}}, {}, code);
      addClosures(image);
      recordSites(image);
      Loaded loaded;
      load(loaded, std::move(image));
      INFO(loaded.error);
      REQUIRE(loaded.ok);
      const auto result = exec(loaded.program, FuncRef{0, 0});
      INFO(result.trapMsg);
      REQUIRE_FALSE(result.trapped);
      CHECK(result.value == (discard ? 1005 : 1105));
    }
  }
}

// spec: VM-VER-017(3)
TEST_CASE("a function-typed slot holds a closure callable through its type") {
  struct Case {
    const char* what;
    uint32_t environment, destination, back;
    const char* refusal;  // nullptr when it loads
  };
  for (const auto& item : {
           Case{"fewer parameters", tEnvOne, tFnI32I32I32, tFnI32I32, nullptr},
           Case{"no parameters", tEnvNone, tFnI32I32I32, tFnNoneI32, nullptr},
           Case{"a result where none is wanted", tEnvOne, tFnI32I32Void, tFnI32I32Void, nullptr},
           Case{"no result, none wanted", tEnvQuiet, tFnI32I32Void, tFnNoneVoid, nullptr},
           // A void or never result is no value: a closure that gives none is
           // not one of a type that wants one.
           Case{"no result where one is wanted", tEnvQuiet, tFnNoneI32, tFnNoneI32,
                "mov cannot move "},
           Case{"more parameters", tEnvTwo, tFnI32I32, tFnI32I32, "mov cannot move "},
           Case{"another result", tEnvOne, tFnI32F64, tFnI32F64, "mov cannot move "},
           // Two function types agree when a closure of one is callable through
           // the other, in either direction: back from the wider type is a
           // narrowing the compiler proved, which every call checks.
           Case{"back from the wider type", tEnvOne, tFnI32I32I32, tFnI32I32, nullptr},
           Case{"to a type neither is callable through", tEnvOne, tFnI32I32I32, tFnI32F64,
                "mov cannot move "}}) {
    INFO(item.what);
    Loaded loaded;
    load(loaded, moveModule(item.environment, item.destination, item.back));
    INFO(loaded.error);
    CHECK(loaded.ok == (item.refusal == nullptr));
    if (item.refusal != nullptr)
      CHECK(loaded.error.find(item.refusal) != std::string::npos);
  }
}

// ---------------------------------------------------------------------------
// Calls.

// spec: VM-EXEC-017(1), VM-EXEC-017(2), VM-EXEC-017(4), VM-EXEC-017(5)
TEST_CASE("a closure call drops the arguments a closure does not take and discards an unwanted result") {
  struct Case {
    const char* what;
    Call call;
    int32_t value;
  };
  Call fewer{tEnvOne, 2};
  Call none{tEnvNone, 2};
  Call exact{tEnvTwo, 2};
  Call discarded{tEnvOne, 2, true, tFnI32I32Void, {tI32, tI32}, tVoid};
  Call quiet{tEnvQuiet, 2, true, tFnI32I32Void, {tI32, tI32}, tVoid};
  Call quietExact{tEnvQuiet, 0, true, tFnNoneVoid, {}, tVoid};
  for (const auto& item : {Case{"one parameter of two: the second dropped", fewer, 105},
                           Case{"no parameter of two", none, 7},
                           Case{"its own arity", exact, 14},
                           // r0 keeps the 1234 the caller left there.
                           Case{"a result the void site discards", discarded, 1234},
                           Case{"a void closure at a void site", quiet, 1234},
                           Case{"a void closure of its own type", quietExact, 1234}}) {
    INFO(item.what);
    Loaded loaded;
    load(loaded, callModule(item.call));
    INFO(loaded.error);
    REQUIRE(loaded.ok);
    std::string error;
    CHECK(verifyFunction(loaded.images[0], loaded.images[0].functions[0], &error));
    INFO(error);
    const auto result = exec(loaded.program, FuncRef{0, 0});
    INFO(result.trapMsg);
    REQUIRE_FALSE(result.trapped);
    CHECK(result.value == item.value);
  }
}

// spec: VM-EXEC-017(1)
TEST_CASE("a closure call refuses a closure not callable through its site's type") {
  struct Case {
    const char* what;
    Call call;
  };
  Call more{tEnvTwo, 1, true, tFnI32I32, {tI32}, tI32};
  Call silent{tEnvQuiet, 2};
  Call otherResult{tEnvOne, 1, true, tFnI32F64, {tI32}, tF64};
  for (const auto& item : {Case{"more parameters than the site passes", more},
                           Case{"no result where the site wants one", silent},
                           Case{"another result", otherResult}}) {
    INFO(item.what);
    Loaded loaded;
    load(loaded, callModule(item.call));
    INFO(loaded.error);
    REQUIRE(loaded.ok);
    const auto result = exec(loaded.program, FuncRef{0, 0});
    INFO(result.trapMsg);
    CHECK(result.trapped);
    CHECK(result.code == TrapCode::TypeMismatch);
    CHECK(result.trapMsg.find(" cannot call a closure of ") != std::string::npos);
  }
}

// ---------------------------------------------------------------------------
// A shape inside a function type is `object` (VM-LOAD-016(1)), so function
// types that differ only in the shapes they name are one runtime type.

enum : uint32_t {
  tObject = tBool + 1,
  tShapeN,     // {n: i32}
  tShapeM,     // {m: i32}
  tEnvSelf,    // closure "self": (object) -> object, returns its argument
  tFnFirst,    // the case's function types, in the order it gives them
  sN = sEnv + 1, sM, sSelf,
};

RmodTypeRecord shapeOf(uint32_t nameSid) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::Shape;
  decltype(type.shapeMembers)::value_type member{};
  member.nameSid = nameSid;
  member.type = RmodClosedTypeUse{tI32, RmodNullability::NonNullable};
  type.shapeMembers.push_back(member);
  return type;
}

void addShapeTypes(ModuleImage& image, const std::vector<RmodTypeRecord>& functions) {
  image.stringPool.insert(image.stringPool.end(), {"n", "m", "<>self"});
  image.rmodTypes.insert(image.rmodTypes.end(), {builtIn(RmodBuiltInType::Object), shapeOf(sN),
                                                 shapeOf(sM), nominal(sSelf)});
  image.rmodTypes.insert(image.rmodTypes.end(), functions.begin(), functions.end());
}

struct ShapeCall {
  std::vector<RmodTypeRecord> functions;     // spelled by main's module, the site's type first or not
  std::optional<uint32_t> site = tFnFirst;   // the function type called through; none: spelled by the site
  uint32_t parameter = tObject;              // the signature beside it
  uint32_t result = tObject;
  RmodNullability resultNullability = RmodNullability::NonNullable;
  bool callOne = false;                      // call (i32) -> i32 instead of "self"
  uint32_t recipe = tShapeN;                 // what a site's own function type names
  RmodPassStyle passing = RmodPassStyle::Value;
};

// main: calls the closure with itself and returns 1 when it gets itself back.
// The closure passes through r5, a Transport register, so only the site says
// what is called. A site that spells its own function type names one that no
// module does: two parameters, the closure taking the first.
ModuleImage shapeCallModule(const ShapeCall& call) {
  auto image = baseImage();
  addShapeTypes(image, call.functions);
  RmodModuleTypeLayout layout{};
  layout.typeIndex = tEnvSelf;
  layout.kind = RmodModuleLayoutKind::HeapObject;
  layout.headerSize = layout.size = layout.alignment = 4;
  image.rmodTypeLayouts.push_back(layout);
  RmodModuleClassDispatch dispatch{};
  dispatch.classTypeIndex = tEnvSelf;
  image.rmodDispatchTables.push_back(dispatch);

  const uint32_t environment = call.callOne ? uint32_t{tEnvOne} : uint32_t{tEnvSelf};
  BytecodeBuilder code;
  auto main = record(sMain, {}, tI32);
  main.body.patches.push_back(witnessAt(code, environment));
  code.emitNewObj(4);
  code.emitMov(5, 4);
  code.emitMov(1, 5);
  code.emitMov(2, 4);
  code.emitMov(3, 4);
  std::vector<uint32_t> parameters{call.parameter};
  if (!call.site)
    parameters.push_back(call.parameter);
  auto evidence = closureSite(static_cast<uint32_t>(code.code().size()), call.site.value_or(tFnFirst),
                              parameters, call.result);
  evidence.signature.returnType.closedType.nullability = call.resultNullability;
  evidence.signature.parameters[0].passing = call.passing;
  if (!call.site) {
    evidence.dispatchType = RmodTypeReference{};
    evidence.dispatchType.kind = RmodTypeReferenceKind::Function;
    evidence.dispatchType.components = {closedType(call.recipe), closedType(call.recipe), closedType(call.recipe)};
    evidence.dispatchType.parameterPassings = {RmodPassStyle::Value, RmodPassStyle::Value};
    evidence.dispatchType.parameterMutabilities = {RmodMutability::Immutable, RmodMutability::Immutable};
  }
  main.body.indirectCalls.push_back(evidence);
  code.emitCallClosureWindow(1, 3);
  code.emitI32Eq(6, 3, 4);
  code.emitMov(0, 6);
  code.emitRet(0);
  addFunction(image, main, "main",
              {{tHandle, RmodValueSlotRole::Transport}, {call.site.value_or(tHandle)}, {tObject}, {tObject}, {environment},
               {tHandle, RmodValueSlotRole::Transport}, {tBool}}, {}, code);
  addClosures(image);
  image.rmodClosures.push_back(RmodClosureDefinition{tEnvSelf, static_cast<uint32_t>(image.functions.size())});
  BytecodeBuilder self;
  self.emitLdLocal(0, 1);
  self.emitRet(0);
  addFunction(image, record(sSelf, {tEnvSelf, tObject}, tObject), "<>self", {{tObject}},
              {{tEnvSelf}, {tObject}}, self);
  recordSites(image);
  return image;
}

// spec: VM-VER-019(2), VM-LOAD-016(1)
TEST_CASE("a closure call through a function type that names a shape is the same call however the shape is spelled") {
  const auto ofN = function({tShapeN}, tShapeN);
  const auto ofM = function({tShapeM}, tShapeM);
  const auto ofObject = function({tObject}, tObject);
  struct Case {
    const char* what;
    ShapeCall call;
  };
  for (const auto& item : {
           Case{"only the shape", {{ofN}}},
           Case{"the shape first, called through object", {{ofN, ofObject}, tFnFirst + 1}},
           Case{"object first, called through the shape", {{ofObject, ofN}, tFnFirst + 1}},
           Case{"another shape first", {{ofM, ofN}, tFnFirst + 1}},
           Case{"the site's signature names the shape too", {{ofObject, ofN}, tFnFirst + 1, tShapeN, tShapeN}},
           Case{"spelled by the site alone", {{ofObject}, std::nullopt}},
           Case{"spelled by the site alone, its signature too", {{ofObject}, std::nullopt, tShapeN, tShapeN}},
       }) {
    INFO(item.what);
    Loaded loaded;
    load(loaded, shapeCallModule(item.call));
    INFO(loaded.error);
    REQUIRE(loaded.ok);
    const auto result = exec(loaded.program, FuncRef{0, 0});
    INFO(result.trapMsg);
    REQUIRE_FALSE(result.trapped);
    CHECK(result.value == 1);
  }
}

// spec: VM-VER-019(2), VM-LOAD-016(1)
TEST_CASE("two modules that spell one function type with different shapes call through it in either order") {
  for (const bool otherFirst : {false, true}) {
    for (const auto shape : {tShapeN, tShapeM, tObject}) {
      INFO(otherFirst);
      INFO(shape);
      ModuleImage other;
      other.moduleNameSid = sModule;
      other.stringPool = baseImage().stringPool;
      other.stringPool[sModule] = "function.other";
      other.rmodTypes = baseImage().rmodTypes;
      other.rmodI32TypeIndex = tI32;
      addShapeTypes(other, {function({shape}, shape)});
      auto caller = shapeCallModule({{function({tShapeN}, tShapeN)}});
      Loaded loaded;
      loaded.images = {otherFirst ? other : caller};
      load(loaded, otherFirst ? caller : other);
      INFO(loaded.error);
      REQUIRE(loaded.ok);
      const auto result = exec(loaded.program, FuncRef{static_cast<uint16_t>(otherFirst ? 1 : 0), 0});
      INFO(result.trapMsg);
      REQUIRE_FALSE(result.trapped);
      CHECK(result.value == 1);
    }
  }
}

// spec: VM-VER-019(2), VM-EXEC-017(1)
TEST_CASE("a shape in a function type agrees with object and nothing else") {
  const auto ofN = function({tShapeN}, tShapeN);
  const auto ofI32 = function({tI32}, tI32);
  const auto ofObject = function({tObject}, tObject);
  const std::string refused = "call_closure's site signature is not its function type";
  for (const auto& call : {
           ShapeCall{{ofN}, tFnFirst, tI32, tObject},
           ShapeCall{{ofN}, tFnFirst, tObject, tI32},
           ShapeCall{{ofN}, tFnFirst, tObject, tHandle},
           ShapeCall{{ofN}, tFnFirst, tObject, tEnvOne},
           ShapeCall{{ofN}, tFnFirst, tObject, tObject, RmodNullability::Nullable},
           ShapeCall{{ofI32, ofObject}, tFnFirst, tObject, tObject},
           ShapeCall{{ofI32, ofObject}, tFnFirst, tShapeN, tShapeN},
           ShapeCall{{ofObject}, std::nullopt, tObject, tI32},
           ShapeCall{{ofObject}, std::nullopt, tShapeN, tShapeN, RmodNullability::NonNullable, false, tI32},
           ShapeCall{{ofN}, tFnFirst, tObject, tObject, RmodNullability::NonNullable, false, tShapeN, RmodPassStyle::Ref},
       }) {
    INFO(call.parameter);
    INFO(call.result);
    Loaded loaded;
    load(loaded, shapeCallModule(call));
    CHECK_FALSE(loaded.ok);
    INFO(loaded.error);
    CHECK(loaded.error.find(refused) != std::string::npos);
  }
  // A closure of (i32) -> i32 is still no closure of ({n: i32}) -> {n: i32}.
  ShapeCall wrong{{ofN}};
  wrong.callOne = true;
  Loaded loaded;
  load(loaded, shapeCallModule(wrong));
  INFO(loaded.error);
  REQUIRE(loaded.ok);
  const auto result = exec(loaded.program, FuncRef{0, 0});
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::TypeMismatch);
  CHECK(result.trapMsg.find(" cannot call a closure of ") != std::string::npos);
}

// spec: VM-EXEC-006(3), VM-LOAD-015(1)
TEST_CASE("a closure call always names its signature and may pass exactly as many arguments as the closure takes") {
  Call unnamed{tEnvOne, 1, false};
  Loaded refused;
  load(refused, callModule(unnamed));
  CHECK_FALSE(refused.ok);
  Call own{tEnvOne, 1, true, tFnI32I32, {tI32}, tI32};
  Loaded exact;
  load(exact, callModule(own));
  INFO(exact.error);
  REQUIRE(exact.ok);
  CHECK(exec(exact.program, FuncRef{0, 0}).value == 105);
}

// ---------------------------------------------------------------------------
// Type tests and casts.

// main: makes the closure of `environment`, then TYPE_TEST or CAST with
// function type `target`. A cast returns 1 when its result is the closure
// itself (identity), compared by I32_EQ. r0 to r2 are the Transport window,
// r5 the closure, r6 to r8 the answers.
ModuleImage testModule(uint32_t environment, uint32_t target, Op operation) {
  auto image = baseImage();
  BytecodeBuilder code;
  auto main = record(sMain, {}, tI32);
  main.body.patches.push_back(witnessAt(code, environment));
  code.emitNewObj(5);
  main.body.patches.push_back(witnessAt(code, target));
  main.body.patches.back().destination.operandOrdinal = 2;
  const uint16_t answer = operation == Op::CAST ? 8 : 7;
  code.emitTypeOperation(operation, answer, 5);
  code.emitMov(0, answer);
  if (operation == Op::CAST) {
    code.emitMov(2, 0);
    code.emitMov(1, 5);
    code.emitI32Eq(6, 1, 2);
    code.emitMov(0, 6);
  }
  code.emitRet(0);
  addFunction(image, main, "main",
              {{tHandle, RmodValueSlotRole::Transport}, {tHandle, RmodValueSlotRole::Transport},
               {tHandle, RmodValueSlotRole::Transport}, {tTypeId}, {tTypeId}, {environment}, {tI32},
               {tBool}, {target}},
              {}, code);
  addClosures(image);
  return image;
}

// spec: VM-LAYOUT-010(5), VM-EXEC-017(6)
TEST_CASE("a closure is a value of every function type it is callable through") {
  struct Case {
    const char* what;
    uint32_t environment, target;
    bool holds;
  };
  for (const auto& item : {Case{"its own type", tEnvOne, tFnI32I32, true},
                           Case{"a type passing more arguments", tEnvOne, tFnI32I32I32, true},
                           Case{"a type wanting no result", tEnvOne, tFnI32I32Void, true},
                           Case{"a type passing fewer arguments", tEnvTwo, tFnI32I32, false},
                           Case{"a type wanting a result it does not give", tEnvQuiet, tFnNoneI32, false},
                           Case{"a type wanting another result", tEnvOne, tFnI32F64, false}}) {
    INFO(item.what);
    for (const auto operation : {Op::TYPE_TEST, Op::CAST}) {
      Loaded loaded;
      load(loaded, testModule(item.environment, item.target, operation));
      INFO(loaded.error);
      REQUIRE(loaded.ok);
      const auto result = exec(loaded.program, FuncRef{0, 0});
      INFO(result.trapMsg);
      if (operation == Op::TYPE_TEST) {
        REQUIRE_FALSE(result.trapped);
        CHECK(result.value == (item.holds ? 1 : 0));
      } else if (item.holds) {
        REQUIRE_FALSE(result.trapped);
        CHECK(result.value == 1);  // the cast gives the closure itself
      } else {
        CHECK(result.trapped);
        CHECK(result.code == TrapCode::TypeMismatch);
      }
    }
  }
}

TEST_CASE("typed casts use their own registers and preserve the null diagnostic") {
  auto image = baseImage();
  auto main = record(sMain, {}, tI32);
  BytecodeBuilder code;
  bool makeClosure = true;
  bool omitPatch = false;
  SUBCASE("closure satisfies the function type") {}
  SUBCASE("null carries the defining module's message") { makeClosure = false; }
  SUBCASE("every type operand requires its own patch") { omitPatch = true; }
  uint32_t allocated = UINT32_MAX;
  bool patchAllocation = true;
  SUBCASE("an allocation requires its own patch") { patchAllocation = false; }
  SUBCASE("an allocation may not hold a type number of its own") { allocated = tEnvOne; }
  SUBCASE("a type number does not stand in for the patch") {
    patchAllocation = false;
    allocated = tEnvOne;
  }

  code.emitI32Const(0, 20);
  code.emitI32Const(1, 22);
  if (makeClosure) {
    if (patchAllocation)
      main.body.patches.push_back(witnessAt(code, tEnvOne));
    code.emitNewObj(3, allocated);
  }
  const auto message = static_cast<uint32_t>(image.stringPool.size());
  image.stringPool.emplace_back("callback missing");
  auto emit = [&](Op op, uint16_t dst, uint16_t src) {
    auto patch = witnessAt(code, tFnI32I32);
    patch.destination.operandOrdinal = 2;
    if (!omitPatch || op != Op::TYPE_TEST)
      main.body.patches.push_back(patch);
    code.emitTypeOperation(op, dst, src, message);
  };
  emit(Op::CAST, 4, 3);
  emit(Op::CAST_NONNULL, 4, 4);
  emit(Op::TYPE_TEST, 5, 4);
  const auto done = code.newLabel();
  code.emitBrFalse(5, done);
  code.emitI32Add(0, 0, 1);
  code.bind(done);
  code.emitRet(0);
  code.patchLabels();
  addFunction(image, main, "main", {{tI32}, {tI32}, {tTypeId}, {tEnvOne}, {tFnI32I32}, {tBool}},
              {}, code);
  addClosures(image);

  Loaded loaded;
  load(loaded, std::move(image));
  if (omitPatch || !patchAllocation || allocated != UINT32_MAX) {
    CHECK_FALSE(loaded.ok);
    CHECK(loaded.error.find(patchAllocation && !omitPatch ? "exact type placeholder" : "exact type patch") !=
          std::string::npos);
    return;
  }
  INFO(loaded.error);
  REQUIRE(loaded.ok);
  const auto result = exec(loaded.program, FuncRef{0, 0});
  INFO(result.trapMsg);
  if (makeClosure) {
    REQUIRE_FALSE(result.trapped);
    CHECK(result.value == 42);
  } else {
    REQUIRE(result.trapped);
    CHECK(result.code == TrapCode::NullDeref);
    CHECK(result.trapMsg.find("callback missing") != std::string::npos);
  }
}

}  // namespace
