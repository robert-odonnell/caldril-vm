// Tests for VM Isolates - the "multithreading without shared memory" system.
//
// These tests verify:
// - IsolateRegistry creation and lookup
// - Port creation and message passing
// - Isolate spawn and join
// - Fiber-aware port receive blocking
// - Error propagation across isolate boundaries
// - Cancellation

#include <doctest.h>
#include <array>
#include <limits>

#include <atomic>
#include <chrono>
#include <thread>
#include "runtime/vm/isolate/authority_table.h"
#include "runtime/vm/isolate/budget.h"
#include "runtime/vm/isolate/spawn_manifest.h"
#include "runtime/vm/isolate/isolate_types.h"
#include "runtime/vm/isolate/inbound_queue.h"
#include "runtime/vm/isolate/port.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/isolate/execution_context.h"
#include "runtime/vm/memory/array_storage.h"
#include "runtime/vm/isolate/port_ops.h"
#include "runtime/vm/isolate/entry_validation.h"
#include "runtime/vm/isolate/error_propagation.h"
#include "runtime/vm/isolate/bootstrap_transfer.h"
#include "runtime/vm/byte_arrays.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/vm_fibers.h"
#include "runtime/vm/vm_interpreter.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"
#include "support/frame_cells.h"

namespace caldril::vm {

namespace {
struct NativeBootstrapFixture {
  ModuleImage module;
  LoadedProgram program;
  GcMemoryManager source{VmConfig{}};
  GcMemoryManager destination{VmConfig{}};
  AuthorityTable parent;
  AuthorityTable child;
  int32_t closure = 0;
  int32_t arguments = 0;

  NativeBootstrapFixture() {
    VmFunction entry;
    entry.argCount = 2;
    module.functions.push_back(entry);
    LoadedModule loaded;
    loaded.image = &module;
    program.modules.push_back(loaded);
    program.u8TypeId = 2;
    program.runtimeTypes.resize(5);
    program.runtimeTypeKinds = {RuntimeTypeKind::Unknown, RuntimeTypeKind::Class,
                               RuntimeTypeKind::Value, RuntimeTypeKind::String,
                               RuntimeTypeKind::Function};
    program.typeIsRef = {0, 1, 0, 1, 1};
    for (size_t i = 0; i != program.runtimeTypes.size(); ++i)
      program.runtimeTypes[i].kind = program.runtimeTypeKinds[i];
    program.classLayouts.resize(2);
    auto& layout = program.classLayouts[1];
    layout.isValid = true;
    layout.headerSlots = VmModule::kObjectHeaderSlots;
    layout.fieldCount = 3;
    layout.fieldIsRef = {1, 1, 0};
    layout.fieldIsCapability = {0, 0, 1};
    program.closureFuncs.resize(2);
    program.closureFuncs[1] = FuncRef{0, 0};
    program.closureExposedTypeIds = {0, 4};
    closure = source.allocObject(1, layout.totalSlots());
    arguments = allocByteArray(source, program, std::vector<uint8_t>{0, 128, 255});
    auto fields = sourceFields();
    (*fields.fields)[layout.headerSlots] = closure; // Self-cycle.
    (*fields.fields)[layout.headerSlots + 1] = source.allocString("snapshot");
  }

  IMemoryManager::ObjectViewMut sourceFields() {
    uint32_t index = 0;
    HandleError error;
    REQUIRE(parseObjectHandle(closure, index, error));
    IMemoryManager::ObjectViewMut fields;
    REQUIRE(source.tryGetObjectMut(index, fields));
    return fields;
  }
};
} // namespace

// spec: VM-MACH-004(2), VM-ISO-004(3), VM-ISO-008
TEST_CASE("nested bytecode isolate spawns and joins stay inside their execution registry") {
  NativeBootstrapFixture fixture;
  BytecodeBuilder grandchild;
  grandchild.emitLdLocal(0, 1);
  grandchild.emitRet(0);
  auto grandchildFn = test::buildFunction("grandchild", 1, 512, grandchild, 2);
  grandchildFn.localTypes.assign(512, VmValueType::I32);
  grandchildFn.localTypes[0] = VmValueType::Object;
  grandchildFn.localTypes[1] = VmValueType::Array;
  BytecodeBuilder childPrefix;
  childPrefix.emitLdLocal(5, 1);
  childPrefix.emitI32Const(1, 2);  // the fixture's u8
  childPrefix.emitI32Const(2, 0);
  childPrefix.emitI32Const(3, 0);
  childPrefix.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayNew), 3);
  childPrefix.emitMov(3, 0);
  childPrefix.emitNewObj(1, 5);
  childPrefix.emitMov(2, 5);
  auto childFn = test::buildFunction("child", 6, 2, childPrefix, 2);
  childFn.localTypes = {VmValueType::Object, VmValueType::Array};
  childFn.code.push_back(static_cast<uint8_t>(Op::ISOLATE_SPAWN));
  BytecodeBuilder join;
  join.emitMov(1, 0);
  join.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::IsolateJoin), 1);
  join.emitRet(0);
  childFn.code.insert(childFn.code.end(), join.code().begin(), join.code().end());
  auto parentFn = test::buildFunction("parent", 4, 0, join);
  parentFn.code.insert(parentFn.code.begin(), static_cast<uint8_t>(Op::ISOLATE_SPAWN));
  fixture.module.functions = {grandchildFn, childFn, parentFn};
  fixture.program.runtimeTypeKinds.push_back(RuntimeTypeKind::Class);
  fixture.program.runtimeTypes.resize(6);
  fixture.program.runtimeTypes[5].kind = RuntimeTypeKind::Class;
  fixture.program.typeIsRef.push_back(1);
  fixture.program.classLayouts.resize(6);
  fixture.program.classLayouts[5].isValid = true;
  fixture.program.classLayouts[5].headerSlots = VmModule::kObjectHeaderSlots;
  fixture.program.closureFuncs.resize(6);
  fixture.program.closureFuncs[1] = FuncRef{0, 1};
  fixture.program.closureFuncs[5] = FuncRef{0, 0};
  fixture.program.closureExposedTypeIds.resize(6);
  fixture.program.closureExposedTypeIds[5] = 4;
  const auto manifest = fixture.source.allocArray(0, false, ArrayStorage(std::vector<int32_t>{
      1, static_cast<int32_t>(ServiceKind::Spawn), static_cast<int32_t>(service_rights::kInvoke)}));
  auto registry = std::make_shared<IsolateRegistry>();
  auto parent = registry->get(registry->createIsolate());
  REQUIRE(parent);
  REQUIRE(parent->bindAuthority({ServiceGrant{ServiceKind::Spawn,
      service_rights::kInvoke | service_rights::kDelegate}}, nullptr));
  FiberTable fibers;
  fibers.push_back(std::make_unique<Fiber>());
  CallFrame frame;
  frame.funcId = 2;
  frame.regs = test::cellsOf({0, fixture.closure, fixture.arguments, manifest});
  fibers[0]->stack.push_back(std::move(frame));
  std::vector<CancelSlot> cancelSlots{CancelSlot{}};
  ReadyQueue queue{0};
  VmHost host;
  globalIsolateRegistry().clear();
  globalIsolateRegistry().shutdown();
  struct RestoreGlobal {
    ~RestoreGlobal() { globalIsolateRegistry().clear(); }
  } restore;
  const auto result = runFiberScheduler(fibers, cancelSlots, queue, fixture.program,
      fixture.module, fixture.module.functions[2], fixture.source,
      [] { return RootSetView{}; }, host, *parent, registry);
  INFO(result.trapMsg);
  REQUIRE_FALSE(result.trapped);
  CHECK(registry->size() == 3);
  CHECK(globalIsolateRegistry().size() == 0);
  for (IsolateId id : {IsolateId{2}, IsolateId{3}}) {
    auto child = registry->get(id);
    REQUIRE(child);
    CHECK(child->isReady());
    CHECK(child->isDone());
  }
  IMemoryManager::ArrayView array;
  REQUIRE(fixture.source.tryGetArray(static_cast<uint32_t>(result.value) >> 2, array));
  std::vector<uint8_t> bytes;
  REQUIRE(readByteArray(array, fixture.program, bytes));
  CHECK(bytes == std::vector<uint8_t>{0, 128, 255});

  // Each spawn minted its child's handle in the spawner's own table, with
  // join, cancel and delegate: minting it again finds that entry. The parent
  // holds its child and nothing for the grandchild it never spawned.
  const auto holdsHandle = [](Isolate& holder, IsolateId target) {
    const auto before = holder.authority().liveCount();
    const auto handle = holder.authority().mint(
        CapabilityTarget::supervised(target), cap_rights::kIsolateAll);
    REQUIRE(handle.has_value());
    CHECK(static_cast<IsolateId>(*handle) != target);
    return holder.authority().liveCount() == before;
  };
  auto spawnedChild = registry->get(2);
  CHECK(holdsHandle(*spawnedChild, 3));
  CHECK(holdsHandle(*parent, 2));
  CHECK_FALSE(holdsHandle(*parent, 3));
  registry->shutdown();
}

// spec: VM-ISO-004(3), VM-FIBER-013(1), VM-FIBER-013(2), VM-FIBER-013(3)
TEST_CASE("a spawn holds the turn until its child is ready") {
  NativeBootstrapFixture fixture;
  BytecodeBuilder returns;
  returns.emitI32Const(0, 0);
  returns.emitRet(0);
  BytecodeBuilder echo;
  echo.emitLdLocal(0, 1);
  echo.emitRet(0);
  auto child = test::buildFunction("child", 1, 2, echo, 2);
  child.localTypes = {VmValueType::Object, VmValueType::Array};
  auto spawner = test::buildFunction("spawner", 4, 0, returns);
  spawner.code.insert(spawner.code.begin(), static_cast<uint8_t>(Op::ISOLATE_SPAWN));
  fixture.module.functions = {child, spawner, test::buildFunction("other", 1, 0, returns)};
  const auto manifest = fixture.source.allocArray(0, false, ArrayStorage(std::vector<int32_t>{}));
  auto registry = std::make_shared<IsolateRegistry>();
  auto parent = registry->get(registry->createIsolate());
  REQUIRE(parent);
  REQUIRE(parent->bindAuthority({ServiceGrant{ServiceKind::Spawn, service_rights::kInvoke}}, nullptr));
  // The host drives the child, so it gets ready exactly when this test says.
  parent->setExecutionContexts(makeMachineDrivenExecutionContexts());
  FiberTable fibers;
  for (const uint16_t function : {uint16_t{1}, uint16_t{2}}) {
    CallFrame frame;
    frame.funcId = function;
    frame.regs = test::cellsOf({0, fixture.closure, fixture.arguments, manifest});
    fibers.push_back(std::make_unique<Fiber>());
    fibers.back()->id = static_cast<int32_t>(fibers.size() - 1);
    fibers.back()->stack.push_back(std::move(frame));
  }
  std::vector<CancelSlot> cancelSlots{CancelSlot{}};
  ReadyQueue queue{0, 1};
  VmHost host;
  FiberSchedulerState scheduler;
  int32_t ran = -1;
  const auto step = [&] {
    VmStepInfo info;
    uint64_t used = 0;
    return scheduler.step(fibers, cancelSlots, queue, fixture.program, fixture.module,
        fixture.module.functions[1], fixture.source, [] { return RootSetView{}; },
        host, *parent, registry, info, 100, &used, &ran);
  };

  CHECK(step() == VmStepKind::Blocked);
  CHECK(ran == 0);
  CHECK(queue.ids() == std::vector<int32_t>{1});
  CHECK(step() == VmStepKind::Blocked);
  CHECK(ran == -1);
  const auto spawned = registry->get(2);
  REQUIRE(spawned);
  REQUIRE(spawned->beginMachineDrive());
  step();
  CHECK(ran == 0);
  step();
  CHECK(ran == 1);
  registry->shutdown();
}

