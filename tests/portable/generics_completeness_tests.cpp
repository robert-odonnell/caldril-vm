#include <doctest.h>
#include <algorithm>
#include <string>
#include <vector>
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"
#include "support/generic_base_fixture.h"
#include "support/shape_fixture.h"
using namespace caldril::vm;

// Generics completeness: `@type_test` against a class
// type template's definition, for any instantiation. The fixture is generic_base_fixture.h's
// `class Node<T> { value: T; get(x: T): T }` and `class Leaf<T> extends Node<T> { tag: i32 }`,
// with a closed `main` that allocates an instance and tests it. Portable: these run natively and
// in WASM, and their results and trap messages must agree.
using namespace caldril::vm::test::generic_base;

namespace {

enum : uint32_t {
  kLeafF64 = kOther + 1,  // Leaf<f64>, closed
  kNodeF64,               // Node<f64>, closed
  kBool,
};

RmodTypeRecord closedConstructed(uint32_t definition, uint32_t argument) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::Constructed;
  type.definitionTypeIndex = definition;
  type.arguments.push_back(RmodClosedTypeUse{argument, RmodNullability::NonNullable});
  return type;
}

// main(): bool { const o = new <instance>; return <operation> <witness>, o; }
ModuleImage typeTestModule(uint32_t instance, uint32_t witness, Op operation = Op::TYPE_TEST) {
  auto image = genericBaseModule();
  image.stringPool.push_back("main");
  const auto mainSid = static_cast<uint32_t>(image.stringPool.size() - 1);
  image.rmodTypes.push_back(closedConstructed(kLeaf, kF64));
  image.rmodTypes.push_back(closedConstructed(kNode, kF64));
  image.rmodTypes.push_back(builtIn(RmodBuiltInType::Boolean));
  // interface Marker<T> { get(x: T): T }, which no class lists.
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

  BytecodeBuilder code;
  std::vector<RmodBodyPatchSite> patches;
  // The next instruction names this type.
  auto typeHere = [&](uint32_t typeIndex) {
    RmodBodyPatchSite patch{};
    patch.kind = RmodBodyPatchKind::ConstTid;
    patch.destination = RmodOperandLocation{static_cast<uint32_t>(code.code().size()), 1};
    patch.type = closed(typeIndex);
    patches.push_back(patch);
  };
  typeHere(instance);
  code.emitNewObj(2);
  typeHere(witness);
  patches.back().destination.operandOrdinal = 2;
  code.emitTypeOperation(operation, 0, 2);
  code.emitRet(0);

  VmFunction main;
  main.name = "main";
  main.regCount = 3;
  main.regTypes = {operation == Op::TYPE_TEST ? VmValueType::Bool : VmValueType::Object,
                   VmValueType::Object, VmValueType::Object};
  main.code = code.takeCode();
  image.functions.push_back(main);
  RmodFunctionRecord record{};
  record.identity.ownerModuleSid = sModule;
  record.identity.namespacePath = {sApi};
  record.identity.nameSid = mainSid;
  record.signature.returnType = RmodClosedTypeUse{kBool, RmodNullability::NonNullable};
  record.body.codeSize = static_cast<uint32_t>(image.functions[0].code.size());
  record.body.patches = patches;
  image.rmodFunctions.push_back(record);
  return image;
}

struct Loaded {
  bool ok = false;
  std::string error;
  std::vector<ModuleImage> images;
  LoadedProgram program;
};

Loaded load(ModuleImage image) {
  Loaded result;
  result.images.push_back(std::move(image));
  result.ok = test::loadPinnedFixtures(result.images, result.program, &result.error);
  return result;
}

VmExecResult run(uint32_t instance, uint32_t witness, Op operation = Op::TYPE_TEST) {
  auto loaded = load(typeTestModule(instance, witness, operation));
  if (!loaded.ok) {
    VmExecResult failed;
    failed.trapped = true;
    failed.trapMsg = loaded.error;
    return failed;
  }
  return exec(loaded.program, FuncRef{0, 0});
}

}  // namespace

