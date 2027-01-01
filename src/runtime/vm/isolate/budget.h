// Budget - Header
//
// A budget is a node in the isolate tree. Heap bytes use fixed child quotas
// reserved from the parent at spawn; allocations spend only the local quota.
// Other resources charge every ancestor and roll back if any node refuses.
//
// charge/release may run on any isolate thread. Quota retirement is serialized
// with cross-thread payload returns; the other counters use atomic updates.
// Limits are immutable after construction.

#pragma once
#include "runtime/vm/grants.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

namespace caldril::vm {

class Budget {
  friend class MachineImage;
public:
  Budget(std::shared_ptr<Budget> parent, BudgetLimits limits);

  ~Budget();
  // Return the fixed child quota once its execution storage is gone.
  void releaseHeapQuota();
  void retireHeapQuota();

  Budget(const Budget&) = delete;
  Budget& operator=(const Budget&) = delete;

  // Reserve locally for heap bytes, or on every ancestor for other resources.
  bool charge(BudgetResource resource, uint32_t amount);

  // Return a reservation made by charge on this node.
  void release(BudgetResource resource, uint32_t amount);

  uint32_t limit(BudgetResource resource) const { return limits_.get(resource); }
  const BudgetLimits& limits() const { return limits_; }
  uint64_t used(BudgetResource resource) const {
    return used_[index(resource)].load(std::memory_order_acquire);
  }
  // The most of a resource this node has held at once: for every resource
  // but heap bytes, its whole subtree's.
  uint64_t peak(BudgetResource resource) const {
    return peak_[index(resource)].load(std::memory_order_acquire);
  }
  const std::shared_ptr<Budget>& parent() const { return parent_; }

private:
  static std::size_t index(BudgetResource resource) {
    return static_cast<std::size_t>(resource);
  }
  bool reserveLocal(BudgetResource resource, uint32_t amount);

  std::shared_ptr<Budget> parent_;
  BudgetLimits limits_;
  uint32_t heapQuotaHeld_ = 0;
  bool heapRetired_ = false;
  std::mutex heapMu_;
  std::array<std::atomic<uint64_t>, kBudgetResourceCount> used_{};
  std::array<std::atomic<uint64_t>, kBudgetResourceCount> peak_{};
};

}  // namespace caldril::vm
