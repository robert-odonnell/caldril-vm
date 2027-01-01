#pragma once

#include <cstdint>
#include <utility>

namespace caldril::vm {

// Only the private probe installs this scope. Exhaustion leaves the probe
// immediately, even inside a walk or inside a guest catch/finally region.
struct PreparationWorkExhausted {};

class PreparationWork {
public:
  static constexpr uint64_t limit = 1'048'576;

  PreparationWork() : previous_(std::exchange(active_, this)) {}
  ~PreparationWork() { active_ = previous_; }
  PreparationWork(const PreparationWork&) = delete;
  PreparationWork& operator=(const PreparationWork&) = delete;

  static void check(uint64_t units) {
    if (active_ && units > active_->remaining_)
      throw PreparationWorkExhausted{};
  }

  // spec: CONTRACT-HOST-012(1)
  static void debit(uint64_t units) {
    if (active_) {
      if (units > active_->remaining_)
        throw PreparationWorkExhausted{};
      active_->remaining_ -= units;
    }
  }

private:
  static inline thread_local PreparationWork* active_ = nullptr;
  uint64_t remaining_ = limit;
  PreparationWork* previous_;
};

} // namespace caldril::vm
