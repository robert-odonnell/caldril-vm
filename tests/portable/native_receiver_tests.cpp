#include <doctest.h>
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/natives/native_ancestry.h"
#include "runtime/vm/vm_interpreter.h"
#include <string>
#include "caldril/caldril_native.h"
#include "runtime/vm/memory/memory_manager.h"
#include "runtime/vm/natives/natives.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"
#include "support/frame_cells.h"
using namespace caldril::vm;

// spec: CONTRACT-NATIVES-004(10)
TEST_CASE("CALL_NATIVE refuses a returned reference that is not of the declared type") {
  // Null, another object, an unrelated interface, a derived interface, the interface, a dead handle, and a
  // native reference where a record, a string and an array are declared.
  enum Mode { Null, OtherObject, Unrelated, Derived, Own, Dead, AsRecord, AsString, AsArray };
  for (int mode = Null; mode <= AsArray; ++mode) {
    CAPTURE(mode);
    BytecodeBuilder code;
    code.emitI32Const(1, 0);
    auto fn = test::buildFunction("result", 2, 0, code);
    fn.code = {static_cast<uint8_t>(Op::CALL_NATIVE), 0, 0, 0, 0, static_cast<uint8_t>(Op::RET), 0, 0};
    std::vector<ModuleImage> images{test::buildModule({fn}, 0)};
    LoadedProgram program;
    REQUIRE(loadProgram(images, program, nullptr));
    auto natives = std::make_shared<NativeProgram>();
    natives->types.resize(2);
    natives->types[1].kind = mode == AsRecord ? NativeTypeKind::Record : mode == AsString ? NativeTypeKind::String
        : mode == AsArray ? NativeTypeKind::Array : NativeTypeKind::Native;
    natives->types[1].runtimeTypeId = 10;
    natives->interfaceBases[11] = {10};
    natives->byImport = {{{0}}};
    NativeBinding factory;
    factory.flags = kNativeStatic;
    factory.resultType = 1;
    natives->bindings = {factory};
    NativeImplementation implementation;
    implementation.userdata = &mode;
    implementation.fn = [](void* data, rill_native_call handle) {
      auto* call = resolveNativeCall(handle);
      const int asked = *static_cast<int*>(data);
      int32_t object = 0;
      if (asked != Null) {
        object = call->memory.allocObject(asked == OtherObject ? 123 : kHostObjectTypeId, HostObjectLayout::Slots);
        IMemoryManager::ObjectViewMut view;
        call->memory.tryGetObjectMut(static_cast<uint32_t>(object) >> 2, view);
        (*view.fields)[HostObjectLayout::InterfaceSlot] = asked == Unrelated ? 12 : asked == Derived ? 11 : 10;
      }
      rill_native_return(handle, static_cast<uint32_t>(asked == Dead ? object + 4 * 1000 : object));
      return 0;
    };
    VmHost host;
    auto directory = std::make_shared<NativeDirectory>();
    directory->implementations = {implementation};
    host.natives = directory;
    program.natives = natives;
    const auto result = exec(program, FuncRef{0, 0}, {}, host);
    const bool fits = mode == Null || mode == Derived || mode == Own;
    CHECK(result.trapped == !fits);
    if (!fits) CHECK(result.code == TrapCode::TypeMismatch);
  }
}

