#include <doctest.h>
#include <algorithm>
#include <string>
#include <vector>
#include "runtime/vm/module_image.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"
#include "support/generic_base_fixture.h"
using namespace caldril::vm;

// Generic class bases (VM-GEN-010): a class type template whose base is a
// constructed class type. The fixture is `class Node<T> { value: T; get(x: T): T }` and
// `class Leaf<T> extends Node<T> { tag: i32 }`, stamped at f64 by a Leaf<f64> root; each test
// varies one part of it. These tests are portable: they run natively and in WASM.
using namespace caldril::vm::test::generic_base;

namespace {

struct Loaded {
  bool ok = false;
  std::string error;
  LoadedProgram program;
  uint32_t leaf = 0;
};

Loaded load(ModuleImage image) {
  Loaded result;
  std::vector<ModuleImage> images{std::move(image)};
  result.ok = test::loadPinnedFixtures(images, result.program, &result.error);
  if (result.ok && result.program.modules[0].rmodInstantiationTypeRuntimeIds.size() > rLeafRoot)
    result.leaf = result.program.modules[0].rmodInstantiationTypeRuntimeIds[rLeafRoot];
  return result;
}

} // namespace

// spec: VM-GEN-010(1), VM-GEN-010(2), VM-GEN-010(3), VM-GEN-010(4), VM-LAYOUT-004(1), VM-LAYOUT-004(4)
TEST_CASE("a Leaf over a Node is laid out after its stamped base, and lists its base's fields first") {
  auto loaded = load(genericBaseModule());
  INFO(loaded.error);
  REQUIRE(loaded.ok);
  const auto& program = loaded.program;
  const auto leafId = loaded.leaf;
  REQUIRE(leafId != 0);
  REQUIRE(runtimeTypeKind(program, leafId) == RuntimeTypeKind::Class);
  const auto& leaf = program.runtimeClasses[leafId];
  REQUIRE(leaf.isValid);
  const auto nodeId = leaf.baseTypeId;
  REQUIRE(runtimeTypeKind(program, nodeId) == RuntimeTypeKind::Class);
  REQUIRE(program.runtimeClasses[nodeId].isValid);
  CHECK(program.runtimeTypes[nodeId].displayName.find("Node") != std::string::npos);

  // The base's layout, then the class's own: value: T over two slots, then tag.
  CHECK(program.classLayouts[nodeId].fieldIsRef == std::vector<uint8_t>{1, 0});
  CHECK(program.classLayouts[leafId].fieldIsRef == std::vector<uint8_t>{1, 0, 0});
  CHECK(program.classLayouts[leafId].headerSlots == program.classLayouts[nodeId].headerSlots);
  CHECK(leaf.referenceOffsets == std::vector<uint32_t>{4});
  CHECK(leaf.size == 16);

  // The runtime field table names the inherited value at its exact type, f64.
  REQUIRE(leaf.fields.size() == 2);
  CHECK(leaf.fields[0].name == "value");
  CHECK(leaf.fields[0].offset == 4);
  CHECK(leaf.fields[0].typeId == program.f64TypeId);
  CHECK(leaf.fields[0].storage == RmodCompilerValueKind::Handle);
  CHECK(leaf.fields[1].name == "tag");
  CHECK(leaf.fields[1].offset == 12);
  CHECK(leaf.fields[1].typeId == program.i32TypeId);

  // The lookup ST_FIELD_WIDE and transfer make of a field's exact
  // type, by the payload slot's offset (wide_ops.h exactFieldType), finds the inherited one
  // (gap 2).
  const auto offset = static_cast<uint32_t>(program.classLayouts[leafId].payloadSlot(0) * sizeof(int32_t));
  const auto exact = std::find_if(leaf.fields.begin(), leaf.fields.end(),
                                  [&](const RuntimeClassTemplateField& field) { return field.offset == offset; });
  REQUIRE(exact != leaf.fields.end());
  CHECK(exact->typeId == program.f64TypeId);

  // The subtype chain a TYPE_TEST walks (VM-LAYOUT-008(3)) goes through Node<f64>.
  CHECK(program.classVtables[leafId].baseTypeId == nodeId);
}