// spec: VM-LAYOUT-008(4)
TEST_CASE("a class type template's definition is a type-test witness for any of its instantiations") {
  auto loaded = load(typeTestModule(kLeafF64, kNode));
  INFO(loaded.error);
  REQUIRE(loaded.ok);
  const auto& program = loaded.program;
  const auto& mapping = program.modules[0].rmodTypeRuntimeIds;
  const auto node = mapping[kNode];
  const auto leaf = mapping[kLeaf];
  const auto leafF64 = mapping[kLeafF64];
  const auto nodeF64 = mapping[kNodeF64];
  CHECK(isClassTemplateDefinition(program, node));
  CHECK(isClassTemplateDefinition(program, leaf));
  // An interface template's definition, a closed instantiation and a built-in are not.
  CHECK_FALSE(isClassTemplateDefinition(program, mapping[kMarker]));
  CHECK_FALSE(isClassTemplateDefinition(program, leafF64));
  CHECK_FALSE(isClassTemplateDefinition(program, program.f64TypeId));
  // Each stamped class remembers its template; a Leaf is a Node through its base chain.
  CHECK(program.runtimeTypes[leafF64].classTemplateTypeId == leaf);
  CHECK(program.runtimeTypes[nodeF64].classTemplateTypeId == node);
  CHECK(instantiatesClassTemplate(program, leafF64, leaf));
  CHECK(instantiatesClassTemplate(program, leafF64, node));
  CHECK(instantiatesClassTemplate(program, nodeF64, node));
  CHECK_FALSE(instantiatesClassTemplate(program, nodeF64, leaf));
  CHECK_FALSE(instantiatesClassTemplate(program, leafF64, mapping[kMarker]));
}

// spec: VM-LAYOUT-008(4)
TEST_CASE("TYPE_TEST against a class template's definition answers for any instantiation, and CAST refuses it") {
  struct Case {
    uint32_t instance;
    uint32_t witness;
    int32_t expected;
  };
  for (const auto& item : {
           Case{kLeafF64, kNode, 1},
           Case{kLeafF64, kLeaf, 1},
           Case{kNodeF64, kNode, 1},
           Case{kNodeF64, kLeaf, 0},
           Case{kLeafF64, kMarker, 0},  // an interface template's definition: no class is one
       }) {
    INFO(item.instance);
    INFO(item.witness);
    const auto result = run(item.instance, item.witness);
    INFO(result.trapMsg);
    REQUIRE_FALSE(result.trapped);
    CHECK(result.value == item.expected);
  }
  // A definition is a test's witness only: a cast to "any instantiation" has no type to give
  // its result, and traps.
  const auto cast = run(kLeafF64, kNode, Op::CAST);
  CHECK(cast.trapped);
  CHECK(cast.code == TrapCode::TypeMismatch);
}

// ---- a closed class over a constructed base --------------------------------

namespace {

enum : uint32_t {
  kNumbers = kBool + 1,  // closed class Numbers extends Node<f64> { scale: i32 }
  kNodeName,             // the generic definition Node, as a closed class's base
};

struct NumbersOptions {
  bool layoutPrefix = true;        // value: T at f64 over two slots, the low one a reference slot
  uint32_t valueType = kF64;       // the inherited field's exact type
  uint32_t vtableSlots = 1;        // Inherited targets
  uint32_t slotType = kF64;        // the slot signature's parameter and result
  bool baseIsDefinition = false;   // `extends Node` with no arguments
  bool hasBase = true;
  uint32_t chain = 0;              // further closed classes, each over the one before, listed leaf first
};

// The generic base fixture with `class Numbers extends Node<f64> { scale: i32 }`, which
// inherits Node's slot 0, get(x: f64): f64.
ModuleImage numbersModule(const NumbersOptions& options = {}) {
  auto image = typeTestModule(kNumbers, kNode);
  image.stringPool.push_back("Numbers");
  RmodTypeRecord numbers{};
  numbers.kind = RmodTypeKind::Nominal;
  numbers.moduleIdentitySid = sModule;
  numbers.namespacePath = {sApi};
  numbers.nameSid = static_cast<uint32_t>(image.stringPool.size() - 1);
  image.rmodTypes.push_back(numbers);
  image.rmodTypes.push_back(genericNominal(sNode));  // kNodeName: the same definition, spelled again

  RmodModuleTypeLayout layout{};
  layout.typeIndex = kNumbers;
  layout.kind = RmodModuleLayoutKind::HeapObject;
  layout.headerSize = 4;
  layout.size = 16;
  layout.alignment = 4;
  layout.fields.push_back(RmodModuleFieldLayout{4, 8, 4, options.layoutPrefix, false, options.valueType});
  layout.fields.push_back(RmodModuleFieldLayout{12, 4, 4, false, false, kI32});
  if (options.layoutPrefix)
    layout.referenceOffsets = {4};
  image.rmodTypeLayouts.push_back(layout);

  RmodModuleClassDispatch dispatch{};
  dispatch.classTypeIndex = kNumbers;
  if (options.hasBase)
    dispatch.baseTypeIndex = options.baseIsDefinition ? static_cast<uint32_t>(kNodeName) : static_cast<uint32_t>(kNodeF64);
  for (uint32_t slot = 0; slot < options.vtableSlots; ++slot) {
    RmodFunctionSignature signature{};
    signature.parameters.push_back(RmodParameterType{
        RmodClosedTypeUse{options.slotType, RmodNullability::NonNullable}, RmodPassStyle::Value, RmodMutability::Immutable});
    signature.returnType = RmodClosedTypeUse{options.slotType, RmodNullability::NonNullable};
    dispatch.vtableSignatures.push_back(signature);
    RmodDispatchTarget target{};
    target.kind = RmodDispatchTargetKind::Inherited;
    dispatch.vtable.push_back(target);
  }
  image.rmodDispatchTables.push_back(dispatch);

  // `class Link<k> extends Link<k-1>`, the first over Numbers, each with
  // Numbers' layout and its one Inherited slot. Their tables are listed leaf
  // first, so each inheriting pass of the loader can merge only one more.
  const auto firstLink = static_cast<uint32_t>(image.rmodTypes.size());
  for (uint32_t link = 0; link < options.chain; ++link) {
    image.stringPool.push_back("Link" + std::to_string(link));
    auto type = numbers;
    type.nameSid = static_cast<uint32_t>(image.stringPool.size() - 1);
    image.rmodTypes.push_back(type);
    auto linkLayout = layout;
    linkLayout.typeIndex = firstLink + link;
    image.rmodTypeLayouts.push_back(linkLayout);
  }
  for (uint32_t link = options.chain; link-- > 0;) {
    auto linkDispatch = dispatch;
    linkDispatch.classTypeIndex = firstLink + link;
    linkDispatch.baseTypeIndex = link == 0 ? static_cast<uint32_t>(kNumbers) : firstLink + link - 1;
    image.rmodDispatchTables.push_back(linkDispatch);
  }
  return image;
}

}  // namespace