// spec: VM-ISO-010(2)
TEST_CASE("a spawn whose handle the spawner's table cannot hold is refused before the child exists") {
  NativeBootstrapFixture fixture;
  BytecodeBuilder ret;
  ret.emitRet(0);
  auto parentFn = test::buildFunction("parent", 4, 0, ret);
  parentFn.code.insert(parentFn.code.begin(), static_cast<uint8_t>(Op::ISOLATE_SPAWN));
  fixture.module.functions = {fixture.module.functions[0], parentFn};
  const auto manifest = fixture.source.allocArray(0, false, ArrayStorage(std::vector<int32_t>{}));
  auto registry = std::make_shared<IsolateRegistry>();
  auto parent = registry->get(registry->createIsolate());
  REQUIRE(parent);
  const auto budget = std::make_shared<Budget>(nullptr, BudgetLimits{});
  REQUIRE(parent->bindAuthority({ServiceGrant{ServiceKind::Spawn,
      service_rights::kInvoke | service_rights::kDelegate}}, budget));
  // Fill every remaining slot with bindings to routes of another isolate.
  uint32_t local = 0;
  while (parent->authority().hasRoom())
    REQUIRE(parent->authority().mint(
        CapabilityTarget{CapabilityKind::Mailbox, makePortId(9, ++local)}, cap_rights::kSend));
  CHECK(parent->authority().liveCount() == AuthorityTable::kMaxIndex);

  FiberTable fibers;
  fibers.push_back(std::make_unique<Fiber>());
  CallFrame frame;
  frame.funcId = 1;
  frame.regs = test::cellsOf({0, fixture.closure, fixture.arguments, manifest});
  fibers[0]->stack.push_back(std::move(frame));
  std::vector<CancelSlot> cancelSlots{CancelSlot{}};
  ReadyQueue queue{0};
  VmHost host;
  const auto result = runFiberScheduler(fibers, cancelSlots, queue, fixture.program,
      fixture.module, fixture.module.functions[1], fixture.source,
      [] { return RootSetView{}; }, host, *parent, registry);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::BudgetExhausted);
  CHECK(result.trapMsg.find("isolate spawn: authority table is full") != std::string::npos);
  // Nothing was created or charged.
  CHECK(registry->size() == 1);
  CHECK(budget->used(BudgetResource::Isolates) == 0);
  registry->shutdown();
}

// spec: OPCODE-006(5), VM-ISO-004(3), VM-CAP-006
TEST_CASE("the spawning parent pays for the child frame before the child starts") {
  NativeBootstrapFixture fixture;
  BytecodeBuilder grandchild;
  grandchild.emitLdLocal(0, 1);
  grandchild.emitRet(0);
  auto grandchildFn = test::buildFunction("grandchild", 1, 512, grandchild, 2);
  grandchildFn.localTypes.assign(512, VmValueType::I32);
  grandchildFn.localTypes[0] = VmValueType::Object;
  grandchildFn.localTypes[1] = VmValueType::Array;
  BytecodeBuilder spawnerPrefix;
  spawnerPrefix.emitLdLocal(5, 0);
  spawnerPrefix.emitI32Const(1, 2);  // the fixture's u8
  spawnerPrefix.emitI32Const(2, 0);
  spawnerPrefix.emitI32Const(3, 0);
  spawnerPrefix.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::ArrayNew), 3);
  spawnerPrefix.emitMov(3, 0);
  spawnerPrefix.emitNewObj(1, 5);
  spawnerPrefix.emitMov(2, 5);
  auto spawnerFn = test::buildFunction("spawner", 6, 1, spawnerPrefix, 1);
  spawnerFn.localTypes = {VmValueType::Array};
  spawnerFn.code.push_back(static_cast<uint8_t>(Op::ISOLATE_SPAWN));
  BytecodeBuilder join;
  join.emitMov(1, 0);
  join.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::IsolateJoin), 1);
  join.emitRet(0);
  spawnerFn.code.insert(spawnerFn.code.end(), join.code().begin(), join.code().end());
  fixture.module.functions = {grandchildFn, spawnerFn};
  fixture.program.runtimeTypeKinds.push_back(RuntimeTypeKind::Class);
  fixture.program.runtimeTypes.resize(6);
  fixture.program.runtimeTypes[5].kind = RuntimeTypeKind::Class;
  fixture.program.typeIsRef.push_back(1);
  fixture.program.classLayouts.resize(6);
  fixture.program.classLayouts[5].isValid = true;
  fixture.program.classLayouts[5].headerSlots = VmModule::kObjectHeaderSlots;
  fixture.program.closureFuncs.resize(6);
  fixture.program.closureFuncs[5] = FuncRef{0, 0};
  fixture.program.closureExposedTypeIds.resize(6);
  fixture.program.closureExposedTypeIds[5] = 4;

  auto registry = std::make_shared<IsolateRegistry>();
  IsolateConfig config;
  config.program = &fixture.program;
  config.entryModuleIdx = 0;
  config.entryFuncId = 1;
  config.isolates = registry;
  config.contexts = makeMachineDrivenExecutionContexts();
  config.budget = std::make_shared<Budget>(nullptr, BudgetLimits{});
  config.grants = {ServiceGrant{ServiceKind::Spawn, service_rights::kInvoke}};
  const auto spawnerId =
      registry->createStartedIsolate(config, ByteVec{std::vector<uint8_t>{7, 8}});
  auto spawner = registry->get(spawnerId);
  REQUIRE(spawner);
  REQUIRE(spawner->beginMachineDrive());
  uint64_t used = 0;
  CHECK(spawner->driveSlice(1000, used) == VmStepKind::Blocked);
  auto child = registry->get(spawnerId + 1);
  REQUIRE(child);
  REQUIRE(child->isMachineDriven());
  REQUIRE_FALSE(child->machineDriveStarted());
  CHECK_FALSE(child->isReady());
  CHECK(used > 512 * 8 / 16);

  spawner->requestCancel();
  for (int slice = 0; slice < 16 && !spawner->isDone(); ++slice) {
    const auto kind = spawner->driveSlice(1000, used);
    if (kind != VmStepKind::Stepped && kind != VmStepKind::Yielded)
      spawner->endMachineDrive();
  }
  REQUIRE(spawner->isDone());
  REQUIRE_FALSE(spawner->machineDriveStarted());

  // The spawner's execution, and the host it lent the spawn, are gone.
  if (child->beginMachineDrive()) {
    for (int slice = 0; slice < 16; ++slice) {
      const auto kind = child->driveSlice(1000, used);
      if (kind != VmStepKind::Stepped && kind != VmStepKind::Yielded)
        break;
    }
  }
  child->endMachineDrive();
  CHECK(child->isDone());
  registry->shutdown();
  CHECK(config.budget->used(BudgetResource::HeapBytes) == 0);
}

// spec: VM-ISO-003(1), VM-ISO-003(2), VM-ISO-004(1), VM-ISO-005(2)
TEST_CASE("child bootstrap requires exactly one valid private envelope before publishing readiness") {
  for (int scenario = 0; scenario < 5; ++scenario) {
    NativeBootstrapFixture fixture;
    BytecodeBuilder code;
    code.emitLdLocal(0, 1);
    code.emitRet(0);
    fixture.module.functions[0] = test::buildFunction("child_entry", 1, 2, code, 2);
    fixture.module.functions[0].localTypes = {VmValueType::Object, VmValueType::Array};
    auto registry = std::make_shared<IsolateRegistry>();
    auto child = registry->get(registry->createIsolate());
    REQUIRE(child);
    const auto route = child->createPort();
    REQUIRE(registry->publishPort(route));
    ByteVec encoded;
    BootstrapTransferError error;
    REQUIRE(encodeIsolateBootstrap(fixture.source, fixture.program, fixture.parent,
        fixture.closure, fixture.arguments, encoded, error));
    if (scenario == 3) encoded.bytes = {0};
    const int count = scenario == 1 ? 0 : scenario == 2 ? 2 : 1;
    for (int i = 0; i < count; ++i) {
      Message message;
      message.dest = route;
      message.kind = scenario == 4 ? MsgKind::Bytes : MsgKind::Bootstrap;
      message.bytes = encoded;
      child->post(std::move(message));
    }
    IsolateConfig config;
    config.program = &fixture.program;
    config.isolates = registry;
    child->startBootstrap(config, route);
    child->join();
    REQUIRE(child->isDone());
    CHECK(child->isReady() == (scenario == 0));
    CHECK(child->exit().ok == (scenario == 0));
    if (scenario == 0) {
      CHECK(child->ports().get(route) == nullptr);
      CHECK(child->exit().result.bytes == std::vector<uint8_t>{0, 128, 255});
    } else {
      CHECK(child->exit().code == TrapCode::InvalidTransfer);
    }
    registry->shutdown();
  }
}

// spec: VM-ISO-001(1), VM-ISO-002(4), VM-ISO-002(9)
TEST_CASE("bootstrap v3 hydrates a separate root graph with preserved self cycles") {
  NativeBootstrapFixture fixture;
  ByteVec encoded;
  BootstrapTransferError error;
  REQUIRE(encodeIsolateBootstrap(fixture.source, fixture.program, fixture.parent,
                                fixture.closure, fixture.arguments, encoded, error));
  REQUIRE(encoded.bytes.size() >= 8);
  CHECK(encoded.bytes[4] == 3);
  CHECK(encoded.bytes[5] == 0);
  fixture.destination.allocObject(1, 1); // Distinct child heap numbering.
  DecodedIsolateBootstrap decoded;
  REQUIRE(decodeIsolateBootstrap(fixture.destination, fixture.program, fixture.child,
                                encoded, decoded, error));
  CHECK(decoded.closureHandle != fixture.closure);
  CHECK(fixture.destination.isLiveReference(decoded.closureHandle));
  uint32_t index = 0;
  HandleError handleError;
  REQUIRE(parseObjectHandle(decoded.closureHandle, index, handleError));
  IMemoryManager::ObjectView fields;
  REQUIRE(fixture.destination.tryGetObject(index, fields));
  const auto base = fixture.program.classLayouts[1].headerSlots;
  CHECK((*fields.fields)[base] == decoded.closureHandle);
  (*fixture.sourceFields().fields)[base + 1] = 0;
  uint32_t stringIndex = 0;
  REQUIRE(parseStringHandle((*fields.fields)[base + 1], stringIndex, handleError));
  std::string_view snapshot;
  REQUIRE(fixture.destination.tryGetString(stringIndex, snapshot));
  CHECK(std::string(snapshot) == "snapshot");
  CHECK(decoded.entryModuleIndex == 0);
  CHECK(decoded.entryFunctionIndex == 0);
}

