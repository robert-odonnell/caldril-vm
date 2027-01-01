#include <doctest.h>

#include <algorithm>
#include <bit>
#include <limits>
#include <optional>
#include <tuple>
#include <utility>

#include "runtime/vm/module_loader.h"
#include "runtime/vm/module_format.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_decode.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/natives/natives.h"
#include "runtime/vm/verifier.h"
#include "support/vm_test_helpers.h"
#include "common/source/string_interner.h"
#include "support/bytecode_builder.h"

using namespace caldril;
using namespace caldril::vm;

namespace {

RmodTypeRecord builtIn(RmodBuiltInType kind) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::BuiltIn;
  type.builtInKind = kind;
  return type;
}

RmodTypeRecord nominal(uint32_t moduleSid,
                            uint32_t namespaceSid,
                            uint32_t nameSid) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::Nominal;
  type.moduleIdentitySid = moduleSid;
  type.namespacePath = {namespaceSid};
  type.nameSid = nameSid;
  return type;
}

RmodSymbolIdentity namespaceTypeIdentity(uint32_t moduleSid,
                                              uint32_t namespaceSid,
                                              uint32_t nameSid,
                                              uint32_t genericArity) {
  RmodSymbolIdentity identity{};
  identity.ownerKind = RmodFunctionOwnerKind::Namespace;
  identity.ownerModuleSid = moduleSid;
  identity.namespacePath = {namespaceSid};
  identity.nameSid = nameSid;
  identity.declarationKind = RmodSymbolDeclarationKind::Type;
  identity.declaredGenericArity = genericArity;
  return identity;
}

void stampTypeImportFingerprint(ModuleImage& consumer,
                                std::size_t importIndex,
                                ModuleImage& provider,
                                std::size_t exportIndex) {
  REQUIRE(importIndex < consumer.rmodImports.size());
  REQUIRE(exportIndex < provider.rmodExportedTypes.size());
  RmodTypeContractFingerprint fingerprint{};
  std::string error;
  REQUIRE(rebuildRmodTypeContractFingerprint(
      provider,
      provider.rmodExportedTypes[exportIndex],
      fingerprint,
      &error));
  provider.rmodExportedTypes[exportIndex].fingerprint = fingerprint;
  consumer.rmodImports[importIndex].expectedFingerprint = fingerprint;
}

VmFunction providerPaddingFunction() {
  BytecodeBuilder code;
  code.emitI32Const(0, 0);
  code.emitRet(0);
  VmFunction function;
  function.name = "provider_padding";
  function.regCount = 1;
  function.regTypes = {VmValueType::I32};
  function.code = code.takeCode();
  return function;
}

ModuleImage rmodTypeModule(bool reordered, bool ownsDefinitions) {
  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {
      "", ownsDefinitions ? "types.owner" : (reordered ? "types.b" : "types.a"),
      "types.owner", "Shared",
      "Node", "PrivateValue", "probe"};

  const auto i32Index = reordered ? 2u : 0u;
  const auto nodeIndex = reordered ? 1u : 2u;
  if (reordered) {
    image.rmodTypes = {
        builtIn(RmodBuiltInType::Object),
        nominal(2, 3, 4),
        builtIn(RmodBuiltInType::Int32)};
  } else {
    image.rmodTypes = {
        builtIn(RmodBuiltInType::Int32),
        builtIn(RmodBuiltInType::Object),
        nominal(2, 3, 4)};
  }
  RmodTypeRecord array{};
  array.kind = RmodTypeKind::Array;
  array.element = RmodClosedTypeUse{
      i32Index, RmodNullability::NonNullable};
  image.rmodTypes.push_back(array);

  if (ownsDefinitions) {
    image.rmodTypes.push_back(nominal(2, 3, 5));
    RmodExportedType exported{};
    exported.identity = namespaceTypeIdentity(2, 3, 4, 0);
    exported.nominalTypeIndex = nodeIndex;
    exported.bodyIndex = nodeIndex;
    exported.kind = RmodExportedTypeKind::Class;
    image.rmodExportedTypes.push_back(exported);

    RmodModuleTypeLayout objectLayout{};
    objectLayout.typeIndex = nodeIndex;
    objectLayout.kind = RmodModuleLayoutKind::HeapObject;
    objectLayout.headerSize = 4;
    objectLayout.size = 4;
    objectLayout.alignment = 4;
    image.rmodTypeLayouts.push_back(objectLayout);

    RmodModuleTypeLayout valueLayout{};
    valueLayout.typeIndex = 4;
    valueLayout.kind = RmodModuleLayoutKind::Struct;
    valueLayout.size = 8;
    valueLayout.alignment = 4;
    valueLayout.referenceOffsets = {4};
    image.rmodTypeLayouts.push_back(valueLayout);
  } else {
    RmodImport import{};
    import.kind = RmodImportKind::Type;
    import.target = namespaceTypeIdentity(2, 3, 4, 0);
    import.expectedTypeIndex = nodeIndex;
    image.rmodImports.push_back(std::move(import));
  }
  image.rmodI32TypeIndex = i32Index;

  BytecodeBuilder code;
  code.emitConstTid(0, std::numeric_limits<uint32_t>::max());
  code.emitRet(0);
  VmFunction function;
  function.name = "probe";
  function.regCount = 1;
  function.regTypes = {VmValueType::TypeId};
  function.code = code.takeCode();
  image.functions.push_back(function);

  RmodFunctionRecord rmodFunction{};
  rmodFunction.identity.ownerModuleSid = 1;
  rmodFunction.identity.nameSid = 6;
  rmodFunction.body.codeSize =
      static_cast<uint32_t>(image.functions[0].code.size());
  RmodBodyPatchSite patch{};
  patch.kind = RmodBodyPatchKind::ConstTid;
  patch.destination = RmodOperandLocation{0, 1};
  patch.type.kind = RmodTypeReferenceKind::Closed;
  patch.type.closedType = RmodClosedTypeUse{
      3, RmodNullability::NonNullable};
  rmodFunction.body.patches.push_back(patch);
  image.rmodFunctions.push_back(rmodFunction);
  return image;
}

uint32_t constTidImmediate(const VmFunction& function) {
  uint32_t pc = 0;
  DecodedInst instruction{};
  DecodeError error{};
  REQUIRE(decodeInst(function.code, pc, instruction, error));
  REQUIRE(instruction.op == Op::CONST_TID);
  return instruction.uimm;
}

std::vector<uint32_t> constTidImmediates(const VmFunction& function) {
  std::vector<uint32_t> result;
  uint32_t pc = 0;
  while (pc < function.code.size()) {
    DecodedInst instruction{};
    DecodeError error{};
    REQUIRE(decodeInst(function.code, pc, instruction, error));
    if (instruction.op == Op::CONST_TID)
      result.push_back(instruction.uimm);
  }
  return result;
}

