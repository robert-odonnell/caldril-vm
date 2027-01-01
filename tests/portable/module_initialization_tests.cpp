// Module initialization and per-isolate module state
// (RMOD-SECTIONS-008,
// VM-LOAD-018, VM-EXEC-016,
// VM-ISO-009, VM-VER-018). The
// suite runs in the native build and, under Node, in the WebAssembly build
// (eng/build-wasm.sh --test), so both machines are held to the same cases.
//
// Each fixture module "m.<x>" has, in the namespace Api, a class State
// { value: i32 } and MODULE_INIT naming its initializer, which builds a State,
// publishes it, and then calls the imports it is given. The module "m.log"
// exports record(x) -> i32, which appends a digit to its state
// (value = value * 10 + x) and returns it, so the order initializers ran in
// reads off the digits.

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "doctest.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/isolate/execution_context.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/module_initialization.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/vm_decode.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

namespace {

using namespace caldril::vm;

enum : uint32_t { kI32 = 0, kVoid = 1, kState = 2, kOther = 3, kU8 = 4, kBytes = 5 };

// r0 r1 r2 handles (results, intrinsic and call arguments), r3 an i32, r4 a
// type id, r5 r6 objects, r7 an i32, r8 an array.
const std::vector<VmValueType> kRegisters = {
    VmValueType::Handle, VmValueType::Handle, VmValueType::Handle, VmValueType::I32,
    VmValueType::TypeId, VmValueType::Object, VmValueType::Object, VmValueType::I32,
    VmValueType::Array};
// r0 to r2 are the Transport window, as both compilers' are (VM-VER-013(3)).
const std::vector<RmodValueSlotRole> kRoles = {
    RmodValueSlotRole::Transport, RmodValueSlotRole::Transport, RmodValueSlotRole::Transport,
    RmodValueSlotRole::Ordinary, RmodValueSlotRole::Ordinary, RmodValueSlotRole::Ordinary,
    RmodValueSlotRole::Ordinary, RmodValueSlotRole::Ordinary, RmodValueSlotRole::Ordinary};

uint16_t intrinsic(IntrinsicId id) { return static_cast<uint16_t>(id); }

RmodTypeReference closed(uint32_t typeIndex) {
  RmodTypeReference reference{};
  reference.kind = RmodTypeReferenceKind::Closed;
  reference.closedType = RmodClosedTypeUse{typeIndex, RmodNullability::NonNullable};
  return reference;
}

struct Body {
  BytecodeBuilder code;
  std::vector<RmodBodyPatchSite> patches;
  struct Region {
    LabelId start;
    LabelId end;
    LabelId handler;
    uint16_t code;
  };
  std::vector<Region> regions;

  // r5 = new <typeIndex> { value }.
  void make(uint32_t typeIndex, int32_t value) {
    RmodBodyPatchSite patch{};
    patch.kind = RmodBodyPatchKind::ConstTid;
    patch.destination = RmodOperandLocation{static_cast<uint32_t>(code.code().size()), 1};
    patch.type = closed(typeIndex);
    patches.push_back(patch);
    code.emitNewObj(5);
    code.emitI32Const(3, value);
    code.emitStField(5, 0, 3);
  }
  // Publishes r5 as the module's state; r6 = the published handle.
  void publish() {
    code.emitMov(1, 5);
    code.emitIntrinsic(intrinsic(IntrinsicId::ModuleStatePublish), 1);
    code.emitMov(6, 0);
  }
  // r6 = this module's state.
  void state() {
    code.emitIntrinsic(intrinsic(IntrinsicId::ModuleState), 0);
    code.emitMov(6, 0);
  }
  // r0 = import(value).
  void callImport(uint16_t import, int32_t value) {
    code.emitI32Const(3, value);
    code.emitMov(1, 3);
    code.emitCallImportWindow(import);
  }
  void returnI32(uint16_t reg) {
    code.emitMov(0, reg);
    code.emitRet(0);
  }
  void returnConst(int32_t value) {
    code.emitI32Const(7, value);
    returnI32(7);
  }
};

struct Module {
  ModuleImage image;

  explicit Module(std::string name) {
    image.stringPool = {"", name, "Api", "State", "Other", "init", "main", "record", "child"};
    image.moduleNameSid = 1;
    RmodTypeRecord i32{}, voidType{}, state{}, other{}, u8{}, bytes{};
    i32.builtInKind = RmodBuiltInType::Int32;
    voidType.builtInKind = RmodBuiltInType::Void;
    u8.builtInKind = RmodBuiltInType::UInt8;
    for (auto* nominal : {&state, &other}) {
      nominal->kind = RmodTypeKind::Nominal;
      nominal->moduleIdentitySid = 1;
      nominal->namespacePath = {2};
    }
    state.nameSid = 3;
    other.nameSid = 4;
    bytes.kind = RmodTypeKind::Array;
    bytes.element = RmodClosedTypeUse{kU8, RmodNullability::NonNullable};
    image.rmodTypes = {i32, voidType, state, other, u8, bytes};
    image.rmodI32TypeIndex = kI32;
    for (const auto type : {kState, kOther}) {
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
      RmodModuleClassDispatch dispatch{};
      dispatch.classTypeIndex = type;
      image.rmodDispatchTables.push_back(dispatch);
    }
  }

  uint32_t sid(const std::string& text) {
    for (uint32_t i = 0; i < image.stringPool.size(); ++i)
      if (image.stringPool[i] == text) return i;
    image.stringPool.push_back(text);
    return static_cast<uint32_t>(image.stringPool.size() - 1);
  }

