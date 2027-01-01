// Module initialization and per-isolate module state
//. See module_initialization.h.

#include "runtime/vm/module_initialization.h"

#include <algorithm>
#include <limits>
#include <map>
#include <new>
#include <queue>
#include <string_view>

#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/vm_decode.h"
#include "runtime/vm/memory/memory_manager.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/vm_fibers.h"
#include "runtime/vm/vm_traps.h"

namespace caldril::vm {

namespace {

bool fail(std::string* error, std::string message) {
  if (error) *error = std::move(message);
  return false;
}

std::string_view text(const ModuleImage& image, uint32_t sid) {
  return sid < image.stringPool.size() ? std::string_view(image.stringPool[sid]) : std::string_view();
}

std::string_view moduleName(const ModuleImage& image) { return text(image, image.moduleNameSid); }

// spec: VM-LOAD-018(1) — the initializer is a closed
// function of the module with no parameters and a void result, that no export
// and no closure names; the state type is a non-generic class the module owns.
bool checkModule(const ModuleImage& image, std::size_t moduleIndex, LoadedProgram& out,
                 std::string* error) {
  const auto& init = *image.moduleInitialization;
  const auto where = "vm.load: module initialization of '" + std::string(moduleName(image)) + "' ";
  const auto f = init.initializer;
  if (f >= image.functions.size() || f >= image.rmodFunctions.size())
    return fail(error, where + "names no closed function");
  const auto& record = image.rmodFunctions[f];
  if (!record.signature.parameters.empty() || image.functions[f].argCount != 0)
    return fail(error, where + "names an initializer that takes parameters");
  const auto result = record.signature.returnType.typeIndex;
  if (result >= image.rmodTypes.size() || image.rmodTypes[result].kind != RmodTypeKind::BuiltIn ||
      image.rmodTypes[result].builtInKind != RmodBuiltInType::Void)
    return fail(error, where + "names an initializer that returns a value");
  for (const auto& exported : image.rmodExportedCallables)
    if (!exported.bodyIsTemplate && exported.bodyIndex == f)
      return fail(error, where + "names an exported function as its initializer");
  for (const auto& closure : image.rmodClosures)
    if (closure.functionIndex == f)
      return fail(error, where + "names a closure body as its initializer");

  const auto stateType = init.stateTypeIndex;
  if (stateType >= image.rmodTypes.size())
    return fail(error, where + "names no state type");
  const auto& type = image.rmodTypes[stateType];
  if (type.kind != RmodTypeKind::Nominal || type.genericArity != 0 ||
      text(image, type.moduleIdentitySid) != moduleName(image))
    return fail(error, where + "needs a non-generic class of its own module as its state type");
  const auto layout = std::find_if(image.rmodTypeLayouts.begin(), image.rmodTypeLayouts.end(),
      [&](const RmodModuleTypeLayout& candidate) { return candidate.typeIndex == stateType; });
  if (layout == image.rmodTypeLayouts.end() || layout->kind != RmodModuleLayoutKind::HeapObject ||
      layout->isRecord || layout->isCell)
    return fail(error, where + "needs a heap-object class as its state type");
  for (const auto& closure : image.rmodClosures)
    if (closure.environmentTypeIndex == stateType)
      return fail(error, where + "names a closure environment as its state type");
  const auto& ids = out.modules[moduleIndex].rmodTypeRuntimeIds;
  const auto runtimeId = stateType < ids.size() ? ids[stateType] : 0u;
  if (runtimeId == 0 || runtimeId >= out.runtimeTypeKinds.size() ||
      out.runtimeTypeKinds[runtimeId] != RuntimeTypeKind::Class)
    return fail(error, where + "needs a class as its state type");
  out.modules[moduleIndex].moduleStateTypeId = runtimeId;
  return true;
}

using Edges = std::vector<std::vector<std::size_t>>;

// spec: VM-LOAD-018(5) — the effects form a chain iff each depends on
// the preceding effect in topological order. Number effects from one so
// zero means no effect has been reached, even through inert modules.
bool effectsAreOrdered(const std::vector<ModuleImage>& images, const Edges& dependencies,
                       const std::vector<std::size_t>& order) {
  std::vector<std::size_t> latest(images.size(), 0);
  std::size_t previous = 0;
  for (const auto m : order) {
    for (const auto d : dependencies[m])
      latest[m] = std::max(latest[m], latest[d]);
    if (images[m].moduleInitialization->effect == RmodModuleEffect::Effectful) {
      if (latest[m] != previous) return false;
      latest[m] = ++previous;
    }
  }
  return true;
}

void markReachable(std::size_t start, const Edges& edges, std::vector<uint8_t>& marked) {
  std::vector<std::size_t> stack{start};
  while (!stack.empty()) {
    const auto m = stack.back();
    stack.pop_back();
    for (const auto next : edges[m]) {
      if (marked[next]) continue;
      marked[next] = 1;
      stack.push_back(next);
    }
  }
}

} // namespace

// spec: VM-LOAD-018 — the loader links the program's
// initialization order once every type is linked.
bool linkModuleInitialization(const std::vector<ModuleImage>& images, LoadedProgram& out,
                              std::string* error) {
  out.initializationOrder.clear();
  std::map<std::string_view, std::size_t> byName;
  for (std::size_t m = 0; m < images.size(); ++m)
    byName.emplace(moduleName(images[m]), m);

  Edges dependencies(images.size());
  std::vector<std::size_t> nodes;
  std::vector<std::size_t> effectful;
  for (std::size_t m = 0; m < images.size(); ++m) {
    const auto& image = images[m];
    if (!image.moduleInitialization)
      continue;
    if (m > std::numeric_limits<uint16_t>::max())
      return fail(error, "vm.load: too many modules with an initializer");
    if (!checkModule(image, m, out, error))
      return false;
    nodes.push_back(m);
    if (image.moduleInitialization->effect == RmodModuleEffect::Effectful)
      effectful.push_back(m);
    // spec: VM-LOAD-018(2) — every dependency is a
    // loaded module that carries MODULE_INIT itself.
    for (const auto ordinal : image.moduleInitialization->dependencies) {
      // A module file's references are numbered by position (the reader
      // refuses any other numbering), so a dependency is found by its ordinal
      // directly; a search for each one would be quadratic in a module that
      // lists many. An image built in memory may number them otherwise.
      const auto& references = image.rmodModuleReferences;
      const auto reference = ordinal < references.size() && references[ordinal].ordinal == ordinal
          ? references.begin() + ordinal
          : std::find_if(references.begin(), references.end(),
                [&](const RmodModuleReference& candidate) { return candidate.ordinal == ordinal; });
      const auto name = reference == references.end() ? std::string_view() : text(image, reference->identitySid);
      const auto found = byName.find(name);
      if (found == byName.end())
        return fail(error, "vm.load: module initialization of '" + std::string(moduleName(image)) +
                               "' depends on '" + std::string(name) + "', which is not loaded");
      if (!images[found->second].moduleInitialization)
        return fail(error, "vm.load: module initialization of '" + std::string(moduleName(image)) +
                               "' depends on '" + std::string(name) + "', which has no initializer");
      dependencies[m].push_back(found->second);
    }
  }
  if (nodes.empty())
    return true;

  // spec: VM-LOAD-018(3) — a topological order; where
  // the dependencies leave several modules ready, the one whose identity is
  // least, bytewise, comes first, so the order never depends on load order.
  std::vector<std::size_t> pending(images.size(), 0);
  Edges dependents(images.size());
  for (const auto m : nodes) {
    pending[m] = dependencies[m].size();
    for (const auto d : dependencies[m])
      dependents[d].push_back(m);
  }
  const auto byIdentity = [&](std::size_t left, std::size_t right) {
    return moduleName(images[left]) > moduleName(images[right]);
  };
  std::priority_queue<std::size_t, std::vector<std::size_t>, decltype(byIdentity)> ready(byIdentity);
  for (const auto m : nodes)
    if (pending[m] == 0) ready.push(m);
  std::vector<std::size_t> order;
  order.reserve(nodes.size());
  while (!ready.empty()) {
    const auto next = ready.top();
    ready.pop();
    order.push_back(next);
    for (const auto dependent : dependents[next])
      if (--pending[dependent] == 0) ready.push(dependent);
  }

  // spec: VM-LOAD-018(4) — a cycle is refused, naming it.
  if (order.size() != nodes.size()) {
    std::vector<uint8_t> placed(images.size(), 0);
    for (const auto m : order) placed[m] = 1;
    // Walk dependencies from the least unplaced module until one repeats.
    std::vector<std::size_t> unplaced;
    for (const auto m : nodes)
      if (!placed[m]) unplaced.push_back(m);
    std::sort(unplaced.begin(), unplaced.end(),
              [&](std::size_t l, std::size_t r) { return moduleName(images[l]) < moduleName(images[r]); });
    std::vector<std::size_t> path;
    std::vector<int64_t> position(images.size(), -1);
    auto at = unplaced.front();
    while (position[at] < 0) {
      position[at] = static_cast<int64_t>(path.size());
      path.push_back(at);
      std::size_t step = at;
      for (const auto d : dependencies[at])
        if (!placed[d]) { step = d; break; }
      at = step;
    }
    std::string cycle;
    for (auto i = static_cast<std::size_t>(position[at]); i < path.size(); ++i)
      cycle += "'" + std::string(moduleName(images[path[i]])) + "' -> ";
    cycle += "'" + std::string(moduleName(images[at])) + "'";
    return fail(error, "vm.load: module initialization cycle: " + cycle);
  }

  // spec: VM-LOAD-018(5) — two effectful modules the
  // dependencies leave unordered make the program ambiguous, and it is refused,
  // naming both and what made each effectful. No order is chosen for them.
  if (effectful.size() < 2 || effectsAreOrdered(images, dependencies, order)) {
    out.initializationOrder.reserve(order.size());
    for (const auto m : order)
      out.initializationOrder.push_back(static_cast<uint16_t>(m));
    return true;
  }

  // Diagnose the first unordered pair by identity, independently of which
  // link in the chain failed. In a DAG the ancestors and descendants of a
  // module are disjoint, so the two walks can share one set of marks.
  std::sort(effectful.begin(), effectful.end(),
            [&](std::size_t l, std::size_t r) { return moduleName(images[l]) < moduleName(images[r]); });
  std::vector<uint8_t> comparable(images.size());
  for (std::size_t i = 0; i < effectful.size(); ++i) {
    const auto a = effectful[i];
    std::fill(comparable.begin(), comparable.end(), 0);
    markReachable(a, dependencies, comparable);
    markReachable(a, dependents, comparable);
    for (std::size_t j = i + 1; j < effectful.size(); ++j) {
      const auto b = effectful[j];
      if (comparable[b]) continue;
      const auto reason = [&](std::size_t m) {
        return std::string(text(images[m], images[m].moduleInitialization->reasonSid));
      };
      return fail(error, "vm.load: module initialization is ambiguous: '" +
                             std::string(moduleName(images[a])) + "' and '" +
                             std::string(moduleName(images[b])) +
                             "' are both effectful and neither depends on the other ('" +
                             std::string(moduleName(images[a])) + "': " + reason(a) + "; '" +
                             std::string(moduleName(images[b])) + "': " + reason(b) + ")");
    }
  }

  // A broken chain necessarily has an unordered pair, so this is not reached;
  // if it were, the program is still refused, never accepted.
  return fail(error, "vm.load: module initialization is ambiguous: two effectful modules are unordered");
}

namespace {

const VmFunction* initializerFunction(const ModuleImage* image) {
  if (!image || !image->moduleInitialization ||
      image->moduleInitialization->initializer >= image->functions.size())
    return nullptr;
  return &image->functions[image->moduleInitialization->initializer];
}

void pushInitializer(const LoadedProgram& program, Isolate& isolate, Fiber& fiber,
                     IMemoryManager& memory) {
  auto& table = isolate.moduleStates();
  const auto position = table.nextInitializer;
  const auto initializers = program.initializationOrder.size();
  if (position >= initializers + program.entryRuns.size())
    return;
  ++table.nextInitializer;
  const bool isInitializer = position < initializers;
  FuncRef run;
  const VmFunction* function = nullptr;
  if (isInitializer) {
    run.moduleIndex = program.initializationOrder[position];
    const auto* image = program.modules[run.moduleIndex].image;
    function = initializerFunction(image);
    if (function)
      run.funcIndex = static_cast<uint16_t>(image->moduleInitialization->initializer);
  } else {
    run = program.entryRuns[position - initializers];
    function = &program.modules[run.moduleIndex].image->functions[run.funcIndex];
  }
  if (!function)
    throw TrapException(0, TrapCode::InvalidEntry, "module initializer is missing");
  CallFrame frame{};
  frame.moduleIndex = run.moduleIndex;
  frame.funcId = run.funcIndex;
  frame.moduleInitializer = true;
  initializeFrameStorage(fiber, frame, *function, memory,
                         static_cast<uint32_t>(fiber.stack.size() + 1));
  // A file's run publishes no module state: its module's initializer has.
  table.activeModule = isInitializer ? run.moduleIndex : -1;
  fiber.stack.push_back(std::move(frame));
}

} // namespace


namespace {

// New intrinsics must be reviewed for host input and state outside the
// snapshot before the preparation interpreter may dispatch them.
bool initializationIntrinsic(IntrinsicId id) {
  switch (id) {
    case IntrinsicId::Assert:
    case IntrinsicId::StringConcat:
    case IntrinsicId::StringCompare:
    case IntrinsicId::ArrayGet:
    case IntrinsicId::ArraySet:
    case IntrinsicId::ArrayLength:
    case IntrinsicId::ArrayNew:
    case IntrinsicId::StringToUtf8:
    case IntrinsicId::StringFromUtf8:
    case IntrinsicId::BoolToString:
    case IntrinsicId::StringByteLength:
    case IntrinsicId::StringByteAt:
    case IntrinsicId::StringStartsWithAt:
    case IntrinsicId::BoxBool:
    case IntrinsicId::ArraySlice:
    case IntrinsicId::ResultOk:
    case IntrinsicId::ResultError:
    case IntrinsicId::ResultGetTyped:
    case IntrinsicId::BoxF64:
    case IntrinsicId::F64Sqrt:
    case IntrinsicId::F64Floor:
    case IntrinsicId::F64Ceil:
    case IntrinsicId::F64Trunc:
    case IntrinsicId::F64Pow:
    case IntrinsicId::F64Exp:
    case IntrinsicId::F64Log:
    case IntrinsicId::F64Sin:
    case IntrinsicId::F64Cos:
    case IntrinsicId::F64Atan2:
    case IntrinsicId::EqualsBuiltin:
    case IntrinsicId::HashBuiltin:
    case IntrinsicId::ToObject:
    case IntrinsicId::FormatBuiltin:
    case IntrinsicId::TrapSetMessage:
    case IntrinsicId::TrapMessage:
    case IntrinsicId::ArrayAppend:
    case IntrinsicId::SourceNumberToString:
    case IntrinsicId::F64Tan:
    case IntrinsicId::F64Asin:
    case IntrinsicId::ArrayTruncate:
    case IntrinsicId::F64Acos:
    case IntrinsicId::F64Atan:
    case IntrinsicId::F64Sinh:
    case IntrinsicId::F64Cosh:
    case IntrinsicId::F64Tanh:
    case IntrinsicId::F64Asinh:
    case IntrinsicId::F64Acosh:
    case IntrinsicId::F64Atanh:
    case IntrinsicId::F64Log2:
    case IntrinsicId::F64Log10:
    case IntrinsicId::F64Log1p:
    case IntrinsicId::F64Expm1:
    case IntrinsicId::F64Cbrt:
    case IntrinsicId::FiberCurrentId:
    case IntrinsicId::TrapRaise:
    case IntrinsicId::StringCodePoints:
    case IntrinsicId::StringAdvance:
    case IntrinsicId::StringIndexOf:
    case IntrinsicId::TrapSetPayload:
    case IntrinsicId::TrapPayload:
    case IntrinsicId::IsClosure:
    case IntrinsicId::IsArray:
    case IntrinsicId::ArrayGetObject:
    case IntrinsicId::ModuleState:
    case IntrinsicId::ModuleStatePublish:
    case IntrinsicId::StringCut:
    case IntrinsicId::StringUnitLength:
    case IntrinsicId::StringUnitAt:
    case IntrinsicId::StringUnitSlice:
    case IntrinsicId::StringUnitIndexOf:
    case IntrinsicId::StringUnitLastIndexOf:
    case IntrinsicId::StringUnitCompare:
    case IntrinsicId::StringFromUnit:
    case IntrinsicId::StringWellFormed:
    case IntrinsicId::StringToUpperCase:
    case IntrinsicId::StringToLowerCase:
    case IntrinsicId::StringParseF64OrNan:
    // CONTRACT-HOST-012(1), INTRINSIC-010: local computation with metered scratch.
    case IntrinsicId::ReadJson:
    case IntrinsicId::RenderValue:
    case IntrinsicId::LayoutSupports:
    case IntrinsicId::LayoutRead:
    case IntrinsicId::LayoutWrite:
    case IntrinsicId::LayoutHas:
    // CONTRACT-HOST-012(1): a weak table is isolate-local, and a collection
    // falls at the same point in the probe as in an ordinary run.
    case IntrinsicId::WeakRefNew:
    case IntrinsicId::WeakRefDeref:
    case IntrinsicId::WeakTableNew:
    case IntrinsicId::WeakTableGet:
    case IntrinsicId::WeakTableSet:
    case IntrinsicId::WeakTableHas:
    case IntrinsicId::WeakTableDelete:
    // CONTRACT-HOST-012(1): immutable local computation with charged scratch.
    case IntrinsicId::BigIntFromF64:
    case IntrinsicId::BigIntToF64:
    case IntrinsicId::BigIntParse:
    case IntrinsicId::BigIntFormat:
    case IntrinsicId::BigIntUnary:
    case IntrinsicId::BigIntBinary:
    case IntrinsicId::BigIntCompare:
    case IntrinsicId::BigIntCompareNumber:
    case IntrinsicId::BigIntNarrow:
    // INTRINSIC-012(1): synchronous isolate-local computation.
    case IntrinsicId::RegexCheck:
    case IntrinsicId::RegexMatch:
    case IntrinsicId::RegexUnitCheck:
    case IntrinsicId::RegexUnitMatch:
    // INTRINSIC-013(1): fixed buffer and view operations are isolate-local.
    case IntrinsicId::ByteStorageNew:
    case IntrinsicId::ByteStorageView:
    case IntrinsicId::ByteStorageMetadata:
    case IntrinsicId::ByteStorageBuffer:
    case IntrinsicId::ByteStorageReadNumber:
    case IntrinsicId::ByteStorageWriteNumber:
    case IntrinsicId::ByteStorageReadBigInt:
    case IntrinsicId::ByteStorageWriteBigInt:
    case IntrinsicId::ByteStorageRange:
    case IntrinsicId::ByteStorageSet:
    case IntrinsicId::ByteStorageFillNumber:
    case IntrinsicId::ByteStorageFillBigInt:
    case IntrinsicId::ByteStorageCopyWithin:
    case IntrinsicId::ByteStorageFromBytes:
    case IntrinsicId::ByteStorageToBytes:
    case IntrinsicId::ByteStorageReverse:
      return true;
    default:
      return false;
  }
}

} // namespace

// spec: CONTRACT-HOST-012(1)
void checkInitializationInstruction(const DecodedInst& inst, std::string_view function,
                                    uint32_t pc) {
  std::string reason;
  if (inst.op == Op::CALL_NATIVE) {
    reason = "reached CALL_NATIVE";
  } else if (inst.op == Op::FIBER_FORWARD_FAULT) {
    reason = "reached FIBER_FORWARD_FAULT";
  } else if ((inst.op >= Op::FIBER_PENDING && inst.op <= Op::FIBER_REJECT) ||
             (inst.op >= Op::TASK_START && inst.op <= Op::AWAIT)) {
    // CONTRACT-HOST-012(1): the refusal names the reached operation.
    reason = "reached " + std::string(opInfo(inst.op).name) + ", which is unavailable during preparation";
  } else if (inst.op == Op::FIBER_REACT) {
    reason = "reached FIBER_REACT, which schedules a worker";
  } else if (inst.op == Op::ISOLATE_SPAWN) {
    reason = "reached ISOLATE_SPAWN, which checks the spawn grant";
  } else if (inst.op == Op::CALL_INTRINSIC &&
             !initializationIntrinsic(static_cast<IntrinsicId>(inst.a))) {
    const auto* name = intrinsicName(inst.a);
    reason = "reached intrinsic " + (name ? std::string(name) : std::to_string(inst.a)) +
             ", which is unavailable during preparation";
  } else {
    return;
  }
  throw InitializationRefusal{std::move(reason) + " in " + std::string(function) +
                              " at pc " + std::to_string(pc)};
}

// The entry frame has only zero cells until the initializers return. Match
// the shape the collector scans, including which cells it visits as roots.
static bool sameEntryRootScan(const VmFunction& a, const VmFunction& b) {
  return &a == &b ||
      (a.regCount == b.regCount && a.localCount == b.localCount &&
       a.regTypes == b.regTypes && a.localTypes == b.localTypes &&
       a.regRoles == b.regRoles && a.localRoles == b.localRoles);
}

// spec: VM-ISO-011(1), VM-ISO-011(2)
// spec: OPCODE-007(2)
bool restoreModuleInitialization(const ModuleInitializationSnapshot& snapshot,
                                 uint32_t gcThreshold, const VmFunction& entryFunction,
                                 Isolate& isolate, Fiber& fiber,
                                 IMemoryManager& memory) try {
  if (snapshot.gcThreshold != gcThreshold || !sameEntryRootScan(snapshot.entryFunction, entryFunction))
    return false;
  auto budget = memory.allocationBudget();
  const auto entryBytes = fiber.stack.front().charge.bytes();
  if (entryBytes + snapshot.requiredHeapBytes > budget->limits.maxHeapBytes ||
      snapshot.largestAllocation > budget->limits.maxSingleAllocationBytes ||
      snapshot.peakLiveAllocations > budget->limits.maxLiveAllocations ||
      snapshot.peakDepth > budget->limits.maxCallDepth)
    return false;

  const auto firstFrameBytes = fiber.stack.size() == 2 ? fiber.stack.back().charge.bytes() : 0;
  const auto extraBytes = snapshot.heapBytes > firstFrameBytes ? snapshot.heapBytes - firstFrameBytes : 0;
  struct SnapshotReservation {
    Budget* quota;
    uint32_t bytes;
    ~SnapshotReservation() { if (quota && bytes) quota->release(BudgetResource::HeapBytes, bytes); }
  };
  auto* quota = budget->subtree.get();
  if (quota && extraBytes &&
      !quota->charge(BudgetResource::HeapBytes, static_cast<uint32_t>(extraBytes)))
    return false;
  SnapshotReservation reservation{quota, static_cast<uint32_t>(extraBytes)};

  // The clone replaces setup storage. Its measured logical prefix is
  // charged by the caller after installation succeeds.
  AllocationScope unchargedCopy(nullptr);
  metering::Meter::Scope unmeteredCopy(nullptr);
  auto heap = snapshot.heap;
  auto moduleStates = snapshot.moduleStates;
  auto pendingThrowMessage = snapshot.pendingThrowMessage;

  reservation.bytes = 0;
  if (firstFrameBytes) {
    // The reservation now accounts for the replacement bytes, so return
    // only the surplus when destroying the original frame.
    fiber.stack.back().charge.hand(std::min(firstFrameBytes, snapshot.heapBytes));
    fiber.stack.pop_back();
  }

  budget->used = entryBytes + snapshot.heapBytes;
  budget->peak = entryBytes + snapshot.peakHeapBytes;
  budget->liveAllocations = snapshot.liveAllocations;
  budget->peakLiveAllocations = snapshot.peakLiveAllocations;
  budget->peakDepth = snapshot.peakDepth;
  static_cast<GcMemoryManager&>(memory).installInitializationHeap(std::move(heap));
  isolate.moduleStates() = std::move(moduleStates);
  fiber.nextFrameId = snapshot.nextFrameId;
  fiber.pendingThrowMessage = std::move(pendingThrowMessage);
  fiber.pendingThrowPayload = snapshot.pendingThrowPayload;
  return true;
} catch (const std::bad_alloc&) {
  return false;
}

// spec: VM-EXEC-016(1), VM-ISO-009(2)
// The fresh path runs the initializers in order on the entry fiber.
void beginModuleInitialization(const LoadedProgram& program, Isolate& isolate, Fiber& fiber,
                               IMemoryManager& memory) {
  auto& table = isolate.moduleStates();
  metering::fillCells(table.states, program.modules.size(), 0, 4);
  table.nextInitializer = 0;
  table.activeModule = -1;
  pushInitializer(program, isolate, fiber, memory);
}

// spec: VM-EXEC-016(2) — an initializer returns to no
// caller, having published its module's state.
void finishModuleInitializer(const LoadedProgram& program, Isolate& isolate, Fiber& fiber,
                             IMemoryManager& memory, uint32_t pc) {
  auto& table = isolate.moduleStates();
  const auto moduleIndex = fiber.stack.back().moduleIndex;
  if (moduleIndex >= table.states.size() || table.states[moduleIndex] == 0)
    throw TrapException(pc, TrapCode::InvalidIntrinsic,
                        "module initializer returned without publishing its module state");
  fiber.stack.pop_back();
  table.activeModule = -1;
  pushInitializer(program, isolate, fiber, memory);
}

} // namespace caldril::vm
