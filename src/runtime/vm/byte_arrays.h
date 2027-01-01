// Byte arrays (VM-LAYOUT-003).
//
// Strings' byte views, mailbox payloads, isolate arguments and results, and
// world-service requests and responses all cross the VM boundary as
// array<u8>: one element per byte, packed at width 1. These helpers are the
// single place that allocates and reads them.

#pragma once

#include "runtime/vm/memory/memory_manager.h"
#include "runtime/vm/module_image.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace caldril::vm {

// Allocates an array<u8> holding `size` bytes from `data`.
// spec: VM-GC-002(1)
inline int32_t allocByteArray(IMemoryManager& memory,
                              const LoadedProgram& program,
                              const uint8_t* data,
                              std::size_t size) {
  AllocationScope scope(memory.allocationBudget().get());
  const auto elemTypeId = program.u8TypeId;
  ArrayStorage storage(arrayElementWidth(program, elemTypeId, false), size);
  for (std::size_t index = 0; index < size; ++index)
    storage.set(index, data[index]);
  metering::copyBytes(size);
  return memory.allocArray(elemTypeId, false, std::move(storage));
}

inline int32_t allocByteArray(IMemoryManager& memory,
                              const LoadedProgram& program,
                              const std::vector<uint8_t>& bytes) {
  return allocByteArray(memory, program, bytes.data(), bytes.size());
}

// Copies an array<u8> into `out`. False when the array's element type is not
// u8 or an element lies outside 0..255.
inline bool readByteArray(const IMemoryManager::ArrayView& array,
                          const LoadedProgram& program,
                          std::vector<uint8_t>& out) {
  if (!array.items || array.elemIsRef || array.elemTypeId != program.u8TypeId)
    return false;
  const auto size = array.items->size();
  if (size == 0) {
    out.clear();
    return true;
  }
  if (array.items->width() == 1) {
    out.assign(array.items->data(), array.items->data() + size);
    metering::copyBytes(size);
    return true;
  }
  const auto oldSize = out.size();
  out.resize(size);
  if (size > oldSize)
    metering::fillCells(size - oldSize, 1);
  metering::ScanTally copied;
  for (std::size_t index = 0; index < size; ++index) {
    const auto value = array.items->get(index);
    copied.examine();
    if (value < 0 || value > 255)
      return false;
    out[index] = static_cast<uint8_t>(value);
  }
  return true;
}

} // namespace caldril::vm
