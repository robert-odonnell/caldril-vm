#pragma once
// An in-memory RMOD module for interface calls: two classes,
// two interfaces, and a `main` that makes one object and calls through
// CALL_IFACE, with indirect-call evidence, ConstTid patches and ITABLES
// dispatch tables the loader resolves as it would a decoded module.
//
// TYPES: 0 i32, 1 object, 2 class C, 3 interface I, 4 interface J,
//        5 class D, 6 bool, 7 string, 8 interface K (listed by no class).
// I: slot 0 run() -> i32, slot 1 self() -> object.   J: slot 0 other() -> i32.
// C lists I (run = 42, self = its receiver) and J (other = 7);
// D lists J only (other = 9).

#include <cstdint>
#include <string>
#include <vector>

#include "runtime/vm/module_image.h"
#include "support/bytecode_builder.h"

namespace caldril::vm::test {

struct InterfaceCallOptions {
  enum class Receiver : uint8_t { C, D, BoxOfCAtJ, Undefined, Null, String };
  enum class Evidence : uint8_t { Exact, Missing, Duplicate, Stray, VirtualKind, OtherSlot };

  uint16_t flags = 1;
  Receiver receiver = Receiver::C;
  uint32_t dispatchType = 3;   // the site's interface (TYPES index)
  uint32_t slot = 0;           // encoded and evidence slot
  // The evidence signature's result type; defaults to the slot's.
  int32_t evidenceResultType = -1;
  Evidence evidence = Evidence::Exact;
  // Compare the call's result with the receiver's handle (for self()).
  bool compareWithReceiver = false;
  // How many calls `main` makes in a loop (the last result is returned).
  int32_t calls = 1;
};

inline constexpr uint32_t kIfaceI32 = 0, kIfaceObject = 1, kIfaceC = 2, kIfaceI = 3, kIfaceJ = 4,
                          kIfaceD = 5, kIfaceBool = 6, kIfaceString = 7, kIfaceK = 8;

inline RmodTypeRecord ifaceBuiltIn(RmodBuiltInType kind) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::BuiltIn;
  type.builtInKind = kind;
  return type;
}

inline RmodTypeRecord ifaceNominal(uint32_t nameSid) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::Nominal;
  type.moduleIdentitySid = 1;
  type.namespacePath = {2};
  type.nameSid = nameSid;
  return type;
}

inline RmodTypeReference ifaceClosed(uint32_t typeIndex,
                                     RmodNullability nullability = RmodNullability::NonNullable) {
  RmodTypeReference reference{};
  reference.kind = RmodTypeReferenceKind::Closed;
  reference.closedType = RmodClosedTypeUse{typeIndex, nullability};
  return reference;
}

inline RmodFunctionSignature ifaceSignature(uint32_t result, bool nullable = false) {
  RmodFunctionSignature signature{};
  signature.returnType = RmodClosedTypeUse{
      result, nullable ? RmodNullability::Nullable : RmodNullability::NonNullable};
  return signature;
}

