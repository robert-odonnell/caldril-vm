// VM Execution Engine
//
// This file implements the bytecode execution engine for the Caldril VM.
// It provides the main exec() function that interprets bytecode instructions,
// manages memory and garbage collection, and handles runtime errors (traps).
//
// The VM is a stack-based virtual machine with:
// - Registers for local values and expression evaluation
// - Call stack for function calls and exception handling
// - Memory management with optional garbage collection
// - Support for objects, arrays, strings, and tokens

#include "runtime/vm/vm_exec.h"
#include "runtime/vm/machine_image.h"
#include "runtime/vm/floating_point.h"
#include "runtime/vm/natives/natives.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/fiber_wait_index.h"
#include "runtime/vm/module_initialization.h"
#include "runtime/vm/preparation_work.h"
#include "runtime/vm/vm_interpreter.h"
#include "runtime/vm/vm_unwind.h"
#include "runtime/vm/vm_fibers.h"
#include "runtime/vm/memory/memory_manager.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/isolate/execution_context.h"
#include "runtime/vm/isolate/budget.h"
#include "runtime/vm/memory/allocation_budget.h"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <limits>
#include <memory>
#include <mutex>
#include <iostream>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>
#include "runtime/vm/exception_roots.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/memory/root_set.h"
#include "runtime/vm/vm_decode.h"
#include "runtime/vm/vm_opcodes.h"

namespace caldril::vm {

namespace {

// Completed results and every exception payload a fiber holds outlive their
// typed frame (exception_roots.h, VM-GC-007(3)). Only a positive value can
// name a heap slot (VM-VAL-003(1)), so a finished fiber's zero result costs
// a collection nothing.
void appendFiberIdentities(const Fiber& fiber, RootSetView& roots) {
  appendFiberRoots(fiber, roots);
}

class RegisteredExecutionIsolate {
public:
  // VM-MACH-002(1): a trap-only session owns no execution isolate.
  RegisteredExecutionIsolate() = default;

  // spec: VM-MACH-004(1)
  explicit RegisteredExecutionIsolate(const VmConfig& config) {
    isolates = std::make_shared<IsolateRegistry>(config.stepShare, config.trapStream);
    id = isolates->createIsolate();
    owner = isolates->get(id);
    if (owner) {
      // Isolate IDs are local to a registry. Give each machine its own
      // default provider so concurrent blocking runs can both spawn ID 2.
      owner->setExecutionContexts(config.contexts ? config.contexts : makeThreadExecutionContexts());
      owner->setStepShare(config.stepShare);
    }
  }

  RegisteredExecutionIsolate(const RegisteredExecutionIsolate&) = delete;
  RegisteredExecutionIsolate& operator=(const RegisteredExecutionIsolate&) = delete;

  // spec: VM-MACH-005(3)
  ~RegisteredExecutionIsolate() {
    if (isolates)
      isolates->shutdown();
  }

  bool valid() const { return owner != nullptr; }
  Isolate& get() const { return *owner; }
  const std::shared_ptr<Isolate>& shared() const { return owner; }
  const std::shared_ptr<IsolateRegistry>& registry() const { return isolates; }

private:
  std::shared_ptr<IsolateRegistry> isolates;
  IsolateId id = kInvalidIsolateId;
  std::shared_ptr<Isolate> owner;
};

// Attaches the root isolate to the host's shutdown signal for one run.
// spec: VM-MACH-008(2)
class ShutdownAttachment {
public:
  ShutdownAttachment(std::shared_ptr<ShutdownSignal> signal,
                     const RegisteredExecutionIsolate& execution)
      : signal(std::move(signal)) {
    if (this->signal)
      this->signal->attach(execution.shared(), execution.registry());
  }
  ~ShutdownAttachment() {
    if (signal)
      signal->detach();
  }

