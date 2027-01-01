#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <cstdio>
#include "runtime/vm/grants.h"
#include "runtime/vm/isolate/budget.h"
#include "runtime/vm/vm_traps.h"

namespace caldril::vm {
struct InitializationAllocationChecks {
  uint64_t singleBytes = 0;
  uint64_t heapBytes = 0;
};

// Logical bytes, not allocator capacity or sizeof(host structures): every host
// charges identical payload, slot and frame sizes.
struct AllocationBudget : std::enable_shared_from_this<AllocationBudget> {
  BudgetLimits limits;
  std::shared_ptr<Budget> subtree;
  mutable std::recursive_mutex mutex;
  uint64_t used = 0, peak = 0;
  uint32_t peakDepth = 0;
  uint64_t liveAllocations = 0, peakLiveAllocations = 0, nativeCalls = 0;
  // Installed only during the preparation probe. Some checks admit work
  // without increasing the live-byte counter.
  InitializationAllocationChecks* initializationChecks = nullptr;
  // VM-CAP-008(4): count admission precedes byte checks. Even a failed
  // byte charge contributes to the live peak, but owns no slot.
  void reserveSlot(uint64_t bytes, bool precharged) {
    std::lock_guard lock(mutex);
    if (liveAllocations >= limits.maxLiveAllocations)
      throw TrapException(0, TrapCode::BudgetExhausted, "live allocation count budget exhausted");
    peakLiveAllocations = std::max(peakLiveAllocations, liveAllocations + 1);
    if (!precharged) chargeLocked(bytes);
    ++liveAllocations;
  }
  [[noreturn]] static void accountingUnderflow(const char* what) {
    // A release without a matching charge means the accounting is corrupt;
    // continuing would wrap the counter and silently disable the limit.
    std::fprintf(stderr, "caldril vm: %s accounting released more than it charged\n", what);
    std::abort();
  }
  void releaseSlot(uint64_t bytes) {
    std::lock_guard lock(mutex);
    if (liveAllocations == 0) accountingUnderflow("live allocation count");
    --liveAllocations;
    releaseLocked(bytes);
  }
  void nativeCall() {
    if (nativeCalls >= limits.maxNativeCalls)
      throw TrapException(0, TrapCode::BudgetExhausted, "native call count budget exhausted");
    ++nativeCalls;
  }
  explicit AllocationBudget(BudgetLimits value) : limits(value) {}
  void attach(std::shared_ptr<Budget> node) {
    std::lock_guard lock(mutex);
    if (subtree || !node) return;
    if (!node->charge(BudgetResource::HeapBytes, static_cast<uint32_t>(used)))
      throw TrapException(0, TrapCode::BudgetExhausted, "heap byte budget exhausted");
    subtree = std::move(node);
  }
  // The peaks are reported through the Host ABI's accounting verb
  // (rill_machine_accounting); an embedded library writes nothing of its own.
  ~AllocationBudget() {
    if (subtree) subtree->release(BudgetResource::HeapBytes, static_cast<uint32_t>(used));
  }
  void checkSingle(uint64_t bytes) const {
    if (bytes > limits.maxSingleAllocationBytes)
      throw TrapException(0, TrapCode::BudgetExhausted, "single allocation byte budget exhausted");
    if (initializationChecks)
      initializationChecks->singleBytes = std::max(initializationChecks->singleBytes, bytes);
  }
  void check(uint64_t bytes) const {
    std::lock_guard lock(mutex);
    checkSingle(bytes);
    checkHeap(bytes);
  }
  // A string array is several allocations published together. Check and
  // account for the whole group without charging it as one large slot.
  void checkBatch(uint64_t bytes, uint64_t allocations) const {
    std::lock_guard lock(mutex);
    checkHeap(bytes);
    if (allocations > limits.maxLiveAllocations - liveAllocations)
      throw TrapException(0, TrapCode::BudgetExhausted, "live allocation count budget exhausted");
  }
  // spec: VM-NATIVE-003(4)
  void chargeBatch(uint64_t bytes, uint64_t allocations) {
    std::lock_guard lock(mutex);
    checkBatch(bytes, allocations);
    if (subtree && !subtree->charge(BudgetResource::HeapBytes, static_cast<uint32_t>(bytes)))
      throw TrapException(0, TrapCode::BudgetExhausted, "heap byte budget exhausted");
    used += bytes;
    liveAllocations += allocations;
    peak = std::max(peak, used);
    peakLiveAllocations = std::max(peakLiveAllocations, liveAllocations);
  }
  void charge(uint64_t bytes) {
    std::lock_guard lock(mutex);
    chargeLocked(bytes);
  }
  void release(uint64_t bytes) {
    std::lock_guard lock(mutex);
    releaseLocked(bytes);
  }

private:
  void chargeLocked(uint64_t bytes) {
    checkSingle(bytes);
    checkHeap(bytes);
    if (subtree && !subtree->charge(BudgetResource::HeapBytes, static_cast<uint32_t>(bytes)))
      throw TrapException(0, TrapCode::BudgetExhausted, "heap byte budget exhausted");
    used += bytes;
    peak = std::max(peak, used);
  }
  void releaseLocked(uint64_t bytes) {
    if (bytes > used) accountingUnderflow("heap byte");
    if (subtree) subtree->release(BudgetResource::HeapBytes, static_cast<uint32_t>(bytes));
    used -= bytes;
  }

  void checkHeap(uint64_t bytes) const {
    if (auto node = subtree) {
      const auto limit = node->limits().maxHeapBytes;
      if (bytes > limit || node->used(BudgetResource::HeapBytes) > limit - bytes)
        throw TrapException(0, TrapCode::BudgetExhausted, "heap byte budget exhausted");
    }
    if (bytes > limits.maxHeapBytes || used > limits.maxHeapBytes - bytes)
      throw TrapException(0, TrapCode::BudgetExhausted, "heap byte budget exhausted");
    if (initializationChecks)
      initializationChecks->heapBytes = std::max(initializationChecks->heapBytes, used + bytes);
  }
};
// Scoped to a single heap operation. The heap owns the budget throughout.
struct SlotReservation {
  AllocationBudget& budget;
  uint64_t bytes;
  SlotReservation(AllocationBudget& owner, uint64_t size, bool precharged = false)
      : budget(owner), bytes(size) { budget.reserveSlot(bytes, precharged); }
  SlotReservation(const SlotReservation&) = delete;
  ~SlotReservation() { if (bytes) budget.releaseSlot(bytes); }
  void commit() { bytes = 0; }
};
struct MemoryCharge {
  std::shared_ptr<AllocationBudget> budget;
  uint64_t bytes;
  MemoryCharge(std::shared_ptr<AllocationBudget> b, uint64_t size)
      : budget(std::move(b)), bytes(size) { budget->charge(bytes); }
  ~MemoryCharge() { budget->release(bytes); }
};
// Reserve before mutating the heap, including the atomic ancestor charge.
struct HeapReservation {
  std::shared_ptr<AllocationBudget> budget;
  uint64_t bytes;
  HeapReservation(std::shared_ptr<AllocationBudget> b, uint64_t size)
      : budget(std::move(b)), bytes(size) { budget->charge(bytes); }
  ~HeapReservation() { if (bytes) budget->release(bytes); }
  void commit() { bytes = 0; }
};
inline thread_local AllocationBudget* activeAllocationBudget = nullptr;
struct AllocationScope {
  AllocationBudget* previous = activeAllocationBudget;
  explicit AllocationScope(AllocationBudget* budget) { activeAllocationBudget = budget; }
  ~AllocationScope() { activeAllocationBudget = previous; }
};
} // namespace caldril::vm