  // Adds a function in namespace Api and returns its index: no parameters
  // and an i32 result unless told otherwise.
  uint16_t function(const std::string& name, Body& body, uint32_t result = kI32,
                    std::vector<uint32_t> parameters = {}, bool exported = false) {
    body.code.patchLabels();
    VmFunction fn;
    fn.name = name;
    fn.regCount = static_cast<uint16_t>(kRegisters.size());
    fn.regTypes = kRegisters;
    fn.regRoles = kRoles;
    fn.argCount = static_cast<uint16_t>(parameters.size());
    fn.localCount = fn.argCount;
    for (const auto parameter : parameters)
      fn.localTypes.push_back(parameter == kBytes ? VmValueType::Array : VmValueType::I32);
    fn.code = body.code.takeCode();
    fn.labelOffsets = body.code.labelOffsets();
    for (const auto& region : body.regions) {
      VmFunction::VmTryRegion projected{};
      projected.startPc = fn.labelOffsets[region.start.index];
      projected.endPc = fn.labelOffsets[region.end.index];
      projected.handlerStart = static_cast<uint16_t>(fn.handlers.size());
      projected.handlerCount = 1;
      fn.handlers.push_back({VmFunction::HandlerKind::Catch, fn.labelOffsets[region.handler.index], region.code});
      fn.tryRegions.push_back(projected);
    }
    RmodFunctionRecord record{};
    record.identity.ownerModuleSid = image.moduleNameSid;
    record.identity.namespacePath = {2};
    record.identity.nameSid = sid(name);
    record.signature.returnType = RmodClosedTypeUse{result, RmodNullability::NonNullable};
    for (const auto parameter : parameters)
      record.signature.parameters.push_back(
          RmodParameterType{RmodClosedTypeUse{parameter, RmodNullability::NonNullable}});
    record.body.codeSize = static_cast<uint32_t>(fn.code.size());
    record.body.patches = body.patches;
    image.functions.push_back(std::move(fn));
    image.rmodFunctions.push_back(record);
    const auto index = static_cast<uint16_t>(image.functions.size() - 1);
    if (exported) {
      RmodExportedCallable callable{};
      callable.identity = record.identity;
      for (const auto parameter : parameters)
        callable.signature.parameters.push_back(RmodContractParameter{closed(parameter)});
      callable.signature.returnType = closed(result);
      callable.bodyIndex = index;
      image.rmodExportedCallables.push_back(std::move(callable));
    }
    return index;
  }

  // Imports m.log's record(x) -> i32 and returns the import's index.
  uint16_t importRecord() {
    RmodImport callable{};
    callable.kind = RmodImportKind::Callable;
    callable.target.ownerModuleSid = sid("m.log");
    callable.target.namespacePath = {2};
    callable.target.nameSid = sid("record");
    callable.signature.parameters.push_back(RmodContractParameter{closed(kI32)});
    callable.signature.returnType = closed(kI32);
    image.rmodImports.push_back(callable);
    return static_cast<uint16_t>(image.rmodImports.size() - 1);
  }

