// Host ABI calls must not let a C++ exception reach the host's C frames.
//
// This executable replaces the global allocation functions so a test can
// inject failures on the current thread. It is native only and kept apart
// from the other suites so their allocations stay with the sanitizer's own
// operators.

#include <doctest.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <memory>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include "caldril/caldril_native.h"
#include "caldril/caldril_stdhost.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/memory/memory_manager.h"
#include "runtime/vm/natives/natives.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/native_callback_context.h"
#include "support/native_string_result.h"
#include "support/vm_test_helpers.h"

namespace {
thread_local bool failAllocations = false;
thread_local int allocationsUntilFault = -1;
thread_local bool allocationFaultInjected = false;
thread_local int consecutiveFaults = 1;

void* allocate(std::size_t size) {
  if (allocationsUntilFault >= 0 && allocationsUntilFault-- == 0) {
    allocationFaultInjected = true;
    if (--consecutiveFaults > 0)
      allocationsUntilFault = 0;
    throw std::bad_alloc();
  }
  if (failAllocations)
    throw std::bad_alloc();
  if (void* memory = std::malloc(size ? size : 1))
    return memory;
  throw std::bad_alloc();
}
} // namespace

void* operator new(std::size_t size) { return allocate(size); }
void* operator new[](std::size_t size) { return allocate(size); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

using namespace caldril::vm;

// spec: CONTRACT-HOST-015(7)
// Allocation failure in the serializer still lets the
// writer receive the cause link in a complete, borrowed JSON buffer.
TEST_CASE("a trap stream falls back when it cannot allocate a record") {
  struct Capture {
    std::array<char, 256> bytes{};
    size_t length = 0;
    size_t count = 0;
  } capture;
  VmExecResult result;
  result.trapped = true;
  result.code = TrapCode::AssertFail;
  result.joined = 3;
  result.trapMsg.assign(512, 'm');
  const TrapStream stream{[](void* userdata, const char* json, size_t len) {
    auto& received = *static_cast<Capture*>(userdata);
    ++received.count;
    if (len < received.bytes.size()) {
      std::copy_n(json, len + 1, received.bytes.data());
      received.length = len;
    }
  }, &capture};
  failAllocations = true;
  stream.report(nullptr, result, 2, 1);
  failAllocations = false;

  CHECK(capture.count == 1);
  CHECK(capture.length > 0);
  CHECK(capture.bytes[capture.length] == 0);
  CHECK(std::string_view(capture.bytes.data(), capture.length) ==
        R"({"type":"trap","isolate":2,"parent":1,"frames":[],"name":"","code":17,"message":"","joined":3,"truncated":true})");
  CHECK(result.code == TrapCode::AssertFail);
  CHECK(result.trapMsg.size() == 512);
}

// VM-GC-003(6), VM-GC-007, VM-VAL-003(4): a failed mark leaves entries
// and accounting intact even if the walk had already found dead keys.
TEST_CASE("weak table marks are discarded after collection allocation failures") {
  int faults = 0;
  for (int failAfter = 0; failAfter < 16; ++failAfter) {
    GcMemoryManager memory(VmConfig{});
    const auto table = memory.allocWeakTable();
    const auto key = memory.allocArray(1, false, ArrayStorage(4, 0));
    const auto value = memory.allocObject(1, 0);
    memory.setWeakEntry(table, key, value);
    const auto before = memory.allocationBudget()->used;
    RootSetView roots;
    roots.retainedReferences = {table};
    allocationsUntilFault = failAfter;
    bool failed = false;
    try {
      memory.collect(roots);
    } catch (const std::bad_alloc&) {
      failed = true;
    }
    allocationsUntilFault = -1;
    if (!failed)
      break;
    ++faults;
    REQUIRE(memory.weakEntries(table));
    // Sweep can also allocate after the completed mark and entry removal.
    if (memory.weakEntries(table)->empty())
      break;
    CHECK(memory.weakEntries(table)->at(key) == value);
    CHECK(memory.allocationBudget()->used == before);
    CHECK(memory.isLiveReference(key));
    roots.retainedReferences.push_back(key);
    memory.collect(roots);
    CHECK(memory.weakEntries(table)->at(key) == value);
    CHECK(memory.isLiveReference(value));
  }
  CHECK(faults >= 5);
}

namespace {
struct FailProbe {
  bool escaped = false;
  int status = 0;
};

auto stringArrayMachine(rill_native_fn callback, void* userdata, const char* entry = nullptr) {
  std::ifstream fixture(RILL_NATIVE_STRING_ARRAY_FIXTURE, std::ios::binary);
  const std::vector<uint8_t> module(std::istreambuf_iterator<char>(fixture), {});
  REQUIRE_FALSE(module.empty());
  rill_machine* raw = nullptr;
  REQUIRE(rill_machine_create(nullptr, &raw) == RILL_OK);
  std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
  REQUIRE(rill_machine_load_module(raw, module.data(), module.size()) == RILL_OK);
  const rill_native_method method{"IRequest.values", "S:", 0, callback, userdata};
  const rill_native_interface iface{"IRequest", 0, nullptr, nullptr, &method, 1};
  const rill_native_library library{sizeof(library), "test.string-array", 1, nullptr, 0,
                                    &iface, 1, nullptr, nullptr, nullptr};
  REQUIRE(rill_native_register(raw, &library) == RILL_OK);
  REQUIRE(rill_machine_select_entry(raw, entry) == RILL_OK);
  REQUIRE(rill_machine_begin(raw) == RILL_OK);
  return machine;
}
} // namespace

// spec: CONTRACT-HOST-006(1), CONTRACT-NATIVES-004(7), HOST-NATIVE-003(2)
TEST_CASE("native callback contexts expire and their counters saturate per machine") {
  std::ifstream fixture(RILL_NATIVE_STRING_ARRAY_FIXTURE, std::ios::binary);
  const std::vector<uint8_t> module(std::istreambuf_iterator<char>(fixture), {});
  REQUIRE_FALSE(module.empty());
  CHECK(rill_abi_version() == RILL_ABI_VERSION);
  CHECK(caldril::test::verifyNativeCallbackContext(module));
}

// spec: CONTRACT-NATIVES-004(4), VM-LAYOUT-003(1)
TEST_CASE("a native cannot return malformed UTF-8 as a single string") {
  std::ifstream fixture(RILL_NATIVE_STRING_FIXTURE, std::ios::binary);
  const std::vector<uint8_t> module(std::istreambuf_iterator<char>(fixture), {});
  REQUIRE_FALSE(module.empty());
  CHECK(caldril::test::refusesInvalidNativeString(module));
}

// spec: CONTRACT-NATIVES-004(4), HOST-STEP-002(2)
TEST_CASE("a native string copy fits the heap before it can overdraw the slice") {
  std::ifstream fixture(RILL_NATIVE_STRING_FIXTURE, std::ios::binary);
  const std::vector<uint8_t> module(std::istreambuf_iterator<char>(fixture), {});
  REQUIRE_FALSE(module.empty());
  CHECK(caldril::test::nativeStringSliceBoundary(module));
  CHECK(caldril::test::nativeStringSliceBoundary(module, true));
}

// spec: VM-GC-003(2), VM-GC-003(6)
TEST_CASE("allocation failure collecting after a threshold native return is a structured trap") {
  for (const int faults : {1, 2, 32}) {
    CAPTURE(faults);
    int builderStatus = -1;
    auto machine = stringArrayMachine([](void* userdata, rill_native_call call) {
      const std::array<size_t, kDefaultGcAllocThreshold> emptyStrings{};
      auto& status = *static_cast<int*>(userdata);
      status = rill_native_return_string_array(call, nullptr, 0, emptyStrings.data(), emptyStrings.size());
      // The successful return crossed the threshold. Fault the collection
      // and keep faulting any further allocations through the exit queries.
      if (status == 0)
        allocationsUntilFault = 0;
      return status;
    }, &builderStatus);

    rill_drive_result step{};
    step.struct_size = sizeof(step);
    rill_exit_record exit{};
    exit.struct_size = sizeof(exit);
    rill_accounting before{}, afterStep{}, afterExit{};
    before.struct_size = afterStep.struct_size = afterExit.struct_size = sizeof(before);
    REQUIRE(rill_machine_accounting(machine.get(), &before) == RILL_OK);
    char name[32]{}, message[128]{}, report[160]{};
    size_t length = 0;
    allocationFaultInjected = false;
    consecutiveFaults = faults;
    const auto status = rill_machine_step(machine.get(), 1, &step);
    const auto stepAccounting = rill_machine_accounting(machine.get(), &afterStep);
    const auto exitStatus = rill_machine_exit(machine.get(), &exit);
    const auto exitAccounting = rill_machine_accounting(machine.get(), &afterExit);
    const auto nameStatus = rill_exit_trap_name(machine.get(), name, sizeof(name), &length);
    const auto messageStatus = rill_exit_message(machine.get(), message, sizeof(message), &length);
    const auto reportStatus = rill_exit_report(machine.get(), report, sizeof(report), &length);
    machine.reset();
    allocationsUntilFault = -1;
    const auto remainingFaults = consecutiveFaults;
    consecutiveFaults = 1;

    CHECK(builderStatus == 0);
    CHECK(allocationFaultInjected);
    CHECK(remainingFaults == faults - 1);
    REQUIRE(status == RILL_OK);
    CHECK(step.state == RILL_DRIVE_EXITED);
    CHECK(step.steps_used == 19466);
    REQUIRE(exitStatus == RILL_OK);
    CHECK(exit.status == RILL_EXIT_TRAPPED);
    CHECK(exit.trap_code == static_cast<uint32_t>(TrapCode::BudgetExhausted));
    CHECK(exit.frame_count == 0);
    CHECK(nameStatus == RILL_OK);
    CHECK(std::string_view(name) == "BudgetExhausted");
    CHECK(messageStatus == RILL_OK);
    CHECK(std::string_view(message) == "allocation failed during native return collection");
    CHECK(reportStatus == RILL_OK);
    CHECK(std::string_view(report) == "trap BudgetExhausted: allocation failed during native return collection\nstack:\n");
    REQUIRE(stepAccounting == RILL_OK);
    REQUIRE(exitAccounting == RILL_OK);
    for (const auto& usage : {afterStep, afterExit}) {
      CHECK((usage.flags & RILL_ACCOUNTING_STEPS) != 0);
      CHECK(usage.steps == step.steps_used);
      CHECK(usage.native_calls == 1);
      CHECK(usage.peak_heap_bytes - before.peak_heap_bytes == 73760);
      CHECK(usage.peak_live_allocations - before.peak_live_allocations == 2049);
    }
  }
}

// spec: VM-NATIVE-005, VM-GC-003(6)
TEST_CASE("host objects are finalised when allocation is unavailable during destruction") {
  auto heap = std::make_unique<GcMemoryManager>(VmConfig{});
  std::array<uint64_t, 2> finalised{};
  size_t count = 0;
  heap->setHostObjectFinalizer([&](uint32_t, uint64_t id) {
    if (count < finalised.size())
      finalised[count++] = id;
  });
  for (const int32_t id : {7, 9}) {
    const auto handle = heap->allocObject(kHostObjectTypeId, HostObjectLayout::Slots);
    uint32_t index = 0;
    HandleError error{};
    REQUIRE(parseObjectHandle(handle, index, error));
    IMemoryManager::ObjectViewMut object{};
    REQUIRE(heap->tryGetObjectMut(index, object));
    (*object.fields)[HostObjectLayout::IdLowSlot] = id;
    heap->rememberHostObject(0, static_cast<uint64_t>(id), handle);
  }

  failAllocations = true;
  heap.reset();
  failAllocations = false;
  CHECK(count == 2);
  CHECK(finalised[0] == 7);
  CHECK(finalised[1] == 9);
}

// spec: CONTRACT-NATIVES-008(3), CONTRACT-NATIVES-008(4)
TEST_CASE("malformed native batches and staging faults trap without publishing a result") {
  struct Payload {
    const char* label;
    std::string_view bytes;
    std::span<const size_t> lengths;
    TrapCode trap;
    uint64_t units;
    int failAfter = -1;
  };
  const size_t split[] = {1, 1};
  const size_t shortTable[] = {1};
  const size_t valid[] = {0, 5, 32};
  constexpr std::string_view validBytes = "caf\xc3\xa9" "01234567890123456789012345678901";
  const Payload cases[] = {
      {"UTF-8 split across elements", "\xc3\xa9", split, TrapCode::InvalidString, 4},
      {"lengths sum below byte count", "ab", shortTable, TrapCode::InvalidArray, 4},
      {"staging fault 0", validBytes, valid, TrapCode::BudgetExhausted, 2, 0},
      {"staging fault 1", validBytes, valid, TrapCode::BudgetExhausted, 8, 1},
      {"staging fault 2", validBytes, valid, TrapCode::BudgetExhausted, 8, 2},
      {"staging fault 3", validBytes, valid, TrapCode::BudgetExhausted, 9, 3},
  };
  for (const auto& payload : cases) {
    CAPTURE(payload.label);
    struct Probe {
      const Payload& payload;
      int builderStatus = 0;
    } probe{payload};
    auto machine = stringArrayMachine([](void* userdata, rill_native_call call) {
      auto& seen = *static_cast<Probe*>(userdata);
      const auto& sent = seen.payload;
      allocationsUntilFault = sent.failAfter;
      consecutiveFaults = 2;
      seen.builderStatus = rill_native_return_string_array(
          call, sent.bytes.data(), sent.bytes.size(), sent.lengths.data(), sent.lengths.size());
      if (seen.builderStatus != 0)
        rill_native_fail(call, "the host could not build the complete native return value");
      return 0; // Callback success cannot suppress the builder's trap.
    }, &probe);

    rill_accounting before{}, after{};
    before.struct_size = sizeof(before);
    after.struct_size = sizeof(after);
    REQUIRE(rill_machine_accounting(machine.get(), &before) == RILL_OK);
    rill_drive_result step{};
    step.struct_size = sizeof(step);
    allocationFaultInjected = false;
    const auto status = rill_machine_step(machine.get(), 1, &step);
    allocationsUntilFault = -1;
    const auto remainingFaults = consecutiveFaults;
    consecutiveFaults = 1;
    REQUIRE(status == RILL_OK);
    CHECK(probe.builderStatus != 0);
    CHECK(allocationFaultInjected == (payload.failAfter >= 0));
    CHECK(remainingFaults == (payload.failAfter >= 0 ? 1 : 2));
    CHECK(step.state == RILL_DRIVE_EXITED);
    CHECK(step.steps_used == payload.units);

    rill_exit_record exit{};
    exit.struct_size = sizeof(exit);
    REQUIRE(rill_machine_exit(machine.get(), &exit) == RILL_OK);
    CHECK(exit.status == RILL_EXIT_TRAPPED);
    CHECK(exit.trap_code == static_cast<uint32_t>(payload.trap));
    REQUIRE(rill_machine_accounting(machine.get(), &after) == RILL_OK);
    CHECK(after.peak_heap_bytes == before.peak_heap_bytes);
    CHECK(after.peak_live_allocations == before.peak_live_allocations);
  }
}

// spec: CONTRACT-NATIVES-004(1), CONTRACT-NATIVES-008(4)
TEST_CASE("a callback exception preserves the builder trap under continued allocation failure") {
  static const std::runtime_error hostFailure(
      "the host threw after its builder failed and this text requires an allocation");
  for (const bool failInBuilder : {true, false}) {
    CAPTURE(failInBuilder);
    struct Probe {
      bool failInBuilder;
      int builderStatus = 0;
    } probe{failInBuilder};
    auto machine = stringArrayMachine([](void* userdata, rill_native_call call) -> int {
      auto& seen = *static_cast<Probe*>(userdata);
      const size_t length = 2;
      if (seen.failInBuilder)
        allocationsUntilFault = 0;
      seen.builderStatus = rill_native_return_string_array(
          call, seen.failInBuilder ? "ok" : "\xc3(", length, &length, 1);
      allocationsUntilFault = 0;
      throw hostFailure;
    }, &probe);

    rill_drive_result step{};
    step.struct_size = sizeof(step);
    rill_exit_record exit{};
    exit.struct_size = sizeof(exit);
    char message[128]{};
    size_t length = 0;
    consecutiveFaults = 32;
    const auto stepStatus = rill_machine_step(machine.get(), 1, &step);
    const auto exitStatus = rill_machine_exit(machine.get(), &exit);
    const auto messageStatus = rill_exit_message(machine.get(), message, sizeof(message), &length);
    allocationsUntilFault = -1;
    CHECK(consecutiveFaults == 31);
    consecutiveFaults = 1;

    CHECK(probe.builderStatus != 0);
    REQUIRE(stepStatus == RILL_OK);
    CHECK(step.state == RILL_DRIVE_EXITED);
    CHECK(step.steps_used == (failInBuilder ? 2 : 4));
    REQUIRE(exitStatus == RILL_OK);
    CHECK(exit.status == RILL_EXIT_TRAPPED);
    CHECK(exit.trap_code == static_cast<uint32_t>(
        failInBuilder ? TrapCode::BudgetExhausted : TrapCode::InvalidString));
    CHECK(exit.frame_count == 0);
    REQUIRE(messageStatus == RILL_OK);
    CHECK(std::string_view(message) == (failInBuilder
        ? "allocation failed while building a native result"
        : "allocation failed while reporting a native trap"));
  }
}

// spec: VM-NATIVE-001(1)
TEST_CASE("rill_native_fail contains allocation failure inside the C ABI") {
  BytecodeBuilder unused;
  auto fn = test::buildFunction("native_fail", 1, 0, unused);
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
  FailProbe probe;
  NativeBinding binding;
  binding.flags = kNativeStatic;
  binding.resultType = 0;
  NativeImplementation bindingImplementation;
  bindingImplementation.userdata = &probe;
  bindingImplementation.fn = [](void* data, rill_native_call call) {
    auto& seen = *static_cast<FailProbe*>(data);
    // Longer than any short-string buffer, so storing it must allocate.
    static const char message[] =
        "the host could not complete this request because its own storage was exhausted";
    failAllocations = true;
    try {
      seen.status = rill_native_fail(call, message);
    } catch (...) {
      seen.escaped = true;
      seen.status = 1;
    }
    return seen.status;
  };
  natives->bindings = {binding};
  VmHost host;
  auto implementation = std::make_shared<NativeDirectory>();
  implementation->implementations = {bindingImplementation};
  host.natives = implementation;
  program.natives = natives;
  const auto result = exec(program, FuncRef{0, 0}, {}, host);
  failAllocations = false;
  CHECK_FALSE(probe.escaped);
  CHECK(probe.status == 1);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::NativeFailed);
  CHECK(result.allocationFailure == "native failed");
}

