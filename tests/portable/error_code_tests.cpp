// Module-scoped error codes and the exception payload (// VM-TRAP-005, -008, -009, -012, -014, -015; VM-LOAD-004, -017; VM-GC-007(3);
// VM-TRAP-012(2)). The suite runs in the native build and, under Node, in the
// WebAssembly build (eng/build-wasm.sh --test), so both machines are held to
// the same cases.
//
// The fixture is an in-memory RMOD module, "err.lib", in the namespace Api:
// - classes Problem { n: i32 }, SubProblem extends Problem, and Other { n: i32 };
// - ERROR_CODES: 0 Error (payload Problem, exported), 1 Failure (no payload,
//   exported), 2 Hidden (no payload, not exported).

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "doctest.h"
#include "runtime/vm/error_codes.h"
#include "runtime/vm/exception_roots.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace {

using namespace caldril::vm;

enum : uint32_t { kI32 = 0, kBool = 1, kObject = 2, kVoid = 3, kProblem = 4, kSub = 5, kOther = 6 };
enum : uint32_t {
  sEmpty, sModule, sApi, sProblem, sSub, sOther, sError, sFailure, sHidden, sMain, sMessage,
  sThrower, sCaller, sLocal, sLibrary, sMissing,
};

constexpr uint16_t kError = kFirstProgramCodeOperand + 0;
constexpr uint16_t kFailure = kFirstProgramCodeOperand + 1;
constexpr uint16_t kHidden = kFirstProgramCodeOperand + 2;

// Registers: r0 r1 r2 handles (results, intrinsic arguments), r3 an i32,
// r4 a type id, r5 the kept payload, r6 a scratch object, r7 an i32.
const std::vector<VmValueType> kRegisters = {
    VmValueType::Handle, VmValueType::Handle, VmValueType::Handle, VmValueType::I32,
    VmValueType::TypeId, VmValueType::Object, VmValueType::Object, VmValueType::I32};
// r0 to r2 are the Transport window, as both compilers' are (VM-VER-013(3)):
// results and intrinsic arguments are staged through them.
const std::vector<RmodValueSlotRole> kRoles = {
    RmodValueSlotRole::Transport, RmodValueSlotRole::Transport, RmodValueSlotRole::Transport,
    RmodValueSlotRole::Ordinary, RmodValueSlotRole::Ordinary, RmodValueSlotRole::Ordinary,
    RmodValueSlotRole::Ordinary, RmodValueSlotRole::Ordinary};

uint16_t intrinsic(IntrinsicId id) { return static_cast<uint16_t>(id); }

RmodTypeRecord builtIn(RmodBuiltInType kind) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::BuiltIn;
  type.builtInKind = kind;
  return type;
}

RmodTypeRecord nominal(uint32_t moduleSid, uint32_t nameSid) {
  RmodTypeRecord type{};
  type.kind = RmodTypeKind::Nominal;
  type.moduleIdentitySid = moduleSid;
  type.namespacePath = {sApi};
  type.nameSid = nameSid;
  return type;
}

RmodTypeReference closed(uint32_t typeIndex) {
  RmodTypeReference reference{};
  reference.kind = RmodTypeReferenceKind::Closed;
  reference.closedType = RmodClosedTypeUse{typeIndex, RmodNullability::NonNullable};
  return reference;
}

RmodSymbolIdentity codeIdentity(uint32_t moduleSid, uint32_t nameSid) {
  RmodSymbolIdentity identity{};
  identity.ownerKind = RmodFunctionOwnerKind::Namespace;
  identity.ownerModuleSid = moduleSid;
  identity.namespacePath = {sApi};
  identity.nameSid = nameSid;
  identity.declarationKind = RmodSymbolDeclarationKind::ErrorCode;
  return identity;
}

RmodErrorCodeEntry definition(uint32_t moduleSid, uint32_t nameSid, bool exported,
                              std::optional<uint32_t> payload) {
  RmodErrorCodeEntry entry{};
  entry.kind = RmodErrorCodeEntryKind::Definition;
  entry.identity = codeIdentity(moduleSid, nameSid);
  entry.exported = exported;
  if (payload)
    entry.payloadType = RmodClosedTypeUse{*payload, RmodNullability::NonNullable};
  return entry;
}

