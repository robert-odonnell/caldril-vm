#pragma once
// In-memory RMOD modules with program-wide shape identities.
//
// The library "shape.lib" spells S = {n: i32} (TYPES kind 8). Its class C
// lists S (get n = 5, set n does nothing); its class D lists nothing; it
// exports `make(): object` (a C) and `other(): object` (a D).
// The caller "shape.main" spells its own S' (by default {n: i32} too),
// imports `make` or `other`, and runs one of the probes on the result.

#include <cstdint>
#include <string>
#include <vector>

#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/module_image.h"
#include "support/bytecode_builder.h"

namespace caldril::vm::test {

inline constexpr uint32_t kShI32 = 0, kShBool = 1, kShObject = 2, kShVoid = 3, kShShape = 4, kShClass = 5,
                          kShOther = 6, kShTid = 7;

inline RmodTypeRecord shapeBuiltIn(RmodBuiltInType kind) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::BuiltIn;
  type.builtInKind = kind;
  return type;
}

// {name: i32} with the given flags, its name at `nameSid`.
inline RmodTypeRecord shapeOfN(uint32_t nameSid, uint8_t flags = 0, uint32_t typeIndex = kShI32) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::Shape;
  RmodTypeRecord::ShapeMember member;
  member.nameSid = nameSid;
  member.kind = RmodShapeMemberKind::Property;
  member.flags = flags;
  member.type = RmodClosedTypeUse{typeIndex, RmodNullability::NonNullable};
  type.shapeMembers.push_back(member);
  return type;
}

inline RmodTypeReference shapeClosed(uint32_t typeIndex,
                                     RmodNullability nullability = RmodNullability::NonNullable) {
  RmodTypeReference reference{};
  reference.kind = RmodTypeReferenceKind::Closed;
  reference.closedType = RmodClosedTypeUse{typeIndex, nullability};
  return reference;
}

inline RmodFunctionSignature shapeSignature(std::vector<uint32_t> parameters, uint32_t result,
                                            RmodNullability resultNullability = RmodNullability::NonNullable) {
  RmodFunctionSignature signature{};
  for (const auto parameter : parameters)
    signature.parameters.push_back(RmodParameterType{RmodClosedTypeUse{parameter, RmodNullability::NonNullable},
                                                     RmodPassStyle::Value, RmodMutability::Immutable});
  signature.returnType = RmodClosedTypeUse{result, resultNullability};
  return signature;
}

struct ShapeLibraryOptions {
  // The getter's signature result, kShI32 for the identity's contract.
  uint32_t getterResult = kShI32;
  // The exported `make`'s contract result: object (the body's), or the shape.
  uint32_t makeContractResult = kShObject;
};

