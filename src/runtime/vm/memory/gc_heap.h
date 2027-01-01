// Garbage Collected Heap - Header
//
// This file declares the GcMemoryManager class which implements a mark-and-sweep
// garbage collector for the VM runtime. The GC manages three types of heap objects:
//
// 1. String objects - Immutable text data
// 2. Array objects - Typed homogeneous collections with optional reference elements
// 3. Object instances - Class instances with typed fields
//
// Key Design Decisions:
// - Separate heaps for each object type (stringHeap, arrayHeap, objectHeap)
// - Free lists for efficient reuse of reclaimed slots
// - Allocation threshold triggers automatic GC
// - Mark-and-sweep algorithm with proper root set traversal
//
// Slot State Machine:
// - Each slot has 'live' and 'mark' flags
// - live=true: Slot is allocated and contains valid data
// - live=false: Slot is free and available for reuse
// - mark flag is used during GC mark phase to track reachable objects

#pragma once

#include <deque>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <variant>
#include <vector>
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/memory/memory_manager.h"
#include "runtime/vm/vm_config.h"

namespace caldril::vm {

// GcMemoryManager: Mark-and-sweep garbage collector implementation
//
// This class provides automatic memory management for VM heap objects.
// It uses a tracing garbage collector that:
// 1. Marks all objects reachable from the root set (stack frames, registers)
// 2. Sweeps through all heaps, reclaiming unmarked objects
// 3. Maintains free lists for efficient reuse of reclaimed slots
class GcMemoryManager final : public IMemoryManager {
  friend class MachineImage;
public:
  // Construct a GC heap with the given configuration
  // Initializes all heaps with a null slot at index 0
  explicit GcMemoryManager(const VmConfig& config);
  struct InitializationHeap;
  InitializationHeap takeInitializationHeap();
  void installInitializationHeap(InitializationHeap&& heap);
  // Runs the host finaliser of every host object still alive.
  ~GcMemoryManager() override;

  std::shared_ptr<AllocationBudget> allocationBudget() const override { return allocationBudget_; }

  // Called with (library, host id) for every host object the collector frees,
  // and for every one still alive when this heap is destroyed.
  void setHostObjectFinalizer(std::function<void(uint32_t, uint64_t)> finalizer) {
    hostFinalizer_ = std::move(finalizer);
  }

  int32_t findHostObject(uint32_t library, uint64_t id) const override;
  void rememberHostObject(uint32_t library, uint64_t id, int32_t handle) override;
  void retainHostObject(uint32_t library, uint64_t id) override { retained_.insert({library, id}); }

  // Pins protect allocation identity, not payload liveness. Balanced by the owner.
  void pinHandle(int32_t handle) override;
  void unpinHandle(int32_t handle) override;

  // Allocate a string object in the GC heap
  // Returns an encoded string reference handle
  int32_t allocString(std::string_view value,
                      utf8::TextFacts facts = {},
                      StringCopyWork copy = StringCopyWork::Metered) override;
  int32_t allocStringLiteral(std::shared_ptr<const std::string> literal) override;

  // Allocate an array object in the GC heap
  // elemTypeId: Type ID of array elements (for type checking)
  // elemIsRef: Whether elements are reference types (require marking during GC)
  // items: Initial elements of the array
  // Returns an encoded array reference handle
  int32_t allocArray(uint32_t elemTypeId, bool elemIsRef,
                     ArrayStorage items) override;

  // Allocate a class object in the GC heap
  // typeId: Type ID of the object's class
  // fieldCount: Number of fields in the object
  // Returns an encoded object reference handle
  int32_t allocObject(uint32_t typeId, uint16_t fieldCount) override;

