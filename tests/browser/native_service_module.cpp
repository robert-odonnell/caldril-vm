// A browser module that carries a host service of its own, as a consumer's
// would (caldril/caldril_browser_host.h): the browser host plus an
// echo service written in C++, which the machine reaches through the Host ABI
// without anything crossing to JavaScript.
//
// native-service-wasm.test.mjs registers it through the verbs below and runs
// native-service.caldril against it.

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <new>
#include <string>
#include <vector>

#include <emscripten/emscripten.h>

#include "caldril/caldril_browser_host.h"
#include "caldril/caldril_native.h"
#include "../support/native_callback_context.h"
#include "../support/native_isolate_probe.h"
#include "../support/native_string_result.h"

namespace {

int remainingAllocationFaults = 0;

} // namespace

void* operator new(std::size_t size) {
  if (remainingAllocationFaults > 0) {
    --remainingAllocationFaults;
    throw std::bad_alloc();
  }
  if (auto* memory = std::malloc(size ? size : 1))
    return memory;
  throw std::bad_alloc();
}

void* operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }

namespace {

constexpr uint32_t kEchoContract = 4242;
constexpr uint32_t kEchoVersion = 1;

// What the test reads back: how often the host released the service and how
// many requests reached it, per registration.
struct Echo {
  uint32_t requests = 0;
};
uint32_t releases = 0;
uint32_t requests = 0;

// Answers op 1 with the request twice over, synchronously, inside on_request:
// the ABI lets a host complete a request before on_request returns.
void onRequest(void* userdata, rill_request* request, const rill_request_info* info) {
  auto* echo = static_cast<Echo*>(userdata);
  ++echo->requests;
  ++requests;
  if (info->op != 1) {
    rill_request_complete(request, RILL_COMPLETE_ERROR, 7, nullptr, 0);
    return;
  }
  std::vector<uint8_t> answer(info->bytes, info->bytes + info->len);
  answer.insert(answer.end(), info->bytes, info->bytes + info->len);
  rill_request_complete(request, RILL_COMPLETE_RESPONSE, 0, answer.data(), answer.size());
}

void onRelease(void* userdata) {
  delete static_cast<Echo*>(userdata);
  ++releases;
}

struct HostStrings {
  std::string bytes = "caf\xc3\xa9" "01234567890123456789012345678901";
  std::array<size_t, 3> lengths{0, 5, 32};
};

// spec: CONTRACT-NATIVES-008(2)
int returnStrings(void* userdata, rill_native_call call) {
  auto& host = *static_cast<HostStrings*>(userdata);
  const auto status = rill_native_return_string_array(
      call, host.bytes.data(), host.bytes.size(), host.lengths.data(), host.lengths.size());
  // The source proof must still see the original bytes after the loan ends.
  std::fill(host.bytes.begin(), host.bytes.end(), 'x');
  std::fill(host.lengths.begin(), host.lengths.end(), 0);
  return status;
}

} // namespace

