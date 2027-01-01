#pragma once

#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/work_meter.h"

namespace caldril::vm {

// CONTRACT-NATIVES-004(7). The calling fiber is suspended for the callback,
// just as for its borrowed registers. A nested drive of another machine
// hides the outer call context and cannot change this fiber's stack.
// Any API that can resume this fiber or invalidate its storage during the
// callback must first copy the complete chain into call-owned storage.
class NativeAncestry {
public:
  explicit NativeAncestry(Fiber& fiber) : fiber_(fiber) {
    // VM-GC-009(2). Assign generations and pay for the entire walk even
    // when the callback never asks for frames.
    metering::work(fiber.nativeAncestors.size());
    for (auto& frame : fiber.stack) {
      fiber.ensureFrameId(frame.frameId);
      metering::visitGraphNode();
    }
  }

  std::size_t size() const {
    return fiber_.nativeAncestors.size() + fiber_.stack.size();
  }

  std::pair<int32_t, uint64_t> operator[](std::size_t index) const {
    const auto inherited = fiber_.nativeAncestors.size();
    if (index < inherited)
      return fiber_.nativeAncestors[index];
    return {fiber_.id, fiber_.stack[index - inherited].frameId};
  }

private:
  const Fiber& fiber_;
};

// A spawned fiber may outlive its parent. Capture values before it can run.
inline void inheritNativeAncestry(Fiber& child, Fiber& parent) {
  auto& owned = child.nativeAncestors;
  owned.reserve(parent.nativeAncestors.size() + parent.stack.size());
  owned.insert(owned.end(), parent.nativeAncestors.begin(), parent.nativeAncestors.end());
  metering::work(owned.size());
  for (auto& frame : parent.stack) {
    owned.emplace_back(parent.id, parent.ensureFrameId(frame.frameId));
    metering::visitGraphNode();
  }
}

}  // namespace caldril::vm