  int32_t allocStringArray(uint32_t stringType, std::string_view bytes,
                           std::span<const std::size_t> lengths) override;
  int32_t allocBigInt(bigint::View value) override;
  bool tryGetBigInt(uint32_t index, bigint::View& out) const override;
  uint32_t identityNumber(int32_t handle) override;
  int32_t allocByteBuffer(uint32_t typeId, uint32_t length, std::span<const uint8_t> source, std::optional<InitialByteView> view = {}) override;
  int32_t allocByteView(uint32_t typeId, byte_views::View view) override;
  const byte_views::Payload* bytePayload(uint32_t index) const override;
  std::optional<std::span<uint8_t>> mutableBufferBytes(uint32_t index) override;
  int32_t allocWeakTable() override;
  int32_t allocWeakReference(int32_t target) override;
  int32_t dereferenceWeak(int32_t reference) override;
  void finishTurn() override;
  const WeakEntries* weakEntries(int32_t table) const override;
  void setWeakEntry(int32_t table, int32_t key, int32_t value) override;
  bool removeWeakEntry(int32_t table, int32_t key) override;

  // Get a read-only view of a string by slot-and-generation token
  // Returns false if the index is invalid or the slot is dead
  bool tryGetString(uint32_t index, std::string_view& out) const override;
  bool tryGetStringText(uint32_t index, std::string_view& out,
                        utf8::TextFacts& facts) override;
  bool tryGetStringUnits(uint32_t index, utf16::Text& out) override;

  // Get a read-only view of an array by slot-and-generation token
  // Returns false if the index is invalid or the slot is dead
  bool tryGetArray(uint32_t index, ArrayView& out) const override;
  bool sealProviderArray(uint32_t index, uint32_t token) override;

  // Get a mutable view of an array by slot-and-generation token
  // Returns false if the index is invalid or the slot is dead
  bool tryGetArrayMut(uint32_t index, ArrayViewMut& out) override;

  bool appendArray(uint32_t index, const ArrayStorage& values) override;
  bool appendElement(uint32_t index, int64_t value) override;
  bool truncateArray(uint32_t index, std::size_t length) override;

  // Get a read-only view of an object by slot-and-generation token
  // Returns false if the index is invalid or the slot is dead
  bool tryGetObject(uint32_t index, ObjectView& out) const override;

  // Get a mutable view of an object by slot-and-generation token
  // Returns false if the index is invalid or the slot is dead
  std::shared_ptr<TaskState>* taskSlot(uint32_t token) override {
    ObjectView object{};
    if (!tryGetObject(token, object)) return nullptr;
    return &objectHeap[refSlotIndex(token)].task;
  }
  bool tryGetObjectMut(uint32_t index, ObjectViewMut& out) override;

  // Conditionally trigger GC if allocation threshold has been reached
  // This is called automatically after allocations
  void maybeCollect(const RootSetView& roots) override;
  using IMemoryManager::maybeCollect;
  bool collectionDue() const override {
    if (!allocCountSinceGc) return false;
    if (allocCountSinceGc >= nextCollectionCheck_) return collectionPays();
    if (!collectionsFollowGrowth_) return false;
    // spec: VM-GC-003(2). A small heap can run out of room well
    // before its first ordinary collection check.
    const auto& limits = allocationBudget_->limits;
    const auto allowance = std::min<uint64_t>(limits.maxSingleAllocationBytes, limits.maxHeapBytes / 2);
    const auto reserve = limits.maxHeapBytes - allowance;
    // Once live data occupies the reserve, another scan cannot
    // free it. Allow half the remaining room before scanning again.
    const auto live = std::min<uint64_t>(bytesAfterCollection_, limits.maxHeapBytes);
    const auto trigger = live < reserve ? reserve : live + (limits.maxHeapBytes - live) / 2;
    return allocationBudget_->used >= trigger;
  }

  // Force a full mark-and-sweep garbage collection
  // Marks all objects reachable from roots and reclaims unmarked objects
  void collect(const RootSetView& roots) override;

  bool isLiveReference(int32_t handle) const override;

  // Compute heap statistics for debugging/monitoring
  HeapStats stats() const override;
  uint64_t collections() const { return collections_; }
  uint64_t allocations() const { return priorAllocations_ + allocCountSinceGc; }

private:
  friend struct NativeStringTextTestAccess;
  friend struct GcSweepTestAccess;
  void collectImpl(const RootSetView& roots, bool sparse);

  std::shared_ptr<AllocationBudget> allocationBudget_;

  // Whether a collection now is paid for by what was allocated since the last
  // one. Puts the next check off when it is not.
  bool collectionPays() const;