// spec: VM-GEN-010(2), VM-LAYOUT-004(1)
TEST_CASE("a Leaf over a Node stamped at a class argument keeps the base's prefix") {
  auto image = genericBaseModule();
  image.rmodInstantiations[rLeafRoot].typeArguments = {constructed(kNode, {closed(kF64)})};
  auto loaded = load(std::move(image));
  INFO(loaded.error);
  REQUIRE(loaded.ok);
  const auto& program = loaded.program;
  const auto& leaf = program.runtimeClasses[loaded.leaf];
  REQUIRE(leaf.fields.size() == 2);
  CHECK(runtimeTypeKind(program, leaf.fields[0].typeId) == RuntimeTypeKind::Class);
  CHECK(program.classLayouts[loaded.leaf].fieldIsRef == std::vector<uint8_t>{1, 0, 0});
  CHECK(leaf.referenceOffsets == std::vector<uint32_t>{4});
}

// spec: VM-GEN-010(5), VM-GEN-010(6)
TEST_CASE("an Inherited recipe binds the base's slot, and an override replaces it") {
  SUBCASE("inherited") {
    auto loaded = load(genericBaseModule());
    INFO(loaded.error);
    REQUIRE(loaded.ok);
    const auto& program = loaded.program;
    const auto nodeId = program.runtimeClasses[loaded.leaf].baseTypeId;
    REQUIRE(program.classVtables[nodeId].vtable.size() == 1);
    CHECK(program.classVtables[loaded.leaf].vtable == program.classVtables[nodeId].vtable);
    REQUIRE(program.classVtables[loaded.leaf].vtableSignatures.size() == 1);
    const auto& signature = program.classVtables[loaded.leaf].vtableSignatures[0];
    CHECK(signature.parameterTypeIds == std::vector<uint32_t>{program.f64TypeId});
    CHECK(signature.returnTypeId == program.f64TypeId);
    CHECK(signature == program.classVtables[nodeId].vtableSignatures[0]);
  }
  SUBCASE("overridden") {
    auto image = genericBaseModule();
    overrideGet(image);
    auto loaded = load(std::move(image));
    INFO(loaded.error);
    REQUIRE(loaded.ok);
    const auto& program = loaded.program;
    const auto nodeId = program.runtimeClasses[loaded.leaf].baseTypeId;
    REQUIRE(program.classVtables[loaded.leaf].vtable.size() == 1);
    CHECK(program.classVtables[loaded.leaf].vtable[0] != program.classVtables[nodeId].vtable[0]);
    CHECK(program.runtimeClasses[loaded.leaf].methods ==
          std::vector<FuncRef>{program.classVtables[loaded.leaf].vtable[0]});
  }
}

// spec: VM-GEN-010(5)
TEST_CASE("an Inherited recipe needs a base slot") {
  SUBCASE("past the base's vtable") {
    auto image = genericBaseModule();
    leafTemplate(image).vtable.push_back(
        RmodTypeTemplateVTableEntry{1, identitySignature(parameter()), inheritedRecipe()});
    auto loaded = load(std::move(image));
    CHECK_FALSE(loaded.ok);
    CHECK(loaded.error == "vm.load: Class Inherited vtable recipe has no base slot");
  }
  SUBCASE("a class whose base is Object") {
    auto image = genericBaseModule();
    leafTemplate(image).baseType = closed(kObject);
    auto loaded = load(std::move(image));
    CHECK_FALSE(loaded.ok);
    CHECK(loaded.error == "vm.load: Class Inherited vtable recipe has no base slot");
  }
  SUBCASE("in a closure body") {
    auto image = genericBaseModule();
    leafTemplate(image).closureBody = inheritedRecipe();
    auto loaded = load(std::move(image));
    CHECK_FALSE(loaded.ok);
    CHECK(loaded.error == "vm.load: a capture cell or closure environment cannot derive from a constructed class");
  }
}

