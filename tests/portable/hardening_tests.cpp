#include <doctest.h>
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/module_image.h"
using namespace caldril::vm;

// spec: VM-GC-001(1), VM-GC-001(3)
TEST_CASE("a million linked objects collect without native stack recursion") {
  GcMemoryManager heap(VmConfig{});
  LoadedProgram program;
  program.classLayouts.resize(2);
  auto& layout = program.classLayouts[1];
  layout.isValid = true;
  layout.fieldCount = 1;
  layout.fieldIsRef.push_back(1);
  int32_t head = 0;
  for (uint32_t i = 0; i < 1000000; ++i) {
    auto next = heap.allocObject(1, layout.totalSlots());
    IMemoryManager::ObjectViewMut object;
    REQUIRE(heap.tryGetObjectMut(static_cast<uint32_t>(next) >> 2, object));
    (*object.fields)[layout.payloadSlot(0)] = head;
    head = next;
  }
  RootSetView roots;
  roots.program = &program;
  roots.retainedReferences.push_back(head);
  heap.collect(roots);
  CHECK(heap.stats().liveObjects == 1000000);
  roots.retainedReferences.clear();
  heap.collect(roots);
  CHECK(heap.stats().liveObjects == 0);
}

// spec: VM-GC-001(1), VM-GC-001(3)
TEST_CASE("a wide GC frontier marks every sibling and reclaims the worklist") {
  GcMemoryManager heap(VmConfig{});
  LoadedProgram program;
  program.classLayouts.resize(2);
  program.classLayouts[1].isValid = true;
  constexpr uint32_t count = 200000;
  ArrayStorage references(4, count);
  for (uint32_t i = 0; i < count; ++i)
    references.set(i, heap.allocObject(1, 0));
  auto root = heap.allocArray(1, true, std::move(references));
  RootSetView roots;
  roots.program = &program;
  roots.retainedReferences.push_back(root);
  heap.collect(roots);
  CHECK(heap.stats().liveObjects == count);
  CHECK(heap.stats().liveArrays == 1);
  roots.retainedReferences.clear();
  heap.collect(roots);
  CHECK(heap.stats().liveObjects == 0);
  CHECK(heap.stats().liveArrays == 0);
}
