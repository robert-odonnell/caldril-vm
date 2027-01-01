#pragma once

// spec: TS-TEXT-009. The numbers of Math.random, which are fixed by the seed
// alone: xoshiro256** (Blackman and Vigna), whose state is the first four
// outputs of splitmix64 from the seed. All of it is 64-bit integer arithmetic,
// so every build of the VM gives the same numbers. They are not for secrets:
// a few of them give away all that follow.

#include <array>
#include <bit>
#include <cstdint>

namespace caldril::vm {

class RandomNumbers {
  friend class MachineImage;
public:
  explicit constexpr RandomNumbers(uint64_t seed) : seeds_(seed) {
    for (auto& word : state_)
      word = nextSeed();
  }

  // In [0, 1), a multiple of 2^-53: the high 53 bits of the next output.
  constexpr double next() {
    return static_cast<double>(nextBits() >> 11) * 0x1p-53;
  }

  constexpr uint64_t nextBits() {
    const auto result = std::rotl(state_[1] * 5, 7) * 9;
    const auto shifted = state_[1] << 17;
    state_[2] ^= state_[0];
    state_[3] ^= state_[1];
    state_[1] ^= state_[2];
    state_[0] ^= state_[3];
    state_[2] ^= shifted;
    state_[3] = std::rotl(state_[3], 45);
    return result;
  }

  // The seed of the next isolate this one starts: the fifth output of its
  // splitmix64 for the first, and so on. It depends on the seed and on how
  // many were started before, not on time or on the numbers drawn.
  constexpr uint64_t nextSeed() {
    seeds_ += 0x9e3779b97f4a7c15;
    auto mixed = seeds_;
    mixed = (mixed ^ (mixed >> 30)) * 0xbf58476d1ce4e5b9;
    mixed = (mixed ^ (mixed >> 27)) * 0x94d049bb133111eb;
    return mixed ^ (mixed >> 31);
  }

private:
  uint64_t seeds_;
  std::array<uint64_t, 4> state_{};
};

} // namespace caldril::vm
