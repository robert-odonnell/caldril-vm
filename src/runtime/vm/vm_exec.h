// VM Execution Interface
//
// This file provides the main execution interface for the Caldril VM.
// It defines the entry point functions for executing bytecode and
// the result structures returned by execution.
//
// The VM supports multiple execution modes:
// - Single function execution
// - Module execution with entry function
// - Multi-module program execution
// - Configurable execution with custom VM settings

#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>
#include "common/base/trap_code.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_cell.h"
#include "runtime/vm/vm_config.h"
#include "runtime/vm/vm_step.h"

namespace caldril::vm {

class ServiceDirectory;
struct ServiceRequest;
struct SnapshotContext;
struct NativeDirectory;
struct NativeCallSequence;
struct NativeInstance;
class NativeInstances;

// VmStackFrame: Single frame in a stack trace
//
// Represents one function call in the call stack, used for
// error reporting and debugging.
struct VmStackFrame {
  uint16_t moduleIndex = 0;  // Index of the module containing this function
  uint16_t funcId = 0;       // Function index within the module
  uint32_t pc = 0;           // Program counter at this frame
  SourceSpan span{};         // Source location (if available)
  std::string funcName;      // Function name (for debugging)
  // Where the frame resumes. A stopped session fills this; for a caller it is
  // the instruction after the call, which is what a debugger runs a frame out
  // to. A trap's frames leave it zero: a trapped frame resumes nowhere.
  uint32_t resumePc = 0;
};

// Coordinates in the loaded program, with an optional async continuation.
struct VmTrapFrame {
  uint16_t moduleIndex;
  uint16_t funcId;
  uint32_t pc;
  std::optional<uint32_t> resumePc;
};

struct VmAsyncTrapStack {
  std::vector<VmTrapFrame> frames;
  bool truncated = false;
};

// VmReportNote: one line a trap report prints after its stack.
//
// A task fault (VM-FIBER-011) says what became of it: "fiber 1
// faulted and was never joined", or "joined by fiber 0 at" the frame where the
// join met it, written as a stack line writes a frame.
struct VmReportNote {
  std::string text;
  std::optional<VmStackFrame> at;
};

// VmResourceUsage: what one run used (the Host ABI's accounting verb).
//
// The heap, live allocations, call depth and native calls are the root
// isolate's, counted as its budgets count them (logical bytes, VM-CAP-008);
// the isolates, fibers, queue capacity and in-flight requests are the root
// subtree's peaks, the resources rill_budget's first four fields limit.
struct VmResourceUsage {
  uint64_t peakHeapBytes = 0;
  uint64_t peakLiveAllocations = 0;
  uint64_t nativeCalls = 0;
  uint32_t peakCallDepth = 0;
  uint32_t peakIsolates = 0;
  uint32_t peakFibers = 0;
  uint32_t peakQueueCapacity = 0;
  uint32_t peakInflightRequests = 0;
};

// VmExecResult: Result of VM execution
//
// Contains information about the result of execution:
// - Whether a trap occurred
// - The trap code and message (if trapped)
// - The return value (if successful)
// - Full stack trace for error reporting
struct VmExecResult {
  bool trapped = false;           // True if execution resulted in a trap
  bool cancelled = false;         // Internal isolate cancellation completed
  TrapCode code = TrapCode::None;  // The trap code (if trapped)
  // A program code's display name when code is ProgramCode (// VM-TRAP-014(3)); empty for a catalogue code.
  std::string codeName;
  int32_t value = 0;              // Return value or trap payload
  std::string trapMsg;            // Human-readable trap message
  std::optional<SourceSpan> span; // Source location of trap (if available)
  std::vector<VmStackFrame> stack; // Full stack trace
  // Bounded causal stack when the fault crossed fibers. The legacy stack
  // above retains its original shape.
  std::shared_ptr<const VmAsyncTrapStack> asyncStack;
  std::optional<uint32_t> joined; // CONTRACT-HOST-015(4)
  // Lines the report prints after the stack (VM-FIBER-011).
  std::vector<VmReportNote> notes;
  // The entry's whole return cell; value is its low 32 bits.
  VmCell returnCell = 0;
  // When the entry returned a host object (a native interface instance): its
  // library, host id and interface runtime type, read before the heap is gone.
  bool hasHostResult = false;
  uint32_t hostResultLibrary = 0;
  uint64_t hostResultId = 0;
  uint32_t hostResultInterface = 0;
  std::shared_ptr<const NativeInstance> hostResultInstance;
  // What the run used, read before its isolate and heap are gone.
  VmResourceUsage usage;
  // A host allocation failure must be publishable without owning a message
  // or building a stack trace. Only static VM text can be stored here.
  std::string_view allocationFailure;
};

// VmHost: what an embedder provides to one execution
//
// Program output and every other world effect goes through a granted world
// service; the host has no other path into the program.
struct VmHost {
  std::function<void(const VmStepInfo&)> trace; // Observe instruction boundaries
  // World services the host provides (CONTRACT-WORLD-SERVICES). An isolate
  // reaches a service only through a grant; with no directory, every service
  // request traps PeerTerminated.
  std::shared_ptr<ServiceDirectory> services;
  // Host natives: what the host registered, whose finalisers
  // run when host objects die. Binding happens at load (bindNatives).
  std::shared_ptr<const NativeDirectory> natives;
  // The Host ABI machine natives receive as rill_native_call_machine.
  const void* nativeMachine = nullptr;
  NativeCallSequence* nativeCalls = nullptr;
  // Child authority is separate from the root grants in the directory.
  ChildNativeGrants nativeGrants;
  std::shared_ptr<const NativeInstances> nativeInstances;
  bool deferServices = false;
};

// VmSlotKind: which of a stopped frame's two slot files a read names.
enum class VmSlotKind : uint8_t {
  Register,
  Local,
};

// VmSlotValue: one register or scalar local as a debugger sees it.
//
// bits is the raw cell; a 32-bit value occupies its low half. The type tag
// says how to read it, and hasType is false for a function whose module
// carries no slot typing.
struct VmSlotValue {
  VmValueType type{VmValueType::I32};
  bool hasType = false;
  int64_t bits = 0;
  // The slot's declared type, as the loader numbers types, and zero when the
  // module records none for it. A reference slot's handle is read through
  // this: it is what says a Handle holds a List rather than an Iterator.
  uint32_t typeId = 0;
};

// VmRefKind: what a handle points at, once a session has looked.
enum class VmRefKind : uint8_t {
  None,    // Not a reference, or the null handle
  String,
  Array,
  Object,
};

// VmValueInfo: what a stopped session can say about one handle.
//
// A dead handle — a collected slot, or one owned by a store that has exited —
// reports its kind and nothing else, which is what a debugger should show
// rather than a value that is no longer there.
struct VmValueInfo {
  VmRefKind kind{VmRefKind::None};
  bool alive = false;
  uint32_t typeId = 0;      // The object's class, or the array's element type
  std::string typeName;     // The loader's display name for it, when it has one
  uint32_t length = 0;      // String bytes, array elements, or readable fields
};

// VmFieldValue: one named part of an object, a record, or a struct.
// VmByteView: kind is INTRINSIC-013's, 0 for a buffer, whose elements are its
// bytes. A DataView's are the bytes it covers.
struct VmByteView {
  uint32_t kind = 0;
  uint32_t length = 0;  // Elements
  uint32_t offset = 0;  // Bytes into the buffer
};

enum class VmTaskKind : uint32_t { Running = 0, Completed = 1, Faulted = 2 };

struct VmTaskState {
  VmTaskKind kind{VmTaskKind::Running};
  int32_t payload = 0;  // What it threw, when that is a value
};

struct VmFieldValue {
  std::string name;  // Empty when the module names no field there
  VmSlotValue value;
};

// VmSession: explicit stepping interface (debugger-driven)
//
// A session owns the runtime state (fibers, scheduler queues, memory manager).
// Use step() for single-stepping (returns VmStepInfo with PC, span, etc.).
// Use run() to execute to completion (returns VmExecResult with trap info).
// How a budgeted drive left the machine (HOST-WASM-STEP).
enum class VmDriveState : uint8_t {
  // The budget ran out with work still runnable. Drive again when the host
  // is ready to.
  Runnable,