  // Allocations between two checks. A threshold that the host chose collects
  // at each of them; without one, only a heap that has grown does.
  uint32_t gcAllocThreshold = kDefaultGcAllocThreshold;
  bool collectionsFollowGrowth_ = true;
  mutable uint32_t nextCollectionCheck_ = kDefaultGcAllocThreshold;
  // What the last collection left.
  uint64_t bytesAfterCollection_ = 0, allocationsAfterCollection_ = 0;

  // Mark all GC roots from a single stack frame
  // Traverses registers and locals, marking only reference-typed values
  void markFrameRoots(const RootSetView::FrameView& frame, const LoadedProgram* program);

  // Internal slot structures for each heap type
  // Each slot tracks its liveness state and GC mark bit

  struct StrSlot {
    bool referenced = false; // Any generation seen while this slot can retire.
    bool retired = false;
    uint16_t generation = 0;  // Reset only after a full collection proves no identity remains.
    uint32_t identity = 0;    // identityNumber, or 0 until the program hashes this reference
    bool live = false;  // true if this slot contains a valid string
    bool mark = false;  // mark bit for GC (set if reachable from roots)
    // The cached text shape and code-point count:
    // supplied by a validating copy or computed on demand. A string
    // never changes, so the facts stay valid until the slot is reclaimed.
    utf8::TextShape textShape = utf8::TextShape::Unknown;
    int32_t codePoints = 0;
    int32_t units = -1;
    // Where the last unit that was looked for begins, for the next one is often near it (utf16_text.h).
    utf16::Place lastPlace{};
    // VM-ISO-011(1): snapshot copies retain immutable pool storage. Shape,
    // generation and liveness always belong to the individual slot.
    std::variant<std::string, std::shared_ptr<const std::string>> value;
    std::string_view text() const {
      if (const auto* owned = std::get_if<std::string>(&value)) return *owned;
      return *std::get<std::shared_ptr<const std::string>>(value);
    }
  };

  struct ArrSlot {
    bool referenced = false; // Any generation seen while this slot can retire.
    bool retired = false;
    uint16_t generation = 0;  // Reset only after a full collection proves no identity remains.
    uint32_t identity = 0;    // identityNumber, or 0 until the program hashes this reference
    bool live = false;        // true if this slot contains a valid array
    bool mark = false;        // mark bit for GC
    uint32_t elemTypeId = 0;  // type ID of array elements
    bool elemIsRef = false;   // true if elements are references (need marking)
    mutable ElementKind elementKind = ElementKind::Unknown; // Kept from the first element access
    ArrayStorage items;       // array elements, packed at their width
    std::optional<uint32_t> provisionToken;
  };

  struct ObjSlot {
    ObjSlot() = default;
    ObjSlot(ObjSlot&&) noexcept = default;
    ObjSlot& operator=(ObjSlot&&) noexcept = default;
    // VM-ISO-009: initialization snapshots own independent table payloads.
    ObjSlot(const ObjSlot& source)
        : referenced(source.referenced), retired(source.retired), generation(source.generation), identity(source.identity),
          live(source.live), mark(source.mark), typeId(source.typeId),
          fields(source.fields),
          weak(source.weak ? std::make_unique<WeakEntries>(*source.weak) : nullptr),
          bigInt(source.bigInt),
          bytes(source.bytes ? std::make_unique<byte_views::Payload>(*source.bytes) : nullptr) {}
    bool referenced = false; // Any generation seen while this slot can retire.
    bool retired = false;
    uint16_t generation = 0;  // Reset only after a full collection proves no identity remains.
    uint32_t identity = 0;    // identityNumber, or 0 until the program hashes this reference
    bool live = false;              // true if this slot contains a valid object
    bool mark = false;              // mark bit for GC
    uint32_t typeId = 0;            // type ID of the object's class
    std::vector<int32_t> fields;    // object field values
    std::shared_ptr<TaskState> task;
    bool resultWritten = false;
    std::unique_ptr<WeakEntries> weak;
    bigint::Payload bigInt;
    std::unique_ptr<byte_views::Payload> bytes;
  };