// spec: VM-GEN-010(9), VM-LAYOUT-004(4), RMOD-TEMPLATE-005(1)
TEST_CASE("a closed class over a constructed base binds the stamped base's slots and inherits its field table") {
  auto loaded = load(numbersModule());
  INFO(loaded.error);
  REQUIRE(loaded.ok);
  const auto& program = loaded.program;
  const auto& mapping = program.modules[0].rmodTypeRuntimeIds;
  const auto numbers = mapping[kNumbers];
  const auto nodeF64 = mapping[kNodeF64];
  REQUIRE(program.runtimeClasses[nodeF64].isValid);
  // Its base is the stamped Node<f64>, and its slot 0 is Node<f64>'s stamped get.
  CHECK(program.classVtables[numbers].baseTypeId == nodeF64);
  REQUIRE(program.classVtables[numbers].vtable.size() == 1);
  CHECK(program.classVtables[numbers].vtable[0] == program.classVtables[nodeF64].vtable[0]);
  CHECK(program.classVtables[numbers].vtableSignatures[0] == program.classVtables[nodeF64].vtableSignatures[0]);
  // Its field table is the base's, the inherited value at f64, then its own scale.
  const auto& table = program.runtimeClasses[numbers];
  REQUIRE(table.isValid);
  CHECK(table.baseTypeId == nodeF64);
  REQUIRE(table.fields.size() == 2);
  CHECK(table.fields[0].name == "value");
  CHECK(table.fields[0].offset == 4);
  CHECK(table.fields[0].typeId == program.f64TypeId);
  CHECK(table.fields[0].storage == RmodCompilerValueKind::Handle);
  CHECK(table.fields[1].offset == 12);
  CHECK(table.fields[1].typeId == program.i32TypeId);
  CHECK(table.fields[1].storage == RmodCompilerValueKind::I32);
  CHECK(program.classLayouts[numbers].fieldIsRef == std::vector<uint8_t>{1, 0, 0});
  // It is an instance of any Node, through its stamped base.
  CHECK(instantiatesClassTemplate(program, numbers, mapping[kNode]));
  CHECK_FALSE(instantiatesClassTemplate(program, numbers, mapping[kLeaf]));
  // main allocates a Numbers and tests it against Node's definition.
  const auto test = exec(loaded.program, FuncRef{0, 0});
  INFO(test.trapMsg);
  REQUIRE_FALSE(test.trapped);
  CHECK(test.value == 1);
}