// One function body: its bytecode, handlers and regions, with ConstTid patches
// for the classes it makes.
struct Body {
  BytecodeBuilder code;
  std::vector<RmodBodyPatchSite> patches;
  struct Handler {
    VmFunction::HandlerKind kind;
    LabelId target;
    uint16_t code;
  };
  struct Region {
    LabelId start;
    LabelId end;
    std::vector<Handler> handlers;
  };
  std::vector<Region> regions;

  // rd = new class(typeIndex), with n = value.
  void make(uint16_t rd, uint32_t typeIndex, int32_t value) {
    RmodBodyPatchSite patch{};
    patch.kind = RmodBodyPatchKind::ConstTid;
    patch.destination = RmodOperandLocation{static_cast<uint32_t>(code.code().size()), 1};
    patch.type = closed(typeIndex);
    patches.push_back(patch);
    code.emitNewObj(rd);
    code.emitI32Const(3, value);
    code.emitStField(rd, 0, 3);
  }
  void typeWitness(uint16_t rd, uint32_t typeIndex) {
    RmodBodyPatchSite patch{};
    patch.kind = RmodBodyPatchKind::ConstTid;
    patch.destination = RmodOperandLocation{static_cast<uint32_t>(code.code().size()), 1};
    patch.type = closed(typeIndex);
    patches.push_back(patch);
    code.emitConstTid(rd, 0);
  }
  void attach(uint16_t payload) {
    code.emitMov(1, payload);
    code.emitIntrinsic(intrinsic(IntrinsicId::TrapSetPayload), 1);
  }
  void message(uint32_t sid) {
    code.emitStringConst(1, sid);
    code.emitIntrinsic(intrinsic(IntrinsicId::TrapSetMessage), 1);
  }
  void returnConst(int32_t value) {
    code.emitI32Const(3, value);
    code.emitMov(0, 3);
    code.emitRet(0);
  }
};

struct Module {
  ModuleImage image;

  explicit Module(std::vector<std::string> strings, uint32_t moduleSid = sModule) {
    image.moduleNameSid = moduleSid;
    image.stringPool = std::move(strings);
    image.rmodTypes = {builtIn(RmodBuiltInType::Int32), builtIn(RmodBuiltInType::Boolean),
                       builtIn(RmodBuiltInType::Object), builtIn(RmodBuiltInType::Void),
                       nominal(moduleSid, sProblem), nominal(moduleSid, sSub), nominal(moduleSid, sOther)};
    image.rmodI32TypeIndex = kI32;
    for (const auto type : {kProblem, kSub, kOther}) {
      RmodModuleTypeLayout layout{};
      layout.typeIndex = type;
      layout.kind = RmodModuleLayoutKind::HeapObject;
      layout.headerSize = 4;
      layout.size = 8;
      layout.alignment = 4;
      RmodModuleFieldLayout field{};
      field.offset = 4;
      field.size = 4;
      field.alignment = 4;
      field.typeIndex = kI32;
      layout.fields = {field};
      image.rmodTypeLayouts.push_back(layout);
    }
    for (const auto type : {kProblem, kSub, kOther}) {
      RmodModuleClassDispatch dispatch{};
      dispatch.classTypeIndex = type;
      if (type == kSub)
        dispatch.baseTypeIndex = kProblem;
      image.rmodDispatchTables.push_back(dispatch);
    }
  }

  // Adds a function (namespace Api) and returns its index.
  uint16_t function(uint32_t nameSid, Body& body, bool exported = false) {
    body.code.patchLabels();
    VmFunction fn;
    fn.name = image.stringPool[nameSid];
    fn.regCount = static_cast<uint16_t>(kRegisters.size());
    fn.regTypes = kRegisters;
    fn.regRoles = kRoles;
    fn.code = body.code.takeCode();
    fn.labelOffsets = body.code.labelOffsets();
    for (const auto& region : body.regions) {
      VmFunction::VmTryRegion projected{};
      projected.startPc = fn.labelOffsets[region.start.index];
      projected.endPc = fn.labelOffsets[region.end.index];
      projected.handlerStart = static_cast<uint16_t>(fn.handlers.size());
      projected.handlerCount = static_cast<uint16_t>(region.handlers.size());
      for (const auto& handler : region.handlers)
        fn.handlers.push_back({handler.kind, fn.labelOffsets[handler.target.index],
                               handler.kind == VmFunction::HandlerKind::Catch ? handler.code : uint16_t(0)});
      fn.tryRegions.push_back(projected);
    }
    RmodFunctionRecord record{};
    record.identity.ownerModuleSid = image.moduleNameSid;
    record.identity.namespacePath = {sApi};
    record.identity.nameSid = nameSid;
    record.signature.returnType = RmodClosedTypeUse{kI32, RmodNullability::NonNullable};
    record.body.codeSize = static_cast<uint32_t>(fn.code.size());
    record.body.patches = body.patches;
    image.functions.push_back(std::move(fn));
    image.rmodFunctions.push_back(record);
    const auto index = static_cast<uint16_t>(image.functions.size() - 1);
    if (exported) {
      RmodExportedCallable callable{};
      callable.identity = record.identity;
      callable.signature.returnType = closed(kI32);
      callable.bodyIndex = index;
      image.rmodExportedCallables.push_back(std::move(callable));
    }
    return index;
  }
};

