// The call half of caldril/caldril_native.h: what a native reads its
// arguments and builds its result with. Registration, grants, bindings, type
// witnesses and the run's result live beside the machine in caldril_host.cpp.

#include "caldril/caldril_native.h"

#include <new>
#include "runtime/vm/memory/memory_manager.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/natives/natives.h"
#include "runtime/vm/natives/native_ancestry.h"
#include "runtime/vm/vm_exec.h"

using caldril::vm::NativeCallState;
using caldril::vm::VmCell;
namespace values = caldril::vm::native_values;

using caldril::vm::resolveNativeCall;

namespace {

int done(bool ok) { return ok ? 0 : 1; }

template <typename T>
int give(const std::optional<T>& value, rill_value* out) {
  if (!value || !out)
    return 1;
  *out = static_cast<rill_value>(*value);
  return 0;
}

template <typename Build>
int withBuilder(rill_native_call call, Build build) {
  auto* s = resolveNativeCall(call);
  if (!s || s->pendingTrap || s->allocationFailed)
    return 1;
  caldril::vm::metering::Meter::Scope scope(s->executionMeter);
  try {
    return build(*s);
  } catch (caldril::vm::TrapException& failure) {
    s->pendingTrap = std::move(failure);
  } catch (const std::bad_alloc&) {
    s->allocationFailed = true;
  } catch (...) {
  }
  return 1;
}

}  // namespace

