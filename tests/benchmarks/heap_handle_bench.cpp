// Dereference micro-benchmark: link against the Release VM (without LTO).
// Run several times on the same machine; reports ns/read, not whole-VM cost.
#include <chrono>
#include <cstdint>
#include <iostream>
#include "runtime/vm/memory/gc_heap.h"
using namespace caldril::vm;
int main() {
  GcMemoryManager memory(VmConfig{});
  const auto handle = memory.allocObject(1, 1);
  const auto token = static_cast<uint32_t>(handle) >> 2;
  IMemoryManager::ObjectViewMut writable;
  if (!memory.tryGetObjectMut(token, writable)) return 1;
  (*writable.fields)[0] = 42;
  constexpr uint32_t reads = 50000000;
  uint64_t sum = 0;
  const auto start = std::chrono::steady_clock::now();
  for (uint32_t i = 0; i < reads; ++i) {
    IMemoryManager::ObjectView object;
    if (!memory.tryGetObject(token, object)) return 1;
    sum += (*object.fields)[0];
  }
  const auto ns = std::chrono::duration<double, std::nano>(
      std::chrono::steady_clock::now() - start).count();
  std::cout << ns / reads << " ns/read; checksum=" << sum << '\n';
}