const std::vector<std::string> kLibraryStrings = {
    "", "err.lib", "Api", "Problem", "SubProblem", "Other", "Error", "Failure", "Hidden", "main",
    "the message", "thrower", "caller", "Local", "err.lib", "Missing"};
const std::vector<std::string> kCallerStrings = {
    "", "err.main", "Api", "Problem", "SubProblem", "Other", "Error", "Failure", "Hidden", "main",
    "the message", "thrower", "caller", "Local", "err.lib", "Missing"};

Module library() {
  Module module(kLibraryStrings);
  module.image.rmodErrorCodes = {definition(sModule, sError, true, kProblem),
                                 definition(sModule, sFailure, true, std::nullopt),
                                 definition(sModule, sHidden, false, std::nullopt)};
  return module;
}

struct Run {
  bool loaded = false;
  std::string loadError;
  VmExecResult result;
};

Run run(std::vector<ModuleImage> images, uint16_t entryModule, uint16_t entryFunction,
        const VmConfig& config = {}) {
  Run out;
  LoadedProgram program;
  out.loaded = test::loadPinnedFixtures(images, program, &out.loadError);
  if (out.loaded)
    out.result = exec(program, FuncRef{entryModule, entryFunction}, config);
  return out;
}

Run runMain(Body& body, Module module = library(), const VmConfig& config = {}) {
  const auto main = module.function(sMain, body);
  return run({module.image}, 0, main, config);
}

// try { <raise> } with the given handlers; each handler returns its own value.
Run guardedRaise(const std::function<void(Body&)>& thrower,
                 const std::vector<std::pair<VmFunction::HandlerKind, uint16_t>>& handlers) {
  Body body;
  const auto start = body.code.newLabel();
  const auto end = body.code.newLabel();
  body.code.bind(start);
  thrower(body);
  body.code.bind(end);
  body.returnConst(0);
  Body::Region region{start, end, {}};
  int32_t value = 1;
  for (const auto& [kind, code] : handlers) {
    const auto target = body.code.newLabel();
    body.code.bind(target);
    body.returnConst(value++);
    region.handlers.push_back({kind, target, code});
  }
  body.regions.push_back(region);
  return runMain(body);
}

void throwError(Body& body, uint32_t payloadType = kProblem, uint16_t code = kError) {
  body.make(5, payloadType, 41);
  body.attach(5);
  body.code.emitThrow(code);
}

} // namespace

// spec: VM-TRAP-005(1), VM-TRAP-014(2)
TEST_CASE("a program code is caught only by its exact handler, and not by AssertFail") {
  using Kind = VmFunction::HandlerKind;
  const auto exact = guardedRaise([](Body& body) { throwError(body); },
      {{Kind::Catch, static_cast<uint16_t>(TrapCode::AssertFail)}, {Kind::Catch, kFailure}, {Kind::Catch, kError}});
  REQUIRE_MESSAGE(exact.loaded, exact.loadError);
  INFO(exact.result.trapMsg);
  CHECK_FALSE(exact.result.trapped);
  CHECK(exact.result.value == 3);

  const auto other = guardedRaise([](Body& body) { throwError(body); },
      {{Kind::Catch, static_cast<uint16_t>(TrapCode::AssertFail)}, {Kind::Catch, kFailure}});
  REQUIRE(other.loaded);
  CHECK(other.result.trapped);
  CHECK(other.result.code == TrapCode::ProgramCode);
  CHECK(other.result.codeName == "err.lib.Api.Error");

  // A catalogue THROW is still caught by its catalogue handler, never by a
  // program code's.
  const auto catalogue = guardedRaise(
      [](Body& body) { body.code.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail)); },
      {{Kind::Catch, kError}, {Kind::Catch, static_cast<uint16_t>(TrapCode::AssertFail)}});
  REQUIRE(catalogue.loaded);
  CHECK_FALSE(catalogue.result.trapped);
  CHECK(catalogue.result.value == 2);
}

