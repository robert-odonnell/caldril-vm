// Time Functions
//
// Host clocks.

#include "stdhost/time.h"

#include <chrono>

namespace caldril::host {

// Milliseconds on steady_clock: monotonic, from an unspecified reference point
int64_t Time::nowMs() const {
  using clock = std::chrono::steady_clock;
  const auto now = clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

// spec: CONTRACT-SERVICE-004(5). Fixing a date leaves timers alone.
int64_t Time::wallMs() const {
  if (fixedWall)
    return *fixedWall;
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return std::chrono::floor<std::chrono::milliseconds>(now).count();
}

} // namespace caldril::host
