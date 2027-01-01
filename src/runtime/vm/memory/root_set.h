// Root Set for Garbage Collection
//
// This file defines the root set view structure used by the garbage collector
// to identify all reachable objects during the mark phase. The root set consists
// of all stack frames, each containing registers and local variables that may
// reference heap objects.
//
// The GC uses this structure to:
// 1. Find all objects directly referenced from the stack
// 2. Recursively mark all objects transitively reachable from those roots
// 3. Reclaim any objects not marked as reachable
//
// This design allows the GC to work with the VM's call stack without
// coupling the GC implementation to the interpreter's internal structures.

#pragma once
#include <vector>
#include "runtime/vm/cell_stack.h"
#include "runtime/vm/work_meter.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/preparation_work.h"
#include "runtime/vm/vm_cell.h"

namespace caldril::vm {

// Root set view passed to garbage collector
//
// This structure provides a read-only view of all GC roots, allowing the
// garbage collector to mark all reachable objects. It contains references
// to the loaded program (for type information) and all active stack frames.
struct RootSetView {
  // The loaded program containing class layout information
  // Required for determining which fields are references during marking
  const LoadedProgram* program = nullptr;

  // View of a single stack frame for GC purposes
  //
  // The frame contains registers and local variables that may hold
  // references to heap objects. The GC needs to traverse these to
  // find all live objects.
  struct FrameView {
    // The function being executed (provides type information for locals/regs)
    const VmFunction* fn = nullptr;

    // Register file - may contain references to heap objects
    CellView regs;

    // Local variables - may contain references to heap objects
    CellView locals;
  };

  // All active stack frames in the call stack
  // The GC must scan all frames to find all reachable objects
  std::vector<FrameView> frames;

  // Isolate-owned values whose lifetime extends beyond their initializer frame.
  std::vector<int32_t> retainedReferences;

  // Untyped scheduler-held cells: pin identity without tracing scalar payloads.
  std::vector<int32_t> opaqueIdentities;
};

} // namespace caldril::vm
