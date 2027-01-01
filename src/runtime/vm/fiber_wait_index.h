// The scheduler's index of the fibers a scheduling pass looks at (VM-FIBER-012).
//
// A pass wakes fibers parked on the wake sources it polls: a port, a world
// service, another isolate's join or readiness, and the isolate's own
// cancellation. It used to find them by walking the whole fiber table, and the
// table can retain stopped integer-addressed fibers for late joins, so
// every pass cost in proportion to every task ever started. The index keeps
// those fibers in sets of their own instead, so a pass costs in proportion to
// the fibers that are actually waiting there.
//
// Each set holds table indices (a fiber's id) in ascending order, which is the order a walk of the
// table visits them, so a pass wakes the same fibers in the same order as the
// walk did and the ready queue is unchanged. A fiber enters a set when it parks
// (recordFiberStop), or when the scheduler first sees it, for one created
// already parked. It leaves lazily: an entry whose fiber no longer waits there
// is dropped by the next pass that reads the set. A fiber only parks itself, by
// stopping Blocked, so no fiber can wait on a polled source without an entry.
//
// The index also lists the fibers a root set has to read (VM-GC-004(3)): every
// fiber except a stopped one whose frames, result and exception
// records hold nothing a collection looks at. A root builder that visits those
// and the fibers created since the last pass builds the same root set, in the
// same order, as one that walks the whole table.

#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <vector>

#include "runtime/vm/vm_fibers.h"

namespace caldril::vm {

inline bool awaits(const Fiber& fiber) {
  return fiber.status == FiberStatus::Blocked && fiber.waitKind == FiberWaitKind::Join;
}

inline Fiber* indexedFiber(const FiberTable& fibers, int32_t id) {
  if (id < 0 || static_cast<std::size_t>(id) >= fibers.size())
    return nullptr;
  return fibers[static_cast<std::size_t>(id)].get();
}

// The fiber that waits for this one: at an await, or behind the call that
// started it, which has not had its turn back yet. -1 when none does.
// spec: VM-DIAG-007(4)
inline int32_t waitingFor(const Fiber& fiber, const FiberTable& fibers) {
  for (const auto id : fiber.joinWaiters) {
    const auto* waiter = indexedFiber(fibers, id);
    if (waiter && awaits(*waiter) && waiter->waitOwnerFiber == fiber.id)
      return id;
  }
  return indexedFiber(fibers, fiber.startedBy) ? fiber.startedBy : -1;
}

inline bool isTerminalFiber(const Fiber& fiber) {
  return fiber.status == FiberStatus::Finished || fiber.status == FiberStatus::Faulted;
}

// The conditions a walk of the table tested; the index decides membership by
// the same ones.
inline bool waitsOnPort(const Fiber& fiber) {
  return fiber.status == FiberStatus::Blocked && fiber.waitKind == FiberWaitKind::Port &&
         fiber.blockedOnPort != kInvalidPortId;
}

inline bool waitsOnService(const Fiber& fiber) {
  return fiber.status == FiberStatus::Blocked && fiber.waitKind == FiberWaitKind::Service;
}

inline bool waitsOnIsolate(const Fiber& fiber) {
  return fiber.status == FiberStatus::Blocked &&
         (fiber.waitKind == FiberWaitKind::IsolateJoin ||
          fiber.waitKind == FiberWaitKind::IsolateReady);
}

// A stopped fiber gives a root set nothing: no frame, and
// no result, exception payload or pending throw payload that
// could name a heap slot (only a positive value but 4 can); appendFiberRoots
// (exception_roots.h) reads exactly these. A stopped fiber never changes again.
inline bool holdsNoRoots(const Fiber& fiber) {
  const auto namesNothing = [](VmCell cell) {
    return cellI32(cell) <= 0 || isAbsentHandle(cellI32(cell));
  };
  const auto nothing = [&](const std::optional<VmException>& exception) {
    return !exception || namesNothing(exception->payload);
  };
  return isTerminalFiber(fiber) && fiber.stack.empty() &&
         namesNothing(fiber.resultCell) && nothing(fiber.pending) &&
         nothing(fiber.fault) && nothing(fiber.joinFault) &&
         namesNothing(fiber.pendingThrowPayload);
}

class FiberWaitIndex {
public:
  std::set<int32_t> portWaiters;
  std::set<int32_t> serviceWaiters;
  std::set<int32_t> isolateWaiters;
  // Fibers holding a reserved port message: a pass counts the runnable ones.
  std::set<int32_t> reservations;
  // Fibers not yet flagged for isolate cancellation, ascending. Terminal and
  // flagged fibers are dropped by the cancellation pass, and by a compaction
  // each time the list doubles, so it stays proportional to the live fibers.
  std::vector<int32_t> uncancelled;
  // Fibers a root set reads, ascending; compacted the same way.
  std::vector<int32_t> rooted;