// spec: VM-GEN-010(6)
TEST_CASE("an override whose slot signature differs from its base's is refused") {
  // class Leaf<T> extends Node<i32>: at Leaf<f64> the override's get(f64): f64 meets the
  // base's get(i32): i32.
  auto image = genericBaseModule();
  overrideGet(image);
  leafTemplate(image).baseType = constructed(kNode, {closed(kI32)});
  auto loaded = load(std::move(image));
  CHECK_FALSE(loaded.ok);
  CHECK(loaded.error == "vm.load: Class vtable slot does not match its base slot");

  // An inherited slot at the closed base's arguments is its base's signature, and loads.
  auto inherited = genericBaseModule();
  leafTemplate(inherited).baseType = constructed(kNode, {closed(kI32)});
  leafTemplate(inherited).vtable[0].signature = identitySignature(closed(kI32));
  auto accepted = load(std::move(inherited));
  INFO(accepted.error);
  CHECK(accepted.ok);
}

// spec: VM-GEN-010(6)
TEST_CASE("a slot's declared signature must be its implementation's") {
  auto image = genericBaseModule();
  overrideGet(image);
  leafTemplate(image).vtable[0].signature = identitySignature(closed(kI32));
  auto loaded = load(std::move(image));
  CHECK_FALSE(loaded.ok);
  CHECK(loaded.error == "vm.load: Class vtable slot does not match its implementation");
}

// spec: VM-GEN-010(7)
TEST_CASE("a Leaf repeats its base's interfaces, whose slots it may inherit") {
  SUBCASE("omitted") {
    auto image = genericBaseModule();
    addMarker(image);
    auto loaded = load(std::move(image));
    CHECK_FALSE(loaded.ok);
    CHECK(loaded.error == "vm.load: Class does not repeat its base's interface");
  }
  SUBCASE("repeated, with an Inherited slot") {
    auto image = genericBaseModule();
    addMarker(image);
    auto& leaf = leafTemplate(image);
    leaf.interfaces.push_back(constructed(kMarker, {parameter()}));
    RmodTypeTemplateInterfaceDispatch dispatch{};
    dispatch.interfaceType = constructed(kMarker, {parameter()});
    dispatch.signatures.push_back(identitySignature(parameter()));
    dispatch.methodsBySlot.push_back(inheritedRecipe());
    leaf.interfaceDispatch.push_back(std::move(dispatch));
    auto loaded = load(std::move(image));
    INFO(loaded.error);
    REQUIRE(loaded.ok);
    const auto& program = loaded.program;
    const auto nodeId = program.runtimeClasses[loaded.leaf].baseTypeId;
    REQUIRE(program.classVtables[loaded.leaf].itableOffsets.size() == 1);
    CHECK(program.classVtables[loaded.leaf].itableOffsets[0].ifaceTypeId ==
          program.classVtables[nodeId].itableOffsets[0].ifaceTypeId);
    CHECK(program.classVtables[loaded.leaf].itableMethods == program.classVtables[nodeId].itableMethods);
  }
  SUBCASE("an Inherited interface slot the base does not list") {
    auto image = genericBaseModule();
    addMarker(image);
    auto& node = nodeTemplate(image);
    node.interfaces.clear();
    node.interfaceDispatch.clear();
    auto& leaf = leafTemplate(image);
    leaf.interfaces.push_back(constructed(kMarker, {parameter()}));
    RmodTypeTemplateInterfaceDispatch dispatch{};
    dispatch.interfaceType = constructed(kMarker, {parameter()});
    dispatch.signatures.push_back(identitySignature(parameter()));
    dispatch.methodsBySlot.push_back(inheritedRecipe());
    leaf.interfaceDispatch.push_back(std::move(dispatch));
    auto loaded = load(std::move(image));
    CHECK_FALSE(loaded.ok);
    CHECK(loaded.error == "vm.load: Class Inherited interface recipe has no base slot");
  }
}