// spec: VM-ISO-002(2), VM-ISO-005(1), VM-VAL-003(1)
TEST_CASE("undefined and null cross to another isolate as themselves") {
  NativeBootstrapFixture fixture;
  auto& program = fixture.program;
  program.runtimeTypes.resize(6);
  program.runtimeTypes[5].kind = RuntimeTypeKind::Handle;
  program.runtimeTypeKinds.push_back(RuntimeTypeKind::Handle);
  program.typeIsRef.push_back(1);
  const auto base = program.classLayouts[1].headerSlots;
  auto fields = fixture.sourceFields().fields;
  const std::vector<int32_t> items{kNullHandle, kUndefinedHandle, kNullHandle};
  (*fields)[base] = kNullHandle;
  (*fields)[base + 1] = fixture.source.allocArray(5, true, ArrayStorage(items));
  BootstrapTransferError error;
  ByteVec encoded;
  REQUIRE_MESSAGE(encodeIsolateBootstrap(fixture.source, program, fixture.parent, fixture.closure,
      fixture.arguments, encoded, error), error.reason);
  DecodedIsolateBootstrap decoded;
  REQUIRE_MESSAGE(decodeIsolateBootstrap(fixture.destination, program, fixture.child, encoded,
      decoded, error), error.reason);
  uint32_t index = 0;
  HandleError handleError;
  IMemoryManager::ObjectView copy;
  REQUIRE(parseObjectHandle(decoded.closureHandle, index, handleError));
  REQUIRE(fixture.destination.tryGetObject(index, copy));
  CHECK((*copy.fields)[base] == kNullHandle);
  CHECK((*copy.fields)[base + 2] == 0);
  IMemoryManager::ArrayView array;
  REQUIRE(parseArrayHandle((*copy.fields)[base + 1], index, handleError));
  REQUIRE(fixture.destination.tryGetArray(index, array));
  for (std::size_t at = 0; at < items.size(); ++at)
    CHECK(array.items->get(at) == items[at]);

  // Any other reference that names no node is refused, and so is a
  // capability field that holds 4 without an authority behind it.
  bool changed = false;
  for (std::size_t at = 0; at + 4 <= encoded.bytes.size() && !changed; ++at)
    if (encoded.bytes[at] == 0xFF && encoded.bytes[at + 1] == 0xFF && encoded.bytes[at + 2] == 0xFF &&
        encoded.bytes[at + 3] == 0xFF) {
      encoded.bytes[at] = 0xFE;
      changed = true;
    }
  REQUIRE(changed);
  CHECK_FALSE(decodeIsolateBootstrap(fixture.destination, program, fixture.child, encoded, decoded, error));
  CHECK(error.reason == "isolate bootstrap reference is invalid");
  (*fields)[base + 2] = kNullHandle;
  CHECK_FALSE(encodeIsolateBootstrap(fixture.source, program, fixture.parent, fixture.closure,
      fixture.arguments, encoded, error));
  CHECK(error.code == TrapCode::InvalidCapability);
}

// spec: VM-ISO-002(2)
// spec: INTRINSIC-013(1)
TEST_CASE("isolate bootstrap copies one backing buffer for two captured byte views") {
  NativeBootstrapFixture fixture;
  using Kind = byte_views::Kind;
  constexpr auto kind = static_cast<int>(Kind::Uint8);
  fixture.program.byteViewTypeIds[0] = 5;
  fixture.program.byteViewTypeIds[kind] = 6;
  const std::array<uint8_t, 4> initial{0, 37, 0, 0};
  const auto buffer = fixture.source.allocByteBuffer(5, 4, initial);
  const auto a = fixture.source.allocByteView(6, {buffer, 0, 4, Kind::Uint8});
  const auto b = fixture.source.allocByteView(6, {buffer, 1, 1, Kind::Uint8});
  const auto base = fixture.program.classLayouts[1].headerSlots;
  auto fields = fixture.sourceFields().fields;
  (*fields)[base] = a;
  (*fields)[base + 1] = b;
  BootstrapTransferError error;
  ByteVec envelope;
  REQUIRE_MESSAGE(encodeIsolateBootstrap(fixture.source, fixture.program, fixture.parent,
      fixture.closure, fixture.arguments, envelope, error), error.reason);
  DecodedIsolateBootstrap decoded;
  REQUIRE_MESSAGE(decodeIsolateBootstrap(fixture.destination, fixture.program, fixture.child,
      envelope, decoded, error), error.reason);
  IMemoryManager::ObjectView childClosure;
  REQUIRE(fixture.destination.tryGetObject(static_cast<uint32_t>(decoded.closureHandle) >> 2, childClosure));
  const auto descriptor = [&](int32_t handle) {
    const auto* payload = fixture.destination.bytePayload(static_cast<uint32_t>(handle) >> 2);
    REQUIRE(payload != nullptr);
    return std::get<byte_views::View>(*payload);
  };
  const auto first = descriptor((*childClosure.fields)[base]);
  const auto second = descriptor((*childClosure.fields)[base + 1]);
  CHECK(first.buffer == second.buffer);
  CHECK(second.offset == 1);
  const auto childBytes = fixture.destination.mutableBufferBytes(static_cast<uint32_t>(first.buffer) >> 2);
  const auto parentBytes = fixture.source.mutableBufferBytes(static_cast<uint32_t>(buffer) >> 2);
  REQUIRE(childBytes.has_value());
  REQUIRE(parentBytes.has_value());
  CHECK((*childBytes)[1] == 37);
  (*childBytes)[1] = 13;
  CHECK((*parentBytes)[1] == 37);
}

// spec: VM-ISO-002(5), VM-ISO-002(6), VM-ISO-002(8), VM-CAP-005(1), VM-CAP-005(2), CONTRACT-SERVICE-005(1)
// CONTRACT-DISCIPLINE-004(2): kind 6 is retired and kind 7 is unassigned.
TEST_CASE("bootstrap remints mailbox and service fields and rejects missing delegation") {
  constexpr auto unassigned = static_cast<ServiceKind>(7);
  constexpr auto retired = static_cast<ServiceKind>(6);
  for (const auto kind : {ServiceKind::None, ServiceKind::Clock, retired, unassigned}) {
    const bool service = kind != ServiceKind::None;
    for (int rightsCase = 0; rightsCase != 3; ++rightsCase) {
      NativeBootstrapFixture fixture;
      CapabilityTarget target;
      target.kind = service ? CapabilityKind::Service : CapabilityKind::Mailbox;
      target.service = kind;
      target.route = service ? kInvalidPortId : makePortId(9, 4);
      const uint32_t rights = service ? service_rights::kInvoke | service_rights::kDelegate
                                      : cap_rights::kMailboxAll;
      const auto value = fixture.parent.mint(target,
          rightsCase == 1 ? rights & ~cap_rights::kDelegate : rights);
      REQUIRE(value.has_value());
      (*fixture.sourceFields().fields)[fixture.program.classLayouts[1].headerSlots + 2] =
          rightsCase == 2 ? *value + 1 : *value;
      ByteVec encoded;
      BootstrapTransferError error;
      const auto accepted = encodeIsolateBootstrap(fixture.source, fixture.program, fixture.parent,
          fixture.closure, fixture.arguments, encoded, error);
      CHECK(accepted == (rightsCase == 0));
      if (!accepted) {
        CHECK(error.code == (rightsCase == 1 ? TrapCode::CapabilityWidening : TrapCode::InvalidCapability));
        continue;
      }
      REQUIRE(fixture.child.mint(CapabilityTarget{CapabilityKind::Mailbox, makePortId(1, 1)}, 0).has_value());
      DecodedIsolateBootstrap decoded;
      const bool hydrated = decodeIsolateBootstrap(fixture.destination, fixture.program, fixture.child,
                                                  encoded, decoded, error);
      if (kind == retired || kind == unassigned) {
        CHECK_FALSE(hydrated);
        CHECK(error.code == TrapCode::InvalidTransfer);
        continue;
      }
      REQUIRE(hydrated);
      uint32_t index = 0;
      HandleError handleError;
      REQUIRE(parseObjectHandle(decoded.closureHandle, index, handleError));
      IMemoryManager::ObjectView fields;
      REQUIRE(fixture.destination.tryGetObject(index, fields));
      const auto childValue = (*fields.fields)[fixture.program.classLayouts[1].headerSlots + 2];
      CHECK(childValue != *value);
      const auto* binding = fixture.child.resolve(childValue);
      REQUIRE(binding);
      CHECK(binding->target == target);
      CHECK(binding->rights == (rights & ~(cap_rights::kReceive | cap_rights::kClose)));
    }
  }
}

// spec: CONTRACT-SERVICE-006(1)
TEST_CASE("manifests refuse a retired or unassigned reserved kind") {
  constexpr auto domain = service_rights::kInvoke | service_rights::kDelegate;
  constexpr auto retired = static_cast<ServiceKind>(6);
  constexpr auto unassigned = static_cast<ServiceKind>(7);
  Isolate parent(1);
  REQUIRE(parent.bindAuthority({{ServiceKind::Clock, domain}, {retired, domain}, {unassigned, domain}}, nullptr));
  SpawnManifest clock;
  SpawnManifestError error;
  REQUIRE(resolveSpawnManifest(parent, ArrayStorage({1, 3, service_rights::kInvoke}), clock, error));
  REQUIRE(clock.grants.size() == 1);
  CHECK(clock.grants[0].service == ServiceKind::Clock);
  CHECK(clock.grants[0].rights == service_rights::kInvoke);
  for (const auto kind : {6, 7}) {
    SpawnManifest bad;
    CHECK_FALSE(resolveSpawnManifest(parent, ArrayStorage({1, kind, service_rights::kInvoke}), bad, error));
    CHECK(error.code == TrapCode::InvalidCallArgs);
  }
}

// spec: VM-ISO-010(4), VM-ISO-002(5), VM-ISO-002(6), VM-ISO-002(8), CONTRACT-DELEGATE-001(1), CONTRACT-DELEGATE-001(2), CONTRACT-DELEGATE-001(3), CONTRACT-DELEGATE-001(4)
TEST_CASE("bootstrap remints a captured isolate handle and rejects one that is not delegable or not held") {
  const auto target = CapabilityTarget::supervised(7);
  enum class Case { Delegable, JoinAndDelegate, NotDelegable, NotHeld, IdentifierAsBits, WiderThanAHandle };
  for (const auto which : {Case::Delegable, Case::JoinAndDelegate, Case::NotDelegable,
                           Case::NotHeld, Case::IdentifierAsBits, Case::WiderThanAHandle}) {
    CAPTURE(static_cast<int>(which));
    NativeBootstrapFixture fixture;
    uint32_t rights = cap_rights::kIsolateAll;
    if (which == Case::JoinAndDelegate) rights = cap_rights::kJoin | cap_rights::kDelegate;
    if (which == Case::NotDelegable) rights = cap_rights::kJoin | cap_rights::kCancel;
    if (which == Case::WiderThanAHandle) rights = cap_rights::kIsolateAll | cap_rights::kSend;
    const auto value = fixture.parent.mint(target, rights);
    REQUIRE(value.has_value());
    int32_t captured = *value;
    if (which == Case::NotHeld) captured = *value + (1 << AuthorityTable::kGenerationBits);
    // The isolate's identifier is not a handle to it.
    if (which == Case::IdentifierAsBits) captured = static_cast<int32_t>(target.isolate);
    (*fixture.sourceFields().fields)[fixture.program.classLayouts[1].headerSlots + 2] = captured;

    ByteVec encoded;
    BootstrapTransferError error;
    const auto accepted = encodeIsolateBootstrap(fixture.source, fixture.program, fixture.parent,
        fixture.closure, fixture.arguments, encoded, error);
    if (which == Case::NotDelegable) {
      CHECK_FALSE(accepted);
      CHECK(error.code == TrapCode::CapabilityWidening);
      continue;
    }
    if (which == Case::NotHeld || which == Case::IdentifierAsBits) {
      CHECK_FALSE(accepted);
      CHECK(error.code == TrapCode::InvalidCapability);
      continue;
    }
    REQUIRE(accepted);

    // The child's table already holds something, so its value for the handle
    // differs from the spawner's.
    REQUIRE(fixture.child.mint(CapabilityTarget{CapabilityKind::Mailbox, makePortId(1, 1)}, 0).has_value());
    DecodedIsolateBootstrap decoded;
    const auto hydrated = decodeIsolateBootstrap(fixture.destination, fixture.program, fixture.child,
                                                 encoded, decoded, error);
    if (which == Case::WiderThanAHandle) {
      // An envelope whose handle carries a right outside join, cancel and
      // delegate is malformed; the decoder does not narrow it.
      CHECK_FALSE(hydrated);
      CHECK(error.code == TrapCode::InvalidTransfer);
      CHECK(error.reason == "isolate bootstrap isolate handle is invalid");
      CHECK(fixture.child.liveCount() == 1);
      continue;
    }
    REQUIRE(hydrated);
    uint32_t index = 0;
    HandleError handleError;
    REQUIRE(parseObjectHandle(decoded.closureHandle, index, handleError));
    IMemoryManager::ObjectView fields;
    REQUIRE(fixture.destination.tryGetObject(index, fields));
    const auto childValue = (*fields.fields)[fixture.program.classLayouts[1].headerSlots + 2];
    CHECK(childValue != *value);
    const auto* binding = fixture.child.resolve(childValue);
    REQUIRE(binding);
    CHECK(binding->target == target);
    // A handle has no right that stays behind: the copy carries the source's.
    CHECK(binding->rights == rights);
    // Delegation copies: the spawner's own binding is still there.
    const auto* kept = fixture.parent.resolve(*value);
    REQUIRE(kept);
    CHECK(kept->rights == rights);
  }
}