  // Takes in every fiber created since the last call, as a walk of the table
  // would first have seen it.
  void admit(const FiberTable& fibers) {
    if (fibers.size() < admitted) {
      // A different table: start again.
      *this = FiberWaitIndex{};
    }
    for (; admitted < fibers.size(); ++admitted) {
      const auto* fiber = fibers[admitted].get();
      if (!fiber)
        continue;
      if (!isTerminalFiber(*fiber))
        uncancelled.push_back(static_cast<int32_t>(admitted));
      rooted.push_back(static_cast<int32_t>(admitted));
      parked(static_cast<int32_t>(admitted), *fiber);
      if (fiber->reservedPortMessage != kInvalidPortId)
        reservations.insert(static_cast<int32_t>(admitted));
    }
    if (uncancelled.size() >= compactAt) {
      std::erase_if(uncancelled, [&](int32_t id) {
        const auto* fiber = indexedFiber(fibers, id);
        return !fiber || isTerminalFiber(*fiber) || fiber->isolateCancelPending;
      });
      compactAt = std::max<std::size_t>(64, uncancelled.size() * 2);
    }
    if (rooted.size() >= rootedCompactAt) {
      std::erase_if(rooted, [&](int32_t id) {
        const auto* fiber = indexedFiber(fibers, id);
        return !fiber || holdsNoRoots(*fiber);
      });
      rootedCompactAt = std::max<std::size_t>(64, rooted.size() * 2);
    }
  }

  // Visits, in id order, every fiber a root set has to read: the listed ones,
  // then those created since the last admit(). A fiber created by the running
  // fiber is visited at once, before any pass has admitted it.
  template <class Visit>
  void forEachRooted(const FiberTable& fibers, Visit&& visit) const {
    if (fibers.size() < admitted) {
      for (const auto& fiber : fibers.live()) {
        if (fiber)
          visit(*fiber);
      }
      return;
    }
    for (const auto id : rooted) {
      if (const auto* fiber = indexedFiber(fibers, id))
        visit(*fiber);
    }
    for (auto id = admitted; id < fibers.size(); ++id) {
      if (fibers[id])
        visit(*fibers[id]);
    }
  }

  // Records the fiber at `index` in the table, which has just parked, under
  // whatever it waits for.
  void parked(int32_t index, const Fiber& fiber) {
    if (waitsOnPort(fiber))
      portWaiters.insert(index);
    else if (waitsOnService(fiber))
      serviceWaiters.insert(index);
    else if (waitsOnIsolate(fiber))
      isolateWaiters.insert(index);
  }

  // The number of fibers the index refers to, for tests.
  std::size_t size() const {
    return portWaiters.size() + serviceWaiters.size() + isolateWaiters.size() +
           reservations.size() + uncancelled.size() + rooted.size();
  }

private:
  std::size_t admitted = 0;
  std::size_t compactAt = 64;
  std::size_t rootedCompactAt = 64;
};

} // namespace caldril::vm