TEST_CASE("CALL_NATIVE refuses forged and unrelated receivers before host dispatch") {
  for (const int kind : {0, 1, 2, 3, 4, 5}) {
    BytecodeBuilder code;
    code.emitI32Const(1, kind == 0 ? 0 : 17);
    auto fn = test::buildFunction("receiver", 2, 0, code);
    // Factory supplies a heap cell; the second binding is an instance method.
    fn.code = {static_cast<uint8_t>(Op::CALL_NATIVE), 0, 0, 0, 0,
               static_cast<uint8_t>(Op::MOV), 1, 0, 0, 0,
               static_cast<uint8_t>(Op::CALL_NATIVE), 1, 0, 1, 0,
               static_cast<uint8_t>(Op::RET), 0, 0};
    auto module = test::buildModule({fn}, 0);
    std::vector<ModuleImage> images{module};
    LoadedProgram program;
    REQUIRE(loadProgram(images, program, nullptr));
    auto natives = std::make_shared<NativeProgram>();
    natives->types.resize(3);
    natives->types[1].kind = NativeTypeKind::Native;
    natives->types[1].runtimeTypeId = 10;
    natives->types[2].kind = NativeTypeKind::I32;
    natives->byImport = {{{0}, {1}}};
    int invoked = 0;
    NativeBinding factory;
    factory.flags = kNativeStatic;
    factory.resultType = 1;
    NativeImplementation factoryImplementation;
    factoryImplementation.userdata = const_cast<int*>(&kind);
    factoryImplementation.fn = [](void* data, rill_native_call handle) {
      auto* call = resolveNativeCall(handle);
      int mode = *static_cast<int*>(data);
      if (mode == 0) call->result = 0;
      else {
        auto object = call->memory.allocObject(mode == 1 ? 123 : kHostObjectTypeId, HostObjectLayout::Slots);
        IMemoryManager::ObjectViewMut view;
        call->memory.tryGetObjectMut(static_cast<uint32_t>(object) >> 2, view);
        (*view.fields)[HostObjectLayout::InterfaceSlot] = (mode == 2 || mode == 5) ? 11 : 10;
        (*view.fields)[HostObjectLayout::LibrarySlot] = mode == 3 ? 1 : 0;
        call->result = object;
      }
      call->returned = true;
      return 0;
    };
    NativeBinding method;
    method.arity = 1; method.parameterTypes = {1}; method.resultType = 2;
    NativeImplementation methodImplementation;
    methodImplementation.userdata = &invoked;
    methodImplementation.fn = [](void* data, rill_native_call handle) {
      auto* call = resolveNativeCall(handle);
      ++*static_cast<int*>(data); call->returned = true; call->result = 42; return 0;
    };
    if (kind == 5) natives->interfaceBases[11] = {10};
    method.index = 1;
    natives->bindings = {factory, method};
    VmHost host;
    auto implementation = std::make_shared<NativeDirectory>();
    implementation->implementations = {factoryImplementation, methodImplementation};
    host.natives = implementation;
    program.natives = natives;
    const auto result = exec(program, FuncRef{0, 0}, {}, host);
    if (kind >= 4) {
      CHECK_FALSE(result.trapped); CHECK(result.value == 42); CHECK(invoked == 1);
    } else {
      CHECK(result.trapped); CHECK(result.code == TrapCode::TypeMismatch); CHECK(invoked == 0);
    }
  }
}


TEST_CASE("native result allocation traps never escape the C ABI") {
  BytecodeBuilder unused;
  auto fn = test::buildFunction("native_result", 1, 0, unused);
  fn.code = {static_cast<uint8_t>(Op::CALL_NATIVE), 0, 0, 0, 0,
             static_cast<uint8_t>(Op::RET), 0, 0};
  auto module = test::buildModule({fn}, 0);
  std::vector<ModuleImage> images{module};
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));
  auto natives = std::make_shared<NativeProgram>();
  natives->types.resize(1);
  natives->types[0].kind = NativeTypeKind::Void;
  natives->byImport = {{{0}}};
  NativeBinding binding;
  binding.flags = kNativeStatic;
  binding.resultType = 0;
  NativeImplementation bindingImplementation;
  bindingImplementation.fn = [](void*, rill_native_call call) {
    char bytes[1024]{};
    rill_value output = 123;
    int status = 0;
    CHECK_NOTHROW(status = rill_new_string(call, bytes, sizeof(bytes), &output));
    CHECK(status != 0);
    CHECK(output == 123);
    // Even a host that ignores the ABI error must not swallow the VM trap.
    return 0;
  };
  natives->bindings = {binding};
  VmHost host;
  auto implementation = std::make_shared<NativeDirectory>();
  implementation->implementations = {bindingImplementation};
  host.natives = implementation;
  program.natives = natives;
  VmConfig config;
  config.rootBudget.maxSingleAllocationBytes = 1024;
  const auto result = exec(program, FuncRef{0,0}, config, host);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::BudgetExhausted);
  CHECK(result.trapMsg.find("single allocation byte budget exhausted") != std::string::npos);
}

