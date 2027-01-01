// VM Internal Execution Structures
//
// This file defines internal structures and forward declarations used by
// the VM interpreter. It contains the CallFrame structure (the core runtime
// state for each function call) and forward declarations for helper functions.
//
// This is a private header - only included by VM implementation files.

#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>
#include "common/base/trap_code.h"
#include "runtime/vm/vm_cell.h"
#include "runtime/vm/vm_opcodes.h"
#include "common/source/source_manager.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/memory/memory_manager.h"
#include "runtime/vm/memory/root_set.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_config.h"
#include "runtime/vm/vm_fibers.h"
#include "runtime/vm/vm_traps.h"

namespace caldril::vm {

struct VmHost;
struct UnwindContext;

// === Forward declarations for helper functions (vm_exec_helpers.cpp) ===

// Look up the source span for a given PC in a function
// Returns nullptr if no span information is available
const SourceSpan* lookupSpan(const VmFunction& fn, uint32_t pc);

// The heap behind the interface: GcMemoryManager is the only implementation,
// which IMemoryManager's private constructor enforces.
inline GcMemoryManager& heapOf(IMemoryManager& memory) {
  return static_cast<GcMemoryManager&>(memory);
}

// Object field access helpers

// Get the layout for a type's fields, validating the type ID
inline bool getFieldLayout(const LoadedProgram& program, uint32_t typeId,
                    const VmModule::VmClassLayout*& outLayout, HandleError& err) {
  if (typeId >= program.classLayouts.size() || !program.classLayouts[typeId].isValid) {
    err = {TrapCode::TypeMismatch, "invalid object type"};
    return false;
  }
  outLayout = &program.classLayouts[typeId];
  return true;
}

inline uint32_t objectFieldExactType(const LoadedProgram& program,
                                     uint32_t objectTypeId,
                                     uint16_t fieldIndex) {
  if (objectTypeId >= program.classLayouts.size() ||
      objectTypeId >= program.runtimeClasses.size()) {
    return 0;
  }
  const auto& layout = program.classLayouts[objectTypeId];
  const auto& runtimeClass = program.runtimeClasses[objectTypeId];
  if (!layout.isValid || !runtimeClass.isValid || fieldIndex >= layout.fieldCount)
    return 0;
  const auto offset = static_cast<uint32_t>(
      layout.payloadSlot(fieldIndex) * sizeof(int32_t));
  for (const auto& field : runtimeClass.fields) {
    metering::visitGraphNode();
    if (field.offset == offset)
      return field.typeId;
  }
  return 0;
}

// Validate that a field index is within bounds for the type
inline bool checkFieldIndex(uint16_t fieldIndex, uint16_t fieldCount, HandleError& err) {
  if (fieldIndex >= fieldCount) {
    err = {TrapCode::BadFieldIndex, "invalid field index"};
    return false;
  }
  return true;
}

// Array access helpers

// Get a read-only view of an array from an encoded handle value
inline bool getArrayView(IMemoryManager* memory, int32_t value, IMemoryManager::ArrayView& arr,
                  HandleError& err) {
  uint32_t handle = 0;
  if (!parseArrayHandle(value, handle, err))
    return false;
  if (!heapOf(*memory).tryGetArray(handle, arr) || !arr.items) {
    err = {TrapCode::InvalidHandle, "invalid array handle"};
    return false;
  }
  return true;
}

// Get a mutable view of an array from an encoded handle value
inline bool getArrayViewMut(IMemoryManager* memory, int32_t value, IMemoryManager::ArrayViewMut& arr,
                     HandleError& err) {
  uint32_t handle = 0;
  if (!parseArrayHandle(value, handle, err))
    return false;
  if (!heapOf(*memory).tryGetArrayMut(handle, arr) || !arr.items) {
    err = {TrapCode::InvalidHandle, "invalid array handle"};
    return false;
  }
  return true;
}

inline bool resolveObjectFieldSlot(const LoadedProgram& program, IMemoryManager* memory,
                            int32_t value, uint16_t fieldIndex,
                            IMemoryManager::ObjectView& obj,
                            std::size_t& slot, HandleError& err) {
  uint32_t handle = 0;
  if (!parseObjectHandle(value, handle, err))
    return false;
  if (!heapOf(*memory).tryGetObject(handle, obj)) {
    err = {TrapCode::InvalidHandle, "invalid object handle"};
    return false;
  }
  const VmModule::VmClassLayout* layout = nullptr;
  if (!getFieldLayout(program, obj.typeId, layout, err))
    return false;
  if (!checkFieldIndex(fieldIndex, layout->fieldCount, err))
    return false;
  slot = layout->payloadSlot(fieldIndex);
  if (!obj.fields || slot >= obj.fields->size()) {
    err = {TrapCode::InvalidHandle, "invalid object handle"};
    return false;
  }
  return true;
}

inline bool resolveObjectFieldSlotMut(const LoadedProgram& program, IMemoryManager* memory,
                               int32_t value, uint16_t fieldIndex,
                               IMemoryManager::ObjectViewMut& obj,
                               std::size_t& slot, HandleError& err) {
  uint32_t handle = 0;
  if (!parseObjectHandle(value, handle, err))
    return false;
  if (!heapOf(*memory).tryGetObjectMut(handle, obj)) {
    err = {TrapCode::InvalidHandle, "invalid object handle"};
    return false;
  }
  const VmModule::VmClassLayout* layout = nullptr;
  if (!getFieldLayout(program, obj.typeId, layout, err))
    return false;
  if (!checkFieldIndex(fieldIndex, layout->fieldCount, err))
    return false;
  slot = layout->payloadSlot(fieldIndex);
  if (!obj.fields || slot >= obj.fields->size()) {
    err = {TrapCode::InvalidHandle, "invalid object handle"};
    return false;
  }
  return true;
}

// Get a string view from a handle value
// Returns false if the handle is invalid or not a string
bool getStringView(IMemoryManager* memory, int32_t value, std::string_view& out,
                   HandleError& err);

// The same, with the string's cached text shape
bool getStringText(IMemoryManager* memory, int32_t value, std::string_view& out,
                   utf8::TextFacts& facts, HandleError& err);

// The string as UTF-16 units (utf16_text.h), from an encoded handle value
bool getStringUnits(IMemoryManager* memory, int32_t value, utf16::Text& out, HandleError& err);

// Validate and convert array range parameters (offset, count) to indices
// Returns false if the range is invalid
bool validateArrayRange(const ArrayStorage& items, int32_t offset, int32_t count,
                        std::size_t& offsetIndex, std::size_t& countIndex,
                        HandleError& err);

// The kind of an array's elements, worked out from their type.
IMemoryManager::ElementKind classifyElement(const LoadedProgram& program, uint32_t elementTypeId);

// The same, kept by the array after its first element access.
template <class View>
IMemoryManager::ElementKind elementKind(const LoadedProgram& program, const View& array) {
  if (*array.elementKind == IMemoryManager::ElementKind::Unknown)
    *array.elementKind = classifyElement(program, array.elemTypeId);
  return *array.elementKind;
}

// A class-element array accepts null, instances of its element class and subclasses.
bool checkArrayElementClass(const LoadedProgram& program, IMemoryManager& memory,
                            uint32_t elementTypeId, int32_t value, HandleError& err);

bool storeArrayElement(const LoadedProgram& program, IMemoryManager& memory, const IMemoryManager::ArrayViewMut& array,
                       std::size_t index, uint64_t value, HandleError& error);

// A new box of a scalar under its type (VM-LAYOUT-006(1)). The caller collects when the box is reachable.
// Zero, and sets err, for a type that has no object form.
int32_t boxScalar(const LoadedProgram& program, IMemoryManager& memory, uint32_t typeId,
                  VmCell payload, HandleError& err);

// The elements of `values` as an array of the element type holds them: a reference as it is and a scalar in
// a box. False, and sets err, where one cannot be such an element.
bool convertElements(const LoadedProgram& program, IMemoryManager& memory, uint32_t elementTypeId,
                     const IMemoryManager::ArrayView& values, ArrayStorage& converted, HandleError& err);

// Whether a value may be written into a slot; false, and sets err, for a reference
// that names no live heap object.
bool checkReferenceWrite(IMemoryManager* memory, int32_t valueRef, bool fieldIsRef,
                       HandleError& err,
                       const LoadedProgram* program = nullptr,
                       uint32_t exactTypeId = 0);

// === Forward declaration for intrinsic handler (vm_exec_intrinsics.cpp) ===

// What a frame knows about exceptions: the ones its handlers caught and the
// finally bodies it is running.
struct FrameExceptions {
  struct UnwindState {
    bool active = false;       // Is exception unwinding in progress?
    uint32_t resumePc = 0;      // PC to resume at after unwinding
    bool resumeIsThrow = false; // Was the original exception a throw?
    uint32_t originPc = 0;       // Where the exception originated
    uint32_t boundaryPc = 0;     // Entry boundary of the active finally body
    uint16_t skipRegion = 0;     // Try region index being skipped
    bool hasSkipRegion = false;
  } unwind;
  struct SuspendedUnwind {
    UnwindState state;
    std::optional<VmException> exception;
    std::optional<VmException> caughtAtEntry;
  };
  std::optional<VmException> unwindException;
  std::optional<VmException> unwindCaughtAtEntry;
  std::vector<SuspendedUnwind> unwindStack;
  std::optional<VmException> caught; // The exception the innermost running handler caught
  std::unordered_map<uint32_t, VmException> caughtByHandler;

