#include <doctest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <ostream>
#include <vector>
#include "runtime/vm/byte_arrays.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/memory/root_set.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_traps.h"

namespace caldril::vm {

// spec: VM-GC-006(4), INTRINSIC-008(5)
TEST_CASE("weak references keep a target for the turn and release it at the next task") {
  GcMemoryManager memory(VmConfig{});
  const auto target = memory.allocArray(1, false, ArrayStorage(4, 1));
  const auto reference = memory.allocWeakReference(target);
  const auto charged = memory.allocationBudget()->used;
  RootSetView roots;
  roots.retainedReferences = {reference};
  memory.collect(roots);
  REQUIRE(memory.dereferenceWeak(reference) == target);
  CHECK(memory.allocationBudget()->used == charged);
  CHECK_FALSE(memory.weakEntries(reference));
  CHECK_THROWS_AS(memory.dereferenceWeak(memory.allocWeakTable()), TrapException);
  memory.finishTurn();
  REQUIRE(memory.dereferenceWeak(reference) == target);
  memory.collect(roots);
  CHECK(memory.isLiveReference(target));
  memory.finishTurn();
  memory.collect(roots);
  CHECK_FALSE(memory.isLiveReference(target));
  const auto reused = memory.allocArray(1, false, ArrayStorage(4, 1));
  CHECK(reused != target);
  CHECK(memory.dereferenceWeak(reference) == 0);
  memory.collect({});
  CHECK_THROWS_AS(memory.dereferenceWeak(reference), TrapException);
}

// VM-GC-004, VM-GC-006, VM-GC-007, VM-VAL-003(4).
// spec: VM-GC-006(3), VM-VAL-003(4)
TEST_CASE("weak tables release their entry charge and reused slots are new keys") {
  GcMemoryManager memory(VmConfig{});
  const auto table = memory.allocWeakTable();
  const auto emptyBudget = memory.allocationBudget()->used;
  const auto key = memory.allocArray(1, false, ArrayStorage(4, 1));
  const auto value = memory.allocObject(1, 0);
  memory.setWeakEntry(table, key, value);
  RootSetView roots;
  roots.retainedReferences = {table, key};
  memory.collect(roots);
  CHECK(memory.isLiveReference(value));
  REQUIRE(memory.weakEntries(table)->contains(key));

  roots.retainedReferences = {table};
  memory.collect(roots);
  CHECK(memory.allocationBudget()->used == emptyBudget);
  CHECK_FALSE(memory.isLiveReference(key));
  CHECK_FALSE(memory.isLiveReference(value));
  CHECK(memory.weakEntries(table)->empty());
  const auto reused = memory.allocArray(1, false, ArrayStorage(4, 1));
  CHECK(refSlotIndex(static_cast<uint32_t>(reused) >> 2) ==
        refSlotIndex(static_cast<uint32_t>(key) >> 2));
  CHECK(reused != key);
  CHECK_FALSE(memory.weakEntries(table)->contains(reused));
}

// VM-GC-006: neither a self-referring value nor an unmarked table may
// enable an entry. The unmarked table has a key with its own strong root.
// spec: VM-GC-006(3)
TEST_CASE("weak table cycles and unreachable tables collect") {
  LoadedProgram program{};
  program.classLayouts.resize(2);
  auto& layout = program.classLayouts[1];
  layout.isValid = true;
  layout.fieldCount = 1;
  layout.fieldIsRef = {1};
  GcMemoryManager memory(VmConfig{});
  const auto table = memory.allocWeakTable();
  const auto droppedTable = memory.allocWeakTable();
  const auto key = memory.allocObject(1, layout.totalSlots());
  const auto liveKey = memory.allocArray(1, false, ArrayStorage(4, 0));
  const auto owner = memory.allocObject(1, layout.totalSlots());
  const auto unreachable = memory.allocObject(1, 0);
  IMemoryManager::ObjectViewMut fields{};
  REQUIRE(memory.tryGetObjectMut(static_cast<uint32_t>(owner) >> 2, fields));
  (*fields.fields)[layout.payloadSlot(0)] = key;
  memory.setWeakEntry(table, key, owner);
  memory.setWeakEntry(droppedTable, liveKey, unreachable);
  RootSetView roots;
  roots.program = &program;
  roots.retainedReferences = {table, liveKey};
  memory.collect(roots);
  CHECK(memory.weakEntries(table)->empty());
  CHECK(memory.weakEntries(droppedTable) == nullptr);
  CHECK_FALSE(memory.isLiveReference(owner));
  CHECK_FALSE(memory.isLiveReference(key));
  CHECK_FALSE(memory.isLiveReference(unreachable));
}

// VM-GC-006: a value can discover a new table as well as a key.
// spec: VM-GC-006(3)
TEST_CASE("weak table chains reach a fixed point within and across tables") {
  GcMemoryManager memory(VmConfig{});
  const auto first = memory.allocWeakTable();
  const auto second = memory.allocWeakTable();
  std::vector<int32_t> keys;
  for (int i = 0; i < 1024; ++i)
    keys.push_back(memory.allocArray(1, false, ArrayStorage(4, 0)));
  const auto root = memory.allocArray(1, false, ArrayStorage(4, 0));
  const auto value = memory.allocArray(1, true, ArrayStorage(std::vector{second, keys.back()}));
  memory.setWeakEntry(first, root, value);
  for (std::size_t i = keys.size() - 1; i > 0; --i)
    memory.setWeakEntry(i % 3 == 0 ? first : second, keys[i], keys[i - 1]);
  RootSetView roots;
  roots.retainedReferences = {first, root};
  memory.collect(roots);
  CHECK(memory.isLiveReference(keys.front()));
  CHECK(memory.isLiveReference(second));
  roots.retainedReferences = {first};
  memory.collect(roots);
  CHECK(memory.weakEntries(first)->empty());
  CHECK(memory.weakEntries(second) == nullptr);
  CHECK_FALSE(memory.isLiveReference(keys.front()));
}

// spec: VM-VAL-002(2), VM-VAL-006(2)
TEST_CASE("only the four GC reference value kinds are traced") {
  for (const auto kind : {VmValueType::String, VmValueType::Array,
                          VmValueType::Handle, VmValueType::Object})
    CHECK(isRefValueType(kind));
  for (const auto kind : {VmValueType::I32, VmValueType::Bool,
                          VmValueType::TypeId,
                          VmValueType::Cap,
                          VmValueType::U8, VmValueType::F32,
                          VmValueType::I64, VmValueType::F64})
    CHECK_FALSE(isRefValueType(kind));
}

// spec: VM-VAL-003(3)
TEST_CASE("heap allocation returns handles already encoded for the allocated kind") {
  GcMemoryManager memory(VmConfig{});
  uint32_t index = 0;
  HandleError error{};
  const auto string = memory.allocString("value");
  const auto array = memory.allocArray(1, false, ArrayStorage(std::vector<int32_t>{42}));
  const auto object = memory.allocObject(1, 1);
  CHECK(string > 0);
  CHECK(array > 0);
  CHECK(object > 0);
  REQUIRE(parseStringHandle(string, index, error));
  CHECK(index != 0u);
  REQUIRE(parseArrayHandle(array, index, error));
  CHECK(index != 0u);
  REQUIRE(parseObjectHandle(object, index, error));
  CHECK(index != 0u);
}

// spec: VM-LAYOUT-003(2), VM-LAYOUT-001(1)
TEST_CASE("byte arrays are packed array<u8> and reject other element types") {
  LoadedProgram program{};
  program.i32TypeId = 3;
  program.u8TypeId = 7;
  VmConfig config;
  GcMemoryManager mm(config);
  const std::vector<uint8_t> source{0, 200, 255};
  const auto handle = allocByteArray(mm, program, source);
  uint32_t index = 0;
  HandleError error{};
  REQUIRE(parseArrayHandle(handle, index, error));
  IMemoryManager::ArrayView bytes{};
  REQUIRE(mm.tryGetArray(index, bytes));
  CHECK(bytes.elemTypeId == 7);
  CHECK(bytes.items->width() == 1);
  std::vector<uint8_t> read;
  CHECK(readByteArray(bytes, program, read));
  CHECK(read == source);

  // An array<i32> is not a byte array, even when every element fits.
  const ArrayStorage integers(std::vector<int32_t>{1, 2});
  CHECK_FALSE(readByteArray({3, false, &integers}, program, read));
  CHECK_FALSE(readByteArray({7, true, bytes.items}, program, read));
}

// spec: VM-LAYOUT-001(1), VM-LAYOUT-001(2), VM-VAL-003(1), VM-VAL-003(2), VM-GC-001(2), VM-GC-001(3)
TEST_CASE("handle decoding rejects null, negative, mistagged and index-zero values") {
  uint32_t index = 0;
  HandleError error{};

  SUBCASE("a well-formed handle decodes through its own tag") {
    REQUIRE(parseStringHandle(encodeRef(RefTag::Str, 3), index, error));
    CHECK(index == 3u);
    REQUIRE(parseArrayHandle(encodeRef(RefTag::Arr, 5), index, error));
    CHECK(index == 5u);
    REQUIRE(parseObjectHandle(encodeRef(RefTag::Obj, 7), index, error));
    CHECK(index == 7u);
  }

  SUBCASE("zero is NullDeref for all three kinds, not each kind's own trap") {
    CHECK_FALSE(parseStringHandle(0, index, error));
    CHECK(error.code == TrapCode::NullDeref);
    CHECK_FALSE(parseArrayHandle(0, index, error));
    CHECK(error.code == TrapCode::NullDeref);
    CHECK_FALSE(parseObjectHandle(0, index, error));
    CHECK(error.code == TrapCode::NullDeref);
  }

  SUBCASE("a negative value is rejected although its low bits carry the tag") {
    // Each of these has the expected tag in its low two bits and a nonzero
    // index above them, so nothing but the sign can reject it.
    struct NegativeCase {
      int32_t value;
      RefTag tag;
      TrapCode expected;
    };
    const NegativeCase cases[] = {
        {static_cast<int32_t>(0xFFFFFFFEu), RefTag::Str, TrapCode::InvalidString},
        {static_cast<int32_t>(0xFFFFFFFFu), RefTag::Arr, TrapCode::InvalidArray},
        {static_cast<int32_t>(0xFFFFFFFDu), RefTag::Obj, TrapCode::InvalidHandle},
    };
    for (const auto& value : cases) {
      const auto bits = static_cast<uint32_t>(value.value);
      REQUIRE(value.value < 0);
      REQUIRE((bits & static_cast<uint32_t>(kRefTagMask)) ==
              static_cast<uint32_t>(value.tag));
      REQUIRE((bits >> 2u) != 0u);
    }
    CHECK_FALSE(parseStringHandle(cases[0].value, index, error));
    CHECK(error.code == cases[0].expected);
    CHECK_FALSE(parseArrayHandle(cases[1].value, index, error));
    CHECK(error.code == cases[1].expected);
    CHECK_FALSE(parseObjectHandle(cases[2].value, index, error));
    CHECK(error.code == cases[2].expected);
  }

  SUBCASE("a handle read against the wrong heap's tag is rejected") {
    CHECK_FALSE(parseArrayHandle(encodeRef(RefTag::Str, 3), index, error));
    CHECK(error.code == TrapCode::InvalidArray);
    CHECK_FALSE(parseObjectHandle(encodeRef(RefTag::Arr, 3), index, error));
    CHECK(error.code == TrapCode::InvalidHandle);
    CHECK_FALSE(parseStringHandle(encodeRef(RefTag::Obj, 3), index, error));
    CHECK(error.code == TrapCode::InvalidString);
  }

  SUBCASE("a correctly tagged handle naming index 0 is rejected, not null") {
    // Positive, and tagged for the heap it is read against: only the reserved
    // index rejects it, and it is not NullDeref because the value is not 0.
    const auto sentinel = encodeRef(RefTag::Str, 0);
    REQUIRE(sentinel != 0);
    REQUIRE(sentinel > 0);
    CHECK_FALSE(parseStringHandle(sentinel, index, error));
    CHECK(error.code == TrapCode::InvalidString);
  }
}

// spec: VM-LAYOUT-002(1), VM-LAYOUT-002(2), VM-LAYOUT-002(3), VM-GC-001(1), VM-GC-001(3)
TEST_CASE("each heap reserves slot 0 and reuses freed slots most-recent-first") {
  VmConfig config;
  GcMemoryManager mm(config);
  uint32_t index = 0;
  HandleError error{};

  SUBCASE("slot 0 is a permanent sentinel that no allocation names") {
    std::string_view text;
    IMemoryManager::ArrayView items{};
    IMemoryManager::ObjectView object{};
    CHECK_FALSE(mm.tryGetString(0, text));
    CHECK_FALSE(mm.tryGetArray(0, items));
    CHECK_FALSE(mm.tryGetObject(0, object));

    // Each heap is indexed on its own, so the first allocation of every kind
    // is index 1 -- the slot after that heap's own sentinel.
    REQUIRE(parseStringHandle(mm.allocString("first"), index, error));
    CHECK(index == 1u);
    REQUIRE(parseArrayHandle(
        mm.allocArray(3, false, ArrayStorage(4, 2)), index, error));
    CHECK(index == 1u);
    REQUIRE(parseObjectHandle(mm.allocObject(1, 0), index, error));
    CHECK(index == 1u);
  }

  SUBCASE("a swept slot comes back before the heap grows, most recent first") {
    std::vector<uint32_t> allocated;
    for (int i = 0; i < 3; ++i) {
      REQUIRE(parseStringHandle(mm.allocString("temp"), index, error));
      allocated.push_back(index);
    }
    CHECK(allocated == std::vector<uint32_t>{1, 2, 3});

    LoadedProgram program;
    RootSetView roots;
    roots.program = &program;
    mm.collect(roots);
    REQUIRE(mm.stats().liveStrings == 0);

    std::vector<uint32_t> reused;
    for (int i = 0; i < 4; ++i) {
      REQUIRE(parseStringHandle(mm.allocString("again"), index, error));
      reused.push_back(refSlotIndex(index));
    }
    // The free list is popped from its back, so the slot freed last is handed
    // out first; the heap vector grows only once the list is empty.
    CHECK(reused == std::vector<uint32_t>{3, 2, 1, 4});
  }
}

// spec: VM-GC-004(1), VM-GC-007(2), VM-GC-001(1), VM-LAYOUT-002(1)
TEST_CASE("P11 gc reclaims unreachable slots") {
  ModuleImage module;
  module.classLayouts.resize(2);
  module.classLayouts[1].isValid = true;
  module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
  module.classLayouts[1].fieldCount = 0;

  VmConfig config;
  GcMemoryManager mm(config);
  for (int i = 0; i < 200; ++i) {
    mm.allocString("temp");
    mm.allocArray(1, false, ArrayStorage(4, 4));
    mm.allocObject(1, module.classLayouts[1].headerSlots +
                          module.classLayouts[1].fieldCount);
  }

  auto before = mm.stats();
  CHECK(before.liveStrings > 0);
  CHECK(before.liveArrays > 0);
  CHECK(before.liveObjects > 0);

  LoadedProgram program;
  program.classLayouts = module.classLayouts;
  program.typeIsRef = module.typeIsRef;
  RootSetView roots;
  roots.program = &program;
  mm.collect(roots);

  auto after = mm.stats();
  CHECK(after.liveStrings == 0);
  CHECK(after.liveArrays == 0);
  CHECK(after.liveObjects == 0);
}

// spec: VM-CONF-009, VM-GC-004(1)
TEST_CASE("P11 gc collects cycles without roots") {
  ModuleImage module;
  module.classLayouts.resize(2);
  module.classLayouts[1].isValid = true;
  module.classLayouts[1].headerSlots = VmModule::kObjectHeaderSlots;
  module.classLayouts[1].fieldCount = 1;
  module.classLayouts[1].fieldIsRef = {1};

  VmConfig config;
  GcMemoryManager mm(config);
  const auto totalSlots = static_cast<uint16_t>(
      module.classLayouts[1].headerSlots + module.classLayouts[1].fieldCount);
  const auto h1 = mm.allocObject(1, totalSlots);
  const auto h2 = mm.allocObject(1, totalSlots);

  uint32_t i1 = 0;
  uint32_t i2 = 0;
  HandleError err{};
  CHECK(parseObjectHandle(h1, i1, err));
  CHECK(parseObjectHandle(h2, i2, err));

  IMemoryManager::ObjectViewMut obj1;
  IMemoryManager::ObjectViewMut obj2;
  CHECK(mm.tryGetObjectMut(i1, obj1));
  CHECK(mm.tryGetObjectMut(i2, obj2));
  REQUIRE(obj1.fields);
  REQUIRE(obj2.fields);
  const auto base = module.classLayouts[1].headerSlots;
  (*obj1.fields)[base] = h2;
  (*obj2.fields)[base] = h1;

  LoadedProgram program;
  program.classLayouts = module.classLayouts;
  program.typeIsRef = module.typeIsRef;
  RootSetView roots;
  roots.program = &program;
  mm.collect(roots);

  auto after = mm.stats();
  CHECK(after.liveObjects == 0);
}

// spec: VM-GC-004(2), VM-GC-005(1), VM-VAL-001(4), VM-GC-010(1)
TEST_CASE("identical cell bits are traced only when the declared slot kind is a reference") {
  for (const auto kind : {VmValueType::String, VmValueType::Handle,
                          VmValueType::I32, VmValueType::Cap, VmValueType::TypeId}) {
    GcMemoryManager memory(VmConfig{});
    const auto handle = memory.allocString("stable");
    std::vector<VmCell> regs{handle};
    VmFunction fn;
    fn.regTypes = {kind};
    RootSetView roots;
    const std::vector<VmCell> locals;
    roots.frames.push_back({&fn, regs, locals});
    memory.collect(roots);
    uint32_t index = 0;
    HandleError error{};
    REQUIRE(parseStringHandle(handle, index, error));
    std::string_view value;
    const bool expected = kind == VmValueType::String || kind == VmValueType::Handle;
    CHECK(memory.tryGetString(index, value) == expected);
    CHECK(regs[0] == handle);
    if (expected) CHECK(value == "stable");
  }
}

// spec: VM-GC-006(1), VM-LAYOUT-003(4)
TEST_CASE("array element reference metadata controls tracing of identical payloads") {
  for (const bool references : {false, true}) {
    GcMemoryManager memory(VmConfig{});
    const auto value = memory.allocString("element");
    std::vector<VmCell> regs{memory.allocArray(1, references, ArrayStorage(std::vector<int32_t>{value}))};
    VmFunction fn;
    fn.regTypes = {VmValueType::Array};
    RootSetView roots;
    const std::vector<VmCell> locals;
    roots.frames.push_back({&fn, regs, locals});
    memory.collect(roots);
    CHECK(memory.stats().liveArrays == 1);
    CHECK(memory.stats().liveStrings == (references ? 1 : 0));
  }
}

namespace {

// Whether a collection keeps the string that `slot` of one rooted object holds.
bool keepsFieldString(const LoadedProgram& program, uint32_t typeId, uint16_t slots, std::size_t slot,
                      std::size_t flagsSlot = 0, int32_t flags = 0) {
  GcMemoryManager memory(VmConfig{});
  const auto text = memory.allocString("field");
  const auto object = memory.allocObject(typeId, slots);
  IMemoryManager::ObjectViewMut view;
  REQUIRE(memory.tryGetObjectMut(static_cast<uint32_t>(object) >> 2, view));
  (*view.fields)[slot] = text;
  if (flags != 0)
    (*view.fields)[flagsSlot] = flags;
  RootSetView roots;
  roots.program = &program;
  roots.retainedReferences = {object};
  memory.collect(roots);
  CHECK(memory.isLiveReference(object));
  return memory.isLiveReference(text);
}

} // namespace

// spec: VM-LAYOUT-007(2), VM-GC-006(2)
TEST_CASE("a box is never traced, an interface box traces its target and a result its flagged payload") {
  LoadedProgram program;
  program.ifaceBoxLayout.fieldIsRef = {1, 0};
  const auto& box = program.boxLayout;
  CHECK_FALSE(keepsFieldString(program, kBoxTypeId, box.totalSlots(), box.payloadSlot(BoxLayout::PayloadSlot)));
  const auto& iface = program.ifaceBoxLayout;
  CHECK(keepsFieldString(program, kIfaceBoxTypeId, iface.totalSlots(),
                         iface.payloadSlot(IfaceBoxLayout::TargetObjSlot)));
  CHECK_FALSE(keepsFieldString(program, kIfaceBoxTypeId, iface.totalSlots(),
                               iface.payloadSlot(IfaceBoxLayout::ItableIndexSlot)));
  // The instance's own flags decide, not its type.
  const auto& result = program.resultLayout;
  for (const int32_t flags : {ResultLayout::OkMask, ResultLayout::OkMask | ResultLayout::PayloadRefMask,
                              ResultLayout::PayloadRefMask}) {
    INFO(flags);
    CHECK(keepsFieldString(program, kResultTypeId, result.totalSlots(),
                           result.payloadSlot(ResultLayout::PayloadSlot),
                           result.payloadSlot(ResultLayout::FlagsSlot), flags) ==
          ((flags & ResultLayout::PayloadRefMask) != 0));
  }
}

// spec: VM-GC-006(2)
TEST_CASE("an object's own layout says which of its fields are traced") {
  LoadedProgram program;
  program.classLayouts.resize(3);
  auto& layout = program.classLayouts[1];
  layout.isValid = true;
  layout.fieldCount = 2;
  layout.fieldIsRef = {0, 1};
  program.valueLayouts.resize(3);
  program.valueLayouts[2].isValid = true;
  program.valueLayouts[2].referenceOffsets = {sizeof(int32_t)};
  for (const uint32_t type : {1u, 2u}) {
    INFO(type);
    CHECK_FALSE(keepsFieldString(program, type, 2, 0));
    CHECK(keepsFieldString(program, type, 2, 1));
  }
  // A type with no layout, in range or not, adds no roots.
  for (const uint32_t type : {0u, 9u}) {
    INFO(type);
    CHECK_FALSE(keepsFieldString(program, type, 2, 1));
  }
}

// spec: VM-LAYOUT-001(3), VM-VAL-003(3), VM-GC-002(2), VM-GC-007(1), VM-GC-008(2)
TEST_CASE("stale heap generations reject reuse and cannot root replacements") {
  GcMemoryManager memory(VmConfig{});
  std::vector<VmCell> locals{
      memory.allocString("old"),
      memory.allocArray(1, false, ArrayStorage(4, 1)),
      memory.allocObject(1, 1)};
  VmFunction fn;
  fn.localTypes = {VmValueType::String, VmValueType::Array, VmValueType::Object};
  const std::vector<VmCell> regs;
  RootSetView roots;
  roots.frames.push_back({&fn, regs, locals});
  memory.collect(RootSetView{});
  const int32_t replacements[] = {memory.allocString("new"),
      memory.allocArray(1, false, ArrayStorage(4, 1)), memory.allocObject(1, 1)};
  for (unsigned i = 0; i < 3; ++i) {
    const auto old = cellI32(locals[i]);
    CHECK(old != replacements[i]);
    CHECK(refSlotIndex(static_cast<uint32_t>(old) >> 2) ==
          refSlotIndex(static_cast<uint32_t>(replacements[i]) >> 2));
    CHECK_FALSE(memory.isLiveReference(old));
    CHECK(memory.isLiveReference(replacements[i]));
  }
  std::string_view text;
  IMemoryManager::ArrayView array;
  IMemoryManager::ArrayViewMut arrayMut;
  IMemoryManager::ObjectView object;
  IMemoryManager::ObjectViewMut objectMut;
  CHECK_FALSE(memory.tryGetString(static_cast<uint32_t>(locals[0]) >> 2, text));
  CHECK_FALSE(memory.tryGetArray(static_cast<uint32_t>(locals[1]) >> 2, array));
  CHECK_FALSE(memory.tryGetArrayMut(static_cast<uint32_t>(locals[1]) >> 2, arrayMut));
  CHECK_FALSE(memory.appendArray(static_cast<uint32_t>(locals[1]) >> 2, ArrayStorage(4, 1)));
  CHECK_FALSE(memory.truncateArray(static_cast<uint32_t>(locals[1]) >> 2, 0));
  CHECK_FALSE(memory.tryGetObject(static_cast<uint32_t>(locals[2]) >> 2, object));
  CHECK_FALSE(memory.tryGetObjectMut(static_cast<uint32_t>(locals[2]) >> 2, objectMut));
  REQUIRE(memory.tryGetString(static_cast<uint32_t>(replacements[0]) >> 2, text));
  CHECK(text == "new");
  // Only the stale typed locals remain: none may retain the replacements.
  memory.collect(roots);
  CHECK(memory.stats().liveStrings == 0);
  CHECK(memory.stats().liveArrays == 0);
  CHECK(memory.stats().liveObjects == 0);
}

// spec: VM-VAL-003(4), VM-LAYOUT-002(3)
TEST_CASE("heap generation exhaustion retires every kind without wrapping") {
  GcMemoryManager memory(VmConfig{});
  std::vector<int32_t> stale;
  for (uint16_t generation = 0; generation <= kRefMaximumGeneration; ++generation) {
    const int32_t handles[] = {memory.allocString("value"),
        memory.allocArray(1, false, ArrayStorage(4, 1)), memory.allocObject(1, 1)};
    for (const auto handle : handles) {
      const auto token = static_cast<uint32_t>(handle) >> 2;
      CHECK(refSlotIndex(token) == 1);
      CHECK(refGeneration(token) == generation);
      stale.push_back(handle);
    }
    RootSetView roots;
    roots.retainedReferences.assign(std::begin(handles), std::end(handles));
    memory.collect(roots);
    CHECK(memory.stats().liveStrings == 1);
    CHECK(memory.stats().liveArrays == 1);
    CHECK(memory.stats().liveObjects == 1);
    roots.retainedReferences = stale;
    roots.retainedReferences.resize(stale.size() - 3);
    memory.collect(roots);
  }
  const int32_t next[] = {memory.allocString("next"),
      memory.allocArray(1, false, ArrayStorage(4, 1)), memory.allocObject(1, 1)};
  for (const auto handle : next) {
    CHECK(refSlotIndex(static_cast<uint32_t>(handle) >> 2) == 2);
    CHECK(refGeneration(static_cast<uint32_t>(handle) >> 2) == 0);
  }
  for (const auto handle : stale)
    CHECK_FALSE(memory.isLiveReference(handle));
  // A nonzero generation cannot make the sentinel slot legal.
  uint32_t token = 0;
  HandleError error;
  CHECK_FALSE(parseObjectHandle(encodeRef(RefTag::Obj, 0, 511), token, error));
  CHECK(error.code == TrapCode::InvalidHandle);
  CHECK(encodeRef(RefTag::Arr, kRefIndexMask, 511) > 0);
}

// spec: VM-LAYOUT-003(1)
TEST_CASE("heap strings preserve arbitrary bytes including null and malformed UTF8") {
  GcMemoryManager memory(VmConfig{});
  const std::string bytes{"\0\xFF\xC0\x80", 4};
  const auto handle = memory.allocString(bytes);
  uint32_t index = 0;
  HandleError error{};
  REQUIRE(parseStringHandle(handle, index, error));
  std::string_view contents;
  REQUIRE(memory.tryGetString(index, contents));
  CHECK(contents.size() == 4);
  CHECK(contents == bytes);
}

// spec: VM-GC-003(1), VM-GC-003(2)
TEST_CASE("allocation threshold is checked after allocation and resets after collection") {
  VmConfig config;
  config.gcAllocThreshold = 2;
  GcMemoryManager memory(config);
  const RootSetView roots;
  memory.allocString("one");
  memory.maybeCollect(roots);
  CHECK(memory.stats().liveStrings == 1);
  memory.allocArray(1, false, ArrayStorage(1, 4));
  CHECK(memory.stats().liveArrays == 1);
  memory.maybeCollect(roots);
  CHECK(memory.stats().liveStrings == 0);
  CHECK(memory.stats().liveArrays == 0);
  memory.allocObject(1, 1);
  memory.maybeCollect(roots);
  CHECK(memory.stats().liveObjects == 1);
  CHECK(kDefaultGcAllocThreshold == 2048);
}

namespace {

// What building a list of `length` texts costs the collector. Every text stays
// live, so a collection reads all that were made before it.
struct GrowthWork {
  uint64_t collections = 0, read = 0, most = 0;
};

GrowthWork growList(GcMemoryManager& memory, uint32_t length, uint32_t garbage = 0) {
  GrowthWork work;
  const auto list = memory.allocArray(1, true, ArrayStorage(4, 0));
  const auto collect = [&](uint32_t live) {
    if (!memory.collectionDue()) return;
    RootSetView roots;
    roots.retainedReferences = {list};
    work.most = std::max(work.most, memory.allocationBudget()->liveAllocations);
    memory.maybeCollect(roots);
    ++work.collections;
    work.read += live;
  };
  for (uint32_t i = 0; i < length; ++i) {
    for (uint32_t dropped = 0; dropped < garbage; ++dropped) {
      memory.allocString("dropped");
      collect(i);
    }
    const auto text = memory.allocString("kept");
    REQUIRE(memory.appendArray(static_cast<uint32_t>(list) >> 2, ArrayStorage(std::vector<int32_t>{text})));
    collect(i + 1);
  }
  CHECK(memory.allocationBudget()->liveAllocations >= length + 1);
  return work;
}

}  // namespace

// spec: VM-GC-003(2)
TEST_CASE("a heap that only grows is read a bounded number of times over") {
  for (const uint32_t length : {50000u, 100000u, 200000u, 400000u}) {
    CAPTURE(length);
    GcMemoryManager memory{VmConfig{}};
    const auto work = growList(memory, length);
    CHECK(work.collections <= 16);
    CHECK(work.read <= 2 * uint64_t{length});
  }
}

// spec: VM-GC-003(2)
TEST_CASE("garbage is collected before it takes more than what is live") {
  GcMemoryManager memory{VmConfig{}};
  const auto work = growList(memory, 20000, 9);
  CHECK(work.read <= 12 * uint64_t{20000});
  CHECK(work.most <= 2 * 20000 + 2 * kDefaultGcAllocThreshold);

  // Little is live: a collection at every check, as with the threshold itself.
  GcMemoryManager small{VmConfig{}};
  for (uint32_t i = 0; i < 10 * kDefaultGcAllocThreshold; ++i) {
    small.allocString("dropped");
    small.maybeCollect(RootSetView{});
    REQUIRE(small.stats().liveStrings < kDefaultGcAllocThreshold);
  }
}

// spec: VM-GC-003(2), VM-CAP-008(4)
TEST_CASE("garbage never exhausts a budget that a collection would have kept") {
  // One text is dropped for each that is kept, up to nearly the limit.
  VmConfig counted;
  counted.rootBudget.maxLiveAllocations = 100000;
  GcMemoryManager byCount(counted);
  growList(byCount, 100000 - 3 * kDefaultGcAllocThreshold, 1);

  VmConfig sized;
  sized.rootBudget.maxHeapBytes = 4u * 1024u * 1024u;
  GcMemoryManager bySize(sized);
  const uint32_t each = 4 + 32 + 4;
  growList(bySize, (4u * 1024u * 1024u - 3 * kDefaultGcAllocThreshold * each) / each, 1);

  // A text of nearly half the heap fits however much was dropped before it.
  GcMemoryManager large(sized);
  for (uint32_t i = 0; i < 200; ++i) {
    for (uint32_t dropped = 0; dropped < kDefaultGcAllocThreshold; ++dropped) {
      large.allocString("dropped");
      large.maybeCollect(RootSetView{});
    }
    large.allocString(std::string(15u * 128u * 1024u, 'x'));
    large.collect(RootSetView{});
  }
}

// spec: VM-GC-003(2)
TEST_CASE("a threshold that the host chose collects at exactly that many allocations") {
  VmConfig config;
  config.gcAllocThreshold = 100;
  GcMemoryManager memory(config);
  std::vector<int32_t> kept;
  uint32_t collections = 0;
  for (uint32_t i = 1; i <= 10000; ++i) {
    kept.push_back(memory.allocString("kept"));
    CHECK(memory.collectionDue() == (i % 100 == 0));
    if (memory.collectionDue()) ++collections;
    RootSetView roots;
    roots.retainedReferences = kept;
    memory.maybeCollect(roots);
  }
  CHECK(collections == 100);
}

// spec: VM-EXEC-010(1), VM-GC-006
TEST_CASE("an array slot used again forgets the element kind of the array before it") {
  GcMemoryManager memory{VmConfig{}};
  const auto kindOf = [&](int32_t handle) -> IMemoryManager::ElementKind& {
    uint32_t token = 0;
    HandleError error{};
    IMemoryManager::ArrayView array{};
    REQUIRE(parseArrayHandle(handle, token, error));
    REQUIRE(memory.tryGetArray(token, array));
    return *array.elementKind;
  };
  const auto scalars = memory.allocArray(1, false, ArrayStorage(8, 2));
  CHECK(kindOf(scalars) == IMemoryManager::ElementKind::Unknown);
  kindOf(scalars) = IMemoryManager::ElementKind::Scalar;
  CHECK(kindOf(scalars) == IMemoryManager::ElementKind::Scalar);
  memory.collect(RootSetView{});
  const auto references = memory.allocArray(2, true, ArrayStorage(4, 2));
  REQUIRE(refSlotIndex(static_cast<uint32_t>(references) >> 2) == refSlotIndex(static_cast<uint32_t>(scalars) >> 2));
  CHECK(kindOf(references) == IMemoryManager::ElementKind::Unknown);
}

// spec: INTRINSIC-ARRAY-008(1), INTRINSIC-ARRAY-008(3), VM-GC-003(1)
TEST_CASE("array backing growth counts for collection and retains appended references") {
  VmConfig config;
  config.gcAllocThreshold = 2;
  GcMemoryManager memory(config);
  const auto target = memory.allocArray(1, true, ArrayStorage(4, 0));
  const auto value = memory.allocString("reachable through appended element");
  RootSetView roots;
  roots.retainedReferences = {target, value};
  memory.collect(roots);
  const auto dead = memory.allocString("unreachable");
  const auto index = static_cast<uint32_t>(target) >> 2;
  REQUIRE(memory.appendArray(index, ArrayStorage(4, 0)));
  memory.maybeCollect(roots);
  CHECK(memory.stats().liveStrings == 2);
  REQUIRE(memory.appendArray(index, ArrayStorage(std::vector<int32_t>{value})));
  roots.retainedReferences = {target};
  memory.maybeCollect(roots);
  CHECK(memory.stats().liveStrings == 1);
  CHECK(memory.stats().bytesArrays == 4);
  std::string_view text;
  CHECK_FALSE(memory.tryGetString(static_cast<uint32_t>(dead) >> 2, text));
  REQUIRE(memory.tryGetString(static_cast<uint32_t>(value) >> 2, text));
  CHECK(text == "reachable through appended element");
}

// spec: INTRINSIC-ARRAY-009(1), INTRINSIC-ARRAY-009(2), VM-GC-010(2)
TEST_CASE("array truncation drops elements from collection and rejects growth") {
  VmConfig config;
  GcMemoryManager memory(config);
  const auto kept = memory.allocString("kept");
  const auto dropped = memory.allocString("dropped");
  const auto target = memory.allocArray(1, true, ArrayStorage(std::vector<int32_t>{kept, dropped}));
  const auto index = static_cast<uint32_t>(target) >> 2;
  CHECK_FALSE(memory.truncateArray(index, 3));
  REQUIRE(memory.truncateArray(index, 2));
  REQUIRE(memory.truncateArray(index, 1));
  RootSetView roots;
  roots.retainedReferences = {target};
  memory.collect(roots);
  std::string_view text;
  REQUIRE(memory.tryGetString(static_cast<uint32_t>(kept) >> 2, text));
  CHECK(text == "kept");
  CHECK_FALSE(memory.tryGetString(static_cast<uint32_t>(dropped) >> 2, text));
  REQUIRE(memory.truncateArray(index, 0));
  CHECK(memory.stats().bytesArrays == 0);
}

} // namespace caldril::vm

