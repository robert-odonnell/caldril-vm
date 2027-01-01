#include <doctest.h>

#include <array>
#include <limits>
#include <string>
#include <vector>

#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_traps.h"
#include "runtime/vm/isolate/execution_context.h"
#include "runtime/vm/isolate/registry.h"
#include "support/interface_call_fixture.h"
#include "support/vm_test_helpers.h"

// Interface calls on a raw receiver. Portable: these run
// natively and under Emscripten, and their results and trap messages must be
// the same in both.

using namespace caldril::vm;
using test::InterfaceCallOptions;
using test::interfaceCallModule;

namespace {

bool load(const ModuleImage& module, std::string& error) {
  std::vector<ModuleImage> images{module};
  LoadedProgram program;
  return test::loadPinnedFixtures(images, program, &error);
}

VmExecResult run(const ModuleImage& module) {
  std::vector<ModuleImage> images{module};
  test::pinLinkerFixtures(images);
  return exec(images[0], 0);
}

InterfaceCallOptions call(uint32_t dispatchType, uint32_t slot,
                          InterfaceCallOptions::Receiver receiver = InterfaceCallOptions::Receiver::C,
                          uint16_t flags = 1) {
  InterfaceCallOptions options;
  options.dispatchType = dispatchType;
  options.slot = slot;
  options.receiver = receiver;
  options.flags = flags;
  return options;
}

}  // namespace

// spec: VM-EXEC-015(1), VM-EXEC-006(1), VM-EXEC-006(4)
TEST_CASE("raw-receiver interface calls dispatch through the site's interface") {
  using Receiver = InterfaceCallOptions::Receiver;
  struct Case {
    uint32_t dispatchType, slot;
    Receiver receiver;
    int32_t expected;
  };
  for (const auto& item : {Case{test::kIfaceI, 0, Receiver::C, 42},
                           Case{test::kIfaceJ, 0, Receiver::C, 7},
                           Case{test::kIfaceJ, 0, Receiver::D, 9}}) {
    INFO(item.dispatchType);
    const auto result = run(interfaceCallModule(call(item.dispatchType, item.slot, item.receiver)));
    INFO(result.trapMsg);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == item.expected);
  }

  SUBCASE("the callee's receiver local is the raw handle") {
    auto options = call(test::kIfaceI, 1);
    options.compareWithReceiver = true;
    const auto result = run(interfaceCallModule(options));
    INFO(result.trapMsg);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 1);
  }
}

// spec: VM-EXEC-015(1)
TEST_CASE("a raw-receiver call unwraps a box and uses the site's interface, not the box's") {
  using Receiver = InterfaceCallOptions::Receiver;
  // The box was made at J; the site names I. A class listing both answers I's
  // slot 0 (42), where the box's own index would have reached J's (7).
  const auto raw = run(interfaceCallModule(call(test::kIfaceI, 0, Receiver::BoxOfCAtJ)));
  INFO(raw.trapMsg);
  CHECK_FALSE(raw.trapped);
  CHECK(raw.value == 42);

  // Flags 0 is unchanged: the box's index decides.
  const auto boxed = run(interfaceCallModule(call(test::kIfaceJ, 0, Receiver::BoxOfCAtJ, 0)));
  INFO(boxed.trapMsg);
  CHECK_FALSE(boxed.trapped);
  CHECK(boxed.value == 7);

  SUBCASE("the callee's receiver is the box's target") {
    auto options = call(test::kIfaceI, 1, Receiver::BoxOfCAtJ);
    options.compareWithReceiver = true;
    const auto result = run(interfaceCallModule(options));
    INFO(result.trapMsg);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 1);
  }
}