  // MODULE_INIT naming `initializer`, the State class, and the modules named.
  void initialization(uint16_t initializer, RmodModuleEffect effect,
                      const std::vector<std::string>& dependencies, uint32_t stateType = kState) {
    RmodModuleInitialization init{};
    init.initializer = initializer;
    init.stateTypeIndex = stateType;
    init.effect = effect;
    init.reasonSid = effect == RmodModuleEffect::Effectful ? sid(image.stringPool[1] + ": a call at top level") : 0;
    for (const auto& name : dependencies) {
      const auto nameSid = sid(name);
      auto found = std::find_if(image.rmodModuleReferences.begin(), image.rmodModuleReferences.end(),
          [&](const RmodModuleReference& reference) { return reference.identitySid == nameSid; });
      uint32_t ordinal = 0;
      if (found == image.rmodModuleReferences.end()) {
        ordinal = static_cast<uint32_t>(image.rmodModuleReferences.size());
        image.rmodModuleReferences.push_back({ordinal, nameSid});
      } else {
        ordinal = found->ordinal;
      }
      init.dependencies.push_back(ordinal);
    }
    std::sort(init.dependencies.begin(), init.dependencies.end());
    image.moduleInitialization = std::move(init);
  }
};

// m.log: init sets value 1; record(x) appends x; main records 4 and returns.
Module logModule(bool withMain = true) {
  Module module("m.log");
  Body init;
  init.make(kState, 1);
  init.publish();
  init.code.emitRet(0);
  const auto initializer = module.function("init", init, kVoid);
  Body record;
  record.state();
  record.code.emitLdField(3, 6, 0);
  record.code.emitI32TimesTen(3, 7);
  record.code.emitLdLocal(7, 0);
  record.code.emitI32Add(3, 3, 7);
  record.code.emitStField(6, 0, 3);
  record.returnI32(3);
  module.function("record", record, kI32, {kI32}, true);
  if (withMain) {
    // main records 4 through a direct call to record, function 1.
    Body main;
    main.code.emitI32Const(3, 4);
    main.code.emitMov(1, 3);
    main.code.emitCall(1);
    main.code.emitRet(0);
    module.function("main", main);
  }
  module.initialization(initializer, RmodModuleEffect::Inert, {});
  return module;
}

// m.<name>: init publishes a State and records `digit` in m.log.
Module caller(const std::string& name, int32_t digit, RmodModuleEffect effect,
              std::vector<std::string> dependencies) {
  Module module(name);
  const auto record = module.importRecord();
  Body init;
  init.make(kState, 0);
  init.publish();
  init.callImport(record, digit);
  init.code.emitRet(0);
  const auto initializer = module.function("init", init, kVoid);
  module.initialization(initializer, effect, dependencies);
  return module;
}

struct Run {
  bool loaded = false;
  std::string loadError;
  VmExecResult result;
  LoadedProgram program;
};

std::unique_ptr<Run> run(std::vector<ModuleImage> images, uint16_t entryModule, uint16_t entryFunction,
                         const VmConfig& config = {}) {
  auto out = std::make_unique<Run>();
  out->loaded = test::loadPinnedFixtures(images, out->program, &out->loadError);
  if (out->loaded)
    out->result = exec(out->program, FuncRef{entryModule, entryFunction}, config);
  return out;
}

std::string loadError(std::vector<ModuleImage> images) {
  LoadedProgram program;
  std::string error;
  CHECK_FALSE(test::loadPinnedFixtures(images, program, &error));
  return error;
}

bool contains(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

} // namespace

// spec: VM-EXEC-016(1), VM-EXEC-016(4), VM-EXEC-016(5)
TEST_CASE("a module's initializer publishes its state before the entry runs, and its code reads it") {
  auto log = logModule();
  const auto ran = run({log.image}, 0, 2);
  REQUIRE_MESSAGE(ran->loaded, ran->loadError);
  INFO(ran->result.trapMsg);
  CHECK_FALSE(ran->result.trapped);
  CHECK(ran->result.value == 14);
  REQUIRE(ran->program.initializationOrder.size() == 1);
}

// spec: VM-LOAD-018(2), VM-LOAD-018(3), VM-EXEC-016(1)
TEST_CASE("initializers run in dependency order, whatever order the modules load in") {
  for (const bool reversed : {false, true}) {
    auto log = logModule();
    auto b = caller("m.b", 2, RmodModuleEffect::Effectful, {"m.log"});
    auto c = caller("m.c", 3, RmodModuleEffect::Effectful, {"m.b", "m.log"});
    std::vector<ModuleImage> images = reversed
        ? std::vector<ModuleImage>{c.image, b.image, log.image}
        : std::vector<ModuleImage>{log.image, b.image, c.image};
    const auto ran = run(images, reversed ? 2 : 0, 2);
    INFO(reversed);
    REQUIRE_MESSAGE(ran->loaded, ran->loadError);
    INFO(ran->result.trapMsg);
    CHECK_FALSE(ran->result.trapped);
    // m.log's 1, m.b's 2, m.c's 3, then main's 4.
    CHECK(ran->result.value == 1234);
  }
}

// spec: VM-LOAD-018(3), VM-LOAD-018(5)
TEST_CASE("an inert module the dependencies leave unordered takes the canonical order, by identity") {
  for (const bool reversed : {false, true}) {
    auto log = logModule();
    // Neither depends on the other; m.a is inert, so there is no ambiguity.
    // The VM does not verify the producer's classification: the fixture's
    // "inert" module records a digit only to make the order visible.
    auto z = caller("m.z", 2, RmodModuleEffect::Effectful, {"m.log"});
    auto a = caller("m.a", 3, RmodModuleEffect::Inert, {"m.log"});
    std::vector<ModuleImage> images = reversed
        ? std::vector<ModuleImage>{a.image, z.image, log.image}
        : std::vector<ModuleImage>{log.image, z.image, a.image};
    const auto ran = run(images, reversed ? 2 : 0, 2);
    INFO(reversed);
    REQUIRE_MESSAGE(ran->loaded, ran->loadError);
    INFO(ran->result.trapMsg);
    // m.a before m.z: the least identity among those ready goes first.
    CHECK(ran->result.value == 1324);
  }
}

// spec: VM-LOAD-018(5)
TEST_CASE("two effectful modules the dependencies leave unordered are refused, naming both and why") {
  auto log = logModule();
  auto b = caller("m.b", 2, RmodModuleEffect::Effectful, {"m.log"});
  auto c = caller("m.c", 3, RmodModuleEffect::Effectful, {"m.log"});
  const auto error = loadError({log.image, b.image, c.image});
  INFO(error);
  CHECK(error == "vm.load: module initialization is ambiguous: 'm.b' and 'm.c' are both effectful "
                 "and neither depends on the other ('m.b': m.b: a call at top level; "
                 "'m.c': m.c: a call at top level)");
}

// spec: VM-LOAD-018(4)
TEST_CASE("an initialization cycle is refused, naming it") {
  auto log = logModule();
  auto b = caller("m.b", 2, RmodModuleEffect::Inert, {"m.c", "m.log"});
  auto c = caller("m.c", 3, RmodModuleEffect::Inert, {"m.b", "m.log"});
  const auto error = loadError({log.image, b.image, c.image});
  INFO(error);
  CHECK(error == "vm.load: module initialization cycle: 'm.b' -> 'm.c' -> 'm.b'");
}

// spec: VM-LOAD-018(2)
TEST_CASE("a dependency must be loaded and carry an initializer of its own") {
  auto log = logModule();
  auto plain = Module("m.plain");
  Body nothing;
  nothing.returnConst(0);
  plain.function("main", nothing);
  auto b = caller("m.b", 2, RmodModuleEffect::Inert, {"m.log", "m.plain"});
  auto error = loadError({log.image, plain.image, b.image});
  INFO(error);
  CHECK(contains(error, "depends on 'm.plain', which has no initializer"));
  error = loadError({log.image, b.image});
  INFO(error);
  CHECK(contains(error, "m.plain"));
}

// spec: VM-LOAD-018(1)
TEST_CASE("the initializer and the state class are checked at load") {
  const auto refused = [](const std::function<void(Module&)>& tamper, const std::string& expected) {
    // Function 0 is init, 1 record(x), 2 answer(), which nothing calls.
    auto log = logModule(false);
    Body answer;
    answer.returnConst(0);
    log.function("answer", answer);
    tamper(log);
    const auto error = loadError({log.image});
    INFO(error);
    CHECK(contains(error, expected));
  };
  refused([](Module& m) { m.image.moduleInitialization->initializer = 1; },
          "names an initializer that takes parameters");
  refused([](Module& m) { m.image.moduleInitialization->initializer = 2; },
          "names an initializer that returns a value");
  refused([](Module& m) {
            RmodExportedCallable exported{};
            exported.identity = m.image.rmodFunctions[0].identity;
            exported.signature.returnType = closed(kVoid);
            exported.bodyIndex = 0;
            m.image.rmodExportedCallables.push_back(exported);
          },
          "names an exported function as its initializer");
  refused([](Module& m) { m.image.moduleInitialization->stateTypeIndex = kI32; },
          "needs a non-generic class of its own module as its state type");
  refused([](Module& m) {
            for (auto& layout : m.image.rmodTypeLayouts)
              if (layout.typeIndex == kState) layout.isRecord = true;
          },
          "needs a heap-object class as its state type");
}

// spec: VM-EXEC-016(2)
TEST_CASE("an initializer that returns without publishing its state traps") {
  Module module("m.quiet");
  Body init;
  init.code.emitRet(0);
  const auto initializer = module.function("init", init, kVoid);
  Body main;
  main.returnConst(1);
  const auto entry = module.function("main", main);
  module.initialization(initializer, RmodModuleEffect::Inert, {});
  const auto ran = run({module.image}, 0, entry);
  REQUIRE_MESSAGE(ran->loaded, ran->loadError);
  CHECK(ran->result.trapped);
  CHECK(ran->result.code == TrapCode::InvalidIntrinsic);
  CHECK(contains(ran->result.trapMsg, "returned without publishing its module state"));
}

// spec: VM-EXEC-016(5)
TEST_CASE("state is published once, by the module's running initializer, as an instance of its state class") {
  enum class Misuse { Twice, FromMain, WrongClass };
  for (const auto misuse : {Misuse::Twice, Misuse::FromMain, Misuse::WrongClass}) {
    Module module("m.misuse");
    Body init;
    init.make(misuse == Misuse::WrongClass ? kOther : kState, 1);
    init.publish();
    if (misuse == Misuse::Twice) {
      init.make(kState, 2);
      init.publish();
    }
    init.code.emitRet(0);
    const auto initializer = module.function("init", init, kVoid);
    Body main;
    if (misuse == Misuse::FromMain) {
      main.make(kState, 3);
      main.publish();
    }
    main.returnConst(1);
    const auto entry = module.function("main", main);
    module.initialization(initializer, RmodModuleEffect::Inert, {});
    const auto ran = run({module.image}, 0, entry);
    INFO(static_cast<int>(misuse));
    REQUIRE_MESSAGE(ran->loaded, ran->loadError);
    INFO(ran->result.trapMsg);
    CHECK(ran->result.trapped);
    CHECK(ran->result.code == (misuse == Misuse::WrongClass ? TrapCode::TypeMismatch : TrapCode::InvalidIntrinsic));
  }
}

// spec: VM-EXEC-016(4)
TEST_CASE("a module's state read before its initializer published it traps") {
  // m.early calls m.log's record from its initializer but does not depend on
  // m.log, and sorts before it: m.log's state does not exist yet.
  auto log = logModule();
  auto early = caller("m.early", 2, RmodModuleEffect::Inert, {});
  const auto ran = run({log.image, early.image}, 0, 2);
  REQUIRE_MESSAGE(ran->loaded, ran->loadError);
  CHECK(ran->result.trapped);
  CHECK(ran->result.code == TrapCode::InvalidIntrinsic);
  CHECK(contains(ran->result.trapMsg, "read before its module's initializer published it"));
}

// spec: VM-EXEC-016(3)
TEST_CASE("an exception an initializer does not handle ends the run, and the entry's handlers never see it") {
  Module module("m.throws");
  Body init;
  init.make(kState, 1);
  init.publish();
  init.code.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail));
  init.code.emitRet(0);
  const auto initializer = module.function("init", init, kVoid);
  // main: try { return 1 } catch (AssertFail) { return 9 }, the region
  // covering its first instruction.
  Body main;
  const auto start = main.code.newLabel();
  const auto end = main.code.newLabel();
  const auto handler = main.code.newLabel();
  main.code.bind(start);
  main.returnConst(1);
  main.code.bind(end);
  main.code.bind(handler);
  main.returnConst(9);
  main.regions.push_back({start, end, handler, static_cast<uint16_t>(TrapCode::AssertFail)});
  const auto entry = module.function("main", main);
  module.initialization(initializer, RmodModuleEffect::Effectful, {});
  const auto ran = run({module.image}, 0, entry);
  REQUIRE_MESSAGE(ran->loaded, ran->loadError);
  INFO(ran->result.trapMsg);
  CHECK(ran->result.trapped);
  CHECK(ran->result.code == TrapCode::AssertFail);
  CHECK(ran->result.value != 9);
}

