// A host has one absent value: where a reference leaves the VM, null (4) and
// undefined (0) both read as 0. The type decides, because 4 is also a number.

#include <doctest.h>

#include <functional>
#include <string>
#include <vector>

#include "caldril/caldril_native.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/natives/native_ancestry.h"
#include "runtime/vm/natives/natives.h"
#include "runtime/vm/vm_interpreter.h"

namespace caldril::vm {
namespace {

// Runtime types, and the witnesses that describe them.
enum Type : uint32_t { kI32 = 1, kText, kRecord, kCapability, kNumbers, kTexts, kMap, kGeneric, kTypes };
enum Witness : uint32_t { wI32 = 1, wText, wNumber, wCapability, wRecord, wTexts, wMap, wWitnesses };

struct HostFixture {
  LoadedProgram program;
  NativeProgram natives;
  NativeBinding binding;
  GcMemoryManager memory{VmConfig{}};
  Fiber fiber;
  NativeAncestry ancestry{fiber};
  NativeCallSequence sequence;
  std::vector<VmCell> regs;

  HostFixture() {
    program.runtimeTypes.resize(kTypes);
    program.runtimeTypeKinds.resize(kTypes, RuntimeTypeKind::Unknown);
    program.typeIsRef.resize(kTypes);
    program.classLayouts.resize(kTypes);
    program.runtimeClasses.resize(kTypes);
    const auto define = [&](uint32_t type, RuntimeTypeKind kind, uint32_t element = 0) {
      program.runtimeTypes[type].kind = program.runtimeTypeKinds[type] = kind;
      program.runtimeTypes[type].elementTypeId = element;
      program.typeIsRef[type] = kind != RuntimeTypeKind::Value;
    };
    define(kI32, RuntimeTypeKind::Value);
    define(kText, RuntimeTypeKind::String);
    define(kRecord, RuntimeTypeKind::Class);
    define(kCapability, RuntimeTypeKind::Value);
    define(kNumbers, RuntimeTypeKind::Array, kI32);
    define(kTexts, RuntimeTypeKind::Array, kText);
    define(kMap, RuntimeTypeKind::Class);
    define(kGeneric, RuntimeTypeKind::Handle);
    program.i32TypeId = kI32;
    program.stringTypeId = kText;

    auto& layout = program.classLayouts[kMap];
    layout.isValid = true;
    layout.headerSlots = VmModule::kObjectHeaderSlots;
    auto& map = program.runtimeClasses[kMap];
    map.isValid = true;
    const auto field = [&](const char* name, uint32_t type) {
      RuntimeClassTemplateField added;
      added.name = name;
      added.typeId = type;
      added.slot = static_cast<uint32_t>(map.fields.size());
      map.fields.push_back(added);
      layout.fieldIsRef.push_back(program.typeIsRef[type]);
      layout.fieldCount = static_cast<uint16_t>(map.fields.size());
    };
    field("keyAt", kTexts);
    field("valueAt", kTexts);
    field("hashAt", kNumbers);
    field("liveAt", kNumbers);
    field("count", kI32);
    field("used", kI32);
    field("slots", kNumbers);

    natives.types.resize(wWitnesses);
    const auto witness = [&](uint32_t at, NativeTypeKind kind, uint32_t type, bool nullable,
                             std::vector<uint32_t> items = {}) {
      auto& info = natives.types[at];
      info.kind = kind;
      info.runtimeTypeId = type;
      info.nullable = nullable;
      info.items = std::move(items);
    };
    witness(wI32, NativeTypeKind::I32, kI32, false);
    witness(wText, NativeTypeKind::String, kText, true);
    witness(wNumber, NativeTypeKind::I32, kI32, true);
    witness(wCapability, NativeTypeKind::Other, kCapability, false);
    witness(wRecord, NativeTypeKind::Record, kRecord, false, {wText, wI32, wNumber, wCapability});
    natives.types[wRecord].fieldSlots = {0, 1, 2, 3};
    natives.types[wRecord].fieldWide = {0, 0, 0, 0};
    witness(wTexts, NativeTypeKind::Array, kTexts, false, {wText});
    witness(wMap, NativeTypeKind::Map, kMap, false, {wText, wText});
  }

