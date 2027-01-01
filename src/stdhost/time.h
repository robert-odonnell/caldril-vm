#pragma once

#include <cstdint>
#include <optional>

namespace caldril::host {

class Time {
public:
  int64_t nowMs() const;
  int64_t wallMs() const;
  void fixWallMs(int64_t ms) { fixedWall = ms; }

private:
  std::optional<int64_t> fixedWall;
};

} // namespace caldril::host