// spec: VM-ISO-009(3)
TEST_CASE("a published state is a root for the isolate's lifetime") {
  auto log = logModule(false);
  Body main;
  main.make(kState, 0);  // collects
  main.code.emitI32Const(3, 4);
  main.code.emitMov(1, 3);
  main.code.emitCall(1);
  main.make(kState, 0);  // collects
  main.code.emitI32Const(3, 5);
  main.code.emitMov(1, 3);
  main.code.emitCall(1);
  main.code.emitRet(0);
  const auto entry = log.function("main", main);
  const auto ran = run({log.image}, 0, entry, test::collectAtEveryAllocation());
  REQUIRE_MESSAGE(ran->loaded, ran->loadError);
  INFO(ran->result.trapMsg);
  CHECK_FALSE(ran->result.trapped);
  CHECK(ran->result.value == 145);
}

// spec: VM-EXEC-016(1), VM-MACH-003(1)
TEST_CASE("a stepped session runs the initializers as a run does") {
  auto log = logModule();
  std::vector<ModuleImage> images{log.image};
  LoadedProgram program;
  std::string error;
  REQUIRE_MESSAGE(test::loadPinnedFixtures(images, program, &error), error);
  auto session = VmSession::create(program, FuncRef{0, 2});
  CHECK(session.resourceUsage().peakCallDepth == 2);
  const auto result = session.run();
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
  CHECK(result.value == 14);
}

