#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "runtime/vm/vm_cell.h"

#include "common/base/trap_code.h"
#include "runtime/vm/memory/root_set.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_fibers.h"

namespace caldril::vm {

class IMemoryManager;
class Isolate;
class IsolateRegistry;
struct LoadedProgram;
struct ModuleImage;
struct VmFunction;
struct VmHost;
struct CallFrame;
struct UnwindContext;
struct CancelSlot;
struct VmException;

// A view over argument registers for an intrinsic call.
struct IntrinsicArgs {
  uint16_t id = 0;
  uint16_t argCount = 0;
  uint32_t instPc = 0;

  const VmCell* regs = nullptr;  // r0.., at least argCount elements
  std::size_t regCount = 0;

  // Arguments are passed in r1..rN. r0 is reserved for the return value.
  // arg reads a 32-bit argument (a cell's low half); arg64 reads a whole cell.
  int32_t arg(uint16_t index) const { return cellI32(arg64(index)); }
  VmCell arg64(uint16_t index) const {
    const std::size_t regIndex = static_cast<std::size_t>(index) + 1;
    return (regs && regIndex < regCount) ? regs[regIndex] : 0;
  }
};

// Narrow value-oriented view used by most intrinsics.
struct ValueContext {
  IntrinsicArgs args{};

  const LoadedProgram& program;
  const ModuleImage& module;
  const VmFunction& fn;

  IMemoryManager& memory;
  const VmHost& host;
  Isolate& isolate;
  std::shared_ptr<IsolateRegistry> isolates;

  std::function<RootSetView()> buildRoots;

  // r0.. register file (for return value only; args use args.regs)
  VmCell* regs = nullptr;
  std::size_t regsCount = 0;

  // Returns true if argCount == expected.
  bool requireArgs(uint16_t expected) const {
    if (args.argCount != expected)
      return false;
    // Must have r0 + expected arg regs.
    return regs && regsCount > static_cast<std::size_t>(expected);
  }

  // Read argument i from r{i}.
  int32_t arg(uint16_t index) const { return args.arg(index); }
  VmCell arg64(uint16_t index) const { return args.arg64(index); }

  // Set the intrinsic result into r0.
  bool setResult(int32_t value) { return setResult64(value); }
  bool setResult64(VmCell value) {
    if (!regs || regsCount == 0)
      return false;
    regs[0] = value;
    return true;
  }
};

// runFiber owns one initially empty result for the drive. Continue leaves it
// untouched. Stop is terminal, so the writer never needs to reset it.
enum class [[nodiscard]] Step : uint8_t { Continue, Stop };

// Control-oriented view for intrinsics that affect scheduling, traps, etc.
struct ControlContext {
  FiberRunResult& driveResult;
  Fiber& fiber;
  CallFrame& frame;

  const ModuleImage& module;
  const VmFunction& fn;
  uint32_t instPc = 0;

  std::function<Step(int32_t)> finish;
  std::function<Step(VmExecResult)> fault;

  UnwindContext& unwind;

  FiberTable& fibers;
  std::vector<CancelSlot>& cancelSlots;
  ReadyQueue& runQueue;
};

} // namespace caldril::vm