ModuleImage rmodTemplateCallModule() {
  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {"", "generic.module", "main", "identity"};
  image.rmodTypes = {builtIn(RmodBuiltInType::Int32)};
  image.rmodI32TypeIndex = 0;

  RmodFunctionIdentity mainIdentity{};
  mainIdentity.ownerModuleSid = 1;
  mainIdentity.nameSid = 2;

  BytecodeBuilder mainCode;
  mainCode.emitI32Const(1, 42);
  const auto callOffset = static_cast<uint32_t>(mainCode.code().size());
  mainCode.emitCall(std::numeric_limits<uint16_t>::max());
  mainCode.emitRet(0);

  VmFunction main;
  main.name = "main";
  main.regCount = 2;
  main.regTypes = {VmValueType::I32, VmValueType::Handle};
  // r1 stages the argument, a Transport register as in both compilers'
  // call windows (VM-VER-015(2)).
  main.regRoles = {RmodValueSlotRole::Ordinary, RmodValueSlotRole::Transport};
  main.code = mainCode.takeCode();
  image.functions.push_back(main);

  RmodFunctionRecord mainRecord{};
  mainRecord.identity = mainIdentity;
  mainRecord.signature.returnType =
      RmodClosedTypeUse{0, RmodNullability::NonNullable};
  mainRecord.body.codeSize = static_cast<uint32_t>(main.code.size());
  RmodBodyPatchSite callPatch{};
  callPatch.kind = RmodBodyPatchKind::CallTemplate;
  callPatch.instructionOffset = callOffset;
  callPatch.instantiationIndex = 0;
  mainRecord.body.patches.push_back(callPatch);
  image.rmodFunctions.push_back(mainRecord);

  RmodFunctionIdentity templateIdentity{};
  templateIdentity.ownerModuleSid = 1;
  templateIdentity.nameSid = 3;
  templateIdentity.declaredGenericArity = 1;

  RmodTypeReference genericType{};
  genericType.kind = RmodTypeReferenceKind::GenericParameter;
  genericType.genericOwner = RmodGenericParameterOwnerKind::Function;
  genericType.genericOrdinal = 0;

  RmodTemplateBody templ{};
  templ.identity = templateIdentity;
  templ.genericParameters.push_back(RmodGenericParameterDeclaration{
      RmodGenericParameterOwnerKind::Function, 0});
  templ.signature.parameters.push_back(RmodContractParameter{
      genericType,
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  templ.signature.returnType = genericType;
  templ.body.frame.registerCount = 1;
  templ.body.frame.localCount = 1;
  templ.body.frame.argumentCount = 1;
  templ.body.frame.registers.push_back(RmodTemplateValueSlotDescriptor{
      RmodCompilerValueKind::Handle,
      genericType,
      RmodValueSlotRole::GenericAbi});
  templ.body.frame.locals.push_back(RmodTemplateValueSlotDescriptor{
      RmodCompilerValueKind::Handle,
      genericType,
      RmodValueSlotRole::GenericAbi});
  templ.body.frame.localStorage.push_back(RmodLocalStorage{});
  BytecodeBuilder templateCode;
  templateCode.emitLdLocal(0, 0);
  templateCode.emitRet(0);
  templ.body.code = templateCode.takeCode();
  image.rmodTemplates.push_back(templ);

  RmodInstantiationRequest request{};
  request.callableTarget = templateIdentity;
  RmodTypeReference i32Type{};
  i32Type.kind = RmodTypeReferenceKind::Closed;
  i32Type.closedType =
      RmodClosedTypeUse{0, RmodNullability::NonNullable};
  request.typeArguments.push_back(i32Type);
  image.rmodInstantiations.push_back(request);
  image.rmodInstantiationRoots.push_back(0);
  return image;
}

ModuleImage rmodPrivateEnumModule() {
  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {
      "", "private.enum.module", "Tests", "Color", "main"};
  image.rmodTypes = {
      builtIn(RmodBuiltInType::Int32),
      nominal(1, 2, 3)};
  image.rmodI32TypeIndex = 0;

  RmodModuleTypeLayout enumLayout{};
  enumLayout.typeIndex = 1;
  enumLayout.kind = RmodModuleLayoutKind::Enum;
  enumLayout.size = sizeof(int32_t);
  enumLayout.alignment = sizeof(int32_t);
  image.rmodTypeLayouts.push_back(enumLayout);

  BytecodeBuilder code;
  code.emitI32Const(0, 1);
  code.emitRet(0);
  VmFunction function;
  function.name = "main";
  function.regCount = 1;
  function.regTypes = {VmValueType::I32};
  function.code = code.takeCode();
  image.functions.push_back(function);

  RmodFunctionRecord record{};
  record.identity.ownerModuleSid = 1;
  record.identity.namespacePath = {2};
  record.identity.nameSid = 4;
  record.signature.returnType = RmodClosedTypeUse{
      1, RmodNullability::NonNullable};
  record.frame.registerCount = 1;
  record.frame.registers.push_back(RmodValueSlotDescriptor{
      RmodCompilerValueKind::I32,
      RmodClosedTypeUse{1, RmodNullability::NonNullable},
      RmodValueSlotRole::Ordinary});
  record.body.codeSize = static_cast<uint32_t>(function.code.size());
  image.rmodFunctions.push_back(std::move(record));
  return image;
}

RmodTypeReference closedReference(uint32_t typeIndex) {
  RmodTypeReference reference{};
  reference.kind = RmodTypeReferenceKind::Closed;
  reference.closedType = RmodClosedTypeUse{
      typeIndex, RmodNullability::NonNullable};
  return reference;
}

std::vector<ModuleImage> rmodOrdinaryImportCall(
    bool instanceMethod = false) {
  constexpr uint32_t i32Index = 0;

  ModuleImage caller;
  caller.moduleNameSid = 1;
  caller.stringPool = {
      "", "call.import.caller", "Api", "main",
      "call.import.library", "answer", "Service"};
  caller.rmodTypes.push_back(builtIn(RmodBuiltInType::Int32));
  if (instanceMethod)
    caller.rmodTypes.push_back(nominal(4, 2, 6));
  caller.rmodI32TypeIndex = i32Index;

  BytecodeBuilder mainCode;
  if (instanceMethod)
    mainCode.emitI32Const(1, 0);
  mainCode.emitCallImportWindow(0);
  mainCode.emitRet(0);
  VmFunction main;
  main.name = "main";
  main.regCount = instanceMethod ? 2 : 1;
  main.regTypes.assign(main.regCount, VmValueType::I32);
  main.code = mainCode.takeCode();
  caller.functions.push_back(main);

  RmodFunctionRecord mainRecord{};
  mainRecord.identity.ownerModuleSid = 1;
  mainRecord.identity.namespacePath = {2};
  mainRecord.identity.nameSid = 3;
  mainRecord.signature.returnType = RmodClosedTypeUse{
      i32Index, RmodNullability::NonNullable};
  mainRecord.body.codeSize = static_cast<uint32_t>(main.code.size());
  caller.rmodFunctions.push_back(std::move(mainRecord));

  RmodImport import{};
  import.kind = RmodImportKind::Callable;
  import.target.ownerModuleSid = 4;
  import.target.namespacePath = {2};
  import.target.nameSid = 5;
  if (instanceMethod) {
    import.target.ownerKind = RmodFunctionOwnerKind::Type;
    import.target.ownerTypeIndex = 1;
    import.target.declarationKind =
        RmodSymbolDeclarationKind::InstanceMethod;
  }
  import.signature.returnType = closedReference(i32Index);
  caller.rmodImports.push_back(std::move(import));
  if (instanceMethod) {
    RmodImport typeImport{};
    typeImport.kind = RmodImportKind::Type;
    typeImport.target = namespaceTypeIdentity(4, 2, 6, 0);
    typeImport.expectedTypeIndex = 1;
    caller.rmodImports.push_back(std::move(typeImport));
  }

  ModuleImage library;
  library.moduleNameSid = 1;
  library.stringPool = {
      "", "call.import.library", "Api", "answer", "Service"};
  library.rmodTypes.push_back(builtIn(RmodBuiltInType::Int32));
  if (instanceMethod)
    library.rmodTypes.push_back(nominal(1, 2, 4));
  library.rmodI32TypeIndex = i32Index;

  BytecodeBuilder answerCode;
  answerCode.emitI32Const(0, 42);
  answerCode.emitRet(0);
  VmFunction answer;
  answer.name = "answer";
  answer.regCount = 1;
  answer.regTypes = {VmValueType::I32};
  if (instanceMethod) {
    answer.localCount = 1;
    answer.argCount = 1;
    answer.localTypes = {VmValueType::I32};
  }
  answer.code = answerCode.takeCode();
  library.functions.push_back(answer);

  RmodFunctionRecord answerRecord{};
  answerRecord.identity.ownerModuleSid = 1;
  answerRecord.identity.namespacePath = {2};
  answerRecord.identity.nameSid = 3;
  if (instanceMethod) {
    answerRecord.identity.ownerKind = RmodFunctionOwnerKind::Type;
    answerRecord.identity.ownerTypeIndex = 1;
    answerRecord.identity.declarationKind =
        RmodSymbolDeclarationKind::InstanceMethod;
  }
  answerRecord.signature.returnType = RmodClosedTypeUse{
      i32Index, RmodNullability::NonNullable};
  answerRecord.body.codeSize = static_cast<uint32_t>(answer.code.size());
  library.rmodFunctions.push_back(answerRecord);

  RmodExportedCallable exported{};
  exported.identity = answerRecord.identity;
  exported.signature.returnType = closedReference(i32Index);
  exported.bodyIndex = 0;
  library.rmodExportedCallables.push_back(std::move(exported));
  if (instanceMethod) {
    RmodExportedType exportedType{};
    exportedType.identity = namespaceTypeIdentity(1, 2, 4, 0);
    exportedType.nominalTypeIndex = 1;
    exportedType.bodyIndex = 1;
    exportedType.kind = RmodExportedTypeKind::Class;
    library.rmodExportedTypes.push_back(std::move(exportedType));
    stampTypeImportFingerprint(caller, 1, library, 0);
  }
  return {std::move(caller), std::move(library)};
}

std::vector<ModuleImage> rmodClosedInterfaceDispatchImport() {
  auto images = rmodOrdinaryImportCall(true);
  auto &consumer = images[0];
  auto &provider = images[1];

  constexpr uint32_t i32Type = 0;
  constexpr uint32_t baseType = 1;
  constexpr uint32_t boolType = 2;
  constexpr uint32_t interfaceType = 3;
  constexpr uint32_t derivedType = 4;

  consumer.stringPool.insert(
      consumer.stringPool.end(), {"wrong", "IRun", "Derived", "run"});
  provider.stringPool.insert(
      provider.stringPool.end(), {"wrong", "IRun", "run"});
  constexpr uint32_t consumerWrongSid = 7;
  constexpr uint32_t consumerInterfaceSid = 8;
  constexpr uint32_t consumerDerivedSid = 9;
  constexpr uint32_t consumerRunSid = 10;
  constexpr uint32_t providerWrongSid = 5;
  constexpr uint32_t providerInterfaceSid = 6;
  constexpr uint32_t providerRunSid = 7;

  consumer.rmodTypes.push_back(builtIn(RmodBuiltInType::Boolean));
  consumer.rmodTypes.push_back(nominal(4, 2, consumerInterfaceSid));
  consumer.rmodTypes.push_back(nominal(1, 2, consumerDerivedSid));
  provider.rmodTypes.push_back(builtIn(RmodBuiltInType::Boolean));
  provider.rmodTypes.push_back(nominal(1, 2, providerInterfaceSid));

  consumer.functions.clear();
  consumer.rmodFunctions.clear();

  auto &goodFunction = provider.functions[0];
  goodFunction.localCount = 2;
  goodFunction.argCount = 2;
  goodFunction.localTypes = {VmValueType::I32, VmValueType::I32};
  auto &goodRecord = provider.rmodFunctions[0];
  goodRecord.signature.parameters.push_back(RmodParameterType{
      RmodClosedTypeUse{
          i32Type, RmodNullability::NonNullable},
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  auto &goodExport = provider.rmodExportedCallables[0];
  goodExport.signature.parameters.push_back(RmodContractParameter{
      closedReference(i32Type),
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  consumer.rmodImports[0].signature.parameters.push_back(
      RmodContractParameter{
          closedReference(i32Type),
          RmodPassStyle::Value,
          RmodMutability::Immutable});

  BytecodeBuilder wrongCode;
  wrongCode.emitI32Const(0, -1);
  wrongCode.emitRet(0);
  VmFunction wrongFunction;
  wrongFunction.name = "wrong";
  wrongFunction.regCount = 1;
  wrongFunction.regTypes = {VmValueType::I32};
  wrongFunction.localCount = 2;
  wrongFunction.argCount = 2;
  wrongFunction.localTypes = {VmValueType::I32, VmValueType::I32};
  wrongFunction.code = wrongCode.takeCode();
  provider.functions.push_back(wrongFunction);

  RmodFunctionRecord wrongRecord{};
  wrongRecord.identity.ownerKind = RmodFunctionOwnerKind::Type;
  wrongRecord.identity.ownerTypeIndex = baseType;
  wrongRecord.identity.nameSid = providerWrongSid;
  wrongRecord.identity.declarationKind =
      RmodSymbolDeclarationKind::InstanceMethod;
  wrongRecord.signature.parameters.push_back(RmodParameterType{
      RmodClosedTypeUse{
          boolType, RmodNullability::NonNullable},
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  wrongRecord.signature.returnType = RmodClosedTypeUse{
      i32Type, RmodNullability::NonNullable};
  wrongRecord.body.codeSize =
      static_cast<uint32_t>(wrongFunction.code.size());
  provider.rmodFunctions.push_back(wrongRecord);

  RmodExportedCallable wrongExport{};
  wrongExport.identity = wrongRecord.identity;
  wrongExport.signature.parameters.push_back(RmodContractParameter{
      closedReference(boolType),
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  wrongExport.signature.returnType = closedReference(i32Type);
  wrongExport.bodyIndex = 1;
  provider.rmodExportedCallables.push_back(std::move(wrongExport));

  RmodImport interfaceImport{};
  interfaceImport.kind = RmodImportKind::Type;
  interfaceImport.target = namespaceTypeIdentity(
      4, 2, consumerInterfaceSid, 0);
  interfaceImport.expectedTypeIndex = interfaceType;
  consumer.rmodImports.push_back(std::move(interfaceImport));

  RmodImport wrongImport{};
  wrongImport.kind = RmodImportKind::Callable;
  wrongImport.target.ownerKind = RmodFunctionOwnerKind::Type;
  wrongImport.target.ownerTypeIndex = baseType;
  wrongImport.target.nameSid = consumerWrongSid;
  wrongImport.target.declarationKind =
      RmodSymbolDeclarationKind::InstanceMethod;
  wrongImport.signature.parameters.push_back(RmodContractParameter{
      closedReference(boolType),
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  wrongImport.signature.returnType = closedReference(i32Type);
  consumer.rmodImports.push_back(std::move(wrongImport));

  RmodExportedType interfaceExport{};
  interfaceExport.identity = namespaceTypeIdentity(
      1, 2, providerInterfaceSid, 0);
  interfaceExport.nominalTypeIndex = interfaceType;
  interfaceExport.bodyIndex = interfaceType;
  interfaceExport.kind = RmodExportedTypeKind::Interface;
  RmodExportedMethod runMethod{};
  runMethod.identity.ownerKind = RmodFunctionOwnerKind::Type;
  runMethod.identity.ownerTypeIndex = interfaceType;
  runMethod.identity.nameSid = providerRunSid;
  runMethod.identity.declarationKind =
      RmodSymbolDeclarationKind::InstanceMethod;
  runMethod.nameSid = providerRunSid;
  runMethod.signature.parameters.push_back(RmodContractParameter{
      closedReference(i32Type),
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  runMethod.signature.returnType = closedReference(i32Type);
  runMethod.interfaceSlot = 0;
  interfaceExport.methods.push_back(std::move(runMethod));
  provider.rmodExportedTypes.push_back(std::move(interfaceExport));

  RmodFunctionSignature dispatchSignature{};
  dispatchSignature.parameters.push_back(RmodParameterType{
      RmodClosedTypeUse{
          i32Type, RmodNullability::NonNullable},
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  dispatchSignature.returnType = RmodClosedTypeUse{
      i32Type, RmodNullability::NonNullable};
  RmodModuleClassDispatch baseDispatch{};
  baseDispatch.classTypeIndex = baseType;
  baseDispatch.vtableSignatures.push_back(dispatchSignature);
  baseDispatch.vtable.push_back(RmodDispatchTarget{
      RmodDispatchTargetKind::Local, 0});
  provider.rmodDispatchTables.push_back(std::move(baseDispatch));

  RmodModuleInterfaceDispatch interfaceDispatch{};
  interfaceDispatch.interfaceTypeIndex = interfaceType;
  interfaceDispatch.signatures.push_back(dispatchSignature);
  interfaceDispatch.methods.push_back(RmodDispatchTarget{
      RmodDispatchTargetKind::Imported, 0});
  RmodModuleClassDispatch classDispatch{};
  classDispatch.classTypeIndex = derivedType;
  classDispatch.baseTypeIndex = baseType;
  classDispatch.vtableSignatures.push_back(dispatchSignature);
  classDispatch.vtable.push_back(RmodDispatchTarget{
      RmodDispatchTargetKind::Imported, 0});
  classDispatch.interfaces.push_back(std::move(interfaceDispatch));
  consumer.rmodDispatchTables.push_back(std::move(classDispatch));

  stampTypeImportFingerprint(consumer, 1, provider, 0);
  stampTypeImportFingerprint(consumer, 2, provider, 1);
  (void)consumerRunSid;
  return images;
}

RmodTypeReference typeParameterReference(uint32_t ordinal = 0) {
  RmodTypeReference reference{};
  reference.kind = RmodTypeReferenceKind::GenericParameter;
  reference.genericOwner = RmodGenericParameterOwnerKind::Type;
  reference.genericOrdinal = ordinal;
  reference.nullability = RmodNullability::NonNullable;
  return reference;
}

RmodTypeReference constructedReference(
    uint32_t definitionTypeIndex,
    std::vector<RmodTypeReference> arguments) {
  RmodTypeReference reference{};
  reference.kind = RmodTypeReferenceKind::Constructed;
  reference.definitionTypeIndex = definitionTypeIndex;
  reference.components = std::move(arguments);
  reference.nullability = RmodNullability::NonNullable;
  return reference;
}

RmodTypeTemplateInterfaceMember interfaceMember(
    uint32_t ownerTypeIndex,
    uint32_t nameSid,
    uint32_t slot,
    RmodContractSignature signature) {
  RmodTypeTemplateInterfaceMember member{};
  member.identity.ownerKind = RmodFunctionOwnerKind::Type;
  member.identity.ownerTypeIndex = ownerTypeIndex;
  member.identity.nameSid = nameSid;
  member.identity.declarationKind =
      RmodSymbolDeclarationKind::InstanceMethod;
  member.genericParameters.push_back(RmodGenericParameterDeclaration{
      RmodGenericParameterOwnerKind::Type, 0});
  member.signature = std::move(signature);
  member.slot = slot;
  return member;
}

ModuleImage rmodInterfaceTemplateModule() {
  constexpr uint32_t i32Index = 0;
  constexpr uint32_t markerIndex = 1;
  constexpr uint32_t awaitableIndex = 2;

  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {
      "", "interface.module", "Api", "Marker", "Awaitable", "value",
      "next"};
  image.rmodTypes.push_back(builtIn(RmodBuiltInType::Int32));
  auto marker = nominal(1, 2, 3);
  marker.genericArity = 1;
  image.rmodTypes.push_back(std::move(marker));
  auto awaitable = nominal(1, 2, 4);
  awaitable.genericArity = 1;
  image.rmodTypes.push_back(std::move(awaitable));
  image.rmodI32TypeIndex = i32Index;

  const auto typeParameter = RmodGenericParameterDeclaration{
      RmodGenericParameterOwnerKind::Type, 0};

  RmodTypeTemplateDefinition markerTemplate{};
  markerTemplate.kind = RmodTypeTemplateKind::Interface;
  markerTemplate.identityTypeIndex = markerIndex;
  markerTemplate.genericParameters.push_back(typeParameter);
  RmodContractSignature markerValueSignature{};
  markerValueSignature.returnType = typeParameterReference();
  markerTemplate.members.push_back(interfaceMember(
      markerIndex, 5, 0, std::move(markerValueSignature)));
  image.rmodTypeTemplates.push_back(std::move(markerTemplate));

  RmodTypeTemplateDefinition awaitableTemplate{};
  awaitableTemplate.kind = RmodTypeTemplateKind::Interface;
  awaitableTemplate.identityTypeIndex = awaitableIndex;
  awaitableTemplate.genericParameters.push_back(typeParameter);
  awaitableTemplate.baseInterfaces.push_back(constructedReference(
      markerIndex, {typeParameterReference()}));

  RmodContractSignature valueSignature{};
  valueSignature.parameters.push_back(RmodContractParameter{
      typeParameterReference(),
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  valueSignature.returnType = typeParameterReference();
  awaitableTemplate.members.push_back(interfaceMember(
      awaitableIndex, 5, 0, std::move(valueSignature)));

  RmodContractSignature nextSignature{};
  nextSignature.returnType = constructedReference(
      awaitableIndex, {typeParameterReference()});
  awaitableTemplate.members.push_back(interfaceMember(
      awaitableIndex, 6, 1, std::move(nextSignature)));
  image.rmodTypeTemplates.push_back(std::move(awaitableTemplate));

  RmodInstantiationRequest request{};
  request.targetKind = RmodInstantiationTargetKind::Type;
  request.typeTargetIndex = awaitableIndex;
  request.typeArguments.push_back(closedReference(i32Index));
  image.rmodInstantiations.push_back(request);
  image.rmodInstantiations.push_back(std::move(request));
  image.rmodInstantiationRoots = {0, 1};
  return image;
}

ModuleImage rmodClassTemplateModule() {
  constexpr uint32_t i32Index = 0;
  constexpr uint32_t boolIndex = 1;
  constexpr uint32_t objectIndex = 2;
  constexpr uint32_t awaitableIndex = 3;
  constexpr uint32_t taskIndex = 4;

  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {
      "", "class.module", "Api", "Awaitable", "Task", "fiberId",
      "done", "value", "poll"};
  image.rmodTypes.push_back(builtIn(RmodBuiltInType::Int32));
  image.rmodTypes.push_back(builtIn(RmodBuiltInType::Boolean));
  image.rmodTypes.push_back(builtIn(RmodBuiltInType::Object));
  auto awaitable = nominal(1, 2, 3);
  awaitable.genericArity = 1;
  image.rmodTypes.push_back(std::move(awaitable));
  auto task = nominal(1, 2, 4);
  task.genericArity = 1;
  image.rmodTypes.push_back(std::move(task));
  image.rmodI32TypeIndex = i32Index;

  const auto typeParameter = RmodGenericParameterDeclaration{
      RmodGenericParameterOwnerKind::Type, 0};

  RmodContractSignature pollSignature{};
  pollSignature.parameters.push_back(RmodContractParameter{
      typeParameterReference(),
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  pollSignature.returnType = typeParameterReference();

  RmodTypeTemplateDefinition awaitableTemplate{};
  awaitableTemplate.kind = RmodTypeTemplateKind::Interface;
  awaitableTemplate.identityTypeIndex = awaitableIndex;
  awaitableTemplate.genericParameters.push_back(typeParameter);
  awaitableTemplate.members.push_back(interfaceMember(
      awaitableIndex, 8, 0, pollSignature));
  image.rmodTypeTemplates.push_back(std::move(awaitableTemplate));

  RmodFunctionIdentity pollIdentity{};
  pollIdentity.ownerKind = RmodFunctionOwnerKind::Type;
  pollIdentity.ownerTypeIndex = taskIndex;
  pollIdentity.nameSid = 8;
  pollIdentity.declarationKind =
      RmodSymbolDeclarationKind::InstanceMethod;

  RmodTemplateBody pollBody{};
  pollBody.identity = pollIdentity;
  pollBody.genericParameters.push_back(typeParameter);
  pollBody.signature = pollSignature;
  pollBody.body.frame.registerCount = 1;
  pollBody.body.frame.localCount = 1;
  pollBody.body.frame.argumentCount = 1;
  pollBody.body.frame.registers.push_back(
      RmodTemplateValueSlotDescriptor{
          RmodCompilerValueKind::Handle,
          typeParameterReference(),
          RmodValueSlotRole::GenericAbi});
  pollBody.body.frame.locals.push_back(
      RmodTemplateValueSlotDescriptor{
          RmodCompilerValueKind::Handle,
          typeParameterReference(),
          RmodValueSlotRole::GenericAbi});
  pollBody.body.frame.localStorage.push_back(RmodLocalStorage{});
  BytecodeBuilder pollCode;
  pollCode.emitLdLocal(0, 0);
  pollCode.emitRet(0);
  pollBody.body.code = pollCode.takeCode();
  image.rmodTemplates.push_back(std::move(pollBody));

  RmodInstantiationRequest pollRequest{};
  pollRequest.callableTarget = pollIdentity;
  pollRequest.typeArguments.push_back(typeParameterReference());
  image.rmodInstantiations.push_back(std::move(pollRequest));

  RmodCallableBindingRecipe pollBinding{};
  pollBinding.kind = RmodCallableBindingKind::Template;
  pollBinding.instantiationIndex = 0;

  RmodTypeTemplateDefinition taskTemplate{};
  taskTemplate.kind = RmodTypeTemplateKind::Class;
  taskTemplate.identityTypeIndex = taskIndex;
  taskTemplate.genericParameters.push_back(typeParameter);
  taskTemplate.baseType = closedReference(objectIndex);
  taskTemplate.interfaces.push_back(constructedReference(
      awaitableIndex, {typeParameterReference()}));
  taskTemplate.layout.headerSize = 4;
  taskTemplate.layout.minimumAlignment = 4;
  taskTemplate.layout.fields.push_back(RmodTypeTemplateField{
      0,
      5,
      closedReference(i32Index),
      RmodCompilerValueKind::I32,
      true});
  taskTemplate.layout.fields.push_back(RmodTypeTemplateField{
      1,
      6,
      closedReference(boolIndex),
      RmodCompilerValueKind::Bool,
      true});
  taskTemplate.layout.fields.push_back(RmodTypeTemplateField{
      2,
      7,
      typeParameterReference(),
      RmodCompilerValueKind::Handle,
      true});

  RmodTypeTemplateClassMethod pollMethod{};
  pollMethod.identity = pollIdentity;
  pollMethod.genericParameters.push_back(typeParameter);
  pollMethod.signature = pollSignature;
  pollMethod.bodyDefinition = pollIdentity;
  taskTemplate.methods.push_back(std::move(pollMethod));
  taskTemplate.vtable.push_back(RmodTypeTemplateVTableEntry{
      0, pollSignature, pollBinding});
  RmodTypeTemplateInterfaceDispatch dispatch{};
  dispatch.interfaceType = constructedReference(
      awaitableIndex, {typeParameterReference()});
  dispatch.signatures.push_back(pollSignature);
  dispatch.methodsBySlot.push_back(pollBinding);
  taskTemplate.interfaceDispatch.push_back(std::move(dispatch));
  image.rmodTypeTemplates.push_back(std::move(taskTemplate));

  RmodInstantiationRequest taskRequest{};
  taskRequest.targetKind = RmodInstantiationTargetKind::Type;
  taskRequest.typeTargetIndex = taskIndex;
  taskRequest.typeArguments.push_back(closedReference(i32Index));
  image.rmodInstantiations.push_back(taskRequest);
  image.rmodInstantiations.push_back(std::move(taskRequest));
  image.rmodInstantiationRoots = {1, 2};
  return image;
}

std::vector<ModuleImage> rmodCrossModuleTemplateCall() {
  auto caller = rmodTemplateCallModule();
  caller.stringPool[1] = "generic.caller";
  caller.stringPool.push_back("generic.library");
  caller.rmodInstantiations[0].callableTarget.ownerModuleSid = 4;
  RmodImport import{};
  import.kind = RmodImportKind::Callable;
  import.target = caller.rmodInstantiations[0].callableTarget;
  import.genericParameters = caller.rmodTemplates[0].genericParameters;
  import.signature = caller.rmodTemplates[0].signature;
  caller.rmodImports.push_back(std::move(import));
  caller.rmodTemplates.clear();

  auto library = rmodTemplateCallModule();
  library.stringPool[1] = "generic.library";
  library.functions.clear();
  library.functions.push_back(providerPaddingFunction());
  library.rmodFunctions.clear();
  library.rmodInstantiations.clear();
  library.rmodInstantiationRoots.clear();
  RmodExportedCallable exported{};
  exported.identity = library.rmodTemplates[0].identity;
  exported.genericParameters = library.rmodTemplates[0].genericParameters;
  exported.signature = library.rmodTemplates[0].signature;
  exported.bodyIsTemplate = true;
  exported.bodyIndex = 0;
  library.rmodExportedCallables.push_back(std::move(exported));
  return {std::move(caller), std::move(library)};
}

ModuleImage rmodTaskGetCallerModule() {
  constexpr uint32_t i32Index = 0;
  constexpr uint32_t taskIndex = 1;

  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {
      "", "task.caller", "Std", "Task", "get", "main", "read"};
  image.rmodTypes.push_back(builtIn(RmodBuiltInType::Int32));
  auto task = nominal(2, 2, 3);
  task.genericArity = 1;
  image.rmodTypes.push_back(std::move(task));
  image.rmodI32TypeIndex = i32Index;

  RmodFunctionIdentity mainIdentity{};
  mainIdentity.ownerModuleSid = 1;
  mainIdentity.nameSid = 5;

  BytecodeBuilder mainCode;
  mainCode.emitI32Const(1, 42);
  const auto mainCallOffset =
      static_cast<uint32_t>(mainCode.code().size());
  mainCode.emitCall(std::numeric_limits<uint16_t>::max());
  mainCode.emitRet(0);

  VmFunction main;
  main.name = "main";
  main.regCount = 2;
  main.regTypes = {VmValueType::I32, VmValueType::Handle};
  // r1 stages the argument, a Transport register as in both compilers'
  // call windows (VM-VER-015(2)).
  main.regRoles = {RmodValueSlotRole::Ordinary, RmodValueSlotRole::Transport};
  main.code = mainCode.takeCode();
  image.functions.push_back(main);

  RmodFunctionRecord mainRecord{};
  mainRecord.identity = mainIdentity;
  mainRecord.signature.returnType =
      RmodClosedTypeUse{i32Index, RmodNullability::NonNullable};
  mainRecord.body.codeSize = static_cast<uint32_t>(main.code.size());
  RmodBodyPatchSite mainCallPatch{};
  mainCallPatch.kind = RmodBodyPatchKind::CallTemplate;
  mainCallPatch.instructionOffset = mainCallOffset;
  mainCallPatch.instantiationIndex = 0;
  mainRecord.body.patches.push_back(mainCallPatch);
  image.rmodFunctions.push_back(std::move(mainRecord));

  RmodFunctionIdentity readIdentity{};
  readIdentity.ownerModuleSid = 1;
  readIdentity.nameSid = 6;
  readIdentity.declaredGenericArity = 1;

  RmodTypeReference functionTypeParameter{};
  functionTypeParameter.kind = RmodTypeReferenceKind::GenericParameter;
  functionTypeParameter.genericOwner =
      RmodGenericParameterOwnerKind::Function;
  functionTypeParameter.genericOrdinal = 0;
  functionTypeParameter.nullability = RmodNullability::NonNullable;

  RmodTemplateBody readTemplate{};
  readTemplate.identity = readIdentity;
  readTemplate.genericParameters.push_back(
      RmodGenericParameterDeclaration{
          RmodGenericParameterOwnerKind::Function, 0});
  readTemplate.signature.parameters.push_back(RmodContractParameter{
      functionTypeParameter,
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  readTemplate.signature.returnType = functionTypeParameter;
  readTemplate.body.frame.registerCount = 2;
  readTemplate.body.frame.localCount = 1;
  readTemplate.body.frame.argumentCount = 1;
  readTemplate.body.frame.registers.push_back(
      RmodTemplateValueSlotDescriptor{
          RmodCompilerValueKind::Handle,
          functionTypeParameter,
          RmodValueSlotRole::GenericAbi});
  readTemplate.body.frame.registers.push_back(
      RmodTemplateValueSlotDescriptor{
          RmodCompilerValueKind::Handle,
          functionTypeParameter,
          RmodValueSlotRole::GenericAbi});
  readTemplate.body.frame.locals.push_back(
      RmodTemplateValueSlotDescriptor{
          RmodCompilerValueKind::Handle,
          functionTypeParameter,
          RmodValueSlotRole::GenericAbi});
  readTemplate.body.frame.localStorage.push_back(RmodLocalStorage{});
  BytecodeBuilder readCode;
  readCode.emitLdLocal(1, 0);
  const auto getCallOffset =
      static_cast<uint32_t>(readCode.code().size());
  readCode.emitCall(std::numeric_limits<uint16_t>::max());
  readCode.emitRet(0);
  readTemplate.body.code = readCode.takeCode();
  RmodBodyPatchSite getCallPatch{};
  getCallPatch.kind = RmodBodyPatchKind::CallTemplate;
  getCallPatch.instructionOffset = getCallOffset;
  getCallPatch.instantiationIndex = 1;
  readTemplate.body.patches.push_back(getCallPatch);
  image.rmodTemplates.push_back(std::move(readTemplate));

  RmodInstantiationRequest readRequest{};
  readRequest.targetKind = RmodInstantiationTargetKind::Callable;
  readRequest.callableTarget = readIdentity;
  readRequest.typeArguments.push_back(closedReference(i32Index));
  image.rmodInstantiations.push_back(std::move(readRequest));

  RmodFunctionIdentity getIdentity{};
  getIdentity.ownerKind = RmodFunctionOwnerKind::Type;
  getIdentity.ownerTypeIndex = taskIndex;
  getIdentity.nameSid = 4;
  getIdentity.declarationKind =
      RmodSymbolDeclarationKind::InstanceMethod;
  RmodInstantiationRequest getRequest{};
  getRequest.targetKind = RmodInstantiationTargetKind::Callable;
  getRequest.callableTarget = getIdentity;
  getRequest.typeArguments.push_back(functionTypeParameter);
  image.rmodInstantiations.push_back(std::move(getRequest));
  image.rmodInstantiationRoots = {0};
  return image;
}

std::vector<ModuleImage> rmodCrossModuleTaskGetCall() {
  auto caller = rmodTaskGetCallerModule();
  RmodImport typeImport{};
  typeImport.kind = RmodImportKind::Type;
  typeImport.target = namespaceTypeIdentity(2, 2, 3, 1);
  typeImport.expectedTypeIndex = 1;
  caller.rmodImports.push_back(std::move(typeImport));
  const auto& getRequest = caller.rmodInstantiations[1];
  RmodImport import{};
  import.kind = RmodImportKind::Callable;
  import.target = getRequest.callableTarget;
  import.genericParameters.push_back(RmodGenericParameterDeclaration{
      RmodGenericParameterOwnerKind::Type, 0});
  import.signature.parameters.push_back(RmodContractParameter{
      typeParameterReference(),
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  import.signature.returnType = typeParameterReference();
  caller.rmodImports.push_back(std::move(import));

  auto library = rmodClassTemplateModule();
  library.stringPool[1] = "Std";
  library.stringPool[2] = "Std";
  library.stringPool[8] = "get";
  library.functions.push_back(providerPaddingFunction());
  library.rmodInstantiationRoots.clear();
  RmodExportedCallable exported{};
  exported.identity = library.rmodTemplates[0].identity;
  exported.genericParameters = library.rmodTemplates[0].genericParameters;
  exported.signature = library.rmodTemplates[0].signature;
  exported.bodyIsTemplate = true;
  exported.bodyIndex = 0;
  library.rmodExportedCallables.push_back(std::move(exported));
  RmodExportedType exportedType{};
  exportedType.identity = namespaceTypeIdentity(1, 2, 4, 1);
  exportedType.nominalTypeIndex = 4;
  exportedType.bodyIsTemplate = true;
  exportedType.bodyIndex = 1;
  exportedType.kind = RmodExportedTypeKind::Class;
  library.rmodExportedTypes.push_back(std::move(exportedType));
  stampTypeImportFingerprint(caller, 0, library, 0);
  return {std::move(caller), std::move(library)};
}

std::vector<ModuleImage> rmodCrossModuleInterfaceTypeTemplate() {
  auto caller = rmodInterfaceTemplateModule();
  caller.stringPool[1] = "interface.caller";
  caller.stringPool.push_back("interface.library");
  const auto libraryModuleSid =
      static_cast<uint32_t>(caller.stringPool.size() - 1);
  caller.rmodTypes[1].moduleIdentitySid = libraryModuleSid;
  caller.rmodTypes[2].moduleIdentitySid = libraryModuleSid;
  caller.rmodTypeTemplates.clear();
  RmodImport markerImport{};
  markerImport.kind = RmodImportKind::Type;
  markerImport.target = namespaceTypeIdentity(libraryModuleSid, 2, 3, 1);
  markerImport.expectedTypeIndex = 1;
  caller.rmodImports.push_back(std::move(markerImport));
  RmodImport import{};
  import.kind = RmodImportKind::Type;
  import.target = namespaceTypeIdentity(libraryModuleSid, 2, 4, 1);
  import.expectedTypeIndex = 2;
  caller.rmodImports.push_back(std::move(import));

  auto library = rmodInterfaceTemplateModule();
  library.stringPool[1] = "interface.library";
  library.rmodInstantiations.clear();
  library.rmodInstantiationRoots.clear();
  RmodExportedType exported{};
  exported.identity = namespaceTypeIdentity(1, 2, 4, 1);
  exported.nominalTypeIndex = 2;
  exported.bodyIsTemplate = true;
  exported.bodyIndex = 1;
  exported.kind = RmodExportedTypeKind::Interface;
  library.rmodExportedTypes.push_back(std::move(exported));
  RmodExportedType markerExport{};
  markerExport.identity = namespaceTypeIdentity(1, 2, 3, 1);
  markerExport.nominalTypeIndex = 1;
  markerExport.bodyIsTemplate = true;
  markerExport.bodyIndex = 0;
  markerExport.kind = RmodExportedTypeKind::Interface;
  library.rmodExportedTypes.push_back(std::move(markerExport));
  stampTypeImportFingerprint(caller, 0, library, 1);
  stampTypeImportFingerprint(caller, 1, library, 0);
  return {std::move(caller), std::move(library)};
}

std::vector<ModuleImage> rmodNestedCrossModuleInterfaceTypeTemplate() {
  auto images = rmodCrossModuleInterfaceTypeTemplate();
  auto& caller = images[0];
  caller.stringPool.push_back("Consumer");
  const auto consumerNameSid =
      static_cast<uint32_t>(caller.stringPool.size() - 1);
  auto consumer = nominal(1, 2, consumerNameSid);
  consumer.genericArity = 1;
  caller.rmodTypes.push_back(std::move(consumer));

  RmodTypeTemplateDefinition consumerTemplate{};
  consumerTemplate.kind = RmodTypeTemplateKind::Interface;
  consumerTemplate.identityTypeIndex = 3;
  consumerTemplate.genericParameters.push_back(
      RmodGenericParameterDeclaration{
          RmodGenericParameterOwnerKind::Type, 0});
  consumerTemplate.baseInterfaces.push_back(constructedReference(
      2, {typeParameterReference()}));
  caller.rmodTypeTemplates.push_back(std::move(consumerTemplate));
  caller.rmodInstantiations[0].typeTargetIndex = 3;
  caller.rmodInstantiationRoots = {0};
  return images;
}

ModuleImage rmodClosedClosureModule() {
  constexpr uint32_t i32Index = 0;
  constexpr uint32_t environmentIndex = 1;
  constexpr uint32_t functionTypeIndex = 2;

  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {
      "", "closure.module", "generated", "<>lambda00000001", "main",
      "lambda_body"};
  image.rmodTypes = {
      builtIn(RmodBuiltInType::Int32),
      nominal(1, 2, 3)};

  RmodTypeRecord functionType{};
  functionType.kind = RmodTypeKind::Function;
  functionType.returnType = RmodClosedTypeUse{
      i32Index, RmodNullability::NonNullable};
  functionType.parameters.push_back(RmodParameterType{
      RmodClosedTypeUse{
          i32Index, RmodNullability::NonNullable},
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  image.rmodTypes.push_back(functionType);
  image.rmodI32TypeIndex = i32Index;

  RmodModuleTypeLayout environmentLayout{};
  environmentLayout.typeIndex = environmentIndex;
  environmentLayout.kind = RmodModuleLayoutKind::HeapObject;
  environmentLayout.headerSize = 4;
  environmentLayout.size = 8;
  environmentLayout.alignment = 4;
  environmentLayout.fields.push_back(
      RmodModuleFieldLayout{4, 4, 4, false});
  image.rmodTypeLayouts.push_back(environmentLayout);

  BytecodeBuilder mainCode;
  mainCode.emitNewObj(4);
  mainCode.emitI32Const(5, 40);
  mainCode.emitStField(4, 0, 5);
  mainCode.emitMov(1, 4);
  mainCode.emitI32Const(2, 2);
  const auto closureCallPc = static_cast<uint32_t>(mainCode.code().size());
  mainCode.emitCallClosureWindow();
  mainCode.emitRet(0);

  VmFunction main;
  main.name = "main";
  // The reader records the closure call's site from its evidence below.
  main.closureSites = {VmFunction::ClosureSite{closureCallPc, 0, {}, {}}};
  main.regCount = 6;
  main.regTypes = {
      VmValueType::I32,
      VmValueType::Handle,
      VmValueType::I32,
      VmValueType::TypeId,
      VmValueType::Object,
      VmValueType::I32};
  main.code = mainCode.takeCode();
  image.functions.push_back(main);

  RmodFunctionRecord mainRecord{};
  mainRecord.identity.ownerModuleSid = 1;
  mainRecord.identity.nameSid = 4;
  mainRecord.signature.returnType = RmodClosedTypeUse{
      i32Index, RmodNullability::NonNullable};
  mainRecord.body.codeSize = static_cast<uint32_t>(main.code.size());
  RmodBodyPatchSite environmentTypePatch{};
  environmentTypePatch.kind = RmodBodyPatchKind::ConstTid;
  environmentTypePatch.destination = RmodOperandLocation{0, 1};
  environmentTypePatch.type.kind = RmodTypeReferenceKind::Closed;
  environmentTypePatch.type.closedType = RmodClosedTypeUse{
      environmentIndex, RmodNullability::NonNullable};
  mainRecord.body.patches.push_back(environmentTypePatch);
  // Every closure call names its site signature (VM-LOAD-015(1)): here
  // the closure's own function type, (i32) -> i32.
  RmodIndirectCallEvidence closureCall{};
  closureCall.instructionOffset = closureCallPc;
  closureCall.kind = RmodIndirectCallDispatchKind::Closure;
  closureCall.dispatchType.kind = RmodTypeReferenceKind::Closed;
  closureCall.dispatchType.closedType = RmodClosedTypeUse{
      functionTypeIndex, RmodNullability::NonNullable};
  RmodTypeReference i32Reference{};
  i32Reference.kind = RmodTypeReferenceKind::Closed;
  i32Reference.closedType = RmodClosedTypeUse{
      i32Index, RmodNullability::NonNullable};
  closureCall.signature.parameters.push_back(RmodContractParameter{
      i32Reference, RmodPassStyle::Value, RmodMutability::Immutable});
  closureCall.signature.returnType = i32Reference;
  mainRecord.body.indirectCalls.push_back(closureCall);
  image.rmodFunctions.push_back(mainRecord);

  BytecodeBuilder bodyCode;
  bodyCode.emitLdLocal(1, 0);
  bodyCode.emitLdField(2, 1, 0);
  bodyCode.emitLdLocal(3, 1);
  bodyCode.emitI32Add(0, 2, 3);
  bodyCode.emitRet(0);

  VmFunction body;
  body.name = "lambda_body";
  body.regCount = 4;
  body.localCount = 2;
  body.argCount = 2;
  body.regTypes = {
      VmValueType::I32,
      VmValueType::Object,
      VmValueType::I32,
      VmValueType::I32};
  body.localTypes = {VmValueType::Object, VmValueType::I32};
  body.code = bodyCode.takeCode();
  image.functions.push_back(body);

  RmodFunctionRecord bodyRecord{};
  bodyRecord.identity.ownerModuleSid = 1;
  bodyRecord.identity.nameSid = 5;
  bodyRecord.signature.returnType = RmodClosedTypeUse{
      i32Index, RmodNullability::NonNullable};
  bodyRecord.signature.parameters = {
      RmodParameterType{
          RmodClosedTypeUse{
              environmentIndex, RmodNullability::NonNullable},
          RmodPassStyle::Value,
          RmodMutability::Immutable},
      RmodParameterType{
          RmodClosedTypeUse{
              i32Index, RmodNullability::NonNullable},
          RmodPassStyle::Value,
          RmodMutability::Immutable}};
  bodyRecord.body.codeSize = static_cast<uint32_t>(body.code.size());
  image.rmodFunctions.push_back(bodyRecord);
  image.rmodClosures.push_back(
      RmodClosureDefinition{environmentIndex, 1});

  REQUIRE(image.rmodTypes[functionTypeIndex].kind ==
          RmodTypeKind::Function);
  return image;
}

ModuleImage rmodGenericClosureModule() {
  constexpr uint32_t i32Index = 0;
  constexpr uint32_t stringIndex = 1;
  constexpr uint32_t objectIndex = 2;
  constexpr uint32_t environmentIndex = 3;
  constexpr uint32_t i32EnvironmentIndex = 4;
  constexpr uint32_t stringEnvironmentIndex = 5;

  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {
      "", "generic.closure.module", "generated", "ClosureEnvironment",
      "lambda_body"};
  image.rmodTypes = {
      builtIn(RmodBuiltInType::Int32),
      builtIn(RmodBuiltInType::String),
      builtIn(RmodBuiltInType::Object)};
  auto environment = nominal(1, 2, 3);
  environment.genericArity = 2;
  image.rmodTypes.push_back(std::move(environment));

  RmodTypeRecord i32Environment{};
  i32Environment.kind = RmodTypeKind::Constructed;
  i32Environment.definitionTypeIndex = environmentIndex;
  i32Environment.arguments.push_back(RmodClosedTypeUse{
      i32Index, RmodNullability::NonNullable});
  i32Environment.arguments.push_back(RmodClosedTypeUse{
      stringIndex, RmodNullability::NonNullable});
  image.rmodTypes.push_back(std::move(i32Environment));

  RmodTypeRecord stringEnvironment{};
  stringEnvironment.kind = RmodTypeKind::Constructed;
  stringEnvironment.definitionTypeIndex = environmentIndex;
  stringEnvironment.arguments.push_back(RmodClosedTypeUse{
      stringIndex, RmodNullability::NonNullable});
  stringEnvironment.arguments.push_back(RmodClosedTypeUse{
      i32Index, RmodNullability::NonNullable});
  image.rmodTypes.push_back(std::move(stringEnvironment));
  image.rmodI32TypeIndex = i32Index;

  const auto firstTypeParameter = RmodGenericParameterDeclaration{
      RmodGenericParameterOwnerKind::Type, 0};
  const auto secondTypeParameter = RmodGenericParameterDeclaration{
      RmodGenericParameterOwnerKind::Type, 1};
  const auto firstBodyParameter = RmodGenericParameterDeclaration{
      RmodGenericParameterOwnerKind::Function, 0};
  const auto secondBodyParameter = RmodGenericParameterDeclaration{
      RmodGenericParameterOwnerKind::Function, 1};
  auto bodyParameterReference = [](uint32_t ordinal) {
    RmodTypeReference reference{};
    reference.kind = RmodTypeReferenceKind::GenericParameter;
    reference.genericOwner = RmodGenericParameterOwnerKind::Function;
    reference.genericOrdinal = ordinal;
    reference.nullability = RmodNullability::NonNullable;
    return reference;
  };
  const auto environmentReference = constructedReference(
      environmentIndex,
      {bodyParameterReference(0), bodyParameterReference(1)});

  RmodFunctionIdentity bodyIdentity{};
  bodyIdentity.ownerModuleSid = 1;
  bodyIdentity.namespacePath = {2};
  bodyIdentity.nameSid = 4;
  bodyIdentity.declaredGenericArity = 2;

  RmodTemplateBody body{};
  body.identity = bodyIdentity;
  body.genericParameters = {firstBodyParameter, secondBodyParameter};
  body.signature.parameters.push_back(RmodContractParameter{
      environmentReference,
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  body.signature.parameters.push_back(RmodContractParameter{
      bodyParameterReference(0),
      RmodPassStyle::Value,
      RmodMutability::Immutable});
  body.signature.returnType = bodyParameterReference(0);
  body.body.frame.registerCount = 1;
  body.body.frame.localCount = 2;
  body.body.frame.argumentCount = 2;
  body.body.frame.registers.push_back(RmodTemplateValueSlotDescriptor{
      RmodCompilerValueKind::Handle,
      bodyParameterReference(0),
      RmodValueSlotRole::GenericAbi});
  body.body.frame.locals.push_back(RmodTemplateValueSlotDescriptor{
      RmodCompilerValueKind::Reference,
      environmentReference,
      RmodValueSlotRole::Ordinary});
  body.body.frame.locals.push_back(RmodTemplateValueSlotDescriptor{
      RmodCompilerValueKind::Handle,
      bodyParameterReference(0),
      RmodValueSlotRole::GenericAbi});
  body.body.frame.localStorage.resize(2);
  BytecodeBuilder bodyCode;
  bodyCode.emitLdLocal(0, 1);
  bodyCode.emitRet(0);
  body.body.code = bodyCode.takeCode();
  image.rmodTemplates.push_back(std::move(body));

  RmodInstantiationRequest bodyRequest{};
  bodyRequest.callableTarget = bodyIdentity;
  bodyRequest.typeArguments = {
      typeParameterReference(0), typeParameterReference(1)};
  image.rmodInstantiations.push_back(std::move(bodyRequest));

  RmodTypeTemplateDefinition environmentTemplate{};
  environmentTemplate.kind = RmodTypeTemplateKind::Class;
  environmentTemplate.identityTypeIndex = environmentIndex;
  environmentTemplate.genericParameters = {
      firstTypeParameter, secondTypeParameter};
  environmentTemplate.baseType = closedReference(objectIndex);
  environmentTemplate.layout.headerSize = 4;
  environmentTemplate.layout.minimumAlignment = 4;
  environmentTemplate.closureBody = RmodCallableBindingRecipe{
      RmodCallableBindingKind::Template, {}, 0};
  image.rmodTypeTemplates.push_back(std::move(environmentTemplate));

  RmodInstantiationRequest i32Request{};
  i32Request.targetKind = RmodInstantiationTargetKind::Type;
  i32Request.typeTargetIndex = environmentIndex;
  i32Request.typeArguments = {
      closedReference(i32Index), closedReference(stringIndex)};
  image.rmodInstantiations.push_back(i32Request);

  RmodInstantiationRequest stringRequest{};
  stringRequest.targetKind = RmodInstantiationTargetKind::Type;
  stringRequest.typeTargetIndex = environmentIndex;
  stringRequest.typeArguments = {
      closedReference(stringIndex), closedReference(i32Index)};
  image.rmodInstantiations.push_back(std::move(stringRequest));
  image.rmodInstantiations.push_back(std::move(i32Request));
  image.rmodInstantiationRoots = {1, 2, 3};

  REQUIRE(image.rmodTypes[i32EnvironmentIndex].kind ==
          RmodTypeKind::Constructed);
  REQUIRE(image.rmodTypes[stringEnvironmentIndex].kind ==
          RmodTypeKind::Constructed);
  return image;
}

ModuleImage rmodCallableRootWithGeneratedClosureModule() {
  constexpr uint32_t i32Index = 0;
  constexpr uint32_t environmentIndex = 3;
  constexpr uint32_t i32EnvironmentIndex = 4;
  constexpr uint32_t runtimeTypeIdIndex = 6;

  auto image = rmodGenericClosureModule();
  image.stringPool.push_back("outer");
  image.rmodTypes.push_back(
      builtIn(RmodBuiltInType::RuntimeTypeId));

  auto bodyParameterReference = [](uint32_t ordinal) {
    RmodTypeReference reference{};
    reference.kind = RmodTypeReferenceKind::GenericParameter;
    reference.genericOwner = RmodGenericParameterOwnerKind::Function;
    reference.genericOrdinal = ordinal;
    reference.nullability = RmodNullability::NonNullable;
    return reference;
  };

  RmodTemplateBody outer{};
  outer.identity.ownerModuleSid = 1;
  outer.identity.namespacePath = {2};
  outer.identity.nameSid = 5;
  outer.identity.declaredGenericArity = 2;
  outer.genericParameters = {
      RmodGenericParameterDeclaration{
          RmodGenericParameterOwnerKind::Function, 0},
      RmodGenericParameterDeclaration{
          RmodGenericParameterOwnerKind::Function, 1}};
  outer.signature.returnType = closedReference(i32Index);
  outer.body.frame.registerCount = 3;
  outer.body.frame.registers.push_back(
      RmodTemplateValueSlotDescriptor{
          RmodCompilerValueKind::TypeWitness,
          closedReference(runtimeTypeIdIndex),
          RmodValueSlotRole::Ordinary});
  outer.body.frame.registers.push_back(
      RmodTemplateValueSlotDescriptor{
          RmodCompilerValueKind::TypeWitness,
          closedReference(runtimeTypeIdIndex),
          RmodValueSlotRole::Ordinary});
  outer.body.frame.registers.push_back(
      RmodTemplateValueSlotDescriptor{
          RmodCompilerValueKind::I32,
          closedReference(i32Index),
          RmodValueSlotRole::Ordinary});

  BytecodeBuilder outerCode;
  outerCode.emitConstTid(0, std::numeric_limits<uint32_t>::max());
  const auto symbolicPatchOffset =
      static_cast<uint32_t>(outerCode.code().size());
  outerCode.emitConstTid(1, std::numeric_limits<uint32_t>::max());
  outerCode.emitI32Const(2, 42);
  outerCode.emitRet(2);
  outer.body.code = outerCode.takeCode();

  RmodBodyPatchSite environmentPatch{};
  environmentPatch.kind = RmodBodyPatchKind::ConstTid;
  environmentPatch.destination = RmodOperandLocation{0, 1};
  environmentPatch.type = closedReference(i32EnvironmentIndex);
  outer.body.patches.push_back(std::move(environmentPatch));

  RmodBodyPatchSite symbolicEnvironmentPatch{};
  symbolicEnvironmentPatch.kind = RmodBodyPatchKind::ConstTid;
  symbolicEnvironmentPatch.destination =
      RmodOperandLocation{symbolicPatchOffset, 1};
  symbolicEnvironmentPatch.type = constructedReference(
      environmentIndex,
      {bodyParameterReference(0), bodyParameterReference(1)});
  outer.body.patches.push_back(std::move(symbolicEnvironmentPatch));
  image.rmodTemplates.push_back(std::move(outer));

  RmodInstantiationRequest outerRequest{};
  outerRequest.targetKind = RmodInstantiationTargetKind::Callable;
  outerRequest.callableTarget = image.rmodTemplates.back().identity;
  outerRequest.typeArguments = {
      closedReference(i32Index), closedReference(1)};
  image.rmodInstantiations.push_back(std::move(outerRequest));
  image.rmodInstantiationRoots = {4};
  return image;
}

} // namespace

// spec: VM-NATIVE-001(1), VM-NATIVE-001(5), CONTRACT-NATIVES-002(3)
TEST_CASE("conflicting native signatures are refused in either module order") {
  // Arity, result, records, identical scalar/record, argument, nullable, nested, identical nested.
  for (int scenario : {0, 1, 2, 3, 4, 5, 6, 7, 8}) {
    CAPTURE(scenario);
    for (bool hostSlots : {false, true}) {
      CAPTURE(hostSlots);
      for (bool reversed : {false, true}) {
        CAPTURE(reversed);
        std::vector<ModuleImage> images;
        for (uint16_t arity : {uint16_t{1}, uint16_t{2}}) {
          BytecodeBuilder code;
          code.emitI32Const(1, 11);
          if (arity == 2) code.emitI32Const(2, 22);
          code.emitUnary(Op::CALL_NATIVE, 0, scenario == 0 ? arity : 1);
          code.emitRet(0);
          auto image = test::buildModule({test::buildFunction("call_native", arity + 1, 0, code)}, 0);
          image.stringPool[0] = arity == 1 ? "one" : "two";
          image.rmodTypes = {builtIn(RmodBuiltInType::Void),
                             builtIn(RmodBuiltInType::Int32),
                             builtIn(RmodBuiltInType::Boolean)};
          RmodImport import;
          import.kind = RmodImportKind::Native;
          import.native.library = "witness";
          import.native.interfaceName = "Host";
          import.native.symbol = "same";
          import.native.isStatic = true;
          if (scenario == 2 || scenario == 4) {
            image.stringPool.push_back("Records");
            image.stringPool.push_back(arity == 1 || scenario == 4 ? "First" : "Second");
            const auto strings = static_cast<uint32_t>(image.stringPool.size());
            image.rmodTypes.push_back(nominal(0, strings - 2, strings - 1));
            image.rmodNativeTypes.push_back({3, {{"value", closedReference(1)}}});
            RmodModuleTypeLayout layout{};
            layout.typeIndex = 3;
            layout.kind = RmodModuleLayoutKind::HeapObject;
            layout.isRecord = true;
            layout.headerSize = 4;
            layout.size = 8;
            layout.alignment = 4;
            layout.fields = {RmodModuleFieldLayout{4, 4, 4, false, false, 1}};
            image.rmodTypeLayouts.push_back(layout);
          }
          import.signature.returnType = closedReference(scenario == 1 && arity == 2 ? 1 : 0);
          import.signature.parameters.resize(scenario == 0 ? arity : 1);
          for (auto& parameter : import.signature.parameters) {
            parameter.type = closedReference(scenario == 2 || scenario == 4 ? 3 :
                scenario == 5 && arity == 2 ? 2 : 1);
            if (scenario == 6 && arity == 2)
              parameter.type.closedType.nullability = RmodNullability::Nullable;
            if (scenario == 7 || scenario == 8) {
              parameter.type.kind = RmodTypeReferenceKind::Array;
              parameter.type.components = {closedReference(scenario == 7 && arity == 2 ? 2 : 1)};
            }
          }
          image.rmodImports.push_back(import);
          std::string error;
          REQUIRE_MESSAGE(verify(image, &error), error);
          images.push_back(std::move(image));
        }
        if (reversed) std::reverse(images.begin(), images.end());
        LoadedProgram program;
        std::string error;
        const bool loaded = test::loadPinnedFixtures(images, program, &error);
        REQUIRE_MESSAGE(loaded, error);
        auto registrations = std::make_shared<NativeRegistrations>();
        NativeDirectory implementations;
        NativeLibraryDef library;
        library.name = "witness";
        NativeInterfaceDef interface;
        interface.name = "Host";
        NativeMethodDef method;
        method.symbol = "same";
        if (hostSlots) method.slots = scenario == 2 || scenario == 4 ? "v:o" :
                                      scenario == 7 || scenario == 8 ? "v:a" : "v:i";
        method.fn = [](void*, rill_native_call) { return 0; };
        interface.methods.push_back(method);
        library.interfaces.push_back(interface);
        registrations->libraries.push_back(library);
        if (scenario == 3 || scenario == 4 || scenario == 8) {
          REQUIRE_MESSAGE(bindNatives(program, registrations, implementations, nullptr, &error), error);
          CHECK(program.natives->bindings.size() == 1);
          if (scenario == 4) {
            const auto witness = program.natives->bindings[0].parameterTypes[0];
            CHECK(program.natives->types[witness].kind == NativeTypeKind::Record);
          }
          CHECK(program.natives->byImport[0][0].binding == program.natives->byImport[1][0].binding);
        } else {
          CHECK_FALSE(bindNatives(program, registrations, implementations, nullptr, &error));
          CHECK(error.find("NativeSignatureMismatch") != std::string::npos);
          CHECK(error.find("same") != std::string::npos);
          CHECK(error.find("versus") != std::string::npos);
          if (scenario == 2) {
            CHECK(error.find("First") != std::string::npos);
            CHECK(error.find("Second") != std::string::npos);
          }
        }
      }
    }
  }
}

// spec: VM-LOAD-009(4)
TEST_CASE("tokens from distinct defining modules occupy one sequential global table") {
  std::vector<ModuleImage> images(2);
  for (uint32_t index = 0; index < images.size(); ++index) {
    images[index].moduleNameSid = 0;
    images[index].stringPool = {index == 0 ? "first" : "second", "same-local-name"};
    images[index].tokens = {{1, 1, 999}, {1, 2, 999}};
  }
  LoadedProgram program;
  std::string error;
  REQUIRE_MESSAGE(test::loadPinnedFixtures(images, program, &error), error);
  REQUIRE(program.tokens.size() == 4);
  CHECK(program.tokenDefModules == std::vector<uint16_t>{0, 0, 1, 1});
  for (uint32_t index = 0; index < 4; ++index) {
    CHECK(program.tokens[index].globalIndex == index);
    CHECK(images[index / 2].tokens[index % 2].globalIndex == index);
    CHECK(program.tokens[index].serviceTypeId == index % 2 + 1);
  }
}

// spec: VM-LOAD-009(4), RMOD-SECTIONS-010(3)
TEST_CASE("a token relocation binds its exact pinned export alongside local token zero") {
  std::vector<ModuleImage> images(2);
  auto& consumer = images[0];
  auto& provider = images[1];
  consumer.stringPool = {"Consumer", "Provider", "Public", "Local", "read"};
  provider.stringPool = {"Provider", "Public"};
  consumer.stringPool.insert(consumer.stringPool.end(), {"Api", "I", "LocalInterface"});
  provider.stringPool.insert(provider.stringPool.end(), {"Api", "I"});
  consumer.rmodTypes = {builtIn(RmodBuiltInType::Int32), nominal(1, 5, 6), nominal(0, 5, 7)};
  provider.rmodTypes = {nominal(0, 2, 3)};
  consumer.rmodTypes.push_back(builtIn(RmodBuiltInType::String));
  RmodTypeRecord strings{};
  strings.kind = RmodTypeKind::Array;
  strings.element = {3, RmodNullability::NonNullable};
  consumer.rmodTypes.push_back(strings);
  RmodExportedType interfaceExport{};
  interfaceExport.identity = namespaceTypeIdentity(0, 2, 3, 0);
  interfaceExport.nominalTypeIndex = 0;
  interfaceExport.kind = RmodExportedTypeKind::Interface;
  provider.rmodExportedTypes.push_back(interfaceExport);
  auto token = [](uint32_t moduleSid, uint32_t nameSid) {
    RmodSymbolIdentity identity{};
    identity.ownerModuleSid = moduleSid;
    identity.nameSid = nameSid;
    identity.declarationKind = RmodSymbolDeclarationKind::Token;
    return identity;
  };
  const RmodClosedTypeUse consumerService{1, RmodNullability::NonNullable};
  const RmodClosedTypeUse providerService{0, RmodNullability::NonNullable};
  consumer.rmodTokens = {{token(0, 3), {2, RmodNullability::NonNullable}, RmodTokenKind::Provision}};
  provider.rmodTokens = {{token(0, 1), providerService, RmodTokenKind::Provision}};
  provider.rmodExportedTokens = {{token(0, 1), 0, providerService}};
  RmodImport imported{};
  imported.kind = RmodImportKind::Token;
  imported.target = token(1, 2);
  imported.expectedServiceType = consumerService;
  imported.expectedTokenKind = RmodTokenKind::Provision;
  consumer.rmodImports.push_back(imported);

  RmodImport interfaceImport{};
  interfaceImport.kind = RmodImportKind::Type;
  interfaceImport.target = namespaceTypeIdentity(1, 5, 6, 0);
  interfaceImport.expectedTypeIndex = 1;
  consumer.rmodImports.push_back(interfaceImport);
  stampTypeImportFingerprint(consumer, 1, provider, 0);

  BytecodeBuilder code;
  code.emitProviders(0, 0);
  const auto importedPc = static_cast<uint32_t>(code.code().size());
  code.emitProviders(1, 0);
  code.emitRet(1);
  VmFunction function;
  function.name = "read";
  function.regCount = 2;
  function.regTypes = {VmValueType::Array, VmValueType::Array};
  function.code = code.takeCode();
  consumer.functions.push_back(function);
  RmodFunctionRecord record{};
  record.identity.nameSid = 4;
  record.frame.registers.resize(2);
  for (auto& slot : record.frame.registers) {
    slot.kind = RmodCompilerValueKind::Reference;
    slot.semanticType = {4, RmodNullability::NonNullable};
  }
  record.signature.returnType = {4, RmodNullability::NonNullable};
  record.body.codeSize = static_cast<uint32_t>(function.code.size());
  RmodBodyRelocationSite relocation{};
  relocation.destination = {importedPc, 1};
  relocation.token = imported.target;
  record.body.relocations.push_back(relocation);
  consumer.rmodFunctions.push_back(record);

  std::string refusal;
  SUBCASE("resolve local and imported sites independently") {}
  SUBCASE("an import requires the token export") {
    provider.rmodExportedTokens.clear();
    refusal = "token import has no exported provider";
  }
  SUBCASE("the expected service must match") {
    consumer.rmodImports[0].expectedServiceType.typeIndex = 0;
    refusal = "token import service type mismatch";
  }
  SUBCASE("the expected token kind must match, naming the importer") {
    consumer.origin = "consumer.bundle";
    consumer.rmodImports[0].expectedTokenKind = RmodTokenKind::SymbolDeclaration;
    refusal = "token import kind mismatch in importing module 'Consumer' [file 'consumer.bundle']";
  }
  SUBCASE("a provision token import cannot supply a runtime constant") {
    consumer.functions[0].code[importedPc] = 39;
    refusal = "opcode 39";
  }
  SUBCASE("a token site must name its import") {
    consumer.rmodImports.erase(consumer.rmodImports.begin());
    refusal = "token relocation has no matching token import";
  }
  SUBCASE("two relocations cannot bind the same operand") {
    consumer.rmodFunctions[0].body.relocations.push_back(relocation);
    refusal = "duplicate token relocation site";
  }
  SUBCASE("a token relocation must point to an instruction boundary") {
    consumer.rmodFunctions[0].body.relocations[0].destination.instructionOffset++;
    refusal = "token relocation is not at an instruction boundary";
  }
  LoadedProgram program;
  std::string error;
  if (refusal.empty()) {
    REQUIRE_MESSAGE(test::loadPinnedFixtures(images, program, &error), error);
    CHECK(consumer.tokens.size() == 1);
    CHECK_FALSE(consumer.functions[0].importedTokenAt(0).has_value());
    CHECK(consumer.functions[0].importedTokenAt(importedPc) == provider.tokens[0].globalIndex);
  } else {
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK_MESSAGE(error.find(refusal) != std::string::npos, error);
  }
}

// spec: VM-LOAD-009(3)
TEST_CASE("capability interface template instances are untraced scalar authority values") {
  auto image = rmodInterfaceTemplateModule();
  RmodExportedType exported;
  exported.identity = namespaceTypeIdentity(1, 2, 4, 1);
  exported.nominalTypeIndex = 2;
  exported.bodyIsTemplate = true;
  exported.bodyIndex = 1;
  exported.kind = RmodExportedTypeKind::Interface;
  exported.intrinsicRole = RmodIntrinsicTypeRole::Capability;
  image.rmodExportedTypes.push_back(exported);
  std::vector<ModuleImage> images{std::move(image)};
  LoadedProgram program;
  std::string error;
  REQUIRE_MESSAGE(test::loadPinnedFixtures(images, program, &error), error);
  const auto definition = program.modules[0].rmodTypeRuntimeIds[2];
  const auto instance = program.modules[0].rmodInstantiationTypeRuntimeIds[0];
  REQUIRE(definition != instance);
  for (const auto id : {definition, instance}) {
    CHECK(runtimeTypeKind(program, id) == RuntimeTypeKind::Value);
    REQUIRE(id < program.typeIsCapability.size());
    CHECK(program.typeIsCapability[id] != 0);
    REQUIRE(id < program.typeIsRef.size());
    CHECK(program.typeIsRef[id] == 0);
  }
}

// spec: VM-LOAD-006(1)
TEST_CASE("ordinary import resolves only a concrete nongeneric exported callable") {
  for (int invalid = 0; invalid < 3; ++invalid) {
    auto images = rmodOrdinaryImportCall();
    auto& exported = images[1].rmodExportedCallables[0];
    if (invalid == 1) exported.bodyIsTemplate = true;
    if (invalid == 2) exported.genericParameters.push_back(
        RmodGenericParameterDeclaration{RmodGenericParameterOwnerKind::Function, 0});
    LoadedProgram program;
    std::string error;
    const auto loaded = test::loadPinnedFixtures(images, program, &error);
    INFO(error);
    CHECK(loaded == (invalid == 0));
    if (invalid == 0) {
      const auto result = exec(program, FuncRef{0, 0});
      CHECK_FALSE(result.trapped);
      CHECK(result.value == 42);
    } else CHECK_FALSE(error.empty());
  }
}

// spec: RMOD-SECTIONS-006(2), VM-GEN-008(4)
TEST_CASE("a following class field starts after the generic field's synthesized scalar high slot") {
  for (uint32_t argument : {0u, 2u}) {
    auto image = rmodClassTemplateModule();
    const auto name = static_cast<uint32_t>(image.stringPool.size());
    image.stringPool.push_back("afterGeneric");
    image.rmodTypeTemplates[1].layout.fields.push_back(RmodTypeTemplateField{
        3, name, closedReference(0), RmodCompilerValueKind::I32, true});
    image.rmodInstantiations[1].typeArguments = {closedReference(argument)};
    image.rmodInstantiationRoots = {1};
    std::vector<ModuleImage> images{std::move(image)};
    LoadedProgram program;
    std::string error;
    REQUIRE_MESSAGE(test::loadPinnedFixtures(images, program, &error), error);
    const auto id = program.modules[0].rmodInstantiationTypeRuntimeIds[1];
    const auto& layout = program.classLayouts[id];
    CHECK(layout.fieldCount == 5);
    CHECK(layout.fieldIsRef == std::vector<uint8_t>{0, 0, 1, 0, 0});
    const auto& fields = program.runtimeClasses[id].fields;
    REQUIRE(fields.size() == 4);
    CHECK(fields[2].offset == 12);
    CHECK(fields[3].offset == 20);
  }
}

// spec: VM-LAYOUT-004(2)
TEST_CASE("a stamped derived class must preserve its closed base header slot count") {
  for (bool mismatch : {false, true}) {
    auto image = rmodClassTemplateModule();
    const auto name = static_cast<uint32_t>(image.stringPool.size());
    image.stringPool.push_back("Base");
    const auto base = static_cast<uint32_t>(image.rmodTypes.size());
    image.rmodTypes.push_back(nominal(1, 2, name));
    RmodExportedType exported;
    exported.identity = namespaceTypeIdentity(1, 2, name, 0);
    exported.nominalTypeIndex = base;
    exported.bodyIndex = base;
    exported.kind = RmodExportedTypeKind::Class;
    image.rmodExportedTypes.push_back(exported);
    RmodModuleTypeLayout baseLayout;
    baseLayout.typeIndex = base;
    baseLayout.kind = RmodModuleLayoutKind::HeapObject;
    baseLayout.headerSize = mismatch ? 8 : 4;
    baseLayout.size = baseLayout.headerSize;
    baseLayout.alignment = 4;
    image.rmodTypeLayouts.push_back(baseLayout);
    image.rmodTypeTemplates[1].baseType = closedReference(base);
    std::vector<ModuleImage> images{std::move(image)};
    LoadedProgram program;
    std::string error;
    CHECK(test::loadPinnedFixtures(images, program, &error) == !mismatch);
    INFO(error);
    if (mismatch) CHECK(error.find("base layout") != std::string::npos);
  }
}

// spec: VM-LOAD-009(5)
TEST_CASE("multiple module contributions to a unified class dispatch must agree in either load order") {
  for (bool reverse : {false, true}) {
    for (bool conflict : {false, true}) {
      auto images = rmodClosedInterfaceDispatchImport();
      // A base-class contribution cannot import its own virtual implementation:
      // imported vtable entries denote inherited slots. Use an empty base table
      // as the agreeing contribution and add a slot only in the conflicting case.
      images[0].rmodDispatchTables.clear();
      auto contribution = images[1].rmodDispatchTables[0];
      contribution.classTypeIndex = 1;
      contribution.vtable.clear();
      contribution.vtableSignatures.clear();
      if (!conflict) {
        images[1].rmodDispatchTables[0].vtable.clear();
        images[1].rmodDispatchTables[0].vtableSignatures.clear();
      }
      images[0].rmodDispatchTables.push_back(contribution);
      stampTypeImportFingerprint(images[0], 1, images[1], 0);
      if (reverse) std::reverse(images.begin(), images.end());
      LoadedProgram program;
      std::string error;
      const auto valid = test::loadPinnedFixtures(images, program, &error);
      INFO(error);
      CHECK(valid == !conflict);
      if (conflict) CHECK_FALSE(error.empty());
    }
  }
}

// spec: VM-GEN-007(2)
TEST_CASE("nested composed type recipes deduplicate against the identical closed structural type") {
  auto image = rmodTemplateCallModule();
  RmodTypeRecord inner;
  inner.kind = RmodTypeKind::Array;
  inner.element = {0, RmodNullability::NonNullable};
  image.rmodTypes.push_back(inner);
  RmodTypeRecord outer = inner;
  outer.element.typeIndex = 1;
  image.rmodTypes.push_back(outer);
  RmodTypeReference innerRecipe;
  innerRecipe.kind = RmodTypeReferenceKind::Array;
  innerRecipe.nullability = RmodNullability::NonNullable;
  innerRecipe.components = {closedReference(0)};
  RmodTypeReference outerRecipe = innerRecipe;
  outerRecipe.components = {innerRecipe};
  image.rmodInstantiations[0].typeArguments = {outerRecipe};
  auto second = image.rmodInstantiations[0];
  second.typeArguments = {closedReference(2)};
  image.rmodInstantiations.push_back(second);
  image.rmodInstantiationRoots = {0, 1};
  std::vector<ModuleImage> images{std::move(image)};
  LoadedProgram program;
  std::string error;
  REQUIRE_MESSAGE(test::loadPinnedFixtures(images, program, &error), error);
  CHECK(images[0].functions.size() == 2); // main + one shared identity<Array<Array<i32>>>.
  const auto innerId = program.modules[0].rmodTypeRuntimeIds[1];
  const auto outerId = program.modules[0].rmodTypeRuntimeIds[2];
  CHECK(program.runtimeTypes[outerId].elementTypeId == innerId);
  CHECK(program.runtimeTypes[innerId].elementTypeId == program.i32TypeId);
  CHECK(std::count(program.runtimeTypeKinds.begin(), program.runtimeTypeKinds.end(), RuntimeTypeKind::Array) == 2);
}

// spec: VM-GEN-008(3)
TEST_CASE("a template transport register cannot substitute its raw Handle identity with a type parameter") {
  for (bool transport : {false, true}) {
    auto image = rmodTemplateCallModule();
    if (transport) image.rmodTemplates[0].body.frame.registers[0].role = RmodValueSlotRole::Transport;
    std::vector<ModuleImage> images{std::move(image)};
    LoadedProgram program;
    std::string error;
    const auto valid = test::loadPinnedFixtures(images, program, &error);
    INFO(error);
    CHECK(valid == !transport);
    if (transport) CHECK(error.find("Transport") != std::string::npos);
  }
}

TEST_CASE("Module loader - empty module list rejected") {
  std::vector<std::vector<uint8_t>> emptyList;
  ModuleLoadResult result;
  REQUIRE_FALSE(loadModules(emptyList, result));
  CHECK_FALSE(result.success);
  CHECK(result.error == "No module files provided");
}

// spec: VM-LOAD-001(2)
TEST_CASE("Module loader - corrupted module rejected") {
  // Invalid data
  std::vector<uint8_t> corruptedData = {0xDE, 0xAD, 0xBE, 0xEF};
  
  ModuleLoadResult result;
  REQUIRE_FALSE(loadSingleModule(corruptedData, result));
  CHECK_FALSE(result.success);
  CHECK_FALSE(result.error.empty());
  CHECK(result.error.find("deserialize") != std::string::npos);
}

// spec: VM-LOAD-003(2)
TEST_CASE("Module loader - two modules declaring one identity are rejected") {
  auto named = [](const char* identity) {
    ModuleImage image;
    image.stringPool = {identity};
    image.moduleNameSid = 0;
    return image;
  };

  SUBCASE("distinct identities link") {
    std::vector<ModuleImage> images{named("alpha"), named("beta")};
    LoadedProgram program;
    std::string error;
    INFO(error);
    CHECK(test::loadPinnedFixtures(images, program, &error));
  }

  SUBCASE("a repeated identity does not") {
    std::vector<ModuleImage> images{named("alpha"), named("alpha")};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: duplicate module name: alpha");
  }
}

// spec: VM-LOAD-004(1), VM-LOAD-004(2), VM-LOAD-004(3)
TEST_CASE("Module loader - one ordinary-function key across two modules is rejected") {
  // Two separately-identified modules, each declaring one ordinary function.
  // The symbol key is owner plus name plus declaration kind plus generic
  // arity, and the owner is compared by string content, so these two functions
  // claim the same owning namespace even though each module spells it into its
  // own string pool.
  auto declaring = [](const char* moduleIdentity, uint32_t genericArity) {
    ModuleImage image;
    image.stringPool = {moduleIdentity, "shared.owner", "ns", "run"};
    image.moduleNameSid = 0;

    BytecodeBuilder code;
    code.emitI32Const(0, 0);
    code.emitRet(0);
    VmFunction function;
    function.name = "run";
    function.regCount = 1;
    function.regTypes = {VmValueType::I32};
    function.code = code.takeCode();
    image.functions.push_back(std::move(function));

    RmodFunctionRecord record{};
    record.identity.ownerKind = RmodFunctionOwnerKind::Namespace;
    record.identity.ownerModuleSid = 1;
    record.identity.namespacePath = {2};
    record.identity.nameSid = 3;
    record.identity.declarationKind = RmodSymbolDeclarationKind::FreeFunction;
    record.identity.declaredGenericArity = genericArity;
    image.rmodFunctions.push_back(std::move(record));
    return image;
  };

  SUBCASE("keys differing in one part link together") {
    std::vector<ModuleImage> images{declaring("first", 0), declaring("second", 1)};
    LoadedProgram program;
    std::string error;
    INFO(error);
    CHECK(test::loadPinnedFixtures(images, program, &error));
  }

  SUBCASE("one key declared twice across the set fails the load") {
    std::vector<ModuleImage> images{declaring("first", 0), declaring("second", 0)};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: duplicate ordinary function identity");
  }
}

// spec: VM-LOAD-005(1), VM-LOAD-005(2)
TEST_CASE("Module loader - type slots are structural and load-order independent") {
  auto load = [](bool reverse) {
    std::vector<ModuleImage> images;
    if (reverse) {
      images.push_back(rmodTypeModule(true, false));
      images.push_back(rmodTypeModule(false, true));
    } else {
      images.push_back(rmodTypeModule(false, true));
      images.push_back(rmodTypeModule(true, false));
    }
    const auto ownerIndex = reverse ? 1u : 0u;
    const auto referenceIndex = reverse ? 0u : 1u;
    stampTypeImportFingerprint(
        images[referenceIndex], 0, images[ownerIndex], 0);
    LoadedProgram program;
    std::string error;
    INFO(error);
    REQUIRE(test::loadPinnedFixtures(images, program, &error));
    return std::pair{std::move(images), std::move(program)};
  };

  auto [forwardImages, forward] = load(false);
  auto [reverseImages, reverse] = load(true);
  const auto forwardOwner = 0u;
  const auto forwardReference = 1u;
  const auto reverseReference = 0u;
  const auto reverseOwner = 1u;

  const auto forwardArray =
      forward.modules[forwardOwner].rmodTypeRuntimeIds[3];
  CHECK(forwardArray ==
        forward.modules[forwardReference].rmodTypeRuntimeIds[3]);
  CHECK(forwardArray ==
        reverse.modules[reverseOwner].rmodTypeRuntimeIds[3]);
  CHECK(forwardArray ==
        reverse.modules[reverseReference].rmodTypeRuntimeIds[3]);
  REQUIRE(runtimeTypeDescriptor(forward, forwardArray) != nullptr);
  CHECK(runtimeTypeDescriptor(forward, forwardArray)->kind ==
        RuntimeTypeKind::Array);
  CHECK(runtimeTypeDescriptor(forward, forwardArray)->elementTypeId ==
        forward.i32TypeId);

  CHECK(constTidImmediate(forwardImages[forwardOwner].functions[0]) ==
        forwardArray);
  CHECK(constTidImmediate(forwardImages[forwardReference].functions[0]) ==
        forwardArray);
  CHECK(constTidImmediate(reverseImages[reverseOwner].functions[0]) ==
        forwardArray);
  CHECK(constTidImmediate(reverseImages[reverseReference].functions[0]) ==
        forwardArray);

  const auto forwardNode =
      forward.modules[forwardOwner].rmodTypeRuntimeIds[2];
  const auto reverseNode =
      reverse.modules[reverseOwner].rmodTypeRuntimeIds[2];
  CHECK(forwardNode == reverseNode);
  REQUIRE(forwardNode < forward.classLayouts.size());
  CHECK(forward.classLayouts[forwardNode].isValid);
  CHECK(runtimeTypeKind(forward, forwardNode) == RuntimeTypeKind::Class);

  const auto forwardValue =
      forward.modules[forwardOwner].rmodTypeRuntimeIds[4];
  const auto reverseValue =
      reverse.modules[reverseOwner].rmodTypeRuntimeIds[4];
  CHECK(forwardValue == reverseValue);
  CHECK(runtimeTypeKind(forward, forwardValue) == RuntimeTypeKind::Value);
  REQUIRE(forwardValue < forward.valueLayouts.size());
  CHECK(forward.valueLayouts[forwardValue].isValid);
  CHECK(forward.valueLayouts[forwardValue].size == 8);
  CHECK(forward.valueLayouts[forwardValue].referenceOffsets ==
        std::vector<uint32_t>{4});
}

// spec: VM-LOAD-008(2)
TEST_CASE("Module loader - exported fingerprints cover closed layout and dispatch evidence") {
  SUBCASE("stale bytes cannot bless a changed layout") {
    auto provider = rmodTypeModule(false, true);
    auto consumer = rmodTypeModule(true, false);
    stampTypeImportFingerprint(consumer, 0, provider, 0);
    provider.rmodTypeLayouts[0].size += 4;

    std::vector<ModuleImage> images;
    images.push_back(std::move(consumer));
    images.push_back(std::move(provider));
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: exported type fingerprint does not match its "
          "rebuilt contract");
  }

  SUBCASE("stale bytes cannot bless a changed dispatch table") {
    auto provider = rmodTypeModule(false, true);
    auto consumer = rmodTypeModule(true, false);
    stampTypeImportFingerprint(consumer, 0, provider, 0);
    RmodModuleClassDispatch dispatch{};
    dispatch.classTypeIndex = 2;
    dispatch.vtable.push_back(RmodDispatchTarget{
        RmodDispatchTargetKind::Local, 0});
    provider.rmodDispatchTables.push_back(std::move(dispatch));

    std::vector<ModuleImage> images;
    images.push_back(std::move(consumer));
    images.push_back(std::move(provider));
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: exported type fingerprint does not match its "
          "rebuilt contract");
  }
}

// spec: VM-GEN-001(2), VM-GEN-007(1)
TEST_CASE("Module loader - Interface type roots stamp closed metadata") {
  std::vector<ModuleImage> images;
  images.push_back(rmodInterfaceTemplateModule());
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(test::loadPinnedFixtures(images, program, &error));

  const auto& requests =
      program.modules[0].rmodInstantiationTypeRuntimeIds;
  REQUIRE(requests.size() == 2);
  REQUIRE(requests[0] != 0);
  CHECK(requests[1] == requests[0]);
  const auto awaitableType = requests[0];
  CHECK(runtimeTypeKind(program, awaitableType) == RuntimeTypeKind::Interface);
  REQUIRE(awaitableType < program.runtimeInterfaces.size());
  const auto& awaitable = program.runtimeInterfaces[awaitableType];
  REQUIRE(awaitable.isValid);
  REQUIRE(awaitable.baseTypeIds.size() == 1);
  const auto markerType = awaitable.baseTypeIds[0];
  CHECK(markerType != awaitableType);
  CHECK(runtimeTypeKind(program, markerType) == RuntimeTypeKind::Interface);
  REQUIRE(markerType < program.runtimeInterfaces.size());
  REQUIRE(program.runtimeInterfaces[markerType].isValid);
  REQUIRE(program.runtimeInterfaces[markerType].members.size() == 1);
  CHECK(program.runtimeInterfaces[markerType].members[0].returnTypeId ==
        program.i32TypeId);

  REQUIRE(awaitable.members.size() == 2);
  CHECK(awaitable.members[0].slot == 0);
  REQUIRE(awaitable.members[0].parameterTypeIds.size() == 1);
  CHECK(awaitable.members[0].parameterTypeIds[0] == program.i32TypeId);
  CHECK(awaitable.members[0].returnTypeId == program.i32TypeId);
  CHECK(awaitable.members[1].slot == 1);
  CHECK(awaitable.members[1].returnTypeId == awaitableType);
  REQUIRE(awaitableType < program.classLayouts.size());
  CHECK_FALSE(program.classLayouts[awaitableType].isValid);
  REQUIRE(markerType < program.classLayouts.size());
  CHECK_FALSE(program.classLayouts[markerType].isValid);
}

// spec: VM-GEN-001(2), VM-GEN-008(4)
TEST_CASE("Module loader - Class type roots stamp closed runtime state") {
  std::vector<ModuleImage> images;
  images.push_back(rmodClassTemplateModule());
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(test::loadPinnedFixtures(images, program, &error));

  const auto& requests =
      program.modules[0].rmodInstantiationTypeRuntimeIds;
  REQUIRE(requests.size() == 3);
  CHECK(requests[0] == 0);
  REQUIRE(requests[1] != 0);
  CHECK(requests[2] == requests[1]);
  const auto taskType = requests[1];
  CHECK(runtimeTypeKind(program, taskType) == RuntimeTypeKind::Class);

  REQUIRE(taskType < program.runtimeClasses.size());
  const auto& task = program.runtimeClasses[taskType];
  REQUIRE(task.isValid);
  CHECK(runtimeTypeKind(program, task.baseTypeId) == RuntimeTypeKind::Object);
  // value: T holds a whole cell over two slots.
  CHECK(task.size == 20);
  CHECK(task.alignment == 4);
  CHECK(task.referenceOffsets == std::vector<uint32_t>{12});
  REQUIRE(task.fields.size() == 3);
  CHECK(task.fields[0].ordinal == 0);
  CHECK(task.fields[0].typeId == program.i32TypeId);
  CHECK(task.fields[0].storage == RmodCompilerValueKind::I32);
  CHECK(task.fields[0].offset == 4);
  CHECK_FALSE(task.fields[0].isReference);
  CHECK(task.fields[1].ordinal == 1);
  CHECK(task.fields[1].typeId ==
        program.modules[0].rmodTypeRuntimeIds[1]);
  CHECK(task.fields[1].storage == RmodCompilerValueKind::Bool);
  CHECK(task.fields[1].offset == 8);
  CHECK_FALSE(task.fields[1].isReference);
  CHECK(task.fields[2].ordinal == 2);
  CHECK(task.fields[2].typeId == program.i32TypeId);
  CHECK(task.fields[2].storage == RmodCompilerValueKind::Handle);
  CHECK(task.fields[2].offset == 12);
  CHECK(task.fields[2].isReference);

  REQUIRE(taskType < program.classLayouts.size());
  const auto& layout = program.classLayouts[taskType];
  REQUIRE(layout.isValid);
  CHECK(layout.headerSlots == 1);
  CHECK(layout.fieldCount == 4);
  CHECK(layout.fieldIsRef == std::vector<uint8_t>{0, 0, 1, 0});

  REQUIRE(task.interfaceTypeIds.size() == 1);
  const auto awaitableType = task.interfaceTypeIds[0];
  CHECK(runtimeTypeKind(program, awaitableType) == RuntimeTypeKind::Interface);
  REQUIRE(awaitableType < program.runtimeInterfaces.size());
  const auto& awaitable = program.runtimeInterfaces[awaitableType];
  REQUIRE(awaitable.isValid);
  REQUIRE(awaitable.members.size() == 1);
  CHECK(awaitable.members[0].parameterTypeIds ==
        std::vector<uint32_t>{program.i32TypeId});
  CHECK(awaitable.members[0].returnTypeId == program.i32TypeId);

  REQUIRE(images[0].functions.size() == 1);
  const FuncRef poll{0, 0};
  CHECK(task.methods == std::vector<FuncRef>{poll});
  REQUIRE(taskType < program.classVtables.size());
  const auto& dispatch = program.classVtables[taskType];
  CHECK(dispatch.vtable == std::vector<FuncRef>{poll});
  CHECK(dispatch.itableOffsets ==
        std::vector<ItableEntry>{ItableEntry{awaitableType, 0, 1}});
  CHECK(dispatch.itableMethods == std::vector<FuncRef>{poll});
}

// spec: VM-GEN-001(2), VM-FIBER-006(4)
TEST_CASE("Module loader - a generic Class holds a settlement as a capability") {
  std::vector<ModuleImage> images;
  images.push_back(rmodClassTemplateModule());
  auto& image = images[0];
  auto& done = image.rmodTypeTemplates[1].layout.fields[1];
  done.type.closedType.typeIndex =
      static_cast<uint32_t>(image.rmodTypes.size());
  image.rmodTypes.push_back(builtIn(RmodBuiltInType::Settlement));
  LoadedProgram program;
  std::string error;

  SUBCASE("in capability storage") {
    done.storage = RmodCompilerValueKind::Capability;
    REQUIRE_MESSAGE(test::loadPinnedFixtures(images, program, &error), error);
    const auto taskType =
        program.modules[0].rmodInstantiationTypeRuntimeIds[1];
    REQUIRE(taskType < program.classLayouts.size());
    CHECK(program.runtimeClasses[taskType].fields[1].typeId ==
          program.settlementTypeId);
    CHECK(program.classLayouts[taskType].fieldIsCapability ==
          std::vector<uint8_t>{0, 1, 0, 0});
  }

  SUBCASE("and in no other") {
    done.storage = RmodCompilerValueKind::I32;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: value Class field has invalid storage");
  }
}

// spec: VM-GEN-001(2), VM-GEN-002(1), VM-GEN-002(2)
TEST_CASE("Module loader - Class stamping reuses an exact recursive key") {
  std::vector<ModuleImage> images;
  images.push_back(rmodClassTemplateModule());
  auto& recursiveField =
      images[0].rmodTypeTemplates[1].layout.fields[2];
  recursiveField.type = constructedReference(
      4, {typeParameterReference()});
  recursiveField.storage = RmodCompilerValueKind::Reference;

  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(test::loadPinnedFixtures(images, program, &error));
  const auto taskType =
      program.modules[0].rmodInstantiationTypeRuntimeIds[1];
  REQUIRE(taskType < program.runtimeClasses.size());
  const auto& task = program.runtimeClasses[taskType];
  REQUIRE(task.isValid);
  REQUIRE(task.fields.size() == 3);
  CHECK(task.fields[2].typeId == taskType);
  CHECK(task.fields[2].isReference);
  CHECK(task.referenceOffsets == std::vector<uint32_t>{12});
}

// spec: VM-GEN-008(1)
TEST_CASE("Module loader - Class roots reject malformed metadata") {
  SUBCASE("generic fields retain Handle storage") {
    std::vector<ModuleImage> images;
    images.push_back(rmodClassTemplateModule());
    images[0].rmodTypeTemplates[1].layout.fields[2].storage =
        RmodCompilerValueKind::I32;
    images[0].rmodInstantiationRoots = {1};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: generic Class field must use Handle storage");
  }

  SUBCASE("layout headers are slot aligned") {
    std::vector<ModuleImage> images;
    images.push_back(rmodClassTemplateModule());
    images[0].rmodTypeTemplates[1].layout.headerSize = 6;
    images[0].rmodInstantiationRoots = {1};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: Class type-template layout is invalid");
  }

  SUBCASE("binding recipes must target callable requests") {
    std::vector<ModuleImage> images;
    images.push_back(rmodClassTemplateModule());
    images[0].rmodTypeTemplates[1]
        .vtable[0]
        .implementation.instantiationIndex = 1;
    images[0].rmodInstantiationRoots = {1};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: Class binding targets a type template");
    CHECK(images[0].functions.empty());
  }

  SUBCASE("callable bodies must have valid frames") {
    std::vector<ModuleImage> images;
    images.push_back(rmodClassTemplateModule());
    images[0].rmodTemplates[0].body.frame.registers.clear();
    images[0].rmodInstantiationRoots = {1};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: template frame is invalid");
    CHECK(images[0].functions.empty());
  }

  SUBCASE("method metadata matches its callable template body") {
    std::vector<ModuleImage> images;
    images.push_back(rmodClassTemplateModule());
    images[0].rmodTypeTemplates[1].methods[0].signature.returnType =
        closedReference(0);
    images[0].rmodInstantiationRoots = {1};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: Class method metadata does not match its body");
    CHECK(images[0].functions.empty());
  }

  SUBCASE("root arity matches the nominal identity") {
    std::vector<ModuleImage> images;
    images.push_back(rmodClassTemplateModule());
    images[0].rmodInstantiations[1].typeArguments.clear();
    images[0].rmodInstantiationRoots = {1};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: type-template argument count mismatch");
  }

  // Generic bases are admitted (VM-GEN-010); a class
  // that is its own base is a base cycle (generic_base_tests.cpp has more).
  SUBCASE("a class that is its own constructed base is a base cycle") {
    std::vector<ModuleImage> images;
    images.push_back(rmodClassTemplateModule());
    images[0].rmodTypeTemplates[1].baseType = constructedReference(
        4, {typeParameterReference()});
    images[0].rmodInstantiationRoots = {1};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: Class base cycle");
  }
}

// spec: VM-GEN-003(2), VM-CONF-003(2)
TEST_CASE("Module loader - failed Class stamping rolls back type and callable state") {
  std::vector<ModuleImage> images;
  images.push_back(rmodClassTemplateModule());
  images[0].rmodTypeTemplates[1]
      .interfaceDispatch[0]
      .methodsBySlot.clear();
  images[0].rmodInstantiationRoots = {1};

  LoadedProgram program;
  std::string error;
  CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
  CHECK(error == "vm.load: Class interface dispatch is invalid");
  CHECK(images[0].functions.empty());
  CHECK(program.runtimeTypes.size() == 6);
  CHECK(program.runtimeTypeKinds.size() == 6);
  CHECK(program.runtimeInterfaces.size() == 6);
  CHECK(program.runtimeClasses.size() == 6);
  CHECK(std::none_of(
      program.runtimeInterfaces.begin(),
      program.runtimeInterfaces.end(),
      [](const RuntimeInterfaceType& interfaceType) {
        return interfaceType.isValid;
      }));
  CHECK(std::none_of(
      program.runtimeClasses.begin(),
      program.runtimeClasses.end(),
      [](const RuntimeClassTemplateType& classType) {
        return classType.isValid;
      }));
  CHECK(std::none_of(
      program.classVtables.begin(),
      program.classVtables.end(),
      [](const ClassVtables& dispatch) {
        return !dispatch.vtable.empty() || !dispatch.itableOffsets.empty() ||
            !dispatch.itableMethods.empty();
      }));
  REQUIRE(program.modules.size() == 1);
  CHECK(program.modules[0].rmodInstantiationTypeRuntimeIds ==
        std::vector<uint32_t>{0, 0, 0});
}

// spec: VM-GEN-007(1)
TEST_CASE("Module loader - Interface type roots reject malformed open requests") {
  SUBCASE("target must be nominal") {
    std::vector<ModuleImage> images;
    images.push_back(rmodInterfaceTemplateModule());
    images[0].rmodInstantiations[0].typeTargetIndex = 0;
    images[0].rmodInstantiationRoots = {0};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: type-template target is not nominal");
  }

  SUBCASE("root argument must be closed") {
    std::vector<ModuleImage> images;
    images.push_back(rmodInterfaceTemplateModule());
    images[0].rmodInstantiations[0].typeArguments[0] =
        typeParameterReference();
    images[0].rmodInstantiationRoots = {0};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: type root argument is not closed");
  }

  SUBCASE("request arity must match nominal identity") {
    std::vector<ModuleImage> images;
    images.push_back(rmodInterfaceTemplateModule());
    images[0].rmodInstantiations[0].typeArguments.clear();
    images[0].rmodInstantiationRoots = {0};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: type-template argument count mismatch");
  }
}

// spec: VM-GEN-002(1), VM-GEN-003(2), VM-CONF-003(1)
TEST_CASE("Module loader - failed Interface type stamping rolls back provisional slots") {
  std::vector<ModuleImage> images;
  images.push_back(rmodInterfaceTemplateModule());
  images[0].rmodInstantiationRoots = {0};
  images[0].rmodTypeTemplates[1].members[1].signature.returnType =
      typeParameterReference(1);

  LoadedProgram program;
  std::string error;
  CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
  CHECK(error ==
        "vm.load: interface member return recipe is unresolved");
  CHECK(program.runtimeTypes.size() == 4);
  CHECK(program.runtimeTypeKinds.size() == 4);
  CHECK(program.runtimeInterfaces.size() == 4);
  CHECK(std::none_of(
      program.runtimeInterfaces.begin(),
      program.runtimeInterfaces.end(),
      [](const RuntimeInterfaceType& interfaceType) {
        return interfaceType.isValid;
      }));
  REQUIRE(program.modules.size() == 1);
  CHECK(program.modules[0].rmodInstantiationTypeRuntimeIds ==
        std::vector<uint32_t>{0, 0});
}

// spec: VM-GEN-001(2), VM-LOAD-005(2)
TEST_CASE("Module loader - imported Interface type roots link structurally") {
  auto load = [](bool reverse) {
    auto images = rmodCrossModuleInterfaceTypeTemplate();
    if (reverse)
      std::reverse(images.begin(), images.end());
    const auto callerIndex = reverse ? 1u : 0u;
    const auto libraryIndex = reverse ? 0u : 1u;
    LoadedProgram program;
    std::string error;
    INFO(error);
    REQUIRE(test::loadPinnedFixtures(images, program, &error));
    return std::tuple{std::move(program), callerIndex, libraryIndex};
  };

  auto [forward, forwardCaller, forwardLibrary] = load(false);
  auto [reverse, reverseCaller, reverseLibrary] = load(true);

  const auto forwardAwaitable = forward.modules[forwardCaller]
      .rmodInstantiationTypeRuntimeIds[0];
  const auto reverseAwaitable = reverse.modules[reverseCaller]
      .rmodInstantiationTypeRuntimeIds[0];
  REQUIRE(forwardAwaitable != 0);
  CHECK(reverseAwaitable == forwardAwaitable);
  CHECK(forward.modules[forwardCaller].rmodTypeRuntimeIds[2] ==
        forward.modules[forwardLibrary].rmodTypeRuntimeIds[2]);
  CHECK(reverse.modules[reverseCaller].rmodTypeRuntimeIds[2] ==
        reverse.modules[reverseLibrary].rmodTypeRuntimeIds[2]);

  REQUIRE(forwardAwaitable < forward.runtimeInterfaces.size());
  const auto& awaitable = forward.runtimeInterfaces[forwardAwaitable];
  REQUIRE(awaitable.isValid);
  REQUIRE(awaitable.baseTypeIds.size() == 1);
  const auto marker = awaitable.baseTypeIds[0];
  REQUIRE(marker < forward.runtimeInterfaces.size());
  REQUIRE(forward.runtimeInterfaces[marker].isValid);
  REQUIRE(forward.runtimeInterfaces[marker].members.size() == 1);
  CHECK(forward.runtimeInterfaces[marker].members[0].returnTypeId ==
        forward.i32TypeId);
  REQUIRE(awaitable.members.size() == 2);
  CHECK(awaitable.members[0].parameterTypeIds ==
        std::vector<uint32_t>{forward.i32TypeId});
  CHECK(awaitable.members[0].returnTypeId == forward.i32TypeId);
  CHECK(awaitable.members[1].returnTypeId == forwardAwaitable);
}

// spec: VM-GEN-007(1)
TEST_CASE("Module loader - rmod type recipes stamp imported nested templates") {
  auto images = rmodNestedCrossModuleInterfaceTypeTemplate();
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(test::loadPinnedFixtures(images, program, &error));

  const auto consumer =
      program.modules[0].rmodInstantiationTypeRuntimeIds[0];
  REQUIRE(consumer != 0);
  REQUIRE(consumer < program.runtimeInterfaces.size());
  REQUIRE(program.runtimeInterfaces[consumer].isValid);
  REQUIRE(program.runtimeInterfaces[consumer].baseTypeIds.size() == 1);
  const auto awaitable = program.runtimeInterfaces[consumer].baseTypeIds[0];
  REQUIRE(awaitable < program.runtimeInterfaces.size());
  REQUIRE(program.runtimeInterfaces[awaitable].isValid);
  REQUIRE(program.runtimeInterfaces[awaitable].baseTypeIds.size() == 1);
  const auto marker = program.runtimeInterfaces[awaitable].baseTypeIds[0];
  REQUIRE(marker < program.runtimeInterfaces.size());
  REQUIRE(program.runtimeInterfaces[marker].isValid);
  REQUIRE(program.runtimeInterfaces[marker].members.size() == 1);
  CHECK(program.runtimeInterfaces[marker].members[0].returnTypeId ==
        program.i32TypeId);
}

// spec: VM-LOAD-008(2)
TEST_CASE("Module loader - compiler and native type fingerprint normalization agree") {
  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {"", "Test", "Awaitable"};

  RmodTypeRecord awaitable{};
  awaitable.kind = RmodTypeKind::Nominal;
  awaitable.moduleIdentitySid = 1;
  awaitable.nameSid = 2;
  awaitable.genericArity = 1;
  image.rmodTypes.push_back(awaitable);

  RmodExportedType exported{};
  exported.identity.ownerKind = RmodFunctionOwnerKind::Namespace;
  exported.identity.ownerModuleSid = 1;
  exported.identity.nameSid = 2;
  exported.identity.declarationKind = RmodSymbolDeclarationKind::Type;
  exported.identity.declaredGenericArity = 1;
  exported.nominalTypeIndex = 0;
  exported.bodyIsTemplate = true;
  exported.kind = RmodExportedTypeKind::Interface;

  RmodTypeTemplateDefinition implementation{};
  implementation.kind = RmodTypeTemplateKind::Interface;
  implementation.identityTypeIndex = 0;
  implementation.genericParameters.push_back(
      RmodGenericParameterDeclaration{
          RmodGenericParameterOwnerKind::Type, 0});
  image.rmodTypeTemplates.push_back(std::move(implementation));

  RmodTypeContractFingerprint fingerprint{};
  std::string error;
  INFO(error);
  REQUIRE(rebuildRmodTypeContractFingerprint(
      image, exported, fingerprint, &error));
  CHECK(fingerprint.a == 0xA823F40BE7B72138u);
  CHECK(fingerprint.b == 0x134FDF06762171E4u);
  CHECK(fingerprint.c == 0xEC5F74251E17CDCDu);
  CHECK(fingerprint.d == 0x4E583D5881B81C04u);
}

// The compiler stamps the same export in
// ContractIdentityTests.ContractIdentityFingerprintMatchesTheNativeEvidenceVector.
// spec: RMOD-IDENTITY-003(4), RMOD-IDENTITY-004(2), VM-LOAD-010(3)
TEST_CASE("Module loader - union, string-choice and tuple fingerprints match the compiler vector") {
  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {"", "Test", "Shape", "Ok", "Err", "fast", "precise", "result", "mode", "pair"};

  RmodTypeRecord shape{};
  shape.kind = RmodTypeKind::Nominal;
  shape.moduleIdentitySid = 1;
  shape.nameSid = 2;
  shape.genericArity = 1;
  image.rmodTypes.push_back(shape);
  RmodTypeRecord ok = shape;
  ok.nameSid = 3;
  ok.genericArity = 0;
  image.rmodTypes.push_back(ok);
  RmodTypeRecord err = ok;
  err.nameSid = 4;
  image.rmodTypes.push_back(err);
  RmodTypeRecord unionType{};
  unionType.kind = RmodTypeKind::Union;
  unionType.members = {{1, RmodNullability::Oblivious}, {2, RmodNullability::Oblivious}};
  image.rmodTypes.push_back(unionType);
  RmodTypeRecord choice{};
  choice.kind = RmodTypeKind::StringChoice;
  choice.choiceSids = {5, 6};
  image.rmodTypes.push_back(choice);
  RmodTypeRecord text{};
  text.kind = RmodTypeKind::BuiltIn;
  text.builtInKind = RmodBuiltInType::String;
  image.rmodTypes.push_back(text);
  RmodTypeRecord number = text;
  number.builtInKind = RmodBuiltInType::Float64;
  image.rmodTypes.push_back(number);
  RmodTypeRecord pair{};
  pair.kind = RmodTypeKind::Tuple;
  pair.elements = {{5, RmodNullability::NonNullable}, {6, RmodNullability::Nullable}};
  image.rmodTypes.push_back(pair);

  RmodExportedType exported{};
  exported.identity.ownerKind = RmodFunctionOwnerKind::Namespace;
  exported.identity.ownerModuleSid = 1;
  exported.identity.nameSid = 2;
  exported.identity.declarationKind = RmodSymbolDeclarationKind::Type;
  exported.identity.declaredGenericArity = 1;
  exported.nominalTypeIndex = 0;
  exported.bodyIsTemplate = true;
  exported.kind = RmodExportedTypeKind::Interface;
  RmodExportedField result{};
  result.nameSid = 7;
  result.type.kind = RmodTypeReferenceKind::Closed;
  result.type.closedType = {3, RmodNullability::NonNullable};
  result.storage = RmodCompilerValueKind::Reference;
  exported.fields.push_back(result);
  RmodExportedField mode = result;
  mode.nameSid = 8;
  mode.type.closedType = {4, RmodNullability::Nullable};
  exported.fields.push_back(mode);
  RmodExportedField pairField = result;
  pairField.nameSid = 9;
  pairField.type.closedType = {7, RmodNullability::NonNullable};
  pairField.isMutable = true;
  exported.fields.push_back(pairField);

  RmodTypeTemplateDefinition implementation{};
  implementation.kind = RmodTypeTemplateKind::Interface;
  implementation.identityTypeIndex = 0;
  implementation.genericParameters.push_back(
      RmodGenericParameterDeclaration{
          RmodGenericParameterOwnerKind::Type, 0});
  image.rmodTypeTemplates.push_back(std::move(implementation));

  RmodTypeContractFingerprint fingerprint{};
  std::string error;
  INFO(error);
  REQUIRE(rebuildRmodTypeContractFingerprint(
      image, exported, fingerprint, &error));
  CHECK(fingerprint.a == 0xAC5CC20680F234D5u);
  CHECK(fingerprint.b == 0x5DB4C62A9334E07Du);
  CHECK(fingerprint.c == 0x667088993A00E3A3u);
  CHECK(fingerprint.d == 0xB75B4EE777B69D9Au);
}

// spec: VM-LOAD-008(1), VM-LOAD-008(2)
TEST_CASE("Module loader - imported rmod type-template lookup rejects invalid providers") {
  SUBCASE("rebuilt fingerprint uses the compiler's stable normalization") {
    auto images = rmodCrossModuleInterfaceTypeTemplate();
    const auto& fingerprint =
        images[1].rmodExportedTypes[0].fingerprint;
    CHECK(fingerprint.a == 0xB5436F6875234FD0u);
    CHECK(fingerprint.b == 0xB2B2EE6DD716EB01u);
    CHECK(fingerprint.c == 0x314AAA329A9006E9u);
    CHECK(fingerprint.d == 0x2FA071E005E6DB1Eu);
  }

  SUBCASE("every foreign nominal dependency requires an exact Type import") {
    auto images = rmodCrossModuleInterfaceTypeTemplate();
    images[0].rmodImports.erase(images[0].rmodImports.begin());
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: foreign nominal dependency has no exact Type import");
  }

  SUBCASE("definition must be physically loaded") {
    auto images = rmodCrossModuleInterfaceTypeTemplate();
    images.pop_back();
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: imported module missing: interface.library");
  }

  SUBCASE("a physical template without an exported contract cannot satisfy an import") {
    auto images = rmodCrossModuleInterfaceTypeTemplate();
    images[1].rmodExportedTypes.clear();
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: type import provider was not found");
  }

  SUBCASE("provider nominal identity must match structurally") {
    auto images = rmodCrossModuleInterfaceTypeTemplate();
    images[1].stringPool.push_back("DifferentAwaitable");
    const auto differentNameSid =
        static_cast<uint32_t>(images[1].stringPool.size() - 1);
    images[1].rmodTypes[2].nameSid = differentNameSid;
    images[1].rmodExportedTypes[0].identity.nameSid = differentNameSid;
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: type import provider was not found");
  }

  SUBCASE("provider fingerprint must match exactly") {
    auto images = rmodCrossModuleInterfaceTypeTemplate();
    ++images[1].rmodExportedTypes[0].fingerprint.d;
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: type import fingerprint mismatch");
  }

  SUBCASE("provider fingerprint is rebuilt from its exported descriptor") {
    auto images = rmodCrossModuleInterfaceTypeTemplate();
    RmodExportedField injected{};
    injected.nameSid = 3;
    injected.type = typeParameterReference();
    injected.storage = RmodCompilerValueKind::Handle;
    images[1].rmodExportedTypes[0].fields.push_back(
        std::move(injected));
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: exported type fingerprint does not match its "
          "rebuilt contract");
  }

  SUBCASE("provider fingerprint is rebuilt from its exact type-template recipe") {
    auto images = rmodCrossModuleInterfaceTypeTemplate();
    ++images[1].rmodTypeTemplates[1].members[0].slot;
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: exported type fingerprint does not match its "
          "rebuilt contract");
  }

  SUBCASE("length-prefixed names prevent delimiter collision substitution") {
    auto images = rmodCrossModuleInterfaceTypeTemplate();
    auto& provider = images[1];
    provider.stringPool.push_back("a");
    const auto aSid = static_cast<uint32_t>(provider.stringPool.size() - 1u);
    provider.stringPool.push_back("b");
    const auto bSid = static_cast<uint32_t>(provider.stringPool.size() - 1u);
    provider.stringPool.push_back("a:0:0:B2?1|b");
    const auto collisionSid =
        static_cast<uint32_t>(provider.stringPool.size() - 1u);
    auto field = [](uint32_t nameSid) {
      RmodExportedField result{};
      result.nameSid = nameSid;
      result.type = closedReference(0);
      result.storage = RmodCompilerValueKind::I32;
      return result;
    };
    provider.rmodExportedTypes[0].fields = {field(aSid), field(bSid)};
    stampTypeImportFingerprint(images[0], 1, provider, 0);

    // Without length-prefixed UTF-8 atoms this distinct descriptor has the
    // same delimiter-concatenated preimage as the two fields above.
    provider.rmodExportedTypes[0].fields = {field(collisionSid)};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: exported type fingerprint does not match its "
          "rebuilt contract");
  }

  SUBCASE("provider recipe must be owned by its physical module") {
    std::vector<ModuleImage> images;
    images.push_back(rmodInterfaceTemplateModule());
    images[0].stringPool.push_back("interface.dependency");
    images[0].rmodTypes[2].moduleIdentitySid = 7;
    images[0].rmodInstantiationRoots = {0};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: type-template identity belongs to another module");
  }
}

TEST_CASE("Module loader - type-template members and dispatch preserve owners and contracts") {
  SUBCASE("interface member owner") {
    std::vector<ModuleImage> images{rmodInterfaceTemplateModule()};
    images[0].rmodTypeTemplates[1].members[0].identity.ownerTypeIndex = 1;
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: interface member owner is invalid");
  }

  SUBCASE("class method owner") {
    std::vector<ModuleImage> images{rmodClassTemplateModule()};
    images[0].rmodTypeTemplates[1].methods[0].identity.ownerTypeIndex = 3;
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: Class method owner is invalid");
  }

  SUBCASE("interface dispatch signature") {
    std::vector<ModuleImage> images{rmodClassTemplateModule()};
    images[0]
        .rmodTypeTemplates[0]
        .members[0]
        .signature
        .returnType = closedReference(1);
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: Class interface dispatch signature mismatch");
  }
}

// spec: VM-GEN-009(1)
TEST_CASE("Module loader - rmod generic closures stamp per closed environment") {
  std::vector<ModuleImage> images;
  images.push_back(rmodGenericClosureModule());
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(test::loadPinnedFixtures(images, program, &error));

  const auto& requests =
      program.modules[0].rmodInstantiationTypeRuntimeIds;
  REQUIRE(requests.size() == 4);
  REQUIRE(requests[1] != 0);
  REQUIRE(requests[2] != 0);
  CHECK(requests[1] != requests[2]);
  CHECK(requests[3] == requests[1]);

  const auto i32Environment = requests[1];
  const auto stringEnvironment = requests[2];
  CHECK(i32Environment ==
        program.modules[0].rmodTypeRuntimeIds[4]);
  CHECK(stringEnvironment ==
        program.modules[0].rmodTypeRuntimeIds[5]);
  REQUIRE(i32Environment < program.closureFuncs.size());
  REQUIRE(stringEnvironment < program.closureFuncs.size());
  const auto i32Body = program.closureFuncs[i32Environment];
  const auto stringBody = program.closureFuncs[stringEnvironment];
  CHECK(i32Body.moduleIndex == 0);
  CHECK(stringBody.moduleIndex == 0);
  CHECK(i32Body.funcIndex != stringBody.funcIndex);
  CHECK(images[0].functions.size() == 2);

  REQUIRE(i32Environment < program.closureExposedTypeIds.size());
  REQUIRE(stringEnvironment < program.closureExposedTypeIds.size());
  const auto i32FunctionType =
      program.closureExposedTypeIds[i32Environment];
  const auto stringFunctionType =
      program.closureExposedTypeIds[stringEnvironment];
  REQUIRE(i32FunctionType != 0);
  REQUIRE(stringFunctionType != 0);
  CHECK(i32FunctionType != stringFunctionType);
  CHECK(program.closureExposedTypeIds[requests[3]] == i32FunctionType);
  CHECK(runtimeTypeKind(program, i32FunctionType) ==
        RuntimeTypeKind::Function);
  CHECK(runtimeTypeKind(program, stringFunctionType) ==
        RuntimeTypeKind::Function);
  REQUIRE(i32FunctionType < program.runtimeTypes.size());
  REQUIRE(stringFunctionType < program.runtimeTypes.size());
  CHECK(program.runtimeTypes[i32FunctionType].displayName ==
        "fn(i32) -> i32");
  CHECK(program.runtimeTypes[stringFunctionType].displayName ==
        "fn(string) -> string");
  CHECK(std::count(
            program.runtimeTypeKinds.begin(),
            program.runtimeTypeKinds.end(),
            RuntimeTypeKind::Function) == 2);
}

// spec: VM-GEN-006(2), VM-GEN-009(1)
TEST_CASE(
    "Module loader - callable template ConstTid instantiates a generated closure") {
  std::vector<ModuleImage> images;
  images.push_back(rmodCallableRootWithGeneratedClosureModule());
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(test::loadPinnedFixtures(images, program, &error));

  const auto outer = std::find_if(
      images[0].functions.begin(),
      images[0].functions.end(),
      [](const VmFunction& function) { return function.name == "outer"; });
  REQUIRE(outer != images[0].functions.end());
  const auto witnesses = constTidImmediates(*outer);
  REQUIRE(witnesses.size() == 2);
  const auto environmentType = witnesses[0];
  CHECK(witnesses[1] == environmentType);
  REQUIRE(environmentType != 0);
  REQUIRE(environmentType < program.closureFuncs.size());

  const auto body = program.closureFuncs[environmentType];
  CHECK(body.moduleIndex == 0);
  REQUIRE(body.funcIndex < images[0].functions.size());
  CHECK(images[0].functions[body.funcIndex].name == "lambda_body");
  CHECK(images[0].functions.size() == 2);
}

// spec: VM-GEN-009(2)
TEST_CASE("Module loader - generic closure templates enforce symbolic mappings") {
  SUBCASE("duplicate type-owner arguments are rejected even when closed values coincide") {
    std::vector<ModuleImage> images;
    images.push_back(rmodGenericClosureModule());
    images[0].rmodInstantiations[0].typeArguments[1] =
        typeParameterReference(0);
    images[0].rmodInstantiations[1].typeArguments[1] =
        closedReference(0);
    images[0].rmodInstantiationRoots = {1};

    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: closure body arguments are not the exact "
          "type-owner parameter vector");
    CHECK(images[0].functions.empty());
  }

  SUBCASE("permuted type-owner arguments are rejected when closed values coincide") {
    std::vector<ModuleImage> images;
    images.push_back(rmodGenericClosureModule());
    images[0].rmodInstantiations[0].typeArguments = {
        typeParameterReference(1), typeParameterReference(0)};
    images[0].rmodInstantiations[1].typeArguments[1] =
        closedReference(0);
    images[0].rmodInstantiationRoots = {1};

    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: closure body arguments are not the exact "
          "type-owner parameter vector");
    CHECK(images[0].functions.empty());
  }

  SUBCASE("instance-method callable templates are rejected") {
    std::vector<ModuleImage> images;
    images.push_back(rmodGenericClosureModule());
    auto& identity = images[0].rmodTemplates[0].identity;
    identity.ownerKind = RmodFunctionOwnerKind::Type;
    identity.ownerTypeIndex = 3;
    identity.declarationKind =
        RmodSymbolDeclarationKind::InstanceMethod;
    images[0].rmodInstantiations[0].callableTarget = identity;
    images[0].rmodInstantiationRoots = {1};

    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: closure body must target a namespace "
          "free-function template with matching arity");
    CHECK(images[0].functions.empty());
  }
}

// spec: VM-GEN-003(2), VM-CONF-003(1)
TEST_CASE("Module loader - failed generic closure stamping rolls back state") {
  std::vector<ModuleImage> images;
  images.push_back(rmodGenericClosureModule());
  images[0]
      .rmodTemplates[0]
      .signature.parameters[0]
      .type.components[0]
      .nullability = RmodNullability::Nullable;
  images[0].rmodInstantiationRoots = {1};

  LoadedProgram program;
  std::string error;
  CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
  CHECK(error ==
        "vm.load: generic closure environment parameter does not "
        "match its environment type");
  CHECK(images[0].functions.empty());

  REQUIRE(program.modules[0].rmodTypeRuntimeIds.size() == 6);
  CHECK(program.runtimeTypes.size() == 7);
  CHECK(std::none_of(
      program.runtimeTypeKinds.begin(),
      program.runtimeTypeKinds.end(),
      [](RuntimeTypeKind kind) { return kind == RuntimeTypeKind::Function; }));
  const auto environment =
      program.modules[0].rmodTypeRuntimeIds[4];
  REQUIRE(environment < program.closureFuncs.size());
  CHECK(program.closureFuncs[environment].moduleIndex ==
        std::numeric_limits<uint16_t>::max());
  REQUIRE(environment < program.closureExposedTypeIds.size());
  CHECK(program.closureExposedTypeIds[environment] == 0);
  REQUIRE(environment < program.runtimeClasses.size());
  CHECK_FALSE(program.runtimeClasses[environment].isValid);
  CHECK(runtimeTypeKind(program, environment) == RuntimeTypeKind::Reference);
}

// spec: VM-GEN-006(2)
TEST_CASE("Module loader - rmod template calls stamp before final verification") {
  std::vector<ModuleImage> images;
  images.push_back(rmodTemplateCallModule());
  images[0].rmodInstantiationRoots.clear();
  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(test::loadPinnedFixtures(images, program, &error));
  REQUIRE(images[0].functions.size() == 2);

  uint32_t pc = 7;
  DecodedInst call{};
  DecodeError decodeError{};
  REQUIRE(decodeInst(images[0].functions[0].code, pc, call, decodeError));
  REQUIRE(call.op == Op::CALL);
  CHECK(call.a == 1);

  const auto result = exec(program, FuncRef{0, 0});
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

// spec: VM-GEN-001(1), VM-GEN-006(1), RMOD-TEMPLATE-002(1)
TEST_CASE("Module loader - repeated template roots reuse the concrete body and preserve its metadata") {
  auto image = rmodTemplateCallModule();
  image.rmodInstantiationRoots = {0, 0, 0};
  const auto original = image.rmodTemplates[0].body;
  auto images = std::vector<ModuleImage>{image};
  LoadedProgram program;
  std::string error;
  REQUIRE(test::loadPinnedFixtures(images, program, &error));
  REQUIRE(images[0].functions.size() == 2);
  const auto& stamped = images[0].functions[1];
  CHECK(stamped.code == original.code);
  CHECK(stamped.regCount == original.frame.registerCount);
  CHECK(stamped.localCount == original.frame.localCount);
  CHECK(stamped.argCount == original.frame.argumentCount);
  CHECK(stamped.tryRegions.size() == original.tryRegions.size());
  CHECK(stamped.handlers.size() == original.handlers.size());
  CHECK(stamped.debug.spans.size() == original.debugSpans.size());
  CHECK(exec(program, FuncRef{0, 0}).value == 42);
}

// spec: VM-GEN-004(1), RMOD-TEMPLATE-003(1), RMOD-TEMPLATE-003(2), RMOD-TEMPLATE-002(2)
TEST_CASE("Module loader - each callable expansion budget rejects and rolls back independently") {
  for (int budget = 0; budget != 4; ++budget) {
    auto images = std::vector<ModuleImage>{rmodTemplateCallModule()};
    const auto originalCode = images[0].functions[0].code;
    InstantiationLimits limits;
    if (budget == 0) limits.maximumDepth = 0;
    if (budget == 1) limits.maximumNewKeys = 0;
    if (budget == 2) limits.maximumStampedCodeBytes = 0;
    if (budget == 3) {
      limits.maximumPatchWork = 0;
      auto& body = images[0].rmodTemplates[0].body;
      body.frame.registerCount = 2;
      body.frame.registers.push_back(body.frame.registers[0]);
      BytecodeBuilder code;
      code.emitLdLocal(1, 0);
      const auto callPc = static_cast<uint32_t>(code.code().size());
      code.emitCall(std::numeric_limits<uint16_t>::max());
      code.emitRet(0);
      body.code = code.takeCode();
      RmodBodyPatchSite patch;
      patch.kind = RmodBodyPatchKind::CallTemplate;
      patch.instructionOffset = callPc;
      patch.instantiationIndex = 0;
      body.patches = {patch};
    }
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error, limits));
    INFO(error);
    CHECK(error.find("budget exceeded") != std::string::npos);
    CHECK(error.find("limit 0") != std::string::npos);
    CHECK(error.find("request chain:") != std::string::npos);
    REQUIRE(images[0].functions.size() == 1);
    CHECK(images[0].functions[0].code == originalCode);
  }
}

// spec: VM-GEN-002(4), VM-GEN-003(1), VM-GEN-003(3)
TEST_CASE("a failing second generic root preserves the first root and discards its new type and callable") {
  auto image = rmodTemplateCallModule();
  image.stringPool.push_back("second");
  auto second = image.rmodTemplates[0];
  second.identity.nameSid = 4;
  BytecodeBuilder invalidCode;
  invalidCode.emitRet(1); // Register verification fails after provisional publication.
  second.body.code = invalidCode.takeCode();
  image.rmodTemplates.push_back(second);
  auto request = image.rmodInstantiations[0];
  request.callableTarget = second.identity;
  RmodTypeReference array;
  array.kind = RmodTypeReferenceKind::Array;
  array.components = {closedReference(0)};
  request.typeArguments = {array};
  image.rmodInstantiations.push_back(request);
  std::vector<ModuleImage> baseline{image};
  LoadedProgram prior;
  std::string error;
  REQUIRE_MESSAGE(test::loadPinnedFixtures(baseline, prior, &error), error);
  image.rmodInstantiationRoots = {0, 1};
  std::vector<ModuleImage> failed{image};
  LoadedProgram program;
  CHECK_FALSE(test::loadPinnedFixtures(failed, program, &error));
  INFO(error);
  REQUIRE(failed[0].functions.size() == baseline[0].functions.size());
  // Concrete body patches run only after all roots finish, so main remains
  // unpatched on failure. The already-stamped first root must remain byte-exact.
  CHECK(failed[0].functions[0].code == image.functions[0].code);
  for (size_t index = 1; index < baseline[0].functions.size(); ++index)
    CHECK(failed[0].functions[index].code == baseline[0].functions[index].code);
  CHECK(program.runtimeTypeKinds == prior.runtimeTypeKinds);
  CHECK(program.runtimeTypes.size() == prior.runtimeTypes.size());
  CHECK(program.modules[0].resolvedFuncImports.size() == prior.modules[0].resolvedFuncImports.size());
  // A subsequent independent load of the same recipes must stamp valid entries.
  image.rmodTemplates[1].body.code = image.rmodTemplates[0].body.code;
  std::vector<ModuleImage> retry{image};
  LoadedProgram retried;
  REQUIRE_MESSAGE(test::loadPinnedFixtures(retry, retried, &error), error);
  CHECK(retry[0].functions.size() == baseline[0].functions.size() + 1);
  CHECK(std::count(retried.runtimeTypeKinds.begin(), retried.runtimeTypeKinds.end(), RuntimeTypeKind::Array) == 1);
}

// spec: VM-GEN-004(2)
TEST_CASE("type and callable stamping consume shared depth and key budgets") {
  for (bool depth : {false, true}) {
    auto images = std::vector<ModuleImage>{rmodClassTemplateModule()};
    InstantiationLimits limits;
    if (depth) limits.maximumDepth = 1;
    else limits.maximumNewKeys = 2; // Task, Awaitable, and poll share this budget.
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error, limits));
    INFO(error);
    CHECK(error.find("instantiation budget exceeded") != std::string::npos);
    CHECK(error.find(depth ? "depth" : "new keys") != std::string::npos);
  }
  auto images = std::vector<ModuleImage>{rmodInterfaceTemplateModule()};
  InstantiationLimits limits;
  limits.maximumStampedCodeBytes = 0;
  limits.maximumPatchWork = 0;
  LoadedProgram program;
  std::string error;
  INFO(error);
  CHECK(test::loadPinnedFixtures(images, program, &error, limits));
}

// spec: VM-GEN-005(1)
TEST_CASE("closed callable binding does not instantiate a template identity") {
  for (bool closed : {false, true}) {
    auto images = std::vector<ModuleImage>{rmodClassTemplateModule()};
    if (closed) {
      auto& binding = images[0].rmodTypeTemplates[1].vtable[0].implementation;
      binding.kind = RmodCallableBindingKind::Closed;
      binding.function = images[0].rmodTemplates[0].identity;
    }
    LoadedProgram program;
    std::string error;
    const auto valid = test::loadPinnedFixtures(images, program, &error);
    INFO(error);
    CHECK(valid == !closed);
    if (closed) CHECK_FALSE(error.empty());
  }
}

// spec: VM-GEN-004(3)
TEST_CASE("Module loader - rmod instantiation budgets report request chains") {
  auto images = std::vector<ModuleImage>{rmodTemplateCallModule()};
  LoadedProgram program;
  std::string error;
  InstantiationLimits limits;
  limits.maximumNewKeys = 0;

  CHECK_FALSE(test::loadPinnedFixtures(images, program, &error, limits));
  CHECK(error ==
        "vm.load: instantiation budget exceeded: new keys (limit 0); request "
        "chain: callable-root[module=0,request=0] -> "
        "callable[module=0,template=#0,args=[1]]");
}

// spec: VM-VER-003(2)
TEST_CASE("Module loader - rmod template PCs must be instruction boundaries") {
  auto images = std::vector<ModuleImage>{rmodTemplateCallModule()};
  auto& body = images[0].rmodTemplates[0].body;

  SUBCASE("branch target") {
    body.code = {
        static_cast<uint8_t>(Op::BR),
        0xFC,
        0xFF,
        0xFF,
        0xFF,
        static_cast<uint8_t>(Op::RET),
        0,
        0};
  }
  SUBCASE("handler") {
    body.handlers.push_back(RmodExceptionHandler{
        RmodExceptionHandlerKind::Catch,
        1,
        static_cast<uint16_t>(TrapCode::AssertFail)});
  }
  SUBCASE("try region") {
    body.handlers.push_back(RmodExceptionHandler{
        RmodExceptionHandlerKind::Catch,
        5,
        static_cast<uint16_t>(TrapCode::AssertFail)});
    body.tryRegions.push_back(RmodTryRegion{1, 5, 0, 1});
  }
  SUBCASE("debug span") {
    body.debugSpans.push_back(RmodDebugSpan{1, 5, 1, 0, 1});
  }

  LoadedProgram program;
  std::string error;
  CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
  const bool hasExpectedError =
      error.find("instruction boundary") != std::string::npos ||
      error == "vm.load: template try region is invalid" ||
      error == "vm.load: template debug span is invalid";
  CHECK(hasExpectedError);
  CHECK(images[0].functions.size() == 1);
}

// spec: VM-VAL-005(1), VM-GEN-008(2)
TEST_CASE("Module loader - non-reference Handle slots require GenericAbi provenance") {
  SUBCASE("ordinary function") {
    auto images = std::vector<ModuleImage>{rmodTemplateCallModule()};
    auto& frame = images[0].rmodFunctions[0].frame;
    frame.registerCount = 2;
    frame.registers.push_back(RmodValueSlotDescriptor{
        RmodCompilerValueKind::I32,
        RmodClosedTypeUse{0, RmodNullability::NonNullable},
        RmodValueSlotRole::Ordinary});
    frame.registers.push_back(RmodValueSlotDescriptor{
        RmodCompilerValueKind::Handle,
        RmodClosedTypeUse{0, RmodNullability::NonNullable},
        RmodValueSlotRole::Ordinary});

    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: ordinary register slot has incompatible "
          "semantic storage without GenericAbi provenance");
  }

  SUBCASE("template after substitution") {
    auto images = std::vector<ModuleImage>{rmodTemplateCallModule()};
    images[0].rmodTemplates[0].body.frame.registers[0].role =
        RmodValueSlotRole::Ordinary;

    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: template register slot has incompatible "
          "semantic storage without GenericAbi provenance");
    CHECK(images[0].functions.size() == 1);
  }

  SUBCASE("GenericAbi pack") {
    auto images = std::vector<ModuleImage>{rmodTemplateCallModule()};
    LoadedProgram program;
    std::string error;
    INFO(error);
    CHECK(test::loadPinnedFixtures(images, program, &error));
  }
}

TEST_CASE("Module loader - private enum I32 storage requires exact owned metadata") {
  SUBCASE("exact enum layout") {
    auto images = std::vector<ModuleImage>{rmodPrivateEnumModule()};
    LoadedProgram program;
    std::string error;
    INFO(error);
    REQUIRE(test::loadPinnedFixtures(images, program, &error));
    REQUIRE(program.modules[0].rmodTypeRuntimeIds.size() == 2);
    const auto enumType = program.modules[0].rmodTypeRuntimeIds[1];
    CHECK(runtimeTypeKind(program, enumType) == RuntimeTypeKind::Value);
    REQUIRE(enumType < program.typeIsRef.size());
    CHECK(program.typeIsRef[enumType] == 0);
  }

  SUBCASE("struct metadata is not enum evidence") {
    auto image = rmodPrivateEnumModule();
    image.rmodTypeLayouts[0].kind = RmodModuleLayoutKind::Struct;
    auto images = std::vector<ModuleImage>{std::move(image)};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: ordinary register slot has incompatible "
          "semantic storage");
  }

  SUBCASE("malformed enum shape") {
    auto image = rmodPrivateEnumModule();
    image.rmodTypeLayouts[0].size = 8;
    auto images = std::vector<ModuleImage>{std::move(image)};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: enum layout is invalid");
  }

  SUBCASE("exported enum cannot omit metadata") {
    auto image = rmodPrivateEnumModule();
    RmodExportedType exported{};
    exported.identity = namespaceTypeIdentity(1, 2, 3, 0);
    exported.nominalTypeIndex = 1;
    exported.bodyIndex = 1;
    exported.kind = RmodExportedTypeKind::Enum;
    image.rmodExportedTypes.push_back(exported);
    image.rmodTypeLayouts.clear();
    auto images = std::vector<ModuleImage>{std::move(image)};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: exported enum has no matching enum layout");
  }

  SUBCASE("public non-enum descriptor conflicts") {
    auto image = rmodPrivateEnumModule();
    RmodExportedType exported{};
    exported.identity = namespaceTypeIdentity(1, 2, 3, 0);
    exported.nominalTypeIndex = 1;
    exported.bodyIndex = 1;
    exported.kind = RmodExportedTypeKind::Struct;
    image.rmodExportedTypes.push_back(exported);
    auto images = std::vector<ModuleImage>{std::move(image)};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: enum layout is invalid");
  }

  SUBCASE("foreign nominal layout") {
    auto image = rmodPrivateEnumModule();
    image.stringPool.push_back("foreign.enum.module");
    image.rmodTypes[1].moduleIdentitySid = 5;
    auto images = std::vector<ModuleImage>{std::move(image)};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: enum layout is invalid");
  }

  SUBCASE("conflicting reference slot") {
    auto image = rmodPrivateEnumModule();
    auto& frame = image.rmodFunctions[0].frame;
    frame.registerCount = 2;
    frame.registers.push_back(RmodValueSlotDescriptor{
        RmodCompilerValueKind::Reference,
        RmodClosedTypeUse{1, RmodNullability::NonNullable},
        RmodValueSlotRole::Ordinary});
    image.functions[0].regCount = 2;
    image.functions[0].regTypes.push_back(VmValueType::Object);
    auto images = std::vector<ModuleImage>{std::move(image)};
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: ordinary register slot has incompatible "
          "semantic storage");
  }
}

// spec: VM-VAL-005(2)
TEST_CASE("Module loader - Transport provenance is restricted to raw Handle registers") {
  auto transportModule = [] {
    auto image = rmodTemplateCallModule();
    image.rmodTypes.push_back(builtIn(RmodBuiltInType::Handle));
    auto& frame = image.rmodFunctions[0].frame;
    frame.registerCount = 2;
    frame.registers = {
        RmodValueSlotDescriptor{
            RmodCompilerValueKind::I32,
            RmodClosedTypeUse{0, RmodNullability::NonNullable},
            RmodValueSlotRole::Ordinary},
        RmodValueSlotDescriptor{
            RmodCompilerValueKind::Handle,
            RmodClosedTypeUse{1, RmodNullability::NonNullable},
            RmodValueSlotRole::Transport}};
    image.functions[0].regRoles = {
        RmodValueSlotRole::Ordinary,
        RmodValueSlotRole::Transport};
    return image;
  };

  SUBCASE("raw Handle register") {
    auto images = std::vector<ModuleImage>{transportModule()};
    LoadedProgram program;
    std::string error;
    INFO(error);
    CHECK(test::loadPinnedFixtures(images, program, &error));
  }

  SUBCASE("local") {
    auto image = transportModule();
    auto& frame = image.rmodFunctions[0].frame;
    frame.localCount = 1;
    frame.locals.push_back(RmodValueSlotDescriptor{
        RmodCompilerValueKind::Handle,
        RmodClosedTypeUse{1, RmodNullability::NonNullable},
        RmodValueSlotRole::Transport});
    frame.localStorage.push_back(RmodLocalStorage{});
    auto images = std::vector<ModuleImage>{std::move(image)};

    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: ordinary local slot uses Transport provenance "
          "outside a raw Handle register");
  }

  SUBCASE("non-Handle register") {
    auto image = transportModule();
    auto& slot = image.rmodFunctions[0].frame.registers[1];
    slot.kind = RmodCompilerValueKind::I32;
    slot.semanticType.typeIndex = 0;
    auto images = std::vector<ModuleImage>{std::move(image)};

    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: ordinary register slot uses Transport provenance "
          "outside a raw Handle register");
  }

  SUBCASE("non-Handle semantic type") {
    auto image = transportModule();
    image.rmodFunctions[0].frame.registers[1].semanticType.typeIndex = 0;
    auto images = std::vector<ModuleImage>{std::move(image)};

    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: ordinary register slot uses Transport provenance "
          "outside a raw Handle register");
  }
}

// spec: VM-GEN-005(2)
TEST_CASE("Module loader - generic callable imports bind exact exported templates") {
  SUBCASE("unimported stale export") {
    auto image = rmodTemplateCallModule();
    RmodExportedCallable exported{};
    exported.identity = image.rmodTemplates[0].identity;
    exported.genericParameters = image.rmodTemplates[0].genericParameters;
    exported.signature = image.rmodTemplates[0].signature;
    exported.signature.parameters[0].passing = RmodPassStyle::Ref;
    exported.bodyIsTemplate = true;
    exported.bodyIndex = 0;
    image.rmodExportedCallables.push_back(std::move(exported));
    std::vector<ModuleImage> images{std::move(image)};

    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: exported callable contract does not match its "
          "template body");
  }

  // VM-LOAD-010(2): a string choice refines its template's string carrier.
  SUBCASE("an unimported template accepts a string-choice return contract") {
    auto image = rmodTemplateCallModule();
    image.rmodTypes.push_back(builtIn(RmodBuiltInType::String));
    RmodTypeRecord choice;
    choice.kind = RmodTypeKind::StringChoice;
    choice.choiceSids = {2, 3};
    image.rmodTypes.push_back(choice);
    auto refined = image.rmodTemplates.front();
    refined.identity.nameSid = static_cast<uint32_t>(image.stringPool.size());
    image.stringPool.push_back("refined");
    RmodTypeReference text;
    text.kind = RmodTypeReferenceKind::Closed;
    text.closedType = {1, RmodNullability::NonNullable};
    refined.signature.returnType = text;
    refined.signature.parameters[0].type = text;
    auto& frame = refined.body.frame;
    frame.registers[0] = {RmodCompilerValueKind::Reference, text, RmodValueSlotRole::Ordinary};
    frame.locals[0] = frame.registers[0];
    RmodExportedCallable exported;
    exported.identity = refined.identity;
    exported.genericParameters = refined.genericParameters;
    exported.signature = refined.signature;
    exported.signature.returnType.closedType.typeIndex = 2;
    exported.bodyIsTemplate = true;
    exported.bodyIndex = static_cast<uint32_t>(image.rmodTemplates.size());
    image.rmodTemplates.push_back(std::move(refined));
    image.rmodExportedCallables.push_back(std::move(exported));
    std::vector<ModuleImage> images{std::move(image)};
    LoadedProgram program;
    std::string error;
    INFO(error);
    CHECK(test::loadPinnedFixtures(images, program, &error));
  }

  SUBCASE("private provider") {
    auto images = rmodCrossModuleTemplateCall();
    images[1].rmodExportedCallables.clear();

    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: generic callable import provider was not found");
    CHECK(images[0].functions.size() == 1);
    CHECK(images[1].functions.size() == 1);
  }

  SUBCASE("stale exported signature") {
    auto images = rmodCrossModuleTemplateCall();
    images[1]
        .rmodExportedCallables[0]
        .signature
        .parameters[0]
        .passing = RmodPassStyle::Ref;

    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: exported callable contract does not match its "
          "template body");
    CHECK(images[0].functions.size() == 1);
    CHECK(images[1].functions.size() == 1);
  }

  SUBCASE("stale exported parameter vector") {
    auto images = rmodCrossModuleTemplateCall();
    images[1].rmodExportedCallables[0].genericParameters[0].ownerKind =
        RmodGenericParameterOwnerKind::Type;

    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: exported callable contract does not match its "
          "template body");
  }
}

// spec: VM-LAYOUT-010(3)
TEST_CASE("Module loader - closure exposes its source function type") {
  std::vector<ModuleImage> images;
  images.push_back(rmodClosedClosureModule());
  REQUIRE(images[0].rmodTypes.size() == 3);
  REQUIRE(images[0].rmodTypes[2].kind == RmodTypeKind::Function);

  LoadedProgram program;
  std::string error;
  INFO(error);
  REQUIRE(test::loadPinnedFixtures(images, program, &error));

  const auto environmentType =
      program.modules[0].rmodTypeRuntimeIds[1];
  const auto sourceFunctionType =
      program.modules[0].rmodTypeRuntimeIds[2];
  REQUIRE(environmentType < program.closureExposedTypeIds.size());
  CHECK(program.closureExposedTypeIds[environmentType] == sourceFunctionType);

  const auto result = exec(program, FuncRef{0, 0});
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 42);
}

// spec: VM-LAYOUT-010(2)
TEST_CASE("Module loader - closure requires a hidden environment parameter") {
  std::vector<ModuleImage> images;
  images.push_back(rmodClosedClosureModule());
  images[0].rmodFunctions[1].signature.parameters.clear();

  LoadedProgram program;
  std::string error;
  CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
  CHECK(error ==
        "vm.load: closure signature has no environment parameter");
}

// spec: VM-LAYOUT-010(2)
TEST_CASE("Module loader - closure hidden environment type must match") {
  std::vector<ModuleImage> images;
  images.push_back(rmodClosedClosureModule());
  images[0].rmodFunctions[1].signature.parameters[0].type.typeIndex = 0;

  LoadedProgram program;
  std::string error;
  CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
  CHECK(error ==
        "vm.load: closure environment parameter does not match "
        "its environment type");
}

// spec: VM-GEN-003(2), VM-GEN-006(3), VM-CONF-003(3)
TEST_CASE("Module loader - failed stamping rolls back appended functions") {
  std::vector<ModuleImage> images;
  images.push_back(rmodTemplateCallModule());
  // Fail during stamping, after a function has been appended. A malformed
  // type patch would now be refused at admission, before rollback is needed.
  RmodBodyRelocationSite invalidRelocation{};
  invalidRelocation.kind = RmodBodyRelocationKind::CallableIndex;
  invalidRelocation.destination = RmodOperandLocation{0, 1};
  images[0].rmodTemplates[0].body.relocations.push_back(invalidRelocation);

  LoadedProgram program;
  std::string error;
  CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
  CHECK(error == "vm.load: template callable relocation is invalid");
  CHECK(images[0].functions.size() == 1);
}

TEST_CASE("a stamped cast to nullable f64 preserves null and the full scalar box") {
  auto image = rmodTemplateCallModule();
  image.rmodTypes.push_back(builtIn(RmodBuiltInType::Float64));
  image.rmodTypes.push_back(builtIn(RmodBuiltInType::Boolean));
  const auto wide = closedReference(1);
  auto nullable = wide;
  nullable.closedType.nullability = RmodNullability::Nullable;
  image.rmodInstantiations[0].typeArguments = {nullable};

  constexpr auto bits = std::bit_cast<uint64_t>(42.00000000000001);
  bool present = true;
  SUBCASE("boxed f64") {}
  SUBCASE("null") { present = false; }
  auto& fn = image.functions[0];
  fn.regCount = 5;
  fn.regTypes = {VmValueType::Handle, VmValueType::Handle, VmValueType::Handle,
                 VmValueType::TypeId, VmValueType::F64};
  fn.regRoles = {RmodValueSlotRole::Transport, RmodValueSlotRole::Transport, RmodValueSlotRole::Transport,
                 RmodValueSlotRole::Ordinary, RmodValueSlotRole::Ordinary};
  auto& main = image.rmodFunctions[0].body;
  BytecodeBuilder entry;
  if (present) {
    RmodBodyPatchSite witness{};
    witness.destination = {0, 1};
    witness.type = wide;
    main.patches.push_back(witness);
    entry.emitConstTid(3, 0);
    entry.emitF64ConstBits(4, bits);
    entry.emitMov(1, 3);
    entry.emitMov(2, 4);
    entry.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::BoxF64), 2);
    entry.emitMov(1, 0);
  }
  main.patches[0].instructionOffset = static_cast<uint32_t>(entry.code().size());
  entry.emitCall(UINT16_MAX);
  entry.emitRet(0);
  fn.code = entry.takeCode();
  main.codeSize = static_cast<uint32_t>(fn.code.size());

  auto& templ = image.rmodTemplates[0];
  const auto generic = templ.signature.returnType;
  templ.signature.returnType = closedReference(0);
  auto& body = templ.body;
  body.frame.registerCount = 5;
  body.frame.registers.push_back({RmodCompilerValueKind::Bool, closedReference(2)});
  body.frame.registers.push_back({RmodCompilerValueKind::F64, wide});
  body.frame.registers.push_back({RmodCompilerValueKind::I32, closedReference(0)});
  body.frame.registers.push_back({RmodCompilerValueKind::F64, wide});
  BytecodeBuilder code;
  auto emitTyped = [&](Op op, uint16_t dst, uint16_t src, const RmodTypeReference& type) {
    RmodBodyPatchSite patch{};
    patch.destination = {static_cast<uint32_t>(code.code().size()), 2};
    patch.type = type;
    body.patches.push_back(patch);
    code.emitTypeOperation(op, dst, src);
  };
  code.emitLdLocal(0, 0);
  emitTyped(Op::CAST, 0, 0, generic);
  emitTyped(Op::TYPE_TEST, 1, 0, generic);
  code.emitI32Const(3, 0);
  auto done = code.newLabel();
  code.emitBrFalse(1, done);
  emitTyped(Op::CAST_NONNULL, 2, 0, wide);
  code.emitF64ConstBits(4, bits);
  code.emitTernary(Op::F64_EQ, 1, 2, 4);
  code.emitBrFalse(1, done);
  code.emitI32Const(3, 42);
  code.bind(done);
  code.emitRet(3);
  code.patchLabels();
  body.code = code.takeCode();

  std::vector<ModuleImage> images{std::move(image)};
  LoadedProgram program;
  std::string error;
  REQUIRE_MESSAGE(test::loadPinnedFixtures(images, program, &error), error);
  const auto result = exec(program, FuncRef{0, 0});
  REQUIRE_MESSAGE(!result.trapped, result.trapMsg);
  CHECK(result.value == (present ? 42 : 0));
}

// spec: VM-LOAD-006(3), VM-LOAD-007
TEST_CASE("Module loader - ordinary callable imports preserve table ordinals") {
  for (const bool reverse : {false, true}) {
    CAPTURE(reverse);
    auto images = rmodOrdinaryImportCall();
    if (reverse)
      std::reverse(images.begin(), images.end());
    const auto callerIndex = reverse ? 1u : 0u;
    const auto libraryIndex = reverse ? 0u : 1u;

    LoadedProgram program;
    std::string error;
    INFO(error);
    REQUIRE(test::loadPinnedFixtures(images, program, &error));
    REQUIRE(images[callerIndex].imports.size() == 1);
    CHECK(images[callerIndex].imports[0].kind == ModuleSymbolKind::Func);
    REQUIRE(program.modules[callerIndex].resolvedFuncImports.size() == 1);
    const auto target = program.modules[callerIndex].resolvedFuncImports[0];
    CHECK(target.moduleIndex == libraryIndex);
    CHECK(target.funcIndex == 0);

    uint32_t pc = 0;
    DecodedInst call{};
    DecodeError decodeError{};
    REQUIRE(decodeInst(
        images[callerIndex].functions[0].code, pc, call, decodeError));
    REQUIRE(call.op == Op::CALL_IMPORT_WINDOW);
    CHECK(call.a == 0);

    const auto result = exec(
        program, FuncRef{static_cast<uint16_t>(callerIndex), 0});
    INFO(result.trapMsg);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 42);
  }
}

// spec: VM-LOAD-006(2)
TEST_CASE("Module loader - ordinary instance imports add the physical receiver") {
  for (const bool reverse : {false, true}) {
    CAPTURE(reverse);
    auto images = rmodOrdinaryImportCall(true);
    if (reverse)
      std::reverse(images.begin(), images.end());
    const auto callerIndex = reverse ? 1u : 0u;
    const auto libraryIndex = reverse ? 0u : 1u;

    LoadedProgram program;
    std::string error;
    INFO(error);
    REQUIRE(test::loadPinnedFixtures(images, program, &error));
    REQUIRE(images[callerIndex].imports.size() == 2);
    const auto& import = images[callerIndex].imports[0];
    REQUIRE(import.kind == ModuleSymbolKind::Func);
    REQUIRE(import.sigIndex < images[callerIndex].funcSigs.size());
    CHECK(images[callerIndex].funcSigs[import.sigIndex].argCount == 1);
    REQUIRE(program.modules[callerIndex].resolvedFuncImports.size() == 2);
    const auto target = program.modules[callerIndex].resolvedFuncImports[0];
    CHECK(target.moduleIndex == libraryIndex);
    CHECK(target.funcIndex == 0);

    const auto result = exec(
        program, FuncRef{static_cast<uint16_t>(callerIndex), 0});
    INFO(result.trapMsg);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 42);
  }
}

TEST_CASE("Module loader - closed interface dispatch rejects an incompatible imported base method") {
  SUBCASE("matching imported implementation loads") {
    auto images = rmodClosedInterfaceDispatchImport();
    LoadedProgram program;
    std::string error;
    INFO(error);
    REQUIRE(test::loadPinnedFixtures(images, program, &error));
  }

  SUBCASE("ABI-compatible transport shape cannot replace the exact slot signature") {
    auto images = rmodClosedInterfaceDispatchImport();
    auto &method = images[0]
        .rmodDispatchTables[0]
        .interfaces[0]
        .methods[0];
    method = RmodDispatchTarget{
        RmodDispatchTargetKind::Imported, 3};

    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error ==
          "vm.load: closed interface dispatch signature mismatch");
  }

  SUBCASE("virtual dispatch enforces the same exact slot signature") {
    auto images = rmodClosedInterfaceDispatchImport();
    images[0].rmodDispatchTables[0].vtable[0] =
        RmodDispatchTarget{
            RmodDispatchTargetKind::Imported, 3};

    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: closed vtable signature mismatch");
  }
}