// spec: VM-TRAP-014(1)
TEST_CASE("a catch of a program code receives ProgramCode in r1 and nothing in r0") {
  Body body;
  const auto start = body.code.newLabel();
  const auto end = body.code.newLabel();
  const auto handler = body.code.newLabel();
  body.code.bind(start);
  throwError(body);
  body.code.bind(end);
  body.returnConst(0);
  body.code.bind(handler);
  // r0 * 1000 + r1
  body.code.emitMov(7, 0);
  for (int power = 0; power < 3; ++power)
    body.code.emitI32TimesTen(7, 3);
  body.code.emitI32Add(7, 7, 1);
  body.code.emitMov(0, 7);
  body.code.emitRet(0);
  body.regions.push_back({start, end, {{VmFunction::HandlerKind::Catch, handler, kError}}});
  const auto ran = runMain(body);
  REQUIRE_MESSAGE(ran.loaded, ran.loadError);
  INFO(ran.result.trapMsg);
  CHECK(ran.result.value == static_cast<int32_t>(TrapCode::ProgramCode));
}

// spec: VM-TRAP-012(3)
TEST_CASE("trap_payload returns the thrown handle in a catch, and null outside one") {
  Body body;
  const auto outside = body.code.newLabel();
  const auto start = body.code.newLabel();
  const auto end = body.code.newLabel();
  const auto handler = body.code.newLabel();
  body.code.emitIntrinsic(intrinsic(IntrinsicId::TrapPayload), 0);
  body.code.emitI32Const(3, 0);
  body.code.emitI32Eq(7, 0, 3);
  body.code.emitBrTrue(7, outside);
  body.returnConst(9);
  body.code.bind(outside);
  body.code.bind(start);
  throwError(body);
  body.code.bind(end);
  body.returnConst(0);
  body.code.bind(handler);
  body.code.emitIntrinsic(intrinsic(IntrinsicId::TrapPayload), 0);
  body.code.emitMov(6, 0);
  // 100 when the handle is the thrown one, plus its field.
  body.code.emitI32Eq(7, 6, 5);
  body.code.emitI32TimesTen(7, 3);
  body.code.emitI32TimesTen(7, 3);
  body.code.emitLdField(3, 6, 0);
  body.code.emitI32Add(7, 7, 3);
  body.code.emitMov(0, 7);
  body.code.emitRet(0);
  body.regions.push_back({start, end, {{VmFunction::HandlerKind::Catch, handler, kError}}});
  const auto ran = runMain(body);
  REQUIRE_MESSAGE(ran.loaded, ran.loadError);
  INFO(ran.result.trapMsg);
  CHECK_FALSE(ran.result.trapped);
  CHECK(ran.result.value == 141);
}

// spec: VM-TRAP-012(3)
TEST_CASE("payload identity survives RETHROW_HANDLER and a Finally resume") {
  enum class Again { RethrowHandler, Finally };
  for (const auto again : {Again::RethrowHandler, Again::Finally}) {
    Body body;
    const auto start = body.code.newLabel();
    const auto innerEnd = body.code.newLabel();
    const auto inner = body.code.newLabel();
    const auto outerEnd = body.code.newLabel();
    const auto outer = body.code.newLabel();
    body.code.bind(start);
    body.message(sMessage);
    throwError(body);
    body.code.bind(innerEnd);
    body.returnConst(0);
    body.code.bind(inner);
    if (again == Again::RethrowHandler)
      body.code.emitRethrowHandler(inner);
    else
      body.code.emitEndFinally();
    body.code.bind(outerEnd);
    body.returnConst(0);
    body.code.bind(outer);
    body.code.emitIntrinsic(intrinsic(IntrinsicId::TrapPayload), 0);
    body.code.emitMov(6, 0);
    body.code.emitI32Eq(7, 6, 5);
    body.code.emitIntrinsic(intrinsic(IntrinsicId::TrapMessage), 0);
    body.code.emitI32Const(3, 0);
    body.code.emitI32Ne(3, 0, 3);
    body.code.emitI32Add(7, 7, 3);
    body.code.emitMov(0, 7);
    body.code.emitRet(0);
    const auto kind = again == Again::Finally ? VmFunction::HandlerKind::Finally : VmFunction::HandlerKind::Catch;
    body.regions.push_back({start, innerEnd, {{kind, inner, kError}}});
    body.regions.push_back({start, outerEnd, {{VmFunction::HandlerKind::Catch, outer, kError}}});
    const auto ran = runMain(body);
    REQUIRE_MESSAGE(ran.loaded, ran.loadError);
    INFO(static_cast<int>(again));
    INFO(ran.result.trapMsg);
    CHECK_FALSE(ran.result.trapped);
    // The same handle, and the message travelled with it.
    CHECK(ran.result.value == 2);
  }
}