  void enterFinally(UnwindState next, std::optional<VmException> exception) {
    if (unwind.active)
      unwindStack.push_back(SuspendedUnwind{
          unwind,
          std::move(unwindException),
          std::move(unwindCaughtAtEntry)});
    next.active = true;
    unwind = next;
    unwindException = std::move(exception);
    unwindCaughtAtEntry = caught;
  }

  bool leaveFinally(UnwindState& completed, std::optional<VmException>& exception) {
    if (!unwind.active)
      return false;
    completed = unwind;
    exception = std::move(unwindException);
    caught = unwindCaughtAtEntry;
    restoreSuspendedUnwind();
    return true;
  }

  void abandonFinally() {
    if (unwind.active) {
      caught = unwindCaughtAtEntry;
      restoreSuspendedUnwind();
    }
  }

private:
  void restoreSuspendedUnwind() {
    if (unwindStack.empty()) {
      unwind = {};
      unwindException.reset();
      unwindCaughtAtEntry.reset();
      return;
    }
    auto& suspended = unwindStack.back();
    unwind = suspended.state;
    unwindException = std::move(suspended.exception);
    unwindCaughtAtEntry = std::move(suspended.caughtAtEntry);
    unwindStack.pop_back();
  }
};

// The heap bytes one frame has charged, returned when the frame goes. The
// frame's fiber keeps the budget alive (Fiber::frameBudget).
class FrameCharge {
public:
  FrameCharge() = default;
  FrameCharge(FrameCharge&& other) noexcept
      : budget_(std::exchange(other.budget_, nullptr)), bytes_(std::exchange(other.bytes_, 0)) {}
  FrameCharge& operator=(FrameCharge&& other) noexcept {
    std::swap(budget_, other.budget_);
    std::swap(bytes_, other.bytes_);
    return *this;
  }
  ~FrameCharge() { if (budget_) budget_->release(bytes_); }

