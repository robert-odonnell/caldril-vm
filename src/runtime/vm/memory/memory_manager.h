// Memory Manager Interface
//
// This file defines the IMemoryManager interface, which abstracts the VM's
// memory management strategy. This allows the VM to support different
// allocation and garbage collection algorithms.
//
// Supported memory managers (configured via MemoryMode):
// - Gc: Mark-and-sweep garbage collector (GcMemoryManager)
// - Arena: Arena allocator for short-lived allocations (future)
//
// The interface provides:
// - Allocation methods for strings, arrays, and objects
// - Access methods for reading and modifying heap objects
// - Garbage collection triggers (explicit and threshold-based)
// - Statistics for monitoring heap usage

#pragma once
#include <bit>
#include <cstdint>
#include <optional>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "runtime/vm/bigint.h"
#include "runtime/vm/memory/array_storage.h"
#include "runtime/vm/memory/byte_views.h"
#include "runtime/vm/memory/root_set.h"
#include "runtime/vm/regex.h"
#include "runtime/vm/utf16_text.h"
#include "runtime/vm/utf8_text.h"

namespace caldril::vm {

// INTRINSIC-007: bound ordered weak-table searches in logical work units,
// independent of the host library's tree shape and comparison sequence.
inline uint64_t weakTableSearchWork(uint64_t entries) {
  return 4 * std::bit_width(entries + 1);
}

// Heap statistics returned by IMemoryManager::stats()
// Useful for debugging, monitoring, and testing
struct HeapStats {
  uint32_t liveStrings = 0;  // Number of live string objects
  uint32_t liveArrays = 0;   // Number of live array objects
  uint32_t liveObjects = 0;  // Number of live class instances
  uint64_t bytesStrings = 0; // Total bytes used by string data
  uint64_t bytesArrays = 0;  // Total bytes used by array elements
  uint64_t bytesObjects = 0; // Total bytes used by object fields
};

// Abstract interface for memory management implementations
//
// This interface allows the VM to use different memory management strategies
// without changing the interpreter or other VM components.
//
// All allocation methods return encoded handles (int32_t) that include
// type information. Access methods return views that provide safe access
// to heap objects.
enum class StringCopyWork { Metered, Bounded };

struct TaskState;
class IMemoryManager {
  std::unique_ptr<regex::Cache> regexCache_;

  // Only the collected heap implements this, so the accessors behind every
  // field and element access call it directly (heapOf in vm_exec_internal.h).
  friend class GcMemoryManager;
  IMemoryManager() = default;

public:
  virtual ~IMemoryManager() = default;
  regex::Cache& regexCache() {
    if (!regexCache_) regexCache_ = std::make_unique<regex::Cache>();
    return *regexCache_;
  }
  virtual std::shared_ptr<AllocationBudget> allocationBudget() const = 0;
  void checkAllocation(uint64_t bytes) const { allocationBudget()->check(bytes + 32); }
  std::shared_ptr<MemoryCharge> reserveMemory(uint64_t bytes) {
    return std::make_shared<MemoryCharge>(allocationBudget(), bytes);
  }


  // Access parameters called index carry the complete decoded handle payload
  // (slot plus generation), never a bare vector index.

  // === Allocation Methods ===
  // Each method returns an encoded handle that includes type information

  // Allocate a string object from the given value
  // Returns: Encoded string handle (RefTag::Str)
  virtual int32_t allocString(std::string_view value,
                              utf8::TextFacts facts = {},
                              StringCopyWork copy = StringCopyWork::Metered) = 0;
  virtual int32_t allocStringLiteral(std::shared_ptr<const std::string> literal) = 0;

  // Allocate an array object
  // elemTypeId: Type ID of elements (for runtime type checking)
  // elemIsRef: True if elements are references (requires GC marking)
  // items: Initial array elements and their width
  // Returns: Encoded array handle (RefTag::Arr)
  virtual int32_t allocArray(uint32_t elemTypeId, bool elemIsRef,
                             ArrayStorage items) = 0;

  // Allocate a class object
  // typeId: Type ID of the object's class
  // fieldCount: Number of fields to allocate
  // Returns: Encoded object handle (RefTag::Obj)
  virtual int32_t allocObject(uint32_t typeId, uint16_t fieldCount) = 0;