  // Nothing is runnable and nothing external is owed: the machine is waiting
  // on time. deadlineMs says when to come back, or -1 for no deadline.
  Idle,

  // Nothing is runnable because the machine is waiting on host work. A
  // service completion wakes it; driving again before one arrives does
  // nothing.
  Blocked,

  // The program ended. The outcome is in result().
  Exited,
  Exhausted,
};

// What one budgeted drive did.
struct VmDriveReport {
  VmDriveState state = VmDriveState::Runnable;

  // Units charged, across every isolate driven: each dispatch costs a unit
  // plus its work (HOST-STEP-002).
  uint64_t stepsUsed = 0;

  // Milliseconds until the earliest timer, when the state is Idle.
  int64_t deadlineMs = -1;

  // How many machine-driven isolates the drive advanced, not counting the
  // root.
  size_t isolatesDriven = 0;
};

class VmSession {
public:
  VmSession(const VmSession&) = delete;
  VmSession& operator=(const VmSession&) = delete;
  VmSession(VmSession&&) noexcept;
  VmSession& operator=(VmSession&&) noexcept;
  ~VmSession();

  const ServiceRequest* pendingService() const;
  bool completeService(int32_t error, std::vector<uint8_t> bytes);
  void saveImage(SnapshotContext& context, std::vector<uint8_t>& image);
  void loadImage(SnapshotContext& context, std::span<const uint8_t> image);