// spec: VM-GEN-010(1)
TEST_CASE("a base must be Object, a closed class or a constructed class type") {
  const std::string invalid = "vm.load: Class base must be Object, a closed class or a constructed class type";
  SUBCASE("a type parameter") {
    auto image = genericBaseModule();
    leafTemplate(image).baseType = parameter();
    auto loaded = load(std::move(image));
    CHECK_FALSE(loaded.ok);
    CHECK(loaded.error == invalid);
  }
  SUBCASE("an interface") {
    auto image = genericBaseModule();
    addMarker(image);
    leafTemplate(image).baseType = constructed(kMarker, {parameter()});
    auto loaded = load(std::move(image));
    CHECK_FALSE(loaded.ok);
    CHECK(loaded.error == invalid);
  }
  SUBCASE("a capture cell") {
    auto image = genericBaseModule();
    nodeTemplate(image).isCell = true;
    nodeTemplate(image).methods.clear();
    nodeTemplate(image).vtable.clear();
    leafTemplate(image).vtable.clear();
    auto loaded = load(std::move(image));
    CHECK_FALSE(loaded.ok);
    CHECK(loaded.error == invalid);
  }
  SUBCASE("an array") {
    auto image = genericBaseModule();
    RmodTypeReference array{};
    array.kind = RmodTypeReferenceKind::Array;
    array.components = {parameter()};
    array.nullability = RmodNullability::NonNullable;
    leafTemplate(image).baseType = array;
    auto loaded = load(std::move(image));
    CHECK_FALSE(loaded.ok);
    CHECK(loaded.error == invalid);
  }
}

// spec: VM-GEN-010(2), VM-LAYOUT-004(2)
TEST_CASE("a Leaf's header must be its stamped base's") {
  auto image = genericBaseModule();
  leafTemplate(image).layout.headerSize = 8;
  auto loaded = load(std::move(image));
  CHECK_FALSE(loaded.ok);
  CHECK(loaded.error == "vm.load: Class base layout is unavailable");
}

// spec: VM-GEN-010(2), VM-GEN-003(2)
TEST_CASE("a base cycle is refused, and its root rolls back whole") {
  // class Node<T> extends Leaf<T>; class Leaf<T> extends Node<T>.
  auto image = genericBaseModule();
  nodeTemplate(image).baseType = constructed(kLeaf, {parameter()});
  nodeTemplate(image).vtable[0].implementation = templateRecipe(rNodeGet);
  leafTemplate(image).vtable[0].implementation = templateRecipe(rLeafGet);
  leafTemplate(image).methods.push_back(classMethod(method(kLeaf, sGet)));
  std::vector<ModuleImage> images{std::move(image)};
  LoadedProgram program;
  std::string error;
  CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
  CHECK(error == "vm.load: Class base cycle");
  CHECK(std::none_of(program.runtimeClasses.begin(), program.runtimeClasses.end(),
                     [](const RuntimeClassTemplateType& type) { return type.isValid; }));
  CHECK(images[0].functions.empty());
}

// spec: VM-GEN-010(2)
TEST_CASE("a closed constructed base cycle is refused") {
  // class Node<T> extends Leaf<f64>; class Leaf<T> extends Node<f64>.
  auto image = genericBaseModule();
  nodeTemplate(image).baseType = constructed(kLeaf, {closed(kF64)});
  leafTemplate(image).baseType = constructed(kNode, {closed(kF64)});
  leafTemplate(image).vtable.clear();
  nodeTemplate(image).vtable.clear();
  auto loaded = load(std::move(image));
  CHECK_FALSE(loaded.ok);
  CHECK(loaded.error == "vm.load: Class base cycle");
}