// spec: VM-GEN-005(2)
TEST_CASE("Module loader - cross-module template calls use imports") {
  for (const bool reverse : {false, true}) {
    CAPTURE(reverse);
    auto images = rmodCrossModuleTemplateCall();
    if (reverse)
      std::reverse(images.begin(), images.end());
    const auto callerIndex = reverse ? 1u : 0u;
    const auto libraryIndex = reverse ? 0u : 1u;

    LoadedProgram program;
    std::string error;
    INFO(error);
    REQUIRE(test::loadPinnedFixtures(images, program, &error));
    REQUIRE(images[callerIndex].functions.size() == 1);

    uint32_t pc = 7;
    DecodedInst call{};
    DecodeError decodeError{};
    REQUIRE(decodeInst(
        images[callerIndex].functions[0].code, pc, call, decodeError));
    REQUIRE(call.op == Op::CALL_IMPORT);
    REQUIRE(call.a < images[callerIndex].imports.size());
    REQUIRE(call.a < program.modules[callerIndex].resolvedFuncImports.size());
    const auto target =
        program.modules[callerIndex].resolvedFuncImports[call.a];
    CHECK(target.moduleIndex == libraryIndex);
    REQUIRE(target.funcIndex < images[libraryIndex].functions.size());
    CHECK(images[libraryIndex].functions[target.funcIndex].name == "identity");

    const auto result = exec(
        program, FuncRef{static_cast<uint16_t>(callerIndex), 0});
    INFO(result.trapMsg);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 42);
  }
}