// spec: OPCODE-006(4), HOST-STEP-002(1), VM-DIAG-014(3)
TEST_CASE("an initializer RET pays for the next initializer frame as it creates it") {
  constexpr uint16_t kExtra = 4096;
  const auto units = [](uint16_t extra) {
    const auto initializerOf = [](Module& module) {
      Body init;
      init.make(kState, 1);
      init.publish();
      init.code.emitRet(0);
      const auto index = module.function("init", init, kVoid);
      module.initialization(index, RmodModuleEffect::Inert, {});
      return index;
    };
    Module first("m.first");
    initializerOf(first);
    Module second("m.second");
    const auto initializer = initializerOf(second);
    auto& wide = second.image.functions[initializer];
    wide.regCount += extra;
    wide.regTypes.resize(wide.regCount, VmValueType::I32);
    wide.regRoles.resize(wide.regCount, RmodValueSlotRole::Ordinary);
    Body main;
    main.returnConst(1);
    const auto entry = second.function("main", main);

    std::vector<ModuleImage> images{first.image, second.image};
    LoadedProgram program;
    std::string error;
    REQUIRE_MESSAGE(test::loadPinnedFixtures(images, program, &error), error);
    const auto snapshot = VmSession::prepareInitialization(
        program, FuncRef{1, entry}, kDefaultGcAllocThreshold, error);
    REQUIRE_MESSAGE(snapshot, error);
    return snapshot->units;
  };
  CHECK(units(kExtra) - units(0) == kExtra * 8 / 16);
}

// spec: VM-ISO-009(1), VM-ISO-009(2)
TEST_CASE("every isolate runs the initializers for a state of its own") {
  // child(bytes): value = state.value + 1, stored back; bytes[0] = value.
  auto log = logModule(false);
  Body child;
  child.state();
  child.code.emitLdField(3, 6, 0);
  child.code.emitI32Const(7, 1);
  child.code.emitI32Add(3, 3, 7);
  child.code.emitStField(6, 0, 3);
  child.code.emitLdLocal(8, 0);
  child.code.emitMov(1, 8);
  child.code.emitI32Const(7, 0);
  child.code.emitMov(2, 7);
  child.code.emitIntrinsic(intrinsic(IntrinsicId::ArraySet), 3);
  child.code.emitMov(0, 8);
  child.code.emitRet(0);
  const auto entry = log.function("child", child, kBytes, {kBytes});
  std::vector<ModuleImage> images{log.image};
  LoadedProgram program;
  std::string error;
  REQUIRE_MESSAGE(test::loadPinnedFixtures(images, program, &error), error);

  auto registry = std::make_shared<IsolateRegistry>();
  IsolateConfig config;
  config.program = &program;
  config.entryModuleIdx = 0;
  config.entryFuncId = entry;
  config.isolates = registry;
  config.contexts = makeMachineDrivenExecutionContexts();
  config.budget = std::make_shared<Budget>(nullptr, BudgetLimits{});
  // Two isolates of one program: each starts from its own initializer's
  // state, so each sees 1 + 1, never the other's increment.
  for (int round = 0; round < 2; ++round) {
    const auto id = registry->createStartedIsolate(config, ByteVec{std::vector<uint8_t>{0}});
    auto isolate = registry->get(id);
    REQUIRE(isolate);
    REQUIRE(isolate->beginMachineDrive());
    uint64_t used = 0;
    for (int slice = 0; slice < 64 && !isolate->isDone(); ++slice) {
      const auto kind = isolate->driveSlice(1000, used);
      if (kind != VmStepKind::Stepped && kind != VmStepKind::Yielded) {
        isolate->endMachineDrive();
        break;
      }
    }
    REQUIRE(isolate->isDone());
    INFO(isolate->exit().trapMessage);
    REQUIRE(isolate->exit().ok);
    REQUIRE(isolate->exit().result.bytes.size() == 1);
    CHECK(isolate->exit().result.bytes[0] == 2);
  }
  registry->shutdown();
}

