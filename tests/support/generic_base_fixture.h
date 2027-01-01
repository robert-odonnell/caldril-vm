#pragma once
// The generic-base fixture (VM-GEN-010) shared by
// tests/portable/generic_base_tests.cpp and tests/native/generic_base_store_tests.cpp:
// `class Node<T> { value: T; get(x: T): T }` and `class Leaf<T> extends Node<T> { tag: i32 }`,
// stamped at f64 by a Leaf<f64> root.
#include <optional>
#include <string>
#include <vector>
#include "runtime/vm/module_image.h"
#include "support/bytecode_builder.h"

namespace caldril::vm::test::generic_base {


enum : uint32_t {
  kI32 = 0,
  kF64 = 1,
  kObject = 2,
  kNode = 3,
  kLeaf = 4,
  kMarker = 5,
  kOther = 6,
};

enum : uint32_t {
  sEmpty,
  sModule,
  sApi,
  sNode,
  sLeaf,
  sValue,
  sTag,
  sGet,
  sMarker,
  sOther,
  sRead,
};

// Instantiation requests.
enum : uint32_t {
  rNodeGet = 0,
  rLeafGet = 1,
  rLeafRoot = 2,
  rFirstFree = 3,
};

inline const RmodGenericParameterDeclaration kT{RmodGenericParameterOwnerKind::Type, 0};

inline RmodTypeRecord builtIn(RmodBuiltInType kind) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::BuiltIn;
  type.builtInKind = kind;
  return type;
}

inline RmodTypeRecord genericNominal(uint32_t nameSid) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::Nominal;
  type.moduleIdentitySid = sModule;
  type.namespacePath = {sApi};
  type.nameSid = nameSid;
  type.genericArity = 1;
  return type;
}

inline RmodTypeReference closed(uint32_t typeIndex) {
  RmodTypeReference reference{};
  reference.kind = RmodTypeReferenceKind::Closed;
  reference.closedType = RmodClosedTypeUse{typeIndex, RmodNullability::NonNullable};
  return reference;
}

inline RmodTypeReference parameter() {
  RmodTypeReference reference{};
  reference.kind = RmodTypeReferenceKind::GenericParameter;
  reference.genericOwner = RmodGenericParameterOwnerKind::Type;
  reference.genericOrdinal = 0;
  reference.nullability = RmodNullability::NonNullable;
  return reference;
}

inline RmodTypeReference constructed(uint32_t definition, std::vector<RmodTypeReference> arguments) {
  RmodTypeReference reference{};
  reference.kind = RmodTypeReferenceKind::Constructed;
  reference.definitionTypeIndex = definition;
  reference.components = std::move(arguments);
  reference.nullability = RmodNullability::NonNullable;
  return reference;
}

inline RmodFunctionIdentity method(uint32_t ownerTypeIndex, uint32_t nameSid) {
  RmodFunctionIdentity identity{};
  identity.ownerKind = RmodFunctionOwnerKind::Type;
  identity.ownerTypeIndex = ownerTypeIndex;
  identity.nameSid = nameSid;
  identity.declarationKind = RmodSymbolDeclarationKind::InstanceMethod;
  return identity;
}

inline RmodContractSignature identitySignature(const RmodTypeReference& type) {
  RmodContractSignature signature{};
  signature.parameters.push_back(
      RmodContractParameter{type, RmodPassStyle::Value, RmodMutability::Immutable});
  signature.returnType = type;
  return signature;
}

// get(x: T): T { return x; }, owned by a class template.
inline RmodTemplateBody identityBody(const RmodFunctionIdentity& identity) {
  RmodTemplateBody body{};
  body.identity = identity;
  body.genericParameters.push_back(kT);
  body.signature = identitySignature(parameter());
  body.body.frame.registerCount = 1;
  body.body.frame.localCount = 1;
  body.body.frame.argumentCount = 1;
  body.body.frame.registers.push_back(RmodTemplateValueSlotDescriptor{
      RmodCompilerValueKind::Handle, parameter(), RmodValueSlotRole::GenericAbi});
  body.body.frame.locals.push_back(RmodTemplateValueSlotDescriptor{
      RmodCompilerValueKind::Handle, parameter(), RmodValueSlotRole::GenericAbi});
  body.body.frame.localStorage.push_back(RmodLocalStorage{});
  BytecodeBuilder code;
  code.emitLdLocal(0, 0);
  code.emitRet(0);
  body.body.code = code.takeCode();
  return body;
}

inline RmodTypeTemplateClassMethod classMethod(const RmodFunctionIdentity& identity) {
  RmodTypeTemplateClassMethod value{};
  value.identity = identity;
  value.genericParameters.push_back(kT);
  value.signature = identitySignature(parameter());
  value.bodyDefinition = identity;
  return value;
}

inline RmodCallableBindingRecipe templateRecipe(uint32_t request) {
  RmodCallableBindingRecipe recipe{};
  recipe.kind = RmodCallableBindingKind::Template;
  recipe.instantiationIndex = request;
  return recipe;
}

inline RmodCallableBindingRecipe inheritedRecipe() {
  RmodCallableBindingRecipe recipe{};
  recipe.kind = RmodCallableBindingKind::Inherited;
  return recipe;
}