  ShutdownAttachment(const ShutdownAttachment&) = delete;
  ShutdownAttachment& operator=(const ShutdownAttachment&) = delete;

private:
  std::shared_ptr<ShutdownSignal> signal;
};

} // namespace

// The host binds the root isolate's grants and budget before it runs
// (VM-CAP-001, VM-CAP-006); spawned children receive theirs from a manifest.
// What a run used, read from the root isolate's heap budget and subtree
// budget while both still exist (rill_machine_accounting).
static VmResourceUsage resourceUsageOf(const IMemoryManager& memory, const Isolate& root) {
  const auto narrow = [](uint64_t value) {
    return static_cast<uint32_t>(std::min<uint64_t>(value, UINT32_MAX));
  };
  VmResourceUsage usage;
  if (const auto budget = memory.allocationBudget()) {
    std::lock_guard lock(budget->mutex);
    usage.peakHeapBytes = budget->peak;
    usage.peakLiveAllocations = budget->peakLiveAllocations;
    usage.nativeCalls = budget->nativeCalls;
    usage.peakCallDepth = budget->peakDepth;
  }
  if (const auto& node = root.budget()) {
    usage.peakIsolates = narrow(node->peak(BudgetResource::Isolates));
    usage.peakFibers = narrow(node->peak(BudgetResource::Fibers));
    usage.peakQueueCapacity = narrow(node->peak(BudgetResource::QueueCapacity));
    usage.peakInflightRequests = narrow(node->peak(BudgetResource::InflightRequests));
  }
  return usage;
}

static bool bindRootAuthority(Isolate& root, const VmConfig& config) {
  root.seedRandom(config.randomSeed);
  return root.bindAuthority(config.rootGrants, std::make_shared<Budget>(nullptr, config.rootBudget));
}

// Public API: Execute a single function with default config
VmExecResult exec(const VmFunction& fn, const VmHost& host) {
  VmConfig config;
  return exec(fn, config, host);
}

// Public API: Execute a module's entry function with default config
VmExecResult exec(const ModuleImage& module, uint16_t entryFunc, const VmHost& host) {
  VmConfig config;
  return exec(module, entryFunc, config, host);
}

// Public API: Execute a loaded program's entry function with default config
VmExecResult exec(const LoadedProgram& program, FuncRef entry, const VmHost& host) {
  VmConfig config;
  return exec(program, entry, config, host);
}

// Core execution implementation: Execute a single function with specified config
VmExecResult exec(const VmFunction& fn, const VmConfig& config, const VmHost& host) {
  ModuleImage module;
  module.stringPool.push_back("<module>");
  module.moduleNameSid = 0;
  module.functions.push_back(fn);
  std::vector<ModuleImage> images;
  images.push_back(module);
  LoadedProgram program;
  std::string loadError;
  if (!loadProgram(images, program, &loadError)) {
    VmExecResult result;
    result.trapped = true;
    result.code = TrapCode::InvalidEntry;
    result.trapMsg = "vm.trap: " + loadError + " at pc=0x0000";
    return result;
  }
  return exec(program, FuncRef{0, 0}, config, host);
}

// Core execution implementation: Execute a module's entry function
// spec: VM-MACH-001(2)
VmExecResult exec(const ModuleImage& module, uint16_t entryFunc, const VmConfig& config,
                  const VmHost& host) {
  if (entryFunc >= module.functions.size()) {
    VmExecResult result;
    result.trapped = true;
    result.code = TrapCode::InvalidEntry;
    result.trapMsg = "vm.trap: invalid entry function at pc=0x0000";
    return result;
  }
  std::vector<ModuleImage> images;
  images.push_back(module);
  LoadedProgram program;
  std::string loadError;
  if (!loadProgram(images, program, &loadError)) {
    VmExecResult result;
    result.trapped = true;
    result.code = TrapCode::InvalidEntry;
    result.trapMsg = "vm.trap: " + loadError + " at pc=0x0000";
    return result;
  }
  return exec(program, FuncRef{0, entryFunc}, config, host);
}

// Main VM interpreter: Execute a loaded program starting from the entry function
// This is the core execution loop that interprets bytecode instructions
namespace {

// Direct C++ execution has no Host ABI machine. Admit its own sequence at
// execution setup when it has a native directory.
void admitDirectNativeCalls(VmHost& host, NativeCallSequence& sequence) {
  if (!host.natives || host.nativeCalls)
    return;
  sequence.generation = nextNativeMachineGeneration();
  if (!sequence.generation)
    throw TrapException(0, TrapCode::BudgetExhausted, "native machine generations exhausted");
  host.nativeCalls = &sequence;
}

}  // namespace

// spec: VM-MACH-001(1), VM-MACH-001(3)
VmExecResult exec(const LoadedProgram& program, FuncRef entry, const VmConfig& config,
                  const VmHost& suppliedHost) try {
  if (entry.moduleIndex >= program.modules.size() ||
      !program.modules[entry.moduleIndex].image ||
      entry.funcIndex >= program.modules[entry.moduleIndex].image->functions.size()) {
    VmExecResult result;
    result.trapped = true;
    result.code = TrapCode::InvalidEntry;
    result.trapMsg = "vm.trap: invalid entry function at pc=0x0000";
    config.trapStream.report(&program, result, kRootIsolateId);
    return result;
  }
  if (!hasCanonicalFloatingPointEnvironment())
    throw TrapException(0, TrapCode::FloatingPointEnvironment, kFloatingPointEntryError);
  const auto& entryModule = *program.modules[entry.moduleIndex].image;
  const auto& entryFn = entryModule.functions[entry.funcIndex];
  NativeCallSequence nativeCalls;
  VmHost directHost;
  const auto* host = &suppliedHost;
  if (suppliedHost.natives && !suppliedHost.nativeCalls) {
    // Keep the caller's trace callable, including any state it holds.
    if (suppliedHost.trace)
      directHost.trace = std::cref(suppliedHost.trace);
    directHost.services = suppliedHost.services;
    directHost.natives = suppliedHost.natives;
    directHost.nativeMachine = suppliedHost.nativeMachine;
    directHost.nativeInstances = suppliedHost.nativeInstances;
    admitDirectNativeCalls(directHost, nativeCalls);
    host = &directHost;
  }

  RegisteredExecutionIsolate executionIsolate(config);
  if (!executionIsolate.valid()) {
    VmExecResult result;
    result.trapped = true;
    result.code = TrapCode::InvalidIntrinsic;
    result.trapMsg = "vm.trap: unable to register execution isolate at pc=0x0000";
    config.trapStream.report(&program, result, kRootIsolateId);
    return result;
  }
  if (!bindRootAuthority(executionIsolate.get(), config)) {
    VmExecResult result;
    result.trapped = true;
    result.code = TrapCode::BudgetExhausted;
    result.trapMsg = "vm.trap: root grants do not fit the authority table at pc=0x0000";
    config.trapStream.report(&program, result, kRootIsolateId);
    return result;
  }

  FiberTable fibers;
  auto mainFiber = std::make_unique<Fiber>();
  mainFiber->id = 0;
  mainFiber->status = FiberStatus::Runnable;
  auto memory = std::make_unique<GcMemoryManager>(config);
  memory->allocationBudget()->attach(executionIsolate.get().budget());
  CallFrame entryFrame{};
  entryFrame.moduleIndex = entry.moduleIndex;
  entryFrame.funcId = entry.funcIndex;
  entryFrame.pc = 0;
  entryFrame.returnPc = 0;
  entryFrame.lastPc = 0;
  entryFrame.hasLastPc = false;
  initializeFrameStorage(*mainFiber, entryFrame, entryFn, *memory, 1);

  mainFiber->stack.push_back(std::move(entryFrame));
  fibers.push_back(std::move(mainFiber));

  std::vector<CancelSlot> cancelSlots;
  cancelSlots.emplace_back();

  ReadyQueue runQueue;
  runQueue.addTask(0);

  if (host->natives) {
    memory->setHostObjectFinalizer(
        [natives = host->natives, instances = host->nativeInstances](uint32_t library, uint64_t id) {
          if (instances)
            instances->finalize(library, id);
          else
            natives->finalize(library, id);
        });
  }

  struct BuildRoots {
    const LoadedProgram& program;
    const FiberTable& fibers;
    const Isolate* isolate = nullptr;
    const FiberSchedulerState* scheduler = nullptr;

    RootSetView operator()() const {
      RootSetView roots;
      roots.program = &program;
      if (isolate) isolate->appendModuleStateRoots(roots.retainedReferences);
      scheduler->forEachRootedFiber(fibers, [&](const Fiber& fiber) {
        appendFiberIdentities(fiber, roots);
        for (const auto& frame : fiber.stack) {
          RootSetView::FrameView view{};
          if (frame.moduleIndex < program.modules.size()) {
            const auto* image = program.modules[frame.moduleIndex].image;
            if (image && frame.funcId < image->functions.size())
              view.fn = &image->functions[frame.funcId];
          }
          view.regs = frame.regs;
          view.locals = frame.locals;
          roots.frames.push_back(view);
        }
      });
      return roots;
    }
  };

  // The scheduler lists the fibers a root set reads (VM-FIBER-012(3)).
  FiberSchedulerState scheduler;
  BuildRoots buildRoots{program, fibers, &executionIsolate.get(), &scheduler};

  // Create store registry for arena/store management

  ShutdownAttachment shutdown(config.shutdown, executionIsolate);
  // The program's module initializers run first, above the entry frame
  // (VM-EXEC-016(1)).
  if (!program.initialized || host->trace || executionIsolate.get().isCancelRequested() ||
      !restoreModuleInitialization(*program.initialized, config.gcAllocThreshold, entryFn,
                                   executionIsolate.get(), *fibers[0], *memory))
    beginModuleInitialization(program, executionIsolate.get(), *fibers[0], *memory);
  auto result = scheduler.run(fibers, cancelSlots, runQueue, program, entryModule,
                              entryFn, *memory, buildRoots,
                              *host, executionIsolate.get(),
                              executionIsolate.registry());
  config.trapStream.report(&program, result, kRootIsolateId);
  noteHostResult(program, entry, *memory, result, host->nativeInstances.get());
  result.usage = resourceUsageOf(*memory, executionIsolate.get());
  return result;
} catch (const TrapException& failure) {
  VmExecResult result;
  result.trapped = true;
  result.code = failure.code;
  result.trapMsg = "vm.trap: " + failure.reason + " at pc=0x0000";
  config.trapStream.report(&program, result, kRootIsolateId);
  return result;
}



// --- VmSession: explicit stepping (debugger-driven) ---

struct VmSession::State {
  const LoadedProgram& program;
  FuncRef entry{};
  VmConfig config{};
  VmHost host{};
  NativeCallSequence nativeCalls;

  FiberTable fibers;
  std::vector<CancelSlot> cancelSlots;
  ReadyQueue runQueue;
  FiberSchedulerState scheduler;
  size_t nextDriveSlot = 0;
  bool driveExited = false;
  std::optional<VmExecResult> exhausted;
  std::optional<VmResourceUsage> retiredUsage;
  bool mayRestoreInitialization = false;

  uint64_t restoreInitialization(uint64_t slice) {
    if (!std::exchange(mayRestoreInitialization, false) ||
        std::min(slice, metering::remaining(config.stepShare.get())) < program.initialized->units ||
        executionIsolate.get().isCancelRequested())
      return 0;
    const auto& entryFn = program.modules[entry.moduleIndex].image->functions[entry.funcIndex];
    if (!restoreModuleInitialization(*program.initialized, config.gcAllocThreshold, entryFn,
                                     executionIsolate.get(), *fibers[0], *memory))
      return 0;
    if (config.stepShare) {
      if (auto* reservation = config.stepShare->reservation)
        reservation->consume(program.initialized->units);
      config.stepShare->debit(program.initialized->units);
    }
    return program.initialized->units;
  }

  std::unique_ptr<IMemoryManager> memory;
  std::set<int32_t> debugHandles;
  void pinDebugValue(const VmSlotValue& value) {
    // Raw transport/untyped cells can also expose reference bits.
    const auto handle = static_cast<int32_t>(value.bits);
    if (handle > 0 && debugHandles.insert(handle).second)
      memory->pinHandle(handle);
  }
  RegisteredExecutionIsolate executionIsolate;

  // The boundaries a resume stops at, and the fiber that last reported one:
  // every inspection verb reads that fiber's frames.
  VmBreakpoints breakpoints;
  int32_t stoppedFiberId = -1;

  // Deferred trap: set by create() for an invalid entry (surfaces InvalidEntry,
  // issue #2) or a failed isolate registration (surfaces InvalidIntrinsic,
  // issue #1). step()/run() report it before running the scheduler, matching
  // exec()'s synchronous guards.
  std::optional<VmExecResult> startupTrap;
  bool trapReported = false;

  // CONTRACT-HOST-015(5): report the root at the drive boundary that first
  // observes its terminal result, before publishing the machine's exit.
  void reportTrap(const VmExecResult* terminal) {
    if (terminal && terminal->trapped && !std::exchange(trapReported, true))
      config.trapStream.report(&program, *terminal, kRootIsolateId);
  }

  void failStartup(TrapCode code, std::string message) {
    startupTrap.emplace();
    startupTrap->trapped = true;
    startupTrap->code = code;
    startupTrap->trapMsg = std::move(message);
  }

  // A stepped machine can be asked to stop too. Declared last, so it lets go
  // of the host's signal before the isolate it would cancel goes away.
  std::optional<ShutdownAttachment> shutdown;