// spec: VM-TRAP-015(1)
TEST_CASE("a payload that breaks its code's contract hard-traps TypeMismatch, uncaught") {
  using Kind = VmFunction::HandlerKind;
  const std::vector<std::pair<std::string, std::function<void(Body&)>>> cases = {
      {"a payload of another class", [](Body& body) { throwError(body, kOther); }},
      {"a payload on a code without a payload type", [](Body& body) { throwError(body, kProblem, kFailure); }},
      {"a payload on a catalogue code",
       [](Body& body) { throwError(body, kProblem, static_cast<uint16_t>(TrapCode::AssertFail)); }},
      {"no payload on a code with a payload type", [](Body& body) { body.code.emitThrow(kError); }},
  };
  // Not named `raise`: doctest breaks into a debugger with raise(SIGTRAP).
  for (const auto& [name, thrower] : cases) {
    const auto ran = guardedRaise(thrower, {{Kind::Catch, kError}, {Kind::Catch, kFailure},
        {Kind::Catch, static_cast<uint16_t>(TrapCode::AssertFail)}, {Kind::Finally, 0}});
    INFO(name);
    REQUIRE_MESSAGE(ran.loaded, ran.loadError);
    INFO(ran.result.trapMsg);
    CHECK(ran.result.trapped);
    CHECK(ran.result.code == TrapCode::TypeMismatch);
  }
  // A subclass passes.
  const auto sub = guardedRaise([](Body& body) { throwError(body, kSub); }, {{Kind::Catch, kError}});
  REQUIRE(sub.loaded);
  CHECK_FALSE(sub.result.trapped);
  CHECK(sub.result.value == 1);
}

// spec: VM-TRAP-012(2)
TEST_CASE("an assert discards a pending payload and message") {
  Body body;
  const auto firstStart = body.code.newLabel();
  const auto firstEnd = body.code.newLabel();
  const auto first = body.code.newLabel();
  const auto secondStart = body.code.newLabel();
  const auto secondEnd = body.code.newLabel();
  const auto second = body.code.newLabel();
  const auto noMessage = body.code.newLabel();
  const auto noPayload = body.code.newLabel();
  const auto silent = body.code.newLabel();
  body.make(5, kProblem, 41);
  body.message(sMessage);
  body.attach(5);
  body.code.bind(firstStart);
  body.code.emitI32Const(3, 0);
  body.code.emitMov(1, 3);
  body.code.emitIntrinsic(intrinsic(IntrinsicId::Assert), 1);
  body.code.bind(firstEnd);
  body.returnConst(0);
  body.code.bind(first);
  body.code.emitIntrinsic(intrinsic(IntrinsicId::TrapMessage), 0);
  body.code.emitI32Const(3, 0);
  body.code.emitI32Eq(7, 0, 3);
  body.code.emitBrTrue(7, noMessage);
  body.returnConst(7);
  body.code.bind(noMessage);
  body.code.emitIntrinsic(intrinsic(IntrinsicId::TrapPayload), 0);
  body.code.emitI32Eq(7, 0, 3);
  body.code.emitBrTrue(7, noPayload);
  body.returnConst(8);
  body.code.bind(noPayload);
  // Had the payload stayed pending, this catalogue THROW would trap.
  body.code.bind(secondStart);
  body.code.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail));
  body.code.bind(secondEnd);
  body.returnConst(0);
  body.code.bind(second);
  body.code.emitIntrinsic(intrinsic(IntrinsicId::TrapMessage), 0);
  body.code.emitI32Const(3, 0);
  body.code.emitI32Eq(7, 0, 3);
  body.code.emitBrTrue(7, silent);
  body.returnConst(6);
  body.code.bind(silent);
  body.returnConst(1);
  const auto assertFail = static_cast<uint16_t>(TrapCode::AssertFail);
  body.regions.push_back({firstStart, firstEnd, {{VmFunction::HandlerKind::Catch, first, assertFail}}});
  body.regions.push_back({secondStart, secondEnd, {{VmFunction::HandlerKind::Catch, second, assertFail}}});
  const auto ran = runMain(body);
  REQUIRE_MESSAGE(ran.loaded, ran.loadError);
  INFO(ran.result.trapMsg);
  CHECK_FALSE(ran.result.trapped);
  CHECK(ran.result.value == 1);
}