inline RmodInstantiationRequest callableRequest(const RmodFunctionIdentity& target) {
  RmodInstantiationRequest request{};
  request.targetKind = RmodInstantiationTargetKind::Callable;
  request.callableTarget = target;
  request.typeArguments.push_back(parameter());
  return request;
}

inline RmodInstantiationRequest typeRequest(uint32_t target, RmodTypeReference argument) {
  RmodInstantiationRequest request{};
  request.targetKind = RmodInstantiationTargetKind::Type;
  request.typeTargetIndex = target;
  request.typeArguments.push_back(std::move(argument));
  return request;
}

inline RmodTypeTemplateDefinition classTemplate(uint32_t identity,
                                         std::optional<RmodTypeReference> base,
                                         uint32_t fieldName,
                                         RmodTypeReference fieldType,
                                         RmodCompilerValueKind storage) {
  RmodTypeTemplateDefinition templ{};
  templ.kind = RmodTypeTemplateKind::Class;
  templ.identityTypeIndex = identity;
  templ.genericParameters.push_back(kT);
  templ.baseType = std::move(base);
  templ.layout.headerSize = 4;
  templ.layout.minimumAlignment = 4;
  templ.layout.fields.push_back(
      RmodTypeTemplateField{0, fieldName, std::move(fieldType), storage, true});
  return templ;
}

// Templates: 0 is Node, 1 is Leaf.
inline RmodTypeTemplateDefinition& nodeTemplate(ModuleImage& image) { return image.rmodTypeTemplates[0]; }
inline RmodTypeTemplateDefinition& leafTemplate(ModuleImage& image) { return image.rmodTypeTemplates[1]; }

inline ModuleImage genericBaseModule() {
  ModuleImage image;
  image.moduleNameSid = sModule;
  image.stringPool = {"", "base.module", "Api", "Node", "Leaf", "value", "tag", "get", "Marker", "Other", "read"};
  image.rmodTypes.push_back(builtIn(RmodBuiltInType::Int32));
  image.rmodTypes.push_back(builtIn(RmodBuiltInType::Float64));
  image.rmodTypes.push_back(builtIn(RmodBuiltInType::Object));
  image.rmodTypes.push_back(genericNominal(sNode));
  image.rmodTypes.push_back(genericNominal(sLeaf));
  image.rmodTypes.push_back(genericNominal(sMarker));
  image.rmodTypes.push_back(genericNominal(sOther));
  image.rmodI32TypeIndex = kI32;

  const auto nodeGet = method(kNode, sGet);
  const auto leafGet = method(kLeaf, sGet);
  image.rmodTemplates.push_back(identityBody(nodeGet));
  image.rmodTemplates.push_back(identityBody(leafGet));
  image.rmodInstantiations.push_back(callableRequest(nodeGet));
  image.rmodInstantiations.push_back(callableRequest(leafGet));
  image.rmodInstantiations.push_back(typeRequest(kLeaf, closed(kF64)));

  auto node = classTemplate(kNode, closed(kObject), sValue, parameter(), RmodCompilerValueKind::Handle);
  node.methods.push_back(classMethod(nodeGet));
  node.vtable.push_back(RmodTypeTemplateVTableEntry{0, identitySignature(parameter()), templateRecipe(rNodeGet)});
  image.rmodTypeTemplates.push_back(std::move(node));

  auto leaf = classTemplate(kLeaf, constructed(kNode, {parameter()}), sTag, closed(kI32), RmodCompilerValueKind::I32);
  leaf.vtable.push_back(RmodTypeTemplateVTableEntry{0, identitySignature(parameter()), inheritedRecipe()});
  image.rmodTypeTemplates.push_back(std::move(leaf));

  image.rmodInstantiationRoots = {rLeafRoot};
  return image;
}

// Leaf overrides get with a template of its own.
inline void overrideGet(ModuleImage& image) {
  leafTemplate(image).methods.push_back(classMethod(method(kLeaf, sGet)));
  leafTemplate(image).vtable[0].implementation = templateRecipe(rLeafGet);
}

// interface Marker<T> { get(x: T): T }, listed and dispatched by Node.
inline void addMarker(ModuleImage& image) {
  RmodTypeTemplateDefinition marker{};
  marker.kind = RmodTypeTemplateKind::Interface;
  marker.identityTypeIndex = kMarker;
  marker.genericParameters.push_back(kT);
  RmodTypeTemplateInterfaceMember member{};
  member.identity = method(kMarker, sGet);
  member.genericParameters.push_back(kT);
  member.signature = identitySignature(parameter());
  member.slot = 0;
  marker.members.push_back(std::move(member));
  image.rmodTypeTemplates.push_back(std::move(marker));

  auto& node = nodeTemplate(image);
  node.interfaces.push_back(constructed(kMarker, {parameter()}));
  RmodTypeTemplateInterfaceDispatch dispatch{};
  dispatch.interfaceType = constructed(kMarker, {parameter()});
  dispatch.signatures.push_back(identitySignature(parameter()));
  dispatch.methodsBySlot.push_back(templateRecipe(rNodeGet));
  node.interfaceDispatch.push_back(std::move(dispatch));
}

} // namespace caldril::vm::test::generic_base
