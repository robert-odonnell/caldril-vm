// A program code crossing an isolate boundary (VM-ISO-006(3),
// VM-ISO-001): the child's fault keeps its code, display name, message and
// stack text, and the parent's join hard-traps with ProgramCode and that name.
// No payload crosses, and the name is never resolved against the parent's
// codes, so the error is never catchable there.

#include <doctest.h>

#include <memory>
#include <string>
#include <vector>

#include "runtime/vm/byte_arrays.h"
#include "runtime/vm/isolate/error_propagation.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/vm_fibers.h"
#include "runtime/vm/vm_interpreter.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"
#include "support/frame_cells.h"

namespace caldril::vm {

// spec: VM-ISO-006(3)
TEST_CASE("an isolate's program-code fault keeps its display name and no payload") {
  VmExecResult trapped;
  trapped.trapped = true;
  trapped.code = TrapCode::ProgramCode;
  trapped.codeName = "iso.lib.Api.Boom";
  trapped.trapMsg = "vm.trap: it broke at pc=0x0000";
  const auto exit = captureIsolateTrap(trapped);
  CHECK_FALSE(exit.ok);
  CHECK(exit.code == TrapCode::ProgramCode);
  CHECK(exit.codeName == "iso.lib.Api.Boom");
  CHECK(exit.trapMessage.rfind("iso.lib.Api.Boom: ", 0) == 0);
}

namespace {

// A hand-linked program: function 0 is the child entry (closure type 1),
// function 1 the parent, which spawns it and joins it inside a catch of the
// program code "iso.lib.Api.Boom" (runtime id 0x100) that must not run. Type 5
// is a class with one i32 field, Boom's payload type when `payload` is set. With
// `outcomeParent`, that function is the parent instead: r4 holds a code buffer
// of `codeCells` cells and r5 a details buffer, for @isolate_outcome.
VmExecResult spawnAndJoin(VmFunction childFn, bool payload, const VmFunction* outcomeParent = nullptr,
                          size_t codeCells = 1) {
  ModuleImage module;
  LoadedProgram program;
  GcMemoryManager memory{VmConfig{}};
  program.u8TypeId = 2;
  program.stringTypeId = 3;
  program.runtimeTypes.resize(6);
  program.runtimeTypeKinds = {RuntimeTypeKind::Unknown, RuntimeTypeKind::Class, RuntimeTypeKind::Value,
                              RuntimeTypeKind::String, RuntimeTypeKind::Function, RuntimeTypeKind::Class};
  program.typeIsRef = {0, 1, 0, 1, 1, 1};
  for (size_t i = 0; i != program.runtimeTypes.size(); ++i)
    program.runtimeTypes[i].kind = program.runtimeTypeKinds[i];
  program.classLayouts.resize(6);
  program.classLayouts[1].isValid = true;
  program.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
  program.classLayouts[5].isValid = true;
  program.classLayouts[5].headerSlots = VmModule::kObjectHeaderSlots;
  program.classLayouts[5].fieldCount = 1;
  program.classLayouts[5].fieldIsRef = {0};
  program.closureFuncs.resize(2);
  program.closureFuncs[1] = FuncRef{0, 0};
  program.closureExposedTypeIds = {0, 4};
  program.errorCodes.push_back(RuntimeErrorCode{"iso.lib.Api.Boom", payload ? 5u : 0u, 0});
  program.ifaceBoxLayout.headerSlots = VmModule::kObjectHeaderSlots;

  BytecodeBuilder join;
  const auto start = join.newLabel();
  const auto end = join.newLabel();
  const auto handler = join.newLabel();
  join.bind(start);
  join.emitMov(1, 0);
  join.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::IsolateJoin), 1);
  join.bind(end);
  join.emitRet(0);
  join.bind(handler);
  join.emitI32Const(0, 7);
  join.emitRet(0);
  auto parentFn = test::buildFunction("parent", 4, 0, join);
  parentFn.code.insert(parentFn.code.begin(), static_cast<uint8_t>(Op::ISOLATE_SPAWN));
  // The spawn shifted every label by one byte.
  parentFn.handlers = {{VmFunction::HandlerKind::Catch, parentFn.labelOffsets[handler.index] + 1u,
                        kFirstProgramCodeOperand, kFirstProgramRuntimeCode}};
  parentFn.tryRegions = {{parentFn.labelOffsets[start.index] + 1u, parentFn.labelOffsets[end.index] + 1u, 0, 1}};
  if (outcomeParent)
    parentFn = *outcomeParent;
  module.functions = {std::move(childFn), parentFn};
  module.stringPool = {"iso.main", "it broke"};
  LoadedModule loaded;
  loaded.image = &module;
  loaded.codeRuntimeIds = {kFirstProgramRuntimeCode};
  program.modules.push_back(loaded);

