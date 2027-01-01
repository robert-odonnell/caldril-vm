#pragma once

#include "caldril/caldril_native.h"

#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace caldril::test {

// spec: CONTRACT-NATIVES-004(4), HOST-STEP-002(2)
inline bool nativeStringSliceBoundary(std::span<const uint8_t> module, bool overHeapLimit = false) {
  constexpr size_t bytes = 1024 * 1024;
  std::string text(bytes, 'x');
  if (overHeapLimit)
    text.back() = '\xc3';  // The earlier extent check must report the heap limit.
  struct Probe {
    const std::string& text;
    rill_value value = 123;
    int status = -1;
  } probe{text};
  const rill_native_method method{"IRequest.value", "s:", 0, [](void* userdata, rill_native_call call) {
    auto& seen = *static_cast<Probe*>(userdata);
    seen.status = rill_new_string(call, seen.text.data(), seen.text.size(), &seen.value);
    if (seen.status == 0)
      rill_native_return(call, seen.value);
    return 0;
  }, &probe};
  const rill_native_interface interface{"IRequest", 0, nullptr, nullptr, &method, 1};
  const rill_native_library library{sizeof(library), "test.string-result", 1, nullptr, 0,
                                    &interface, 1, nullptr, nullptr, nullptr};
  rill_machine* raw = nullptr;
  if (rill_machine_create(nullptr, &raw) != RILL_OK)
    return false;
  const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
  rill_budget budget{};
  budget.struct_size = sizeof(budget);
  budget.max_single_allocation_bytes = bytes + 31;
  if ((overHeapLimit && rill_machine_set_budget(raw, &budget) != RILL_OK) ||
      rill_machine_load_module(raw, module.data(), module.size()) != RILL_OK ||
      rill_native_register(raw, &library) != RILL_OK ||
      rill_machine_select_entry(raw, nullptr) != RILL_OK ||
      rill_machine_begin(raw) != RILL_OK)
    return false;

  rill_accounting before{}, after{};
  before.struct_size = after.struct_size = sizeof(before);
  rill_drive_result step{};
  step.struct_size = sizeof(step);
  rill_exit_record exit{};
  exit.struct_size = sizeof(exit);
  if (rill_machine_accounting(raw, &before) != RILL_OK ||
      rill_machine_step(raw, 1, &step) != RILL_OK ||
      rill_machine_accounting(raw, &after) != RILL_OK)
    return false;
  if (overHeapLimit) {
    char name[32];
    size_t length = 0;
    return step.state == RILL_DRIVE_EXITED && step.steps_used == 2 &&
        rill_machine_exit(raw, &exit) == RILL_OK &&
        exit.status == RILL_EXIT_TRAPPED &&
        rill_exit_trap_name(raw, name, sizeof(name), &length) == RILL_OK &&
        std::string_view(name, length) == "BudgetExhausted" &&
        probe.status != 0 && probe.value == 123 &&
        after.peak_heap_bytes == before.peak_heap_bytes &&
        after.peak_live_allocations == before.peak_live_allocations;
  }
  return step.state == RILL_DRIVE_RUNNABLE && step.steps_used == 65546 &&
      after.peak_heap_bytes - before.peak_heap_bytes == bytes + 32 &&
      after.peak_live_allocations - before.peak_live_allocations == 1 &&
      probe.status == 0 &&
      rill_machine_step(raw, 100, &step) == RILL_OK && step.state == RILL_DRIVE_EXITED &&
      rill_machine_exit(raw, &exit) == RILL_OK && exit.status == RILL_EXIT_RETURNED && exit.value == 0;
}

// spec: CONTRACT-NATIVES-004(4), VM-LAYOUT-003(1)
inline bool refusesInvalidNativeString(std::span<const uint8_t> module) {
  struct Probe {
    int status = 0;
    rill_value output = 123;
  } probe;
  const rill_native_method method{"IRequest.value", "s:", 0, [](void* userdata, rill_native_call call) {
    auto& state = *static_cast<Probe*>(userdata);
    constexpr char invalid[] = {'\xc3', '('};
    state.status = rill_new_string(call, invalid, sizeof(invalid), &state.output);
    if (state.status == 0)
      rill_native_return(call, state.output);
    // A host that overlooks the failure cannot publish a result.
    return 0;
  }, &probe};
  const rill_native_interface interface{"IRequest", 0, nullptr, nullptr, &method, 1};
  const rill_native_library library{sizeof(library), "test.string-result", 1, nullptr, 0,
                                    &interface, 1, nullptr, nullptr, nullptr};
  rill_machine* raw = nullptr;
  if (rill_machine_create(nullptr, &raw) != RILL_OK)
    return false;
  const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
  if (rill_machine_load_module(raw, module.data(), module.size()) != RILL_OK ||
      rill_native_register(raw, &library) != RILL_OK ||
      rill_machine_select_entry(raw, nullptr) != RILL_OK ||
      rill_machine_begin(raw) != RILL_OK)
    return false;

  rill_accounting before{}, after{};
  before.struct_size = after.struct_size = sizeof(before);
  rill_drive_result step{};
  step.struct_size = sizeof(step);
  rill_exit_record exit{};
  exit.struct_size = sizeof(exit);
  char message[128];
  size_t length = 0;
  return rill_machine_accounting(raw, &before) == RILL_OK &&
      rill_machine_step(raw, 1, &step) == RILL_OK && step.state == RILL_DRIVE_EXITED &&
      rill_machine_exit(raw, &exit) == RILL_OK &&
      exit.status == RILL_EXIT_TRAPPED && exit.trap_code == RILL_TRAP_NATIVE_FAILED &&
      rill_exit_message(raw, message, sizeof(message), &length) == RILL_OK &&
      std::string_view(message, length).ends_with("native string is not well-formed UTF-8") &&
      rill_machine_accounting(raw, &after) == RILL_OK &&
      after.peak_heap_bytes == before.peak_heap_bytes &&
      after.peak_live_allocations == before.peak_live_allocations &&
      probe.status != 0 && probe.output == 123;
}

}  // namespace caldril::test