// stringPool: 0 "", 1 "shape.lib", 2 "Api", 3 "n", 4 "C", 5 "make", 6 "get_n", 7 "set_n", 8 "D", 9 "other"
inline ModuleImage shapeLibrary(const ShapeLibraryOptions& options = {}) {
  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {"", "shape.lib", "Api", "n", "C", "make", "get_n", "set_n", "D", "other"};
  auto nominal = [](uint32_t nameSid) {
    RmodTypeRecord type{};
    type.kind = RmodTypeKind::Nominal;
    type.moduleIdentitySid = 1;
    type.namespacePath = {2};
    type.nameSid = nameSid;
    return type;
  };
  image.rmodTypes = {shapeBuiltIn(RmodBuiltInType::Int32), shapeBuiltIn(RmodBuiltInType::Boolean),
                     shapeBuiltIn(RmodBuiltInType::Object), shapeBuiltIn(RmodBuiltInType::Void),
                     shapeOfN(3), nominal(4), nominal(8)};
  image.rmodI32TypeIndex = kShI32;
  for (const auto type : {kShClass, kShOther}) {
    RmodModuleTypeLayout layout{};
    layout.typeIndex = type;
    layout.kind = RmodModuleLayoutKind::HeapObject;
    layout.headerSize = 4;
    layout.size = 4;
    layout.alignment = 4;
    image.rmodTypeLayouts.push_back(layout);
  }

  auto exported = [&](uint32_t nameSid, uint32_t classType) {
    BytecodeBuilder code;
    RmodBodyPatchSite patch{};
    patch.kind = RmodBodyPatchKind::ConstTid;
    patch.destination = RmodOperandLocation{0, 1};
    patch.type = shapeClosed(classType);
    code.emitNewObj(0);
    code.emitRet(0);
    VmFunction function;
    function.name = image.stringPool[nameSid];
    function.regCount = 2;
    function.regTypes = {VmValueType::Object, VmValueType::TypeId};
    function.code = code.takeCode();
    RmodFunctionRecord record{};
    record.identity.ownerModuleSid = 1;
    record.identity.namespacePath = {2};
    record.identity.nameSid = nameSid;
    record.signature = shapeSignature({}, kShObject);
    record.body.codeSize = static_cast<uint32_t>(function.code.size());
    record.body.patches = {patch};
    image.functions.push_back(std::move(function));
    image.rmodFunctions.push_back(std::move(record));
    RmodExportedCallable callable{};
    callable.identity = image.rmodFunctions.back().identity;
    callable.signature.returnType = shapeClosed(nameSid == 5 ? options.makeContractResult : kShObject);
    callable.bodyIndex = static_cast<uint32_t>(image.functions.size() - 1);
    image.rmodExportedCallables.push_back(std::move(callable));
  };
  exported(5, kShClass);
  exported(9, kShOther);

  auto method = [&](uint32_t nameSid, bool setter) {
    BytecodeBuilder code;
    code.emitI32Const(0, setter ? 0 : 5);
    code.emitRet(0);
    VmFunction function;
    function.name = image.stringPool[nameSid];
    function.regCount = 1;
    function.regTypes = {VmValueType::I32};
    function.localCount = setter ? 2 : 1;
    function.argCount = setter ? 2 : 1;
    function.localTypes = setter ? std::vector<VmValueType>{VmValueType::Object, VmValueType::I32}
                                 : std::vector<VmValueType>{VmValueType::Object};
    function.code = code.takeCode();
    RmodFunctionRecord record{};
    record.identity.ownerKind = RmodFunctionOwnerKind::Type;
    record.identity.ownerTypeIndex = kShClass;
    record.identity.nameSid = nameSid;
    record.identity.declarationKind = RmodSymbolDeclarationKind::InstanceMethod;
    record.signature = setter ? shapeSignature({kShI32}, kShVoid) : shapeSignature({}, options.getterResult);
    record.body.codeSize = static_cast<uint32_t>(function.code.size());
    image.functions.push_back(std::move(function));
    image.rmodFunctions.push_back(std::move(record));
    return static_cast<uint32_t>(image.functions.size() - 1);
  };
  const auto getter = method(6, false);
  const auto setter = method(7, true);
  RmodModuleClassDispatch c{};
  c.classTypeIndex = kShClass;
  RmodModuleInterfaceDispatch listing{};
  listing.interfaceTypeIndex = kShShape;
  listing.signatures = {shapeSignature({}, options.getterResult), shapeSignature({kShI32}, kShVoid)};
  listing.methods = {RmodDispatchTarget{RmodDispatchTargetKind::Local, getter},
                     RmodDispatchTarget{RmodDispatchTargetKind::Local, setter}};
  c.interfaces = {listing};
  image.rmodDispatchTables = {c};
  return image;
}

struct ShapeCallerOptions {
  enum class Probe : uint8_t { TypeTest, RawCall, MakeIface, Cast, MakeIfaceIdentity };
  Probe probe = Probe::TypeTest;
  // The caller's own spelling of the shape.
  uint8_t shapeFlags = 0;
  // Import `other` (a D, listing nothing) instead of `make` (a C).
  bool importOther = false;
};