// spec: VM-GEN-010(9)
TEST_CASE("a closed class over a constructed base is refused where it does not keep the base's layout or slots") {
  struct Case {
    const char* name;
    NumbersOptions options;
    const char* error;
  };
  NumbersOptions noPrefix;
  noPrefix.layoutPrefix = false;
  NumbersOptions wrongType;
  wrongType.valueType = kI32;
  NumbersOptions pastBase;
  pastBase.vtableSlots = 2;
  NumbersOptions wrongSlot;
  wrongSlot.slotType = kI32;
  NumbersOptions definition;
  definition.baseIsDefinition = true;
  NumbersOptions noBase;
  noBase.hasBase = false;
  for (const auto& item : {
           Case{"the base's reference slot", noPrefix,
                "vm.load: a closed class's layout does not begin with its constructed base's"},
           Case{"the inherited field's exact type", wrongType,
                "vm.load: a closed class's layout does not begin with its constructed base's"},
           Case{"an Inherited slot the base does not declare", pastBase,
                "vm.load: closed Inherited vtable target has no base slot"},
           Case{"an Inherited slot at another signature", wrongSlot,
                "vm.load: inherited vtable signature does not match its base slot"},
           Case{"a generic definition as the base", definition,
                "vm.load: a closed class cannot derive from a generic definition"},
           Case{"an Inherited slot without a base", noBase,
                "vm.load: closed Inherited vtable target has no base slot"},
       }) {
    INFO(std::string(item.name));
    const auto loaded = load(numbersModule(item.options));
    CHECK_FALSE(loaded.ok);
    CHECK(loaded.error == item.error);
  }
}

// spec: VM-GEN-010(9)
TEST_CASE("a class template's closed base cannot itself inherit dispatch from a constructed class") {
  // class Q<T> extends Numbers: the closed base's dispatch is needed before any template is
  // stamped, and Numbers's needs its stamped base.
  auto image = numbersModule();
  auto& leaf = image.rmodTypeTemplates[1];
  leaf.baseType = closed(kNumbers);
  leaf.vtable.clear();
  const auto loaded = load(std::move(image));
  CHECK_FALSE(loaded.ok);
  CHECK(loaded.error == "vm.load: a class template's closed base cannot inherit dispatch from a constructed class");
}

// ---- virtual generic methods ------------------------------------------------