extern "C" {

const rill_machine* rill_native_call_machine(rill_native_call call) {
  const auto* s = resolveNativeCall(call);
  return s ? static_cast<const rill_machine*>(s->machine) : nullptr;
}

uint32_t rill_native_call_isolate(rill_native_call call) {
  const auto* s = resolveNativeCall(call);
  return s ? s->isolate : 0;
}

void* rill_native_call_instance(rill_native_call call) {
  const auto* state = resolveNativeCall(call);
  if (!state || !state->host || !state->host->nativeInstances)
    return nullptr;
  const auto instance = state->host->nativeInstances->get(state->binding.libraryIndex);
  return instance ? instance->value : nullptr;
}

size_t rill_native_call_frame_count(rill_native_call call) {
  const auto* s = resolveNativeCall(call);
  return s ? s->invocationChain.size() : 0;
}

int rill_native_call_frame(rill_native_call call, size_t index,
                           int32_t* fiber, uint64_t* frame) {
  const auto* s = resolveNativeCall(call);
  if (!s || !fiber || !frame || index >= s->invocationChain.size()) return 1;
  const auto ancestor = s->invocationChain[index];
  *fiber = ancestor.first;
  *frame = ancestor.second;
  return 0;
}

size_t rill_native_call_binding(rill_native_call call) {
  const auto* s = resolveNativeCall(call);
  return s ? s->binding.index : 0;
}

size_t rill_native_arg_count(rill_native_call call) {
  const auto* s = resolveNativeCall(call);
  return s ? s->binding.arity : 0;
}

rill_value rill_native_arg(rill_native_call call, size_t index) {
  const auto* s = resolveNativeCall(call);
  if (!s)
    return 0;
  const auto reg = index + 1;
  if (index >= s->binding.arity || reg >= s->regCount)
    return 0;
  const auto& types = s->binding.parameterTypes;
  return static_cast<rill_value>(values::valueForHost(*s, index < types.size() ? types[index] : 0, s->regs[reg]));
}

rill_type rill_native_arg_type(rill_native_call call, size_t index) {
  const auto* s = resolveNativeCall(call);
  if (!s)
    return 0;
  const auto& types = s->binding.parameterTypes;
  return index < types.size() ? types[index] : 0;
}

rill_type rill_native_result_type(rill_native_call call) {
  const auto* s = resolveNativeCall(call);
  return s ? s->binding.resultType : 0;
}

void rill_native_return(rill_native_call call, rill_value value) {
  withBuilder(call, [&](NativeCallState& s) {
    if (s.binding.returnsStringArray)
      return 1;
    const auto cell = static_cast<VmCell>(value);
    values::validateStringResult(s, cell);
    s.result = cell;
    s.returned = true;
    return 0;
  });
}

// spec: CONTRACT-NATIVES-008(2), CONTRACT-NATIVES-008(4)
// spec: VM-NATIVE-003(4)
int rill_native_return_string_array(rill_native_call call, const char* bytes, size_t byte_count,
                                    const size_t* lengths, size_t count) {
  auto* s = resolveNativeCall(call);
  if (!s)
    return 1;
  if (s->pendingTrap || s->allocationFailed)
    return 1;
  if (s->returned || !s->binding.returnsStringArray ||
      (!bytes && byte_count) || (!lengths && count))
    return rill_native_fail(call, "invalid native string array return");
  caldril::vm::metering::Meter::Scope scope(s->executionMeter);
  try {
    s->result = static_cast<uint32_t>(s->memory.allocStringArray(
        s->program.stringTypeId, {bytes ? bytes : "", byte_count}, {lengths, count}));
    s->returned = true;
    return 0;
  } catch (caldril::vm::TrapException& failure) {
    s->pendingTrap = std::move(failure);
  } catch (const std::bad_alloc&) {
    s->allocationFailed = true;
  } catch (...) {
    return rill_native_fail(call, "native string array allocation failed");
  }
  return 1;
}

int rill_native_fail(rill_native_call call, const char* message) {
  auto* s = resolveNativeCall(call);
  if (!s || s->pendingTrap || s->allocationFailed)
    return 1;
  try {
    s->failure = message ? message : "failed";
    s->failureMessageAllocationFailed = false;
  } catch (...) {
    s->failureMessageAllocationFailed = true;
  }
  return 1;
}

int rill_value_is_null(rill_value value) { return values::isNull(static_cast<VmCell>(value)) ? 1 : 0; }

int rill_value_unbox(rill_native_call call, rill_value value, rill_value* out) {
  const auto* s = resolveNativeCall(call);
  VmCell cell = 0;
  if (!s || !out || !values::unbox(*s, static_cast<VmCell>(value), cell))
    return 1;
  *out = static_cast<rill_value>(cell);
  return 0;
}

const char* rill_value_string(rill_native_call call, rill_value value, size_t* length) {
  const auto* s = resolveNativeCall(call);
  std::string_view text;
  if (!s || !values::string(*s, static_cast<VmCell>(value), text))
    return nullptr;
  if (length)
    *length = text.size();
  // A view into the heap, stable for the call: no collection runs during a
  // native call, and string slots never move when the native allocates more
  // (the string heap is a deque).
  return text.data();
}

int rill_value_length(rill_native_call call, rill_value array, size_t* out) {
  const auto* s = resolveNativeCall(call);
  return done(s && out && values::arrayLength(*s, static_cast<VmCell>(array), *out));
}

int rill_value_element(rill_native_call call, rill_value array, size_t index, rill_value* out) {
  const auto* s = resolveNativeCall(call);
  VmCell cell = 0;
  if (!s || !out || !values::arrayElement(*s, static_cast<VmCell>(array), index, cell))
    return 1;
  *out = static_cast<rill_value>(cell);
  return 0;
}

int rill_value_field(rill_native_call call, rill_value value, rill_type type, size_t field,
                     rill_value* out) {
  const auto* s = resolveNativeCall(call);
  VmCell cell = 0;
  if (!s || !out || !values::field(*s, static_cast<VmCell>(value), type, field, cell))
    return 1;
  *out = static_cast<rill_value>(cell);
  return 0;
}

int rill_value_member(rill_native_call call, rill_value value, rill_type union_type, size_t* member) {
  const auto* s = resolveNativeCall(call);
  if (!s || !member)
    return 1;
  const auto found = values::unionMember(*s, static_cast<VmCell>(value), union_type);
  if (!found)
    return 1;
  *member = *found;
  return 0;
}

rill_type rill_value_type(rill_native_call call, rill_value value) {
  const auto* s = resolveNativeCall(call);
  return s ? values::exactType(*s, static_cast<VmCell>(value)) : 0;
}

int rill_value_host_id(rill_native_call call, rill_value value, uint64_t* out) {
  const auto* s = resolveNativeCall(call);
  return done(s && out && values::hostId(*s, static_cast<VmCell>(value), *out));
}

int rill_value_map_length(rill_native_call call, rill_value map, rill_type map_type, size_t* out) {
  const auto* s = resolveNativeCall(call);
  return done(s && out && values::mapLength(*s, static_cast<VmCell>(map), map_type, *out));
}

int rill_value_map_entry(rill_native_call call, rill_value map, rill_type map_type, size_t index,
                         rill_value* key, rill_value* value) {
  const auto* s = resolveNativeCall(call);
  VmCell k = 0;
  VmCell v = 0;
  if (!s || !key || !value || !values::mapEntry(*s, static_cast<VmCell>(map), map_type, index, k, v))
    return 1;
  *key = static_cast<rill_value>(k);
  *value = static_cast<rill_value>(v);
  return 0;
}

int rill_new_map(rill_native_call call, rill_type map_type, rill_value* out) {
  return withBuilder(call, [&](NativeCallState& s) { return give(values::newMap(s, map_type), out); });
}

int rill_map_add(rill_native_call call, rill_value map, rill_type map_type, rill_value key, rill_value value) {
  return withBuilder(call, [&](NativeCallState& s) {
    return done(values::mapAdd(s, static_cast<VmCell>(map), map_type,
                               static_cast<VmCell>(key), static_cast<VmCell>(value)));
  });
}

// spec: CONTRACT-NATIVES-004(4), VM-LAYOUT-003(1)
int rill_new_string(rill_native_call call, const char* text, size_t length, rill_value* out) {
  return withBuilder(call, [&](NativeCallState& s) {
    if (!out || (!text && length))
      return 1;
    *out = static_cast<rill_value>(values::newString(s, std::string_view(text ? text : "", length)));
    return 0;
  });
}

int rill_new_array(rill_native_call call, rill_type array_type, size_t length, rill_value* out) {
  return withBuilder(call, [&](NativeCallState& s) { return give(values::newArray(s, array_type, length), out); });
}

int rill_array_set(rill_native_call call, rill_value array, size_t index, rill_value value) {
  return withBuilder(call, [&](NativeCallState& s) {
    return done(values::arraySet(s, static_cast<VmCell>(array), index, static_cast<VmCell>(value)));
  });
}

int rill_new_record(rill_native_call call, rill_type type, rill_value* out) {
  return withBuilder(call, [&](NativeCallState& s) { return give(values::newRecord(s, type), out); });
}

int rill_record_set(rill_native_call call, rill_value record, rill_type type, size_t field,
                    rill_value value) {
  return withBuilder(call, [&](NativeCallState& s) {
    return done(values::fieldSet(s, static_cast<VmCell>(record), type, field, static_cast<VmCell>(value)));
  });
}

int rill_box(rill_native_call call, rill_type scalar_type, rill_value payload, rill_value* out) {
  return withBuilder(call, [&](NativeCallState& s) {
    return give(values::box(s, scalar_type, static_cast<VmCell>(payload)), out);
  });
}

// spec: VM-NATIVE-005(2)
int rill_new_host_in_library(rill_native_call call, rill_type type, uint32_t library, uint64_t id, rill_value* out) {
  return withBuilder(call, [&](NativeCallState& s) { return give(values::newHost(s, type, id, library), out); });
}

int rill_new_host(rill_native_call call, rill_type native_type, uint64_t host_id, rill_value* out) {
  return withBuilder(call, [&](NativeCallState& s) { return give(values::newHost(s, native_type, host_id), out); });
}

}  // extern "C"