  virtual int32_t allocStringArray(uint32_t stringType, std::string_view bytes,
                                   std::span<const std::size_t> lengths) = 0;

  // VM-GC-006: the payload of a VM-issued weak table has no field addresses.
  struct WeakEntries : std::map<int32_t, int32_t> {
    // INTRINSIC-007: the entries the program has stored and not deleted. A
    // collection that drops a dead one leaves this alone, so a search charges
    // the same whenever the heap collects.
    uint64_t stored = 0;
    bool reference = false;
  };
  virtual int32_t allocWeakTable() = 0;
  virtual int32_t allocWeakReference(int32_t target) = 0;
  virtual int32_t dereferenceWeak(int32_t reference) = 0;
  virtual void finishTurn() = 0;
  virtual const WeakEntries* weakEntries(int32_t table) const = 0;
  virtual void setWeakEntry(int32_t table, int32_t key, int32_t value) = 0;
  virtual bool removeWeakEntry(int32_t table, int32_t key) = 0;

  // === Read-Only Access Methods ===
  // Return views for reading heap objects without modification

  // Get a read-only view of a string by slot-and-generation token
  // Returns: true on success, false if index is invalid or slot is dead
  virtual bool tryGetString(uint32_t index, std::string_view& out) const = 0;

  // The same view, with the string's text shape:
  // supplied by the creating copy when it validates, or computed once
  // on demand otherwise. The slot keeps the facts until reuse.
  virtual bool tryGetStringText(uint32_t index, std::string_view& out,
                                utf8::TextFacts& facts) = 0;

  // The same as UTF-16 units, with the place in it that was asked for last.
  virtual bool tryGetStringUnits(uint32_t index, utf16::Text& out) = 0;

  // What an array's elements are to an element access. The array keeps the
  // answer from its first access: an element type never changes.
  enum class ElementKind : uint8_t {
    Unknown,  // not asked yet
    Scalar,   // stored as itself, with no reference to check
    Class,    // a reference of a class, checked on a write
    Other,    // any other reference
  };

  // Read-only view of an array's contents
  struct ArrayView {
    uint32_t elemTypeId = 0;                 // Type ID of array elements
    bool elemIsRef = false;                  // Whether elements are references
    const ArrayStorage* items = nullptr;     // Pointer to array elements
    ElementKind* elementKind = nullptr;      // The array's own record
    std::optional<uint32_t> provisionToken = std::nullopt;  // VM-minted, immutable provider collection
  };

  // Get a read-only view of an array by slot-and-generation token
  // Returns: true on success, false if index is invalid or slot is dead
  virtual bool tryGetArray(uint32_t index, ArrayView& out) const = 0;
  virtual bool sealProviderArray(uint32_t index, uint32_t token) = 0;

  // Read-only view of an object's fields
  struct ObjectView {
    bool taskBound = false;
    bool resultWritten = false;
    uint32_t typeId = 0;                         // Type ID of the object's class
    const std::vector<int32_t>* fields = nullptr; // Pointer to field values
  };

  // Get a read-only view of an object by slot-and-generation token
  // Returns: true on success, false if index is invalid or slot is dead
  virtual bool tryGetObject(uint32_t index, ObjectView& out) const = 0;

  // INTRINSIC-CORE-009(4), OPCODE-006(1): the number a live reference is hashed by,
  // given in the order a program first hashes its references. A handle would
  // do for identity, but the slots it names depend on when the heap collects.
  // 0 for anything that is not a live reference.
  virtual uint32_t identityNumber(int32_t handle) = 0;

  // VM-VAL-008, VM-GC-006: a bigint's contents are independent of its
  // field layout. There is no writable view.
  virtual int32_t allocBigInt(bigint::View value) {
    (void)value;
    return 0;
  }
  virtual bool tryGetBigInt(uint32_t index, bigint::View& out) const {
    (void)index;
    (void)out;
    return false;
  }