namespace {

namespace gvm {

enum : uint32_t {
  kI32 = 0,
  kF64,
  kObject,
  kShape,   // class Shape { pick<U>(x: U): i32 { return 1; } }
  kCircle,  // class Circle extends Shape { override pick<U>(x: U): i32 { return 2; } }
  kSquare,  // class Square extends Shape (no override)
};

enum : uint32_t {
  sEmpty,
  sModule,
  sApi,
  sShape,
  sCircle,
  sSquare,
  sPick,
  sMain,
};

enum : uint32_t {
  tShapePick = 0,
  tCirclePick = 1,
};

struct Options {
  uint32_t receiver = kCircle;
  bool squareRow = true;           // Square lists the slot, Inherited
  bool circleRowNamesShape = false;
  bool circleClosedParameter = false;  // the override takes an f64, not a U
  bool patch = true;               // the call carries its VirtualTemplate patch
  uint32_t calls = 1;              // the call, this many times in a row
  bool patchesDescending = false;  // their patches listed last call first
  uint32_t patchOffsetDelta = 0;   // added to the first call's patch offset
};

RmodTypeRecord nominal(uint32_t nameSid) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::Nominal;
  type.moduleIdentitySid = sModule;
  type.namespacePath = {sApi};
  type.nameSid = nameSid;
  return type;
}

RmodTypeReference ownParameter() {
  RmodTypeReference reference{};
  reference.kind = RmodTypeReferenceKind::GenericParameter;
  reference.genericOwner = RmodGenericParameterOwnerKind::Function;
  reference.genericOrdinal = 0;
  reference.nullability = RmodNullability::NonNullable;
  return reference;
}

// pick<U>(x: U): i32 { return <value>; }, a method of `owner`; with `closedParameter`, x is an f64.
RmodTemplateBody pick(uint32_t owner, bool closedParameter, int32_t value) {
  RmodTemplateBody body{};
  body.identity = test::generic_base::method(owner, sPick);
  body.identity.declaredGenericArity = 1;
  body.genericParameters.push_back(RmodGenericParameterDeclaration{RmodGenericParameterOwnerKind::Function, 0});
  const auto parameter = closedParameter ? test::generic_base::closed(kF64) : ownParameter();
  body.signature.parameters.push_back(RmodContractParameter{parameter, RmodPassStyle::Value, RmodMutability::Immutable});
  body.signature.returnType = test::generic_base::closed(kI32);
  auto& frame = body.body.frame;
  frame.registerCount = 1;
  frame.localCount = 2;
  frame.argumentCount = 2;
  frame.registers.push_back(RmodTemplateValueSlotDescriptor{
      RmodCompilerValueKind::I32, test::generic_base::closed(kI32), RmodValueSlotRole::Ordinary});
  frame.locals.push_back(RmodTemplateValueSlotDescriptor{
      RmodCompilerValueKind::Reference, test::generic_base::closed(owner), RmodValueSlotRole::Ordinary});
  frame.locals.push_back(closedParameter
      ? RmodTemplateValueSlotDescriptor{RmodCompilerValueKind::F64, parameter, RmodValueSlotRole::Ordinary}
      : RmodTemplateValueSlotDescriptor{RmodCompilerValueKind::Handle, parameter, RmodValueSlotRole::GenericAbi});
  frame.localStorage.push_back(RmodLocalStorage{});
  frame.localStorage.push_back(RmodLocalStorage{});
  BytecodeBuilder code;
  code.emitI32Const(0, value);
  code.emitRet(0);
  body.body.code = code.takeCode();
  return body;
}

RmodModuleTypeLayout emptyLayout(uint32_t typeIndex) {
  RmodModuleTypeLayout layout{};
  layout.typeIndex = typeIndex;
  layout.kind = RmodModuleLayoutKind::HeapObject;
  layout.headerSize = 4;
  layout.size = 4;
  layout.alignment = 4;
  return layout;
}

// main(): i32 { const o = new <receiver>; return o.pick<i32>(7); }
ModuleImage module(const Options& options = {}) {
  ModuleImage image;
  image.moduleNameSid = sModule;
  image.stringPool = {"", "gvm.module", "Api", "Shape", "Circle", "Square", "pick", "main"};
  image.rmodTypes = {test::generic_base::builtIn(RmodBuiltInType::Int32), test::generic_base::builtIn(RmodBuiltInType::Float64),
                     test::generic_base::builtIn(RmodBuiltInType::Object), nominal(sShape), nominal(sCircle), nominal(sSquare)};
  image.rmodI32TypeIndex = kI32;
  image.rmodTemplates.push_back(pick(kShape, false, 1));
  image.rmodTemplates.push_back(pick(kCircle, options.circleClosedParameter, 2));

  RmodInstantiationRequest request{};
  request.targetKind = RmodInstantiationTargetKind::Callable;
  request.callableTarget = image.rmodTemplates[tShapePick].identity;
  request.typeArguments.push_back(test::generic_base::closed(kI32));
  image.rmodInstantiations.push_back(request);

  for (const auto type : {kShape, kCircle, kSquare})
    image.rmodTypeLayouts.push_back(emptyLayout(type));
  for (const auto type : {kShape, kCircle, kSquare}) {
    RmodModuleClassDispatch dispatch{};
    dispatch.classTypeIndex = type;
    if (type != kShape)
      dispatch.baseTypeIndex = kShape;
    image.rmodDispatchTables.push_back(dispatch);
  }
  RmodGenericDispatch shape{kShape, {RmodGenericSlot{RmodGenericSlotKind::Template, tShapePick}}};
  RmodGenericDispatch circle{kCircle, {RmodGenericSlot{RmodGenericSlotKind::Template,
                                                       options.circleRowNamesShape ? tShapePick : tCirclePick}}};
  RmodGenericDispatch square{kSquare, {RmodGenericSlot{RmodGenericSlotKind::Inherited, 0}}};
  image.rmodGenericDispatch = {shape, circle};
  if (options.squareRow)
    image.rmodGenericDispatch.push_back(square);

  BytecodeBuilder code;
  std::vector<RmodBodyPatchSite> patches;
  RmodBodyPatchSite tid{};
  tid.kind = RmodBodyPatchKind::ConstTid;
  tid.destination = RmodOperandLocation{static_cast<uint32_t>(code.code().size()), 1};
  tid.type = test::generic_base::closed(options.receiver);
  patches.push_back(tid);
  code.emitNewObj(4);
  std::vector<RmodIndirectCallEvidence> evidences;
  std::vector<RmodBodyPatchSite> callPatches;
  for (uint32_t call = 0; call < options.calls; ++call) {
    code.emitMov(1, 4);
    code.emitI32Const(5, 7);
    code.emitMov(2, 5);
    RmodIndirectCallEvidence evidence{};
    evidence.instructionOffset = static_cast<uint32_t>(code.code().size());
    evidence.kind = RmodIndirectCallDispatchKind::Virtual;
    evidence.dispatchType = test::generic_base::closed(kShape);
    evidence.slot = 0;
    evidence.signature.parameters.push_back(
        RmodContractParameter{test::generic_base::closed(kI32), RmodPassStyle::Value, RmodMutability::Immutable});
    evidence.signature.returnType = test::generic_base::closed(kI32);
    evidences.push_back(evidence);
    if (options.patch) {
      RmodBodyPatchSite patch{};
      patch.kind = RmodBodyPatchKind::VirtualTemplate;
      patch.instructionOffset = evidence.instructionOffset + (call == 0 ? options.patchOffsetDelta : 0);
      patch.instantiationIndex = 0;
      callPatches.push_back(patch);
    }
    code.emitCallVirtWindow(1, 0, 1, 0);
  }
  if (options.patchesDescending)
    std::reverse(callPatches.begin(), callPatches.end());
  patches.insert(patches.end(), callPatches.begin(), callPatches.end());
  code.emitRet(0);

  VmFunction main;
  main.name = "main";
  main.regCount = 6;
  main.regTypes = {VmValueType::Handle, VmValueType::Handle, VmValueType::Handle,
                   VmValueType::TypeId, VmValueType::Object, VmValueType::I32};
  main.regRoles = {RmodValueSlotRole::Transport, RmodValueSlotRole::Transport, RmodValueSlotRole::Transport,
                   RmodValueSlotRole::Ordinary, RmodValueSlotRole::Ordinary, RmodValueSlotRole::Ordinary};
  main.code = code.takeCode();
  image.functions.push_back(main);
  RmodFunctionRecord record{};
  record.identity.ownerModuleSid = sModule;
  record.identity.namespacePath = {sApi};
  record.identity.nameSid = sMain;
  record.signature.returnType = RmodClosedTypeUse{kI32, RmodNullability::NonNullable};
  record.body.codeSize = static_cast<uint32_t>(image.functions[0].code.size());
  record.body.patches = patches;
  record.body.indirectCalls = evidences;
  image.rmodFunctions.push_back(record);
  return image;
}

VmExecResult run(const Options& options = {}) {
  auto loaded = load(module(options));
  if (!loaded.ok) {
    VmExecResult failed;
    failed.trapped = true;
    failed.trapMsg = loaded.error;
    return failed;
  }
  return exec(loaded.program, FuncRef{0, 0});
}

}  // namespace gvm

}  // namespace