  std::set<int32_t> turnRoots_;
  void keepThroughTurn(int32_t target);
  WeakEntries* findWeakTable(int32_t table, bool reference = false) const;
  bool isMarkedWeakKey(int32_t key) const;
  void drainMarkStack(const LoadedProgram* program, bool snapshot = false);
  void releaseWeakTable(ObjSlot& slot);
  void releaseBytePayload(ObjSlot& slot);
  void reserveByteSlots(std::size_t count);
  int32_t publishByteSlot(uint32_t typeId,
                          std::unique_ptr<byte_views::Payload> payload);
  void publishString(uint32_t index, utf8::TextFacts facts) noexcept;
  void publishArray(uint32_t index, uint32_t type, bool references, ArrayStorage items) noexcept;
  int32_t allocateString(std::string_view value, utf8::TextFacts facts,
                         StringCopyWork copy, std::shared_ptr<const std::string> literal);
  int32_t allocObjectSlot(uint32_t typeId, uint16_t fieldCount);

  // Heap storage: vector of slots for each object type
  // Index 0 is reserved as the null slot
  // A deque, not a vector: growing it never moves an existing slot, so the
  // bytes of a live string (including a short string stored inside its
  // slot) stay where they are until a collection reclaims it. Natives rely
  // on that for rill_value_string, which is valid for the whole call while
  // the native may allocate further strings.
  std::deque<StrSlot> stringHeap;  // Heap for string objects
  std::vector<ArrSlot> arrayHeap;   // Heap for array objects
  std::vector<ObjSlot> objectHeap;  // Heap for class instances

  // VM-VAL-003(4): retired slots still need the evidence of each full mark.
  // Grow before publishing slots so updating counts cannot fail at commit.
  struct Regions {
    static constexpr std::size_t width = 256;
    std::vector<uint16_t> occupied;

    void ensure(std::size_t lastIndex) {
      if (lastIndex / width >= occupied.size())
        occupied.resize(lastIndex / width + 1);
    }
    void publish(std::size_t index) { ++occupied[index / width]; }
  };
  Regions stringRegions, arrayRegions, objectRegions;

  // Free lists for efficient reuse of reclaimed slots
  // When GC sweeps a dead slot, its index is added to the appropriate free list
  std::vector<uint32_t> freeStrings;  // Indices of free string slots
  std::vector<uint32_t> freeArrays;   // Indices of free array slots
  std::vector<uint32_t> freeObjects;  // Indices of free object slots

  std::map<int32_t, uint32_t> pinnedHandles_;
  void noteHandle(int32_t handle);

  // spec: VM-CAP-008(6). Count the deterministic backing extents
  // separately from the logical lengths charged to the heap.
  uint64_t arrayBacking_ = 0;
  void checkBacking(uint64_t extra) const;

  // Count allocations since the last collection.
  uint32_t allocCountSinceGc = 0;
  uint64_t collections_ = 0, priorAllocations_ = 0;

  // The last number identityNumber gave.
  uint32_t lastIdentity_ = 0;

  std::function<void(uint32_t, uint64_t)> hostFinalizer_;
  // The live host object cell of each (library, host id).
  std::map<std::pair<uint32_t, uint64_t>, int32_t> hostObjects_;
  // Host objects whose finaliser the heap does not run (the run's result).
  std::set<std::pair<uint32_t, uint64_t>> retained_;
  // A sweep or the destructor reclaims dead slots and releases their
  // accounting before running the finalisers. They run afterwards in the
  // finalising state, in which allocation is refused and collection is
  // deferred, so a finaliser can neither move a slot under the walk nor
  // reclaim one twice.
  bool finalizing_ = false;
  std::vector<std::pair<uint32_t, uint64_t>> pendingFinalizers_;
  std::optional<std::pair<uint32_t, uint64_t>> hostObjectKey(const ObjSlot& slot) const;
  void queueHostFinalizer(const ObjSlot& slot);
  void runHostFinalizers();
  void refuseDuringFinalization() const;

  std::vector<int32_t> markStack_;

  // Mark a value and queue its outgoing edges for iterative tracing
  // This is the core marking function that handles all reference types
  void markValue(int32_t value, const LoadedProgram* program);