// spec: VM-TRAP-008(4)
TEST_CASE("the report of a cross-frame rethrow starts at the raise site") {
  auto module = library();
  Body thrower;
  thrower.message(sMessage);
  thrower.code.emitThrow(kFailure);
  thrower.returnConst(0);
  const auto throwerIndex = module.function(sThrower, thrower);
  Body caller;
  const auto start = caller.code.newLabel();
  const auto end = caller.code.newLabel();
  const auto handler = caller.code.newLabel();
  caller.code.bind(start);
  caller.code.emitCall(throwerIndex);
  caller.code.bind(end);
  caller.returnConst(0);
  caller.code.bind(handler);
  caller.code.emitRethrowHandler(handler);
  caller.regions.push_back({start, end, {{VmFunction::HandlerKind::Catch, handler, kFailure}}});
  const auto ran = runMain(caller, module);
  REQUIRE_MESSAGE(ran.loaded, ran.loadError);
  const auto& result = ran.result;
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::ProgramCode);
  CHECK(result.codeName == "err.lib.Api.Failure");
  CHECK(result.trapMsg.find("the message") != std::string::npos);
  REQUIRE(result.stack.size() == 2);
  CHECK(result.stack[0].funcName == "thrower");
  CHECK(result.stack[1].funcName == "main");
}

// spec: VM-LOAD-017(2), VM-TRAP-005(1)
TEST_CASE("two modules each declaring Error get distinct codes, and an import names the exporter's") {
  // err.lib exports thrower(), which throws its Failure; err.main declares
  // its own Failure and imports err.lib's.
  auto libraryModule = library();
  Body thrower;
  thrower.code.emitThrow(kFailure);
  thrower.returnConst(0);
  const auto throwerIndex = libraryModule.function(sThrower, thrower, true);
  (void)throwerIndex;

  for (const bool importIt : {false, true}) {
    Module caller(kCallerStrings);
    caller.image.rmodErrorCodes = {definition(sModule, sFailure, true, std::nullopt)};
    RmodImport callable{};
    callable.kind = RmodImportKind::Callable;
    callable.target.ownerModuleSid = sLibrary;
    callable.target.namespacePath = {sApi};
    callable.target.nameSid = sThrower;
    callable.signature.returnType = closed(kI32);
    caller.image.rmodImports.push_back(callable);
    if (importIt) {
      RmodImport code{};
      code.kind = RmodImportKind::ErrorCode;
      code.target = codeIdentity(sLibrary, sFailure);
      caller.image.rmodImports.push_back(code);
      RmodErrorCodeEntry entry{};
      entry.kind = RmodErrorCodeEntryKind::Import;
      entry.importOrdinal = 1;
      caller.image.rmodErrorCodes.push_back(entry);
    }
    Body main;
    const auto start = main.code.newLabel();
    const auto end = main.code.newLabel();
    const auto own = main.code.newLabel();
    const auto imported = main.code.newLabel();
    main.code.bind(start);
    main.code.emitCallImportWindow(0);
    main.code.bind(end);
    main.returnConst(0);
    main.code.bind(own);
    main.returnConst(1);
    main.code.bind(imported);
    main.returnConst(2);
    Body::Region region{start, end, {{VmFunction::HandlerKind::Catch, own, kFirstProgramCodeOperand}}};
    if (importIt)
      region.handlers.push_back({VmFunction::HandlerKind::Catch, imported, kFirstProgramCodeOperand + 1});
    main.regions.push_back(region);
    const auto mainIndex = caller.function(sMain, main);
    const auto ran = run({libraryModule.image, caller.image}, 1, mainIndex);
    INFO(importIt);
    REQUIRE_MESSAGE(ran.loaded, ran.loadError);
    INFO(ran.result.trapMsg);
    if (importIt) {
      CHECK_FALSE(ran.result.trapped);
      CHECK(ran.result.value == 2);
    } else {
      CHECK(ran.result.trapped);
      CHECK(ran.result.code == TrapCode::ProgramCode);
      CHECK(ran.result.codeName == "err.lib.Api.Failure");
    }
  }
}

