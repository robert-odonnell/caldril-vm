// VM Exception Unwinding
//
// This file provides functions for handling exception unwinding in the VM.
// When a trap or exception occurs, the VM must unwind the call stack to find
// an appropriate exception handler (catch or finally block).
//
// Key concepts:
// - Handler search: Finding the appropriate handler for a given exception
// - Stack unwinding: Popping call frames until a handler is found
// - Finally blocks: Special handlers that always execute, even on exceptions
// - Unwind state: Tracks the current unwinding operation

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <vector>
#include "common/base/trap_code.h"
#include "common/source/source_manager.h"
#include "runtime/vm/vm_decode.h"
#include "runtime/vm/vm_opcodes.h"

namespace caldril::vm {

// Forward declarations
struct CallFrame;
struct Fiber;
struct LoadedProgram;
struct ModuleImage;
struct VmFunction;

// HandlerMatch: Result of searching for an exception handler
//
// Returned by findHandler() to indicate whether a handler was found
// and which handler should be invoked.
struct HandlerMatch {
  VmFunction::VmHandler handler{};  // The handler to invoke
  uint16_t regionIndex = 0;         // Index of the try region
  bool found = false;               // Whether a handler was found
};

// Forward declarations
struct LoadedProgram;
struct CallFrame;
struct ModuleImage;

// Helper for interpreter operations (module lookup, trapping)
// This is implemented in vm_interpreter.cpp
struct InterpreterRunner {
  virtual ~InterpreterRunner() = default;
  virtual const ModuleImage* moduleForFrame(const CallFrame& frame) const = 0;
  virtual VmExecResult trapAt(uint32_t pc, TrapCode code, std::string reason) const = 0;
  // An unhandled exception's report (VM-TRAP-008): its raise site first,
  // then the frames of the stack where the search ended, the raising frame
  // included once, whichever frame ran the rethrow.
  virtual VmExecResult unhandledAt(const VmException& exception, std::string reason) const = 0;
  virtual std::string unhandledReason(uint32_t code) const = 0;
};

// UnwindContext: Context passed to unwind functions
//
// Bundles together all state needed for stack unwinding:
// - The loaded program and entry point
// - The call stack to unwind
// - The pending exception
// - Runner for module lookup and trapping
struct UnwindContext {
  const LoadedProgram& program;     // Program with type info
  const ModuleImage& entryModule;   // Entry module for execution
  const VmFunction& entryFn;        // Entry function
  std::vector<CallFrame>& stack;    // Call stack to unwind
  std::optional<VmException>& pending; // Exception being handled
  uint32_t entryPc;                 // PC where unwinding started
  const InterpreterRunner* runner;  // Runner for operations
};

// Find an exception handler for the given PC and trap code
//
// Searches the function's handler table for a handler that:
// 1. Covers the current PC (within the handler's try region)
// 2. Matches the trap code (for catch blocks) or is a finally block
//
// Parameters:
//   fn: The function to search for handlers
//   pc: Current program counter
//   code: The runtime code (a catalogue ordinal or a program code's id)
//   unwind: Current unwind state for finally handling
//
// Returns:
//   HandlerMatch with the handler to invoke, or found=false if no handler
HandlerMatch findHandler(const VmFunction& fn, uint32_t pc, uint32_t code,
                        bool catchable,
                        const CallFrame::UnwindState& unwind);

// Unwind the stack starting from a given frame, searching for an exception handler
//
// This function performs the core unwinding logic:
// 1. Starting from the specified frame, searches for a handler
// 2. If found, updates the stack to resume at the handler
// 3. If not found, continues to the next frame
// 4. If no handler is found in any frame, returns an error result
//
// Parameters:
//   frameIndex: Index of the frame to start unwinding from
//   pc: Program counter where the exception occurred
//   unwind: Current unwind state
//   ctx: Unwind context with all necessary callbacks
//
// Returns:
//   std::nullopt if a handler was found and execution should continue
//   VmExecResult if the exception was unhandled and execution should trap
std::optional<VmExecResult> unwindFrom(std::size_t frameIndex, uint32_t pc,
                                       CallFrame::UnwindState unwind,
                                       UnwindContext& ctx);

} // namespace caldril::vm