// spec: VM-RELOC-008(1), VM-RELOC-008(2), CMP-SHARE-007(4)
TEST_CASE("bootstrap refuses a graph that holds a capture cell") {
  NativeBootstrapFixture fixture;
  fixture.program.classLayouts[1].isCell = true;
  ByteVec encoded;
  BootstrapTransferError error;
  CHECK_FALSE(encodeIsolateBootstrap(fixture.source, fixture.program, fixture.parent,
                                    fixture.closure, fixture.arguments, encoded, error));
  CHECK(error.code == TrapCode::InvalidTransfer);
  CHECK(error.reason.find("cell cannot cross an isolate") != std::string::npos);
}

// spec: VM-ISO-005(1), VM-ISO-002(9)
TEST_CASE("bootstrap rejects malformed headers unsupported versions and nontransferable entry handles") {
  NativeBootstrapFixture fixture;
  ByteVec valid;
  BootstrapTransferError error;
  REQUIRE(encodeIsolateBootstrap(fixture.source, fixture.program, fixture.parent,
                                fixture.closure, fixture.arguments, valid, error));
  for (int variant = 0; variant != 4; ++variant) {
    auto damaged = valid;
    if (variant == 0) damaged.bytes.resize(7);
    if (variant == 1) damaged.bytes[4] = 2;
    if (variant == 2) damaged.bytes[6] = 1;
    if (variant == 3) damaged.bytes.push_back(0);
    DecodedIsolateBootstrap decoded;
    CHECK_FALSE(decodeIsolateBootstrap(fixture.destination, fixture.program, fixture.child,
                                      damaged, decoded, error));
    CHECK(error.code == TrapCode::InvalidTransfer);
    CHECK(decoded.closureHandle == 0);
  }
  for (const int32_t invalid : {0, -1, 123456}) {
    ByteVec encoded;
    CHECK_FALSE(encodeIsolateBootstrap(fixture.source, fixture.program, fixture.parent,
                                      invalid, fixture.arguments, encoded, error));
    CHECK(error.code == TrapCode::InvalidTransfer);
  }
}

namespace {
// The fixture's closure with its string field replaced by an array of
// `count` elements (u8 scalars, or null string references), in a heap with
// the given byte budget.
struct LargeBootstrap {
  NativeBootstrapFixture fixture;
  std::unique_ptr<GcMemoryManager> heap;
  int32_t closure = 0;
  int32_t arguments = 0;

  LargeBootstrap(std::size_t count, uint64_t maxHeapBytes, bool references) {
    VmConfig config;
    config.rootBudget.maxHeapBytes = static_cast<uint32_t>(maxHeapBytes);
    heap = std::make_unique<GcMemoryManager>(config);
    const auto& layout = fixture.program.classLayouts[1];
    closure = heap->allocObject(1, layout.totalSlots());
    arguments = allocByteArray(*heap, fixture.program, std::vector<uint8_t>{1});
    const auto items = references
        ? heap->allocArray(3, true, ArrayStorage(4, count))
        : allocByteArray(*heap, fixture.program, std::vector<uint8_t>(count, 7));
    uint32_t index = 0;
    HandleError error;
    REQUIRE(parseObjectHandle(closure, index, error));
    IMemoryManager::ObjectViewMut fields;
    REQUIRE(heap->tryGetObjectMut(index, fields));
    (*fields.fields)[layout.headerSlots] = closure;
    (*fields.fields)[layout.headerSlots + 1] = items;
  }

  // The trap code, or None when the encoding succeeded.
  TrapCode encode(ByteVec& encoded) {
    BootstrapTransferError error;
    try {
      if (encodeIsolateBootstrap(*heap, fixture.program, fixture.parent, closure, arguments,
                                 encoded, error))
        return TrapCode::None;
      return error.code;
    } catch (const TrapException& failure) {
      return failure.code;
    }
  }
};
} // namespace

// spec: VM-ISO-005(1), VM-CAP-006
// A captured scalar array is written from the heap as the message is built,
// with no per-element staging; run with ASAN_OPTIONS=max_allocation_size_mb=64
// to see that no staging allocation outgrows the 15 MB message.
TEST_CASE("bootstrap encoding streams scalar arrays without per-element staging") {
  constexpr std::size_t count = 3000000;
  LargeBootstrap bootstrap(count, BudgetLimits{}.maxHeapBytes, false);
  auto budget = bootstrap.heap->allocationBudget();
  const auto before = budget->used;
  ByteVec encoded;
  REQUIRE(bootstrap.encode(encoded) == TrapCode::None);
  CHECK(encoded.size() > 5 * count);
  CHECK(budget->used == before + encoded.size());
  CHECK(budget->peak <= before + encoded.size() + 4096);
  // The streamed elements decode to the same array.
  DecodedIsolateBootstrap decoded;
  BootstrapTransferError error;
  REQUIRE(decodeIsolateBootstrap(bootstrap.fixture.destination, bootstrap.fixture.program,
                                 bootstrap.fixture.child, encoded, decoded, error));
  uint32_t index = 0;
  HandleError handleError;
  REQUIRE(parseObjectHandle(decoded.closureHandle, index, handleError));
  IMemoryManager::ObjectView fields;
  REQUIRE(bootstrap.fixture.destination.tryGetObject(index, fields));
  const auto itemsHandle =
      (*fields.fields)[bootstrap.fixture.program.classLayouts[1].headerSlots + 1];
  IMemoryManager::ArrayView items;
  REQUIRE(bootstrap.fixture.destination.tryGetArray(
      static_cast<uint32_t>(itemsHandle) >> 2, items));
  std::vector<uint8_t> bytes;
  REQUIRE(readByteArray(items, bootstrap.fixture.program, bytes));
  CHECK(bytes == std::vector<uint8_t>(count, 7));
  encoded = ByteVec{};
  CHECK(budget->used == before);
}

// spec: VM-ISO-005(1), VM-CAP-006
// Staging that must exist (reference slots interned against the node table)
// is reserved against the spawner's heap before it is built, and returned.
TEST_CASE("bootstrap encoding reserves reference staging before building it") {
  constexpr std::size_t count = 100000;
  {
    // Room for the source graph (4 bytes per element) and the 5-byte-per-
    // element message, but not for staging several times larger.
    LargeBootstrap bootstrap(count, 12 * count, true);
    const auto before = bootstrap.heap->allocationBudget()->used;
    ByteVec encoded;
    CHECK(bootstrap.encode(encoded) == TrapCode::BudgetExhausted);
    CHECK(bootstrap.heap->allocationBudget()->used == before);
  }
  {
    LargeBootstrap bootstrap(count, BudgetLimits{}.maxHeapBytes, true);
    auto budget = bootstrap.heap->allocationBudget();
    const auto before = budget->used;
    ByteVec encoded;
    REQUIRE(bootstrap.encode(encoded) == TrapCode::None);
    CHECK(budget->peak >= before + encoded.size() + count * 16);
    CHECK(budget->used == before + encoded.size());
    encoded = ByteVec{};
    CHECK(budget->used == before);
  }
}

// spec: VM-ISO-005(1), VM-CAP-006
// Decoding never sizes its staging from a count the message cannot hold.
TEST_CASE("bootstrap decoding bounds node and slot counts by the message before staging") {
  NativeBootstrapFixture fixture;
  ByteVec valid;
  BootstrapTransferError error;
  REQUIRE(encodeIsolateBootstrap(fixture.source, fixture.program, fixture.parent,
                                fixture.closure, fixture.arguments, valid, error));
  // Header: magic, version, flags, root, argument count, arguments, node count.
  const std::size_t nodeCountAt = 16 + 3;
  const auto put32 = [](ByteVec& bytes, std::size_t at, uint32_t value) {
    for (unsigned shift = 0; shift != 32; shift += 8)
      bytes.bytes[at + shift / 8] = static_cast<uint8_t>(value >> shift);
  };
  auto budget = fixture.destination.allocationBudget();
  const auto before = budget->used;
  {
    // Four million nodes claimed by a message that ends after the count.
    ByteVec forged = valid;
    forged.bytes.resize(nodeCountAt + 4);
    put32(forged, nodeCountAt, 4000000);
    DecodedIsolateBootstrap decoded;
    CHECK_FALSE(decodeIsolateBootstrap(fixture.destination, fixture.program, fixture.child,
                                      forged, decoded, error));
    CHECK(error.code == TrapCode::InvalidTransfer);
    CHECK(error.reason == "isolate bootstrap node count exceeds its message");
  }
  {
    // One array node claiming four million slots with none present.
    ByteVec forged = valid;
    forged.bytes.resize(nodeCountAt + 4);
    put32(forged, nodeCountAt, 1);
    forged.bytes.push_back(2);                 // array node
    for (int i = 0; i < 4; ++i) forged.bytes.push_back(i == 0 ? 2 : 0);  // u8 type
    forged.bytes.push_back(0);                 // scalar elements
    for (int i = 0; i < 4; ++i) forged.bytes.push_back(0);
    put32(forged, forged.bytes.size() - 4, 4000000);
    DecodedIsolateBootstrap decoded;
    CHECK_FALSE(decodeIsolateBootstrap(fixture.destination, fixture.program, fixture.child,
                                      forged, decoded, error));
    CHECK(error.code == TrapCode::InvalidTransfer);
    CHECK(error.reason == "isolate bootstrap node slot count exceeds its message");
  }
  CHECK(budget->used == before);
}

// spec: VM-MACH-005(3), VM-MACH-005(4)
TEST_CASE("execution registry shutdown permanently closes its identity scope") {
  IsolateRegistry registry;
  const auto first = registry.createIsolate();
  const auto second = registry.createIsolate();
  REQUIRE(first != kInvalidIsolateId);
  REQUIRE(second != kInvalidIsolateId);
  CHECK(first != second);
  REQUIRE(registry.get(first));
  CHECK(registry.get(first)->id() == first);
  registry.shutdown();
  CHECK(registry.isShuttingDown());
  CHECK(registry.size() == 0);
  CHECK(registry.createIsolate() == kInvalidIsolateId);
  IsolateRegistry independent;
  CHECK(independent.createIsolate() != kInvalidIsolateId);
}

