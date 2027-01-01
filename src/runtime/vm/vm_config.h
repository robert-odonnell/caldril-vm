// VM Configuration
//
// This file defines the configuration options for the Caldril VM.
// These settings control GC, verification behavior,
// and runtime safety features.

#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>
#include "runtime/vm/grants.h"
#include "runtime/vm/shutdown.h"

namespace caldril::vm {

struct LoadedProgram;
struct VmExecResult;
class IExecutionContexts;

// CONTRACT-HOST-015: execution-scoped host observer, shared by all isolates.
struct TrapStream {
  void (*write)(void*, const char*, size_t) = nullptr;
  void* userdata = nullptr;

  void report(const LoadedProgram* program, const VmExecResult& result,
              uint32_t isolate, uint32_t parent = 0) const noexcept;
};
namespace metering { class ExecutionShare; }

// VM configuration structure
//
// This structure contains all configurable options for the VM.
// Create a VmConfig instance and pass it to exec() to customize VM behavior.
constexpr uint32_t kDefaultGcAllocThreshold = 2048;

// How often a running fiber re-reads its isolate's cancellation flag
// (VM-FIBER-010). A fiber that yields is flagged by the scheduler instead, so
// this only bounds how long a busy loop runs past a cancellation request.
constexpr uint32_t kCancelPollInstructions = 1024;

struct VmConfig {
  // spec: VM-GC-003(2). Allocations between collections, exactly. 0 leaves
  // the choice to the heap: it asks every kDefaultGcAllocThreshold
  // allocations, and collects once the heap has grown enough to pay for it.
  uint32_t gcAllocThreshold = 0;

  // World authority bound to the root isolate before it starts (VM-CAP-001).
  // Empty by default: a root without grants is computation-only.
  std::vector<ServiceGrant> rootGrants;

  // spec: TS-TEXT-009. What fixes the run's random numbers. There is no default:
  // without one, a program that asks for a random number traps.
  std::optional<uint64_t> randomSeed;

  // Limits for the root isolate's subtree (VM-CAP-006).
  BudgetLimits rootBudget; // VM-EXEC-013: includes the maximum call depth.

  // Lets the host stop the execution from another thread; optional.
  std::shared_ptr<ShutdownSignal> shutdown;

  // Where this execution's isolates run. Null means one OS thread each,
  // where the platform has threads to give (HOST-NATIVE-002). A host that
  // owns the only thread supplies a machine-driven provider instead
  // (HOST-WASM-STEP).
  std::shared_ptr<IExecutionContexts> contexts;
  std::shared_ptr<metering::ExecutionShare> stepShare;
  TrapStream trapStream;
};

} // namespace caldril::vm
