// Isolate Runtime - Implementation
//
// This file implements the Isolate class, which runs a VM instance on its own
// OS thread with its own heap, fibers, and scheduler.

#include "runtime/vm/exception_roots.h"
#include "runtime/vm/floating_point.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/bootstrap_transfer.h"
#include "runtime/vm/isolate/execution_context.h"
#include "runtime/vm/vm_step.h"
#include "runtime/vm/isolate/error_propagation.h"
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/vm_config.h"
#include "runtime/vm/vm_fibers.h"
#include "runtime/vm/vm_traps.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/memory/memory_manager.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/byte_arrays.h"
#include "runtime/vm/module_initialization.h"
#include "runtime/vm/natives/natives.h"
#include <algorithm>
#include <exception>
#include <new>
#include <stdexcept>
#include <utility>

namespace caldril::vm {

// What startThread was handed, kept whole so either drive can use it.
struct Isolate::Startup {
  IsolateConfig config;
  ByteVec args;
  PortId controlPort = kInvalidPortId;
  PortId bootstrapPort = kInvalidPortId;
  std::optional<bool> prepared;
};

Isolate::Isolate(IsolateId id)
    : id_(id) {
  ports_.setIsolate(id);
}

Isolate::~Isolate() {
  // Execution supervision normally cancels and joins first. Keep destruction
  // defensive so an exceptional host path still cannot leave a worker using
  // dead program/runtime state.
  if (isStarted() && !isDone())
    requestCancel();
  join();
}

PortId Isolate::createPort(uint32_t capacity) {
  std::lock_guard<std::mutex> lock(routeMu_);
  if (!acceptsPosts_)
    return kInvalidPortId;
  const PortId port = ports_.create();
  if (!isValidPortId(port)) {
    ports_.remove(port);
    return kInvalidPortId;
  }
  openRoutes_.emplace(port, RouteSlot{capacity, 0});
  return port;
}

// spec: VM-PORT-007(4)
PortId Isolate::createMailboxPort(uint32_t capacity, bool& budgetExhausted) {
  budgetExhausted = false;
  if (!chargeBudget(BudgetResource::QueueCapacity, capacity)) {
    budgetExhausted = true;
    return kInvalidPortId;
  }
  const PortId port = createPort(capacity);
  if (port == kInvalidPortId) {
    releaseBudget(BudgetResource::QueueCapacity, capacity);
    return kInvalidPortId;
  }
  std::lock_guard<std::mutex> lock(routeMu_);
  if (const auto route = openRoutes_.find(port); route != openRoutes_.end())
    route->second.charged = true;
  return port;
}

// spec: VM-PORT-007(4)
void Isolate::destroyPort(PortId port) {
  {
    std::lock_guard<std::mutex> lock(routeMu_);
    if (const auto route = openRoutes_.find(port);
        route != openRoutes_.end() && route->second.charged) {
      releaseBudget(BudgetResource::QueueCapacity, route->second.capacity);
    }
    openRoutes_.erase(port);
  }
  if (const auto* state = ports_.get(port)) {
    for (const auto& message : state->inbox)
      metering::work(1 + message.caps.size());
  }
  ports_.remove(port);
  inbound_.discard(port);
}

bool Isolate::bindAuthority(
    const std::vector<ServiceGrant>& grants,
    std::shared_ptr<Budget> budget) {
  budget_ = budget ? std::move(budget)
                   : std::make_shared<Budget>(nullptr, BudgetLimits{});
  reserved_.fill(0);
  hostHandles_.clear();
  // Size once before minting, even when the host lists kinds out of order.
  firstHostKind_ = kServiceKindCount;
  std::size_t end = 0;
  for (const auto& grant : grants) {
    const auto kind = static_cast<std::size_t>(grant.service);
    if (kind > kLastReservedServiceKind) {
      firstHostKind_ = std::min(firstHostKind_, kind);
      end = std::max(end, kind + 1);
    }
  }
  hostHandles_.assign(end ? end - firstHostKind_ : 0, 0);
  for (const auto& grant : grants) {
    metering::visitGraphNode();
    if (grant.service == ServiceKind::None)
      continue;
    // Which rights a kind may carry is decided where the grant is issued,
    // against the service's registered contract; binding only refuses bits
    // that are not service rights at all.
    const auto minted = authority_.mint(
        CapabilityTarget{CapabilityKind::Service, kInvalidPortId, grant.service},
        grant.rights & kServiceRightsSpace);
    if (!minted)
      return false;
    // Mint and charge even duplicates. Lookup uses the first occurrence.
    const auto kind = static_cast<uint8_t>(grant.service);
    auto& handle = kind <= kLastReservedServiceKind
        ? reserved_[kind] : hostHandles_[kind - firstHostKind_];
    if (!handle)
      handle = *minted;
  }
  return true;
}

bool Isolate::chargeBudget(BudgetResource resource, uint32_t amount) {
  if (budget_ && !budget_->charge(resource, amount))
    return false;
  heldBudget_[static_cast<std::size_t>(resource)] += amount;
  return true;
}

void Isolate::releaseBudget(BudgetResource resource, uint32_t amount) {
  auto& held = heldBudget_[static_cast<std::size_t>(resource)];
  const auto returned = static_cast<uint32_t>(std::min<uint64_t>(held, amount));
  held -= returned;
  if (budget_)
    budget_->release(resource, returned);
}

void Isolate::releaseHeldBudget() {
  for (std::size_t index = 0; index < heldBudget_.size(); ++index) {
    const auto resource = static_cast<BudgetResource>(index);
    while (heldBudget_[index] != 0) {
      const auto amount = static_cast<uint32_t>(
          std::min<uint64_t>(heldBudget_[index], kUnlimitedBudget - 1));
      releaseBudget(resource, amount);
    }
  }
  if (budget_ && budget_->parent())
    budget_->parent()->release(BudgetResource::Isolates, 1);
}

std::optional<Message> Isolate::takeMessage(PortId port) {
  PortState* state = ports_.get(port);
  if (!state || state->inbox.empty())
    return std::nullopt;
  Message msg = state->popMessage();
  std::lock_guard<std::mutex> lock(routeMu_);
  if (const auto route = openRoutes_.find(port);
      route != openRoutes_.end() && route->second.depth > 0) {
    --route->second.depth;
  }
  return msg;
}

// spec: VM-CONF-007(1), VM-PORT-003(1)
bool Isolate::post(Message msg) {
  {
    std::lock_guard<std::mutex> lock(routeMu_);
    if (!acceptsPosts_)
      return false;
    const auto route = openRoutes_.find(msg.dest);
    if (route == openRoutes_.end())
      return false;
    auto& slot = route->second;
    if (slot.capacity != 0 && slot.depth >= slot.capacity)
      return false;
    if (budget_ && (!msg.bytes.charge || (!msg.caps.empty() && !msg.capsCharge))) {
      auto allocation = std::make_shared<AllocationBudget>(budget_->limits());
      allocation->attach(budget_);
      if (!msg.bytes.charge)
        msg.bytes.reserve(allocation, msg.bytes.size());
      if (!msg.caps.empty() && !msg.capsCharge)
        msg.capsCharge = std::make_shared<MemoryCharge>(
            std::move(allocation),
            static_cast<uint64_t>(msg.caps.size()) * kCapabilityAttachmentChargeBytes);
    }
    ++slot.depth;
    // Keep acceptance and enqueue atomic with respect to deactivation. The
    // nested inbound lock is never acquired in the opposite order.
    inbound_.push(std::move(msg));
  }
  schedulerSignalValue->notify();
  return true;
}

void Isolate::deactivatePorts() {
  std::lock_guard<std::mutex> lock(routeMu_);
  acceptsPosts_ = false;
  openRoutes_.clear();
  schedulerSignalValue->notify();
}

void Isolate::start(const IsolateConfig& config, ByteVec args, PortId controlPort) {
  startThread(
      config, std::move(args), controlPort, kInvalidPortId);
}

void Isolate::startBootstrap(
    const IsolateConfig& config,
    PortId bootstrapPort, bool prepareInSpawner) {
  if (bootstrapPort == kInvalidPortId)
    throw std::invalid_argument("bootstrap port is invalid");
  startThread(config, ByteVec{}, kInvalidPortId, bootstrapPort, prepareInSpawner);
}

// The whole of one isolate's execution: prepare, drive, publish. This is what
// an independent context runs; a machine-driven isolate reaches the same three
// steps one slice at a time.
void Isolate::runWholeExecution(Startup& startup) {
  const auto& config = startup.config;
  try {
    threadMain(startup);
  } catch (const TrapException& failure) {
    exit_.ok = false;
    exit_.code = failure.code;
    exit_.trapMessage = std::string(trapCodeName(failure.code)) + ": " + failure.reason;
  } catch (const std::exception& exception) {
    exit_.ok = false;
    exit_.code = TrapCode::InvalidIntrinsic;
    exit_.trapMessage =
        std::string("InvalidIntrinsic: uncaught isolate host exception: ") +
        exception.what();
  } catch (...) {
    exit_.ok = false;
    exit_.code = TrapCode::InvalidIntrinsic;
    exit_.trapMessage =
        "InvalidIntrinsic: uncaught isolate host exception";
  }
  finishThread(config.isolates);
  if (config.isolates)
    config.isolates->notifySchedulers();
}

void Isolate::startThread(
    const IsolateConfig& config,
    ByteVec args,
    PortId controlPort,
    PortId bootstrapPort, bool prepareInSpawner) {
  if (!args.charge && config.budget) {
    auto allocation = std::make_shared<AllocationBudget>(config.budget->limits());
    allocation->attach(config.budget);
    args.reserve(std::move(allocation), args.size());
  }

  // Both placements need the startup state. Construct it before marking the
  // isolate started, so failure leaves no worker to join.
  auto startup = std::make_shared<Startup>(
      Startup{config, std::move(args), controlPort, bootstrapPort, {}});
  auto contexts = config.contexts ? config.contexts : defaultExecutionContexts();

  bool expected = false;
  if (!started_.compare_exchange_strong(
          expected, true, std::memory_order_acq_rel)) {
    throw std::logic_error("isolate already started");
  }
  controlPort_ = controlPort;
  contexts_ = std::move(contexts);
  spawner_ = config.spawner;
  unitAllowance_ = config.unitAllowance;
  ownsUnitAllowance_ = config.ownsUnitAllowance;

  ContextStart answer = ContextStart::Started;
  const auto rootShare = config.isolates ? config.isolates->rootStepShare() : nullptr;
  try {
    if (rootShare) {
      uint64_t units = 0;
      {
        metering::Meter::Scope hostWork(nullptr);
        answer = contexts_->planStepShare(id_, units);
      }
      if (answer == ContextStart::Refused)
        throw std::runtime_error("independent isolate context requires an explicit step share");
      if (answer == ContextStart::Started) {
        stepShare_ = rootShare->reserve(units);
        if (!stepShare_)
          throw TrapException{0, TrapCode::BudgetExhausted,
                              "isolate context step share exceeds the remaining machine total"};
      }
    }
    // Charge startup to the spawning instruction, before the worker can run.
    if (prepareInSpawner)
      startup->prepared = prepareExecution(*startup);
    if (answer == ContextStart::Started) {
      metering::Meter::Scope hostWork(nullptr);
      answer = contexts_->start(id_, [this, startup] { runWholeExecution(*startup); });
    }
  } catch (...) {
    stepShare_.reset();
    started_.store(false, std::memory_order_release);
    throw;
  }

  switch (answer) {
    case ContextStart::Started:
      reclaimContext_ = true;
      return;
    case ContextStart::Deferred:
      reclaimContext_ = !rootShare;
      // The machine owns this isolate's drive. Nothing has run yet.
      stepShare_ = rootShare;
      machineDriven_ = true;
      startup_ = std::move(startup);
      return;
    case ContextStart::Refused:
      break;
  }

  stepShare_.reset();
  started_.store(false, std::memory_order_release);
  throw std::runtime_error(
      "isolates are unavailable: the host gave this one nowhere to run");
}

void Isolate::join() {
  if (!isStarted())
    return;

  std::lock_guard<std::mutex> joinLock(joinMu_);
  if (joined_)
    return;

  {
    std::unique_lock<std::mutex> completionLock(completionMu_);
    completionCv_.wait(
        completionLock, [this] { return threadExited_; });
  }
  if (reclaimContext_)
    contexts_->reclaim(id_);
  joined_ = true;
}

void Isolate::refundStepShare() {
  // Completion publishes the final debit, but the spawner's join or the
  // end of the drive determines when other reservations can use the credit.
  if (isDone() && !machineDriven_ && stepShare_)
    stepShare_->retire();
}

// spec: VM-ISO-007(1)
void Isolate::requestCancel() {
  cancelRequested_.store(true, std::memory_order_release);
  // Wake both the queue-only loop and the scheduler's host I/O wait.
  inbound_.wakeAll();
  schedulerSignalValue->notify();
}

// The isolate's execution state, off the thread's stack.
//
// A thread-backed isolate builds this, drives it to completion, and throws it
// away, which is what the stack did before. A host that cannot give an isolate
// a thread drives the same state in slices instead, so it has to outlive any
// one drive (HOST-WASM-STEP).
struct IsolateExecution {
  explicit IsolateExecution(Isolate& owner) : owner(owner) {}