// spec: VM-PORT-006(4), CONTRACT-DELEGATE-003(1), CONTRACT-DELEGATE-003(2)
TEST_CASE("closing a route preserves delegated bindings while future sends fail") {
  IsolateRegistry registry;
  const auto ownerId = registry.createIsolate();
  auto owner = registry.get(ownerId);
  REQUIRE(owner);
  const auto port = owner->createPort(1);
  REQUIRE(registry.publishPort(port));
  Isolate receiver(100);
  const auto binding = receiver.authority().mint(
      CapabilityTarget{CapabilityKind::Mailbox, port}, cap_rights::kSend);
  REQUIRE(binding.has_value());
  REQUIRE(portSend(registry, port, ByteVec{{1}}));
  REQUIRE(registry.unpublishPort(port));
  owner->destroyPort(port);
  CHECK_FALSE(portSend(registry, port, ByteVec{{2}}));
  const auto* stillBound = receiver.authority().resolve(*binding);
  REQUIRE(stillBound);
  CHECK(stillBound->target.route == port);
  CHECK(stillBound->rights == cap_rights::kSend);
  registry.remove(ownerId);
  CHECK_FALSE(portSend(registry, port, ByteVec{{3}}));
  CHECK(receiver.authority().resolve(*binding) != nullptr);
}

// spec: VM-PORT-007(4), VM-CAP-002(3)
TEST_CASE("mailbox capacity charges belong to the owner budget and close releases them") {
  Isolate owner(1);
  BudgetLimits limits;
  limits.queueCapacity = 2;
  auto budget = std::make_shared<Budget>(nullptr, limits);
  REQUIRE(owner.bindAuthority({}, budget));
  bool exhausted = false;
  const auto first = owner.createMailboxPort(2, exhausted);
  REQUIRE(first != kInvalidPortId);
  CHECK_FALSE(exhausted);
  CHECK(budget->used(BudgetResource::QueueCapacity) == 2);
  CHECK(owner.createMailboxPort(1, exhausted) == kInvalidPortId);
  CHECK(exhausted);
  CHECK(budget->used(BudgetResource::QueueCapacity) == 2);
  owner.destroyPort(first);
  CHECK(budget->used(BudgetResource::QueueCapacity) == 0);
  CHECK(owner.createMailboxPort(2, exhausted) != kInvalidPortId);
  CHECK_FALSE(exhausted);
}

// spec: VM-PORT-002(3), VM-PORT-005(2), VM-ISO-001(2)
TEST_CASE("empty mailbox polling is immediate and delivered bytes are independent copies") {
  IsolateRegistry registry;
  const auto id = registry.createIsolate();
  auto owner = registry.get(id);
  REQUIRE(owner);
  const auto port = owner->createPort(1);
  REQUIRE(registry.publishPort(port));
  CHECK_FALSE(owner->takeMessage(port).has_value());
  ByteVec original{{1, 2, 3}};
  REQUIRE(portSend(registry, port, original));
  original.bytes[0] = 99;
  owner->processInbound();
  auto received = owner->takeMessage(port);
  REQUIRE(received.has_value());
  CHECK(received->bytes.bytes == std::vector<uint8_t>{1, 2, 3});
  received->bytes.bytes[1] = 88;
  CHECK(original.bytes[1] == 2);
  CHECK_FALSE(owner->takeMessage(port).has_value());
}

// spec: VM-PORT-002(2)
TEST_CASE("capability bit patterns in an ordinary byte message grant no receiver authority") {
  IsolateRegistry registry;
  auto receiver = registry.get(registry.createIsolate());
  REQUIRE(receiver);
  const auto route = receiver->createPort(1);
  REQUIRE(registry.publishPort(route));
  AuthorityTable sender;
  const auto capability = sender.mint(CapabilityTarget{CapabilityKind::Mailbox, route},
      cap_rights::kSend | cap_rights::kDelegate);
  REQUIRE(capability.has_value());
  ByteVec bytes;
  for (int shift : {0, 8, 16, 24})
    bytes.bytes.push_back(static_cast<uint8_t>(static_cast<uint32_t>(*capability) >> shift));
  REQUIRE(portSend(registry, route, bytes));
  receiver->processInbound();
  const auto message = receiver->takeMessage(route);
  REQUIRE(message.has_value());
  CHECK(message->bytes.bytes == bytes.bytes);
  CHECK(message->caps.empty());
  CHECK(receiver->authority().liveCount() == 0);
  CHECK(receiver->authority().resolve(*capability) == nullptr);
}

// spec: VM-PORT-007(5), VM-PORT-002(5)
TEST_CASE("private machine routes carry tagged metadata without mailbox authority or capacity charges") {
  IsolateRegistry registry;
  auto owner = registry.get(registry.createIsolate());
  REQUIRE(owner);
  BudgetLimits limits;
  limits.queueCapacity = 0;
  auto budget = std::make_shared<Budget>(nullptr, limits);
  REQUIRE(owner->bindAuthority({}, budget));
  const auto privateRoute = owner->createPort();
  REQUIRE(privateRoute != kInvalidPortId);
  REQUIRE(registry.publishPort(privateRoute));
  for (int i = 0; i < 32; ++i) {
    Message message;
    message.dest = privateRoute;
    message.kind = MsgKind::Bootstrap;
    message.bytes.bytes = {static_cast<uint8_t>(i)};
    REQUIRE(owner->post(std::move(message)));
  }
  CHECK(budget->used(BudgetResource::QueueCapacity) == 0);
  CHECK(owner->authority().liveCount() == 0);
  owner->processInbound();
  for (int i = 0; i < 32; ++i) {
    const auto message = owner->takeMessage(privateRoute);
    REQUIRE(message.has_value());
    CHECK(message->kind == MsgKind::Bootstrap);
    CHECK(message->bytes.bytes == std::vector<uint8_t>{static_cast<uint8_t>(i)});
  }
  CHECK_FALSE(owner->takeMessage(privateRoute).has_value());
}

// =============================================================================
// Isolate Types Tests
// =============================================================================

// spec: VM-PORT-001(4)
TEST_CASE("P34 isolate_types - PortId encoding/decoding") {
  IsolateId iso = 42;
  uint32_t local = 100;
  
  PortId portId = makePortId(iso, local);
  
  CHECK(portIsolate(portId) == iso);
  CHECK(portLocal(portId) == local);
}

// spec: VM-PORT-001(4)
TEST_CASE("P34 isolate_types - PortId with max values") {
  IsolateId iso = 0xFFFFFFFF;
  uint32_t local = 0xFFFFFFFF;
  
  PortId portId = makePortId(iso, local);
  
  CHECK(portIsolate(portId) == iso);
  CHECK(portLocal(portId) == local);
}

// spec: VM-PORT-001(4)
TEST_CASE("route identifiers need both an isolate and a local index") {
  CHECK(isValidPortId(makePortId(1, 1)));
  CHECK(isValidPortId(makePortId(0x10001u, 0x10001u)));
  CHECK_FALSE(isValidPortId(kInvalidPortId));
  CHECK_FALSE(isValidPortId(makePortId(0, 1)));
  CHECK_FALSE(isValidPortId(makePortId(1, 0)));
}

// spec: VM-CAP-002(1), VM-CAP-002(2), VM-PORT-001(1), VM-PORT-001(2), VM-PORT-008(1), VM-PORT-008(3), VM-VAL-006(1)
TEST_CASE("authority table mints unforgeable, deduplicated bindings") {
  AuthorityTable table;
  const CapabilityTarget mailbox{CapabilityKind::Mailbox, makePortId(3, 7)};

  const auto owner = table.mint(mailbox, cap_rights::kMailboxAll);
  REQUIRE(owner.has_value());
  CHECK(*owner != 0);
  const auto again = table.mint(mailbox, cap_rights::kMailboxAll);
  REQUIRE(again.has_value());
  CHECK(*again == *owner);

  const auto sender = table.mint(mailbox, cap_rights::kSend);
  REQUIRE(sender.has_value());
  CHECK(*sender != *owner);
  CHECK(table.liveCount() == 2);

  const auto* resolved = table.resolve(*sender);
  REQUIRE(resolved != nullptr);
  CHECK(resolved->target == mailbox);
  CHECK(resolved->rights == cap_rights::kSend);

  // Zero, unminted indices, and a wrong generation name nothing.
  CHECK(table.resolve(0) == nullptr);
  CHECK(table.resolve(*sender + (1 << AuthorityTable::kGenerationBits)) == nullptr);
  CHECK(table.resolve(*owner + 1) == nullptr);

  // Another isolate's table does not recognize these bits.
  AuthorityTable other;
  CHECK(other.resolve(*owner) == nullptr);
}

// spec: VM-CAP-006
TEST_CASE("budget charges reach every ancestor and roll back on failure") {
  BudgetLimits rootLimits;
  rootLimits.fibers = 3;
  auto root = std::make_shared<Budget>(nullptr, rootLimits);
  BudgetLimits childLimits;
  childLimits.fibers = 2;
  auto child = std::make_shared<Budget>(root, childLimits);

  CHECK(child->charge(BudgetResource::Fibers, 2));
  CHECK(root->used(BudgetResource::Fibers) == 2);
  // The child's own limit stops a third unit before the root is touched.
  CHECK_FALSE(child->charge(BudgetResource::Fibers, 1));
  CHECK(root->used(BudgetResource::Fibers) == 2);
  CHECK(root->charge(BudgetResource::Fibers, 1));
  child->release(BudgetResource::Fibers, 1);
  CHECK(child->used(BudgetResource::Fibers) == 1);
  CHECK(root->used(BudgetResource::Fibers) == 2);
  // With the root full again, a child charge within the child's own limit
  // still fails and rolls the child's count back.
  CHECK(root->charge(BudgetResource::Fibers, 1));
  CHECK_FALSE(child->charge(BudgetResource::Fibers, 1));
  CHECK(child->used(BudgetResource::Fibers) == 1);
  // Unlimited resources never refuse.
  CHECK(child->charge(BudgetResource::QueueCapacity, 1u << 30));
}

// spec: VM-PORT-007(4), VM-CAP-006
// Delegated capabilities are storage the message owns as much as its bytes.
// They are charged while queued and the charge follows the message through
// rejection, receipt and close.
TEST_CASE("capability attachments are charged while queued and released with their message") {
  IsolateRegistry registry;
  auto owner = registry.get(registry.createIsolate());
  REQUIRE(owner);
  auto budget = std::make_shared<Budget>(nullptr, BudgetLimits{});
  REQUIRE(owner->bindAuthority({}, budget));
  const auto port = owner->createPort(1);
  REQUIRE(registry.publishPort(port));
  const auto attachments = [&] {
    return std::vector<CapabilityEntry>(
        3, CapabilityEntry{CapabilityTarget{CapabilityKind::Mailbox, port}, cap_rights::kSend});
  };
  const uint64_t queued = 2 + 3 * kCapabilityAttachmentChargeBytes;
  const auto heap = [&] { return budget->used(BudgetResource::HeapBytes); };

  // Enqueue: the payload and its attachments are both reserved.
  REQUIRE(portSend(registry, port, ByteVec{{1, 2}}, attachments()));
  CHECK(heap() == queued);
  // Rejection (the mailbox is full) charges nothing that outlives the call.
  CHECK_FALSE(portSend(registry, port, ByteVec{{3, 4}}, attachments()));
  CHECK(heap() == queued);
  // Receipt releases the whole message once its owner drops it.
  owner->processInbound();
  {
    auto message = owner->takeMessage(port);
    REQUIRE(message);
    CHECK(message->caps.size() == 3);
    CHECK(heap() == queued);
  }
  CHECK(heap() == 0);
  // Close discards a queued message together with its charge.
  REQUIRE(portSend(registry, port, ByteVec{{5, 6}}, attachments()));
  CHECK(heap() == queued);
  owner->processInbound();
  REQUIRE(registry.unpublishPort(port));
  owner->destroyPort(port);
  CHECK(heap() == 0);
}

