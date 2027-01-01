#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

#include "runtime/vm/preparation_work.h"

namespace caldril::vm::metering {

constexpr uint64_t saturatingAdd(uint64_t a, uint64_t b) {
  return a + std::min(b, std::numeric_limits<uint64_t>::max() - a);
}

// Optional second meter for one host-driven slice. A normal step slice can
// finish an instruction beyond its requested number of units. Before a
// charge crosses a reservation, the host has to authorize the difference.
// This is independent of guest fuel and is never part of a saved machine.
struct WorkReservation {
  using Refill = uint64_t (*)(void*, uint64_t);
  uint64_t available;
  Refill refill;
  void* context;
  bool refused = false;

  void consume(uint64_t units) noexcept {
    if (refused) return;
    if (units > available) {
      const auto needed = units - available;
      const auto added = refill ? refill(context, needed) : 0;
      available = saturatingAdd(available, added);
      if (added < needed) {
        // Metering also runs in destructors. Finish unwinding this boundary,
        // discard the machine and never admit another instruction or effect.
        refused = true;
        return;
      }
    }
    available -= units;
  }
};

// spec: HOST-STEP-003(6)
// Reservations serialize only context creation and retirement. Dispatch
// depends solely on the local share, which has exactly one driving thread.
class ExecutionShare {
public:
  struct Accounting {
    uint64_t used;
    uint64_t available;
  };

  static std::shared_ptr<ExecutionShare> root(uint64_t total, uint64_t units) {
    return newShare(std::make_shared<Ledger>(total), units);
  }

  std::shared_ptr<ExecutionShare> reserve(uint64_t units) const {
    return newShare(ledger_, units);
  }

  ~ExecutionShare() { retire(); }
  ExecutionShare(const ExecutionShare&) = delete;
  ExecutionShare& operator=(const ExecutionShare&) = delete;

  uint64_t remaining() const { return units_ - std::min(used_, units_); }
  WorkReservation* reservation = nullptr;

  void debit(uint64_t units) {
    used_ = saturatingAdd(used_, units);
    if (units == 0)
      return;
    auto previous = ledger_->used.load(std::memory_order_relaxed);
    while (!ledger_->used.compare_exchange_weak(previous, saturatingAdd(previous, units),
                                                 std::memory_order_relaxed)) {}
  }

  void retire() {
    std::lock_guard lock(ledger_->mutex);
    if (!std::exchange(reserved_, false))
      return;
    ledger_->available += remaining();
  }

  Accounting accounting() const {
    std::lock_guard lock(ledger_->mutex);
    return {ledger_->used.load(std::memory_order_relaxed), ledger_->available};
  }

  std::string exhaustionMessage() const {
    return "vm.trap: instruction budget " + std::to_string(units_) +
           " exhausted at " + std::to_string(used_);
  }

private:
  struct Ledger {
    explicit Ledger(uint64_t total) : available(total) {}
    std::atomic<uint64_t> used{0};
    std::mutex mutex;
    uint64_t available;
  };

  ExecutionShare(std::shared_ptr<Ledger> ledger, uint64_t units)
      : ledger_(std::move(ledger)), units_(units) {}

  static std::shared_ptr<ExecutionShare> newShare(std::shared_ptr<Ledger> ledger,
                                                  uint64_t units) {
    auto share = std::shared_ptr<ExecutionShare>(new ExecutionShare(ledger, units));
    std::lock_guard lock(ledger->mutex);
    if (units > ledger->available)
      return {};
    ledger->available -= units;
    share->reserved_ = true;
    return share;
  }

  std::shared_ptr<Ledger> ledger_;
  uint64_t units_;
  uint64_t used_ = 0;
  bool reserved_ = false;
};

inline uint64_t remaining(const ExecutionShare* share) {
  return share ? share->remaining() : UINT64_MAX;
}

// spec: VM-CAP-009
// Only explicit allowances get nodes. Descendants without a limit of their
// own share the nearest node, and every boundary charges all enclosing nodes.
class UnitAllowance {
public:
  UnitAllowance(uint64_t limit, std::shared_ptr<const UnitAllowance> parent)
      : limit_(limit), parent_(std::move(parent)) {}

  uint64_t limit() const { return limit_; }
  uint64_t used() const { return used_.load(std::memory_order_relaxed); }

  // Unpublished work within the current instruction counts against
  // every enclosing allowance as well as the driving share.
  bool covers(uint64_t pending) const {
    for (auto* node = this; node; node = node->parent_.get()) {
      const auto consumed = node->used();
      if (consumed >= node->limit_ || pending > node->limit_ - consumed) return false;
    }
    return true;
  }

  const UnitAllowance* exhausted() const {
    for (auto* node = this; node; node = node->parent_.get()) {
      if (node->used_.load(std::memory_order_relaxed) >= node->limit_)
        return node;
    }
    return nullptr;
  }

  void debit(uint64_t units) const {
    if (units == 0)
      return;
    for (auto* node = this; node; node = node->parent_.get()) {
      auto previous = node->used_.load(std::memory_order_relaxed);
      while (!node->used_.compare_exchange_weak(previous, saturatingAdd(previous, units),
                                                std::memory_order_relaxed)) {}
    }
  }