extern "C" {

static isolate_probe_state isolateProbeState{};

EMSCRIPTEN_KEEPALIVE
int rill_test_add_isolate_probe(int mode) {
  isolateProbeState = {};
  if (mode == 2)
    isolateProbeState.refuse = 2;
  const auto library = isolate_probe_library(mode ? &isolateProbeState : nullptr);
  return rill_browser_add_native_library(&library, 1);
}

EMSCRIPTEN_KEEPALIVE
int rill_test_isolate_probe_finished() {
  return isolate_probe_finished(&isolateProbeState);
}

// Registers the echo service as `kind` with `granted` rights on the root.
// `broken` selects a malformed registration: 1 no vtable, 2 no on_request,
// 3 no operations. Returns what rill_browser_add_native_service returned.
EMSCRIPTEN_KEEPALIVE
int rill_test_add_echo(uint32_t kind, uint32_t granted, uint32_t broken) {
  static const rill_service_operation operations[] = {
      {1, RILL_RIGHT_INVOKE},
      {2, RILL_RIGHT_READ},
  };
  rill_service_contract contract{};
  contract.struct_size = sizeof(contract);
  contract.contract_id = kEchoContract;
  contract.version = kEchoVersion;
  contract.rights_domain = RILL_RIGHT_INVOKE | RILL_RIGHT_READ | RILL_RIGHT_DELEGATE;
  contract.operation_count = broken == 3 ? 0 : 2;
  contract.operations = operations;

  rill_service_vtable vtable{};
  vtable.struct_size = sizeof(vtable);
  vtable.on_request = broken == 2 ? nullptr : onRequest;
  vtable.release = onRelease;

  auto* echo = new Echo();
  const int result = rill_browser_add_native_service(
      static_cast<uint8_t>(kind), &contract, broken == 1 ? nullptr : &vtable, echo, granted);
  if (result != 0)
    delete echo;
  return result;
}

EMSCRIPTEN_KEEPALIVE
uint32_t rill_test_releases() { return releases; }

EMSCRIPTEN_KEEPALIVE
uint32_t rill_test_requests() { return requests; }

// spec: VM-GC-003(6)
EMSCRIPTEN_KEEPALIVE
int rill_test_add_collection_fault_library() {
  static const rill_native_method method{"IRequest.values", "S:", 0,
      [](void*, rill_native_call call) {
        const std::array<size_t, 2048> emptyStrings{};
        const auto status = rill_native_return_string_array(
            call, nullptr, 0, emptyStrings.data(), emptyStrings.size());
        if (status == 0)
          remainingAllocationFaults = 32;
        return status;
      }, nullptr};
  static const rill_native_interface iface{"IRequest", 0, nullptr, nullptr, &method, 1};
  static const rill_native_library library{sizeof(library), "test.string-array", 1, nullptr, 0,
                                           &iface, 1, nullptr, nullptr, nullptr};
  return rill_browser_add_native_library(&library, 0);
}

EMSCRIPTEN_KEEPALIVE
int rill_test_end_allocation_faults() {
  const auto remaining = remainingAllocationFaults;
  remainingAllocationFaults = 0;
  return remaining;
}

EMSCRIPTEN_KEEPALIVE
int rill_test_callback_context(const uint8_t* module, size_t length, rill_native_call probe) {
  return probe == (rill_native_call{1} << 32) &&
      caldril::test::verifyNativeCallbackContext({module, length});
}

EMSCRIPTEN_KEEPALIVE
int rill_test_invalid_native_string(const uint8_t* module, size_t length) {
  return caldril::test::refusesInvalidNativeString({module, length});
}

EMSCRIPTEN_KEEPALIVE
int rill_test_native_string_boundary(const uint8_t* module, size_t length) {
  return caldril::test::nativeStringSliceBoundary({module, length});
}

// spec: HOST-STEP-005(2)
EMSCRIPTEN_KEEPALIVE
bool rill_test_share_selector_requires_counted_drive(const uint8_t* module, size_t length) {
  rill_machine* raw = nullptr;
  if (rill_machine_create(nullptr, &raw) != RILL_OK) return false;
  const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
  const rill_context_vtable contexts{sizeof(contexts), nullptr, nullptr};
  const auto defer = [](void*, uint32_t, uint64_t*) -> uint32_t { return RILL_CONTEXT_DEFERRED; };
  rill_exit_record exit{};
  exit.struct_size = sizeof(exit);
  return rill_machine_load_module(raw, module, length) == RILL_OK &&
      rill_machine_select_entry(raw, nullptr) == RILL_OK &&
      rill_machine_set_contexts_with_step_shares(raw, &contexts, defer, nullptr) == RILL_OK &&
      rill_machine_run(raw, &exit) == RILL_E_STATE &&
      rill_machine_begin(raw) == RILL_E_STATE &&
      rill_debug_begin(raw) == RILL_E_STATE &&
      rill_machine_begin_with_step_limit(raw, 1000) == RILL_OK;
}

// Drive the same compiled source and one-unit slice as the native metering
// proof. Return the charge of that slice after checking the guest result.
EMSCRIPTEN_KEEPALIVE
uint32_t rill_test_string_array_boundary(const uint8_t* module, size_t length) {
  HostStrings host;
  const rill_native_method method{"IRequest.values", "S:", 0, returnStrings, &host};
  const rill_native_interface iface{"IRequest", 0, nullptr, nullptr, &method, 1};
  const rill_native_library library{sizeof(library), "test.string-array", 1, nullptr, 0,
                                    &iface, 1, nullptr, nullptr, nullptr};
  rill_machine* raw = nullptr;
  if (rill_machine_create(nullptr, &raw) != RILL_OK) return 0;
  const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
  if (rill_machine_load_module(raw, module, length) != RILL_OK ||
      rill_native_register(raw, &library) != RILL_OK ||
      rill_machine_select_entry(raw, nullptr) != RILL_OK ||
      rill_machine_begin(raw) != RILL_OK) return 0;
  rill_drive_result step{};
  step.struct_size = sizeof(step);
  if (rill_machine_step(raw, 1, &step) != RILL_OK || step.state != RILL_DRIVE_RUNNABLE) return 0;
  const auto charge = static_cast<uint32_t>(step.steps_used);
  if (rill_machine_step(raw, 1000, &step) != RILL_OK || step.state != RILL_DRIVE_EXITED) return 0;
  rill_exit_record result{};
  result.struct_size = sizeof(result);
  if (rill_machine_exit(raw, &result) != RILL_OK || result.status != RILL_EXIT_RETURNED ||
      result.value != 42) return 0;
  return charge;
}

} // extern "C"

int main() { return 0; }