  IsolateExecution(const IsolateExecution&) = delete;
  IsolateExecution& operator=(const IsolateExecution&) = delete;

  // Everything up to the first instruction: authority, heap, entry, and the
  // isolate's initial fiber. False means the exit record already says why.
  bool prepare();
  bool startNativeExecution();

  // Publish the outcome the drive reached.
  void finish(const VmExecResult& result);

  // The GC's view of this isolate's live references. It reads the fibers this
  // object owns, so it is stable across drives where a stack closure was not.
  RootSetView rootSet() const;

  Isolate& owner;

  IsolateConfig config{};
  ByteVec args{};
  PortId controlPort = kInvalidPortId;
  PortId bootstrapPort = kInvalidPortId;

  // An isolate with no entry function only pumps messages; it has no heap and
  // no fibers, and prepare() says so rather than building either.
  bool messageLoopOnly = false;
  bool mayRestoreInitialization = false;
  uint64_t restoreInitialization(uint64_t slice);

  std::unique_ptr<IMemoryManager> memory;
  FiberTable fibers;
  std::vector<CancelSlot> cancelSlots;
  ReadyQueue runQueue;
  VmHost host;
  FiberSchedulerState scheduler;
  std::function<RootSetView()> buildRoots;

  const LoadedProgram* loadedProgram = nullptr;
  const ModuleImage* entryModuleImage = nullptr;
  const VmFunction* entryFunction = nullptr;
};

RootSetView IsolateExecution::rootSet() const {
  RootSetView roots;
  roots.program = loadedProgram;
  owner.appendModuleStateRoots(roots.retainedReferences);
  scheduler.forEachRootedFiber(fibers, [&](const Fiber& fiber) {
    // spec: VM-GC-007(3) — finished results and exception payloads are roots
    // in a spawned isolate too (Context item 5).
    appendFiberRoots(fiber, roots);
    roots.frames.reserve(roots.frames.size() + fiber.stack.size());
    for (const auto& frame : fiber.stack) {
      RootSetView::FrameView view{};
      if (loadedProgram && frame.moduleIndex < loadedProgram->modules.size()) {
        const auto* image = loadedProgram->modules[frame.moduleIndex].image;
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

// spec: VM-ISO-004(1), VM-ISO-005(2), VM-MACH-003(1)
bool IsolateExecution::prepare() try {
  owner.seedRandom(config.randomSeed);

  if (!owner.bindAuthority(config.grants, config.budget)) {
    owner.exit_.ok = false;
    owner.exit_.code = TrapCode::BudgetExhausted;
    owner.exit_.trapMessage = "BudgetExhausted: authority table cannot hold the isolate's grants";
    return false;
  }
  
  // Check if we have a program to run
  if (!config.program) {
    messageLoopOnly = true;
    return true;
  }
  
  const LoadedProgram& program = *config.program;
  loadedProgram = &program;

  // Create memory manager
  VmConfig vmConfig;
  if (owner.budget()) vmConfig.rootBudget = owner.budget()->limits();
  auto heap = std::make_unique<GcMemoryManager>(vmConfig);
  memory = std::move(heap);
  memory->allocationBudget()->attach(owner.budget());
  AllocationScope allocationScope(memory->allocationBudget().get());
  if (!memory) {
    owner.exit_.ok = false;
    owner.exit_.code = TrapCode::InvalidIntrinsic;
    owner.exit_.trapMessage = "Failed to create memory manager";
    return false;
  }
  

  uint16_t entryModuleIndex = config.entryModuleIdx;
  uint32_t entryFunctionIndex = config.entryFuncId;
  std::vector<int32_t> entryArguments;

  if (bootstrapPort != kInvalidPortId) {
    owner.processInbound();
    auto* bootstrapState = owner.ports_.get(bootstrapPort);
    if (!bootstrapState || bootstrapState->inbox.size() != 1 ||
        bootstrapState->inbox.front().kind != MsgKind::Bootstrap) {
      owner.exit_.ok = false;
      owner.exit_.code = TrapCode::InvalidTransfer;
      owner.exit_.trapMessage =
          "InvalidTransfer: isolate bootstrap port has no unique bootstrap message";
      return false;
    }
    auto bootstrapMessage = bootstrapState->popMessage();
    DecodedIsolateBootstrap decoded{};
    BootstrapTransferError transferError{};
    if (!decodeIsolateBootstrap(
            *memory,
            program,
            owner.authority_,
            bootstrapMessage.bytes,
            decoded,
            transferError)) {
      owner.exit_.ok = false;
      owner.exit_.code = transferError.code;
      owner.exit_.trapMessage =
          std::string(trapCodeName(transferError.code)) + ": " + transferError.reason;
      return false;
    }
    entryModuleIndex = decoded.entryModuleIndex;
    entryFunctionIndex = decoded.entryFunctionIndex;
    entryArguments = {
        decoded.closureHandle,
        decoded.argumentsHandle,
    };
  }

  if (entryModuleIndex >= program.modules.size()) {
    owner.exit_.ok = false;
    owner.exit_.code = TrapCode::InvalidEntry;
    owner.exit_.trapMessage = "Invalid module index " +
                        std::to_string(entryModuleIndex) + " (have " +
                        std::to_string(program.modules.size()) + " modules)";
    return false;
  }
  const auto& loadedModule = program.modules[entryModuleIndex];
  if (!loadedModule.image) {
    owner.exit_.ok = false;
    owner.exit_.code = TrapCode::InvalidEntry;
    owner.exit_.trapMessage = "Module image is null";
    return false;
  }
  const ModuleImage& entryModule = *loadedModule.image;
  entryModuleImage = &entryModule;
  if (entryFunctionIndex >= entryModule.functions.size()) {
    owner.exit_.ok = false;
    owner.exit_.code = TrapCode::InvalidFunction;
    owner.exit_.trapMessage = "Invalid function ID " +
                        std::to_string(entryFunctionIndex) +
                        " (module has " +
                        std::to_string(entryModule.functions.size()) +
                        " functions)";
    return false;
  }
  const VmFunction& entryFn = entryModule.functions[entryFunctionIndex];
  entryFunction = &entryFn;

  if (bootstrapPort == kInvalidPortId && entryFn.argCount >= 1) {
    const auto argumentsHandle =
        allocByteArray(*memory, program, args.bytes);
    entryArguments.push_back(argumentsHandle);
  }
  if (entryArguments.size() != entryFn.argCount) {
    owner.exit_.ok = false;
    owner.exit_.code = TrapCode::InvalidCallArgs;
    owner.exit_.trapMessage =
        "InvalidCallArgs: isolate entry argument count does not match";
    return false;
  }
  
  // Create fibers
  
  auto mainFiber = std::make_unique<Fiber>();
  mainFiber->id = 0;
  mainFiber->status = FiberStatus::Runnable;
  
  // Create entry frame
  CallFrame entryFrame{};
  entryFrame.moduleIndex = entryModuleIndex;
  entryFrame.funcId = static_cast<uint16_t>(entryFunctionIndex);
  entryFrame.pc = 0;
  entryFrame.returnPc = 0;
  entryFrame.lastPc = 0;
  entryFrame.hasLastPc = false;
  initializeFrameStorage(*mainFiber, entryFrame, entryFn, *memory, 1);
  
  for (std::size_t argument = 0; argument < entryArguments.size(); ++argument)
    entryFrame.locals[argument] = entryArguments[argument];
  metering::copyBytes(entryArguments.size() * uint64_t{8});
  
  mainFiber->stack.push_back(std::move(entryFrame));
  // A child runs the program's module initializers too, for its own module
  // state, before its entry (VM-ISO-009(2)).
  beginModuleInitialization(program, owner, *mainFiber, *memory);
  // spec: VM-ISO-011(3)
  // Guest-spawned children initialize fresh after decoding their bootstrap.
  // An ordinary entry with a byte argument also starts with an allocated root.
  mayRestoreInitialization =
      bootstrapPort == kInvalidPortId && program.initialized && entryArguments.empty();
  fibers.push_back(std::move(mainFiber));
  
  cancelSlots.emplace_back();
  
  runQueue.addTask(0);
  
  buildRoots = [this]() -> RootSetView { return rootSet(); };
  
  host.services = config.services;
  host.natives = config.natives;
  host.nativeMachine = config.nativeMachine;
  host.nativeCalls = config.nativeCalls;
  host.nativeGrants.bind(std::move(config.nativeGrants),
                         program.natives ? program.natives->registrations.get() : nullptr);

  return true;
} catch (const TrapException& failure) {
  owner.exit_.ok = false;
  owner.exit_.code = failure.code;
  owner.exit_.trapMessage = std::string(trapCodeName(failure.code)) + ": " + failure.reason;
  return false;
}

// spec: VM-ISO-007(4)
void IsolateExecution::finish(const VmExecResult& result) try {
  const LoadedProgram& program = *loadedProgram;
  if (result.trapped) {
    owner.exit_ = captureIsolateTrap(result);
  } else if (result.cancelled) {
    owner.exit_ = captureIsolateSuccess(ByteVec{});
  } else {
    // The isolate ABI is bytes-only. A null, scalar, object, stale handle, or
    // other non-array result is a boundary violation rather than empty bytes.
    ByteVec resultBytes;
    if (fibers.empty() || !fibers[0]) {
      owner.exit_.ok = false;
      owner.exit_.code = TrapCode::InvalidArray;
      owner.exit_.trapMessage = "InvalidArray: isolate result fiber is missing";
      return;
    }
    const int32_t rawResult = fibers[0]->result;
    IMemoryManager::ArrayView arr{};
    HandleError err{};
    if (rawResult <= 0 ||
        (rawResult & kRefTagMask) != static_cast<int32_t>(RefTag::Arr) ||
        !getArrayView(memory.get(), rawResult, arr, err) || !arr.items) {
      owner.exit_.ok = false;
      owner.exit_.code = TrapCode::InvalidArray;
      owner.exit_.trapMessage =
          "InvalidArray: isolate result is not a byte array";
      return;
    }
    resultBytes.reserve(memory->allocationBudget(), arr.items->size());
    if (!readByteArray(arr, program, resultBytes.bytes)) {
      owner.exit_.ok = false;
      owner.exit_.code = TrapCode::InvalidArray;
      owner.exit_.trapMessage = "InvalidArray: isolate result is not a byte array";
      return;
    }
    owner.exit_ = captureIsolateSuccess(std::move(resultBytes));
  }
} catch (const TrapException& failure) {
  owner.exit_.ok = false;
  owner.exit_.code = failure.code;
  owner.exit_.trapMessage = std::string(trapCodeName(failure.code)) + ": " + failure.reason;
}

bool Isolate::prepareExecution(Startup& startup) {
  execution_ = std::make_unique<IsolateExecution>(*this);
  execution_->config = startup.config;
  execution_->args = std::move(startup.args);
  execution_->controlPort = startup.controlPort;
  execution_->bootstrapPort = startup.bootstrapPort;
  return execution_->prepare();
}

// spec: VM-ISO-003(2), VM-ISO-004(2)
void Isolate::publishBootstrapReady(const Startup& startup) {
  if (startup.bootstrapPort == kInvalidPortId)
    return;
  if (startup.config.isolates)
    startup.config.isolates->unpublishPort(startup.bootstrapPort);
  destroyPort(startup.bootstrapPort);
  readyPublished.store(true, std::memory_order_release);
  if (startup.config.isolates)
    startup.config.isolates->notifySchedulers();
}

bool IsolateExecution::startNativeExecution() try {
  if (!hasCanonicalFloatingPointEnvironment())
    throw TrapException(0, TrapCode::FloatingPointEnvironment, kFloatingPointEntryError);
  host.nativeInstances = NativeInstances::open(host.natives, owner.id(), host.nativeGrants.named());
  // spec: VM-NATIVE-004(2)
  // The heap's reference keeps the instances alive through all finalizers.
  if (host.natives) {
    static_cast<GcMemoryManager&>(*memory).setHostObjectFinalizer(
        [natives = host.natives, instances = host.nativeInstances](uint32_t library, uint64_t id) {
          if (instances)
            instances->finalize(library, id);
          else
            natives->finalize(library, id);
        });
  }
  return true;
} catch (const TrapException& failure) {
  owner.exit_.ok = false;
  owner.exit_.code = failure.code;
  owner.exit_.trapMessage = failure.reason;
  return false;
} catch (const std::bad_alloc&) {
  owner.exit_.ok = false;
  owner.exit_.code = TrapCode::BudgetExhausted;
  return false;
}

bool Isolate::beginMachineDrive() {
  if (!startup_)
    return false;
  driveStarted_ = true;
  const bool ready = startup_->prepared ? *startup_->prepared : prepareExecution(*startup_);
  if (!ready || !execution_->startNativeExecution())
    return false;
  publishBootstrapReady(*startup_);
  return true;
}

uint64_t IsolateExecution::restoreInitialization(uint64_t slice) {
  auto* share = owner.stepShare();
  if (!std::exchange(mayRestoreInitialization, false) ||
      std::min(slice, metering::remaining(share)) < loadedProgram->initialized->units ||
      owner.isCancelRequested())
    return 0;
  const auto& snapshot = *loadedProgram->initialized;
  if (!restoreModuleInitialization(snapshot, VmConfig{}.gcAllocThreshold, *entryFunction,
                                     owner, *fibers[0], *memory))
    return 0;
  if (share)
    share->debit(snapshot.units);
  return snapshot.units;
}

VmStepKind Isolate::driveSlice(uint64_t budget, uint64_t& used) {
  used = 0;
  auto& ex = *execution_;
  if (ex.messageLoopOnly) {
    // No fibers to advance: deliver what arrived and report whether anything
    // still can.
    processInbound();
    return isCancelRequested() ? VmStepKind::Finished : VmStepKind::Blocked;
  }

  const auto initializedUnits = budget > 0 ? ex.restoreInitialization(budget) : 0;
  return ex.scheduler.driveSlice(budget, used, [&](uint64_t remaining, uint64_t& took) {
    VmStepInfo snapshot;
    return ex.scheduler.step(ex.fibers, ex.cancelSlots, ex.runQueue, *ex.loadedProgram,
        *ex.entryModuleImage, *ex.entryFunction, *ex.memory, ex.buildRoots,
        ex.host, *this, ex.config.isolates, snapshot, remaining, &took);
  }, initializedUnits);
}

// spec: VM-MACH-005(2)
void Isolate::finishThread(
    const std::shared_ptr<IsolateRegistry>& isolates) {
  // CONTRACT-HOST-015(2),(5): report on the owner before tearing down the
  // program or making the exit visible. Startup/boundary failures have no
  // scheduler trap and therefore no frames.
  if (isolates && isolates->trapStream().write && !exit_.ok) {
    const auto* program = execution_ ? execution_->loadedProgram : nullptr;
    const auto* terminal = execution_ ? execution_->scheduler.terminalResult() : nullptr;
    if (terminal && terminal->trapped) {
      isolates->trapStream().report(program, *terminal, id_, spawner_);
    } else {
      VmExecResult failure;
      failure.trapped = true;
      failure.code = exit_.code;
      failure.codeName.swap(exit_.codeName);
      failure.trapMsg.swap(exit_.trapMessage);
      isolates->trapStream().report(program, failure, id_, spawner_);
      failure.codeName.swap(exit_.codeName);
      failure.trapMsg.swap(exit_.trapMessage);
    }
  }
  if (isolates)
    isolates->unpublishPorts(id_);
  deactivatePorts();
  if (execution_)
    endExecutionRequests();
  execution_.reset();
  driveStarted_ = false;
  startup_.reset();
  ports_.clear();
  inbound_.discardAll();
  if (budget_) budget_->retireHeapQuota();
  // Budget returns before the exit is published, so a joiner that observes
  // completion can spend it again.
  releaseHeldBudget();
  if (ownsUnitAllowance_)
    exit_.unitsUsed = static_cast<int64_t>(std::min(unitAllowance_->used(), uint64_t{INT64_MAX}));
  inbound_.wakeAll();
  resultPublished_.store(true, std::memory_order_release);

  std::unique_lock<std::mutex> completionLock(completionMu_);
  threadExited_ = true;
  if (machineDriven_) {
    // This drive ran on the host thread; there is no worker thread to wait
    // for. Releasing completion here lets the same host observe and join it.
    completionLock.unlock();
    completionCv_.notify_all();
    return;
  }
  // The lock is released and waiters are notified only after the native
  // thread has actually exited. isDone() therefore cannot expose the narrow
  // pre-exit window that made an intrinsic-side join blocking.
  std::notify_all_at_thread_exit(completionCv_, std::move(completionLock));
}

void Isolate::endExecutionRequests() {
  for (const auto& fiber : execution_->fibers.live()) {
    if (fiber)
      endServiceCall(*this, *fiber);
  }
}

void Isolate::endMachineDrive(uint64_t* used) {
  metering::Meter meter(stepShare(), unitAllowance().get());
  metering::Meter::Scope scope(used || unitAllowance() ? &meter : nullptr);
  metering::Meter::Boundary boundary;
  if (execution_ && !execution_->messageLoopOnly) {
    if (const auto* terminal = execution_->scheduler.terminalResult()) {
      execution_->finish(*terminal);
    }
  } else if (execution_ && exit_.code == TrapCode::None) {
    exit_.ok = true;
  }
  if (used)
    *used = metering::saturatingAdd(*used, meter.used());
  boundary.finish();
  const auto isolates = execution_ ? execution_->config.isolates : nullptr;
  finishThread(isolates);
  if (isolates)
    isolates->notifySchedulers();
}

// Drive this isolate's scheduler until its execution ends. This is the
// thread-backed drive; a stepped drive reuses the same state through
// FiberSchedulerState::step (HOST-WASM-STEP).
VmExecResult Isolate::driveToCompletion() {
  auto& ex = *execution_;
  ex.restoreInitialization(UINT64_MAX);
  return ex.scheduler.run(
      ex.fibers,
      ex.cancelSlots,
      ex.runQueue,
      *ex.loadedProgram,
      *ex.entryModuleImage,
      *ex.entryFunction,
      *ex.memory,
      ex.buildRoots,
      ex.host,
      *this,
      ex.config.isolates);
}

void Isolate::threadMain(Startup& startup) {
  const bool ready = startup.prepared ? *startup.prepared : prepareExecution(startup);
  if (!ready || !execution_->startNativeExecution())
    return;
  publishBootstrapReady(startup);
  if (execution_->messageLoopOnly) {
    runLoop();
    exit_.ok = true;
    return;
  }
  const auto result = driveToCompletion();
  metering::Meter meter(stepShare(), unitAllowance().get());
  metering::Meter::Scope scope(stepShare() || unitAllowance() ? &meter : nullptr);
  metering::Meter::Boundary boundary;
  execution_->finish(result);
}

void Isolate::runLoop() {
  // Simple event loop for isolates without entry function
  while (!isCancelRequested()) {
    const auto delivered = processInbound();

    // Sleep on the scheduler-specific OS primitive. Messages and cancellation
    // both signal it, so no timeout-based polling is required.
    if (delivered == 0) {
      schedulerSignalValue->wait(-1);
    }
  }
}

// spec: VM-PORT-003(2)
size_t Isolate::processInbound() {
  std::vector<Message> drained;
  inbound_.drain(drained);
  const auto count = drained.size();
  for (auto& msg : drained) {
    metering::visitGraphNode();
    if (msg.kind == MsgKind::Control)
      handleControlMessage(msg);
    else
      deliver(std::move(msg));
  }
  return count;
}

void Isolate::deliver(Message msg) {
  PortState* ps = ports_.get(msg.dest);
  if (!ps) {
    // Port no longer exists - drop message
    return;
  }
  
  // Add message to port's inbox
  ps->inbox.push_back(std::move(msg));
}

void Isolate::handleControlMessage(const Message& msg) {
  switch (msg.controlCode) {
    case ControlCode::Cancel:
      // Set cancel flag - fibers will check at yield points
      cancelRequested_.store(true, std::memory_order_release);
      break;
      
    case ControlCode::Shutdown:
      // Graceful shutdown - same as cancel for now
      cancelRequested_.store(true, std::memory_order_release);
      break;
      
    case ControlCode::None:
    default:
      // Unknown control code - ignore
      break;
  }
}

}  // namespace caldril::vm