inline ModuleImage interfaceCallModule(const InterfaceCallOptions& options = {}) {
  ModuleImage image;
  image.moduleNameSid = 1;
  image.stringPool = {"", "iface.module", "Api", "C", "I", "J", "D", "run", "self",
                      "other", "main", "text", "K"};
  image.rmodTypes = {
      ifaceBuiltIn(RmodBuiltInType::Int32), ifaceBuiltIn(RmodBuiltInType::Object),
      ifaceNominal(3), ifaceNominal(4), ifaceNominal(5), ifaceNominal(6),
      ifaceBuiltIn(RmodBuiltInType::Boolean), ifaceBuiltIn(RmodBuiltInType::String),
      ifaceNominal(12)};
  image.rmodI32TypeIndex = kIfaceI32;

  for (const auto type : {kIfaceC, kIfaceD}) {
    RmodModuleTypeLayout layout{};
    layout.typeIndex = type;
    layout.kind = RmodModuleLayoutKind::HeapObject;
    layout.headerSize = 4;
    layout.size = 4;
    layout.alignment = 4;
    image.rmodTypeLayouts.push_back(layout);
  }

  // main: make the receiver, call through it `calls` times, return.
  BytecodeBuilder main;
  std::vector<RmodBodyPatchSite> patches;
  // The next instruction names this type.
  auto typeHere = [&](uint32_t typeIndex) {
    RmodBodyPatchSite patch{};
    patch.kind = RmodBodyPatchKind::ConstTid;
    patch.destination = RmodOperandLocation{static_cast<uint32_t>(main.code().size()), 1};
    patch.type = ifaceClosed(typeIndex);
    patches.push_back(patch);
  };
  auto constTid = [&](uint16_t rd, uint32_t typeIndex) {
    typeHere(typeIndex);
    main.emitConstTid(rd, 0);
  };
  using Receiver = InterfaceCallOptions::Receiver;
  switch (options.receiver) {
    case Receiver::C:
    case Receiver::BoxOfCAtJ:
      typeHere(kIfaceC);
      main.emitNewObj(1);
      break;
    case Receiver::D:
      typeHere(kIfaceD);
      main.emitNewObj(1);
      break;
    case Receiver::Undefined:
      main.emitLdLocal(1, 0);  // an unset object local
      break;
    case Receiver::Null:
      main.emitI32Const(1, 4);
      break;
    case Receiver::String:
      main.emitStringConst(1, 11);
      break;
  }
  main.emitMov(3, 1);
  if (options.receiver == Receiver::BoxOfCAtJ) {
    constTid(2, kIfaceJ);
    main.emitMakeIface(1, 1, 2);
  }
  main.emitI32Const(4, options.calls);
  main.emitI32Const(5, -1);
  const auto loop = main.newLabel();
  main.bind(loop);
  main.emitMov(1, 3);
  if (options.receiver == Receiver::BoxOfCAtJ)
    main.emitMakeIface(1, 1, 2);  // the same box: MAKE_IFACE keeps an existing one at J
  const auto callPc = static_cast<uint32_t>(main.code().size());
  main.emitCallIfaceWindow(1, 0, options.flags, options.slot);
  main.emitI32Add(4, 4, 5);
  main.emitI32Const(6, 0);
  main.emitI32Lt(6, 6, 4);
  main.emitBrTrue(6, loop);
  if (options.compareWithReceiver) {
    main.emitI32Eq(6, 0, 3);
    main.emitRet(6);
  } else {
    main.emitRet(0);
  }
  main.patchLabels();

  VmFunction mainFunction;
  mainFunction.name = "main";
  mainFunction.regCount = 7;
  const bool returnsObject = options.dispatchType == kIfaceI && options.slot == 1;
  mainFunction.regTypes = {returnsObject ? VmValueType::Object : VmValueType::I32,
                           options.receiver == InterfaceCallOptions::Receiver::String
                               ? VmValueType::Handle : VmValueType::Object,
                           VmValueType::TypeId,
                           options.receiver == InterfaceCallOptions::Receiver::String
                               ? VmValueType::Handle : VmValueType::Object,
                           VmValueType::I32, VmValueType::I32, VmValueType::Bool};
  mainFunction.localCount = 1;
  mainFunction.localTypes = {VmValueType::Object};
  mainFunction.code = main.takeCode();
  mainFunction.labelOffsets = main.labelOffsets();

  RmodFunctionRecord mainRecord{};
  mainRecord.identity.ownerModuleSid = 1;
  mainRecord.identity.namespacePath = {2};
  mainRecord.identity.nameSid = 10;
  mainRecord.signature = ifaceSignature(kIfaceI32);
  mainRecord.body.codeSize = static_cast<uint32_t>(mainFunction.code.size());
  mainRecord.body.patches = patches;

  // The site's evidence, as the options say.
  using Evidence = InterfaceCallOptions::Evidence;
  RmodIndirectCallEvidence evidence{};
  evidence.instructionOffset = callPc;
  evidence.kind = options.evidence == Evidence::VirtualKind
      ? RmodIndirectCallDispatchKind::Virtual
      : RmodIndirectCallDispatchKind::Interface;
  evidence.dispatchType = ifaceClosed(options.dispatchType);
  evidence.slot = options.evidence == Evidence::OtherSlot ? options.slot + 1 : options.slot;
  const auto slotResult = options.dispatchType == kIfaceI && options.slot == 1 ? kIfaceObject : kIfaceI32;
  const auto evidenceResult = options.evidenceResultType >= 0
      ? static_cast<uint32_t>(options.evidenceResultType)
      : slotResult;
  evidence.signature.returnType = ifaceClosed(
      evidenceResult, evidenceResult == kIfaceObject ? RmodNullability::Nullable
                                                     : RmodNullability::NonNullable);
  switch (options.evidence) {
    case Evidence::Missing:
      break;
    case Evidence::Duplicate:
      mainRecord.body.indirectCalls = {evidence, evidence};
      break;
    case Evidence::Stray: {
      auto stray = evidence;
      stray.instructionOffset = 0;  // the first CONST_TID or load
      mainRecord.body.indirectCalls = {evidence, stray};
      break;
    }
    default:
      mainRecord.body.indirectCalls = {evidence};
      break;
  }

  // Methods: local 0 is the receiver.
  auto method = [&](const char* name, uint32_t owner, uint32_t nameSid, bool returnsSelf,
                    int32_t value) {
    BytecodeBuilder code;
    if (returnsSelf)
      code.emitLdLocal(0, 0);
    else
      code.emitI32Const(0, value);
    code.emitRet(0);
    VmFunction function;
    function.name = name;
    function.regCount = 1;
    function.regTypes = {returnsSelf ? VmValueType::Object : VmValueType::I32};
    function.localCount = 1;
    function.argCount = 1;
    function.localTypes = {VmValueType::Object};
    function.code = code.takeCode();
    RmodFunctionRecord record{};
    record.identity.ownerKind = RmodFunctionOwnerKind::Type;
    record.identity.ownerTypeIndex = owner;
    record.identity.nameSid = nameSid;
    record.identity.declarationKind = RmodSymbolDeclarationKind::InstanceMethod;
    record.signature = returnsSelf ? ifaceSignature(kIfaceObject, true) : ifaceSignature(kIfaceI32);
    record.body.codeSize = static_cast<uint32_t>(function.code.size());
    image.functions.push_back(std::move(function));
    image.rmodFunctions.push_back(std::move(record));
    return static_cast<uint32_t>(image.functions.size() - 1);
  };
  image.functions.push_back(std::move(mainFunction));
  image.rmodFunctions.push_back(std::move(mainRecord));
  const auto cRun = method("C.run", kIfaceC, 7, false, 42);
  const auto cSelf = method("C.self", kIfaceC, 8, true, 0);
  const auto cOther = method("C.other", kIfaceC, 9, false, 7);
  const auto dOther = method("D.other", kIfaceD, 9, false, 9);

  auto local = [](uint32_t index) { return RmodDispatchTarget{RmodDispatchTargetKind::Local, index}; };
  RmodModuleClassDispatch c{};
  c.classTypeIndex = kIfaceC;
  RmodModuleInterfaceDispatch cI{};
  cI.interfaceTypeIndex = kIfaceI;
  cI.signatures = {ifaceSignature(kIfaceI32), ifaceSignature(kIfaceObject, true)};
  cI.methods = {local(cRun), local(cSelf)};
  RmodModuleInterfaceDispatch cJ{};
  cJ.interfaceTypeIndex = kIfaceJ;
  cJ.signatures = {ifaceSignature(kIfaceI32)};
  cJ.methods = {local(cOther)};
  c.interfaces = {cI, cJ};
  RmodModuleClassDispatch d{};
  d.classTypeIndex = kIfaceD;
  RmodModuleInterfaceDispatch dJ{};
  dJ.interfaceTypeIndex = kIfaceJ;
  dJ.signatures = {ifaceSignature(kIfaceI32)};
  dJ.methods = {local(dOther)};
  d.interfaces = {dJ};
  image.rmodDispatchTables = {c, d};
  return image;
}

}  // namespace caldril::vm::test
