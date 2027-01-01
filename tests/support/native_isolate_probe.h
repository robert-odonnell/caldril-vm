#pragma once

#include "caldril/caldril_native.h"

typedef struct isolate_probe_slot {
  uint32_t id;
  unsigned opens;
  unsigned calls;
  unsigned finalizes;
  unsigned closes;
  unsigned invalid;
} isolate_probe_slot;

typedef struct isolate_probe_state {
  isolate_probe_slot slots[4];
  uint32_t refuse;
} isolate_probe_state;

// A test native that records each calling isolate, for the tests of VM-NATIVE-004(1) and (2).
static int probe_isolate(void* userdata, rill_native_call call) {
  (void)userdata;
  const uint32_t id = rill_native_call_isolate(call);
  isolate_probe_slot* slot = (isolate_probe_slot*)rill_native_call_instance(call);
  if (id == 0 || (slot && slot->id != id))
    return rill_native_fail(call, "wrong calling isolate instance");
  if (slot)
    ++slot->calls;
  rill_native_return(call, id);
  return 0;
}

static int make_isolate_object(void* userdata, rill_native_call call) {
  (void)userdata;
  isolate_probe_slot* slot = (isolate_probe_slot*)rill_native_call_instance(call);
  rill_value object = 0;
  if (!slot || slot->id != rill_native_call_isolate(call) ||
      rill_new_host(call, rill_native_result_type(call), 7, &object) != 0)
    return rill_native_fail(call, "could not create an object for this instance");
  rill_native_return(call, object);
  return 0;
}

static int open_isolate(void* userdata, uint32_t id, void** instance) {
  isolate_probe_state* state = (isolate_probe_state*)userdata;
  if (id >= 4 || id == state->refuse)
    return 1;
  isolate_probe_slot* slot = &state->slots[id];
  slot->id = id;
  ++slot->opens;
  *instance = slot;
  return 0;
}

static void close_isolate(void* userdata, uint32_t id, void* instance) {
  isolate_probe_state* state = (isolate_probe_state*)userdata;
  isolate_probe_slot* slot = &state->slots[id];
  if (instance != slot || slot->finalizes != (id == 1 ? 0u : 1u))
    ++slot->invalid;
  ++slot->closes;
}

static void finalize_isolate(void* userdata, void* instance, uint64_t host_id) {
  (void)userdata;
  isolate_probe_slot* slot = (isolate_probe_slot*)instance;
  if (slot) {
    if (host_id != 7 || slot->closes != 0)
      ++slot->invalid;
    ++slot->finalizes;
  }
}

static int isolate_probe_finished(const isolate_probe_state* state) {
  for (uint32_t id = 1; id < 4; ++id) {
    const isolate_probe_slot* slot = &state->slots[id];
    const unsigned opened = (id == 1 || !state->refuse) ? 1u : 0u;
    const unsigned called = id == 1 ? 0u : opened;
    if (slot->opens != opened || slot->calls != called || slot->finalizes != called ||
        slot->closes != opened || slot->invalid != 0)
      return 0;
  }
  return 1;
}

static rill_native_library isolate_probe_library(isolate_probe_state* state) {
  static const char* const rights[] = {"read", "write"};
  static const rill_native_method methods[] = {{"IProbe.Caller", "i:", 1, probe_isolate, NULL}};
  static const rill_native_method open_methods[] = {{"IOpenProbe.Caller", "i:", 0, probe_isolate, NULL}};
  static const rill_native_interface interfaces[] = {
      {"IProbe", 1, make_isolate_object, NULL, methods, 1},
      {"IOpenProbe", 0, NULL, NULL, open_methods, 1},
  };
  const rill_native_library library = {
      state ? sizeof(rill_native_library) : offsetof(rill_native_library, isolate_open),
      "test.isolates", 1, rights, 2, interfaces, 2, NULL, NULL, state,
      state ? open_isolate : NULL, state ? close_isolate : NULL, state ? finalize_isolate : NULL,
  };
  return library;
}