  std::string exhaustionMessage() const {
    return "vm.trap: isolate unit allowance " + std::to_string(limit_) +
           " exhausted at " + std::to_string(used());
  }

private:
  uint64_t limit_;
  std::shared_ptr<const UnitAllowance> parent_;
  mutable std::atomic<uint64_t> used_{0};
};

// spec: HOST-STEP-002(1), HOST-STEP-002(2)
// The current drive owns the meter. Shared VM helpers can use it through the
// scope installed for execution. Nested scopes suspend or redirect charging.
class Meter {
public:
  explicit Meter(ExecutionShare* share = nullptr, const UnitAllowance* allowance = nullptr)
      : share_(share), allowance_(allowance), reservation_(share ? share->reservation : nullptr) {}

  class Scope {
  public:
    explicit Scope(Meter* meter)
#ifdef RILL_VM_BENCHMARK_NO_C0
        : previous_(std::exchange(active_, meter && meter->allowance_ ? meter : nullptr)) {}
#else
        : previous_(std::exchange(active_, meter)) {}
#endif
    ~Scope() { active_ = previous_; }
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;

  private:
    Meter* previous_;
  };

  void debit(uint64_t units) {
    if (reservation_) [[unlikely]] reservation_->consume(units);
    used_ = saturatingAdd(used_, units);
  }
  uint64_t used() const { return used_; }

  static Meter* current() { return active_; }

  bool coversSince(uint64_t start) const {
    const auto pending = used_ - start;
    return pending <= remaining(share_) && (!allowance_ || allowance_->covers(pending));
  }

  // Publish each dispatched instruction or owed operation at its boundary.
  class Boundary {
  public:
    explicit Boundary(Meter* meter = current())
        : meter_(meter), before_(meter ? meter->used() : 0) {}
    ~Boundary() { finish(); }
    Boundary(const Boundary&) = delete;
    Boundary& operator=(const Boundary&) = delete;

    bool canDispatch() const {
      return !meter_ || ((!meter_->reservation_ || !meter_->reservation_->refused) &&
                         remaining(meter_->share_) != 0 &&
                         !(meter_->allowance_ && meter_->allowance_->exhausted()));
    }

    void finish() {
      if (auto* meter = std::exchange(meter_, nullptr)) {
        const auto units = meter->used() - before_;
        if (meter->share_)
          meter->share_->debit(units);
        if (meter->allowance_)
          meter->allowance_->debit(units);
      }
    }

  private:
    Meter* meter_;
    uint64_t before_;
  };

private:
  static inline thread_local Meter* active_ = nullptr;
  uint64_t used_ = 0;
  ExecutionShare* share_;
  const UnitAllowance* allowance_;
  WorkReservation* reservation_;
};

inline void work(uint64_t units) {
  if (auto* meter = Meter::current())
    meter->debit(units);
}

inline constexpr uint64_t allocationUnits = 8;
inline void allocated(uint64_t count = 1) {
  work(count > std::numeric_limits<uint64_t>::max() / allocationUnits
           ? std::numeric_limits<uint64_t>::max()
           : count * allocationUnits);
}

constexpr uint64_t blocks(uint64_t extent) {
  return extent / 16 + (extent % 16 != 0);
}

inline void copyBytes(uint64_t bytes) { work(blocks(bytes)); }

inline void copyBytes(void* destination, const void* source, std::size_t bytes) {
  PreparationWork::debit(bytes);
  if (bytes != 0)
    std::memmove(destination, source, bytes);
  copyBytes(bytes);
}

inline void fillCells(uint64_t cells, uint64_t width) { copyBytes(cells * width); }

template<class Cells>
void fillCells(Cells& cells, std::size_t count, const typename Cells::value_type& value, uint64_t width) {
  PreparationWork::debit(count * width);
  cells.assign(count, value);
  fillCells(count, width);
}

// One tally for a logical walk. Visits are accumulated locally so bytewise
// algorithms don't touch the drive counter for every byte. On early return
// or exception the destructor posts exactly the visited prefix.
class ScanTally {
public:
  ScanTally() = default;
  ~ScanTally() { work(blocks(visited_)); }
  ScanTally(const ScanTally&) = delete;
  ScanTally& operator=(const ScanTally&) = delete;

  void examine(uint64_t count = 1) { visited_ = saturatingAdd(visited_, count); }

private:
  uint64_t visited_ = 0;
};

inline void visitGraphNode() { work(1); }

inline int compareBytes(std::string_view left, std::string_view right,
                        ScanTally* shared = nullptr) {
  const auto size = std::min(left.size(), right.size());
  PreparationWork::debit(shared ? size : blocks(size));
  if (!Meter::current())
    return left.compare(right);
  ScanTally local;
  auto& scan = shared ? *shared : local;
  for (std::size_t index = 0; index < size; ++index) {
    scan.examine();
    const auto a = static_cast<unsigned char>(left[index]);
    const auto b = static_cast<unsigned char>(right[index]);
    if (a != b)
      return a < b ? -1 : 1;
  }
  return left.size() < right.size() ? -1 : left.size() > right.size() ? 1 : 0;
}

} // namespace caldril::vm::metering