  void open(AllocationBudget& budget, uint64_t bytes) {
    budget.charge(bytes);
    budget_ = &budget;
    bytes_ = bytes;
  }
  // Throws, with nothing charged, if the budget refuses the bytes.
  void add(uint64_t bytes) {
    budget_->charge(bytes);
    bytes_ += bytes;
  }
  // The caller accounts for `bytes` of this charge from here on.
  void hand(uint64_t bytes) { bytes_ -= bytes; }
  uint64_t bytes() const { return bytes_; }

private:
  AllocationBudget* budget_ = nullptr;
  uint64_t bytes_ = 0;
};

// CallFrame: Represents a single function call on the call stack
//
// This is the core runtime structure for each active function call.
// It contains all the state needed by the interpreter to execute
// the function and handle exceptions.
struct CallFrame {
#ifdef RILL_VM_PROFILE_DISPATCH
  bool profiled = false;
#endif
  uint64_t frameId = 0;        // Fiber-local and never reused
  uint16_t moduleIndex = 0;    // Which module this function belongs to
  uint16_t funcId = 0;         // Function index within the module
  uint32_t pc = 0;              // Current program counter (bytecode offset)
  uint32_t returnPc = 0;       // PC to return to after this function returns
  uint32_t lastPc = 0;          // Last executed PC (for error reporting)
  bool hasLastPc = false;
  // A module initializer the VM pushed above an isolate's entry frame
  // (VM-EXEC-016): its return delivers nothing to the
  // frame below, and an exception it does not handle ends the fiber there.
  bool moduleInitializer = false;
  // Kept on the callee across fiber suspension. Void calls deliver no result.
  uint16_t resultRegister = 0;
  // The provider call publishes the receiver only after the constructor returns.
  int32_t providerReceiver = 0;
  // Only a successful return applies this, even after a suspension.
  LoadedProgram::Conversion resultConversion;