  // Source is empty for a zero-filled allocation. When present, the view
  // and the new backing buffer are charged and published together.
  struct InitialByteView {
    uint32_t typeId;
    byte_views::Kind kind;
  };
  virtual int32_t allocByteBuffer(uint32_t, uint32_t, std::span<const uint8_t>, std::optional<InitialByteView> = {}) {
    return 0;
  }
  virtual int32_t allocByteView(uint32_t, byte_views::View) { return 0; }
  virtual const byte_views::Payload* bytePayload(uint32_t) const { return nullptr; }
  virtual std::optional<std::span<uint8_t>> mutableBufferBytes(uint32_t) {
    return std::nullopt;
  }

  // === Mutable Access Methods ===
  // Return views that allow modification of heap objects

  // Mutable view of an array's contents
  struct ArrayViewMut {
    uint32_t elemTypeId = 0;              // Type ID of array elements
    bool elemIsRef = false;               // Whether elements are references
    ArrayStorage* items = nullptr;         // Pointer to array elements
    ElementKind* elementKind = nullptr;    // The array's own record
  };

  // Get a mutable view of an array by slot-and-generation token
  // Returns: true on success, false if index is invalid or slot is dead
  virtual bool tryGetArrayMut(uint32_t index, ArrayViewMut& out) = 0;

  // Grow an existing array's backing storage, preserving its handle and store.
  // The caller validates element types and reference write barriers first.
  // This records allocation pressure but does not collect while views are live.
  virtual bool appendArray(uint32_t index, const ArrayStorage& values) = 0;
  virtual bool appendElement(uint32_t index, int64_t value) = 0;
  virtual bool truncateArray(uint32_t index, std::size_t length) = 0;

  // Mutable view of an object's fields
  struct ObjectViewMut {
    bool* taskResultWritten = nullptr;
    uint32_t typeId = 0;                    // Type ID of the object's class
    std::vector<int32_t>* fields = nullptr; // Pointer to field values
  };

  // Get a mutable view of an object by slot-and-generation token
  // Returns: true on success, false if index is invalid or slot is dead
  virtual std::shared_ptr<TaskState>* taskSlot(uint32_t token) = 0;
  virtual bool tryGetObjectMut(uint32_t index, ObjectViewMut& out) = 0;

  // === Garbage Collection Methods ===

  // Conditionally trigger garbage collection
  // Some implementations may only collect when an allocation threshold is reached
  virtual void maybeCollect(const RootSetView& roots) = 0;

  // Whether maybeCollect would collect now (an allocation threshold is reached).
  virtual bool collectionDue() const { return true; }

  // maybeCollect, building the root set only when a collection is due. A root
  // set lists every fiber, so an allocation that built one each time would cost
  // in proportion to every fiber the isolate ever started (VM-GC-003(4)).
  // Collections happen at exactly the same points.
  void maybeCollect(const std::function<RootSetView()>& buildRoots) {
    if (collectionDue()) {
      metering::Meter::Scope uncharged(nullptr);
      maybeCollect(buildRoots());
    }
  }

  // Host objects: one live cell per library and host id, so
  // a host object handed out twice is the same reference. 0 when none lives.
  virtual int32_t findHostObject(uint32_t library, uint64_t id) const {
    (void)library;
    (void)id;
    return 0;
  }
  // The run's result: its finaliser is left to the host ABI,
  // which runs it when the machine is destroyed, after the host read it.
  virtual void retainHostObject(uint32_t library, uint64_t id) {
    (void)library;
    (void)id;
  }
  virtual void rememberHostObject(uint32_t library, uint64_t id, int32_t handle) {
    (void)library;
    (void)id;
    (void)handle;
  }

  // External opaque identities must pin until their last owner releases them.
  // Arena managers never reuse allocation identities.
  virtual void pinHandle(int32_t handle) { (void)handle; }
  virtual void unpinHandle(int32_t handle) { (void)handle; }

  // Force a full garbage collection cycle
  // Marks all objects reachable from roots and reclaims unmarked objects
  virtual void collect(const RootSetView& roots) = 0;

  // Whether a handle is absent or names a live heap object of its generation.
  // False for a malformed or stale one (VM-VAL-003(3)).
  virtual bool isLiveReference(int32_t handle) const = 0;

  // === Statistics and Debugging ===

  // Compute heap statistics for monitoring/debugging
  // Returns: HeapStats with counts and byte sizes of live objects
  virtual HeapStats stats() const = 0;
};

} // namespace caldril::vm
