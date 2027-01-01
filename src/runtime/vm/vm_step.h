// VM Stepping Interface
//
// The VM's debugger/tracer support is built around explicit stepping.
// A caller can repeatedly call step() to execute instruction boundaries
// without installing heavyweight per-instruction hooks.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <optional>
#include <unordered_set>

#include "common/source/source_manager.h"

namespace caldril::vm {

// VmStepKind: result category from a single step.
enum class VmStepKind : uint8_t {
  Stepped,
  Yielded,
  Blocked,
  Finished,
  Faulted,
  Trapped,
};

// VmStepInfo: lightweight snapshot of the current instruction boundary.
//
// opcode is the raw opcode value (matches vm::Op underlying value).
struct VmStepInfo {
  uint16_t moduleIndex = 0;
  uint16_t funcId = 0;
  uint32_t pc = 0;
  uint16_t opcode = 0;
  std::optional<SourceSpan> span;
  // The fiber whose boundary this is, and whether a resume stopped here
  // because a breakpoint names it rather than because the step budget ran out.
  int32_t fiberId = 0;
  bool atBreakpoint = false;
  bool atTarget = false;  // It stopped where resumeTo asked
  // Call depth of the stopped fiber, counting the executing frame. A source
  // stepper compares depths to tell a call from a return.
  uint32_t frameDepth = 0;
};

// VmBreakpoints: instruction boundaries a resumed run stops at.
//
// A breakpoint names one boundary — a module's load index, the function's
// index within that module, and a program counter. A run stops immediately
// before the named instruction dispatches, so a breakpoint stop reports the
// same state stepping to that boundary would have reported.
// spec: VM-DIAG-010(1)
class VmBreakpoints {
public:
  // Where one resume also stops: the named fiber about to run an instruction
  // with at most this many frames. -1 is any fiber.
  struct Target {
    int32_t fiber = -1;
    std::size_t depth = 0;

    bool reached(int32_t runningFiber, std::size_t frames) const {
      return (fiber == -1 || fiber == runningFiber) && frames <= depth;
    }
  };
  std::optional<Target> target;

  bool empty() const { return positions.empty() && !target; }
  std::size_t size() const { return positions.size(); }

  void add(uint16_t moduleIndex, uint16_t funcId, uint32_t pc) {
    positions.insert(key(moduleIndex, funcId, pc));
  }

  bool remove(uint16_t moduleIndex, uint16_t funcId, uint32_t pc) {
    return positions.erase(key(moduleIndex, funcId, pc)) != 0;
  }

  bool contains(uint16_t moduleIndex, uint16_t funcId, uint32_t pc) const {
    return positions.count(key(moduleIndex, funcId, pc)) != 0;
  }

  void clear() { positions.clear(); }

private:
  static uint64_t key(uint16_t moduleIndex, uint16_t funcId, uint32_t pc) {
    return (static_cast<uint64_t>(moduleIndex) << 48) |
           (static_cast<uint64_t>(funcId) << 32) | pc;
  }

  std::unordered_set<uint64_t> positions;
};

} // namespace caldril::vm
