#pragma once

#ifdef RILL_VM_PROFILE_DISPATCH
#include "runtime/vm/vm_opcodes.h"
#include <chrono>
#include <cstdio>
#include <map>
#include <string>

namespace caldril::vm {
struct DispatchProfile {
  using Clock = std::chrono::steady_clock;
  struct Counts {
    long long dispatches{}, entries{};
  };
  struct Timing {
    long long count{}, observe{}, resolve{}, decode{}, coverage{}, body{};
  };
  Timing ops[256]{};
  std::map<std::string, Counts> functions;

  ~DispatchProfile() {
    for (unsigned i = 0; i < 256; ++i) {
      const auto& t = ops[i];
      if (t.count)
        std::fprintf(stderr, "OP %s %lld %lld %lld %lld %lld %lld\n",
                     opName(static_cast<Op>(i)), t.count, t.observe, t.resolve,
                     t.decode, t.coverage, t.body);
    }
    for (const auto& [name, counts] : functions)
      std::fprintf(stderr, "FN %lld %lld %s\n", counts.dispatches, counts.entries, name.c_str());
  }

  static long long now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        Clock::now().time_since_epoch()).count();
  }
};
inline thread_local DispatchProfile dispatchProfile;
} // namespace caldril::vm
#define RILL_MARK(name) const auto name = DispatchProfile::now()
#else
#define RILL_MARK(name) ((void)0)
#endif