  State(const LoadedProgram& p, FuncRef e, const VmConfig& c, const VmHost& h)
    : program(p), entry(e), config(c), host(h), executionIsolate(c) {
    if (!executionIsolate.valid()) {
      failStartup(TrapCode::InvalidIntrinsic,
                  "vm.trap: unable to register execution isolate at pc=0x0000");
      return;
    }
    if (!bindRootAuthority(executionIsolate.get(), config)) {
      failStartup(TrapCode::BudgetExhausted,
                  "vm.trap: root grants do not fit the authority table at pc=0x0000");
      return;
    }
    admitDirectNativeCalls(host, nativeCalls);
    auto mainFiber = std::make_unique<Fiber>();
    mainFiber->id = 0;
    mainFiber->status = FiberStatus::Runnable;

    const auto& entryModule = *program.modules[entry.moduleIndex].image;
    const auto& entryFn = entryModule.functions[entry.funcIndex];

    auto heap = std::make_unique<GcMemoryManager>(config);
    auto* gc = heap.get();
    memory = std::move(heap);
    memory->allocationBudget()->attach(executionIsolate.get().budget());
    if (host.natives) {
      gc->setHostObjectFinalizer(
          [natives = host.natives, instances = host.nativeInstances](uint32_t library, uint64_t id) {
            if (instances)
              instances->finalize(library, id);
            else
              natives->finalize(library, id);
          });
    }
    CallFrame entryFrame{};
    entryFrame.moduleIndex = entry.moduleIndex;
    entryFrame.funcId = entry.funcIndex;
    entryFrame.pc = 0;
    entryFrame.returnPc = 0;
    entryFrame.lastPc = 0;
    entryFrame.hasLastPc = false;
    initializeFrameStorage(*mainFiber, entryFrame, entryFn, *memory, 1);

    mainFiber->stack.push_back(std::move(entryFrame));
    fibers.push_back(std::move(mainFiber));

    cancelSlots.emplace_back();
    runQueue.addTask(0);
  }

  // Trap-only session: reports a fixed trap on the first step()/run() and builds
  // no fiber, frame, or memory manager — safe even when the program is empty.
  State(const LoadedProgram& p, TrapStream stream, TrapCode code, std::string msg)
    : program(p) {
    config.trapStream = stream;
    failStartup(code, std::move(msg));
  }

  ~State() {
    for (const auto& fiber : fibers.live()) {
      if (fiber && fiber->serviceCall)
        fiber->serviceCall->end();
    }
  }

  ImageState imageState() {
    if (!host.deferServices || !memory || startupTrap || driveExited || !executionIsolate.valid() ||
        !config.stepShare || !debugHandles.empty() || host.trace || executionIsolate.get().isCancelRequested())
      throw ImageError("snapshot requires a deferred stepped machine");
    return {program, entry, config, host, executionIsolate.get(),
            static_cast<GcMemoryManager&>(*memory), fibers, cancelSlots, runQueue, scheduler,
            [this] { return buildRoots(); }};
  }