// spec: VM-ISO-011(2), OPCODE-006(6), OPCODE-007(2)
TEST_CASE("a different empty-heap child entry shape keeps the fresh step boundary") {
  Module module("m.prepared_gc");
  Body init;
  init.make(kState, 1);
  init.publish();
  init.code.emitRet(0);
  const auto initializer = module.function("init", init, kVoid);
  module.initialization(initializer, RmodModuleEffect::Effectful, {});

  Body main;
  main.returnConst(1);
  const auto entry = module.function("main", main);
  Body child;
  child.code.emitI32Const(3, 0);
  child.code.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail));
  child.returnConst(0);
  const auto childEntry = module.function("child", child);
  auto& childFunction = module.image.functions[childEntry];
  childFunction.regCount += 128;
  childFunction.regTypes.resize(childFunction.regCount, VmValueType::I32);
  childFunction.regRoles.resize(childFunction.regCount, RmodValueSlotRole::Ordinary);

  std::vector<ModuleImage> images{module.image};
  LoadedProgram program;
  std::string error;
  REQUIRE_MESSAGE(test::loadPinnedFixtures(images, program, &error), error);
  const auto snapshot = VmSession::prepareInitialization(
      program, FuncRef{0, entry}, kDefaultGcAllocThreshold, error);
  REQUIRE_MESSAGE(snapshot, error);
  // Enough for the root's initializer snapshot and the first entry
  // instruction.
  const auto boundary = snapshot->units + 1;
  const auto drive = [&] {
    auto registry = std::make_shared<IsolateRegistry>();
    IsolateConfig config;
    config.program = &program;
    config.entryFuncId = childEntry;
    config.isolates = registry;
    config.contexts = makeMachineDrivenExecutionContexts();
    config.budget = std::make_shared<Budget>(nullptr, BudgetLimits{});
    auto isolate = registry->get(registry->createStartedIsolate(config, ByteVec{}));
    REQUIRE(isolate);
    REQUIRE(isolate->beginMachineDrive());
    uint64_t firstUnits = 0, secondUnits = 0;
    CHECK(isolate->driveSlice(boundary, firstUnits) == VmStepKind::Stepped);
    CHECK(isolate->driveSlice(1000, secondUnits) == VmStepKind::Faulted);
    isolate->endMachineDrive();
    CHECK(isolate->exit().code == TrapCode::AssertFail);
    registry->shutdown();
    return std::pair{firstUnits, secondUnits};
  };
  const auto fresh = drive();
  program.initialized = snapshot;
  const auto prepared = drive();
  // The unhandled throw visits its frame.
  CHECK(fresh == std::pair<uint64_t, uint64_t>{boundary, 1 + 1});
  CHECK(prepared == fresh);
}

// spec: VM-VER-018(1), VM-VER-018(2)
TEST_CASE("the verifier keeps module state to modules with MODULE_INIT and initializers to the VM") {
  // The loader verifies every function (VM-LOAD-001(1)).
  auto log = logModule();
  Body again;
  again.code.emitCall(0);
  again.returnConst(0);
  log.function("again", again);
  auto error = loadError({log.image});
  INFO(error);
  CHECK(contains(error, "fn again calls its module's initializer"));

  Module plain("m.plain");
  Body reads;
  reads.state();
  reads.returnConst(0);
  plain.function("main", reads);
  error = loadError({plain.image});
  INFO(error);
  CHECK(contains(error, "module state intrinsic in a module without MODULE_INIT"));
}

// spec: CONTRACT-HOST-012(1)
TEST_CASE("preparation names the scheduling operation it refuses, and where") {
  for (const auto op : {Op::FIBER_PENDING, Op::FIBER_CLAIM, Op::FIBER_FULFILL,
                        Op::FIBER_REJECT, Op::FIBER_REACT}) {
    DecodedInst inst;
    inst.op = op;
    std::string reason;
    try {
      checkInitializationInstruction(inst, "<init>", 7);
    } catch (const InitializationRefusal& refusal) {
      reason = refusal.reason;
    }
    INFO(reason);
    CHECK(contains(reason, std::string("reached ") + opInfo(op).name));
    CHECK(contains(reason, "in <init> at pc 7"));
  }
}

// spec: VM-LOAD-019(3), VM-LOAD-018(2)
TEST_CASE("a module's initialization dependencies are found by ordinal, however many it lists") {
  // "m.a" lists "m.b" 120,000 times in MODULE_REFERENCES and names every one
  // of those references as an initialization dependency. The loader used to
  // search the references for each dependency: 7,200,000,000 comparisons
  // here. A file's references are numbered by position, so it now indexes.
  // The link is driven directly, over two images with just what it reads.
  constexpr uint32_t kReferences = 120000;
  const auto module = [](const char* name) {
    ModuleImage image;
    image.stringPool = {"", name, "Api", "State", "m.b"};
    image.moduleNameSid = 1;
    RmodTypeRecord voidType{};
    voidType.kind = RmodTypeKind::BuiltIn;
    voidType.builtInKind = RmodBuiltInType::Void;
    RmodTypeRecord state{};
    state.kind = RmodTypeKind::Nominal;
    state.moduleIdentitySid = 1;
    state.namespacePath = {2};
    state.nameSid = 3;
    image.rmodTypes = {voidType, state};
    RmodModuleTypeLayout layout{};
    layout.typeIndex = 1;
    layout.kind = RmodModuleLayoutKind::HeapObject;
    image.rmodTypeLayouts.push_back(layout);
    image.functions.emplace_back();
    RmodFunctionRecord record{};
    record.signature.returnType = RmodClosedTypeUse{0, RmodNullability::NonNullable};
    image.rmodFunctions.push_back(record);
    RmodModuleInitialization init{};
    init.initializer = 0;
    init.stateTypeIndex = 1;
    image.moduleInitialization = init;
    return image;
  };
  std::vector<ModuleImage> images{module("m.a"), module("m.b")};
  for (uint32_t ordinal = 0; ordinal < kReferences; ++ordinal) {
    images[0].rmodModuleReferences.push_back(RmodModuleReference{ordinal, 4});
    images[0].moduleInitialization->dependencies.push_back(ordinal);
  }
  LoadedProgram program;
  program.modules.resize(2);
  program.runtimeTypeKinds = {RuntimeTypeKind::Unknown, RuntimeTypeKind::Class, RuntimeTypeKind::Class};
  program.modules[0].rmodTypeRuntimeIds = {0, 1};
  program.modules[1].rmodTypeRuntimeIds = {0, 2};
  std::string error;
  INFO(error);
  REQUIRE(linkModuleInitialization(images, program, &error));
  // "m.b" first: "m.a" depends on it.
  CHECK(program.initializationOrder == std::vector<uint16_t>{1, 0});

  // A reference numbered out of position, as only an image built in memory
  // can have, is still found.
  images[0].rmodModuleReferences.assign({RmodModuleReference{7, 4}});
  images[0].moduleInitialization->dependencies.assign({7});
  REQUIRE(linkModuleInitialization(images, program, &error));
  CHECK(program.initializationOrder == std::vector<uint16_t>{1, 0});
}