// spec: VM-LOAD-017(2)
TEST_CASE("code ids follow identity order, whatever order modules load in") {
  Module first(kLibraryStrings);
  first.image.rmodErrorCodes = {definition(sModule, sHidden, false, std::nullopt),
                                definition(sModule, sError, true, kProblem)};
  Module second(kCallerStrings);
  second.image.rmodErrorCodes = {definition(sModule, sFailure, true, std::nullopt)};
  std::vector<std::vector<std::string>> names;
  std::vector<std::vector<uint32_t>> ids;
  for (const bool reversed : {false, true}) {
    std::vector<ModuleImage> images = reversed
        ? std::vector<ModuleImage>{second.image, first.image}
        : std::vector<ModuleImage>{first.image, second.image};
    LoadedProgram program;
    std::string error;
    REQUIRE_MESSAGE(test::loadPinnedFixtures(images, program, &error), error);
    std::vector<std::string> order;
    for (const auto& code : program.errorCodes)
      order.push_back(code.displayName);
    names.push_back(order);
    const auto& lib = program.modules[reversed ? 1 : 0].codeRuntimeIds;
    const auto& main = program.modules[reversed ? 0 : 1].codeRuntimeIds;
    ids.push_back({lib[0], lib[1], main[0]});
  }
  CHECK(names[0] == names[1]);
  CHECK(ids[0] == ids[1]);
  // "err.lib" < "err.main"; within err.lib, "Error" < "Hidden".
  CHECK(names[0] == std::vector<std::string>{"err.lib.Api.Error", "err.lib.Api.Hidden", "err.main.Api.Failure"});
  CHECK(ids[0] == std::vector<uint32_t>{kFirstProgramRuntimeCode + 1, kFirstProgramRuntimeCode,
                                        kFirstProgramRuntimeCode + 2});
}

// spec: VM-LOAD-017(3), VM-LOAD-017(4), VM-LOAD-004(4)
TEST_CASE("error code links are refused with their own errors") {
  auto withImport = [](uint32_t nameSid, std::optional<uint32_t> payload) {
    Module caller(kCallerStrings);
    RmodImport code{};
    code.kind = RmodImportKind::ErrorCode;
    code.target = codeIdentity(sLibrary, nameSid);
    if (payload)
      code.expectedPayloadType = RmodClosedTypeUse{*payload, RmodNullability::NonNullable};
    caller.image.rmodImports.push_back(code);
    RmodErrorCodeEntry entry{};
    entry.kind = RmodErrorCodeEntryKind::Import;
    caller.image.rmodErrorCodes.push_back(entry);
    return caller;
  };
  struct Case {
    std::string name;
    std::vector<ModuleImage> images;
    std::string error;
  };
  auto duplicate = library();
  duplicate.image.rmodErrorCodes.push_back(definition(sModule, sError, false, std::nullopt));
  auto notAClass = library();
  notAClass.image.rmodErrorCodes[0].payloadType = RmodClosedTypeUse{kObject, RmodNullability::NonNullable};
  const std::vector<Case> cases = {
      {"a missing code", {library().image, withImport(sMissing, std::nullopt).image}, "ErrorCodeImportNotFound"},
      {"an unexported code", {library().image, withImport(sHidden, std::nullopt).image}, "ErrorCodeNotExported"},
      {"a payload expected where none is declared", {library().image, withImport(sFailure, kProblem).image},
       "ErrorCodePayloadMismatch"},
      {"no payload expected where one is declared", {library().image, withImport(sError, std::nullopt).image},
       "ErrorCodePayloadMismatch"},
      {"another class expected", {library().image, withImport(sError, kProblem).image}, "ErrorCodePayloadMismatch"},
      {"a duplicate definition", {duplicate.image}, "duplicate error code"},
      {"a payload type that is not a class", {notAClass.image}, "not a class"},
  };
  for (const auto& entry : cases) {
    auto images = entry.images;
    LoadedProgram program;
    std::string error;
    INFO(entry.name);
    CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
    INFO(error);
    CHECK(error.find(entry.error) != std::string::npos);
  }
}

