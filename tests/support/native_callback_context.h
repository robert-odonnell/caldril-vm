#pragma once

#include "host_abi/caldril_host_internal.h"
#include "runtime/vm/natives/natives.h"

#include <limits>
#include <memory>
#include <span>
#ifndef __EMSCRIPTEN__
#include <thread>
#endif

namespace caldril::test {

inline rill_native_library stringArrayLibrary(const rill_native_interface& interface) {
  return {sizeof(rill_native_library), "test.string-array", 1, nullptr, 0,
          &interface, 1, nullptr, nullptr, nullptr};
}

// spec: CONTRACT-HOST-006(1), CONTRACT-NATIVES-004(7)
inline bool verifyNativeCallbackContext(std::span<const uint8_t> module) {
  struct Probe {
    rill_machine* fresh = nullptr;
    rill_native_call outerCall = 0;
    rill_native_call freshCall = 0;
    unsigned outerCalls = 0;
    bool foreignThreadRefused = true;
    bool otherMachineRefused = false;
    bool freshSucceeded = false;
  } probe;
  const rill_native_method outerMethod{"IRequest.values", "S:", 0, [](void* userdata, rill_native_call call) {
    auto& state = *static_cast<Probe*>(userdata);
    ++state.outerCalls;
    state.outerCall = call;
    // CONTRACT-NATIVES-004(7). A nested drive hides the suspended fiber
    // and restores exactly the same invocation when it returns.
    int32_t fiber = 0;
    uint64_t frame = 0;
    const auto depth = rill_native_call_frame_count(call);
    if (!depth || rill_native_call_frame(call, depth - 1, &fiber, &frame) || !frame)
      return 1;
#ifndef __EMSCRIPTEN__
    std::thread worker([&] {
      state.foreignThreadRefused = rill_native_return_string_array(call, nullptr, 0, nullptr, 0) != 0;
    });
    worker.join();
#endif
    rill_drive_result step{};
    step.struct_size = sizeof(step);
    rill_exit_record exit{};
    exit.struct_size = sizeof(exit);
    state.freshSucceeded = rill_machine_step(state.fresh, 1000, &step) == RILL_OK &&
        step.state == RILL_DRIVE_EXITED && rill_machine_exit(state.fresh, &exit) == RILL_OK &&
        exit.status == RILL_EXIT_RETURNED && exit.value == 0;
    // The context from the nested drive is now stale; the outer one is active again.
    int32_t resumedFiber = 0;
    uint64_t resumedFrame = 0;
    if (rill_native_call_frame_count(call) != depth ||
        rill_native_call_frame(call, depth - 1, &resumedFiber, &resumedFrame) ||
        resumedFiber != fiber || resumedFrame != frame || rill_native_call_frame_count(state.freshCall))
      return 1;
    if (!state.freshCall || rill_native_return_string_array(state.freshCall, nullptr, 0, nullptr, 0) == 0)
      return 1;
    return rill_native_return_string_array(call, nullptr, 0, nullptr, 0);
  }, &probe};
  const rill_native_method freshMethod{"IRequest.values", "S:", 0, [](void* userdata, rill_native_call call) {
    auto& state = *static_cast<Probe*>(userdata);
    if (!state.freshCall) {
      state.freshCall = call;
      state.otherMachineRefused = rill_native_call_machine(call) == state.fresh &&
          rill_native_call_frame_count(state.outerCall) == 0 &&
          rill_native_return_string_array(state.outerCall, nullptr, 0, nullptr, 0) != 0;
    } else if (rill_native_return_string_array(state.freshCall, nullptr, 0, nullptr, 0) == 0) {
      return 1;
    }
    return rill_native_return_string_array(call, nullptr, 0, nullptr, 0);
  }, &probe};
  const rill_native_interface outerInterface{"IRequest", 0, nullptr, nullptr, &outerMethod, 1};
  const rill_native_interface freshInterface{"IRequest", 0, nullptr, nullptr, &freshMethod, 1};
  const auto outerLibrary = stringArrayLibrary(outerInterface);
  const auto freshLibrary = stringArrayLibrary(freshInterface);

  rill_machine* raw = nullptr;
  if (rill_machine_create(nullptr, &raw) != RILL_OK)
    return false;
  const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> outer(raw, rill_machine_destroy);
  auto& sequence = host::nativeCallSequence(*outer);
  const auto lastCounter = std::numeric_limits<uint32_t>::max();
  if (sequence.generation == 0 || sequence.counter != 0)
    return false;
  sequence.counter = lastCounter - 1;

  rill_program* builder = nullptr;
  if (rill_program_create(nullptr, &builder) != RILL_OK)
    return false;
  const std::unique_ptr<rill_program, decltype(&rill_program_release)> program(builder, rill_program_release);
  if (rill_program_load_module(builder, module.data(), module.size()) != RILL_OK ||
      rill_program_native_register(builder, &freshLibrary) != RILL_OK ||
      rill_program_prepare(builder, "twice") != RILL_OK ||
      rill_machine_create_from_program(builder, nullptr, &probe.fresh) != RILL_OK)
    return false;
  const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> fresh(probe.fresh, rill_machine_destroy);
  const auto& freshSequence = host::nativeCallSequence(*fresh);
  if (freshSequence.generation <= sequence.generation || freshSequence.counter != 0 ||
      rill_machine_begin(fresh.get()) != RILL_OK ||
      rill_machine_load_module(outer.get(), module.data(), module.size()) != RILL_OK ||
      rill_native_register(outer.get(), &outerLibrary) != RILL_OK ||
      rill_machine_select_entry(outer.get(), "twice") != RILL_OK ||
      rill_machine_begin(outer.get()) != RILL_OK)
    return false;

  rill_drive_result step{};
  step.struct_size = sizeof(step);
  if (rill_machine_step(outer.get(), 1, &step) != RILL_OK ||
      step.state != RILL_DRIVE_RUNNABLE || probe.outerCalls != 1 ||
      !probe.foreignThreadRefused || !probe.otherMachineRefused || !probe.freshSucceeded ||
      (probe.outerCall >> 32) != sequence.generation ||
      static_cast<uint32_t>(probe.outerCall) != lastCounter ||
      (probe.freshCall >> 32) != freshSequence.generation ||
      static_cast<uint32_t>(probe.freshCall) != 1 || freshSequence.counter != 2 ||
      rill_native_return_string_array(probe.outerCall, nullptr, 0, nullptr, 0) == 0)
    return false;

  rill_exit_record exit{};
  exit.struct_size = sizeof(exit);
  return rill_machine_step(outer.get(), 1000, &step) == RILL_OK &&
      step.state == RILL_DRIVE_EXITED && rill_machine_exit(outer.get(), &exit) == RILL_OK &&
      exit.status == RILL_EXIT_TRAPPED &&
      exit.trap_code == static_cast<uint32_t>(vm::TrapCode::BudgetExhausted) &&
      probe.outerCalls == 1 && sequence.counter == lastCounter;
}

}  // namespace caldril::test