// spec: VM-GEN-005(2), VM-LOAD-007
TEST_CASE("Module loader - imported rmod instance templates are load-order independent") {
  for (const bool reverse : {false, true}) {
    CAPTURE(reverse);
    auto images = rmodCrossModuleTaskGetCall();
    if (reverse)
      std::reverse(images.begin(), images.end());
    const auto callerIndex = reverse ? 1u : 0u;
    const auto libraryIndex = reverse ? 0u : 1u;

    LoadedProgram program;
    std::string error;
    INFO(error);
    REQUIRE(test::loadPinnedFixtures(images, program, &error));
    REQUIRE(images[callerIndex].functions.size() == 2);

    uint32_t mainPc = 7;
    DecodedInst mainCall{};
    DecodeError decodeError{};
    REQUIRE(decodeInst(
        images[callerIndex].functions[0].code,
        mainPc,
        mainCall,
        decodeError));
    REQUIRE(mainCall.op == Op::CALL);
    CHECK(mainCall.a == 1);

    uint32_t readPc = 0;
    DecodedInst getCall{};
    bool foundGetCall = false;
    while (readPc < images[callerIndex].functions[1].code.size()) {
      REQUIRE(decodeInst(
          images[callerIndex].functions[1].code,
          readPc,
          getCall,
          decodeError));
      if (getCall.op == Op::CALL || getCall.op == Op::CALL_IMPORT) {
        foundGetCall = true;
        break;
      }
    }
    REQUIRE(foundGetCall);
    REQUIRE(getCall.op == Op::CALL_IMPORT);
    REQUIRE(getCall.a <
            program.modules[callerIndex].resolvedFuncImports.size());
    const auto target =
        program.modules[callerIndex].resolvedFuncImports[getCall.a];
    CHECK(target.moduleIndex == libraryIndex);
    REQUIRE(target.funcIndex < images[libraryIndex].functions.size());
    CHECK(getCall.a != target.funcIndex);
    CHECK(images[libraryIndex].functions[target.funcIndex].name == "get");

    const auto result = exec(
        program, FuncRef{static_cast<uint16_t>(callerIndex), 0});
    INFO(result.trapMsg);
    CHECK_FALSE(result.trapped);
    CHECK(result.value == 42);
  }
}