TEST_CASE("native call count bounds cheap loops before callback dispatch") {
  BytecodeBuilder code;
  code.emitI32Const(2, 1000001);
  auto again = code.newLabel();
  code.bind(again);
  code.emitCallNative(0, 0);
  code.emitI32Lt(3, 0, 2);
  code.emitBrTrue(3, again);
  code.emitRet(0);
  auto fn = test::buildFunction("native_loop", 4, 0, code);
  auto module = test::buildModule({fn}, 0);
  std::vector<ModuleImage> images{module};
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));
  auto natives = std::make_shared<NativeProgram>();
  natives->types.resize(1);
  natives->types[0].kind = NativeTypeKind::I32;
  natives->byImport = {{{0}}};
  uint32_t calls = 0;
  NativeBinding binding;
  binding.flags = kNativeStatic;
  binding.resultType = 0;
  NativeImplementation bindingImplementation;
  bindingImplementation.userdata = &calls;
  bindingImplementation.fn = [](void* data, rill_native_call handle) {
    auto* call = resolveNativeCall(handle);
    call->result = ++*static_cast<uint32_t*>(data);
    call->returned = true;
    return 0;
  };
  natives->bindings = {binding};
  VmHost host;
  auto implementation = std::make_shared<NativeDirectory>();
  implementation->implementations = {bindingImplementation};
  host.natives = implementation;
  program.natives = natives;
  auto result = exec(program, FuncRef{0,0}, {}, host);
  CHECK(result.code == TrapCode::BudgetExhausted);
  CHECK(result.trapMsg.find("native call count budget exhausted") != std::string::npos);
  CHECK(calls == 1000000);
}


// rill_value_string promises its bytes stay valid for the call. Strings a
// native creates afterwards must not move them, including short strings whose
// bytes live inside the slot itself.
TEST_CASE("string bytes read by a native stay valid while it allocates more strings") {
  BytecodeBuilder unused;
  auto fn = test::buildFunction("native_strings", 1, 0, unused);
  fn.code = {static_cast<uint8_t>(Op::CALL_NATIVE), 0, 0, 0, 0,
             static_cast<uint8_t>(Op::RET), 0, 0};
  auto module = test::buildModule({fn}, 0);
  std::vector<ModuleImage> images{module};
  LoadedProgram program;
  REQUIRE(loadProgram(images, program, nullptr));
  auto natives = std::make_shared<NativeProgram>();
  natives->types.resize(1);
  natives->types[0].kind = NativeTypeKind::I32;
  natives->byImport = {{{0}}};
  NativeBinding binding;
  binding.flags = kNativeStatic;
  binding.resultType = 0;
  NativeImplementation bindingImplementation;
  bindingImplementation.fn = [](void*, rill_native_call call) {
    rill_value shortText = 0, longText = 0, filler = 0;
    const std::string longValue(200, 'q');
    if (rill_new_string(call, "abc", 3, &shortText) != 0 ||
        rill_new_string(call, longValue.data(), longValue.size(), &longText) != 0)
      return rill_native_fail(call, "setup");
    std::size_t shortLength = 0, longLength = 0;
    const char* shortBytes = rill_value_string(call, shortText, &shortLength);
    const char* longBytes = rill_value_string(call, longText, &longLength);
    if (!shortBytes || !longBytes)
      return rill_native_fail(call, "read");
    for (int i = 0; i < 4096; ++i)
      if (rill_new_string(call, "x", 1, &filler) != 0)
        return rill_native_fail(call, "filler");
    // Copy through memcpy so a sanitizer sees every byte read.
    const std::string shortSeen(shortBytes, shortLength);
    const std::string longSeen(longBytes, longLength);
    const bool intact = shortSeen == "abc" && longSeen == longValue;
    rill_native_return(call, intact ? 1 : 0);
    return 0;
  };
  natives->bindings = {binding};
  VmHost host;
  auto implementation = std::make_shared<NativeDirectory>();
  implementation->implementations = {bindingImplementation};
  host.natives = implementation;
  program.natives = natives;
  const auto result = exec(program, FuncRef{0, 0}, {}, host);
  INFO(result.trapMsg);
  REQUIRE_FALSE(result.trapped);
  CHECK(result.value == 1);
}

