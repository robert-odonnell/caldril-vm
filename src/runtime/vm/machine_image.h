#pragma once

#include "runtime/vm/vm_fibers.h"

#include "runtime/vm/image_context.h"

#include <functional>

namespace caldril::vm {

class GcMemoryManager;

struct ImageState {
  const LoadedProgram& program;
  FuncRef entry;
  VmConfig& config;
  VmHost& host;
  Isolate& isolate;
  GcMemoryManager& memory;
  FiberTable& fibers;
  std::vector<CancelSlot>& cancellations;
  ReadyQueue& queue;
  FiberSchedulerState& scheduler;
  std::function<RootSetView()> roots;
};

void writeMachineImage(ImageState state, SnapshotContext& context, std::vector<uint8_t>& bytes);
void readMachineImage(ImageState state, SnapshotContext& context, std::span<const uint8_t> bytes);

} // namespace caldril::vm
