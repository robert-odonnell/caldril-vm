// Garbage Collected Heap
//
// This file implements a tracing garbage collector for the VM runtime.
// The GC manages:
// - String objects (immutable text)
// - Array objects (typed homogeneous collections)
// - Class objects (instances with fields)
// Uses mark-and-sweep collection with free lists for allocation efficiency

#include "runtime/vm/vm_fibers.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/preparation_work.h"

#include <cstring>
#include <limits>
#include "runtime/vm/natives/natives.h"
#include "runtime/vm/vm_exec_internal.h"

namespace caldril::vm {
namespace {
constexpr uint64_t kWeakTableBytes = 48;
constexpr uint64_t kWeakEntryBytes = 48;

void meterWeakLookup(uint64_t stored) {
  const auto work = weakTableSearchWork(stored);
  PreparationWork::debit(work);
  metering::work(work);
}
}

// spec: VM-GC-003(2). A few large arrays can outweigh thousands
// of small strings. Check growth between the usual slot counts.
static constexpr uint32_t growthInterval = 8;
static constexpr uint64_t growthFloor = 96 * 1024;

// Constructor: Initialize GC heaps and allocate slot 0 (null slot)
GcMemoryManager::GcMemoryManager(const VmConfig& config) : allocationBudget_(std::make_shared<AllocationBudget>(config.rootBudget)), gcAllocThreshold(config.gcAllocThreshold != 0 ? config.gcAllocThreshold : kDefaultGcAllocThreshold),
    collectionsFollowGrowth_(config.gcAllocThreshold == 0), nextCollectionCheck_(collectionsFollowGrowth_ ? growthInterval : gcAllocThreshold) {
  stringHeap.push_back(StrSlot{});
  arrayHeap.push_back(ArrSlot{});
  objectHeap.push_back(ObjSlot{});
}

GcMemoryManager::InitializationHeap GcMemoryManager::takeInitializationHeap() {
  finishTurn();
  InitializationHeap heap{{}, {}, {}, {}, {}, {}, allocCountSinceGc, lastIdentity_,
                          std::move(stringRegions), std::move(arrayRegions), std::move(objectRegions)};
  heap.strings.swap(stringHeap);
  heap.arrays.swap(arrayHeap);
  arrayBacking_ = 0;
  heap.objects.swap(objectHeap);
  heap.freeStrings.swap(freeStrings);
  heap.freeArrays.swap(freeArrays);
  heap.freeObjects.swap(freeObjects);
  return heap;
}

void GcMemoryManager::installInitializationHeap(InitializationHeap&& heap) {
  uint64_t backing = 0;
  for (const auto& array : heap.arrays)
    if (array.live) backing += array.items.reservedBytes();
  if (backing > allocationBudget_->limits.maxHeapBytes)
    throw TrapException(0, TrapCode::BudgetExhausted, "array backing budget exhausted");
  stringHeap.swap(heap.strings);
  arrayHeap.swap(heap.arrays);
  arrayBacking_ = backing;
  objectHeap.swap(heap.objects);
  freeStrings.swap(heap.freeStrings);
  freeArrays.swap(heap.freeArrays);
  freeObjects.swap(heap.freeObjects);
  stringRegions = std::move(heap.stringRegions);
  arrayRegions = std::move(heap.arrayRegions);
  objectRegions = std::move(heap.objectRegions);
  allocCountSinceGc = heap.allocationsSinceCollection;
  lastIdentity_ = heap.lastIdentity;
}

// spec: VM-NATIVE-005(4)
GcMemoryManager::~GcMemoryManager() {
  finishTurn();
  // The heap is dying: from here on nothing may allocate into it or collect
  // it, including the finalisers run below.
  finalizing_ = true;
  for (auto& slot : stringHeap)
    if (slot.live) { slot.live = false; allocationBudget_->releaseSlot(slot.text().size() + 32); }
  for (auto& slot : arrayHeap)
    if (slot.live) { slot.live = false; allocationBudget_->releaseSlot(slot.items.byteSize() + 32); }
  for (auto& slot : objectHeap) {
    // Preserve which slots need finalising without growing a queue.
    slot.mark = std::exchange(slot.live, false);
    if (!slot.mark) continue;
    allocationBudget_->releaseSlot(static_cast<uint64_t>(slot.fields.size() + slot.bigInt.size()) * 4 + 32);
    releaseWeakTable(slot);
    releaseBytePayload(slot);
  }
  hostObjects_.clear();
  // A destructor must not throw; a finaliser that does loses only its own
  // notification, never the others'.
  if (!hostFinalizer_)
    return;
  const auto finalize = [&](const auto& key) {
    try {
      hostFinalizer_(key.first, key.second);
    } catch (...) {
    }
  };
  for (const auto& key : pendingFinalizers_)
    finalize(key);
  for (const auto& slot : objectHeap) {
    if (!slot.mark) continue;
    if (const auto key = hostObjectKey(slot); key && !retained_.count(*key))
      finalize(*key);
  }
}

std::optional<std::pair<uint32_t, uint64_t>> GcMemoryManager::hostObjectKey(const ObjSlot& slot) const {
  if (slot.typeId != kHostObjectTypeId || slot.fields.size() < HostObjectLayout::Slots)
    return std::nullopt;
  const auto low = static_cast<uint32_t>(slot.fields[HostObjectLayout::IdLowSlot]);
  const auto high = static_cast<uint32_t>(slot.fields[HostObjectLayout::IdHighSlot]);
  const auto library = static_cast<uint32_t>(slot.fields[HostObjectLayout::LibrarySlot]);
  const auto id = (static_cast<uint64_t>(high) << 32) | low;
  return std::pair{library, id};
}

// spec: VM-NATIVE-005(4)
void GcMemoryManager::queueHostFinalizer(const ObjSlot& slot) {
  const auto key = hostObjectKey(slot);
  if (!key)
    return;
  if (hostFinalizer_ && !retained_.count(*key))
    pendingFinalizers_.push_back(*key);
  hostObjects_.erase(*key);
}

// Run the finalisers a completed sweep queued. The heap is consistent before
// the first one runs; while they run, allocation is refused and collection
// deferred. If one throws, the rest stay queued for the next collection or
// the heap's destruction.
void GcMemoryManager::runHostFinalizers() {
  if (pendingFinalizers_.empty() || finalizing_)
    return;
  struct Finalizing {
    bool& flag;
    explicit Finalizing(bool& value) : flag(value) { flag = true; }
    ~Finalizing() { flag = false; }
  } finalizing{finalizing_};
  metering::Meter::Scope hostWork(nullptr);
  for (std::size_t i = 0; i < pendingFinalizers_.size(); ++i) {
    try {
      if (hostFinalizer_) hostFinalizer_(pendingFinalizers_[i].first, pendingFinalizers_[i].second);
    } catch (...) {
      pendingFinalizers_.erase(pendingFinalizers_.begin(),
                               pendingFinalizers_.begin() + static_cast<std::ptrdiff_t>(i) + 1);
      throw;
    }
  }
  pendingFinalizers_.clear();
}

void GcMemoryManager::refuseDuringFinalization() const {
  if (finalizing_)
    throw TrapException(0, TrapCode::InvalidHandle,
                        "heap allocation during host finalization");
}

int32_t GcMemoryManager::findHostObject(uint32_t library, uint64_t id) const {
  const auto found = hostObjects_.find({library, id});
  return found == hostObjects_.end() ? 0 : found->second;
}

void GcMemoryManager::rememberHostObject(uint32_t library, uint64_t id, int32_t handle) {
  hostObjects_[{library, id}] = handle;
}

// The generation belongs to the slot. Cached answers belong to its new value.
// spec: VM-GC-002(1)
void GcMemoryManager::publishString(uint32_t index, utf8::TextFacts facts) noexcept {
  auto& slot = stringHeap[index];
  slot.textShape = facts.shape;
  slot.codePoints = facts.codePoints;
  slot.units = facts.units;
  slot.lastPlace = {};
  slot.mark = false;
  slot.live = true;
  stringRegions.publish(index);
}

// spec: VM-CAP-008(6)
void GcMemoryManager::checkBacking(uint64_t extra) const {
  if (arrayBacking_ + extra > allocationBudget_->limits.maxHeapBytes)
    throw TrapException(0, TrapCode::BudgetExhausted, "array backing budget exhausted");
}

// spec: VM-GC-002(1)
void GcMemoryManager::publishArray(uint32_t index, uint32_t type, bool references, ArrayStorage items) noexcept {
  auto& slot = arrayHeap[index];
  arrayBacking_ += items.reservedBytes();
  slot.items = std::move(items);
  slot.elemTypeId = type;
  slot.elemIsRef = references;
  slot.elementKind = ElementKind::Unknown;
  slot.provisionToken.reset();
  slot.mark = false;
  slot.live = true;
  arrayRegions.publish(index);
}

// Allocate a string object 
// spec: VM-GC-002(1)
int32_t GcMemoryManager::allocString(std::string_view value,
                                          utf8::TextFacts facts, StringCopyWork copy) {
  return allocateString(value, facts, copy, {});
}

int32_t GcMemoryManager::allocStringLiteral(std::shared_ptr<const std::string> literal) {
  const std::string_view value = *literal;
  return allocateString(value, {}, StringCopyWork::Metered, std::move(literal));
}

int32_t GcMemoryManager::allocateString(std::string_view value, utf8::TextFacts facts,
                                       StringCopyWork copy, std::shared_ptr<const std::string> literal) {
  refuseDuringFinalization();
  const auto chargedBytes = value.size() + 32;
  SlotReservation reservation(*allocationBudget_, chargedBytes);
  PreparationWork::debit(value.size());
  const auto setValue = [&](StrSlot& slot) {
    if (literal)
      slot.value = std::move(literal);
    else
      slot.value.emplace<std::string>(value);
  };
  uint32_t idx = 0;
  if (!freeStrings.empty()) {
    idx = freeStrings.back();
    setValue(stringHeap[idx]);
    freeStrings.pop_back();
  } else {
    if (stringHeap.size() > kRefIndexMask)
      throw TrapException(0, TrapCode::InvalidHandle, "heap handle slots exhausted");
    idx = static_cast<uint32_t>(stringHeap.size());
    stringRegions.ensure(idx);
    StrSlot slot{};
    setValue(slot);
    stringHeap.push_back(std::move(slot));
  }
  // Known facts come from the native creating validation pass, which pays
  // for the logical ingress as it walks.
  if (facts.shape == utf8::TextShape::Unknown && copy == StringCopyWork::Metered)
    metering::copyBytes(value.size());
  publishString(idx, facts);
  reservation.commit();
  metering::allocated();
  ++allocCountSinceGc;
  return encodeRef(RefTag::Str, idx, stringHeap[idx].generation);
}

// spec: CONTRACT-NATIVES-008(2), CONTRACT-NATIVES-008(3), CONTRACT-NATIVES-008(4)
int32_t GcMemoryManager::allocStringArray(uint32_t stringType, std::string_view bytes,
                                                std::span<const std::size_t> lengths) {
  refuseDuringFinalization();
  const auto count = lengths.size();
  const auto arrayBytes = ArrayStorage::checkedBytes(4, count);
  const uint64_t allocations = count + 1;
  const auto heapBytes = metering::saturatingAdd(bytes.size(), arrayBytes + 32 * allocations);
  allocationBudget_->checkSingle(arrayBytes + uint64_t{32});
  allocationBudget_->checkBatch(heapBytes, allocations);
  const auto extraStrings = count - std::min(count, freeStrings.size());
  const bool extraArray = freeArrays.empty();
  if (stringHeap.size() + extraStrings > kRefIndexMask + std::size_t{1} ||
      arrayHeap.size() + extraArray > kRefIndexMask + std::size_t{1})
    throw TrapException(0, TrapCode::InvalidHandle, "heap handle slots exhausted");

  // Keep the facts from the creating copy's validating pass.
  // Stage them with the bytes before changing any live slot or accounting.
  struct StagedString {
    std::string bytes;
    utf8::TextFacts facts;
  };
  std::vector<StagedString> strings;
  strings.reserve(count);
  auto remaining = bytes;
  metering::ScanTally ingress;
  for (const auto length : lengths) {
    metering::visitGraphNode();
    if (length > remaining.size())
      throw TrapException(0, TrapCode::InvalidArray, "native string array lengths exceed byte count");
    allocationBudget_->checkSingle(length + uint64_t{32});
    if (length > static_cast<std::size_t>(std::numeric_limits<int32_t>::max()))
      throw TrapException(0, TrapCode::InvalidString, "native string array element is too long");
    const auto text = remaining.substr(0, length);
    const auto facts = utf8::classify(text, &ingress);
    if (!utf8::isUtf8(facts.shape))
      throw TrapException(0, TrapCode::InvalidString, "native string array element is not UTF-8");
    strings.push_back({std::string(text), facts});
    remaining.remove_prefix(length);
  }
  if (!remaining.empty())
    throw TrapException(0, TrapCode::InvalidArray, "native string array lengths do not cover byte count");

  ArrayStorage items;
  {
    // The batch accounts for this backing buffer at commit.
    AllocationScope uncharged(nullptr);
    items = ArrayStorage(4, count);
  }
  const auto oldStrings = stringHeap.size();
  checkBacking(items.reservedBytes());
  const auto oldArrays = arrayHeap.size();
  stringRegions.ensure(oldStrings + extraStrings - 1);
  arrayRegions.ensure(oldArrays + extraArray - 1);
  try {
    stringHeap.resize(oldStrings + extraStrings);
    if (extraArray) arrayHeap.emplace_back();
    allocationBudget_->chargeBatch(heapBytes, allocations);
  } catch (...) {
    while (stringHeap.size() > oldStrings) stringHeap.pop_back();
    if (arrayHeap.size() > oldArrays) arrayHeap.pop_back();
    throw;
  }

  auto nextString = static_cast<uint32_t>(oldStrings);
  for (std::size_t i = 0; i < count; ++i) {
    auto index = nextString;
    if (freeStrings.empty()) {
      ++nextString;
    } else {
      index = freeStrings.back();
      freeStrings.pop_back();
    }
    auto& slot = stringHeap[index];
    slot.value = std::move(strings[i].bytes);
    publishString(index, strings[i].facts);
    items.set(i, encodeRef(RefTag::Str, index, slot.generation));
  }
  const auto index = extraArray ? static_cast<uint32_t>(oldArrays) : freeArrays.back();
  if (!extraArray) freeArrays.pop_back();
  publishArray(index, stringType, true, std::move(items));
  metering::allocated(allocations);
  metering::copyBytes(arrayBytes);
  allocCountSinceGc += static_cast<uint32_t>(allocations);
  return encodeRef(RefTag::Arr, index, arrayHeap[index].generation);
}

// Allocate an array object 
int32_t GcMemoryManager::allocArray(uint32_t elemTypeId, bool elemIsRef,
                                           ArrayStorage items) {
  refuseDuringFinalization();
  const auto chargedBytes = items.byteSize() + 32;
  const bool precharged = items.reservedFor(allocationBudget_);
  SlotReservation reservation(*allocationBudget_, chargedBytes, precharged);
  items.releaseReservation(precharged);
  checkBacking(items.reservedBytes());
  uint32_t idx = 0;
  if (!freeArrays.empty()) {
    idx = freeArrays.back();
    freeArrays.pop_back();
  } else {
    if (arrayHeap.size() > kRefIndexMask)
      throw TrapException(0, TrapCode::InvalidHandle, "heap handle slots exhausted");
    idx = static_cast<uint32_t>(arrayHeap.size());
    arrayRegions.ensure(idx);
    arrayHeap.emplace_back();
  }
  publishArray(idx, elemTypeId, elemIsRef, std::move(items));
  reservation.commit();
  metering::allocated();
  ++allocCountSinceGc;
  return encodeRef(RefTag::Arr, idx, arrayHeap[idx].generation);
}

// Grow the backing storage in its existing heap slot and owning store.
bool GcMemoryManager::appendArray(uint32_t index, const ArrayStorage& values) {
  ArrayViewMut array;
  if (!tryGetArrayMut(index, array) || array.items->width() != values.width())
    return false;
  const auto limit = static_cast<std::size_t>(std::numeric_limits<int32_t>::max());
  if (array.items->size() > limit || values.size() > limit - array.items->size() ||
      values.byteSize() > std::numeric_limits<std::size_t>::max() - array.items->byteSize())
    return false;
  if (!values.empty()) {
    const auto added = values.byteSize();
    HeapReservation reservation(allocationBudget_, added);
    const auto extra = array.items->growthBytes(added);
    checkBacking(extra);
    array.items->append(values);
    arrayBacking_ += extra;
    reservation.commit();
    ++allocCountSinceGc;
  }
  return true;
}

// spec: VM-LAYOUT-009(5). A single store needs no temporary array.
bool GcMemoryManager::appendElement(uint32_t index, int64_t value) {
  ArrayViewMut array;
  if (!tryGetArrayMut(index, array) || array.items->size() >= std::numeric_limits<int32_t>::max())
    return false;
  HeapReservation reservation(allocationBudget_, array.items->width());
  const auto extra = array.items->growthBytes(array.items->width());
  checkBacking(extra);
  array.items->appendElement(value);
  arrayBacking_ += extra;
  reservation.commit();
  ++allocCountSinceGc;
  return true;
}

// Shorten the backing storage in its existing heap slot; the dropped
// elements are no longer reachable through the array.
bool GcMemoryManager::truncateArray(uint32_t index, std::size_t length) {
  ArrayViewMut array;
  if (!tryGetArrayMut(index, array) || length > array.items->size())
    return false;
  const auto released = array.items->byteSize() - length * array.items->width();
  // spec: INTRINSIC-ARRAY-009(3). Reserve before copying. Failure
  // leaves the original length and all aliases intact.
  const auto original = array.items->reservedBytes();
  if (const auto temporary = array.items->replacementBytes(length)) {
    HeapReservation copy(allocationBudget_, temporary);
    array.items->truncate(length);
  } else {
    array.items->truncate(length);
  }
  arrayBacking_ -= original - array.items->reservedBytes();
  allocationBudget_->release(released);
  return true;
}

// Allocate a class object 
int32_t GcMemoryManager::allocObject(uint32_t typeId, uint16_t fieldCount) {
  if (typeId == kBigIntTypeId)
    throw TrapException(0, TrapCode::TypeMismatch, "bigint has no field layout");
  return allocObjectSlot(typeId, fieldCount);
}

int32_t GcMemoryManager::allocObjectSlot(uint32_t typeId, uint16_t fieldCount) {
  refuseDuringFinalization();
  const auto chargedBytes = static_cast<uint64_t>(fieldCount) * 4 + 32;
  SlotReservation reservation(*allocationBudget_, chargedBytes);
  uint32_t idx = 0;
  if (!freeObjects.empty()) {
    idx = freeObjects.back();
    freeObjects.pop_back();
    auto& slot = objectHeap[idx];
    slot.typeId = typeId;
    metering::fillCells(slot.fields, fieldCount, 0, 4);
    slot.live = true;
    slot.mark = false;
  } else {
    if (objectHeap.size() > kRefIndexMask)
      throw TrapException(0, TrapCode::InvalidHandle, "heap handle slots exhausted");
    idx = static_cast<uint32_t>(objectHeap.size());
    objectRegions.ensure(idx);
    ObjSlot slot{};
    slot.live = true;
    slot.mark = false;
    slot.typeId = typeId;
    metering::fillCells(slot.fields, fieldCount, 0, 4);
    objectHeap.push_back(std::move(slot));
  }
  objectRegions.publish(idx);
  reservation.commit();
  metering::allocated();
  ++allocCountSinceGc;
  return encodeRef(RefTag::Obj, idx, objectHeap[idx].generation);
}

// VM-VAL-008, OPCODE-006: publish only a canonical magnitude, and account
// for the entire payload before copying it into the heap.
int32_t GcMemoryManager::allocBigInt(bigint::View value) {
  refuseDuringFinalization();
  if (value.limbs.size() > bigint::maxLimbs ||
      (value.limbs.empty() ? value.negative : value.limbs.back() == 0))
    throw TrapException(0, TrapCode::InvalidHandle, "invalid bigint payload");
  const auto bytes = value.limbs.size() * uint64_t{4};
  allocationBudget_->check(bytes + 32);
  HeapReservation payload(allocationBudget_, bytes);
  PreparationWork::debit(bytes);
  metering::copyBytes(bytes);
  bigint::Payload content(value);
  const auto handle = allocObjectSlot(kBigIntTypeId, 0);
  objectHeap[refSlotIndex(static_cast<uint32_t>(handle) >> 2)].bigInt = std::move(content);
  payload.commit();
  return handle;
}

bool GcMemoryManager::tryGetBigInt(uint32_t index, bigint::View& out) const {
  const auto generation = refGeneration(index);
  index = refSlotIndex(index);
  if (index >= objectHeap.size())
    return false;
  const auto& slot = objectHeap[index];
  if (!slot.live || slot.generation != generation || slot.typeId != kBigIntTypeId)
    return false;
  out = slot.bigInt.view();
  return true;
}

void GcMemoryManager::reserveByteSlots(std::size_t count) {
  const auto added = count > freeObjects.size() ? count - freeObjects.size() : 0;
  const auto maximum = std::size_t{kRefIndexMask} + 1;
  const auto needed = objectHeap.size() + added;
  if (needed > maximum)
    throw TrapException(0, TrapCode::InvalidHandle, "heap handle slots exhausted");
  objectRegions.ensure(needed - 1);
  if (needed > objectHeap.capacity())
    objectHeap.reserve(std::min(maximum, std::max(needed, 2 * objectHeap.capacity())));
}

int32_t GcMemoryManager::publishByteSlot(uint32_t typeId,
                                         std::unique_ptr<byte_views::Payload> payload) {
  auto index = static_cast<uint32_t>(objectHeap.size());
  if (freeObjects.empty()) {
    objectHeap.emplace_back();
  } else {
    index = freeObjects.back();
    freeObjects.pop_back();
  }
  objectRegions.publish(index);
  auto& slot = objectHeap[index];
  slot.typeId = typeId;
  slot.bytes = std::move(payload);
  slot.live = true;
  slot.mark = false;
  return encodeRef(RefTag::Obj, index, slot.generation);
}

// INTRINSIC-013(1), INTRINSIC-013(2): validate and charge both objects
// before making either observable. Staged data does not own a handle.
int32_t GcMemoryManager::allocByteBuffer(uint32_t typeId, uint32_t length,
    std::span<const uint8_t> source, std::optional<InitialByteView> view) {
  refuseDuringFinalization();
  const auto lane = view ? byte_views::width(view->kind) : 1u;
  if (length > byte_views::maximumBytes || lane == 0 || length % lane != 0 ||
      (!source.empty() && source.size() != length))
    throw TrapException(0, TrapCode::InvalidArray, "invalid byte buffer extent");

  const auto count = view ? 2u : 1u;
  const auto bufferBytes = 32 + uint64_t{length};
  const auto viewBytes = 32 + byte_views::descriptorBytes;
  const auto charge = bufferBytes + (view ? viewBytes : 0);
  allocationBudget_->checkSingle(bufferBytes);
  if (view)
    allocationBudget_->checkSingle(viewBytes);
  allocationBudget_->checkBatch(charge, count);
  reserveByteSlots(count);

  PreparationWork::debit(length);
  metering::copyBytes(length);
  auto payload = source.empty()
      ? std::make_unique<byte_views::Payload>(std::in_place_type<byte_views::Buffer>, length, 0)
      : std::make_unique<byte_views::Payload>(std::in_place_type<byte_views::Buffer>,
                                               source.begin(), source.end());
  auto descriptor = view ? std::make_unique<byte_views::Payload>(
      byte_views::View{0, 0, length / lane, view->kind}) : nullptr;
  allocationBudget_->chargeBatch(charge, count);
  const auto buffer = publishByteSlot(typeId, std::move(payload));
  metering::allocated(count);
  allocCountSinceGc += count;
  if (!view)
    return buffer;
  std::get<byte_views::View>(*descriptor).buffer = buffer;
  return publishByteSlot(view->typeId, std::move(descriptor));
}

int32_t GcMemoryManager::allocByteView(uint32_t typeId, byte_views::View view) {
  refuseDuringFinalization();
  uint32_t index = 0;
  HandleError error;
  if (!parseObjectHandle(view.buffer, index, error))
    throw TrapException(0, error.code, error.reason);
  const auto* payload = bytePayload(index);
  const auto* bytes = payload ? std::get_if<byte_views::Buffer>(payload) : nullptr;
  if (!bytes)
    throw TrapException(0, TrapCode::InvalidHandle, "invalid backing buffer handle");
  if (!view.fits(bytes->size()))
    throw TrapException(0, TrapCode::InvalidArray, "invalid byte view extent");
  const auto charge = 32 + byte_views::descriptorBytes;
  allocationBudget_->checkSingle(charge);
  allocationBudget_->checkBatch(charge, 1);
  reserveByteSlots(1);
  auto descriptor = std::make_unique<byte_views::Payload>(view);
  allocationBudget_->chargeBatch(charge, 1);
  metering::allocated();
  ++allocCountSinceGc;
  return publishByteSlot(typeId, std::move(descriptor));
}

const byte_views::Payload* GcMemoryManager::bytePayload(uint32_t index) const {
  const auto generation = refGeneration(index);
  index = refSlotIndex(index);
  if (index >= objectHeap.size())
    return nullptr;
  const auto& slot = objectHeap[index];
  return slot.live && slot.generation == generation
      ? slot.bytes.get() : nullptr;
}

std::optional<std::span<uint8_t>> GcMemoryManager::mutableBufferBytes(uint32_t index) {
  const auto* payload = bytePayload(index);
  auto* bytes = payload ? std::get_if<byte_views::Buffer>(
      const_cast<byte_views::Payload*>(payload)) : nullptr;
  if (!bytes)
    return std::nullopt;
  return std::span<uint8_t>(*bytes);
}

void GcMemoryManager::releaseBytePayload(ObjSlot& slot) {
  if (!slot.bytes)
    return;
  allocationBudget_->release(byte_views::logicalBytes(*slot.bytes));
  slot.bytes.reset();
}

int32_t GcMemoryManager::allocWeakTable() {
  refuseDuringFinalization();
  HeapReservation payload(allocationBudget_, kWeakTableBytes);
  auto entries = std::make_unique<WeakEntries>();
  const auto handle = allocObject(kWeakTableTypeId, 0);
  objectHeap[refSlotIndex(static_cast<uint32_t>(handle) >> 2)].weak = std::move(entries);
  payload.commit();
  return handle;
}

// spec: VM-GC-006(4). Even if the weak reference itself dies, the
// target stays live until the next task. Repeated reads need one root.
void GcMemoryManager::keepThroughTurn(int32_t target) {
  meterWeakLookup(turnRoots_.size());
  if (turnRoots_.contains(target))
    return;
  HeapReservation charge(allocationBudget_, kWeakEntryBytes);
  turnRoots_.insert(target);
  charge.commit();
}

void GcMemoryManager::finishTurn() {
  if (turnRoots_.empty())
    return;
  allocationBudget_->release(turnRoots_.size() * kWeakEntryBytes);
  turnRoots_.clear();
}

// spec: INTRINSIC-008(5). A private one-entry table lets the existing
// weak sweep clear a dead target before the slot can be reused.
int32_t GcMemoryManager::allocWeakReference(int32_t target) {
  const auto handle = allocWeakTable();
  setWeakEntry(handle, target, target);
  findWeakTable(handle)->reference = true;
  keepThroughTurn(target);
  return handle;
}

int32_t GcMemoryManager::dereferenceWeak(int32_t reference) {
  refuseDuringFinalization();
  auto* entries = findWeakTable(reference, true);
  if (!entries)
    throw TrapException(0, TrapCode::InvalidHandle, "invalid weak reference");
  if (entries->empty())
    return kUndefinedHandle;
  const auto target = entries->begin()->first;
  keepThroughTurn(target);
  return target;
}

IMemoryManager::WeakEntries* GcMemoryManager::findWeakTable(int32_t table, bool reference) const {
  uint32_t token = 0;
  HandleError error{};
  if (!parseObjectHandle(table, token, error) || refSlotIndex(token) >= objectHeap.size())
    return nullptr;
  const auto& slot = objectHeap[refSlotIndex(token)];
  if (!slot.live || slot.generation != refGeneration(token))
    return nullptr;
  return slot.weak && slot.weak->reference == reference ? slot.weak.get() : nullptr;
}

const IMemoryManager::WeakEntries* GcMemoryManager::weakEntries(int32_t table) const {
  return findWeakTable(table);
}

void GcMemoryManager::setWeakEntry(int32_t table, int32_t key, int32_t value) {
  refuseDuringFinalization();
  auto* entries = findWeakTable(table);
  if (!entries)
    throw TrapException(0, TrapCode::InvalidHandle, "invalid weak table handle");
  meterWeakLookup(entries->stored);
  const auto position = entries->lower_bound(key);
  if (position != entries->end() && position->first == key) {
    position->second = value;
    return;
  }

  HeapReservation reservation(allocationBudget_, kWeakEntryBytes);
  WeakEntries staging;
  auto entry = staging.extract(staging.emplace(key, value).first);
  entries->insert(position, std::move(entry));
  ++entries->stored;
  reservation.commit();
  metering::allocated();
  ++allocCountSinceGc;
}

bool GcMemoryManager::removeWeakEntry(int32_t table, int32_t key) {
  refuseDuringFinalization();
  auto* entries = findWeakTable(table);
  if (!entries)
    throw TrapException(0, TrapCode::InvalidHandle, "invalid weak table handle");
  meterWeakLookup(entries->stored);
  if (entries->erase(key) == 0)
    return false;
  --entries->stored;
  allocationBudget_->release(kWeakEntryBytes);
  return true;
}

void GcMemoryManager::releaseWeakTable(ObjSlot& slot) {
  if (!slot.weak)
    return;
  allocationBudget_->release(kWeakTableBytes + slot.weak->size() * kWeakEntryBytes);
  slot.weak.reset();
}

// Get string value by index, returning false if invalid/dead/store-dead
bool GcMemoryManager::tryGetString(uint32_t index, std::string_view& out) const {
  const auto generation = refGeneration(index);
  index = refSlotIndex(index);
  if (index >= stringHeap.size())
    return false;
  const auto& slot = stringHeap[index];
  if (!slot.live || slot.generation != generation)
    return false;
  out = slot.text();
  return true;
}

// The string's view and its text shape, computed on demand if still unknown.
bool GcMemoryManager::tryGetStringText(uint32_t index, std::string_view& out,
                                       utf8::TextFacts& facts) {
  const auto generation = refGeneration(index);
  index = refSlotIndex(index);
  if (index >= stringHeap.size())
    return false;
  auto& slot = stringHeap[index];
  if (!slot.live || slot.generation != generation)
    return false;
  if (slot.textShape == utf8::TextShape::Unknown) {
    PreparationWork::debit(slot.text().size());
    const auto computed = utf8::classify(slot.text());
    slot.textShape = computed.shape;
    slot.codePoints = computed.codePoints;
    slot.units = computed.units;
  }
  out = slot.text();
  facts = {slot.textShape, slot.codePoints, slot.units};
  return true;
}

// INTRINSIC-STRING-021. Whoever made the string may have said its shape and not its units.
bool GcMemoryManager::tryGetStringUnits(uint32_t index, utf16::Text& out) {
  utf8::TextFacts facts{};
  if (!tryGetStringText(index, out.bytes, facts))
    return false;
  auto& slot = stringHeap[refSlotIndex(index)];
  if (slot.units < 0) {
    if (slot.textShape == utf8::TextShape::Ascii) {
      slot.units = static_cast<int32_t>(out.bytes.size());
    } else if (slot.textShape != utf8::TextShape::IllFormed) {
      PreparationWork::debit(out.bytes.size());
      slot.units = utf8::classify(out.bytes).units;
    }
    facts.units = slot.units;
  }
  out.facts = facts;
  out.last = &slot.lastPlace;
  return true;
}

bool GcMemoryManager::sealProviderArray(uint32_t index, uint32_t token) {
  ArrayViewMut array;
  if (!tryGetArrayMut(index, array) || !array.elemIsRef)
    return false;
  arrayHeap[refSlotIndex(index)].provisionToken = token;
  return true;
}

uint32_t GcMemoryManager::identityNumber(int32_t handle) {
  const auto token = static_cast<uint32_t>(handle) >> 2;
  const auto index = refSlotIndex(token);
  const auto number = [&](auto& heap) -> uint32_t {
    if (handle <= 0 || index == 0 || index >= heap.size())
      return 0;
    auto& slot = heap[index];
    if (!slot.live || slot.generation != refGeneration(token))
      return 0;
    // The number wraps past 2^32 hashed references: it only spreads keys.
    if (slot.identity == 0 && (slot.identity = ++lastIdentity_) == 0)
      slot.identity = ++lastIdentity_;
    return slot.identity;
  };
  switch (static_cast<RefTag>(handle & kRefTagMask)) {
    case RefTag::Str: return number(stringHeap);
    case RefTag::Arr: return number(arrayHeap);
    case RefTag::Obj: return number(objectHeap);
    default: return 0;
  }
}

// spec: VM-GC-003(2). Doubling pays for tracing everything
// live again. Budget pressure can require an earlier collection.
bool GcMemoryManager::collectionPays() const {
  if (!collectionsFollowGrowth_) return true;
  const auto& limits = allocationBudget_->limits;
  const auto used = allocationBudget_->used, live = bytesAfterCollection_;
  const auto count = allocationBudget_->liveAllocations, liveCount = allocationsAfterCollection_;
  const uint64_t heap = limits.maxHeapBytes, most = limits.maxLiveAllocations;
  const auto room = std::min<uint64_t>(limits.maxSingleAllocationBytes, heap / 2);
  if ((used >= 2 * live && (allocCountSinceGc >= gcAllocThreshold || used >= growthFloor)) ||
      used >= live + (heap - std::min(heap, live)) / 2 || (live + room < heap && used + room >= heap) ||
      count >= liveCount + (most - std::min(most, liveCount)) / 2)
    return true;
  nextCollectionCheck_ = allocCountSinceGc > UINT32_MAX - growthInterval
      ? UINT32_MAX : allocCountSinceGc + growthInterval;
  return false;
}

// Collect if one is due.
void GcMemoryManager::maybeCollect(const RootSetView& roots) {
  if (collectionDue()) {
    metering::Meter::Scope uncharged(nullptr);
    collect(roots);
  }
}

// Only generation-511 slots can retire in this sweep. Remember references to
// them independently of the handle generation and payload liveness.
void GcMemoryManager::noteHandle(int32_t value) {
  PreparationWork::debit(1);
  if (value <= 0) return;
  const auto token = static_cast<uint32_t>(value) >> 2;
  const auto index = refSlotIndex(token);
  if (!index) return;
  switch (static_cast<RefTag>(value & kRefTagMask)) {
    case RefTag::Str:
      if (index < stringHeap.size() && stringHeap[index].generation == kRefMaximumGeneration)
        stringHeap[index].referenced = true;
      break;
    case RefTag::Arr:
      if (index < arrayHeap.size() && arrayHeap[index].generation == kRefMaximumGeneration)
        arrayHeap[index].referenced = true;
      break;
    case RefTag::Obj:
      if (index < objectHeap.size() && objectHeap[index].generation == kRefMaximumGeneration)
        objectHeap[index].referenced = true;
      break;
  }
}

void GcMemoryManager::pinHandle(int32_t handle) {
  if (handle > 0 && !isAbsentHandle(handle)) ++pinnedHandles_[handle];
}

void GcMemoryManager::unpinHandle(int32_t handle) {
  const auto found = pinnedHandles_.find(handle);
  if (found != pinnedHandles_.end() && --found->second == 0)
    pinnedHandles_.erase(found);
}

// Run a full mark-and-sweep garbage collection
// spec: VM-CONF-009
void GcMemoryManager::collect(const RootSetView& roots) {
  collectImpl(roots, true);
}

void GcMemoryManager::collectImpl(const RootSetView& roots, bool sparse) {
  // A collection requested by a finaliser is deferred to the next one.
  if (finalizing_)
    return;
  try {
    const auto* program = roots.program;
    for (const auto& [handle, count] : pinnedHandles_) {
      (void)count;
      noteHandle(handle);
    }
    for (const auto value : roots.opaqueIdentities) {
      noteHandle(value);
    }
    for (const auto value : turnRoots_) markValue(value, program);
    for (const auto value : roots.retainedReferences) markValue(value, program);
    for (const auto& frame : roots.frames) {
      markFrameRoots(frame, program);
    }
    drainMarkStack(program);
    sweep(sparse);
  } catch (...) {
    // Discard temporary reachability evidence before another collection can
    // use it. Slots already reclaimed by the sweep used a complete trace.
    markStack_.clear();
    const auto clearMarks = [](auto& heap) {
      for (auto& slot : heap) {
        slot.mark = false;
        slot.referenced = false;
      }
    };
    clearMarks(stringHeap);
    clearMarks(arrayHeap);
    clearMarks(objectHeap);
    throw;
  }
  runHostFinalizers();
}

// VM-GC-004, VM-GC-006, VM-GC-007: a reachable table enables an entry
// only when its key is marked. Each pending entry is registered once and
// delivered at most once, even when values introduce more keys or tables.
bool GcMemoryManager::isMarkedWeakKey(int32_t key) const {
  const auto token = static_cast<uint32_t>(key) >> 2;
  const auto index = refSlotIndex(token);
  const auto generation = refGeneration(token);
  if (key <= 0 || index == 0)
    return false;
  if ((key & kRefTagMask) == static_cast<int32_t>(RefTag::Arr))
    return index < arrayHeap.size() && arrayHeap[index].mark &&
        arrayHeap[index].generation == generation;
  return (key & kRefTagMask) == static_cast<int32_t>(RefTag::Obj) &&
      index < objectHeap.size() && objectHeap[index].mark &&
      objectHeap[index].generation == generation;
}

void GcMemoryManager::drainMarkStack(const LoadedProgram* program, bool snapshot) {
  std::map<int32_t, std::vector<int32_t>> waiting;
  std::vector<WeakEntries*> tables;
  const auto meterLookup = [&] {
    const auto work = weakTableSearchWork(waiting.size());
    PreparationWork::debit(work);
  };
  while (!markStack_.empty()) {
    const auto value = markStack_.back();
    markStack_.pop_back();
    if (!waiting.empty()) {
      meterLookup();
      const auto found = waiting.find(value);
      if (found != waiting.end()) {
        for (const auto target : found->second)
          markValue(target, program);
        waiting.erase(found);
      }
    }

    const auto index = refSlotIndex(static_cast<uint32_t>(value) >> 2);
    if ((value & kRefTagMask) == static_cast<int32_t>(RefTag::Arr)) {
      markArray(index, program);
    } else if (auto* entries = objectHeap[index].weak.get()) {
      tables.push_back(entries);
      for (const auto& [key, target] : *entries) {
        PreparationWork::debit(1);
        // Taking a snapshot must not run a collection. A weak key may still be
        // observed until the next guest collection, so retain that graph too.
        if (snapshot) markValue(key, program);
        if (snapshot || isMarkedWeakKey(key)) {
          markValue(target, program);
        } else {
          meterLookup();
          waiting[key].push_back(target);
        }
      }
    } else {
      markObject(index, program);
    }
  }

  if (snapshot) return;

  // VM-VAL-003(4): surviving entries supply retirement evidence. Stage
  // removals first, so a failed mark leaves tables and their charges intact.
  std::vector<std::pair<WeakEntries*, WeakEntries::iterator>> dead;
  for (auto* table : tables) {
    PreparationWork::debit(1);
    for (auto entry = table->begin(); entry != table->end(); ++entry) {
      PreparationWork::debit(1);
      if (isMarkedWeakKey(entry->first)) {
        noteHandle(entry->first);
        noteHandle(entry->second);
      } else {
        dead.emplace_back(table, entry);
      }
    }
  }
  if (!dead.empty()) {
    PreparationWork::debit(dead.size());
    for (const auto& [table, entry] : dead)
      table->erase(entry);
    allocationBudget_->release(dead.size() * kWeakEntryBytes);
  }
}

// Mark all GC roots from a stack frame (registers and locals)
// spec: VM-GC-005(1), VM-GC-005(2), VM-GC-010(2)
void GcMemoryManager::markFrameRoots(const RootSetView::FrameView& frame,
                                     const LoadedProgram* program) {
  if (!frame.fn)
    return;
  const auto& regs = frame.regs;
  const auto& locals = frame.locals;
  PreparationWork::debit(1 + regs.size() + locals.size());
  const auto& regTypes = frame.fn->regTypes;
  const auto& localTypes = frame.fn->localTypes;
  if (!frame.fn->rootScan.empty() && regs.size() == frame.fn->regCount &&
      locals.size() == frame.fn->localCount) {
    using Action = VmFunction::RootRun::Action;
    for (const auto& run : frame.fn->rootScan) {
      const auto& cells = run.local ? locals : regs;
      const std::size_t end = run.first + run.count;
      switch (run.action) {
        case Action::Skip:
          break;
        case Action::Opaque:
          for (std::size_t i = run.first; i < end; ++i) {
            noteHandle(cellI32(cells[i]));
          }
          break;
        case Action::Reference:
          for (std::size_t i = run.first; i < end; ++i) {
            markValue(cellI32(cells[i]), program);
          }
          break;
      }
    }
  } else {
    // Unverified, partially typed or incomplete frames retain the dynamic walk.
    const auto noteOpaque = [&](const auto& cells, const auto& roles) {
      for (std::size_t i = 0; i < cells.size() && i < roles.size(); ++i) {
        if (roles[i] != RmodValueSlotRole::Ordinary)
          noteHandle(cellI32(cells[i]));
      }
    };
    noteOpaque(regs, frame.fn->regRoles);
    noteOpaque(locals, frame.fn->localRoles);
    const auto typed = [&](const auto& cells, const auto& types) {
      for (std::size_t i = 0; i < cells.size() && i < types.size(); ++i) {
        if (isRefValueType(types[i]))
          markValue(cellI32(cells[i]), program);
      }
    };
    typed(regs, regTypes);
    typed(locals, localTypes);
  }
}

// Mark a single value and iteratively mark its reachable objects
void GcMemoryManager::markValue(int32_t value, const LoadedProgram*) {
  PreparationWork::debit(1);
  if (value <= 0)
    return;
  const uint32_t tag = static_cast<uint32_t>(value) & static_cast<uint32_t>(kRefTagMask);
  const auto token = static_cast<uint32_t>(value) >> 2;
  const auto idx = refSlotIndex(token);
  const auto generation = refGeneration(token);
  if (idx == 0)
    return;
  if (tag == static_cast<uint32_t>(RefTag::Str)) {
    if (idx < stringHeap.size() &&
        stringHeap[idx].generation == kRefMaximumGeneration)
      stringHeap[idx].referenced = true;
    if (idx < stringHeap.size() && stringHeap[idx].live &&
        stringHeap[idx].generation == generation && !stringHeap[idx].mark) {
      stringHeap[idx].mark = true;
    }
  } else if (tag == static_cast<uint32_t>(RefTag::Arr)) {
    if (idx < arrayHeap.size() &&
        arrayHeap[idx].generation == kRefMaximumGeneration)
      arrayHeap[idx].referenced = true;
    if (idx < arrayHeap.size() && arrayHeap[idx].live &&
        arrayHeap[idx].generation == generation && !arrayHeap[idx].mark) {
      arrayHeap[idx].mark = true;
      markStack_.push_back(value);
    }
  } else if (tag == static_cast<uint32_t>(RefTag::Obj)) {
    if (idx < objectHeap.size() &&
        objectHeap[idx].generation == kRefMaximumGeneration)
      objectHeap[idx].referenced = true;
    if (idx < objectHeap.size() && objectHeap[idx].live &&
        objectHeap[idx].generation == generation && !objectHeap[idx].mark) {
      objectHeap[idx].mark = true;
      markStack_.push_back(value);
    }
  }
}

// Mark an array and iteratively mark all reference elements
// spec: VM-GC-006(1)
void GcMemoryManager::markArray(uint32_t index, const LoadedProgram* program) {
  (void)program;
  if (index >= arrayHeap.size())
    return;
  const auto& arr = arrayHeap[index];
  if (!arr.elemIsRef)
    return;
  // spec: VM-GC-006(1). Compare adjacent handles on this pass.
  // This also sees bulk and native writes without an invalidation map.
  const auto& items = arr.items;
  constexpr std::size_t page = 256;
  std::size_t element = 0;
  if (items.width() == sizeof(int32_t)) {
    for (; items.size() - element >= page; element += page) {
      const auto* begin = items.data() + element * sizeof(int32_t);
      if (std::memcmp(begin, begin + sizeof(int32_t), (page - 1) * sizeof(int32_t)) == 0) {
        PreparationWork::debit(page - 1);
        markValue(items.get(element), program);
      } else {
        for (std::size_t i = 0; i < page; ++i)
          markValue(items.get(element + i), program);
      }
    }
  }
  for (; element < items.size(); ++element)
    markValue(items.get(element), program);
}

// Mark an object and iteratively mark all reference fields
// spec: VM-GC-006(2)
void GcMemoryManager::markObject(uint32_t index, const LoadedProgram* program) {
  if (index >= objectHeap.size())
    return;
  const auto& obj = objectHeap[index];
  // spec: VM-GC-007(4). Each live task or view retains the original rejection.
  if (obj.task && obj.task->fault)
    markValue(cellI32(obj.task->fault->payload), program);
  // VM-GC-006(2), INTRINSIC-013(1): the descriptor's only edge is the buffer.
  if (obj.bytes) {
    if (const auto* view = std::get_if<byte_views::View>(obj.bytes.get())) {
      PreparationWork::debit(1);
      markValue(view->buffer, program);
    }
    return;
  }
  if (!program)
    return;
  const auto typeId = obj.typeId;
  if (typeId == kBoxTypeId || typeId == kHostObjectTypeId) {
    return;  // a box's payload and a host object's id are not references
  }
  if (typeId == kIfaceBoxTypeId) {
    const auto& layout = program->ifaceBoxLayout;
    const auto count = static_cast<std::size_t>(layout.fieldCount);
    PreparationWork::debit(count);
    for (std::size_t i = 0; i < count; ++i) {
      const auto slot = layout.payloadSlot(static_cast<uint16_t>(i));
      if (slot >= obj.fields.size())
        break;
      if (!layout.fieldIsRef.empty() && i < layout.fieldIsRef.size() && layout.fieldIsRef[i])
        markValue(obj.fields[slot], program);
    }
    return;
  }
  if (typeId == kResultTypeId) {
    const auto& layout = program->resultLayout;
    if (!layout.isValid)
      return;
    const auto flagsSlot = layout.payloadSlot(ResultLayout::FlagsSlot);
    const auto payloadSlot = layout.payloadSlot(ResultLayout::PayloadSlot);
    if (flagsSlot >= obj.fields.size() || payloadSlot >= obj.fields.size())
      return;
    const auto flags = obj.fields[flagsSlot];
    if ((flags & ResultLayout::PayloadRefMask) != 0)
      markValue(obj.fields[payloadSlot], program);
    return;
  }
  if (typeId < program->valueLayouts.size() &&
      program->valueLayouts[typeId].isValid) {
    const auto& layout = program->valueLayouts[typeId];
    PreparationWork::debit(layout.referenceOffsets.size());
    for (const auto referenceOffset : layout.referenceOffsets) {
      const auto slot = static_cast<std::size_t>(
          referenceOffset / sizeof(int32_t));
      if (slot < obj.fields.size())
        markValue(obj.fields[slot], program);
    }
    return;
  }
  if (typeId >= program->classLayouts.size() || !program->classLayouts[typeId].isValid)
    return;
  const auto& layout = program->classLayouts[typeId];
  const auto count = static_cast<std::size_t>(layout.fieldCount);
  PreparationWork::debit(count);
  for (std::size_t i = 0; i < count; ++i) {
    const auto slot = layout.payloadSlot(static_cast<uint16_t>(i));
    if (slot >= obj.fields.size())
      break;
    if (!layout.fieldIsRef.empty() && i < layout.fieldIsRef.size() && layout.fieldIsRef[i])
      markValue(obj.fields[slot], program);
  }
}

// Sweep phase: reclaim memory from all unmarked objects
void GcMemoryManager::sweep(bool sparse) {
  // Bound the work by every slot, including skipped regions.
  const auto slots = stringHeap.size() + arrayHeap.size() + objectHeap.size();
  PreparationWork::debit(slots);
  // Reserve the free lists before invalidating any slot.
  // Each heap slot can add at most one entry, and slot zero is reserved.
  freeStrings.reserve(stringHeap.size() - 1);
  freeArrays.reserve(arrayHeap.size() - 1);
  freeObjects.reserve(objectHeap.size() - 1);
  // VM-GC-004(1), VM-VAL-003(4): only skip regions with no live or
  // retired slot. Ascending traversal preserves free-list and finalizer order.
  const auto sweepHeap = [&](auto& heap, auto& free, Regions& regions, auto reclaim) {
    if (heap.size() == 1) return;
    for (std::size_t base = 0; base < heap.size(); base += Regions::width) {
      const auto end = std::min(heap.size(), base + Regions::width);
      auto& occupied = regions.occupied[base / Regions::width];
      if (sparse && !occupied) continue;
      for (auto i = base == 0 ? 1 : base; i < end; ++i) {
        auto& slot = heap[i];
        if (!slot.live && !slot.retired) continue;
        if (slot.live && !slot.mark) {
          reclaim(slot);
          if (slot.generation < kRefMaximumGeneration)
            ++slot.generation;
          else
            slot.retired = true;
        }
        if (slot.retired && !slot.referenced) {
          slot.retired = false;
          slot.generation = 0;
        }
        if (!slot.live && !slot.retired) {
          free.push_back(static_cast<uint32_t>(i));
          --occupied;
        }
        slot.mark = false;
        slot.referenced = false;
      }
    }
  };
  sweepHeap(stringHeap, freeStrings, stringRegions, [&](StrSlot& slot) {
    slot.live = false;
    slot.identity = 0;
    allocationBudget_->releaseSlot(slot.text().size() + 32);
    slot.value.emplace<std::string>();
    slot.textShape = utf8::TextShape::Unknown;
    slot.codePoints = 0;
  });
  sweepHeap(arrayHeap, freeArrays, arrayRegions, [&](ArrSlot& slot) {
    slot.live = false;
    slot.identity = 0;
    slot.elemTypeId = 0;
    slot.elemIsRef = false;
    allocationBudget_->releaseSlot(slot.items.byteSize() + 32);
    arrayBacking_ -= slot.items.reservedBytes();
    slot.items.clear();
  });
  sweepHeap(objectHeap, freeObjects, objectRegions, [&](ObjSlot& slot) {
    if (slot.weak) {
      PreparationWork::debit(slot.weak->size());
    }
    // Queueing can allocate. Keep the live slot until it succeeds.
    queueHostFinalizer(slot);
    slot.task.reset();
    slot.resultWritten = false;
    slot.live = false;
    slot.identity = 0;
    slot.typeId = 0;
    allocationBudget_->releaseSlot(static_cast<uint64_t>(slot.fields.size() + slot.bigInt.size()) * 4 + 32);
    releaseWeakTable(slot);
    releaseBytePayload(slot);
    std::vector<int32_t>().swap(slot.fields);
    slot.bigInt = {};
  });

  ++collections_;
  priorAllocations_ += allocCountSinceGc;
  allocCountSinceGc = 0;
  nextCollectionCheck_ = collectionsFollowGrowth_ ? growthInterval : gcAllocThreshold;
  bytesAfterCollection_ = allocationBudget_->used;
  allocationsAfterCollection_ = allocationBudget_->liveAllocations;
}

// Compute heap statistics (live objects and memory usage)
HeapStats GcMemoryManager::stats() const {
  HeapStats stats{};
  for (const auto& slot : stringHeap) {
    if (slot.live) {
      ++stats.liveStrings;
      stats.bytesStrings += static_cast<uint64_t>(slot.text().size());
    }
  }
  for (const auto& slot : arrayHeap) {
    if (slot.live) {
      ++stats.liveArrays;
      stats.bytesArrays += static_cast<uint64_t>(slot.items.byteSize());
    }
  }
  for (const auto& slot : objectHeap) {
    if (slot.live) {
      ++stats.liveObjects;
      stats.bytesObjects += static_cast<uint64_t>((slot.fields.size() + slot.bigInt.size()) * sizeof(int32_t));
      if (slot.weak)
        stats.bytesObjects += kWeakTableBytes + slot.weak->size() * kWeakEntryBytes;
      if (slot.bytes)
        stats.bytesObjects += byte_views::logicalBytes(*slot.bytes);
    }
  }
  return stats;
}

} // namespace caldril::vm
