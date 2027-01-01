#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>

namespace caldril::vm {
// Only the engine knows the exact module byte identities and total step allowance.
// Run IDs, attempts, persistent clocks and storage belong to the host.
const char* machineImageBuild() noexcept;

struct SnapshotContext {
  std::span<const std::array<uint8_t, 32>> modules;
  uint64_t stepLimit;
  uint64_t steps;
  uint64_t requestId;
  size_t maxBytes;
};

struct ImageError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

} // namespace caldril::vm