namespace caldril::vm {

// spec: VM-VAL-003(4), VM-LAYOUT-002(3), VM-GC-007(3)
TEST_CASE("full collection recycles unreferenced retired slots of every kind") {
  GcMemoryManager memory(VmConfig{});
  for (unsigned allocation = 0; allocation < 1100; ++allocation) {
    const int32_t handles[] = {memory.allocString("churn"),
      memory.allocArray(1, false, ArrayStorage(4, 1)), memory.allocObject(1, 1)};
    for (auto handle : handles) {
      const auto token = static_cast<uint32_t>(handle) >> 2;
      CHECK(refSlotIndex(token) == 1);
      CHECK(refGeneration(token) == allocation % 512);
    }
    memory.collect(RootSetView{});
  }
}

// spec: VM-VAL-003(4), VM-GC-007(1), VM-GC-007(3)
TEST_CASE("typed stale local pins retirement until dropped") {
  GcMemoryManager memory(VmConfig{});
  const auto stale = memory.allocString("old");
  memory.collect(RootSetView{});
  VmFunction fn;
  fn.localTypes = {VmValueType::String};
  std::vector<VmCell> regs, locals{stale};
  RootSetView roots;
  roots.frames.push_back({&fn, regs, locals});
  for (unsigned generation = 1; generation < 512; ++generation) {
    const auto handle = memory.allocString("churn");
    REQUIRE(refSlotIndex(static_cast<uint32_t>(handle) >> 2) == 1);
    memory.collect(roots);
  }
  const auto next = memory.allocString("other slot");
  CHECK(refSlotIndex(static_cast<uint32_t>(next) >> 2) == 2);
  std::string_view text;
  CHECK_FALSE(memory.tryGetString(static_cast<uint32_t>(stale) >> 2, text));
  CHECK_FALSE(memory.isLiveReference(stale));
  locals[0] = 0;
  roots.retainedReferences = {next};
  memory.collect(roots);
  const auto recycled = memory.allocString("recycled");
  CHECK(refSlotIndex(static_cast<uint32_t>(recycled) >> 2) == 1);
  CHECK(refGeneration(static_cast<uint32_t>(recycled) >> 2) == 0);
}

// spec: VM-VAL-003(4), VM-GC-007(3), CONTRACT-HOST-008(6)
TEST_CASE("host held opaque identity pins retirement until last release") {
  GcMemoryManager memory(VmConfig{});
  const auto stale = memory.allocObject(1, 1);
  memory.pinHandle(stale);
  memory.pinHandle(stale);
  for (unsigned generation = 0; generation < 512; ++generation) {
    if (generation) {
      const auto handle = memory.allocObject(1, 1);
      REQUIRE(refSlotIndex(static_cast<uint32_t>(handle) >> 2) == 1);
    }
    memory.collect(RootSetView{});
  }
  memory.unpinHandle(stale);
  memory.collect(RootSetView{});
  const auto next = memory.allocObject(1, 1);
  CHECK(refSlotIndex(static_cast<uint32_t>(next) >> 2) == 2);
  memory.unpinHandle(stale);
  RootSetView roots;
  roots.retainedReferences = {next};
  memory.collect(roots);
  const auto recycled = memory.allocObject(1, 1);
  CHECK(refSlotIndex(static_cast<uint32_t>(recycled) >> 2) == 1);
  CHECK(refGeneration(static_cast<uint32_t>(recycled) >> 2) == 0);
}

// spec: VM-GC-007(3)
TEST_CASE("opaque transport and generic ABI cells pin retired identities without tracing") {
  bool prepared = false;
  SUBCASE("prepared") { prepared = true; }
  SUBCASE("dynamic") {}
  for (auto role : {RmodValueSlotRole::Transport, RmodValueSlotRole::GenericAbi}) {
    GcMemoryManager memory(VmConfig{});
    const auto stale = memory.allocString("old");
    VmFunction fn;
    fn.regTypes = {VmValueType::I32};
    fn.regRoles = {role};
    fn.localTypes = {VmValueType::I32};
    fn.localRoles = {role};
    fn.regCount = fn.localCount = 1;
    if (prepared) fn.prepareRootScan();
    std::vector<VmCell> regs{stale}, locals{stale};
    RootSetView roots;
    roots.frames.push_back({&fn, regs, locals});
    for (unsigned generation = 0; generation < 512; ++generation) {
      if (generation) {
        const auto handle = memory.allocString("churn");
        REQUIRE(refSlotIndex(static_cast<uint32_t>(handle) >> 2) == 1);
      }
      memory.collect(roots);
      CHECK(memory.stats().liveStrings == 0);
    }
    const auto other = memory.allocString("other");
    CHECK(refSlotIndex(static_cast<uint32_t>(other) >> 2) == 2);
    regs[0] = locals[0] = 0;
    roots.retainedReferences = {other};
    memory.collect(roots);
    const auto recycled = memory.allocString("recycled");
    CHECK(refSlotIndex(static_cast<uint32_t>(recycled) >> 2) == 1);
    CHECK(refGeneration(static_cast<uint32_t>(recycled) >> 2) == 0);
  }
}

struct GcSweepTestAccess {
  static void collectFull(GcMemoryManager& heap, const RootSetView& roots) {
    heap.collectImpl(roots, false);
  }