// spec: VM-GEN-010(2), VM-GEN-004(1)
TEST_CASE("a growing base chain exhausts a budget and reports its chain") {
  // class Leaf<T> extends Leaf<Node<T>>: every base is a larger instantiation.
  auto growing = [] {
    auto image = genericBaseModule();
    leafTemplate(image).baseType = constructed(kLeaf, {constructed(kNode, {parameter()})});
    leafTemplate(image).vtable.clear();
    return image;
  };
  {
    std::vector<ModuleImage> images{growing()};
    InstantiationLimits limits;
    limits.maximumDepth = 32;
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error, limits));
    INFO(error);
    CHECK(error.find("vm.load: instantiation budget exceeded: depth") == 0);
    CHECK(error.find("Api.Leaf`1<base.module.Api.Node`1<f64>>") != std::string::npos);
    CHECK(std::none_of(program.runtimeClasses.begin(), program.runtimeClasses.end(),
                       [](const RuntimeClassTemplateType& type) { return type.isValid; }));
  }
  // At the default limits the loader's work budget is spent first; the load is refused all
  // the same (with the browser module's stack, which the WASM build of these tests has).
  auto loaded = load(growing());
  CHECK_FALSE(loaded.ok);
  CHECK(loaded.error.find("vm.load: ") == 0);
}

// spec: VM-GEN-010(2), VM-GEN-002(2)
TEST_CASE("a base whose field names the derived class is stamped first, whatever the root") {
  // class Node<T> { value: T; other: Other<T> } and class Other<T> extends Node<T>: stamping
  // Node<f64> reaches Other<f64> while Node<f64> is incomplete, which waits for it.
  for (bool rootIsNode : {true, false}) {
    auto image = genericBaseModule();
    auto& node = nodeTemplate(image);
    node.layout.fields.push_back(RmodTypeTemplateField{
        1, sOther, constructed(kOther, {parameter()}), RmodCompilerValueKind::Reference, true});
    auto other = classTemplate(kOther, constructed(kNode, {parameter()}), sRead, closed(kI32), RmodCompilerValueKind::I32);
    other.vtable.push_back(RmodTypeTemplateVTableEntry{0, identitySignature(parameter()), inheritedRecipe()});
    image.rmodTypeTemplates.push_back(std::move(other));
    image.rmodInstantiations.push_back(typeRequest(rootIsNode ? kNode : kOther, closed(kF64)));
    image.rmodInstantiationRoots = {rFirstFree};
    std::vector<ModuleImage> images{std::move(image)};
    LoadedProgram program;
    std::string error;
    const auto ok = test::loadPinnedFixtures(images, program, &error);
    INFO(error);
    REQUIRE(ok);
    const auto root = program.modules[0].rmodInstantiationTypeRuntimeIds[rFirstFree];
    const auto nodeId = rootIsNode ? root : program.runtimeClasses[root].baseTypeId;
    const auto& nodeClass = program.runtimeClasses[nodeId];
    REQUIRE(nodeClass.isValid);
    REQUIRE(nodeClass.fields.size() == 2);
    const auto otherId = nodeClass.fields[1].typeId;
    REQUIRE(program.runtimeClasses[otherId].isValid);
    CHECK(program.runtimeClasses[otherId].baseTypeId == nodeId);
    CHECK(program.classVtables[otherId].vtable == program.classVtables[nodeId].vtable);
    CHECK(program.classLayouts[otherId].fieldIsRef == std::vector<uint8_t>{1, 0, 1, 0});
  }
}