// spec: VM-EXEC-015(1)
TEST_CASE("raw-receiver calls trap before any frame on a receiver they cannot dispatch") {
  using Receiver = InterfaceCallOptions::Receiver;
  struct Case {
    const char* name;
    InterfaceCallOptions options;
    TrapCode code;
    const char* message;
  };
  const Case cases[] = {
      {"a class that does not list the interface", call(test::kIfaceI, 0, Receiver::D),
       TrapCode::TypeMismatch,
       "class `iface.module.Api.D` does not implement interface `iface.module.Api.I`"},
      {"an interface no class lists", call(test::kIfaceK, 0),
       TrapCode::TypeMismatch,
       "class `iface.module.Api.C` does not implement interface `iface.module.Api.K`"},
      {"undefined", call(test::kIfaceI, 0, Receiver::Undefined), TrapCode::NullDeref, "null deref"},
      {"null", call(test::kIfaceI, 0, Receiver::Null), TrapCode::NullDeref, "null deref"},
      {"a string handle", call(test::kIfaceI, 0, Receiver::String), TrapCode::InvalidHandle,
       "invalid object handle"},
  };
  for (const auto& item : cases) {
    INFO(item.name);
    const auto result = run(interfaceCallModule(item.options));
    INFO(result.trapMsg);
    CHECK(result.trapped);
    CHECK(result.code == item.code);
    CHECK(result.trapMsg.find(item.message) != std::string::npos);
    // The trap is at the call, in main: no callee frame was pushed.
    CHECK(result.stack.size() == 1);
    if (!result.stack.empty())
      CHECK(result.stack.front().funcName == "main");
  }
}

// spec: VM-LOAD-015(1)
TEST_CASE("the loader refuses indirect-call evidence that does not name exactly the indirect calls") {
  using Evidence = InterfaceCallOptions::Evidence;
  for (const uint16_t flags : {uint16_t{0}, uint16_t{1}}) {
    for (const auto evidence : {Evidence::Missing, Evidence::Duplicate, Evidence::Stray,
                                Evidence::VirtualKind, Evidence::OtherSlot}) {
      INFO(flags);
      INFO(static_cast<int>(evidence));
      auto options = call(test::kIfaceI, 0, InterfaceCallOptions::Receiver::C, flags);
      options.evidence = evidence;
      std::string error;
      CHECK_FALSE(load(interfaceCallModule(options), error));
      CHECK(error == "vm.load: indirect-call evidence is invalid");
    }
  }
}

// spec: VM-LOAD-015(2)
TEST_CASE("a raw-receiver site must resolve to an interface") {
  std::string error;
  CHECK_FALSE(load(interfaceCallModule(call(test::kIfaceC, 0)), error));
  CHECK(error == "vm.load: interface call site does not name an interface");

  SUBCASE("an interface no class lists resolves to Reference and loads") {
    std::string accepted;
    CHECK(load(interfaceCallModule(call(test::kIfaceK, 0)), accepted));
    CHECK(accepted.empty());
  }
  SUBCASE("a boxed site is not held to the kind rule") {
    std::string boxed;
    CHECK(load(interfaceCallModule(call(test::kIfaceK, 0, InterfaceCallOptions::Receiver::C, 0)), boxed));
  }
}

// spec: VM-LOAD-015(3)
TEST_CASE("the loader holds every interface call's evidence to its interface's contract") {
  for (const uint16_t flags : {uint16_t{0}, uint16_t{1}}) {
    INFO(flags);
    auto wrongResult = call(test::kIfaceI, 0, InterfaceCallOptions::Receiver::C, flags);
    wrongResult.evidenceResultType = static_cast<int32_t>(test::kIfaceBool);
    std::string error;
    CHECK_FALSE(load(interfaceCallModule(wrongResult), error));
    CHECK(error == "vm.load: interface call evidence does not match its interface");

    auto beyond = call(test::kIfaceI, 2, InterfaceCallOptions::Receiver::C, flags);
    std::string slotError;
    CHECK_FALSE(load(interfaceCallModule(beyond), slotError));
    CHECK(slotError == "vm.load: interface call evidence does not match its interface");

    std::string accepted;
    CHECK(load(interfaceCallModule(call(test::kIfaceI, 1, InterfaceCallOptions::Receiver::C, flags)), accepted));
    CHECK(accepted.empty());
  }
}