// spec: VM-TRAP-016(1)
TEST_CASE("the verifier holds THROW to a catalogue code or an ERROR_CODES entry") {
  const auto module = library();
  auto check = [&](uint16_t operand) {
    BytecodeBuilder code;
    code.emitThrow(operand);
    auto fn = test::buildFunction("f", 1, 0, code);
    fn.regTypes = {VmValueType::I32};
    std::string error;
    return verifyFunction(module.image, fn, &error);
  };
  for (const uint16_t refused : {uint16_t(0), uint16_t(31), uint16_t(32), uint16_t(273), uint16_t(0x7FFF),
                                 uint16_t(kFirstProgramCodeOperand + 3), uint16_t(0xFFFF)}) {
    INFO(refused);
    CHECK_FALSE(check(refused));
  }
  for (const uint16_t accepted : {uint16_t(1), uint16_t(17), uint16_t(30), kError, kFailure, kHidden}) {
    INFO(accepted);
    CHECK(check(accepted));
  }
}

// spec: VM-TRAP-012(2)
TEST_CASE("the verifier requires trap_set_payload's register to hold a reference") {
  const auto module = library();
  auto check = [&](std::vector<VmValueType> types) {
    BytecodeBuilder code;
    code.emitIntrinsic(intrinsic(IntrinsicId::TrapSetPayload), 1);
    code.emitRet(0);
    auto fn = test::buildFunction("f", 2, 0, code);
    fn.regTypes = std::move(types);
    std::string error;
    return verifyFunction(module.image, fn, &error);
  };
  CHECK_FALSE(check({VmValueType::I32, VmValueType::I32}));
  CHECK_FALSE(check({VmValueType::I32, VmValueType::F64}));
  CHECK_FALSE(check({}));
  CHECK(check({VmValueType::I32, VmValueType::Object}));
  CHECK(check({VmValueType::I32, VmValueType::Handle}));
}

// spec: VM-GC-007(3)
TEST_CASE("a payload held only by one exception holder survives a collection, and goes with its last holder") {
  using Holder = std::function<void(Fiber&, VmException)>;
  const std::vector<std::pair<std::string, Holder>> holders = {
      {"pending", [](Fiber& f, VmException e) { f.pending = e; }},
      {"fault", [](Fiber& f, VmException e) { f.fault = e; }},
      {"joinFault", [](Fiber& f, VmException e) { f.joinFault = e; }},
      {"pendingThrowPayload", [](Fiber& f, VmException e) { f.pendingThrowPayload = e.payload; }},
      {"caught", [](Fiber& f, VmException e) { f.stack.back().exceptionState().caught = e; }},
      {"caughtByHandler", [](Fiber& f, VmException e) { f.stack.back().exceptionState().caughtByHandler.emplace(12u, e); }},
      {"unwindException", [](Fiber& f, VmException e) { f.stack.back().exceptionState().unwindException = e; }},
      {"unwindCaughtAtEntry", [](Fiber& f, VmException e) { f.stack.back().exceptionState().unwindCaughtAtEntry = e; }},
      {"a suspended finally's exception",
       [](Fiber& f, VmException e) { f.stack.back().exceptionState().unwindStack.push_back({{}, e, std::nullopt}); }},
      {"a suspended finally's caught exception",
       [](Fiber& f, VmException e) { f.stack.back().exceptionState().unwindStack.push_back({{}, std::nullopt, e}); }},
  };
  for (const auto& [name, hold] : holders) {
    INFO(name);
    LoadedProgram program;
    program.classLayouts.resize(2);
    program.classLayouts[1].isValid = true;
    program.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
    program.typeIsRef = {0, 1};
    GcMemoryManager memory{VmConfig{}};
    VmException exception{};
    exception.code = kFirstProgramRuntimeCode;
    exception.payload = static_cast<VmCell>(static_cast<uint32_t>(
        memory.allocObject(1, program.classLayouts[1].totalSlots())));
    memory.allocObject(1, program.classLayouts[1].totalSlots());  // unreachable
    auto fiber = std::make_unique<Fiber>();
    fiber->stack.emplace_back();
    hold(*fiber, exception);
    auto collect = [&] {
      RootSetView roots;
      roots.program = &program;
      appendFiberRoots(*fiber, roots);
      memory.collect(roots);
      return memory.stats().liveObjects;
    };
    CHECK(collect() == 1);
    fiber = std::make_unique<Fiber>();
    CHECK(collect() == 0);
  }
}

// spec: VM-TRAP-014(3)
TEST_CASE("a code operand prints as its catalogue name or its display name") {
  const auto module = library();
  CHECK(codeOperandText(module.image, static_cast<uint16_t>(TrapCode::AssertFail)) == "AssertFail");
  CHECK(codeOperandText(module.image, kError) == "err.lib.Api.Error");
  CHECK(codeOperandText(module.image, kHidden) == "err.lib.Api.Hidden");
}
