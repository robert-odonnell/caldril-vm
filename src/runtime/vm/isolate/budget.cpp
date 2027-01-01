// Budget - Implementation

#include "runtime/vm/isolate/budget.h"
#include <utility>
#include "runtime/vm/vm_traps.h"

namespace caldril::vm {

Budget::Budget(std::shared_ptr<Budget> parent, BudgetLimits limits)
    : parent_(std::move(parent)), limits_(limits) {
  if (parent_) {
    if (!parent_->charge(BudgetResource::HeapBytes, limits_.maxHeapBytes))
      throw TrapException(0, TrapCode::BudgetExhausted, "child heap quota exhausted");
    heapQuotaHeld_ = limits_.maxHeapBytes;
  }
}

Budget::~Budget() { releaseHeapQuota(); }

void Budget::releaseHeapQuota() {
  if (heapQuotaHeld_) {
    parent_->release(BudgetResource::HeapBytes, heapQuotaHeld_);
    heapQuotaHeld_ = 0;
  }
}

void Budget::retireHeapQuota() {
  std::lock_guard lock(heapMu_);
  if (!parent_ || heapRetired_) return;
  const auto retained = static_cast<uint32_t>(used(BudgetResource::HeapBytes));
  parent_->release(BudgetResource::HeapBytes, heapQuotaHeld_ - retained);
  heapQuotaHeld_ = retained;
  heapRetired_ = true;
}

bool Budget::reserveLocal(BudgetResource resource, uint32_t amount) {
  auto& used = used_[index(resource)];
  const uint64_t limit = limits_.get(resource);
  uint64_t current = used.load(std::memory_order_relaxed);
  do {
    if ((limit != kUnlimitedBudget || resource == BudgetResource::HeapBytes) && current + amount > limit)
      return false;
  } while (!used.compare_exchange_weak(
      current, current + amount, std::memory_order_acq_rel,
      std::memory_order_relaxed));
  auto& peak = peak_[index(resource)];
  const auto now = current + amount;
  uint64_t seen = peak.load(std::memory_order_relaxed);
  while (seen < now && !peak.compare_exchange_weak(
      seen, now, std::memory_order_acq_rel, std::memory_order_relaxed)) {
  }
  return true;
}

bool Budget::charge(BudgetResource resource, uint32_t amount) {
  if (amount == 0)
    return true;
  if (resource == BudgetResource::HeapBytes) {
    std::lock_guard lock(heapMu_);
    return !heapRetired_ && reserveLocal(resource, amount);
  }
  for (Budget* node = this; node; node = node->parent_.get()) {
    if (node->reserveLocal(resource, amount))
      continue;
    for (Budget* undo = this; undo != node; undo = undo->parent_.get())
      undo->used_[index(resource)].fetch_sub(amount, std::memory_order_acq_rel);
    return false;
  }
  return true;
}

void Budget::release(BudgetResource resource, uint32_t amount) {
  if (amount == 0)
    return;
  if (resource == BudgetResource::HeapBytes) {
    std::lock_guard lock(heapMu_);
    used_[index(resource)].fetch_sub(amount, std::memory_order_acq_rel);
    if (heapRetired_ && parent_) {
      heapQuotaHeld_ -= amount;
      parent_->release(resource, amount);
    }
    return;
  }
  for (Budget* node = this; node; node = node->parent_.get())
    node->used_[index(resource)].fetch_sub(amount, std::memory_order_acq_rel);
}

}  // namespace caldril::vm