// spec: VM-EXEC-015(2)
TEST_CASE("ten thousand raw-receiver calls complete within a four KiB heap") {
  auto options = call(test::kIfaceI, 0);
  options.calls = 10000;
  VmConfig config;
  config.rootBudget.maxHeapBytes = 4096;
  std::vector<ModuleImage> images{interfaceCallModule(options)};
  test::pinLinkerFixtures(images);
  const auto result = exec(images[0], 0, config);
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

namespace {

// A generic `call<T>(o: object) -> i32` whose body is one raw-receiver
// CALL_IFACE through `I<T>`, an interface template; class C1 lists I<i32>
// and C2 lists I<bool>. `main` calls call<i32> on its first object and
// call<bool> on its second, and returns first * 10 + second.
ModuleImage interfaceTemplateCallModule(bool secondIsC1, bool badSiteParameter = false) {
  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {"", "tpl.module", "Api", "I", "C1", "C2", "run", "main", "call"};
  auto nominal = [](uint32_t nameSid, uint32_t arity) {
    RmodTypeRecord type{};
    type.kind = RmodTypeKind::Nominal;
    type.moduleIdentitySid = 1;
    type.namespacePath = {2};
    type.nameSid = nameSid;
    type.genericArity = arity;
    return type;
  };
  auto constructed = [](uint32_t argument) {
    RmodTypeRecord type{};
    type.kind = RmodTypeKind::Constructed;
    type.definitionTypeIndex = 3;
    type.arguments = {RmodClosedTypeUse{argument, RmodNullability::NonNullable}};
    return type;
  };
  image.rmodTypes = {test::ifaceBuiltIn(RmodBuiltInType::Int32), test::ifaceBuiltIn(RmodBuiltInType::Boolean),
                     test::ifaceBuiltIn(RmodBuiltInType::Object), nominal(3, 1), constructed(0), constructed(1),
                     nominal(4, 0), nominal(5, 0)};
  image.rmodI32TypeIndex = 0;
  for (const uint32_t type : {6u, 7u}) {
    RmodModuleTypeLayout layout{};
    layout.typeIndex = type;
    layout.kind = RmodModuleLayoutKind::HeapObject;
    layout.headerSize = 4;
    layout.size = 4;
    layout.alignment = 4;
    image.rmodTypeLayouts.push_back(layout);
  }

  RmodTypeTemplateDefinition iface{};
  iface.kind = RmodTypeTemplateKind::Interface;
  iface.identityTypeIndex = 3;
  iface.genericParameters = {RmodGenericParameterDeclaration{RmodGenericParameterOwnerKind::Type, 0}};
  RmodTypeTemplateInterfaceMember run{};
  run.identity.ownerKind = RmodFunctionOwnerKind::Type;
  run.identity.ownerTypeIndex = 3;
  run.identity.nameSid = 6;
  run.identity.declarationKind = RmodSymbolDeclarationKind::InstanceMethod;
  run.genericParameters = iface.genericParameters;
  run.signature.returnType = test::ifaceClosed(0);
  run.slot = 0;
  iface.members = {run};
  image.rmodTypeTemplates = {iface};

  RmodFunctionIdentity callIdentity{};
  callIdentity.ownerModuleSid = 1;
  callIdentity.namespacePath = {2};
  callIdentity.nameSid = 8;
  callIdentity.declaredGenericArity = 1;

  // main
  BytecodeBuilder main;
  std::vector<RmodBodyPatchSite> patches;
  // The next instruction names this type.
  auto typeHere = [&](uint32_t typeIndex) {
    RmodBodyPatchSite patch{};
    patch.kind = RmodBodyPatchKind::ConstTid;
    patch.destination = RmodOperandLocation{static_cast<uint32_t>(main.code().size()), 1};
    patch.type = test::ifaceClosed(typeIndex);
    patches.push_back(patch);
  };
  auto callTemplate = [&](uint32_t request) {
    RmodBodyPatchSite patch{};
    patch.kind = RmodBodyPatchKind::CallTemplate;
    patch.instructionOffset = static_cast<uint32_t>(main.code().size());
    patch.instantiationIndex = request;
    patches.push_back(patch);
    main.emitCall(std::numeric_limits<uint16_t>::max());
  };
  typeHere(6);
  main.emitNewObj(1);
  callTemplate(0);
  main.emitMov(3, 0);
  typeHere(secondIsC1 ? 6 : 7);
  main.emitNewObj(1);
  callTemplate(1);
  main.emitI32TimesTen(3, 4);
  main.emitI32Add(0, 3, 0);
  main.emitRet(0);
  VmFunction mainFunction;
  mainFunction.name = "main";
  mainFunction.regCount = 5;
  mainFunction.regTypes = {VmValueType::I32, VmValueType::Object, VmValueType::TypeId, VmValueType::I32, VmValueType::I32};
  mainFunction.code = main.takeCode();
  RmodFunctionRecord mainRecord{};
  mainRecord.identity.ownerModuleSid = 1;
  mainRecord.identity.namespacePath = {2};
  mainRecord.identity.nameSid = 7;
  mainRecord.signature = test::ifaceSignature(0);
  mainRecord.body.codeSize = static_cast<uint32_t>(mainFunction.code.size());
  mainRecord.body.patches = patches;
  image.functions.push_back(std::move(mainFunction));
  image.rmodFunctions.push_back(std::move(mainRecord));

  // C1.run = 1, C2.run = 2
  for (const uint32_t owner : {6u, 7u}) {
    BytecodeBuilder code;
    code.emitI32Const(0, owner == 6 ? 1 : 2);
    code.emitRet(0);
    VmFunction function;
    function.name = owner == 6 ? "C1.run" : "C2.run";
    function.regCount = 1;
    function.regTypes = {VmValueType::I32};
    function.localCount = 1;
    function.argCount = 1;
    function.localTypes = {VmValueType::Object};
    function.code = code.takeCode();
    RmodFunctionRecord record{};
    record.identity.ownerKind = RmodFunctionOwnerKind::Type;
    record.identity.ownerTypeIndex = owner;
    record.identity.nameSid = 6;
    record.identity.declarationKind = RmodSymbolDeclarationKind::InstanceMethod;
    record.signature = test::ifaceSignature(0);
    record.body.codeSize = static_cast<uint32_t>(function.code.size());
    image.functions.push_back(std::move(function));
    image.rmodFunctions.push_back(std::move(record));
    RmodModuleClassDispatch dispatch{};
    dispatch.classTypeIndex = owner;
    RmodModuleInterfaceDispatch listing{};
    listing.interfaceTypeIndex = owner == 6 ? 4 : 5;
    listing.signatures = {test::ifaceSignature(0)};
    listing.methods = {RmodDispatchTarget{RmodDispatchTargetKind::Local, static_cast<uint32_t>(image.functions.size() - 1)}};
    dispatch.interfaces = {listing};
    image.rmodDispatchTables.push_back(dispatch);
  }

  // call<T>(o: object) -> i32: one CALL_IFACE through I<T>.
  RmodTypeReference parameter{};
  parameter.kind = RmodTypeReferenceKind::GenericParameter;
  parameter.genericOwner = RmodGenericParameterOwnerKind::Function;
  parameter.genericOrdinal = badSiteParameter ? 5 : 0;
  parameter.nullability = RmodNullability::NonNullable;
  RmodTemplateBody templ{};
  templ.identity = callIdentity;
  templ.genericParameters = {RmodGenericParameterDeclaration{RmodGenericParameterOwnerKind::Function, 0}};
  templ.signature.parameters = {RmodContractParameter{test::ifaceClosed(2, RmodNullability::Nullable),
                                                      RmodPassStyle::Value, RmodMutability::Immutable}};
  templ.signature.returnType = test::ifaceClosed(0);
  templ.body.frame.registerCount = 2;
  templ.body.frame.localCount = 1;
  templ.body.frame.argumentCount = 1;
  templ.body.frame.registers = {
      RmodTemplateValueSlotDescriptor{RmodCompilerValueKind::I32, test::ifaceClosed(0), RmodValueSlotRole::Ordinary},
      RmodTemplateValueSlotDescriptor{RmodCompilerValueKind::Reference, test::ifaceClosed(2, RmodNullability::Nullable),
                                      RmodValueSlotRole::Ordinary}};
  templ.body.frame.locals = {
      RmodTemplateValueSlotDescriptor{RmodCompilerValueKind::Reference, test::ifaceClosed(2, RmodNullability::Nullable),
                                      RmodValueSlotRole::Ordinary}};
  templ.body.frame.localStorage = {RmodLocalStorage{}};
  BytecodeBuilder body;
  body.emitLdLocal(1, 0);
  const auto callPc = static_cast<uint32_t>(body.code().size());
  body.emitCallIfaceWindow(1, 0, 1, 0);
  body.emitRet(0);
  templ.body.code = body.takeCode();
  RmodIndirectCallEvidence evidence{};
  evidence.instructionOffset = callPc;
  evidence.kind = RmodIndirectCallDispatchKind::Interface;
  evidence.dispatchType.kind = RmodTypeReferenceKind::Constructed;
  evidence.dispatchType.definitionTypeIndex = 3;
  evidence.dispatchType.components = {parameter};
  evidence.dispatchType.nullability = RmodNullability::NonNullable;
  evidence.slot = 0;
  evidence.signature.returnType = test::ifaceClosed(0);
  templ.body.indirectCalls = {evidence};
  image.rmodTemplates = {templ};

  for (const uint32_t argument : {0u, 1u}) {
    RmodInstantiationRequest request{};
    request.callableTarget = callIdentity;
    request.typeArguments = {test::ifaceClosed(argument)};
    image.rmodInstantiations.push_back(request);
  }
  return image;
}

}  // namespace

// spec: VM-LOAD-015(2), VM-EXEC-015(1)
TEST_CASE("a template's interface call site resolves per instantiation") {
  // call<i32> reaches C1's itable for I<i32>, call<bool> C2's for I<bool>.
  const auto both = run(interfaceTemplateCallModule(false));
  INFO(both.trapMsg);
  CHECK_FALSE(both.trapped);
  CHECK(both.value == 12);

  // call<bool> on a C1: the instantiation's interface is I<bool>, which C1 does not list.
  const auto wrong = run(interfaceTemplateCallModule(true));
  CHECK(wrong.trapped);
  CHECK(wrong.code == TrapCode::TypeMismatch);
  CHECK(wrong.trapMsg.find("class `tpl.module.Api.C1` does not implement interface") != std::string::npos);

  // A site that does not resolve fails its root, and so the load (VM-GEN-003).
  std::string error;
  CHECK_FALSE(load(interfaceTemplateCallModule(false, true), error));
  CHECK(error == "vm.load: template dispatch receiver site type is unresolved");
}

// spec: INTRINSIC-013(1), VM-LOAD-009(6)
TEST_CASE("a byte-storage role gives the VM the class of any module") {
  auto fixture = interfaceCallModule();
  RmodExportedType view{};
  view.identity.ownerKind = RmodFunctionOwnerKind::Namespace;
  view.identity.ownerModuleSid = 1;
  view.identity.namespacePath = {2};
  view.identity.nameSid = fixture.rmodTypes[test::kIfaceC].nameSid;
  view.identity.declarationKind = RmodSymbolDeclarationKind::Type;
  view.nominalTypeIndex = view.bodyIndex = test::kIfaceC;
  view.kind = RmodExportedTypeKind::Class;
  view.intrinsicRole = RmodIntrinsicTypeRole::ArrayBuffer;
  fixture.rmodExportedTypes.push_back(view);

  BytecodeBuilder code;
  code.emitF64ConstBits(1, 0x4020000000000000);  // 8.0
  code.emitI32Const(2, 0);                         // a buffer
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ByteStorageNew), 2);
  code.emitI32Const(3, 7);
  code.emitRet(3);
  auto& main = fixture.functions[0];
  main.code = code.takeCode();
  main.labelOffsets.clear();
  main.regCount = 4;
  main.regTypes = {VmValueType::Object, VmValueType::F64, VmValueType::I32, VmValueType::I32};
  auto& body = fixture.rmodFunctions[0].body;
  body.codeSize = static_cast<uint32_t>(main.code.size());
  body.patches.clear();
  body.indirectCalls.clear();

  LoadedProgram program;
  std::string error;
  std::vector<ModuleImage> one{fixture};
  REQUIRE_MESSAGE(test::loadPinnedFixtures(one, program, &error), error);
  CHECK(program.byteViewTypeIds[0] == program.modules[0].rmodTypeRuntimeIds[test::kIfaceC]);
  const auto made = exec(program, FuncRef{0, 0});
  CHECK_MESSAGE(!made.trapped, made.trapMsg);

  // Without the role the VM has no class for the view.
  auto plain = fixture;
  plain.rmodExportedTypes.back().intrinsicRole = RmodIntrinsicTypeRole::Ordinary;
  LoadedProgram unmarked;
  std::vector<ModuleImage> without{plain};
  REQUIRE_MESSAGE(test::loadPinnedFixtures(without, unmarked, &error), error);
  CHECK(exec(unmarked, FuncRef{0, 0}).code == TrapCode::TypeMismatch);

  // One class of a program holds each payload.
  auto second = fixture;
  second.stringPool[second.moduleNameSid] = "another";
  LoadedProgram both;
  std::vector<ModuleImage> two{fixture, second};
  CHECK_FALSE(test::loadPinnedFixtures(two, both, &error));
  CHECK_MESSAGE(error.find("multiple types of one byte-storage role") != std::string::npos, error);
}