  const auto closure = memory.allocObject(1, program.classLayouts[1].totalSlots());
  const auto arguments = allocByteArray(memory, program, std::vector<uint8_t>{1, 2, 3});
  const auto manifest = memory.allocArray(0, false, ArrayStorage(std::vector<int32_t>{
      1, static_cast<int32_t>(ServiceKind::Spawn), static_cast<int32_t>(service_rights::kInvoke)}));
  auto registry = std::make_shared<IsolateRegistry>();
  auto parent = registry->get(registry->createIsolate());
  REQUIRE(parent);
  REQUIRE(parent->bindAuthority({ServiceGrant{ServiceKind::Spawn,
      service_rights::kInvoke | service_rights::kDelegate}}, nullptr));
  FiberTable fibers;
  fibers.push_back(std::make_unique<Fiber>());
  CallFrame frame;
  frame.funcId = 1;
  std::vector<VmCell> regs{0, closure, arguments, manifest};
  if (outcomeParent) {
    regs.push_back(memory.allocArray(0, false, ArrayStorage(std::vector<int32_t>(codeCells))));
    regs.push_back(memory.allocArray(3, true, ArrayStorage(std::vector<int32_t>(2))));
  }
  frame.regs = test::cellsOf(std::move(regs));
  fibers[0]->stack.push_back(std::move(frame));
  std::vector<CancelSlot> cancelSlots{CancelSlot{}};
  ReadyQueue queue{0};
  VmHost host;
  globalIsolateRegistry().clear();
  globalIsolateRegistry().shutdown();
  struct RestoreGlobal {
    ~RestoreGlobal() { globalIsolateRegistry().clear(); }
  } restore;
  auto result = runFiberScheduler(fibers, cancelSlots, queue, program, module, module.functions[1],
      memory, [] { return RootSetView{}; }, host, *parent, registry);
  registry->shutdown();
  return result;
}

} // namespace

// spec: VM-ISO-006(3), VM-TRAP-014(2)
TEST_CASE("a child faulting with a program code makes the parent's join hard-trap with ProgramCode") {
  BytecodeBuilder child;
  child.emitStringConst(1, 1);
  child.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TrapSetMessage), 1);
  child.emitThrow(kFirstProgramCodeOperand);
  child.emitRet(0);
  auto childFn = test::buildFunction("child", 2, 2, child, 2);
  childFn.localTypes = {VmValueType::Object, VmValueType::Array};
  const auto result = spawnAndJoin(childFn, false);
  INFO(result.trapMsg);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::ProgramCode);
  CHECK(result.codeName == "iso.lib.Api.Boom");
  CHECK(result.trapMsg.find("it broke") != std::string::npos);
}