  // Create a new session for the given entry function.
  static VmSession create(const LoadedProgram& program, FuncRef entry,
                          const VmConfig& config = VmConfig{},
                          const VmHost& host = VmHost{});

  // Run only the initializer prefix with no host input. A refusal leaves
  // the program usable with its ordinary per-isolate initialization.
  static std::shared_ptr<const ModuleInitializationSnapshot> prepareInitialization(
      const LoadedProgram& program, FuncRef entry, uint32_t gcThreshold, std::string& refusal);

  // Execute exactly one instruction boundary on the next runnable fiber.
  // Returns Stepped for normal progress, or Yielded/Blocked/Finished/Faulted/Trapped.
  // The VmStepInfo out parameter contains PC, module, function, and source span.
  VmStepKind step(VmStepInfo& out);

  // Run at full interpreter speed until a breakpoint names the next
  // instruction boundary, the session has nothing runnable, or it ends.
  // A breakpoint stop reports Stepped with atBreakpoint set, and the named
  // instruction has not yet dispatched: it runs on the next step or resume.
  // With no breakpoints set, this runs the session to its outcome.
  VmStepKind resume(VmStepInfo& out);

  // Resume, stopping also where this fiber is about to run an instruction with
  // at most this many frames: after a call returned or threw, or after an
  // await. That stop reports atTarget. When the fiber ends first, the one that
  // waits for it stops as it goes on; with none waiting, whichever runs next.
  VmStepKind resumeTo(int32_t fiberId, std::size_t depth, VmStepInfo& out);

  // The boundaries a resume stops at. Editing the set between resumes takes
  // effect on the next one; it never changes what the program computes.
  VmBreakpoints& breakpoints();
  const VmBreakpoints& breakpoints() const;

  // Run until completion or trap.
  VmExecResult run();

  // Advance the machine until `budget` units are charged (HOST-STEP-002),
  // shared round-robin between the root and every isolate the host gave no
  // context of its own (HOST-WASM-STEP). Each dispatch costs a unit plus its
  // work, and an admitted instruction runs to completion, so a drive can pass
  // its budget. A budget of zero is treated as one unit, so a drive always
  // makes progress.
  VmDriveReport drive(uint64_t budget);

  // Poll outstanding work without admitting another instruction.
  VmDriveReport poll();

  // The outcome, once a drive has reported Exited.
  const VmExecResult* driveResult() const;
  // The terminal result with its host object noted; none before the end.
  std::optional<VmExecResult> driveResultWithHost();

  // What the session has used so far: its peaks, and the root isolate's
  // native calls. Valid at any point, and final once it has ended.
  VmResourceUsage resourceUsage() const;
  struct HeapProgress { uint64_t allocations, collections; };
  HeapProgress heapProgress() const;

  // --- Inspecting a stopped session (read-only) ---
  //
  // These report the fiber that last stopped. Frame 0 is the executing frame,
  // and every read returns false rather than reporting a value when the
  // session has never stopped or the index names no frame or slot.

  // Call depth of the fiber that last stopped.
  size_t frameCount() const;

  // One frame of the fiber that last stopped, innermost first.
  bool frame(size_t index, VmStackFrame& out) const;

  // How many registers or scalar locals a stopped frame holds.
  bool slotCount(size_t frameIndex, VmSlotKind kind, uint32_t& out) const;