// spec: VM-PORT-007(4), VM-CAP-006
TEST_CASE("an isolate's heap budget bounds the attachments queued for it") {
  IsolateRegistry registry;
  auto owner = registry.get(registry.createIsolate());
  REQUIRE(owner);
  BudgetLimits limits;
  limits.maxHeapBytes = 64;
  auto budget = std::make_shared<Budget>(nullptr, limits);
  REQUIRE(owner->bindAuthority({}, budget));
  const auto port = owner->createPort(0);
  REQUIRE(registry.publishPort(port));
  std::vector<CapabilityEntry> many(
      1000, CapabilityEntry{CapabilityTarget{CapabilityKind::Mailbox, port}, cap_rights::kSend});
  bool refused = false;
  try {
    portSend(registry, port, ByteVec{{1}}, std::move(many));
  } catch (const TrapException& error) {
    refused = error.code == TrapCode::BudgetExhausted;
  }
  CHECK(refused);
  CHECK(budget->used(BudgetResource::HeapBytes) == 0);
}

// spec: VM-CAP-003, VM-CAP-004
TEST_CASE("spawn manifest grants only what the spawner holds with delegate") {
  Isolate spawner(11);
  REQUIRE(spawner.bindAuthority(
      {ServiceGrant{ServiceKind::Console,
                    service_rights::kWrite | service_rights::kDelegate},
       ServiceGrant{ServiceKind::Clock, service_rights::kInvoke}},
      nullptr));
  CHECK(spawner.holdsGrant(ServiceKind::Console, service_rights::kWrite));
  CHECK_FALSE(spawner.holdsGrant(ServiceKind::Console, service_rights::kRead));
  CHECK(spawner.ambientRights(ServiceKind::FileSystem) == 0);

  SpawnManifest manifest;
  SpawnManifestError error;
  CHECK(resolveSpawnManifest(spawner, {}, manifest, error));
  CHECK(manifest.grants.empty());

  CHECK(resolveSpawnManifest(spawner, ArrayStorage({1, 1, 64, 2, 3, -1, 5}), manifest, error));
  REQUIRE(manifest.grants.size() == 1);
  CHECK(manifest.grants[0].service == ServiceKind::Console);
  CHECK(manifest.grants[0].rights == service_rights::kWrite);
  CHECK(manifest.budget.isolates == 2);
  CHECK(manifest.budget.fibers == 3);
  CHECK(manifest.budget.queueCapacity == kUnlimitedBudget);
  CHECK(manifest.budget.inflightRequests == 5);

  CHECK_FALSE(resolveSpawnManifest(spawner, ArrayStorage({1, 2, 32}), manifest, error));
  CHECK(error.code == TrapCode::GrantMissing);
  CHECK_FALSE(resolveSpawnManifest(spawner, ArrayStorage({1, 3, 16}), manifest, error));
  CHECK(error.code == TrapCode::CapabilityWidening);
  CHECK_FALSE(resolveSpawnManifest(spawner, ArrayStorage({1, 1, 32}), manifest, error));
  CHECK(error.code == TrapCode::CapabilityWidening);
  CHECK_FALSE(resolveSpawnManifest(spawner, ArrayStorage({2, 1, 64, 1, 64}), manifest, error));
  CHECK(error.code == TrapCode::InvalidCallArgs);
  CHECK_FALSE(resolveSpawnManifest(spawner, ArrayStorage({1, 1, 16}), manifest, error));
  CHECK(error.code == TrapCode::InvalidCallArgs);
  CHECK_FALSE(resolveSpawnManifest(spawner, ArrayStorage(std::vector<int32_t>{1, 1}), manifest, error));
  CHECK(error.code == TrapCode::InvalidCallArgs);
}

// spec: VM-CAP-003, VM-NATIVE-004(1)
TEST_CASE("a native grant with a negated name length carries the rights the spawner holds") {
  Isolate spawner(11);
  REQUIRE(spawner.bindAuthority({}, nullptr));
  const NativeGrants held{{"lib", 5u}};
  SpawnManifest manifest;
  SpawnManifestError error;

  REQUIRE(resolveSpawnManifest(spawner, ArrayStorage({-1, 1, -3, 0, 'l', 'i', 'b', 0}), manifest, error, &held));
  CHECK(manifest.nativeGrants == held);
  CHECK(manifest.grants.empty());

  // Its rights word states nothing.
  CHECK_FALSE(resolveSpawnManifest(spawner, ArrayStorage({-1, 1, -3, 1, 'l', 'i', 'b', 0}), manifest, error, &held));
  CHECK(error.code == TrapCode::InvalidCallArgs);
  // A length past the manifest, the most negative one included, is refused.
  for (const int32_t length : {-4, std::numeric_limits<int32_t>::min()}) {
    CHECK_FALSE(resolveSpawnManifest(spawner, ArrayStorage({-1, 1, length, 0, 'l', 'i', 'b', 0}), manifest, error, &held));
    CHECK(error.code == TrapCode::InvalidCallArgs);
  }
  // It never makes up a grant, and the refusal names the library.
  CHECK_FALSE(resolveSpawnManifest(spawner, ArrayStorage({-1, 1, -3, 0, 'b', 'i', 'l', 0}), manifest, error, &held));
  CHECK(error.code == TrapCode::GrantMissing);
  CHECK(error.reason.find("'bil'") != std::string::npos);
}

// spec: VM-CAP-007(1)
TEST_CASE("spawn authority delegates under the same explicit grant rules as other services") {
  Isolate parent(1);
  REQUIRE(parent.bindAuthority({ServiceGrant{ServiceKind::Spawn,
      service_rights::kInvoke | service_rights::kDelegate}}, nullptr));
  for (bool onward : {false, true}) {
    const auto rights = service_rights::kInvoke | (onward ? service_rights::kDelegate : 0u);
    SpawnManifest manifest;
    SpawnManifestError error;
    REQUIRE(resolveSpawnManifest(parent, ArrayStorage({1, static_cast<int32_t>(ServiceKind::Spawn), static_cast<int32_t>(rights)}), manifest, error));
    Isolate child(2);
    REQUIRE(child.bindAuthority(manifest.grants, nullptr));
    CHECK(child.holdsGrant(ServiceKind::Spawn, service_rights::kInvoke));
    CHECK(child.holdsGrant(ServiceKind::Spawn, service_rights::kDelegate) == onward);
    SpawnManifest next;
    const auto delegated = resolveSpawnManifest(child,
        ArrayStorage({1, static_cast<int32_t>(ServiceKind::Spawn), static_cast<int32_t>(service_rights::kInvoke)}), next, error);
    CHECK(delegated == onward);
    if (!onward) CHECK(error.code == TrapCode::CapabilityWidening);
  }
}

// spec: VM-PORT-006(2), VM-PORT-006(3), VM-PORT-007(2)
TEST_CASE("bounded mailbox rejects posts beyond capacity until one is taken") {
  Isolate isolate(9);
  const PortId port = isolate.createPort(2);
  REQUIRE(port != kInvalidPortId);

  CHECK(isolate.post(Message::makeBytes(port, ByteVec{{1}})));
  CHECK(isolate.post(Message::makeBytes(port, ByteVec{{2}})));
  CHECK_FALSE(isolate.post(Message::makeBytes(port, ByteVec{{3}})));

  isolate.processInbound();
  const auto first = isolate.takeMessage(port);
  REQUIRE(first.has_value());
  CHECK(first->bytes.bytes == std::vector<uint8_t>{1});
  CHECK(isolate.post(Message::makeBytes(port, ByteVec{{4}})));

  isolate.destroyPort(port);
  CHECK_FALSE(isolate.post(Message::makeBytes(port, ByteVec{{5}})));
  CHECK_FALSE(isolate.takeMessage(port).has_value());
}

// spec: VM-PORT-002(4), CONTRACT-DELEGATE-002
TEST_CASE("delegated capabilities travel beside the payload") {
  Isolate isolate(10);
  const PortId port = isolate.createPort(1);
  const CapabilityEntry delegated{
      CapabilityTarget{CapabilityKind::Mailbox, makePortId(4, 2)},
      cap_rights::kSend};
  REQUIRE(isolate.post(Message::makeBytes(port, ByteVec{{9}}, {delegated})));
  isolate.processInbound();
  const auto msg = isolate.takeMessage(port);
  REQUIRE(msg.has_value());
  CHECK(msg->bytes.bytes == std::vector<uint8_t>{9});
  REQUIRE(msg->caps.size() == 1);
  CHECK(msg->caps[0].target == delegated.target);
  CHECK(msg->caps[0].rights == cap_rights::kSend);
}

TEST_CASE("P34 isolate_types - ByteVec operations") {
  ByteVec vec;
  vec.bytes = {1, 2, 3, 4, 5};
  
  CHECK(vec.size() == 5);
  CHECK(vec.bytes[0] == 1);
  CHECK(vec.bytes[4] == 5);
}

TEST_CASE("P34 isolate_types - Message construction") {
  Message msg;
  msg.dest = makePortId(1, 10);
  msg.kind = MsgKind::Bytes;
  msg.bytes.bytes = {0xDE, 0xAD, 0xBE, 0xEF};
  
  CHECK(msg.dest != 0);
  CHECK(msg.kind == MsgKind::Bytes);
  CHECK(msg.bytes.size() == 4);
}

TEST_CASE("P34 isolate_types - Control message") {
  Message msg;
  msg.dest = makePortId(1, 0);
  msg.kind = MsgKind::Control;
  msg.controlCode = ControlCode::Cancel;
  
  CHECK(msg.kind == MsgKind::Control);
  CHECK(msg.controlCode == ControlCode::Cancel);
}

// =============================================================================
// InboundQueue Tests
// =============================================================================

TEST_CASE("P34 inbound_queue - push and drain") {
  InboundQueue queue;
  
  Message msg1;
  msg1.dest = makePortId(1, 1);
  msg1.kind = MsgKind::Bytes;
  msg1.bytes.bytes = {1, 2, 3};
  
  Message msg2;
  msg2.dest = makePortId(1, 2);
  msg2.kind = MsgKind::Bytes;
  msg2.bytes.bytes = {4, 5, 6};
  
  queue.push(std::move(msg1));
  queue.push(std::move(msg2));
  
  CHECK(queue.hasWork());
  
  std::vector<Message> out;
  queue.drain(out);
  
  CHECK(out.size() == 2);
  CHECK(out[0].bytes.size() == 3);
  CHECK(out[1].bytes.size() == 3);
  CHECK_FALSE(queue.hasWork());
}

TEST_CASE("P34 inbound_queue - empty drain") {
  InboundQueue queue;
  
  std::vector<Message> out;
  queue.drain(out);
  
  CHECK(out.empty());
  CHECK_FALSE(queue.hasWork());
}

TEST_CASE("P34 inbound_queue - waitForWork with timeout") {
  InboundQueue queue;
  
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10);
  bool hasWork = queue.waitForWork(deadline);
  
  CHECK_FALSE(hasWork);
}

// spec: VM-PORT-003(1)
TEST_CASE("P34 inbound_queue - concurrent push") {
  InboundQueue queue;
  
  std::thread t1([&queue]() {
    for (int i = 0; i < 100; ++i) {
      Message msg;
      msg.dest = makePortId(1, static_cast<uint32_t>(i));
      msg.kind = MsgKind::Bytes;
      queue.push(std::move(msg));
    }
  });
  
  std::thread t2([&queue]() {
    for (int i = 100; i < 200; ++i) {
      Message msg;
      msg.dest = makePortId(1, static_cast<uint32_t>(i));
      msg.kind = MsgKind::Bytes;
      queue.push(std::move(msg));
    }
  });
  
  t1.join();
  t2.join();
  
  std::vector<Message> out;
  queue.drain(out);
  
  CHECK(out.size() == 200);
}

// =============================================================================
// PortTable Tests
// =============================================================================

