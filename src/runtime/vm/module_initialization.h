#pragma once

// Module initialization and per-isolate module state.
//
// A module that carries MODULE_INIT (RMOD-SECTIONS-008)
// has one initializer and one state object per isolate. The loader links the
// program's initialization order from the modules' declared dependencies and
// refuses a cycle, or two effectful modules the order leaves unordered
// (VM-LOAD-018). Fresh initialization runs in that order above the entry
// frame. A compatible prepared isolate copies the result of that sequence
// (VM-EXEC-016, VM-ISO-011).

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "runtime/vm/module_image.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/vm_cell.h"

namespace caldril::vm {

class Isolate;
class IMemoryManager;
struct Fiber;
struct DecodedInst;

struct ModuleInitializationSnapshot {
  uint64_t units;
  uint32_t gcThreshold;
  const VmFunction& entryFunction;
  GcMemoryManager::InitializationHeap heap;
  ModuleStateTable moduleStates;
  uint64_t nextFrameId;
  std::optional<std::string> pendingThrowMessage;
  VmCell pendingThrowPayload;
  uint64_t heapBytes;
  uint64_t peakHeapBytes;
  uint64_t requiredHeapBytes;
  uint64_t largestAllocation;
  uint64_t liveAllocations;
  uint64_t peakLiveAllocations;
  uint32_t peakDepth;
};

// A non-guest exception ends the probe before an ineligible instruction
// dispatches, even when the guest has catch/finally handlers.
struct InitializationRefusal {
  std::string reason;
};
void checkInitializationInstruction(const DecodedInst& inst, std::string_view function,
                                    uint32_t pc);

// Install only on a pristine heap, above an unstarted entry. When the caller
// already set up the first initializer frame, this replaces that frame.
bool restoreModuleInitialization(const ModuleInitializationSnapshot& snapshot,
                                 uint32_t gcThreshold, const VmFunction& entryFunction,
                                 Isolate& isolate, Fiber& fiber,
                                 IMemoryManager& memory);

// Links every image's MODULE_INIT into `out`: the state classes' runtime
// types and the initialization order. Runs once every type is linked.
bool linkModuleInitialization(const std::vector<ModuleImage>& images, LoadedProgram& out,
                              std::string* error);

// The local memory of the initializer at this position in the linked order.
// A position with no initializer contributes zero bytes to the charge.

// Pushes the program's first module initializer above `fiber`'s entry frame,
// and resets the isolate's module state. Does nothing for a program with no
// initializers. Throws TrapException when the frame cannot be built.
void beginModuleInitialization(const LoadedProgram& program, Isolate& isolate, Fiber& fiber,
                               IMemoryManager& memory);

// RET of a module initializer's frame: requires the module's state to be
// published, pops the frame without delivering a value, and pushes the next
// initializer, if any. Throws TrapException at `pc` otherwise.
void finishModuleInitializer(const LoadedProgram& program, Isolate& isolate, Fiber& fiber,
                             IMemoryManager& memory, uint32_t pc);

} // namespace caldril::vm