// VM-NATIVE-004(1), VM-CAP-003, CONTRACT-NATIVES-004(7)
TEST_CASE("a child checks presence and each import before charging a native call") {
  auto registrations = std::make_shared<NativeRegistrations>();
  registrations->libraries.resize(2);
  registrations->libraries[0].name = "other";
  auto& library = registrations->libraries[1];
  library.name = "test";
  auto natives = std::make_shared<NativeProgram>();
  natives->registrations = registrations;
  NativeBinding binding;
  binding.flags = kNativeStatic;
  binding.library = &library;
  binding.libraryIndex = 1;
  natives->bindings = {binding};
  natives->byImport = {{{0, 0}, {0, 0x80000001u}}};
  struct Probe {
    bool enumerate = false;
    rill_native_call last = 0;
    std::vector<std::pair<int32_t, uint64_t>> frames;
  } probe;
  auto directory = std::make_shared<NativeDirectory>();
  directory->implementations.push_back({[](void* data, rill_native_call call) {
    auto& observed = *static_cast<Probe*>(data);
    observed.last = call;
    if (observed.enumerate) {
      int32_t fiber = 0;
      uint64_t frame = 0;
      const auto count = rill_native_call_frame_count(call);
      for (std::size_t i = 0; i < count; ++i) {
        if (rill_native_call_frame(call, i, &fiber, &frame))
          return 1;
        observed.frames.emplace_back(fiber, frame);
      }
      if (!rill_native_call_frame(call, count, &fiber, &frame))
        return 1;
    }
    rill_native_return(call, 42);
    return 0;
  }, &probe, 1});
  VmHost host;
  host.natives = directory;
  NativeCallSequence sequence;
  sequence.generation = nextNativeMachineGeneration();
  host.nativeCalls = &sequence;
  auto dispatch = [&](IsolateId id, uint16_t import, bool allowed) {
    BytecodeBuilder code;
    code.emitCallNative(import, 0);
    code.emitRet(0);
    auto module = test::buildModule({test::buildFunction("dispatch", 1, 0, code)}, 0);
    LoadedProgram program;
    LoadedModule loaded;
    loaded.image = &module;
    program.modules.push_back(loaded);
    program.natives = natives;
    Isolate isolate(id);
    REQUIRE(isolate.bindAuthority({}, nullptr));
    GcMemoryManager memory{VmConfig{}};
    FiberTable fibers;
    fibers.push_back(std::make_unique<Fiber>());
    auto& fiber = *fibers.front();
    {
      Fiber parent;
      parent.id = 7;
      parent.nativeAncestors = {{3, 11}};
      parent.stack.resize(2);
      parent.stack[0].frameId = 8;
      parent.nextFrameId = 9;
      inheritNativeAncestry(fiber, parent);
    }
    test::resizeCells(fiber.stack.emplace_back().regs, 1);
    std::vector<CancelSlot> slots(1);
    ReadyQueue queue{0};
    metering::Meter meter;
    InterpreterContext context{program, module, module.functions[0], memory,
        [] { return RootSetView{}; }, host, isolate, nullptr, 100, nullptr, nullptr,
        fibers, slots, queue, true, &meter};
    metering::Meter::Scope scope(&meter);
    probe.last = 0;
    probe.frames.clear();
    const auto result = runFiber(fiber, context);
    INFO(result.trap.trapMsg);
    CHECK(memory.allocationBudget()->nativeCalls == (allowed ? 1 : 0));
    CHECK((probe.last != 0) == allowed);
    if (allowed) {
      CHECK(result.stop == FiberStop::Finished);
      CHECK(fiber.nextFrameId == 2);
      CHECK(rill_native_call_frame_count(probe.last) == 0);
      if (probe.enumerate) {
        const std::vector<std::pair<int32_t, uint64_t>> expected{{3, 11}, {7, 8}, {7, 9}, {0, 1}};
        CHECK(probe.frames == expected);
      }
    } else {
      CHECK(result.stop == FiberStop::Trapped);
      CHECK(result.trap.code == TrapCode::GrantMissing);
    }
    return meter.used();
  };
  dispatch(1, 0, true);  // Registration alone suffices for a rights-free root call.
  dispatch(2, 0, false);
  host.nativeGrants.bind({{"test", 0}}, registrations.get());
  const auto unobserved = dispatch(2, 0, true);
  CHECK(unobserved == 6);  // Two dispatches, three inherited frames and one live frame.
  probe.enumerate = true;
  CHECK(dispatch(2, 0, true) == unobserved);
  dispatch(2, 1, false);
  host.nativeGrants.bind({{"test", 0x80000001u}}, registrations.get());
  dispatch(2, 1, true);
  host.nativeGrants.bind({{"other", UINT32_MAX}}, registrations.get());
  dispatch(2, 0, false);
  library.isolateOpen = [](void*, uint32_t, void**) { return 0; };
  host.nativeGrants.bind({{"test", 0}}, registrations.get());
  dispatch(2, 0, false);
  dispatch(1, 0, false);
}