TEST_CASE("P34 port_table - create and get") {
  PortTable table;
  table.setIsolate(1);
  
  PortId port1 = table.create();
  PortId port2 = table.create();
  
  CHECK(port1 != port2);
  CHECK(portIsolate(port1) == 1);
  CHECK(portIsolate(port2) == 1);
  
  PortState* ps1 = table.get(port1);
  PortState* ps2 = table.get(port2);
  
  CHECK(ps1 != nullptr);
  CHECK(ps2 != nullptr);
  CHECK(ps1 != ps2);
  CHECK(ps1->id == port1);
  CHECK(ps2->id == port2);
}

TEST_CASE("P34 port_table - get invalid port") {
  PortTable table;
  table.setIsolate(1);
  
  PortId invalid = makePortId(1, 9999);
  PortState* ps = table.get(invalid);
  
  CHECK(ps == nullptr);
}

TEST_CASE("P34 port_table - get wrong isolate") {
  PortTable table;
  table.setIsolate(1);
  
  PortId port = table.create();
  
  // Modify isolate ID in port (simulate cross-isolate access)
  PortId wrongIso = makePortId(2, portLocal(port));
  PortState* ps = table.get(wrongIso);
  
  CHECK(ps == nullptr);  // Should reject ports from other isolates
}

TEST_CASE("P34 port_table - inbox operations") {
  PortTable table;
  table.setIsolate(1);
  
  PortId port = table.create();
  PortState* ps = table.get(port);
  REQUIRE(ps != nullptr);
  
  // Add messages to inbox
  Message msg1;
  msg1.bytes.bytes = {1, 2, 3};
  ps->inbox.push_back(std::move(msg1));
  
  Message msg2;
  msg2.bytes.bytes = {4, 5, 6};
  ps->inbox.push_back(std::move(msg2));
  
  CHECK_FALSE(ps->inbox.empty());
  
  // Pop message (returns by value, not pointer)
  Message popped = ps->popMessage();
  CHECK(popped.bytes.size() == 3);
  CHECK(popped.bytes.bytes[0] == 1);
}

// =============================================================================
// IsolateRegistry Tests
// =============================================================================

TEST_CASE("P34 registry - create and get isolate") {
  IsolateRegistry registry;
  
  IsolateId id = registry.createIsolate();
  CHECK(id != 0);
  
  auto iso = registry.get(id);
  REQUIRE(iso != nullptr);
  CHECK(iso->id() == id);
}

TEST_CASE("P34 registry - multiple isolates") {
  IsolateRegistry registry;
  
  IsolateId id1 = registry.createIsolate();
  IsolateId id2 = registry.createIsolate();
  IsolateId id3 = registry.createIsolate();
  
  CHECK(id1 != id2);
  CHECK(id2 != id3);
  CHECK(id1 != id3);
  
  CHECK(registry.size() == 3);
  CHECK(registry.exists(id1));
  CHECK(registry.exists(id2));
  CHECK(registry.exists(id3));
}

TEST_CASE("P34 registry - get invalid id") {
  IsolateRegistry registry;
  
  auto iso = registry.get(9999);
  CHECK(iso == nullptr);
}

// spec: VM-PORT-006(5)
TEST_CASE("P34 registry - remove isolate") {
  IsolateRegistry registry;
  
  IsolateId id = registry.createIsolate();
  CHECK(registry.exists(id));
  auto isolate = registry.get(id);
  REQUIRE(isolate != nullptr);
  const PortId port = isolate->createPort();
  REQUIRE(registry.publishPort(port));
  CHECK(registry.isPortPublished(port));
  
  registry.remove(id);
  CHECK_FALSE(registry.exists(id));
  CHECK(registry.get(id) == nullptr);
  CHECK_FALSE(registry.isPortPublished(port));
}

// spec: VM-PORT-006(5)
TEST_CASE("P34 registry - clear all") {
  IsolateRegistry registry;
  
  const IsolateId routedId = registry.createIsolate();
  auto routed = registry.get(routedId);
  REQUIRE(routed != nullptr);
  const PortId routedPort = routed->createPort();
  REQUIRE(registry.publishPort(routedPort));
  registry.createIsolate();
  registry.createIsolate();
  
  CHECK(registry.size() == 3);
  
  registry.clear();
  
  CHECK(registry.size() == 0);
  CHECK_FALSE(registry.isPortPublished(routedPort));
  CHECK_FALSE(registry.post(
      Message::makeBytes(routedPort, ByteVec{{1}})));

  // IDs are not recycled by clear, so a stale port can never regain routing
  // authority when a later isolate creates the same local port number.
  const IsolateId replacementId = registry.createIsolate();
  CHECK(replacementId != routedId);
}

TEST_CASE("P34 registry - spawn and shutdown are one supervision boundary") {
  for (int iteration = 0; iteration < 32; ++iteration) {
    auto registry = std::make_shared<IsolateRegistry>();
    IsolateConfig config;
    config.isolates = registry;

    std::atomic<bool> start{false};
    IsolateId created = kInvalidIsolateId;
    std::thread spawner([&] {
      while (!start.load(std::memory_order_acquire))
        std::this_thread::yield();
      created = registry->createStartedIsolate(config, ByteVec{});
    });
    std::thread stopper([&] {
      while (!start.load(std::memory_order_acquire))
        std::this_thread::yield();
      registry->shutdown();
    });

    start.store(true, std::memory_order_release);
    spawner.join();
    stopper.join();

    CHECK(registry->isShuttingDown());
    CHECK(registry->size() == 0);
    if (created != kInvalidIsolateId)
      CHECK_FALSE(registry->exists(created));
  }
}

// spec: VM-PORT-003(1)
TEST_CASE("P34 registry - post routes to isolate") {
  IsolateRegistry registry;
  
  IsolateId id = registry.createIsolate();
  auto iso = registry.get(id);
  REQUIRE(iso != nullptr);
  
  PortId port = iso->createPort();
  REQUIRE(registry.publishPort(port));
  
  Message msg;
  msg.dest = port;
  msg.kind = MsgKind::Bytes;
  msg.bytes.bytes = {1, 2, 3};
  
  CHECK(registry.post(std::move(msg)));
  
  // Check message arrived in inbound queue
  CHECK(iso->inbound().hasWork());
}

// spec: VM-PORT-006(2)
TEST_CASE("P34 registry - post requires exact published port") {
  IsolateRegistry registry;

  const IsolateId id = registry.createIsolate();
  auto isolate = registry.get(id);
  REQUIRE(isolate != nullptr);
  const PortId published = isolate->createPort();
  const PortId fabricated = makePortId(id, portLocal(published) + 1);

  CHECK_FALSE(registry.post(
      Message::makeBytes(published, ByteVec{{1}})));
  CHECK_FALSE(registry.post(
      Message::makeBytes(fabricated, ByteVec{{2}})));
  CHECK_FALSE(isolate->inbound().hasWork());

  REQUIRE(registry.publishPort(published));
  CHECK(registry.isPortPublished(published));
  CHECK_FALSE(registry.isPortPublished(fabricated));
  CHECK(registry.post(
      Message::makeBytes(published, ByteVec{{3}})));
  CHECK_FALSE(registry.post(
      Message::makeBytes(fabricated, ByteVec{{4}})));

  REQUIRE(registry.unpublishPort(published));
  CHECK_FALSE(registry.isPortPublished(published));
  CHECK_FALSE(registry.unpublishPort(published));
  CHECK_FALSE(registry.post(
      Message::makeBytes(published, ByteVec{{5}})));
}

// spec: VM-PORT-006(2)
TEST_CASE("P34 registry - closed owner rejects a published route") {
  IsolateRegistry registry;

  const IsolateId id = registry.createIsolate();
  auto isolate = registry.get(id);
  REQUIRE(isolate != nullptr);
  const PortId port = isolate->createPort();
  REQUIRE(registry.publishPort(port));

  isolate->deactivatePorts();

  CHECK_FALSE(registry.post(
      Message::makeBytes(port, ByteVec{{42}})));
  CHECK_FALSE(isolate->inbound().hasWork());
}

// spec: VM-PORT-006(5)
TEST_CASE("P34 registry - unpublish owner removes only its exact routes") {
  IsolateRegistry registry;

  const IsolateId firstId = registry.createIsolate();
  const IsolateId secondId = registry.createIsolate();
  auto first = registry.get(firstId);
  auto second = registry.get(secondId);
  REQUIRE(first != nullptr);
  REQUIRE(second != nullptr);
  const PortId firstPortA = first->createPort();
  const PortId firstPortB = first->createPort();
  const PortId secondPort = second->createPort();
  REQUIRE(registry.publishPort(firstPortA));
  REQUIRE(registry.publishPort(firstPortB));
  REQUIRE(registry.publishPort(secondPort));

  CHECK(registry.unpublishPorts(firstId) == 2);
  CHECK_FALSE(registry.isPortPublished(firstPortA));
  CHECK_FALSE(registry.isPortPublished(firstPortB));
  CHECK(registry.isPortPublished(secondPort));
  CHECK(registry.unpublishPorts(firstId) == 0);
}

// spec: VM-PORT-001(4)
TEST_CASE("P34 registry - publish rejects foreign and invalid routes") {
  IsolateRegistry registry;

  const IsolateId id = registry.createIsolate();
  CHECK_FALSE(registry.publishPort(makePortId(id + 1, 1)));
  CHECK_FALSE(registry.publishPort(makePortId(id, 0)));
  // Routes are VM-internal, so they are not limited to a packed public width.
  CHECK(registry.publishPort(makePortId(id, 0x10000u)));
}

// =============================================================================
// Isolate Lifecycle Tests
// =============================================================================

TEST_CASE("P34 isolate - basic creation") {
  auto iso = std::make_shared<Isolate>(1);
  
  CHECK(iso->id() == 1);
  CHECK_FALSE(iso->isDone());
  CHECK_FALSE(iso->isCancelRequested());
}

TEST_CASE("P34 isolate - create port") {
  auto iso = std::make_shared<Isolate>(1);
  
  PortId port = iso->createPort();
  
  CHECK(portIsolate(port) == 1);
  CHECK(portLocal(port) != 0);
}

TEST_CASE("P34 isolate - post message") {
  auto iso = std::make_shared<Isolate>(1);
  const PortId port = iso->createPort();
  
  Message msg;
  msg.dest = port;
  msg.kind = MsgKind::Bytes;
  msg.bytes.bytes = {1, 2, 3};
  
  CHECK(iso->post(std::move(msg)));
  
  CHECK(iso->inbound().hasWork());
}

TEST_CASE("P34 isolate - request cancel") {
  auto iso = std::make_shared<Isolate>(1);
  
  CHECK_FALSE(iso->isCancelRequested());
  
  iso->requestCancel();
  
  CHECK(iso->isCancelRequested());
}

TEST_CASE("P34 isolate - start empty isolate") {
  auto iso = std::make_shared<Isolate>(1);
  
  IsolateConfig config;
  // No program - just runs event loop
  
  iso->start(config, ByteVec{}, 0);
  
  // Give it a moment to start
  std::this_thread::sleep_for(std::chrono::milliseconds(10));
  
  // Send cancel to stop it
  iso->requestCancel();
  
  iso->join();
  
  CHECK(iso->isDone());
  CHECK(iso->exit().ok);
}

// =============================================================================
// Entry Function Validation Tests
// =============================================================================

TEST_CASE("P34 entry_validation - bytes to bytes function") {
  VmFunction fn;
  fn.argCount = 1;
  fn.regTypes = {VmValueType::Handle, VmValueType::Handle};  // r0=result, r1=arg
  // No returnType field - uses regTypes[0] for return type check
  
  auto result = validateEntryFunction(fn);
  
  CHECK(result.valid);
  CHECK(result.kind == EntrySignatureKind::BytesToBytes);
}

TEST_CASE("P34 entry_validation - void to void function") {
  VmFunction fn;
  fn.argCount = 0;
  fn.regTypes = {VmValueType::I32};  // r0=result placeholder
  
  auto result = validateEntryFunction(fn);
  
  CHECK(result.valid);
  CHECK(result.kind == EntrySignatureKind::VoidToVoid);
}