// spec: VM-GEN-011(1), VM-GEN-011(3), VM-GEN-011(4), VM-GEN-011(6), RMOD-TEMPLATE-006(1), RMOD-TEMPLATE-006(2)
TEST_CASE("a virtual generic call reaches the receiver's class's implementation, stamped at the call's arguments") {
  struct Case {
    uint32_t receiver;
    int32_t expected;
  };
  for (const auto& item : {Case{gvm::kShape, 1}, Case{gvm::kCircle, 2}, Case{gvm::kSquare, 1}}) {
    INFO(item.receiver);
    gvm::Options options;
    options.receiver = item.receiver;
    const auto result = gvm::run(options);
    INFO(result.trapMsg);
    REQUIRE_FALSE(result.trapped);
    CHECK(result.value == item.expected);
  }
  auto loaded = load(gvm::module());
  REQUIRE(loaded.ok);
  REQUIRE(loaded.program.genericVirtualSites.size() == 1);
  const auto& site = loaded.program.genericVirtualSites[0];
  const auto& mapping = loaded.program.modules[0].rmodTypeRuntimeIds;
  CHECK(site.dispatchTypeId == mapping[gvm::kShape]);
  CHECK(site.methodTypeArgs == std::vector<uint32_t>{loaded.program.i32TypeId});
  // One implementation per class below Shape, Shape's own for Shape and Square.
  REQUIRE(site.targets.size() == 3);
  CHECK(findGenericVirtualTarget(site, mapping[gvm::kShape])->funcIndex ==
        findGenericVirtualTarget(site, mapping[gvm::kSquare])->funcIndex);
  CHECK(findGenericVirtualTarget(site, mapping[gvm::kShape])->funcIndex !=
        findGenericVirtualTarget(site, mapping[gvm::kCircle])->funcIndex);
}

// spec: VM-GEN-011(2), VM-GEN-011(4), VM-GEN-011(5), VM-VER-008(3), VM-CONF-003(3)
TEST_CASE("a virtual generic call is refused at load where a class's generic slot is missing or wrong") {
  struct Case {
    const char* name;
    gvm::Options options;
    const char* error;
  };
  gvm::Options noRow;
  noRow.receiver = gvm::kSquare;
  noRow.squareRow = false;
  gvm::Options foreignTemplate;
  foreignTemplate.circleRowNamesShape = true;
  gvm::Options otherSignature;
  otherSignature.circleClosedParameter = true;
  gvm::Options noPatch;
  noPatch.patch = false;
  for (const auto& item : {
           Case{"a class below with no binding for the slot", noRow, "vm.load: Class has no binding for its generic slot"},
           Case{"a binding to another class's method", foreignTemplate,
                "vm.load: generic slot template is not a method of its class with type parameters of its own"},
           Case{"an override at another signature", otherSignature,
                "vm.load: generic slot implementation does not match its slot's signature"},
           Case{"a generic call without its patch", noPatch, "generic call_virt has no resolved site"},
       }) {
    INFO(std::string(item.name));
    const auto loaded = load(gvm::module(item.options));
    CHECK_FALSE(loaded.ok);
    CHECK(loaded.error.find(item.error) != std::string::npos);
    // RMOD-TEMPLATE-002, VM-CONF-003: the failed override leaves only
    // the entry and implementations published by earlier bindings.
    if (item.options.circleClosedParameter) {
      REQUIRE(loaded.program.genericVirtualSites.size() == 1);
      const auto& targets = loaded.program.genericVirtualSites[0].targets;
      REQUIRE(targets.size() == 1);
      CHECK(loaded.images[0].functions.size() == 2);
    }
  }
}

