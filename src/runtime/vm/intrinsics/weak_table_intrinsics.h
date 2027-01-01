#pragma once

#include "runtime/vm/intrinsics/intrinsic_handler.h"

namespace caldril::vm::intrinsics {

class WeakTableNewHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    if (!v.setResult(v.memory.allocWeakTable()))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }
};

class WeakTableAccessHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    const auto id = static_cast<IntrinsicId>(v.args.id);
    const auto table = v.arg(0);
    if (id == IntrinsicId::WeakRefNew || id == IntrinsicId::WeakRefDeref) {
      if (isAbsentHandle(table))
        trap(TrapCode::NullDeref, "absent weak reference or target");
      const auto result = id == IntrinsicId::WeakRefNew
          ? v.memory.allocWeakReference(canonicalKey(table)) : v.memory.dereferenceWeak(table);
      if (!v.setResult(result))
        trap(TrapCode::InvalidReg, "invalid reg r0");
      if (id == IntrinsicId::WeakRefNew)
        v.memory.maybeCollect(v.buildRoots);
      return Step::Continue;
    }
    const auto* entries = v.memory.weakEntries(table);
    if (!entries)
      trap(isAbsentHandle(table) ? TrapCode::NullDeref : TrapCode::InvalidHandle, "invalid weak table handle");
    const auto key = canonicalKey(v.arg(1));
    if (id == IntrinsicId::WeakTableSet) {
      const auto value = v.arg(2);
      validateReference(value);
      v.memory.setWeakEntry(table, key, value);
      v.memory.maybeCollect(v.buildRoots);
      return Step::Continue;
    }

    int32_t result = 0;
    if (id == IntrinsicId::WeakTableDelete) {
      result = v.memory.removeWeakEntry(table, key);
    } else {
      // INTRINSIC-007: a host-independent bound for the ordered lookup.
      const auto work = weakTableSearchWork(entries->stored);
      PreparationWork::debit(work);
      metering::work(work);
      const auto found = entries->find(key);
      if (found != entries->end())
        result = id == IntrinsicId::WeakTableHas ? 1 : found->second;
    }
    if (!v.setResult(result))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }

private:
  // VM-VAL-003, VM-LOAD-016(4): a structural view carries its class
  // handle unchanged. A nominal interface box can only name its class target.
  int32_t canonicalKey(int32_t key) {
    HandleError error{};
    uint32_t token = 0;
    if ((key & kRefTagMask) == static_cast<int32_t>(RefTag::Arr)) {
      IMemoryManager::ArrayView array{};
      if (parseArrayHandle(key, token, error) && v.memory.tryGetArray(token, array))
        return key;
    } else {
      IMemoryManager::ObjectView object{};
      if (parseObjectHandle(key, token, error) && v.memory.tryGetObject(token, object)) {
        const auto& layout = v.program.ifaceBoxLayout;
        if (object.typeId == kIfaceBoxTypeId && layout.isValid &&
            object.fields->size() >= layout.totalSlots()) {
          key = (*object.fields)[layout.payloadSlot(IfaceBoxLayout::TargetObjSlot)];
          if (!parseObjectHandle(key, token, error) || !v.memory.tryGetObject(token, object))
            trap(TrapCode::InvalidHandle, "invalid weak table key");
        }
        if (object.typeId < v.program.classLayouts.size() &&
            v.program.classLayouts[object.typeId].isValid)
          return key;
      }
    }
    trap(isAbsentHandle(key) ? TrapCode::NullDeref : TrapCode::InvalidHandle, "invalid weak table key");
  }

};

} // namespace caldril::vm::intrinsics