  RootSetView buildRoots(bool preparing = false) {
    RootSetView roots;
    roots.program = &program;
    if (executionIsolate.valid()) executionIsolate.get().appendModuleStateRoots(roots.retainedReferences);
    const auto append = [&](const Fiber& fiber) {
      appendFiberIdentities(fiber, roots);
      for (const auto& frame : fiber.stack) {
        RootSetView::FrameView view{};
        if (frame.moduleIndex < program.modules.size()) {
          const auto* image = program.modules[frame.moduleIndex].image;
          if (image && frame.funcId < image->functions.size())
            view.fn = &image->functions[frame.funcId];
        }
        view.regs = frame.regs;
        view.locals = frame.locals;
        roots.frames.push_back(view);
      }
    };
    if (preparing)
      append(*fibers[0]);
    else
      scheduler.forEachRootedFiber(fibers, append);
    return roots;
  }
};

VmSession::VmSession(std::unique_ptr<State> state) : state_(std::move(state)) {}

VmSession::VmSession(VmSession&& other) noexcept = default;
VmSession& VmSession::operator=(VmSession&& other) noexcept = default;
VmSession::~VmSession() = default;

// Only a deferred drive can transfer a held call. There is no outstanding host
// callback and therefore no process-local request handle to serialize or race.
const ServiceRequest* VmSession::pendingService() const {
  if (!state_ || !state_->host.deferServices || state_->driveExited)
    return nullptr;
  const ServiceRequest* found = nullptr;
  for (const auto& f : state_->fibers.live()) {
    if (!f || !f->serviceCall) continue;
    const auto& call = *f->serviceCall;
    if (found || !waitsOnService(*f) || !call.deferred || call.completed() || call.ended())
      return nullptr;
    found = &call.request();
  }
  return found;
}

bool VmSession::completeService(int32_t error, std::vector<uint8_t> bytes) {
  if (error < 0 || !pendingService()) return false;
  for (const auto& f : state_->fibers.live())
    if (f && f->serviceCall)
      return f->serviceCall->complete(error == 0 ? ServiceOutcome::Response : ServiceOutcome::ServiceError,
                                      error, std::move(bytes));
  return false;
}

void VmSession::saveImage(SnapshotContext& context, std::vector<uint8_t>& bytes) {
  if (!pendingService()) throw ImageError("pause requires exactly one pending service call");
  writeMachineImage(state_->imageState(), context, bytes);
}

void VmSession::loadImage(SnapshotContext& context, std::span<const uint8_t> bytes) {
  auto& s = *state_;
  auto state = s.imageState();
  s.mayRestoreInitialization = false;
  s.fibers = FiberTable{};
  s.cancelSlots.clear();
  s.runQueue = ReadyQueue{};
  readMachineImage(state, context, bytes);
  if (!pendingService()) throw ImageError("missing deferred service call");
}

// spec: VM-MACH-001(1), VM-MACH-001(3), VM-MACH-004(5)
VmSession VmSession::create(const LoadedProgram& program, FuncRef entry, const VmConfig& config, const VmHost& host) try {
  // Validate entry — mirror exec(): an out-of-range entry traps InvalidEntry on
  // the first step/run, and no session state is built from a placeholder entry
  // (which also avoids indexing modules[0] on an empty program).
  if (entry.moduleIndex >= program.modules.size() ||
      !program.modules[entry.moduleIndex].image ||
      entry.funcIndex >= program.modules[entry.moduleIndex].image->functions.size()) {
    return VmSession(std::make_unique<State>(
        program, config.trapStream, TrapCode::InvalidEntry,
        "vm.trap: invalid entry function at pc=0x0000"));
  }
  auto st = std::make_unique<State>(program, entry, config, host);
  if (!st->startupTrap) {
    beginModuleInitialization(st->program, st->executionIsolate.get(), *st->fibers[0], *st->memory);
    st->mayRestoreInitialization = program.initialized && !host.trace;
    // A run attaches the shutdown signal
    // for the length of the run; a session has no such moment, so it holds
    // the attachment for as long as it is steppable.
    st->shutdown.emplace(config.shutdown, st->executionIsolate);
  }
  return VmSession(std::move(st));
} catch (const TrapException& failure) {
  return VmSession(std::make_unique<State>(program, config.trapStream, failure.code,
      "vm.trap: " + failure.reason + " at pc=0x0000"));
}

// spec: CONTRACT-HOST-012(1)
std::shared_ptr<const ModuleInitializationSnapshot> VmSession::prepareInitialization(
    const LoadedProgram& program, FuncRef entry, uint32_t gcThreshold, std::string& refusal) try {
  if (program.initializationOrder.empty())
    return {};

  VmConfig config;
  config.gcAllocThreshold = gcThreshold;
  config.rootBudget.maxHeapBytes = 64u * 1024u * 1024u;
  InitializationAllocationChecks checks;
  auto probe = create(program, entry, config, {});
  auto& st = *probe.state_;
  if (st.startupTrap) {
    refusal = st.startupTrap->trapMsg;
    return {};
  }
  auto& isolate = st.executionIsolate.get();
  auto& fiber = *st.fibers[0];
  auto budget = st.memory->allocationBudget();
  budget->initializationChecks = &checks;
  const auto entryBytes = fiber.stack.front().charge.bytes();
  const auto firstInitializerBytes = fiber.stack.back().charge.bytes();
  const auto& entryModule = *program.modules[entry.moduleIndex].image;
  const auto& entryFn = entryModule.functions[entry.funcIndex];
  InterpreterContext ctx{program, entryModule, entryFn,
      *st.memory, [&] { return st.buildRoots(true); }, st.host, isolate,
      st.executionIsolate.registry(), PreparationWork::limit, nullptr, nullptr,
      st.fibers, st.cancelSlots, st.runQueue};
  ctx.countedDrive = true;
  ctx.preparingInitializers = true;
  metering::Meter meter;
  ctx.executionMeter = &meter;
  metering::Meter::Scope scope(&meter);
  // Stage the diagnostic before the work starts so the exhaustion path
  // publishes it with a no-throw swap.
  static_assert(PreparationWork::limit == 1'048'576);
  std::string workRefusal = "initialization exceeded the preparation work allowance of 1048576 units";
  PreparationWork work;
  try {
    const auto result = runFiber(fiber, ctx);
    if (result.stop != FiberStop::Stepped) {
      refusal = result.trap.trapMsg.empty()
          ? "initializer did not run to completion" : result.trap.trapMsg;
      return {};
    }
    if (fiber.stack.size() != 1 || meter.used() > PreparationWork::limit)
      throw PreparationWorkExhausted{};
  } catch (const PreparationWorkExhausted&) {
    refusal.swap(workRefusal);
    return {};
  }
  if (fiber.pending) {
    refusal = "initialization left an exception pending on the entry fiber";
    return {};
  }

  auto& heap = static_cast<GcMemoryManager&>(*st.memory);
  const auto stats = heap.stats();
  const uint64_t live = uint64_t{stats.liveStrings} + stats.liveArrays + stats.liveObjects;
  const auto heapBytes = stats.bytesStrings + stats.bytesArrays + stats.bytesObjects + 32 * live;
  if (budget->used != entryBytes + heapBytes || budget->liveAllocations != live) {
    refusal = "initialization retained an allocation outside the snapshot heap";
    return {};
  }
  return std::make_shared<const ModuleInitializationSnapshot>(ModuleInitializationSnapshot{
      meter.used(), gcThreshold, entryFn,
      heap.takeInitializationHeap(),
      std::move(isolate.moduleStates()),
      fiber.nextFrameId,
      std::move(fiber.pendingThrowMessage), fiber.pendingThrowPayload, heapBytes, budget->peak - entryBytes,
      std::max(checks.heapBytes, budget->peak) - entryBytes,
      std::max(checks.singleBytes, firstInitializerBytes), budget->liveAllocations,
      budget->peakLiveAllocations, budget->peakDepth});
} catch (const InitializationRefusal& failure) {
  refusal = failure.reason;
  return {};
}

// spec: VM-DIAG-002(1), VM-DIAG-002(3), VM-DIAG-010(5)
VmStepKind VmSession::step(VmStepInfo& out) {
  // A deferred trap (invalid entry or unregistered isolate) or a missing memory
  // manager cannot step; the precise trap code is delivered through run().
  if (!state_)
    return VmStepKind::Trapped;
  if (state_->startupTrap || !state_->memory) {
    state_->reportTrap(state_->startupTrap ? &*state_->startupTrap : nullptr);
    return VmStepKind::Trapped;
  }
  state_->mayRestoreInitialization = false;
  const auto& entryModule = *state_->program.modules[state_->entry.moduleIndex].image;
  const auto& entryFn = entryModule.functions[state_->entry.funcIndex];
  const auto rootsFn = [&]() { return state_->buildRoots(); };
  // A fresh snapshot: a drive that never reaches an instruction boundary
  // leaves frameDepth at zero rather than reporting a stale position.
  VmStepInfo snapshot;
  const auto kind = state_->scheduler.step(
      state_->fibers,
      state_->cancelSlots,
      state_->runQueue,
      state_->program,
      entryModule,
      entryFn,
      *state_->memory,
      rootsFn,
      state_->host,
      state_->executionIsolate.get(),
      state_->executionIsolate.registry(),
      snapshot);
  if (snapshot.frameDepth != 0)
    state_->stoppedFiberId = snapshot.fiberId;
  const auto* terminal = state_->scheduler.terminalResult();
  state_->reportTrap(terminal);
  out = snapshot;
  // A fiber that ends leaves the others to run: the session has not ended.
  return !terminal && (kind == VmStepKind::Finished || kind == VmStepKind::Faulted)
             ? VmStepKind::Yielded
             : kind;
}

namespace {

// A step kind that means this isolate has no more to do now.
bool stepIsTerminal(VmStepKind kind) {
  return kind == VmStepKind::Finished || kind == VmStepKind::Faulted ||
         kind == VmStepKind::Trapped;
}

} // namespace

VmDriveReport VmSession::drive(uint64_t budget) {
  if (!state_ || state_->startupTrap || state_->driveExited)
    return driveAtMost(0);
  const auto remaining = [&] { return metering::remaining(state_->config.stepShare.get()); };
  if (remaining() == 0)
    return poll();
  auto report = driveAtMost(std::min(std::max<uint64_t>(budget, 1), remaining()));
  if (report.state != VmDriveState::Exited && remaining() == 0) {
    auto settled = poll();
    settled.stepsUsed = metering::saturatingAdd(report.stepsUsed, settled.stepsUsed);
    settled.isolatesDriven = report.isolatesDriven;
    return settled;
  }
  return report;
}

VmDriveReport VmSession::poll() {
  bool changed;
  VmDriveReport report;
  uint64_t used = 0;
  do {
    changed = false;
    report = driveAtMost(0, &changed);
    // A completion is charged in the poll that completes it,
    // whichever of its rounds that was.
    used = metering::saturatingAdd(used, report.stepsUsed);
  } while (changed && report.state != VmDriveState::Exited);
  report.stepsUsed = used;
  if (state_ && !state_->driveExited && state_->config.stepShare &&
      state_->config.stepShare->remaining() == 0 &&
      (state_->exhausted || state_->scheduler.terminalResult() ||
       report.state == VmDriveState::Runnable)) {
    auto& registry = *state_->executionIsolate.registry();
    if (!state_->scheduler.terminalResult() && !state_->exhausted) {
      auto& result = state_->exhausted.emplace();
      result.trapped = true;
      result.code = TrapCode::BudgetExhausted;
      result.trapMsg = state_->config.stepShare->exhaustionMessage();
      state_->reportTrap(&result);
      for (const auto& fiber : state_->fibers.live()) {
        if (fiber)
          endServiceCall(state_->executionIsolate.get(), *fiber);
      }
    }
    // No more bytecode in the root's domain. A terminal root result wins
    // even if deferred cancellation could have kept executing with credit.
    for (const auto& isolate : registry.machineDriven())
      isolate->endMachineDrive();
    if (registry.cancelIndependent() || !registry.machineDriven().empty()) {
      report.state = VmDriveState::Blocked;
    } else {
      registry.refundIndependentStepShares();
      state_->driveExited = true;
      report.state = state_->exhausted ? VmDriveState::Exhausted : VmDriveState::Exited;
    }
  }
  return report;
}

VmDriveReport VmSession::driveAtMost(uint64_t slice, bool* lifecycleChanged) {
  VmDriveReport report;
  if (!state_) {
    report.state = VmDriveState::Exited;
    return report;
  }
  if (state_->driveExited) {
    report.state = state_->exhausted ? VmDriveState::Exhausted : VmDriveState::Exited;
    return report;
  }
  if (state_->startupTrap || !state_->memory) {
    state_->reportTrap(state_->startupTrap ? &*state_->startupTrap : nullptr);
    state_->driveExited = true;
    report.state = VmDriveState::Exited;
    return report;
  }

  // Every isolate the host gave nowhere to run is advanced here, so a child
  // that the root is waiting on can actually reach its own instructions.
  auto& registry = *state_->executionIsolate.registry();
  const auto* stepShare = state_->config.stepShare.get();
  auto driven = registry.machineDriven();
  const auto finishRoot = [&]() {
    state_->driveExited = !stepShare ||
        (!registry.cancelIndependent() && registry.machineDriven().empty());
    if (stepShare && state_->driveExited)
      registry.refundIndependentStepShares();
    report.state = state_->driveExited ? VmDriveState::Exited : VmDriveState::Blocked;
    return report;
  };

  // A native scope cancels and joins its children on exit. Drive their
  // cancellation cleanups under the same instruction budget as the root.
  if (state_->exhausted && driven.empty()) {
    report.state = VmDriveState::Blocked;
    return report;
  }
  const bool rootEnded = state_->scheduler.terminalResult() || state_->exhausted;
  if (rootEnded) {
    if (driven.empty()) {
      return finishRoot();
    }
    if (metering::remaining(stepShare) != 0) {
      for (const auto& isolate : driven)
        isolate->requestCancel();
    }
  }

  // The root and the children share the budget evenly, so one busy isolate
  // cannot starve the rest.
  const uint64_t shares = static_cast<uint64_t>(driven.size()) + (rootEnded ? 0 : 1);
  const uint64_t share = slice == 0 ? 0 : std::max<uint64_t>(1, slice / shares);

  bool anyRunnable = false;

  const auto& entryModule = *state_->program.modules[state_->entry.moduleIndex].image;
  const auto& entryFn = entryModule.functions[state_->entry.funcIndex];
  const auto rootsFn = [&]() { return state_->buildRoots(); };

  // Each fiber runs for as much of the share as is left, rather than one
  // boundary per scheduler turn: servicing the scheduler scans every fiber and
  // reads the clock, which at one boundary a turn cost the WebAssembly build
  // twenty times its interpreter's own time.
  const auto stepRoot = [&](uint64_t remaining, uint64_t& taken) {
    VmStepInfo snapshot;
    int32_t ranFiber = -1;
    const auto kind = state_->scheduler.step(state_->fibers, state_->cancelSlots, state_->runQueue,
        state_->program, entryModule, entryFn, *state_->memory, rootsFn,
        state_->host, state_->executionIsolate.get(), state_->executionIsolate.registry(),
        snapshot, remaining, &taken, &ranFiber);
    if (ranFiber >= 0)
      state_->stoppedFiberId = ranFiber;
    return kind;
  };

  // Usually every isolate gets its share. A budget smaller than the number
  // of isolates continues at the next slot on the following drive.
  const auto first = state_->nextDriveSlot % shares;
  for (size_t i = 0; i < shares; ++i) {
    const auto slot = (first + i) % shares;
    // A charge can overdraw a slice (HOST-STEP-002(2)), so the count can pass
    // the budget as well as reach it.
    if (slice > 0 && report.stepsUsed >= slice) {
      state_->nextDriveSlot = slot;
      report.state = VmDriveState::Runnable;
      return report;
    }
    const auto available = slice == 0 ? 0 : std::min({share, slice - report.stepsUsed, metering::remaining(stepShare)});
    if (slot == driven.size()) {
      uint64_t used = 0;
      const auto initializedUnits = available > 0 ? state_->restoreInitialization(available) : 0;
      const auto kind = state_->scheduler.driveSlice(available, used, stepRoot, initializedUnits);
      report.stepsUsed = metering::saturatingAdd(report.stepsUsed, used);
      if (stepIsTerminal(kind)) {
        const auto* terminal = state_->scheduler.terminalResult();
        state_->reportTrap(terminal);
        if (lifecycleChanged)
          *lifecycleChanged = true;
        // The root may have spawned since this drive's snapshot.
        if (terminal && !terminal->allocationFailure.empty() && !stepShare) {
          state_->driveExited = true;
          report.state = VmDriveState::Exited;
          return report;
        }
        if (registry.machineDriven().empty())
          return finishRoot();
        report.state = state_->driveExited ? VmDriveState::Exited : VmDriveState::Runnable;
        return report;
      }
      anyRunnable |= kind != VmStepKind::Blocked;
      continue;
    }
    const auto& isolate = driven[slot];
    if (!isolate->machineDriveStarted()) {
      const bool ready = isolate->beginMachineDrive();
      // Readiness itself settles the spawner's parked instruction, which
      // might already have been polled in this round.
      if (lifecycleChanged && (stepShare || !ready))
        *lifecycleChanged = true;
      if (!ready) {
        isolate->endMachineDrive();
        anyRunnable = true;
        continue;
      }
    }
    uint64_t used = 0;
    const auto kind = isolate->driveSlice(available, used);
    report.stepsUsed = metering::saturatingAdd(report.stepsUsed, used);
    ++report.isolatesDriven;
    if (stepIsTerminal(kind)) {
      isolate->endMachineDrive(&report.stepsUsed);  // May wake a joiner.
      if (lifecycleChanged)
        *lifecycleChanged = true;
    }
    anyRunnable |= kind != VmStepKind::Blocked;
  }
  state_->nextDriveSlot = 0;
  if (rootEnded && !state_->exhausted && registry.machineDriven().empty())
    return finishRoot();

  // A context can spawn and then park within one slice. A new deferred
  // child was absent from this slice's snapshot and still needs its turn.
  if (!anyRunnable) {
    const auto current = registry.machineDriven();
    anyRunnable = std::any_of(current.begin(), current.end(),
                              [](const auto& child) { return !child->machineDriveStarted(); });
  }
  if (anyRunnable) {
    report.state = VmDriveState::Runnable;
    return report;
  }

  // Nothing ran. Whether that is time or host work decides what the host
  // should do with the pause.
  report.deadlineMs = state_->scheduler.pendingTimeoutMs(state_->fibers);
  report.state = report.deadlineMs >= 0 ? VmDriveState::Idle : VmDriveState::Blocked;
  return report;
}

// spec: VM-MACH-009(1)
const VmExecResult* VmSession::driveResult() const {
  if (!state_ || !state_->driveExited)
    return nullptr;
  if (state_->exhausted)
    return &*state_->exhausted;
  return state_->startupTrap ? &*state_->startupTrap : state_->scheduler.terminalResult();
}

std::optional<VmExecResult> VmSession::driveResultWithHost() {
  const auto* terminal = driveResult();
  if (!terminal)
    return std::nullopt;
  auto result = *terminal;
  result.usage = resourceUsage();
  if (state_->host.nativeInstances)
    state_->executionIsolate.registry()->shutdown();
  if (!result.trapped && state_->memory)
    noteHostResult(state_->program, state_->entry, *state_->memory, result,
                   state_->host.nativeInstances.get());
  if (state_->host.nativeInstances) {
    state_->retiredUsage = result.usage;
    state_->memory.reset();
    state_->host.nativeInstances.reset();
  }
  return result;
}

VmResourceUsage VmSession::resourceUsage() const {
  if (state_ && state_->retiredUsage)
    return *state_->retiredUsage;
  if (!state_ || !state_->memory || !state_->executionIsolate.valid())
    return {};
  return resourceUsageOf(*state_->memory, state_->executionIsolate.get());
}

// spec: VM-DIAG-012(13)
VmStepKind VmSession::resumeTo(int32_t fiberId, std::size_t depth, VmStepInfo& out) {
  auto& target = breakpoints().target;
  target = {fiberId, depth};
  const auto* fiber = state_ ? indexedFiber(state_->fibers, fiberId) : nullptr;
  if (!fiber || fiber->status == FiberStatus::Finished || fiber->status == FiberStatus::Faulted)
    target = {-1, std::numeric_limits<std::size_t>::max()};
  const auto kind = resume(out);
  target.reset();
  return kind;
}

// spec: VM-DIAG-010(2), VM-DIAG-010(6)
VmStepKind VmSession::resume(VmStepInfo& out) {
  if (!state_)
    return VmStepKind::Trapped;
  if (state_->startupTrap || !state_->memory) {
    state_->reportTrap(state_->startupTrap ? &*state_->startupTrap : nullptr);
    return VmStepKind::Trapped;
  }
  state_->mayRestoreInitialization = false;
  const auto& entryModule = *state_->program.modules[state_->entry.moduleIndex].image;
  const auto& entryFn = entryModule.functions[state_->entry.funcIndex];
  const auto rootsFn = [&]() { return state_->buildRoots(); };
  VmStepInfo snapshot;
  const auto kind = state_->scheduler.resume(
      state_->fibers,
      state_->cancelSlots,
      state_->runQueue,
      state_->program,
      entryModule,
      entryFn,
      *state_->memory,
      rootsFn,
      state_->host,
      state_->executionIsolate.get(),
      state_->executionIsolate.registry(),
      state_->breakpoints,
      snapshot);
  if (snapshot.frameDepth != 0)
    state_->stoppedFiberId = snapshot.fiberId;
  state_->reportTrap(state_->scheduler.terminalResult());
  out = snapshot;
  return kind;
}

VmBreakpoints& VmSession::breakpoints() {
  // A trap-only session still answers, so a debugger can set breakpoints
  // before it learns the session cannot run.
  static VmBreakpoints unusable;
  return state_ ? state_->breakpoints : unusable;
}

const VmBreakpoints& VmSession::breakpoints() const {
  static const VmBreakpoints unusable;
  return state_ ? state_->breakpoints : unusable;
}

// --- Inspecting a stopped session ---
//
// Every verb reads the fiber that last reported an instruction boundary, and
// reports nothing at all rather than guessing when the session has not
// stopped, the fiber is gone, or an index names no frame or slot.

namespace {

// The frames of the fiber a session last stopped on, or null when there are
// none to read.
const std::vector<CallFrame>* stoppedStack(
    const FiberTable& fibers, int32_t fiberId) {
  if (fiberId < 0 || static_cast<std::size_t>(fiberId) >= fibers.size())
    return nullptr;
  const auto& fiber = fibers[static_cast<std::size_t>(fiberId)];
  if (!fiber || fiber->stack.empty())
    return nullptr;
  return &fiber->stack;
}

} // namespace

namespace {

// --- Reading values a stopped session can see ---
//
// These translate the loader's own metadata into what a debugger shows. None
// of them run program code or hand out an address: a reference comes back as
// the handle the program itself holds.

// The value kind a field of `storage` holds, given the type it was declared
// with. A reference's kind depends on what it points at, which is what tells
// a string field from an object field.
VmValueType fieldValueType(const LoadedProgram& program,
                           RmodCompilerValueKind storage, uint32_t typeId) {
  // A field typed by a class's type parameter holds a whole cell of whatever
  // type the class was constructed with.
  // An id of zero names no type, and a program need not have every type.
  if (typeId != 0 && (storage == RmodCompilerValueKind::Handle ||
                      storage == RmodCompilerValueKind::Reference)) {
    if (typeId == program.f64TypeId) return VmValueType::F64;
    if (typeId == program.i64TypeId) return VmValueType::I64;
    if (typeId == program.boolTypeId) return VmValueType::Bool;
    if (typeId == program.i32TypeId) return VmValueType::I32;
  }
  switch (storage) {
    case RmodCompilerValueKind::Bool: return VmValueType::Bool;
    case RmodCompilerValueKind::U8: return VmValueType::U8;
    case RmodCompilerValueKind::F32: return VmValueType::F32;
    case RmodCompilerValueKind::I64: return VmValueType::I64;
    case RmodCompilerValueKind::F64: return VmValueType::F64;
    case RmodCompilerValueKind::TypeWitness: return VmValueType::TypeId;
    case RmodCompilerValueKind::Capability: return VmValueType::Cap;
    case RmodCompilerValueKind::Handle: return VmValueType::Handle;
    case RmodCompilerValueKind::Reference:
      switch (runtimeTypeKind(program, typeId)) {
        case RuntimeTypeKind::String: return VmValueType::String;
        case RuntimeTypeKind::Array: return VmValueType::Array;
        case RuntimeTypeKind::Handle: return VmValueType::Handle;
        default: return VmValueType::Object;
      }
    case RmodCompilerValueKind::I32:
    case RmodCompilerValueKind::Address:  // no loaded module has one
      break;
  }
  return VmValueType::I32;
}

// A value slot read out of an object's or a struct's storage: 64-bit kinds
// take the field's slot and the one after it.
VmSlotValue fieldSlotValue(VmValueType type, uint32_t typeId, int64_t bits) {
  VmSlotValue value{};
  value.type = type;
  value.hasType = true;
  value.typeId = typeId;
  value.bits = bits;
  return value;
}

bool isWideType(VmValueType type) {
  return type == VmValueType::I64 || type == VmValueType::F64;
}

// The runtime type a function's slot was declared with, read back through the
// module's own type table. A stamped generic body has no record here and
// reports zero, which costs a type name and nothing else.
uint32_t declaredSlotType(const LoadedProgram& program, uint16_t moduleIndex,
                          uint16_t funcId, VmSlotKind kind, uint32_t index) {
  if (moduleIndex >= program.modules.size())
    return 0;
  const auto& loaded = program.modules[moduleIndex];
  const auto* image = loaded.image;
  if (!image || funcId >= image->rmodFunctions.size())
    return 0;
  const auto& frame = image->rmodFunctions[funcId].frame;
  const auto& slots = kind == VmSlotKind::Register ? frame.registers : frame.locals;
  if (index >= slots.size())
    return 0;
  const auto typeIndex = slots[index].semanticType.typeIndex;
  if (typeIndex >= loaded.rmodTypeRuntimeIds.size())
    return 0;
  return loaded.rmodTypeRuntimeIds[typeIndex];
}

}  // namespace

// The fields a constructed class inherits from a class that is not generic.
// The loader's record of the constructed class starts after them.
const ClassFieldTable* closedBaseFields(const LoadedProgram& program, uint32_t typeId) {
  while (typeId < program.runtimeClasses.size() && program.runtimeClasses[typeId].isValid)
    typeId = program.runtimeClasses[typeId].baseTypeId;
  return typeId != 0 && typeId < program.classFields.size() && program.classFields[typeId].isValid
             ? &program.classFields[typeId]
             : nullptr;
}

// spec: VM-DIAG-011(1)
VmSession::HeapProgress VmSession::heapProgress() const {
  if (!state_ || !state_->memory) return {};
  const auto& heap = static_cast<const GcMemoryManager&>(*state_->memory);
  return {heap.allocations(), heap.collections()};
}

size_t VmSession::frameCount() const {
  if (!state_)
    return 0;
  const auto* stack = stoppedStack(state_->fibers, state_->stoppedFiberId);
  return stack ? stack->size() : 0;
}

// spec: VM-DIAG-011(2)
bool VmSession::frame(size_t index, VmStackFrame& out) const {
  if (!state_)
    return false;
  const auto* stack = stoppedStack(state_->fibers, state_->stoppedFiberId);
  if (!stack || index >= stack->size())
    return false;
  // Frame 0 is the executing frame, so count in from the top of the stack.
  const auto& frame = (*stack)[stack->size() - 1 - index];
  VmStackFrame result{};
  result.moduleIndex = frame.moduleIndex;
  result.funcId = frame.funcId;
  // The executing frame reports where it will resume; a caller reports the
  // call it is waiting on rather than the instruction after it.
  const auto& fiber = state_->fibers[static_cast<std::size_t>(state_->stoppedFiberId)];
  result.pc = index == 0 && fiber->parkedOperation ? fiber->parkedOperation->pc :
      // A fiber that waits for another stands on its await.
      index == 0 && awaits(*fiber) ? fiber->blockedPc :
      (index == 0 || !frame.hasLastPc) ? frame.pc : frame.lastPc;
  result.resumePc = frame.pc;
  const auto* image = frame.moduleIndex < state_->program.modules.size()
                          ? state_->program.modules[frame.moduleIndex].image
                          : nullptr;
  if (!image || frame.funcId >= image->functions.size()) {
    result.funcName = "f" + std::to_string(frame.funcId);
    out = std::move(result);
    return true;
  }
  const auto& fn = image->functions[frame.funcId];
  result.funcName = fn.name.empty() ? ("f" + std::to_string(frame.funcId)) : fn.name;
  if (const auto* span = lookupSpan(fn, result.pc))
    result.span = *span;
  out = std::move(result);
  return true;
}

bool VmSession::slotCount(size_t frameIndex, VmSlotKind kind, uint32_t& out) const {
  if (!state_)
    return false;
  const auto* stack = stoppedStack(state_->fibers, state_->stoppedFiberId);
  if (!stack || frameIndex >= stack->size())
    return false;
  const auto& frame = (*stack)[stack->size() - 1 - frameIndex];
  const auto& file = kind == VmSlotKind::Register ? frame.regs : frame.locals;
  out = static_cast<uint32_t>(file.size());
  return true;
}

// spec: VM-DIAG-011(3), VM-DIAG-011(5), VM-DIAG-011(6)
bool VmSession::slot(size_t frameIndex, VmSlotKind kind, uint32_t index,
                     VmSlotValue& out) const {
  if (!state_)
    return false;
  const auto* stack = stoppedStack(state_->fibers, state_->stoppedFiberId);
  if (!stack || frameIndex >= stack->size())
    return false;
  const auto& frame = (*stack)[stack->size() - 1 - frameIndex];
  const auto& file = kind == VmSlotKind::Register ? frame.regs : frame.locals;
  if (index >= file.size())
    return false;

  VmSlotValue value{};
  value.bits = file[index];
  value.typeId =
      declaredSlotType(state_->program, frame.moduleIndex, frame.funcId, kind, index);
  const auto* image = frame.moduleIndex < state_->program.modules.size()
                          ? state_->program.modules[frame.moduleIndex].image
                          : nullptr;
  if (image && frame.funcId < image->functions.size()) {
    const auto& fn = image->functions[frame.funcId];
    const auto& types = kind == VmSlotKind::Register ? fn.regTypes : fn.localTypes;
    if (index < types.size()) {
      value.type = types[index];
      value.hasType = true;
    }
  }
  state_->pinDebugValue(value);
  out = value;
  return true;
}


// --- Reading what a handle points at ---

std::string VmSession::typeName(uint32_t typeId) const {
  if (!state_)
    return {};
  const auto* descriptor = runtimeTypeDescriptor(state_->program, typeId);
  return descriptor ? descriptor->displayName : std::string{};
}

// spec: VM-DIAG-013(2)
bool VmSession::valueInfo(int32_t handle, VmValueInfo& out) const {
  if (!state_ || !state_->memory || handle <= 0)
    return false;
  const auto tag = static_cast<uint32_t>(handle) & static_cast<uint32_t>(kRefTagMask);
  const auto index = static_cast<uint32_t>(handle) >> 2;
  if (index == 0)
    return false;

  VmValueInfo info{};
  switch (static_cast<RefTag>(tag)) {
    case RefTag::Str: {
      info.kind = VmRefKind::String;
      std::string_view text;
      if (state_->memory->tryGetString(index, text)) {
        info.alive = true;
        info.length = static_cast<uint32_t>(text.size());
        info.typeId = state_->program.stringTypeId;
      }
      break;
    }
    case RefTag::Arr: {
      info.kind = VmRefKind::Array;
      IMemoryManager::ArrayView view;
      if (state_->memory->tryGetArray(index, view) && view.items) {
        info.alive = true;
        info.length = static_cast<uint32_t>(view.items->size());
        // An array reports its element type: the array's own runtime type is
        // not what a reader wants to see beside its elements.
        info.typeId = view.elemTypeId;
      }
      break;
    }
    case RefTag::Obj: {
      info.kind = VmRefKind::Object;
      IMemoryManager::ObjectView view;
      if (state_->memory->tryGetObject(index, view)) {
        info.alive = true;
        info.typeId = view.typeId;
        uint32_t fields = 0;
        if (view.typeId < state_->program.runtimeClasses.size() &&
            state_->program.runtimeClasses[view.typeId].isValid) {
          fields = static_cast<uint32_t>(
              state_->program.runtimeClasses[view.typeId].fields.size());
          if (const auto* inherited = closedBaseFields(state_->program, view.typeId))
            fields += static_cast<uint32_t>(inherited->fields.size());
        } else if (view.typeId < state_->program.structuralShapes.size() &&
                   state_->program.structuralShapes[view.typeId].isValid) {
          fields = static_cast<uint32_t>(
              state_->program.structuralShapes[view.typeId].fields.size());
        } else if (view.typeId < state_->program.classFields.size() &&
                   state_->program.classFields[view.typeId].isValid) {
          fields = static_cast<uint32_t>(
              state_->program.classFields[view.typeId].fields.size());
        } else if (view.typeId < state_->program.classLayouts.size() &&
                   state_->program.classLayouts[view.typeId].isValid) {
          // A class the loader kept no field record for still reports how
          // many fields its instances hold.
          fields = state_->program.classLayouts[view.typeId].fieldCount;
        }
        info.length = fields;
      }
      break;
    }
    default:
      return false;
  }
  info.typeName = typeName(info.typeId);
  out = std::move(info);
  return true;
}

bool VmSession::stringBytes(int32_t handle, uint32_t offset, uint32_t limit,
                            std::string& out, uint32_t& total) const {
  if (!state_ || !state_->memory || handle <= 0)
    return false;
  uint32_t index = 0;
  HandleError error{};
  if (!parseStringHandle(handle, index, error))
    return false;
  std::string_view text;
  if (!state_->memory->tryGetString(index, text))
    return false;
  total = static_cast<uint32_t>(text.size());
  if (offset >= total) {
    out.clear();
    return true;
  }
  const auto available = total - offset;
  out.assign(text.substr(offset, std::min(limit, available)));
  return true;
}

bool VmSession::arrayElement(int32_t handle, uint32_t index, VmSlotValue& out) const {
  if (!state_ || !state_->memory || handle <= 0)
    return false;
  uint32_t arrayIndex = 0;
  HandleError error{};
  if (!parseArrayHandle(handle, arrayIndex, error))
    return false;
  IMemoryManager::ArrayView view;
  if (!state_->memory->tryGetArray(arrayIndex, view) || !view.items)
    return false;
  if (index >= view.items->size())
    return false;

  const auto& program = state_->program;
  VmValueType type = VmValueType::I32;
  if (view.elemIsRef) {
    switch (runtimeTypeKind(program, view.elemTypeId)) {
      case RuntimeTypeKind::String: type = VmValueType::String; break;
      case RuntimeTypeKind::Array: type = VmValueType::Array; break;
      case RuntimeTypeKind::Handle: type = VmValueType::Handle; break;
      default: type = VmValueType::Object; break;
    }
  } else if (view.elemTypeId != 0) {
    if (view.elemTypeId == program.boolTypeId)
      type = VmValueType::Bool;
    else if (view.elemTypeId == program.u8TypeId)
      type = VmValueType::U8;
    else if (view.elemTypeId == program.f32TypeId)
      type = VmValueType::F32;
    else if (view.elemTypeId == program.i64TypeId)
      type = VmValueType::I64;
    else if (view.elemTypeId == program.f64TypeId)
      type = VmValueType::F64;
  }
  const auto bits = isWideType(type) ? view.items->get64(index)
                                     : static_cast<int64_t>(view.items->get(index));
  out = fieldSlotValue(type, view.elemTypeId, bits);
  state_->pinDebugValue(out);
  return true;
}

// spec: VM-DIAG-007(4), VM-DIAG-011(1)
bool VmSession::awaitingFiber(int32_t fiberId, int32_t& out) const {
  const auto* fiber = state_ ? indexedFiber(state_->fibers, fiberId) : nullptr;
  if (!fiber)
    return false;
  out = waitingFor(*fiber, state_->fibers);
  return true;
}

// Only the reads of a stopped session look at this fiber, so naming another
// one changes nothing the program can see; the next stop names its own.
bool VmSession::inspectFiber(int32_t fiberId) {
  if (!state_ || !stoppedStack(state_->fibers, fiberId))
    return false;
  state_->stoppedFiberId = fiberId;
  return true;
}

bool VmSession::taskState(int32_t fiberId, VmTaskState& out) const {
  const auto* fiber = state_ ? indexedFiber(state_->fibers, fiberId) : nullptr;
  if (!fiber)
    return false;
  out = {};
  if (fiber->status == FiberStatus::Finished) {
    out.kind = VmTaskKind::Completed;
  } else if (fiber->status == FiberStatus::Faulted) {
    out.kind = VmTaskKind::Faulted;
    if (fiber->fault)
      out.payload = cellI32(fiber->fault->payload);
    if (out.payload > 0)
      state_->pinDebugValue(fieldSlotValue(VmValueType::Object, 0, out.payload));
  }
  return true;
}

// VM-FIBER-006(7), VM-DIAG-013(7). Only binding a validated Task or view
// installs a receipt. taskSlot checks liveness and generation in this isolate.
bool VmSession::taskObject(int32_t handle, VmTaskState& out, VmSlotValue& result) const {
  uint32_t token = 0;
  HandleError error{};
  if (!state_ || !state_->memory || !parseObjectHandle(handle, token, error) ||
      !state_->debugHandles.contains(handle))
    return false;
  const auto* slot = state_->memory->taskSlot(token);
  if (!slot || !*slot)
    return false;
  const auto& task = **slot;
  out = {};
  result = {};
  if (!task.settled)
    return true;
  if (task.fault) {
    out.kind = VmTaskKind::Faulted;
    out.payload = cellI32(task.fault->payload);
    state_->pinDebugValue(fieldSlotValue(VmValueType::Object, 0, out.payload));
    return true;
  }

  // VM-VER-017(6), VM-DIAG-013(5). An unconverted view has no written
  // result. Locate a written value by its stamped name and exact type.
  out.kind = VmTaskKind::Completed;
  IMemoryManager::ObjectView view{};
  if (!state_->memory->tryGetObject(token, view))
    return false;
  const auto& program = state_->program;
  if (!view.resultWritten || view.typeId >= program.runtimeClasses.size() ||
      !program.runtimeClasses[view.typeId].isValid)
    return true;
  const auto* base = closedBaseFields(program, view.typeId);
  uint32_t index = base ? static_cast<uint32_t>(base->fields.size()) : 0;
  for (const auto& field : program.runtimeClasses[view.typeId].fields) {
    if (field.name == "result") {
      VmFieldValue value;
      if (!objectField(handle, index, value))
        return false;
      result = value.value;
      break;
    }
    ++index;
  }
  return true;
}

// spec: VM-DIAG-013(2)
bool VmSession::unbox(int32_t handle, VmSlotValue& out) const {
  uint32_t index = 0;
  HandleError error{};
  IMemoryManager::ObjectView view;
  if (!state_ || !state_->memory || handle <= 0 || !parseObjectHandle(handle, index, error) ||
      !state_->memory->tryGetObject(index, view) || !view.fields || view.typeId != kBoxTypeId)
    return false;
  const auto& layout = state_->program.boxLayout;
  if (!layout.isValid || view.fields->size() < layout.totalSlots())
    return false;
  const auto cell = [&](std::size_t slot) {
    return static_cast<uint32_t>((*view.fields)[layout.payloadSlot(static_cast<uint16_t>(slot))]);
  };
  const auto typeId = cell(BoxLayout::TypeIdSlot);
  const auto type = fieldValueType(state_->program, RmodCompilerValueKind::Reference, typeId);
  const auto low = cell(BoxLayout::PayloadSlot);
  out = fieldSlotValue(type, typeId,
                       isWideType(type)
                           ? static_cast<int64_t>(
                                 static_cast<uint64_t>(cell(BoxLayout::PayloadHighSlot)) << 32 | low)
                           : static_cast<int64_t>(static_cast<int32_t>(low)));
  state_->pinDebugValue(out);
  return true;
}

bool VmSession::bigIntText(int32_t handle, std::string& out) const {
  uint32_t index = 0;
  HandleError error{};
  bigint::View value;
  if (!state_ || !state_->memory || handle <= 0 || !parseObjectHandle(handle, index, error) ||
      !state_->memory->tryGetBigInt(index, value))
    return false;
  const auto text = bigint::format(value, 10, std::pmr::new_delete_resource());
  out.assign(text.begin(), text.end());
  return true;
}

namespace {

// A view's window on its buffer, which is the buffer itself for one.
std::optional<std::pair<VmByteView, std::span<const uint8_t>>> byteWindow(
    const IMemoryManager& memory, int32_t handle) {
  uint32_t index = 0;
  HandleError error{};
  if (handle <= 0 || !parseObjectHandle(handle, index, error))
    return std::nullopt;
  const auto* payload = memory.bytePayload(index);
  if (!payload)
    return std::nullopt;
  if (const auto* bytes = std::get_if<byte_views::Buffer>(payload))
    return std::pair{VmByteView{0, static_cast<uint32_t>(bytes->size()), 0},
                     std::span<const uint8_t>(*bytes)};
  const auto& view = std::get<byte_views::View>(*payload);
  if (!parseObjectHandle(view.buffer, index, error))
    return std::nullopt;
  const auto* backing = memory.bytePayload(index);
  const auto* bytes = backing ? std::get_if<byte_views::Buffer>(backing) : nullptr;
  if (!bytes || !view.fits(bytes->size()))
    return std::nullopt;
  return std::pair{
      VmByteView{static_cast<uint32_t>(view.kind), view.length, view.offset},
      std::span<const uint8_t>(*bytes).subspan(
          view.offset, static_cast<std::size_t>(view.length) * byte_views::width(view.kind))};
}

}  // namespace

// spec: VM-DIAG-013(8)
bool VmSession::byteView(int32_t handle, VmByteView& out) const {
  const auto window = state_ && state_->memory ? byteWindow(*state_->memory, handle) : std::nullopt;
  if (window)
    out = window->first;
  return window.has_value();
}

bool VmSession::byteElement(int32_t handle, uint32_t index, VmSlotValue& out) const {
  const auto window = state_ && state_->memory ? byteWindow(*state_->memory, handle) : std::nullopt;
  if (!window || index >= window->first.length)
    return false;
  const auto& [view, bytes] = *window;
  const auto kind = view.kind == 0 ? byte_views::Kind::Uint8 : static_cast<byte_views::Kind>(view.kind);
  const auto width = byte_views::width(kind);
  const auto bits = byte_views::readBits(bytes.subspan(static_cast<std::size_t>(index) * width, width), true);
  out = byte_views::isBigInt(kind)
            ? fieldSlotValue(VmValueType::I64, 0, static_cast<int64_t>(bits))
            : fieldSlotValue(VmValueType::F64, 0,
                             std::bit_cast<int64_t>(byte_views::decodeNumber(kind, bits)));
  return true;
}

// spec: VM-DIAG-013(4), VM-EXEC-016
bool VmSession::moduleState(uint32_t moduleIndex, int32_t& out) const {
  if (!state_ || !state_->memory || moduleIndex >= state_->program.modules.size())
    return false;
  // The isolate's table roots the state, so the handle needs no pin.
  const auto& states = state_->executionIsolate.get().moduleStates().states;
  out = moduleIndex < states.size() ? states[moduleIndex] : 0;
  return true;
}

// spec: VM-DIAG-013(4), VM-DIAG-013(5)
bool VmSession::objectField(int32_t handle, uint32_t index, VmFieldValue& out) const {
  if (!state_ || !state_->memory || handle <= 0)
    return false;
  uint32_t objectIndex = 0;
  HandleError error{};
  if (!parseObjectHandle(handle, objectIndex, error))
    return false;
  IMemoryManager::ObjectView view;
  if (!state_->memory->tryGetObject(objectIndex, view) || !view.fields)
    return false;

  const auto& program = state_->program;
  const auto& fields = *view.fields;
  const auto header = view.typeId < program.classLayouts.size()
                          ? program.classLayouts[view.typeId].headerSlots
                          : 0;

  // Read a field out of the payload slot its layout gives it, as the kind the
  // class declared it with.
  auto readAt = [&](std::size_t slot, VmValueType type, uint32_t typeId,
                    std::string name) -> bool {
    const auto payload = static_cast<std::size_t>(header) + slot;
    if (payload >= fields.size())
      return false;
    int64_t bits = static_cast<int64_t>(fields[payload]);
    if (isWideType(type)) {
      if (payload + 1 >= fields.size())
        return false;
      // A 64-bit field spans its slot and the next one, low half first.
      bits = (static_cast<int64_t>(fields[payload + 1]) << 32) |
             static_cast<int64_t>(static_cast<uint32_t>(fields[payload]));
    }
    out.name = std::move(name);
    out.value = fieldSlotValue(type, typeId, bits);
    state_->pinDebugValue(out.value);
    return true;
  };

  auto readClassField = [&](const auto& field) -> bool {
    if (field.slot >= fields.size())
      return false;
    VmValueType type = VmValueType::I32;
    if (field.isReference) {
      type = fieldValueType(program, RmodCompilerValueKind::Reference, field.typeId);
    } else if (field.typeId != 0) {
      // A struct's or record's field carries its exact type; read it as that.
      if (field.typeId == program.boolTypeId) type = VmValueType::Bool;
      else if (field.typeId == program.u8TypeId) type = VmValueType::U8;
      else if (field.typeId == program.f32TypeId) type = VmValueType::F32;
      else if (field.typeId == program.i64TypeId) type = VmValueType::I64;
      else if (field.typeId == program.f64TypeId) type = VmValueType::F64;
    } else if (field.byteSize == sizeof(int64_t)) {
      // A 64-bit field with no exact type: report the whole cell as i64,
      // which is the only reading that loses nothing.
      type = VmValueType::I64;
    }
    int64_t bits = static_cast<int64_t>(fields[field.slot]);
    if (field.byteSize == sizeof(int64_t)) {
      if (field.slot + 1 >= fields.size())
        return false;
      bits = (static_cast<int64_t>(fields[field.slot + 1]) << 32) |
             static_cast<int64_t>(static_cast<uint32_t>(fields[field.slot]));
    }
    out.name.clear();
    out.value = fieldSlotValue(type, field.typeId, bits);
    state_->pinDebugValue(out.value);
    return true;
  };

  if (view.typeId < program.runtimeClasses.size() &&
      program.runtimeClasses[view.typeId].isValid) {
    const auto& declared = program.runtimeClasses[view.typeId].fields;
    if (const auto* inherited = closedBaseFields(program, view.typeId)) {
      if (index < inherited->fields.size())
        return readClassField(inherited->fields[index]);
      index -= static_cast<uint32_t>(inherited->fields.size());
    }
    if (index >= declared.size())
      return false;
    const auto& field = declared[index];
    return readAt(field.slot, fieldValueType(program, field.storage, field.typeId),
                  field.typeId, field.name);
  }
  if (view.typeId < program.structuralShapes.size() &&
      program.structuralShapes[view.typeId].isValid) {
    // A record's field slots already count the object's header.
    const auto& shape = program.structuralShapes[view.typeId];
    if (index >= shape.fields.size())
      return false;
    const auto& field = shape.fields[index];
    if (field.slot >= fields.size())
      return false;
    const auto isRef = field.typeId < program.typeIsRef.size() &&
                       program.typeIsRef[field.typeId] != 0;
    const auto type = fieldValueType(
        program, isRef ? RmodCompilerValueKind::Reference : RmodCompilerValueKind::I32,
        field.typeId);
    out.name = field.name;
    out.value = fieldSlotValue(type, field.typeId,
                               static_cast<int64_t>(fields[field.slot]));
    state_->pinDebugValue(out.value);
    return true;
  }
  if (view.typeId < program.classFields.size() &&
      program.classFields[view.typeId].isValid) {
    // An ordinary class: its module records where each field sits and how
    // wide it is, but not what it was called or what type it was declared
    // with. A reference field reads as a handle, which a debugger then reads
    // through in turn, and a scalar reads as a whole cell.
    const auto& declared = program.classFields[view.typeId].fields;
    return index < declared.size() && readClassField(declared[index]);
  }
  // A class the loader kept no field record for still reads: an untyped
  // payload slot is better than nothing at all.
  if (view.typeId < program.classLayouts.size() &&
      program.classLayouts[view.typeId].isValid) {
    const auto& layout = program.classLayouts[view.typeId];
    if (index >= layout.fieldCount)
      return false;
    const auto payload = layout.payloadSlot(static_cast<uint16_t>(index));
    if (payload >= fields.size())
      return false;
    const auto isRef = index < layout.fieldIsRef.size() && layout.fieldIsRef[index] != 0;
    out.name.clear();
    out.value = fieldSlotValue(isRef ? VmValueType::Handle : VmValueType::I32, 0,
                               static_cast<int64_t>(fields[payload]));
    state_->pinDebugValue(out.value);
    out.value.hasType = isRef;
    return true;
  }
  return false;
}

// spec: VM-DIAG-002(2)
VmExecResult VmSession::run() {
  // Deferred trap from create(): surface its exact code (InvalidEntry for a bad
  // entry, InvalidIntrinsic for a failed isolate registration) instead of
  // letting the scheduler report a spurious "deadlock/no runnable fibers".
  if (state_ && state_->startupTrap) {
    state_->reportTrap(&*state_->startupTrap);
    return *state_->startupTrap;
  }
  if (!state_ || !state_->memory) {
    VmExecResult result;
    result.trapped = true;
    result.code = TrapCode::InvalidIntrinsic;
    result.trapMsg = "vm.trap: invalid VM session";
    return result;
  }
  state_->restoreInitialization(UINT64_MAX);
  const auto& entryModule = *state_->program.modules[state_->entry.moduleIndex].image;
  const auto& entryFn = entryModule.functions[state_->entry.funcIndex];
  const auto rootsFn = [&]() { return state_->buildRoots(); };
  auto result = state_->scheduler.run(
      state_->fibers,
      state_->cancelSlots,
      state_->runQueue,
      state_->program,
      entryModule,
      entryFn,
      *state_->memory,
      rootsFn,
      state_->host,
      state_->executionIsolate.get(),
      state_->executionIsolate.registry());
  state_->reportTrap(&result);
  noteHostResult(state_->program, state_->entry, *state_->memory, result,
                 state_->host.nativeInstances.get());
  result.usage = resourceUsage();
  return result;
}

} // namespace caldril::vm
