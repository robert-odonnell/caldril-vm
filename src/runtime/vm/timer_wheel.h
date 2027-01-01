#pragma once

#include "runtime/vm/vm_fibers.h"
#include "runtime/vm/work_meter.h"

#include <algorithm>
#include <chrono>
#include <limits>
#include <queue>

namespace caldril::vm {

class TimerWheel {
public:
  void add(const Fiber& fiber) {
    timers.push(TimerEntry{fiber.wakeDeadline, fiber.id, fiber.waitGeneration});
  }

  void wakeExpired(FiberTable& fibers,
                   ReadyQueue& runQueue) {
    prune(fibers);
    const auto now = std::chrono::steady_clock::now();
    while (!timers.empty() && timers.top().deadline <= now) {
      const auto entry = timers.top();
      timers.pop();
      if (!isCurrent(entry, fibers))
        continue;
      auto& fiber = *fibers[static_cast<std::size_t>(entry.fiberId)];
      fiber.status = FiberStatus::Runnable;
      fiber.waitKind = FiberWaitKind::None;
      ++fiber.waitGeneration;
      runQueue.addTask(fiber.id);
      metering::visitGraphNode();
    }
  }

  int32_t pollTimeoutMs(const FiberTable& fibers,
                        int32_t fallbackMs) {
    prune(fibers);
    if (timers.empty())
      return fallbackMs;
    const auto remaining =
        timers.top().deadline - std::chrono::steady_clock::now();
    if (remaining <= std::chrono::steady_clock::duration::zero())
      return 0;
    const auto rounded =
        std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
    if (fallbackMs < 0) {
      return static_cast<int32_t>(std::min<int64_t>(
          rounded, std::numeric_limits<int32_t>::max()));
    }
    return static_cast<int32_t>(std::min<int64_t>(rounded, fallbackMs));
  }

  bool empty(const FiberTable& fibers) {
    prune(fibers);
    return timers.empty();
  }

private:
  struct TimerEntry {
    std::chrono::steady_clock::time_point deadline;
    int32_t fiberId = -1;
    uint64_t generation = 0;
  };
  struct LaterDeadline {
    bool operator()(const TimerEntry& left, const TimerEntry& right) const {
      // VM-FIBER-012(2)
      if (left.deadline == right.deadline)
        return left.fiberId > right.fiberId;
      return left.deadline > right.deadline;
    }
  };

  static bool isCurrent(const TimerEntry& entry,
                        const FiberTable& fibers) {
    if (entry.fiberId < 0 ||
        static_cast<std::size_t>(entry.fiberId) >= fibers.size())
      return false;
    const auto* fiber = fibers[static_cast<std::size_t>(entry.fiberId)].get();
    return fiber && fiber->status == FiberStatus::Blocked &&
           fiber->waitKind == FiberWaitKind::Timer &&
           fiber->waitGeneration == entry.generation;
  }

  void prune(const FiberTable& fibers) {
    while (!timers.empty() && !isCurrent(timers.top(), fibers))
      timers.pop();
  }

  std::priority_queue<TimerEntry, std::vector<TimerEntry>, LaterDeadline> timers;
};

} // namespace caldril::vm
