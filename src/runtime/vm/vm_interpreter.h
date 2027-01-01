// VM Interpreter
//
// This file provides the interface to the VM's fiber-based interpreter.
// The interpreter executes VM bytecode using a cooperative fiber model,
// allowing for concurrent execution of lightweight fibers.
//
// Key concepts:
// - Fiber: Lightweight coroutine with its own call stack
// - Fiber scheduler: Manages fiber execution and scheduling
// - Interpreter context: Contains all runtime state for execution

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
#include "common/base/trap_code.h"
#include "common/source/source_manager.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/memory/memory_manager.h"
#include "runtime/vm/memory/root_set.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_config.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/vm_unwind.h"
#include "runtime/vm/vm_step.h"

namespace caldril::vm {

class IMemoryManager;
class Isolate;
class IsolateRegistry;
struct VmHost;
//struct LoadedProgram;

// InterpreterContext: All state needed for fiber execution
//
// This structure bundles together all the context needed by the interpreter
// to run fibers. It's passed to runFiber() and contains references to:
// - The loaded program and entry module/function
// - Memory manager and GC root builder
// - Runtime host and debug hooks
// - Fiber management (fibers, run queue, cancel slots)
struct InterpreterContext {
  const LoadedProgram& program;    // Loaded program with all modules
  const ModuleImage& entryModule;  // Module containing the entry function
  const VmFunction& entryFn;       // Entry function to execute
  IMemoryManager& memory;          // Memory manager for allocations
  std::function<RootSetView()> buildRoots; // Function to build GC root set
  const VmHost& host;              // Host callbacks (print, etc.)
  Isolate& isolate;                // Isolate owning this scheduler and its ports
  std::shared_ptr<IsolateRegistry> isolates; // Execution-scoped supervision/routing
  // The dispatch allowance for a debugger step or a counted fiber slice.
  uint64_t stepBudget = 0;
  VmStepInfo* stepOut = nullptr;         // Optional step snapshot for the next instruction
  // Boundaries a debugger-driven resume stops at, or null when a run answers
  // to nothing but its own outcome. Checking costs the run nothing when the
  // set is empty, and a hit stops before the named instruction dispatches.
  const VmBreakpoints* breakpoints = nullptr;
  FiberTable& fibers; // All active fibers
  std::vector<CancelSlot>& cancelSlots;       // Cancellation tracking
  ReadyQueue& runQueue;             // Runnable fiber IDs
  bool countedDrive = false;             // Includes a probe with no credits left
  metering::Meter* executionMeter = nullptr;
  bool preparingInitializers = false;
  std::vector<int32_t>* schedulerFaults = nullptr;
};

// Run a single fiber until it yields, blocks, finishes, faults, or traps
//
// This is the core execution function. It interprets bytecode instructions
// in the context of the given fiber, modifying the fiber's state as it goes.
//
// Parameters:
//   fiber: The fiber to execute (modified by execution)
//   ctx: Interpreter context with all runtime state
//
// Returns:
//   FiberRunResult indicating why the fiber stopped and any error information
FiberRunResult runFiber(Fiber& fiber, InterpreterContext& ctx);

} // namespace caldril::vm