namespace {

// Indices are load positions. Give the linker the state class IDs it would
// have after type linking, as in the dependency ordinal test above.
struct InitNode {
  std::string name;
  bool effectful;
  std::vector<uint16_t> dependencies;
};

using InitGraph = std::vector<InitNode>;

struct LinkResult {
  bool linked;
  std::vector<uint16_t> order;
  std::string error;
};

LinkResult linkGraph(const InitGraph& graph) {
  std::vector<ModuleImage> images;
  images.reserve(graph.size());
  LoadedProgram program;
  program.runtimeTypeKinds.push_back(RuntimeTypeKind::Unknown);
  for (const auto& node : graph) {
    Module module(node.name);
    Body init;
    init.code.emitRet(0);
    const auto initializer = module.function("init", init, kVoid);
    std::vector<std::string> names;
    for (const auto d : node.dependencies) names.push_back(graph[d].name);
    module.initialization(initializer, node.effectful ? RmodModuleEffect::Effectful : RmodModuleEffect::Inert,
                          names);
    images.push_back(std::move(module.image));
    const auto id = static_cast<uint32_t>(program.runtimeTypeKinds.size());
    program.runtimeTypeKinds.push_back(RuntimeTypeKind::Class);
    program.modules.emplace_back().rmodTypeRuntimeIds = {0, 0, id};
  }
  std::string error;
  const bool linked = linkModuleInitialization(images, program, &error);
  return {linked, std::move(program.initializationOrder), std::move(error)};
}

// The previous algorithm, restricted to small graphs with valid images.
// Keep its repeated sort, dense transitive closure and pair scan independent
// of the production code, including the choice of cycle and diagnostic text.
LinkResult referenceLink(const InitGraph& graph) {
  const auto n = graph.size();
  const auto byIdentity = [&](uint16_t a, uint16_t b) { return graph[a].name < graph[b].name; };
  std::vector<std::size_t> pending(n);
  std::vector<std::vector<uint16_t>> dependents(n);
  std::vector<uint16_t> ready, order, effectful;
  for (uint16_t m = 0; m < n; ++m) {
    pending[m] = graph[m].dependencies.size();
    for (const auto d : graph[m].dependencies) dependents[d].push_back(m);
    if (!pending[m]) ready.push_back(m);
    if (graph[m].effectful) effectful.push_back(m);
  }
  while (!ready.empty()) {
    std::sort(ready.rbegin(), ready.rend(), byIdentity);
    const auto next = ready.back();
    ready.pop_back();
    order.push_back(next);
    for (const auto dependent : dependents[next])
      if (--pending[dependent] == 0) ready.push_back(dependent);
  }

  if (order.size() != n) {
    std::vector<uint16_t> unplaced, path;
    for (uint16_t m = 0; m < n; ++m)
      if (pending[m]) unplaced.push_back(m);
    std::sort(unplaced.begin(), unplaced.end(), byIdentity);
    std::vector<std::size_t> position(n, n);
    auto at = unplaced.front();
    while (position[at] == n) {
      position[at] = path.size();
      path.push_back(at);
      for (const auto d : graph[at].dependencies)
        if (pending[d]) { at = d; break; }
    }
    std::string cycle;
    for (auto i = position[at]; i < path.size(); ++i)
      cycle += "'" + graph[path[i]].name + "' -> ";
    return {false, {}, "vm.load: module initialization cycle: " + cycle + "'" + graph[at].name + "'"};
  }

  std::vector<std::vector<uint8_t>> reaches(n, std::vector<uint8_t>(n));
  for (const auto m : order) {
    for (const auto d : graph[m].dependencies) {
      reaches[m][d] = 1;
      for (std::size_t k = 0; k < n; ++k)
        if (reaches[d][k]) reaches[m][k] = 1;
    }
  }
  std::sort(effectful.begin(), effectful.end(), byIdentity);
  for (std::size_t i = 0; i < effectful.size(); ++i) {
    for (std::size_t j = i + 1; j < effectful.size(); ++j) {
      const auto a = effectful[i];
      const auto b = effectful[j];
      if (reaches[a][b] || reaches[b][a]) continue;
      const auto& left = graph[a].name;
      const auto& right = graph[b].name;
      return {false, {}, "vm.load: module initialization is ambiguous: '" + left + "' and '" + right +
                         "' are both effectful and neither depends on the other ('" + left + "': " +
                         left + ": a call at top level; '" + right + "': " + right + ": a call at top level)"};
    }
  }
  return {true, std::move(order), {}};
}

} // namespace