// spec: VM-ISO-006(4), CONTRACT-HOST-015(4)
TEST_CASE("an outcome links a trapped child to the caller's next throw only when asked") {
  enum class After { Nothing, Return, Rethrow, ThrowAgain };
  const auto run = [](size_t codeCells, After after) {
    BytecodeBuilder child;
    child.emitThrow(kFirstProgramCodeOperand);
    child.emitRet(0);
    auto childFn = test::buildFunction("child", 2, 2, child, 2);
    childFn.localTypes = {VmValueType::Object, VmValueType::Array};

    BytecodeBuilder code;
    const auto start = code.newLabel();
    const auto end = code.newLabel();
    const auto handler = code.newLabel();
    code.emitMov(1, 0);
    code.emitMov(2, 4);
    code.emitMov(3, 5);
    code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::IsolateOutcome), 3);
    code.bind(start);
    code.emitThrow(kFirstProgramCodeOperand);
    code.bind(end);
    code.emitRet(0);
    code.bind(handler);
    if (after == After::Rethrow)
      code.emitRethrowHandler(handler);
    else if (after == After::ThrowAgain)
      code.emitThrow(kFirstProgramCodeOperand);
    code.emitI32Const(0, 7);
    code.emitRet(0);
    auto parent = test::buildFunction("parent", 6, 0, code);
    parent.code.insert(parent.code.begin(), static_cast<uint8_t>(Op::ISOLATE_SPAWN));
    if (after != After::Nothing) {
      parent.handlers = {{VmFunction::HandlerKind::Catch, parent.labelOffsets[handler.index] + 1u,
                          kFirstProgramCodeOperand, kFirstProgramRuntimeCode}};
      parent.tryRegions = {{parent.labelOffsets[start.index] + 1u, parent.labelOffsets[end.index] + 1u, 0, 1}};
    }
    const auto result = spawnAndJoin(childFn, false, &parent, codeCells);
    INFO(result.trapMsg);
    CHECK(result.trapped == (after != After::Return));
    CHECK(result.code == (after == After::Return ? TrapCode::None : TrapCode::ProgramCode));
    return result.joined;
  };
  CHECK(run(4, After::Nothing) == std::optional<uint32_t>{2});
  CHECK(run(4, After::Rethrow) == std::optional<uint32_t>{2});
  CHECK_FALSE(run(4, After::Return));
  CHECK_FALSE(run(4, After::ThrowAgain));
  CHECK_FALSE(run(1, After::Nothing));
  CHECK_FALSE(run(3, After::Nothing));
}

// spec: VM-GC-007(3)
TEST_CASE("a spawned isolate's collector roots a caught payload") {
  // The child throws Boom with a payload no register holds, catches it,
  // collects, and reads the payload's field; it returns its arguments when
  // the payload survived, and traps InvalidHandle when it did not.
  BytecodeBuilder child;
  const auto start = child.newLabel();
  const auto end = child.newLabel();
  const auto handler = child.newLabel();
  child.emitNewObj(5, 5);
  child.emitI32Const(3, 41);
  child.emitStField(5, 0, 3);
  child.emitMov(1, 5);
  child.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TrapSetPayload), 1);
  child.emitI32Const(5, 0);
  child.emitI32Const(1, 0);
  child.bind(start);
  child.emitThrow(kFirstProgramCodeOperand);
  child.bind(end);
  child.emitRet(0);
  child.bind(handler);
  // A spawned isolate collects at the default threshold.
  child.emitI32Const(3, 0);
  child.emitI32Const(4, kDefaultGcAllocThreshold);
  child.emitI32Const(5, 1);
  const auto loop = child.newLabel();
  child.bind(loop);
  child.emitStringConst(1, 0);
  child.emitI32Add(3, 3, 5);
  child.emitI32Lt(6, 3, 4);
  child.emitBrTrue(6, loop);
  child.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TrapPayload), 0);
  child.emitMov(6, 0);
  child.emitLdField(3, 6, 0);
  child.emitLdLocal(0, 1);
  child.emitRet(0);
  auto childFn = test::buildFunction("child", 7, 2, child, 2);
  childFn.localTypes = {VmValueType::Object, VmValueType::Array};
  childFn.regTypes = {VmValueType::Array, VmValueType::Handle, VmValueType::Handle, VmValueType::I32,
                      VmValueType::I32, VmValueType::I32, VmValueType::I32};
  childFn.handlers = {{VmFunction::HandlerKind::Catch, childFn.labelOffsets[handler.index],
                       kFirstProgramCodeOperand, kFirstProgramRuntimeCode}};
  childFn.tryRegions = {{childFn.labelOffsets[start.index], childFn.labelOffsets[end.index], 0, 1}};
  const auto result = spawnAndJoin(childFn, true);
  INFO(result.trapMsg);
  CHECK_FALSE(result.trapped);
}

} // namespace caldril::vm