// spec: VM-GEN-010(1), VM-GEN-010(9)
TEST_CASE("a closed class over a constructed class must begin with its stamped layout") {
  // class Numbers extends Node<f64>, admitted (see generics_completeness_tests),
  // with a layout that does not keep Node<f64>'s reference slot.
  auto image = genericBaseModule();
  RmodTypeRecord nodeF64{};
  nodeF64.kind = RmodTypeKind::Constructed;
  nodeF64.definitionTypeIndex = kNode;
  nodeF64.arguments = {RmodClosedTypeUse{kF64, RmodNullability::NonNullable}};
  const auto nodeF64Index = static_cast<uint32_t>(image.rmodTypes.size());
  image.rmodTypes.push_back(nodeF64);
  RmodTypeRecord numbers{};
  numbers.kind = RmodTypeKind::Nominal;
  numbers.moduleIdentitySid = sModule;
  numbers.namespacePath = {sApi};
  numbers.nameSid = sOther;
  const auto numbersIndex = static_cast<uint32_t>(image.rmodTypes.size());
  image.rmodTypes.push_back(numbers);
  RmodModuleTypeLayout layout{};
  layout.typeIndex = numbersIndex;
  layout.kind = RmodModuleLayoutKind::HeapObject;
  layout.headerSize = 4;
  layout.size = 16;
  layout.alignment = 4;
  image.rmodTypeLayouts.push_back(layout);
  RmodModuleClassDispatch dispatch{};
  dispatch.classTypeIndex = numbersIndex;
  dispatch.baseTypeIndex = nodeF64Index;
  image.rmodDispatchTables.push_back(dispatch);
  auto loaded = load(std::move(image));
  CHECK_FALSE(loaded.ok);
  CHECK(loaded.error == "vm.load: a closed class's layout does not begin with its constructed base's");
}

// The compiler stamps the same export in
// GenericBaseContractTests.AnInheritedRecipesFingerprintMatchesTheNativeVector: an exported
// `Leaf<T>` over `Node<T>` whose slot is an Inherited recipe, encoded as the atom `I`.
// spec: RMOD-TEMPLATE-004(2), VM-LOAD-008(2)
TEST_CASE("an exported Leaf's fingerprint matches the compiler vector") {
  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {"", "Test", "Node", "Leaf", "tag"};
  for (uint32_t name : {2u, 3u}) {
    RmodTypeRecord nominal{};
    nominal.kind = RmodTypeKind::Nominal;
    nominal.moduleIdentitySid = 1;
    nominal.nameSid = name;
    nominal.genericArity = 1;
    image.rmodTypes.push_back(nominal);
  }
  image.rmodTypes.push_back(builtIn(RmodBuiltInType::Int32));

  RmodTypeTemplateDefinition leaf{};
  leaf.kind = RmodTypeTemplateKind::Class;
  leaf.identityTypeIndex = 1;
  leaf.genericParameters.push_back(kT);
  leaf.baseType = constructed(0, {parameter()});
  leaf.layout.headerSize = 4;
  leaf.layout.minimumAlignment = 4;
  leaf.layout.fields.push_back(RmodTypeTemplateField{0, 4, closed(2), RmodCompilerValueKind::I32, true});
  RmodContractSignature signature{};
  signature.returnType = parameter();
  leaf.vtable.push_back(RmodTypeTemplateVTableEntry{0, signature, inheritedRecipe()});
  image.rmodTypeTemplates.push_back(std::move(leaf));

  RmodExportedType exported{};
  exported.identity.ownerKind = RmodFunctionOwnerKind::Namespace;
  exported.identity.ownerModuleSid = 1;
  exported.identity.nameSid = 3;
  exported.identity.declarationKind = RmodSymbolDeclarationKind::Type;
  exported.identity.declaredGenericArity = 1;
  exported.nominalTypeIndex = 1;
  exported.bodyIsTemplate = true;
  exported.bodyIndex = 0;
  exported.kind = RmodExportedTypeKind::Class;

  RmodTypeContractFingerprint fingerprint{};
  std::string error;
  REQUIRE_MESSAGE(rebuildRmodTypeContractFingerprint(image, exported, fingerprint, &error), error);
  CHECK(fingerprint.a == 0xE0542DC622BDA48Fu);
  CHECK(fingerprint.b == 0x50B47423F2715788u);
  CHECK(fingerprint.c == 0x889E99EEF5B1B782u);
  CHECK(fingerprint.d == 0x039D89DC20FBD887u);
}