// spec: VM-LOAD-018(3), VM-LOAD-018(5)
TEST_CASE("a long chain orders every effectful initializer") {
  InitGraph graph;
  std::vector<uint16_t> expected;
  for (uint16_t m = 0; m < 2048; ++m) {
    graph.push_back({"m." + std::to_string(m), true, {}});
    if (m) graph.back().dependencies.push_back(m - 1);
    expected.push_back(m);
  }
  const auto result = linkGraph(graph);
  REQUIRE_MESSAGE(result.linked, result.error);
  CHECK(result.order == expected);
}

// spec: VM-LOAD-018(3), VM-LOAD-018(5)
TEST_CASE("a diamond orders the ready initializers by identity before the join") {
  const auto result = linkGraph({{"m.join", true, {1, 2}}, {"m.z", false, {3}},
                                 {"m.a", false, {3}}, {"m.root", true, {}}});
  REQUIRE_MESSAGE(result.linked, result.error);
  CHECK(result.order == std::vector<uint16_t>{3, 2, 1, 0});
}

// spec: VM-LOAD-018(3)
TEST_CASE("disconnected inert initializers loaded in reverse identity order run in byte order") {
  const auto result = linkGraph({{"m.z", false, {}}, {"m.aa", false, {}},
                                 {"m.a", false, {}}, {"m.A", false, {}}});
  REQUIRE_MESSAGE(result.linked, result.error);
  CHECK(result.order == std::vector<uint16_t>{3, 2, 1, 0});
}

// spec: VM-LOAD-018(5)
TEST_CASE("an inert initializer carries the dependency between two effects") {
  const auto result = linkGraph({{"m.b", true, {1}}, {"m.p", false, {2}}, {"m.a", true, {}}});
  REQUIRE_MESSAGE(result.linked, result.error);
  CHECK(result.order == std::vector<uint16_t>{2, 1, 0});
}

// spec: VM-LOAD-018(5)
TEST_CASE("ambiguity names the first unordered pair by identity even when another pair fails first") {
  // b and c run before z releases a. The first broken link is b/c, but
  // a depends on b and is unordered with both c and z's other dependent d.
  const auto result = linkGraph({{"m.z", false, {}}, {"m.d", true, {0}}, {"m.c", true, {}},
                                 {"m.b", true, {}}, {"m.a", true, {0, 3}}});
  CHECK_FALSE(result.linked);
  CHECK(result.error == "vm.load: module initialization is ambiguous: 'm.a' and 'm.c' are both effectful "
                        "and neither depends on the other ('m.a': m.a: a call at top level; "
                        "'m.c': m.c: a call at top level)");
}

// spec: VM-LOAD-018(4), VM-LOAD-018(5)
TEST_CASE("cycle reporting skips the path into the cycle and takes precedence over ambiguity") {
  const auto result = linkGraph({{"m.a", false, {1, 2}}, {"m.x", true, {}}, {"m.c", true, {3}},
                                 {"m.b", true, {2}}, {"m.y", true, {}}});
  CHECK_FALSE(result.linked);
  CHECK(result.error == "vm.load: module initialization cycle: 'm.c' -> 'm.b' -> 'm.c'");
}

// spec: VM-LOAD-018(3), VM-LOAD-018(4), VM-LOAD-018(5)
TEST_CASE("module initialization agrees with the original algorithm on 5000 generated graphs") {
  std::mt19937 random(0x018c0deu);
  // Draw directly from the engine for identical permutations on each STL.
  const auto permute = [&](auto& values) {
    for (auto i = values.size(); i > 1; --i)
      std::swap(values[i - 1], values[random() % i]);
  };
  for (int sample = 0; sample < 5000; ++sample) {
    CAPTURE(sample);
    const bool cyclic = sample % 5 == 0;
    const auto n = cyclic ? 2 + random() % 8 : 1 + random() % 9;
    InitGraph graph;
    std::vector<uint16_t> hidden;
    for (uint16_t m = 0; m < n; ++m) {
      graph.push_back({"m." + std::to_string(m), random() % 2 != 0, {}});
      hidden.push_back(m);
    }
    permute(graph);  // Load order is independent of both identities and edges.
    permute(hidden);
    // Close a chain within the DAG, leaving room for nodes outside the cycle.
    const auto first = cyclic ? random() % (n - 1) : n;
    const auto last = cyclic ? first + 1 + random() % (n - first - 1) : n;
    const auto density = random() % 101;
    for (std::size_t i = 1; i < n; ++i) {
      auto& deps = graph[hidden[i]].dependencies;
      for (std::size_t j = 0; j < i; ++j)
        if (random() % 100 < density || (first <= j && j + 1 == i && i <= last))
          deps.push_back(hidden[j]);
      permute(deps);
    }
    if (cyclic) graph[hidden[first]].dependencies.push_back(hidden[last]);

    const auto expected = referenceLink(graph);
    const auto actual = linkGraph(graph);
    REQUIRE(actual.linked == expected.linked);
    REQUIRE(actual.order == expected.order);
    REQUIRE(actual.error == expected.error);
  }
}