  using UnwindState = FrameExceptions::UnwindState;

  void enterFinally(UnwindState next, std::optional<VmException> exception) {
    exceptionState().enterFinally(next, std::move(exception));
  }
  bool leaveFinally(UnwindState& completed, std::optional<VmException>& exception) {
    return exceptions && exceptions->leaveFinally(completed, exception);
  }
  void abandonFinally() {
    if (exceptions) exceptions->abandonFinally();
  }
  bool finallyActive() const { return exceptions && exceptions->unwind.active; }
  // The exception the running catch handler caught, or null outside one.
  const VmException* caught() const {
    return exceptions && exceptions->caught ? &*exceptions->caught : nullptr;
  }
  FrameExceptions& exceptionState() {
    if (!exceptions) exceptions = std::make_unique<FrameExceptions>();
    return *exceptions;
  }

  // Null until the frame first catches or runs a finally: most calls never do.
  std::unique_ptr<FrameExceptions> exceptions;
  // On the fiber's register stack, the registers below the locals.
  CellStack::Lease cells;
  CellSpan regs;                // Register file for this function
  CellSpan locals;              // Local variable storage (register-sized)
  // The frame's storage (VM-EXEC-013).
  FrameCharge charge;
};

// `frame` is for `fiber`, which holds the budget for as long as its frames.
inline void initializeFrameStorage(Fiber& fiber, CallFrame& frame, const VmFunction& function,
                                   IMemoryManager& memory, uint32_t depth) {
  if (!fiber.frameBudget)
    fiber.frameBudget = memory.allocationBudget();
  auto* budget = fiber.frameBudget.get();
  if (depth > budget->limits.maxCallDepth)
    throw TrapException(0, TrapCode::BudgetExhausted, "call depth budget exhausted");
  budget->peakDepth = std::max(budget->peakDepth, depth);
  const uint64_t bytes = 256 + (static_cast<uint64_t>(function.regCount) +
      function.localCount) * 8;
  frame.charge.open(*budget, bytes);
  const std::size_t registers = function.regCount;
  const std::size_t cells = registers + function.localCount;
  PreparationWork::debit(cells * 8);
  frame.cells = fiber.cells.take(cells);
  std::fill_n(frame.cells.cells(), cells, VmCell{0});
  frame.regs = CellSpan(frame.cells.cells(), registers);
  frame.locals = CellSpan(frame.cells.cells() + registers, function.localCount);
  metering::fillCells(registers, 8);
  metering::fillCells(function.localCount, 8);
}

inline bool hasActiveFinally(const std::vector<CallFrame>& stack) {
  return std::any_of(
      stack.begin(), stack.end(),
      [](const CallFrame& frame) { return frame.finallyActive(); });
}

// execIntrinsic: Execute an intrinsic instruction
//
// Returns:
// - std::nullopt if the intrinsic was handled normally (execution continues)
// - FiberRunResult if the intrinsic caused the fiber to stop
//   (yield, block, finish, trap, fault)
// Global variable for tracking iterator disposals
// Used by the foreach implementation to detect when iterators are disposed.
// Atomic: iterator-dispose intrinsics run concurrently on per-isolate threads
// within a single execution, so a plain int would be a data race.

} // namespace caldril::vm