  // Runs `body` as the callback of a native that takes `types`.
  void call(std::vector<uint32_t> types, std::vector<VmCell> arguments,
            std::function<void(rill_native_call, NativeCallState&)> body) {
    binding.arity = static_cast<uint16_t>(types.size());
    binding.parameterTypes = std::move(types);
    regs = std::move(arguments);
    regs.insert(regs.begin(), 0);
    NativeCallState state{program, natives, binding, memory, regs.data(), regs.size(),
                          nullptr, 1, 0, false, {}, ancestry};
    struct Bound {
      std::function<void(rill_native_call, NativeCallState&)>& body;
      NativeCallState& state;
    } bound{body, state};
    sequence.generation = nextNativeMachineGeneration();
    const NativeImplementation implementation{
        [](void* data, rill_native_call call) {
          auto& target = *static_cast<Bound*>(data);
          target.body(call, target.state);
          return 0;
        }, &bound, 0};
    CHECK(invokeNative(implementation, sequence, state) == 0);
  }
};

}  // namespace

// spec: CONTRACT-NATIVES-004(3)
TEST_CASE("a host reads null and undefined as 0 wherever a reference leaves the VM") {
  HostFixture f;
  const auto record = f.memory.allocObject(kRecord, 4);
  const auto texts = f.memory.allocString("present");
  const auto items = f.memory.allocArray(kText, true, ArrayStorage(std::vector<int32_t>{0, 4, texts}));
  const auto numbers = f.memory.allocArray(kI32, false, ArrayStorage(std::vector<int32_t>{0, 4}));
  // Generic storage is marked as references whatever its closed element type.
  const auto generic = f.memory.allocArray(kI32, true, ArrayStorage(std::vector<int32_t>{0, 4}));
  IMemoryManager::ObjectViewMut fields{};
  REQUIRE(f.memory.tryGetObjectMut(static_cast<uint32_t>(record) >> 2, fields));
  *fields.fields = {4, 4, 4, 4};

  f.call({wText, wText, wNumber, wI32, wCapability}, {0, 4, 4, 4, 4},
         [&](rill_native_call call, NativeCallState& state) {
    const rill_value expected[] = {0, 0, 0, 4, 4};
    for (size_t at = 0; at < std::size(expected); ++at)
      CHECK(rill_native_arg(call, at) == expected[at]);
    CHECK(rill_value_is_null(rill_native_arg(call, 1)) == 1);

    // The record holds 4 in every field; only the two that are references are absent.
    const rill_value read[] = {0, 4, 0, 4};
    for (size_t at = 0; at < std::size(read); ++at) {
      rill_value out = 99;
      REQUIRE(rill_value_field(call, static_cast<rill_value>(record), wRecord, at, &out) == 0);
      CHECK(out == read[at]);
    }
    const auto element = [&](int32_t array, size_t at) {
      rill_value out = 99;
      REQUIRE(rill_value_element(call, static_cast<rill_value>(array), at, &out) == 0);
      return out;
    };
    CHECK(element(items, 0) == 0);
    CHECK(element(items, 1) == 0);
    CHECK(element(items, 2) == static_cast<rill_value>(texts));
    CHECK(element(numbers, 1) == 4);
    CHECK(element(generic, 1) == 4);

    // A map past its first eight entries has been copied to larger arrays.
    const auto map = native_values::newMap(state, wMap);
    REQUIRE(map.has_value());
    for (int at = 0; at < 10; ++at)
      REQUIRE(native_values::mapAdd(state, *map, wMap,
          native_values::newString(state, "k" + std::to_string(at)), at % 2 ? kNullHandle : kUndefinedHandle));
    for (size_t at = 0; at < 10; ++at) {
      rill_value key = 0, value = 99;
      REQUIRE(rill_value_map_entry(call, static_cast<rill_value>(*map), wMap, at, &key, &value) == 0);
      CHECK(key != 0);
      CHECK(value == 0);
    }
    // The program still tells them apart: reading did not change what it holds.
    IMemoryManager::ObjectView held{};
    REQUIRE(f.memory.tryGetObject(static_cast<uint32_t>(cellI32(*map)) >> 2, held));
    IMemoryManager::ArrayView values{};
    const auto valueAt = (*held.fields)[f.program.classLayouts[kMap].headerSlots + 1u];
    REQUIRE(f.memory.tryGetArray(static_cast<uint32_t>(valueAt) >> 2, values));
    for (std::size_t at = 0; at < 10; ++at)
      CHECK(values.items->get(at) == (at % 2 ? kNullHandle : kUndefinedHandle));
  });
}

}  // namespace caldril::vm
