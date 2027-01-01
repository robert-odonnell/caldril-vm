#pragma once

#include "runtime/vm/image_stream.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/vm_exec_internal.h"

#include <map>
#include <set>

namespace caldril::vm {

// The VM stores integer guest identities, never host addresses. This class is the
// sole privileged reader of the heap, scheduler tables and accounting counters.
class MachineImage : private ImageStream {
public:
  MachineImage(ImageState state, SnapshotContext& context, std::vector<uint8_t>& bytes)
      : ImageStream(bytes, context.maxBytes), s(state), header(context) {}
  MachineImage(ImageState state, SnapshotContext& context, std::span<const uint8_t> bytes)
      : ImageStream(bytes), s(state), header(context) {}
  void transfer();

private:
  ImageState s;
  SnapshotContext& header;
  int32_t pending = -1;
  uint32_t chargedFibers = 0;
  std::map<const TaskState*, uint32_t> taskIds;
  std::vector<std::shared_ptr<TaskState>> tasks;
  std::map<const VmFunction*, std::vector<uint8_t>> boundaries;
  uint64_t heapBytes = 0, allocations = 0, arrayBacking = 0;
  uint32_t issued = 0;
  std::vector<bool> retainedSlots;
  std::vector<int32_t> exceptionRoots;
  std::set<uint32_t> identities;
  static constexpr uint32_t maxRecords = 4u * 1024u * 1024u;

  void identity();
  int32_t capability(int32_t handle);
  void service();
  void counters();
  void scheduler();
  void fibers();
  void fiber(Fiber& f);
  void frame(Fiber& fiber, CallFrame& frame, uint32_t depth);
  const VmFunction& function(uint16_t module, uint16_t id);
  void pc(const VmFunction& fn, uint32_t position, bool allowEnd = false);
  void exception(VmException& value);
  void asyncStack(std::shared_ptr<const VmAsyncTrapStack>& value);
  void report(std::shared_ptr<const VmExecResult>& value);
  void task(std::shared_ptr<TaskState>& value);
  void heap();
  void trace();
  void checkReachability();
  void clearTrace() noexcept;
  void stringSlot(GcMemoryManager::StrSlot& slot, bool retained);
  void arraySlot(GcMemoryManager::ArrSlot& slot, bool retained);
  void objectSlot(GcMemoryManager::ObjSlot& slot, bool retained);
  void validateHeap();
};
} // namespace caldril::vm