// spec: VM-GEN-003(2), VM-GEN-005(2), VM-CONF-003(1)
TEST_CASE("Module loader - missing foreign callable providers fail cleanly") {
  auto images = rmodCrossModuleTemplateCall();
  images.pop_back();

  LoadedProgram program;
  std::string error;
  CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
  CHECK(error == "vm.load: imported module missing: generic.library");
  CHECK(images[0].imports.empty());
  CHECK(images[0].funcSigs.empty());
  CHECK(images[0].functions.size() == 1);
}

// spec: VM-GEN-003(2), VM-CONF-003(3)
TEST_CASE("Module loader - failed foreign call stamping rolls back imports") {
  auto images = rmodCrossModuleTaskGetCall();
  // Fail during stamping, after a function has been appended. A malformed
  // type patch would now be refused at admission, before rollback is needed.
  RmodBodyRelocationSite invalidRelocation{};
  invalidRelocation.kind = RmodBodyRelocationKind::CallableIndex;
  invalidRelocation.destination = RmodOperandLocation{0, 1};
  images[0].rmodTemplates[0].body.relocations.push_back(invalidRelocation);

  LoadedProgram program;
  std::string error;
  CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
  CHECK(error == "vm.load: template callable relocation is invalid");
  CHECK(images[0].imports.size() == images[0].rmodImports.size());
  CHECK(images[0].funcSigs.empty());
  CHECK(images[0].functions.size() == 1);
  REQUIRE(images[1].functions.size() == 1);
  CHECK(images[1].functions[0].name == "provider_padding");
  REQUIRE(program.modules.size() == 2);
  CHECK(program.modules[0].resolvedFuncImports.size() ==
        images[0].rmodImports.size());
}