  // Mark an array and queue all reference elements
  // Only marks elements if elemIsRef is true
  void markArray(uint32_t index, const LoadedProgram* program);

  // Mark an object and queue all reference fields
  // Uses the class layout to determine which fields are references
  void markObject(uint32_t index, const LoadedProgram* program);

  // Sweep phase: reclaim memory from all unmarked objects
  // Resets mark bits on live objects and frees unmarked ones
  void sweep(bool sparse);
};

// Every field and element access goes through these.

// Get array view by index, returning false if invalid or dead
inline bool GcMemoryManager::tryGetArray(uint32_t index, ArrayView& out) const {
  const auto generation = refGeneration(index);
  index = refSlotIndex(index);
  if (index >= arrayHeap.size())
    return false;
  const auto& slot = arrayHeap[index];
  if (!slot.live || slot.generation != generation)
    return false;
  out.elemTypeId = slot.elemTypeId;
  out.elemIsRef = slot.elemIsRef;
  out.items = &slot.items;
  out.elementKind = &slot.elementKind;
  out.provisionToken = slot.provisionToken;
  return true;
}

// Get mutable array view by index, returning false if invalid or dead
inline bool GcMemoryManager::tryGetArrayMut(uint32_t index, ArrayViewMut& out) {
  const auto generation = refGeneration(index);
  index = refSlotIndex(index);
  if (index >= arrayHeap.size())
    return false;
  auto& slot = arrayHeap[index];
  if (!slot.live || slot.generation != generation || slot.provisionToken.has_value())
    return false;
  out.elemTypeId = slot.elemTypeId;
  out.elemIsRef = slot.elemIsRef;
  out.items = &slot.items;
  out.elementKind = &slot.elementKind;
  return true;
}

// Get object view by index, returning false if invalid or dead
inline bool GcMemoryManager::tryGetObject(uint32_t index, ObjectView& out) const {
  const auto generation = refGeneration(index);
  index = refSlotIndex(index);
  if (index >= objectHeap.size())
    return false;
  const auto& slot = objectHeap[index];
  if (!slot.live || slot.generation != generation)
    return false;
  out.typeId = slot.typeId;
  out.taskBound = static_cast<bool>(slot.task);
  out.resultWritten = slot.resultWritten;
  out.fields = &slot.fields;
  return true;
}

// Get mutable object view by index, returning false if invalid or dead
inline bool GcMemoryManager::tryGetObjectMut(uint32_t index, ObjectViewMut& out) {
  const auto generation = refGeneration(index);
  index = refSlotIndex(index);
  if (index >= objectHeap.size())
    return false;
  auto& slot = objectHeap[index];
  if (!slot.live || slot.generation != generation)
    return false;
  out.typeId = slot.typeId;
  out.taskResultWritten = slot.task ? &slot.resultWritten : nullptr;
  out.fields = &slot.fields;
  return true;
}

// spec: VM-VAL-003(3)
inline bool GcMemoryManager::isLiveReference(int32_t handle) const {
  if (isAbsentHandle(handle))
    return true;
  if (handle < 0)
    return false;
  const auto token = static_cast<uint32_t>(handle) >> 2;
  const auto index = refSlotIndex(token);
  const auto generation = refGeneration(token);
  if (index == 0)
    return false;
  const auto live = [&](const auto& heap) {
    return index < heap.size() && heap[index].live && heap[index].generation == generation;
  };
  switch (static_cast<RefTag>(handle & kRefTagMask)) {
    case RefTag::Str: return live(stringHeap);
    case RefTag::Arr: return live(arrayHeap);
    case RefTag::Obj: return live(objectHeap);
  }
  return false;
}

// Only value-owned GC state crosses the preparation boundary. Callback,
// authority, registry and allocation-budget pointers are execution-local.
struct GcMemoryManager::InitializationHeap {
  std::deque<StrSlot> strings;
  std::vector<ArrSlot> arrays;
  std::vector<ObjSlot> objects;
  std::vector<uint32_t> freeStrings, freeArrays, freeObjects;
  uint32_t allocationsSinceCollection;
  uint32_t lastIdentity;
  Regions stringRegions, arrayRegions, objectRegions;
};

} // namespace caldril::vm