  static void compare(const GcMemoryManager& a, const GcMemoryManager& b) {
    const auto sameSlots = [](const auto& x, const auto& y) {
      return std::equal(x.begin(), x.end(), y.begin(), y.end(), [](const auto& l, const auto& r) {
        return l.live == r.live && l.mark == r.mark && l.referenced == r.referenced &&
               l.retired == r.retired && l.generation == r.generation;
      });
    };
    CHECK(sameSlots(a.stringHeap, b.stringHeap));
    CHECK(sameSlots(a.arrayHeap, b.arrayHeap));
    CHECK(sameSlots(a.objectHeap, b.objectHeap));
    CHECK(a.freeStrings == b.freeStrings);
    CHECK(a.freeArrays == b.freeArrays);
    CHECK(a.freeObjects == b.freeObjects);
    CHECK(a.stringRegions.occupied == b.stringRegions.occupied);
    CHECK(a.arrayRegions.occupied == b.arrayRegions.occupied);
    CHECK(a.objectRegions.occupied == b.objectRegions.occupied);
    CHECK(a.pendingFinalizers_ == b.pendingFinalizers_);
    CHECK(a.allocCountSinceGc == b.allocCountSinceGc);
    CHECK(a.allocationBudget_->used == b.allocationBudget_->used);
    CHECK(a.allocationBudget_->peak == b.allocationBudget_->peak);
    CHECK(a.allocationBudget_->liveAllocations == b.allocationBudget_->liveAllocations);
    CHECK(a.allocationBudget_->peakLiveAllocations == b.allocationBudget_->peakLiveAllocations);
  }
};

// Observe the exact preparation debit without consuming additional work.
static auto collectionCharges(GcMemoryManager& heap, const RootSetView& roots, bool full = false) {
  metering::Meter meter;
  metering::Meter::Scope scope(&meter);
  PreparationWork probe;
  if (full) GcSweepTestAccess::collectFull(heap, roots);
  else heap.collect(roots);
  uint64_t low = 0, high = PreparationWork::limit + 1;
  while (high - low > 1) {
    const auto mid = (low + high) / 2;
    try {
      PreparationWork::check(mid);
      low = mid;
    } catch (const PreparationWorkExhausted&) {
      high = mid;
    }
  }
  return std::pair{meter.used(), PreparationWork::limit - low};
}

// VM-GC-004(1), VM-GC-004(2), VM-VAL-003(4), VM-GC-007(3)
TEST_CASE("sparse sweep matches all slots and reuse order through debugger pin retirement") {
  GcMemoryManager full({}), sparse({});
  RootSetView roots;
  auto collect = [&] {
    const auto expected = collectionCharges(full, roots, true);
    CHECK(collectionCharges(sparse, roots) == expected);
    GcSweepTestAccess::compare(full, sparse);
  };
  const auto allocate = [](GcMemoryManager& heap) {
    return std::array{heap.allocString("slot"),
                      heap.allocArray(1, false, ArrayStorage(4, 1)),
                      heap.allocObject(1, 2)};
  };
  std::array<int32_t, 3> pinned{};
  for (int i = 1; i <= 1537; ++i) {
    pinned = allocate(full);
    CHECK(allocate(sparse) == pinned);
    if (i == 1 || i == 768 || i == 1024)
      roots.retainedReferences.insert(roots.retainedReferences.end(), pinned.begin(), pinned.end());
  }
  for (const auto handle : pinned) {
    full.pinHandle(handle);
    sparse.pinHandle(handle);
  }
  collect();
  for (uint16_t gen = 1; gen <= kRefMaximumGeneration; ++gen) {
    const auto values = allocate(full);
    REQUIRE(refGeneration(static_cast<uint32_t>(values[0]) >> 2) == gen);
    CHECK(allocate(sparse) == values);
    collect();
  }
  collect();
  for (const auto handle : pinned) {
    full.unpinHandle(handle);
    sparse.unpinHandle(handle);
  }
  collect();
  CHECK(allocate(full) == pinned);
  CHECK(allocate(sparse) == pinned);
  collect();
  const std::array<std::size_t, 2> lengths{1, 2};
  CHECK(full.allocStringArray(1, "abc", lengths) ==
        sparse.allocStringArray(1, "abc", lengths));
  CHECK(full.allocByteBuffer(1, 8, {}) ==
        sparse.allocByteBuffer(1, 8, {}));
  collect();
  collect();
}

// VM-GC-004(3), VM-GC-005(1), VM-GC-005(2), VM-GC-010(2), VM-VAL-003(4)
TEST_CASE("planned and dynamic frame scans have identical reachability and charges") {
  GcMemoryManager dynamic({}), planned({});
  const auto makeString = [&] {
    const auto handle = dynamic.allocString("root");
    REQUIRE(planned.allocString("root") == handle);
    return handle;
  };
  const auto value = makeString();
  const auto scalar = makeString();
  VmFunction fn;
  fn.regCount = fn.localCount = 512;
  fn.regTypes.assign(fn.regCount, VmValueType::I32);
  fn.localTypes = fn.regTypes;
  fn.regRoles.assign(fn.regCount, RmodValueSlotRole::Ordinary);
  fn.localRoles = fn.regRoles;
  std::vector<VmCell> regs(fn.regCount, scalar), locals(fn.localCount, scalar);
  bool live = false;

  SUBCASE("wide numeric") {}
  SUBCASE("reference dense") {
    fn.regTypes.assign(fn.regCount, VmValueType::String);
    fn.localTypes = fn.regTypes;
    std::fill(regs.begin(), regs.end(), value);
    std::fill(locals.begin(), locals.end(), value);
    live = true;
  }
  SUBCASE("overlapping roles") {
    fn.regRoles[0] = RmodValueSlotRole::GenericAbi;
    fn.regRoles[5] = RmodValueSlotRole::Transport;
    fn.regTypes[5] = VmValueType::String;
    regs[5] = value;
    fn.localRoles[4] = RmodValueSlotRole::Transport;
    live = true;
  }
  RootSetView roots;
  roots.frames.push_back({&fn, regs, locals});
  const auto expected = collectionCharges(dynamic, roots);
  fn.prepareRootScan();
  REQUIRE_FALSE(fn.rootScan.empty());
  CHECK(collectionCharges(planned, roots) == expected);
  GcSweepTestAccess::compare(dynamic, planned);
  CHECK(planned.isLiveReference(value) == live);
  CHECK_FALSE(planned.isLiveReference(scalar));
}

} // namespace caldril::vm