// spec: VM-LOAD-008(2), RMOD-SECTIONS-001(1)
TEST_CASE("Module loader - portable field defaults require empty record providers") {
  auto image = rmodTypeModule(false, true);
  auto& ownerLayout = image.rmodTypeLayouts[0];
  ownerLayout.size = 8;
  ownerLayout.fields = {RmodModuleFieldLayout{4, 4, 4, true, false, 1}};
  ownerLayout.referenceOffsets = {4};
  auto& emptyLayout = image.rmodTypeLayouts[1];
  emptyLayout.kind = RmodModuleLayoutKind::HeapObject;
  emptyLayout.isRecord = true;
  emptyLayout.headerSize = 4;
  emptyLayout.size = 4;
  emptyLayout.referenceOffsets.clear();
  RmodExportedField field{};
  field.nameSid = 5;
  field.type.kind = RmodTypeReferenceKind::Closed;
  field.type.closedType = RmodClosedTypeUse{1, RmodNullability::NonNullable};
  field.storage = RmodCompilerValueKind::Reference;
  image.rmodExportedTypes[0].fields = {field};
  RmodTypeContractFingerprint ordinary{};
  std::string error;
  REQUIRE(rebuildRmodTypeContractFingerprint(image, image.rmodExportedTypes[0], ordinary, &error));
  RmodTypeReference record{};
  record.kind = RmodTypeReferenceKind::Closed;
  record.closedType = RmodClosedTypeUse{4, RmodNullability::NonNullable};
  image.rmodExportedTypes[0].fields[0].defaultRecord = record;
  RmodTypeContractFingerprint portable{};
  REQUIRE(rebuildRmodTypeContractFingerprint(image, image.rmodExportedTypes[0], portable, &error));
  CHECK((ordinary.a != portable.a || ordinary.b != portable.b || ordinary.c != portable.c || ordinary.d != portable.d));
  image.rmodExportedTypes[0].fingerprint = portable;
  SUBCASE("a valid default links without executing a constructor") {
    LoadedProgram program;
    INFO(error);
    std::vector<ModuleImage> images{image};
    REQUIRE(test::loadPinnedFixtures(images, program, &error));
  }
  SUBCASE("a class is not an empty record default") {
    image.rmodTypeLayouts[1].isRecord = false;
    LoadedProgram program;
    std::vector<ModuleImage> images{image};
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: field default target is not an empty record");
  }
  SUBCASE("a missing provider cannot supply the default") {
    image.rmodTypeLayouts.pop_back();
    LoadedProgram program;
    std::vector<ModuleImage> images{image};
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: field default empty record provider was not found");
  }
  SUBCASE("a nullable default is not construction metadata") {
    image.rmodExportedTypes[0].fields[0].defaultRecord->closedType.nullability = RmodNullability::Nullable;
    LoadedProgram program;
    std::vector<ModuleImage> images{image};
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    CHECK(error == "vm.load: field default is not a closed nonnullable record reference");
  }
}

