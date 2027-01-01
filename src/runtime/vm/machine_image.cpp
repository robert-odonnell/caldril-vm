#include "runtime/vm/image_codec.h"

#include "caldril/caldril_host.h"
#include "runtime/vm/isolate/budget.h"
#include "runtime/vm/memory/allocation_budget.h"
#include "runtime/vm/services/world_service.h"
#include "runtime/vm/work_meter.h"

namespace caldril::vm {
namespace {
constexpr size_t digestBytes = 32;
constexpr size_t maxImageBytes = 512u * 1024u * 1024u;

auto digest(std::span<const uint8_t> bytes) {
  return moduleSha256(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
}
} // namespace

const char* machineImageBuild() noexcept { return CALDRIL_IMAGE_BUILD; }

// spec: CONTRACT-HOST-016(3)
void writeMachineImage(ImageState state, SnapshotContext& context, std::vector<uint8_t>& bytes) {
  ImageStream::require(context.maxBytes > digestBytes && context.maxBytes <= maxImageBytes,
                       "invalid snapshot byte limit");
  std::vector<uint8_t> result;
  MachineImage(state, context, result).transfer();
  const auto hash = digest(result);
  ImageStream::require(result.size() <= context.maxBytes - hash.size(), "snapshot byte limit exceeded");
  result.insert(result.end(), hash.begin(), hash.end());
  bytes.swap(result);
}

// spec: CONTRACT-HOST-016(3)
void readMachineImage(ImageState state, SnapshotContext& context, std::span<const uint8_t> bytes) {
  ImageStream::require(bytes.size() > digestBytes && bytes.size() <= maxImageBytes &&
                       bytes.size() <= context.maxBytes, "invalid image size");
  const auto body = bytes.first(bytes.size() - digestBytes);
  const auto hash = digest(body);
  ImageStream::require(std::ranges::equal(hash, bytes.last(hash.size())), "invalid image digest");
  MachineImage(state, context, body).transfer();
}

void MachineImage::identity() {
  fixed("CDSN", 4, "unknown image format");
  expect(uint32_t{1}, "incompatible image version");
  expect(uint32_t{RILL_ABI_VERSION}, "incompatible host ABI");
  fixed(CALDRIL_IMAGE_BUILD, sizeof(CALDRIL_IMAGE_BUILD) - 1, "incompatible machine build");
  require(!header.modules.empty(), "program has no byte identity");
  expect(static_cast<uint32_t>(header.modules.size()), "different module count");
  for (const auto& hash : header.modules)
    fixed(hash.data(), hash.size(), "different module bytes");
  expect(s.entry.moduleIndex, "different entry module");
  expect(s.entry.funcIndex, "different entry function");

  // Resolve all handles from the fresh isolate. The digest also pins the
  // assignment of ambient capability slots. No grant is installed from a file.
  require(s.isolate.authority().liveCount() == s.config.rootGrants.size(),
          "non-ambient capabilities are not portable");
  require(s.isolate.ports().size() == 0, "open ports are not portable");
  std::vector<uint8_t> signature;
  ImageStream descriptor(signature, maxImageBytes);
  for (size_t index = 1; index < kServiceKindCount; ++index) {
    auto kind = static_cast<ServiceKind>(index);
    auto handle = s.isolate.ambientCapability(kind);
    auto rights = s.isolate.ambientRights(kind);
    auto reg = s.host.services ? s.host.services->find(kind) : nullptr;
    bool present = reg != nullptr;
    descriptor.fields(kind, handle, rights, present);
    if (!reg) continue;
    require(!reg->terminated(), "service terminated");
    const auto& contract = reg->contract();
    auto id = contract.id(), version = contract.version(), domain = contract.rightsDomain();
    descriptor.fields(id, version, domain);
    descriptor.count(contract.operations().size(), UINT32_MAX);
    for (auto op : contract.operations()) descriptor.fields(op.op, op.anyOfRights, op.waits);
  }
  const auto hash = digest(signature);
  fixed(hash.data(), hash.size(), "different service signature or current grants");

  auto& limit = s.config.rootBudget;
  constexpr auto mismatch = "different machine budget";
  expect(header.stepLimit, mismatch);
  expect(limit.isolates, mismatch);
  expect(limit.fibers, mismatch);
  expect(limit.queueCapacity, mismatch);
  expect(limit.inflightRequests, mismatch);
  expect(limit.maxCallDepth, mismatch);
  expect(limit.maxHeapBytes, mismatch);
  expect(limit.maxSingleAllocationBytes, mismatch);
  expect(limit.maxLiveAllocations, mismatch);
  expect(limit.maxNativeCalls, mismatch);
  expect(s.config.gcAllocThreshold, "different GC settings");
  expect(s.config.randomSeed.has_value(), "different random source");
  if (s.config.randomSeed) expect(*s.config.randomSeed, "different random seed");

  fields(header.steps, header.requestId);
  require(header.steps <= header.stepLimit && header.requestId > 0 && header.requestId < UINT64_MAX, "invalid step or call counter");
  if (reading()) s.config.stepShare->debit(header.steps);
  require(s.config.stepShare->accounting().used == header.steps &&
          s.config.stepShare->remaining() == header.stepLimit - header.steps,
          "inconsistent execution allowance");
}

// The wire carries a logical kind in each capability slot. Even a correctly
// bound image cannot install a capability into the fresh authority table.
int32_t MachineImage::capability(int32_t handle) {
  uint32_t kind = 0;
  if (!reading() && handle) {
    const auto* cap = s.isolate.authority().resolve(handle);
    require(cap && cap->target.kind == CapabilityKind::Service, "non-service capability");
    kind = static_cast<uint32_t>(cap->target.service);
    require(s.isolate.ambientCapability(cap->target.service) == handle, "non-ambient capability");
  }
  scalar(kind);
  if (!kind) return 0;
  require(kind < kServiceKindCount, "invalid capability kind");
  const auto current = s.isolate.ambientCapability(static_cast<ServiceKind>(kind));
  require(current != 0, "missing service grant");
  return current;
}

void MachineImage::transfer() {
  identity();
  auto* rng = s.isolate.random();
  expect(rng != nullptr, "different random state");
  if (rng) {
    scalar(rng->seeds_);
    for (auto& word : rng->state_) scalar(word);
    require(std::ranges::any_of(rng->state_, [](auto n) { return n != 0; }));
  }
  auto& init = s.isolate.moduleStates();
  numbers(init.states, s.program.modules.size());
  auto next = static_cast<uint32_t>(init.nextInitializer);
  fields(next, init.activeModule);
  require(init.states.size() == s.program.modules.size() &&
          next <= s.program.initializationOrder.size() + s.program.entryRuns.size() &&
          init.activeModule >= -1 && init.activeModule < static_cast<int64_t>(init.states.size()),
          "invalid module state");
  if (reading()) init.nextInitializer = next;
  issued = count(s.fibers.issued, maxRecords, 0);
  require(issued != 0);
  if (reading()) s.fibers.issued = issued;
  heap();
  for (auto ref : init.states)
    require(ref == 0 || (ref > 0 && s.memory.isLiveReference(ref)), "invalid module state handle");
  fibers();
  service();
  scheduler();
  counters();
  if (reading()) checkReachability();
  require(finished(), "trailing machine image bytes");
}

void MachineImage::service() {
  require(pending >= 0 && s.fibers[pending], "expected one parked service call");
  auto& f = *s.fibers[pending];
  ServiceRequest request;
  if (!reading()) {
    require(f.serviceCall && f.serviceCall->deferred && f.serviceCall->budgetCharged &&
            !f.serviceCall->completed() && !f.serviceCall->ended(), "call is no longer pending");
    const auto& saved = f.serviceCall->request();
    require(!saved.deadline, "a request deadline is an additional wake source");
    request.service = saved.service;
    request.op = saved.op;
    require(saved.rights == s.isolate.ambientRights(saved.service) && saved.client == s.isolate.id(),
            "request does not use an ambient grant");
  }
  fields(request.service, request.op);
  const auto reg = s.host.services ? s.host.services->find(request.service) : nullptr;
  require(reg && !reg->terminated(), "service is not bound");
  const auto& contract = reg->contract();
  expect(contract.id(), "different pending contract");
  expect(contract.version(), "different pending version");
  request.client = s.isolate.id();
  request.rights = s.isolate.ambientRights(request.service);
  const auto* op = contract.find(request.op);
  require(op && (request.rights & op->anyOfRights) && f.holdsTurn == !op->waits,
          "pending operation is not granted or its turn policy changed");
  if (reading()) {
    blob(request.bytes);
    require(reg->admit(), "service has no capacity to reattach the call");
    try {
      f.serviceCall = std::make_shared<ServiceCallState>(
          reg, std::move(request), s.isolate.schedulerSignalHandle());
    } catch (...) {
      reg->release();
      throw;
    }
    f.serviceCall->deferred = true;
    f.serviceCall->budgetCharged = true;
  } else {
    const auto& bytes = f.serviceCall->request().bytes;
    count(bytes.size(), UINT32_MAX);
    append(bytes.data(), bytes.size());
  }
}

void MachineImage::counters() {
  auto a = s.memory.allocationBudget();
  const auto& limits = a->limits;
  expect(a->used, "restored frame and heap charges differ");
  expect(a->liveAllocations, "restored allocation count differs");
  auto depth = a->peakDepth;
  auto peak = a->peak, live = a->peakLiveAllocations, calls = a->nativeCalls;
  fields(peak, depth, live, calls);
  require(peak >= a->peak && peak <= limits.maxHeapBytes &&
          live >= a->peakLiveAllocations && live <= limits.maxLiveAllocations &&
          depth >= a->peakDepth && depth <= limits.maxCallDepth && calls <= limits.maxNativeCalls,
          "inconsistent allocation counters");
  if (reading()) {
    a->peak = peak;
    a->peakDepth = depth;
    a->peakLiveAllocations = live;
    a->nativeCalls = calls;
  }

  const auto node = s.isolate.budget();
  const uint64_t charges[kBudgetResourceCount]{0, chargedFibers, 0, 1, a->used};
  for (size_t i = 0; i < kBudgetResourceCount; ++i) {
    auto resource = static_cast<BudgetResource>(i);
    auto used = node->used(resource), high = node->peak(resource);
    fields(used, high);
    if (used != charges[i] || high < used || high > node->limit(resource))
      throw ImageError("inconsistent resource " + std::to_string(i) + " usage " +
                       std::to_string(used) + " expected " + std::to_string(charges[i]) +
                       " peak " + std::to_string(high));
    require(resource != BudgetResource::Isolates || !high, "child isolates are not portable");
    if (reading()) {
      if (resource != BudgetResource::HeapBytes && used)
        require(s.isolate.chargeBudget(resource, static_cast<uint32_t>(used)), "resource limit exceeded");
      require(node->used(resource) == used && node->peak(resource) <= high,
              "inconsistent restored subtree usage");
      node->peak_[i].store(high);
    }
  }
}
} // namespace caldril::vm