// stringPool: 0 "", 1 "shape.main", 2 "Api", 3 "main", 4 "shape.lib", 5 "make"/"other", 6 "n"
inline ModuleImage shapeCaller(const ShapeCallerOptions& options = {}) {
  using Probe = ShapeCallerOptions::Probe;
  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {"", "shape.main", "Api", "main", "shape.lib", options.importOther ? "other" : "make", "n"};
  image.rmodTypes = {shapeBuiltIn(RmodBuiltInType::Int32), shapeBuiltIn(RmodBuiltInType::Boolean),
                     shapeBuiltIn(RmodBuiltInType::Object), shapeBuiltIn(RmodBuiltInType::Void),
                     shapeOfN(6, options.shapeFlags)};
  image.rmodI32TypeIndex = kShI32;

  BytecodeBuilder code;
  std::vector<RmodBodyPatchSite> patches;
  auto constTid = [&](uint16_t rd, uint32_t typeIndex) {
    RmodBodyPatchSite patch{};
    patch.kind = RmodBodyPatchKind::ConstTid;
    patch.destination = RmodOperandLocation{static_cast<uint32_t>(code.code().size()), 1};
    patch.type = shapeClosed(typeIndex);
    patches.push_back(patch);
    code.emitConstTid(rd, 0);
  };
  // r0 = the operation of r4 against the shape.
  auto typeOperation = [&](Op op) {
    RmodBodyPatchSite patch{};
    patch.kind = RmodBodyPatchKind::ConstTid;
    patch.destination = RmodOperandLocation{static_cast<uint32_t>(code.code().size()), 2};
    patch.type = shapeClosed(kShShape);
    patches.push_back(patch);
    const uint16_t answer = op == Op::CAST ? 6 : 5;
    code.emitTypeOperation(op, answer, 4);
    code.emitMov(0, answer);
  };
  std::vector<RmodIndirectCallEvidence> evidence;
  code.emitCallImportWindow(0);  // r0 = the library's object
  code.emitMov(4, 0);
  switch (options.probe) {
    case Probe::TypeTest:
      typeOperation(Op::TYPE_TEST);
      break;
    case Probe::RawCall: {
      code.emitMov(1, 4);
      RmodIndirectCallEvidence call{};
      call.instructionOffset = static_cast<uint32_t>(code.code().size());
      call.kind = RmodIndirectCallDispatchKind::Interface;
      call.dispatchType = shapeClosed(kShShape);
      call.slot = 0;
      call.signature.returnType = shapeClosed(kShI32);
      evidence.push_back(call);
      code.emitCallIfaceWindow(1, 0, 1, 0);
      break;
    }
    case Probe::MakeIface:
    case Probe::MakeIfaceIdentity:
      constTid(2, kShShape);
      code.emitMakeIface(3, 4, 2);
      // 1 when MAKE_IFACE returned the very handle it was given.
      code.emitI32Eq(0, 3, 4);
      break;
    case Probe::Cast:
      typeOperation(Op::CAST);
      code.emitI32Eq(5, 6, 4);
      code.emitMov(0, 5);
      break;
  }
  code.emitRet(0);

  VmFunction main;
  main.name = "main";
  main.regCount = 7;
  // CAST and TYPE_TEST need register kinds. Without them the verifier skips kind checks
  // (VM-VER-012(6)).
  if (options.probe == Probe::TypeTest || options.probe == Probe::Cast) {
    main.regTypes = {VmValueType::Handle, VmValueType::Handle, VmValueType::Handle, VmValueType::Object,
                     VmValueType::Object, VmValueType::Bool, VmValueType::Object};
    main.regRoles.assign(main.regCount, RmodValueSlotRole::Ordinary);
    for (std::size_t r = 0; r < 3; ++r)
      main.regRoles[r] = RmodValueSlotRole::Transport;
  }
  main.code = code.takeCode();
  image.functions.push_back(main);
  RmodFunctionRecord record{};
  record.identity.ownerModuleSid = 1;
  record.identity.namespacePath = {2};
  record.identity.nameSid = 3;
  record.signature = shapeSignature({}, kShI32);
  record.body.codeSize = static_cast<uint32_t>(image.functions[0].code.size());
  record.body.patches = patches;
  record.body.indirectCalls = evidence;
  image.rmodFunctions.push_back(record);

  RmodImport import{};
  import.kind = RmodImportKind::Callable;
  import.target.ownerModuleSid = 4;
  import.target.namespacePath = {2};
  import.target.nameSid = 5;
  import.signature.returnType = shapeClosed(kShObject);
  image.rmodImports.push_back(std::move(import));
  return image;
}

}  // namespace caldril::vm::test