// ---- Generic class bases across modules (VM-GEN-010) ---------------------

namespace {

// A class template's method body `name(): i32 { return 7; }`, or with `withParameter`,
// `name(x: i32): i32 { return x; }`, owned by `owner` and over its one type parameter.
RmodTemplateBody i32MethodBody(uint32_t owner, uint32_t nameSid, bool withParameter) {
  RmodTemplateBody body{};
  body.identity.ownerKind = RmodFunctionOwnerKind::Type;
  body.identity.ownerTypeIndex = owner;
  body.identity.nameSid = nameSid;
  body.identity.declarationKind = RmodSymbolDeclarationKind::InstanceMethod;
  body.genericParameters.push_back(
      RmodGenericParameterDeclaration{RmodGenericParameterOwnerKind::Type, 0});
  if (withParameter) {
    body.signature.parameters.push_back(RmodContractParameter{
        closedReference(0), RmodPassStyle::Value, RmodMutability::Immutable});
  }
  body.signature.returnType = closedReference(0);
  body.body.frame.registerCount = 1;
  body.body.frame.registers.push_back(RmodTemplateValueSlotDescriptor{
      RmodCompilerValueKind::I32, closedReference(0), RmodValueSlotRole::Ordinary});
  BytecodeBuilder code;
  if (withParameter) {
    body.body.frame.localCount = 1;
    body.body.frame.argumentCount = 1;
    body.body.frame.locals.push_back(RmodTemplateValueSlotDescriptor{
        RmodCompilerValueKind::I32, closedReference(0), RmodValueSlotRole::Ordinary});
    body.body.frame.localStorage.push_back(RmodLocalStorage{});
    code.emitLdLocal(0, 0);
  } else {
    code.emitI32Const(0, 7);
  }
  code.emitRet(0);
  body.body.code = code.takeCode();
  return body;
}

// The provider `base.library` exports a closed class Shape with one virtual method
// `area(): i32`; the consumer `base.consumer` declares `class Tagged<T> extends Shape`,
// which overrides area, stamped at i32.
std::vector<ModuleImage> importedClosedBase(bool mismatchedOverride) {
  ModuleImage provider;
  provider.moduleNameSid = 1;
  provider.stringPool = {"", "base.library", "Api", "Shape", "area"};
  provider.rmodTypes.push_back(builtIn(RmodBuiltInType::Int32));
  provider.rmodTypes.push_back(nominal(1, 2, 3));
  provider.rmodI32TypeIndex = 0;
  BytecodeBuilder areaCode;
  areaCode.emitI32Const(0, 1);
  areaCode.emitRet(0);
  VmFunction area;
  area.name = "area";
  area.regCount = 1;
  area.regTypes = {VmValueType::I32};
  area.localCount = 1;
  area.argCount = 1;
  area.localTypes = {VmValueType::Handle};
  area.code = areaCode.takeCode();
  provider.functions.push_back(area);
  RmodFunctionRecord areaRecord{};
  areaRecord.identity.ownerKind = RmodFunctionOwnerKind::Type;
  areaRecord.identity.ownerTypeIndex = 1;
  areaRecord.identity.nameSid = 4;
  areaRecord.identity.declarationKind = RmodSymbolDeclarationKind::InstanceMethod;
  areaRecord.signature.returnType = RmodClosedTypeUse{0, RmodNullability::NonNullable};
  areaRecord.body.codeSize = static_cast<uint32_t>(area.code.size());
  provider.rmodFunctions.push_back(areaRecord);
  RmodModuleTypeLayout shapeLayout{};
  shapeLayout.typeIndex = 1;
  shapeLayout.kind = RmodModuleLayoutKind::HeapObject;
  shapeLayout.headerSize = 4;
  shapeLayout.size = 4;
  shapeLayout.alignment = 4;
  provider.rmodTypeLayouts.push_back(shapeLayout);
  RmodModuleClassDispatch shapeDispatch{};
  shapeDispatch.classTypeIndex = 1;
  shapeDispatch.vtableSignatures.push_back(areaRecord.signature);
  shapeDispatch.vtable.push_back(RmodDispatchTarget{RmodDispatchTargetKind::Local, 0});
  provider.rmodDispatchTables.push_back(shapeDispatch);
  RmodExportedType shapeExport{};
  shapeExport.identity = namespaceTypeIdentity(1, 2, 3, 0);
  shapeExport.nominalTypeIndex = 1;
  shapeExport.bodyIndex = 1;
  shapeExport.kind = RmodExportedTypeKind::Class;
  provider.rmodExportedTypes.push_back(shapeExport);

  ModuleImage consumer;
  consumer.moduleNameSid = 1;
  consumer.stringPool = {"", "base.consumer", "Api", "Tagged", "area", "base.library", "Shape"};
  consumer.rmodTypes.push_back(builtIn(RmodBuiltInType::Int32));
  consumer.rmodTypes.push_back(nominal(5, 2, 6));
  auto tagged = nominal(1, 2, 3);
  tagged.genericArity = 1;
  consumer.rmodTypes.push_back(tagged);
  consumer.rmodI32TypeIndex = 0;
  RmodImport shapeImport{};
  shapeImport.kind = RmodImportKind::Type;
  shapeImport.target = namespaceTypeIdentity(5, 2, 6, 0);
  shapeImport.expectedTypeIndex = 1;
  consumer.rmodImports.push_back(shapeImport);

  auto body = i32MethodBody(2, 4, mismatchedOverride);
  RmodInstantiationRequest areaRequest{};
  areaRequest.callableTarget = body.identity;
  areaRequest.typeArguments.push_back(typeParameterReference());
  consumer.rmodInstantiations.push_back(areaRequest);
  RmodTypeTemplateDefinition templ{};
  templ.kind = RmodTypeTemplateKind::Class;
  templ.identityTypeIndex = 2;
  templ.genericParameters.push_back(
      RmodGenericParameterDeclaration{RmodGenericParameterOwnerKind::Type, 0});
  templ.baseType = closedReference(1);
  templ.layout.headerSize = 4;
  templ.layout.minimumAlignment = 4;
  RmodTypeTemplateClassMethod method{};
  method.identity = body.identity;
  method.genericParameters = body.genericParameters;
  method.signature = body.signature;
  method.bodyDefinition = body.identity;
  templ.methods.push_back(method);
  RmodCallableBindingRecipe recipe{};
  recipe.kind = RmodCallableBindingKind::Template;
  recipe.instantiationIndex = 0;
  templ.vtable.push_back(RmodTypeTemplateVTableEntry{0, body.signature, recipe});
  consumer.rmodTemplates.push_back(std::move(body));
  consumer.rmodTypeTemplates.push_back(std::move(templ));
  RmodInstantiationRequest root{};
  root.targetKind = RmodInstantiationTargetKind::Type;
  root.typeTargetIndex = 2;
  root.typeArguments.push_back(closedReference(0));
  consumer.rmodInstantiations.push_back(root);
  consumer.rmodInstantiationRoots = {1};
  stampTypeImportFingerprint(consumer, 0, provider, 0);
  return {std::move(consumer), std::move(provider)};
}

// The provider `base.library` exports `class Node<T> { value: T; get(x: T): T }`; the
// consumer declares `class Leaf<T> extends Node<T> { tag: i32 }`, inheriting get, stamped
// at i32.
std::vector<ModuleImage> importedGenericBase() {
  const auto parameter = typeParameterReference();
  RmodContractSignature identity{};
  identity.parameters.push_back(RmodContractParameter{parameter, RmodPassStyle::Value, RmodMutability::Immutable});
  identity.returnType = parameter;
  const RmodGenericParameterDeclaration t{RmodGenericParameterOwnerKind::Type, 0};

  ModuleImage provider;
  provider.moduleNameSid = 1;
  provider.stringPool = {"", "base.library", "Api", "Node", "get", "value"};
  provider.rmodTypes.push_back(builtIn(RmodBuiltInType::Int32));
  auto node = nominal(1, 2, 3);
  node.genericArity = 1;
  provider.rmodTypes.push_back(node);
  provider.rmodTypes.push_back(builtIn(RmodBuiltInType::Object));
  provider.rmodI32TypeIndex = 0;
  RmodTemplateBody get{};
  get.identity.ownerKind = RmodFunctionOwnerKind::Type;
  get.identity.ownerTypeIndex = 1;
  get.identity.nameSid = 4;
  get.identity.declarationKind = RmodSymbolDeclarationKind::InstanceMethod;
  get.genericParameters.push_back(t);
  get.signature = identity;
  get.body.frame.registerCount = 1;
  get.body.frame.localCount = 1;
  get.body.frame.argumentCount = 1;
  get.body.frame.registers.push_back(RmodTemplateValueSlotDescriptor{
      RmodCompilerValueKind::Handle, parameter, RmodValueSlotRole::GenericAbi});
  get.body.frame.locals.push_back(RmodTemplateValueSlotDescriptor{
      RmodCompilerValueKind::Handle, parameter, RmodValueSlotRole::GenericAbi});
  get.body.frame.localStorage.push_back(RmodLocalStorage{});
  BytecodeBuilder getCode;
  getCode.emitLdLocal(0, 0);
  getCode.emitRet(0);
  get.body.code = getCode.takeCode();
  RmodInstantiationRequest getRequest{};
  getRequest.callableTarget = get.identity;
  getRequest.typeArguments.push_back(parameter);
  provider.rmodInstantiations.push_back(getRequest);
  RmodTypeTemplateDefinition nodeTemplate{};
  nodeTemplate.kind = RmodTypeTemplateKind::Class;
  nodeTemplate.identityTypeIndex = 1;
  nodeTemplate.genericParameters.push_back(t);
  nodeTemplate.baseType = closedReference(2);
  nodeTemplate.layout.headerSize = 4;
  nodeTemplate.layout.minimumAlignment = 4;
  nodeTemplate.layout.fields.push_back(RmodTypeTemplateField{0, 5, parameter, RmodCompilerValueKind::Handle, true});
  RmodTypeTemplateClassMethod getMethod{};
  getMethod.identity = get.identity;
  getMethod.genericParameters = get.genericParameters;
  getMethod.signature = identity;
  getMethod.bodyDefinition = get.identity;
  nodeTemplate.methods.push_back(getMethod);
  RmodCallableBindingRecipe getRecipe{};
  getRecipe.kind = RmodCallableBindingKind::Template;
  getRecipe.instantiationIndex = 0;
  nodeTemplate.vtable.push_back(RmodTypeTemplateVTableEntry{0, identity, getRecipe});
  provider.rmodTemplates.push_back(std::move(get));
  provider.rmodTypeTemplates.push_back(std::move(nodeTemplate));
  RmodExportedType nodeExport{};
  nodeExport.identity = namespaceTypeIdentity(1, 2, 3, 1);
  nodeExport.nominalTypeIndex = 1;
  nodeExport.bodyIsTemplate = true;
  nodeExport.bodyIndex = 0;
  nodeExport.kind = RmodExportedTypeKind::Class;
  provider.rmodExportedTypes.push_back(nodeExport);

  ModuleImage consumer;
  consumer.moduleNameSid = 1;
  consumer.stringPool = {"", "base.consumer", "Api", "Leaf", "tag", "base.library", "Node"};
  consumer.rmodTypes.push_back(builtIn(RmodBuiltInType::Int32));
  auto importedNode = nominal(5, 2, 6);
  importedNode.genericArity = 1;
  consumer.rmodTypes.push_back(importedNode);
  auto leaf = nominal(1, 2, 3);
  leaf.genericArity = 1;
  consumer.rmodTypes.push_back(leaf);
  consumer.rmodI32TypeIndex = 0;
  RmodImport nodeImport{};
  nodeImport.kind = RmodImportKind::Type;
  nodeImport.target = namespaceTypeIdentity(5, 2, 6, 1);
  nodeImport.expectedTypeIndex = 1;
  consumer.rmodImports.push_back(nodeImport);
  RmodTypeTemplateDefinition leafTemplate{};
  leafTemplate.kind = RmodTypeTemplateKind::Class;
  leafTemplate.identityTypeIndex = 2;
  leafTemplate.genericParameters.push_back(t);
  leafTemplate.baseType = constructedReference(1, {parameter});
  leafTemplate.layout.headerSize = 4;
  leafTemplate.layout.minimumAlignment = 4;
  leafTemplate.layout.fields.push_back(RmodTypeTemplateField{0, 4, closedReference(0), RmodCompilerValueKind::I32, true});
  RmodCallableBindingRecipe inherited{};
  inherited.kind = RmodCallableBindingKind::Inherited;
  leafTemplate.vtable.push_back(RmodTypeTemplateVTableEntry{0, identity, inherited});
  consumer.rmodTypeTemplates.push_back(std::move(leafTemplate));
  RmodInstantiationRequest root{};
  root.targetKind = RmodInstantiationTargetKind::Type;
  root.typeTargetIndex = 2;
  root.typeArguments.push_back(closedReference(0));
  consumer.rmodInstantiations.push_back(root);
  consumer.rmodInstantiationRoots = {0};
  stampTypeImportFingerprint(consumer, 0, provider, 0);
  return {std::move(consumer), std::move(provider)};
}

} // namespace