  // One register or local of a stopped frame.
  bool slot(size_t frameIndex, VmSlotKind kind, uint32_t index, VmSlotValue& out) const;

  // --- Reading what a handle points at (read-only) ---
  //
  // A debugger holds a handle only because a slot reported one. These read
  // what it points at without running anything the program did not, and
  // without handing out an address: a nested reference comes back as another
  // handle, which is read the same way.

  // What the handle points at, and whether it is still there.
  bool valueInfo(int32_t handle, VmValueInfo& out) const;

  // A string's bytes, from `offset`, at most `limit` of them. `total` reports
  // the whole length, so a caller that truncates knows it did. The bytes are
  // the program's own UTF-8 and are not validated here.
  bool stringBytes(int32_t handle, uint32_t offset, uint32_t limit, std::string& out,
                   uint32_t& total) const;

  // One element of an array, typed by the array's element type.
  bool arrayElement(int32_t handle, uint32_t index, VmSlotValue& out) const;

  // One field of a heap object, by the class layout's field order.
  bool objectField(int32_t handle, uint32_t index, VmFieldValue& out) const;

  // The fiber whose await, or whose call that has not awaited yet, waits for
  // this one; -1 when none does. False for an id that names no fiber.
  bool awaitingFiber(int32_t fiberId, int32_t& out) const;

  // Read this fiber's frames until the session next stops. False for a fiber
  // that has none.
  bool inspectFiber(int32_t fiberId);

  // Whether the task a fiber runs has ended, and what it threw.
  bool taskState(int32_t fiberId, VmTaskState& out) const;

  // VM-FIBER-006(7). The receipt belongs to the object, independently of its worker.
  bool taskObject(int32_t handle, VmTaskState& out, VmSlotValue& result) const;

  // The value in a scalar's box, and a bigint's decimal digits. Each is false
  // for a handle to anything else.
  bool unbox(int32_t handle, VmSlotValue& out) const;
  bool bigIntText(int32_t handle, std::string& out) const;

  // A buffer or a view of one, and one of its elements: a double, or 64 bits
  // for the bigint kinds. Each is false for a handle to anything else, and the
  // second past the end.
  bool byteView(int32_t handle, VmByteView& out) const;
  bool byteElement(int32_t handle, uint32_t index, VmSlotValue& out) const;

  // The state object a module's initializer published in this isolate, or 0
  // when it has none yet. False for an index that names no module.
  bool moduleState(uint32_t moduleIndex, int32_t& out) const;

  // The loader's display name for a type, or an empty string for a type the
  // program does not number.
  std::string typeName(uint32_t typeId) const;

private:
  VmDriveReport driveAtMost(uint64_t slice, bool* lifecycleChanged = nullptr);
  struct State;
  std::unique_ptr<State> state_;
  explicit VmSession(std::unique_ptr<State> state);
};

// Execute a single function with the default configuration
// Uses default VM settings (GC memory manager, etc.)
VmExecResult exec(const VmFunction& fn, const VmHost& host = VmHost{});

// Execute a module's entry function with the default configuration
// module: Module containing the function to execute
// entryFunc: Index of the function to call
VmExecResult exec(const ModuleImage& module, uint16_t entryFunc, const VmHost& host = VmHost{});

// Execute a multi-module program with the default configuration
// program: Loaded program with all linked modules
// entry: Reference to the entry function (module index + function index)
VmExecResult exec(const LoadedProgram& program, FuncRef entry, const VmHost& host = VmHost{});

// Execute a single function with custom configuration
// config: VM configuration (memory mode, GC threshold, etc.)
VmExecResult exec(const VmFunction& fn, const VmConfig& config, const VmHost& host = VmHost{});

// Execute a module's entry function with custom configuration
VmExecResult exec(const ModuleImage& module, uint16_t entryFunc, const VmConfig& config, const VmHost& host = VmHost{});

// Execute a multi-module program with custom configuration
VmExecResult exec(const LoadedProgram& program, FuncRef entry, const VmConfig& config, const VmHost& host = VmHost{});

// Format a trap result as a human-readable string
// Includes the trap message, stack trace, and source locations
// sources: Optional source manager for file/line/column information
std::string formatTrap(const LoadedProgram& program, const VmExecResult& result, const SourceManager* sources = nullptr);

} // namespace caldril::vm
