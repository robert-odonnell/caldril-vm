// Full-GC cost: live typed references plus equally many dead slots.
#include <chrono>
#include <iostream>
#include "runtime/vm/memory/gc_heap.h"
using namespace caldril::vm;
int main() {
  GcMemoryManager memory(VmConfig{});
  RootSetView roots;
  constexpr unsigned count = 10000, rounds = 200;
  for (unsigned i = 0; i < count; ++i)
    roots.retainedReferences.push_back(memory.allocString("live"));
  double ns = 0;
  for (unsigned r = 0; r < rounds; ++r) {
    for (unsigned i = 0; i < count; ++i) memory.allocString("dead");
    const auto start = std::chrono::steady_clock::now();
    memory.collect(roots);
    ns += std::chrono::duration<double, std::nano>(
        std::chrono::steady_clock::now() - start).count();
  }
  std::cout << ns / rounds << " ns/full-GC; live=" << memory.stats().liveStrings << '\n';
}