// spec: VM-LOAD-019(3), VM-GEN-011(3)
TEST_CASE("generic virtual call sites are in program-counter order whatever order their patches are listed in") {
  // The verifier finds a call's site by bisection, so the loader orders the
  // sites once per function, not at each patch.
  for (const bool descending : {false, true}) {
    INFO(descending);
    gvm::Options options;
    options.calls = 5;
    options.patchesDescending = descending;
    auto loaded = load(gvm::module(options));
    INFO(loaded.error);
    REQUIRE(loaded.ok);
    const auto& sites = loaded.images[0].functions[0].genericVirtualCallSites;
    REQUIRE(sites.size() == 5);
    for (std::size_t index = 1; index < sites.size(); ++index)
      CHECK(sites[index - 1].pc < sites[index].pc);
    const auto result = exec(loaded.program, FuncRef{0, 0});
    INFO(result.trapMsg);
    REQUIRE_FALSE(result.trapped);
    CHECK(result.value == 2);
  }
}

// spec: VM-LOAD-019(4)
TEST_CASE("a VirtualTemplate patch whose offset is past the code is refused, at any offset") {
  // The range check adds nothing to the offset: an offset within eleven of
  // the top of its range used to wrap past the check and read outside the code.
  for (const uint32_t delta : {uint32_t{4}, uint32_t{1} << 20, 0xFFFFFFF0u, 0xFFFFFFFFu}) {
    INFO(delta);
    gvm::Options options;
    options.patchOffsetDelta = delta - (delta > 0xFFFFFF00u ? 20u : 0u);
    const auto loaded = load(gvm::module(options));
    CHECK_FALSE(loaded.ok);
    CHECK(loaded.error.find("VirtualTemplate patch") != std::string::npos);
  }
}

// spec: VM-LOAD-019(3), VM-GEN-010(9)
TEST_CASE("a chain of inheriting closed classes listed leaf first draws on the loader's work allowance") {
  // Each inheriting pass merges the classes whose base is complete. Listed
  // leaf first, a chain takes one pass per class, and every pass reads every
  // table again: the passes are charged to the load's work allowance.
  SUBCASE("a chain a program could have loads, each class binding its base's slot") {
    NumbersOptions options;
    options.chain = 48;
    auto loaded = load(numbersModule(options));
    INFO(loaded.error);
    REQUIRE(loaded.ok);
    const auto& mapping = loaded.program.modules[0].rmodTypeRuntimeIds;
    const auto numbers = mapping[kNumbers];
    const auto leaf = mapping[mapping.size() - 1];
    REQUIRE(loaded.program.classVtables[leaf].vtable.size() == 1);
    CHECK(loaded.program.classVtables[leaf].vtable[0] == loaded.program.classVtables[numbers].vtable[0]);
    CHECK(instantiatesClassTemplate(loaded.program, leaf, mapping[kNode]));
  }
  SUBCASE("a chain of thousands is refused before its passes are costly") {
    NumbersOptions options;
    options.chain = 3200;
    const auto loaded = load(numbersModule(options));
    CHECK_FALSE(loaded.ok);
    CHECK(loaded.error == "vm.load: loader work budget exhausted");
  }
}

// ---- a recursion form for shapes in TYPES ------------------------------------

namespace {

RmodTypeRecord backReference(uint32_t depth) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::ShapeRecursion;
  type.recursionDepth = depth;
  return type;
}

// {n: T?} with its name at `nameSid`.
RmodTypeRecord nullableShapeOfN(uint32_t nameSid, uint32_t typeIndex) {
  auto shape = test::shapeOfN(nameSid, 0, typeIndex);
  shape.shapeMembers[0].type.nullability = RmodNullability::Nullable;
  return shape;
}

}  // namespace

// spec: RMOD-IDENTITY-006(1), RMOD-IDENTITY-006(2)
TEST_CASE("a shape back-reference is object at run time, and the shape keeps its runtime form") {
  auto library = test::shapeLibrary();
  const auto back = static_cast<uint32_t>(library.rmodTypes.size());
  library.rmodTypes.push_back(backReference(0));
  library.rmodTypes.push_back(nullableShapeOfN(3, back));  // {n: HR(0)?}
  library.rmodTypes.push_back(nullableShapeOfN(3, test::kShObject));  // {n: object?}, the erased spelling
  auto loaded = load(std::move(library));
  INFO(loaded.error);
  REQUIRE(loaded.ok);
  const auto& mapping = loaded.program.modules[0].rmodTypeRuntimeIds;
  CHECK(mapping[back] == mapping[test::kShObject]);
  // The recursive shape and its erased spelling have one runtime form, so one runtime interface.
  CHECK(mapping[back + 1] == mapping[back + 2]);
  CHECK(runtimeTypeKind(loaded.program, mapping[back + 1]) == RuntimeTypeKind::Interface);
}