// Note 14, item 30: a template's override of an imported closed base's slot keeps the
// slot's signature; loaded in either module order.
// spec: VM-GEN-010(6)
TEST_CASE("an override of an imported closed base's slot must keep its signature") {
  for (const bool mismatched : {false, true}) {
    for (const bool reverse : {false, true}) {
      CAPTURE(mismatched);
      CAPTURE(reverse);
      auto images = importedClosedBase(mismatched);
      if (reverse)
        std::reverse(images.begin(), images.end());
      LoadedProgram program;
      std::string error;
      const auto loaded = test::loadPinnedFixtures(images, program, &error);
      INFO(error);
      CHECK(loaded == !mismatched);
      if (mismatched)
        CHECK(error == "vm.load: Class vtable slot does not match its base slot");
    }
  }
}

// The base in one module and the derived class in another, loaded in either order.
// spec: VM-GEN-010(1), VM-GEN-010(5)
TEST_CASE("a Leaf over an imported Node stamps across modules in either order") {
  for (const bool reverse : {false, true}) {
    CAPTURE(reverse);
    auto images = importedGenericBase();
    if (reverse)
      std::reverse(images.begin(), images.end());
    const auto consumerIndex = reverse ? 1u : 0u;
    const auto providerIndex = reverse ? 0u : 1u;
    LoadedProgram program;
    std::string error;
    INFO(error);
    REQUIRE(test::loadPinnedFixtures(images, program, &error));
    const auto leafId = program.modules[consumerIndex].rmodInstantiationTypeRuntimeIds[0];
    REQUIRE(leafId != 0);
    const auto& leaf = program.runtimeClasses[leafId];
    REQUIRE(leaf.isValid);
    const auto nodeId = leaf.baseTypeId;
    REQUIRE(program.runtimeClasses[nodeId].isValid);
    REQUIRE(leaf.fields.size() == 2);
    CHECK(leaf.fields[0].name == "value");
    CHECK(leaf.fields[0].typeId == program.i32TypeId);
    CHECK(leaf.fields[1].name == "tag");
    REQUIRE(program.classVtables[leafId].vtable.size() == 1);
    CHECK(program.classVtables[leafId].vtable == program.classVtables[nodeId].vtable);
    CHECK(program.classVtables[leafId].vtable[0].moduleIndex == providerIndex);
  }
}

namespace {

RmodModuleFieldLayout classField(uint32_t offset, uint32_t size, uint32_t typeIndex, bool isReference = false) {
  RmodModuleFieldLayout field{};
  field.offset = offset;
  field.size = size;
  field.alignment = 4;
  field.isReference = isReference;
  field.typeIndex = typeIndex;
  return field;
}

RmodModuleTypeLayout classLayout(uint32_t typeIndex, uint32_t headerSize, std::vector<RmodModuleFieldLayout> fields) {
  RmodModuleTypeLayout layout{};
  layout.typeIndex = typeIndex;
  layout.kind = RmodModuleLayoutKind::HeapObject;
  layout.headerSize = headerSize;
  layout.size = headerSize;
  layout.alignment = 4;
  for (const auto& field : fields) {
    layout.size = field.offset + field.size;
    if (field.isReference)
      layout.referenceOffsets.push_back(field.offset);
  }
  layout.fields = std::move(fields);
  return layout;
}

// Type indices shared by both modules of importedClosedClassBase.
constexpr uint32_t kBaseI32 = 0;
constexpr uint32_t kBaseString = 1;
constexpr uint32_t kBaseF32 = 2;
constexpr uint32_t kBaseShape = 3;
constexpr uint32_t kBaseSquare = 4;

// The provider `base.library` exports the closed class `Shape { id: i32; name: string }`; the
// consumer `base.consumer` declares the closed class `Square extends Shape` with `square`,
// or no layout at all.
std::vector<ModuleImage> importedClosedClassBase(std::optional<RmodModuleTypeLayout> square) {
  ModuleImage provider;
  provider.moduleNameSid = 1;
  provider.stringPool = {"", "base.library", "Api", "Shape"};
  provider.rmodTypes = {builtIn(RmodBuiltInType::Int32), builtIn(RmodBuiltInType::String),
                        builtIn(RmodBuiltInType::Float32), nominal(1, 2, 3)};
  provider.rmodI32TypeIndex = kBaseI32;
  provider.rmodTypeLayouts.push_back(classLayout(
      kBaseShape, 4, {classField(4, 4, kBaseI32), classField(8, 4, kBaseString, true)}));
  RmodModuleClassDispatch shapeDispatch{};
  shapeDispatch.classTypeIndex = kBaseShape;
  provider.rmodDispatchTables.push_back(shapeDispatch);
  RmodExportedType shapeExport{};
  shapeExport.identity = namespaceTypeIdentity(1, 2, 3, 0);
  shapeExport.nominalTypeIndex = kBaseShape;
  shapeExport.bodyIndex = kBaseShape;
  shapeExport.kind = RmodExportedTypeKind::Class;
  provider.rmodExportedTypes.push_back(shapeExport);

  ModuleImage consumer;
  consumer.moduleNameSid = 1;
  consumer.stringPool = {"", "base.consumer", "Api", "Square", "base.library", "Shape"};
  consumer.rmodTypes = {builtIn(RmodBuiltInType::Int32), builtIn(RmodBuiltInType::String),
                        builtIn(RmodBuiltInType::Float32), nominal(4, 2, 5), nominal(1, 2, 3)};
  consumer.rmodI32TypeIndex = kBaseI32;
  RmodImport shapeImport{};
  shapeImport.kind = RmodImportKind::Type;
  shapeImport.target = namespaceTypeIdentity(4, 2, 5, 0);
  shapeImport.expectedTypeIndex = kBaseShape;
  consumer.rmodImports.push_back(shapeImport);
  if (square)
    consumer.rmodTypeLayouts.push_back(std::move(*square));
  RmodModuleClassDispatch squareDispatch{};
  squareDispatch.classTypeIndex = kBaseSquare;
  squareDispatch.baseTypeIndex = kBaseShape;
  consumer.rmodDispatchTables.push_back(squareDispatch);
  stampTypeImportFingerprint(consumer, 0, provider, 0);
  return {std::move(consumer), std::move(provider)};
}

} // namespace

// A closed class over an imported, non-generic base begins with that base's layout, in either
// load order: code compiled against the base reads the derived object through it.
// spec: VM-LAYOUT-004(5)
TEST_CASE("a closed class over an imported closed base must begin with the base's layout") {
  struct Case {
    const char* name;
    std::optional<RmodModuleTypeLayout> square;
    bool loads;
  };
  const auto id = classField(4, 4, kBaseI32);
  const auto name = classField(8, 4, kBaseString, true);
  const auto side = classField(12, 4, kBaseI32);
  const std::vector<Case> cases{
      {"the base's fields, then its own", classLayout(kBaseSquare, 4, {id, name, side}), true},
      {"the base's fields alone", classLayout(kBaseSquare, 4, {id, name}), true},
      {"an inherited field with no recorded type",
       classLayout(kBaseSquare, 4, {classField(4, 4, kRmodNoFieldType), name, side}), false},
      {"a base field missing at the end", classLayout(kBaseSquare, 4, {id}), false},
      {"no fields", classLayout(kBaseSquare, 4, {}), false},
      {"the base's fields in another order",
       classLayout(kBaseSquare, 4, {classField(4, 4, kBaseString, true), classField(8, 4, kBaseI32), side}), false},
      {"a scalar where the base holds a reference",
       classLayout(kBaseSquare, 4, {id, classField(8, 4, kBaseI32), side}), false},
      {"an inherited field at another type",
       classLayout(kBaseSquare, 4, {classField(4, 4, kBaseF32), name, side}), false},
      {"another header", classLayout(kBaseSquare, 8, {classField(8, 4, kBaseI32), classField(12, 4, kBaseString, true)}),
       false},
      {"no layout", std::nullopt, false},
  };
  for (const auto& item : cases) {
    for (const bool reverse : {false, true}) {
      CAPTURE(std::string(item.name));
      CAPTURE(reverse);
      auto images = importedClosedClassBase(item.square);
      if (reverse)
        std::reverse(images.begin(), images.end());
      LoadedProgram program;
      std::string error;
      const auto loaded = test::loadPinnedFixtures(images, program, &error);
      INFO(error);
      CHECK(loaded == item.loads);
      if (!item.loads)
        CHECK(error == "vm.load: class 'Square' of module 'base.consumer' does not begin with the layout of its base "
                       "class 'Shape'");
    }
  }
}

// An importer that also lays out its base cannot give the base's fields other types and
// match those instead, whichever module loads last.
// spec: VM-LAYOUT-004(6)
TEST_CASE("modules that lay out one class must agree on its fields") {
  const auto name = classField(8, 4, kBaseString, true);
  for (const uint32_t idType : {kBaseI32, kBaseF32}) {
    for (const bool reverse : {false, true}) {
      CAPTURE(idType);
      CAPTURE(reverse);
      const auto id = classField(4, 4, idType);
      auto images = importedClosedClassBase(classLayout(kBaseSquare, 4, {id, name}));
      images[0].rmodTypeLayouts.insert(images[0].rmodTypeLayouts.begin(), classLayout(kBaseShape, 4, {id, name}));
      if (reverse)
        std::reverse(images.begin(), images.end());
      LoadedProgram program;
      std::string error;
      const auto loaded = test::loadPinnedFixtures(images, program, &error);
      INFO(error);
      CHECK(loaded == (idType == kBaseI32));
      if (idType != kBaseI32)
        CHECK(error.starts_with("vm.load: heap layout fields mismatch for runtime type t#"));
    }
  }
}