TEST_CASE("P34 entry_validation - too many args") {
  VmFunction fn;
  fn.argCount = 3;  // Invalid: should be 0 or 1
  
  auto result = validateEntryFunction(fn);
  
  CHECK_FALSE(result.valid);
  CHECK_FALSE(result.error.empty());
}

// =============================================================================
// Error Propagation Tests
// =============================================================================

TEST_CASE("P34 error_propagation - capture success") {
  ByteVec result;
  result.bytes = {42, 43, 44};
  
  IsolateExit exit = captureIsolateSuccess(std::move(result));
  
  CHECK(exit.ok);
  CHECK(exit.result.size() == 3);
  CHECK(exit.trapMessage.empty());
}

TEST_CASE("P34 error_propagation - format success exit publishes no trap record") {
  ByteVec result;
  result.bytes = {1, 2, 3};
  
  IsolateExit exit = captureIsolateSuccess(std::move(result));
  
  VmExecResult completed;
  bool called = false;
  TrapStream stream{[](void* state, const char*, size_t) {
    *static_cast<bool*>(state) = true;
  }, &called};
  stream.report(nullptr, completed, 2, 1);
  CHECK(exit.ok);
  CHECK(exit.result.bytes == std::vector<uint8_t>{1, 2, 3});
  CHECK_FALSE(called);
}

// spec: VM-ISO-006(3)
TEST_CASE("P34 error_propagation - make join trap message") {
  IsolateExit exit;
  exit.ok = false;
  exit.trapMessage = "division by zero";
  
  std::string msg = makeJoinTrapMessage(exit, 1);
  
  CHECK(msg == "Joined isolate 1 trapped: division by zero");
}

// =============================================================================
// Port Operations Tests
// =============================================================================

// spec: VM-PORT-004(1), VM-PORT-004(2)
TEST_CASE("port send settles acceptance without running a receiver") {
  IsolateRegistry registry;
  auto owner = registry.get(registry.createIsolate());
  REQUIRE(owner);
  const auto port = owner->createPort(1);
  REQUIRE(registry.publishPort(port));

  CHECK(portSend(registry, port, ByteVec{{10, 20, 30}}));
  CHECK_FALSE(portSend(registry, port, ByteVec{{40}}));
  owner->processInbound();
  const auto accepted = owner->takeMessage(port);
  REQUIRE(accepted.has_value());
  CHECK(accepted->bytes.bytes == std::vector<uint8_t>{10, 20, 30});

  REQUIRE(registry.unpublishPort(port));
  CHECK_FALSE(portSend(registry, port, ByteVec{{50}}));
}

// spec: VM-PORT-004(2)
TEST_CASE("P34 port_ops - portSend to invalid port") {
  // Clear global registry
  globalIsolateRegistry().clear();
  
  PortId invalid = makePortId(999, 1);  // Non-existent isolate
  
  ByteVec bytes;
  bytes.bytes = {1, 2, 3};
  
  bool sent = portSend(globalIsolateRegistry(), invalid, std::move(bytes));
  
  CHECK_FALSE(sent);
}

// spec: VM-PORT-003(2), VM-PORT-005(1)
TEST_CASE("port scheduler wakes one receiver per queued message") {
  Isolate isolate(0x8000u);
  const PortId port = isolate.createPort();
  REQUIRE(isolate.post(Message::makeBytes(port, ByteVec{{42}})));

  FiberTable fibers;
  for (int32_t id = 0; id < 2; ++id) {
    auto fiber = std::make_unique<Fiber>();
    fiber->id = id;
    fiber->status = FiberStatus::Blocked;
    fiber->waitKind = FiberWaitKind::Port;
    fiber->blockedOnPort = port;
    fiber->blockedPc = 17;
    fiber->stack.emplace_back();
    fiber->stack.back().pc = 99;
    fibers.push_back(std::move(fiber));
  }
  ReadyQueue runQueue;

  CHECK(pumpIsolateMessages(isolate, fibers, runQueue) == 1);
  REQUIRE(runQueue.size() == 1);
  const auto first = static_cast<std::size_t>(runQueue.ids().front());
  const auto second = first == 0 ? 1u : 0u;
  CHECK(fibers[first]->reservedPortMessage == port);
  CHECK(fibers[second]->status == FiberStatus::Blocked);

  // The first runnable fiber owns the only queued message until its receive
  // intrinsic replays, so another scheduler pass must not wake the peer.
  CHECK(pumpIsolateMessages(isolate, fibers, runQueue) == 0);
  CHECK(fibers[second]->status == FiberStatus::Blocked);
}

// spec: VM-PORT-005(4), VM-PORT-006
TEST_CASE("closing a mailbox wakes every parked receiver") {
  Isolate isolate(0x8001u);
  const PortId port = isolate.createPort(4);

  FiberTable fibers;
  for (int32_t id = 0; id < 2; ++id) {
    auto fiber = std::make_unique<Fiber>();
    fiber->id = id;
    fiber->status = FiberStatus::Blocked;
    fiber->waitKind = FiberWaitKind::Port;
    fiber->blockedOnPort = port;
    fiber->stack.emplace_back();
    fibers.push_back(std::move(fiber));
  }
  ReadyQueue runQueue;
  CHECK(pumpIsolateMessages(isolate, fibers, runQueue) == 0);

  isolate.destroyPort(port);
  CHECK(pumpIsolateMessages(isolate, fibers, runQueue) == 2);
  CHECK(runQueue.size() == 2);
}

// =============================================================================
// Integration Tests
// =============================================================================

// spec: VM-PORT-002(1)
TEST_CASE("P34 integration - message round trip") {
  // Clear global registry
  globalIsolateRegistry().clear();
  
  // Create isolate
  IsolateId id = globalIsolateRegistry().createIsolate();
  auto iso = globalIsolateRegistry().get(id);
  REQUIRE(iso != nullptr);
  
  // Create port
  PortId port = iso->createPort();
  REQUIRE(globalIsolateRegistry().publishPort(port));
  
  // Send message
  ByteVec outBytes;
  outBytes.bytes = {0xCA, 0xFE, 0xBA, 0xBE};
  bool sent = portSend(globalIsolateRegistry(), port, std::move(outBytes));
  CHECK(sent);
  
  // Drain inbound queue
  std::vector<Message> drained;
  iso->inbound().drain(drained);
  CHECK(drained.size() == 1);
  
  // Verify message content
  CHECK(drained[0].bytes.size() == 4);
  CHECK(drained[0].bytes.bytes[0] == 0xCA);
  CHECK(drained[0].bytes.bytes[3] == 0xBE);
  
  // Clean up
  globalIsolateRegistry().clear();
}

TEST_CASE("P34 integration - multiple ports same isolate") {
  // Clear global registry
  globalIsolateRegistry().clear();
  
  IsolateId id = globalIsolateRegistry().createIsolate();
  auto iso = globalIsolateRegistry().get(id);
  REQUIRE(iso != nullptr);
  
  PortId port1 = iso->createPort();
  PortId port2 = iso->createPort();
  PortId port3 = iso->createPort();
  REQUIRE(globalIsolateRegistry().publishPort(port1));
  REQUIRE(globalIsolateRegistry().publishPort(port2));
  REQUIRE(globalIsolateRegistry().publishPort(port3));
  
  CHECK(port1 != port2);
  CHECK(port2 != port3);
  
  // Send to different ports
  ByteVec b1; b1.bytes = {1};
  ByteVec b2; b2.bytes = {2};
  ByteVec b3; b3.bytes = {3};
  
  portSend(globalIsolateRegistry(), port1, std::move(b1));
  portSend(globalIsolateRegistry(), port2, std::move(b2));
  portSend(globalIsolateRegistry(), port3, std::move(b3));
  
  std::vector<Message> drained;
  iso->inbound().drain(drained);
  
  CHECK(drained.size() == 3);
  
  // Clean up
  globalIsolateRegistry().clear();
}

TEST_CASE("P34 integration - global registry singleton") {
  // Clear any previous state
  globalIsolateRegistry().clear();
  
  IsolateId id1 = globalIsolateRegistry().createIsolate();
  IsolateId id2 = globalIsolateRegistry().createIsolate();
  
  CHECK(id1 != id2);
  CHECK(globalIsolateRegistry().size() == 2);
  
  // Clean up
  globalIsolateRegistry().clear();
}

}  // namespace caldril::vm

namespace caldril::vm {

// A bigint captured by a closure crosses by content.
// spec: VM-ISO-002(10), VM-VAL-008(2)
TEST_CASE("bootstrap copies a bigint magnitude into its destination heap") {
  NativeBootstrapFixture fixture;
  const std::array<uint32_t, 3> limbs{0x12345678u, 0x87654321u, 1u};
  const auto captured = fixture.source.allocBigInt({true, limbs});
  const auto base = fixture.program.classLayouts[1].headerSlots;
  (*fixture.sourceFields().fields)[base + 1] = captured;

  ByteVec encoded;
  BootstrapTransferError error{};
  REQUIRE(encodeIsolateBootstrap(fixture.source, fixture.program, fixture.parent,
      fixture.closure, fixture.arguments, encoded, error));
  fixture.destination.allocObject(1, 0);
  fixture.destination.allocObject(1, 0);
  DecodedIsolateBootstrap decoded{};
  REQUIRE(decodeIsolateBootstrap(fixture.destination, fixture.program, fixture.child,
      encoded, decoded, error));

  uint32_t index = 0;
  HandleError invalid{};
  REQUIRE(parseObjectHandle(decoded.closureHandle, index, invalid));
  IMemoryManager::ObjectView closure{};
  REQUIRE(fixture.destination.tryGetObject(index, closure));
  const auto copy = (*closure.fields)[base + 1];
  CHECK(copy != captured);
  REQUIRE(parseObjectHandle(copy, index, invalid));
  bigint::View value;
  REQUIRE(fixture.destination.tryGetBigInt(index, value));
  CHECK(bigint::compare(value, {true, limbs}) == 0);
  CHECK(fixture.destination.isLiveReference(copy));
}

} // namespace caldril::vm

namespace caldril::vm {

// VM-ISO-002(4), VM-GC-002(1)
TEST_CASE("child transfer copies literal bytes before the image is released") {
  NativeBootstrapFixture fixture;
  auto image = std::make_shared<ModuleImage>();
  image->stringPool.emplace_back(4096, 'x');
  std::weak_ptr<const ModuleImage> witness = image;
  const auto handle = fixture.source.allocStringLiteral(
      std::shared_ptr<const std::string>(image, &image->stringPool.front()));
  image.reset();
  const auto field = fixture.program.classLayouts[1].headerSlots + 1;
  (*fixture.sourceFields().fields)[field] = handle;
  ByteVec encoded;
  BootstrapTransferError error;
  REQUIRE(encodeIsolateBootstrap(fixture.source, fixture.program, fixture.parent,
                                 fixture.closure, fixture.arguments, encoded, error));

  fixture.source.collect(RootSetView{});
  REQUIRE(witness.expired());
  std::string_view text;

  DecodedIsolateBootstrap decoded;
  REQUIRE(decodeIsolateBootstrap(fixture.destination, fixture.program, fixture.child,
                                 encoded, decoded, error));
  IMemoryManager::ObjectView closure;
  REQUIRE(fixture.destination.tryGetObject(static_cast<uint32_t>(decoded.closureHandle) >> 2, closure));
  const auto copy = (*closure.fields)[field];
  REQUIRE(fixture.destination.tryGetString(static_cast<uint32_t>(copy) >> 2, text));
  CHECK(text == std::string(4096, 'x'));
}

} // namespace caldril::vm