// spec: VM-NATIVE-001(1)
TEST_CASE("rill_native_fail keeps the host's message when it can be stored") {
  BytecodeBuilder unused;
  auto fn = test::buildFunction("native_fail", 1, 0, unused);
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
    return rill_native_fail(call,
                            "a message long enough to need its own storage");
  };
  natives->bindings = {binding};
  VmHost host;
  auto implementation = std::make_shared<NativeDirectory>();
  implementation->implementations = {bindingImplementation};
  host.natives = implementation;
  program.natives = natives;
  const auto result = exec(program, FuncRef{0, 0}, {}, host);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::NativeFailed);
  CHECK(result.trapMsg.find("a message long enough to need its own storage") != std::string::npos);
}

// spec: CONTRACT-HOST-004(5)
TEST_CASE("console registration contains allocation failures and can be retried") {
  for (int ordinal = 0; ; ++ordinal) {
    rill_machine* raw = nullptr;
    REQUIRE(rill_machine_create(nullptr, &raw) == RILL_OK);
    std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
    rill_stdhost_console_options options{};
    options.struct_size = sizeof(options);
    options.write = [](void*, const char*, size_t) {};

    allocationFaultInjected = false;
    allocationsUntilFault = ordinal;
    int status;
    try {
      status = rill_stdhost_register_console(raw, &options);
    } catch (...) {
      allocationsUntilFault = -1;
      throw;
    }
    allocationsUntilFault = -1;
    if (!allocationFaultInjected) {
      CHECK(status == RILL_OK);
      break;
    }
    CHECK(status == RILL_E_INTERNAL);
    CHECK(rill_stdhost_console_take_input(raw) == RILL_E_STATE);
    REQUIRE(rill_stdhost_register_console(raw, &options) == RILL_OK);
    CHECK(rill_stdhost_console_take_input(raw) == RILL_OK);
  }
}