// spec: RMOD-IDENTITY-006(2)
TEST_CASE("an importer of a recursive shape's contract links only to the same exact identity") {
  test::ShapeLibraryOptions contract;
  auto library = test::shapeLibrary(contract);
  const auto libraryBack = static_cast<uint32_t>(library.rmodTypes.size());
  library.rmodTypes.push_back(backReference(0));
  library.rmodTypes.push_back(nullableShapeOfN(3, libraryBack));
  for (auto& callable : library.rmodExportedCallables) {
    if (library.stringPool[callable.identity.nameSid] == "make")
      callable.signature.returnType = test::shapeClosed(libraryBack + 1);  // make(): {n: HR(0)?}
  }
  for (const bool exact : {true, false}) {
    INFO(exact);
    auto caller = test::shapeCaller();
    const auto back = static_cast<uint32_t>(caller.rmodTypes.size());
    caller.rmodTypes.push_back(backReference(0));
    // The same shape, or the one a recursive shape used to erase to.
    caller.rmodTypes.push_back(nullableShapeOfN(6, exact ? back : test::kShObject));
    caller.rmodImports[0].signature.returnType = test::shapeClosed(back + 1);
    std::vector<ModuleImage> images{caller, library};
    LoadedProgram program;
    std::string error;
    const auto ok = test::loadPinnedFixtures(images, program, &error);
    INFO(error);
    CHECK(ok == exact);
  }
}

// spec: RMOD-IDENTITY-006(3)
TEST_CASE("the shape back-reference fingerprint vector is shared with the managed builder") {
  // () -> {n: HR(0)?}: RecursiveShapeContractTests.TheBackReferenceFingerprintIsSharedWithTheLoader
  // computes the same words.
  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {"", "shape.recursion", "n"};
  image.rmodTypes = {test::shapeBuiltIn(RmodBuiltInType::Int32), test::shapeBuiltIn(RmodBuiltInType::Object),
                     test::shapeBuiltIn(RmodBuiltInType::Void), backReference(0), nullableShapeOfN(2, 3)};
  const auto signature = test::shapeSignature({}, 4);
  RmodTypeContractFingerprint fingerprint{};
  std::string error;
  REQUIRE(rebuildRmodSignatureFingerprint(image, signature, fingerprint, &error));
  CHECK(fingerprint.a == 2970156707158048336ull);
  CHECK(fingerprint.b == 494068885488466439ull);
  CHECK(fingerprint.c == 1383177616563150513ull);
  CHECK(fingerprint.d == 11992951588634599273ull);
}

// spec: RMOD-TEMPLATE-007(1)
TEST_CASE("an exported generic dispatch root binds every fingerprinted slot to its declared template") {
  for (int fault = 0; fault <= 4; ++fault) {
    auto image = gvm::module();
    const auto& body = image.rmodTemplates[gvm::tShapePick];
    RmodExportedType root{};
    root.identity.declarationKind = RmodSymbolDeclarationKind::Type;
    root.identity.ownerModuleSid = gvm::sModule;
    root.identity.namespacePath = {gvm::sApi};
    root.identity.nameSid = gvm::sShape;
    root.nominalTypeIndex = gvm::kShape;
    root.bodyIndex = gvm::kShape;
    RmodExportedMethod method{};
    method.identity = body.identity;
    method.nameSid = body.identity.nameSid;
    method.genericParameters = body.genericParameters;
    method.signature = body.signature;
    method.virtualSlot = fault == 1 ? 1u : 0u;
    if (fault == 2)
      method.signature.returnType = test::generic_base::closed(gvm::kF64);
    if (fault != 3)
      root.methods.push_back(method);
    if (fault == 4)
      image.rmodGenericDispatch.erase(image.rmodGenericDispatch.begin());
    std::string error;
    REQUIRE_MESSAGE(rebuildRmodTypeContractFingerprint(image, root, root.fingerprint, &error), error);
    image.rmodExportedTypes.push_back(root);
    const auto loaded = load(std::move(image));
    INFO(loaded.error);
    REQUIRE(loaded.ok == (fault == 0));
    if (fault == 4)
      CHECK(loaded.error.find("generic slot") != std::string::npos);
    else if (fault != 0)
      CHECK(loaded.error.find("exported generic slot") != std::string::npos);
  }
}
