#include "runtime/vm/image_codec.h"

#include "runtime/vm/memory/allocation_budget.h"
#include "runtime/vm/natives/natives.h"
#include "runtime/vm/provider_collection.h"

namespace caldril::vm {
namespace {
constexpr uint64_t slotCharge = 32, weakCharge = 48;
}

void MachineImage::trace() {
  auto& gc = s.memory;
  auto roots = s.roots();
  for (const auto value : roots.opaqueIdentities) gc.noteHandle(value);
  for (const auto value : gc.turnRoots_) gc.markValue(value, &s.program);
  for (const auto value : roots.retainedReferences) gc.markValue(value, &s.program);
  for (const auto& frame : roots.frames) gc.markFrameRoots(frame, &s.program);
  gc.drainMarkStack(&s.program, true);
}

// A size-only slot preserves collection timing. It can never be the target
// of a live edge. Re-walk the rebuilt roots and require the same graph.
void MachineImage::checkReachability() {
  auto& gc = s.memory;
  size_t i = 0;
  const auto check = [&](const auto& slots) {
    for (const auto& slot : slots) {
      if (!slot.live) continue;
      require(i < retainedSlots.size() && retainedSlots[i++] == slot.mark,
              "restored reachability differs from the retained graph");
    }
  };
  trace();
  check(gc.stringHeap);
  check(gc.arrayHeap);
  check(gc.objectHeap);
  require(i == retainedSlots.size());
  clearTrace();
}

void MachineImage::clearTrace() noexcept {
  auto& gc = s.memory;
  gc.markStack_.clear();
  auto clear = [](auto& heap) {
    for (auto& slot : heap) slot.mark = slot.referenced = false;
  };
  clear(gc.stringHeap);
  clear(gc.arrayHeap);
  clear(gc.objectHeap);
}

// Preserve slot identities and collection timing. A collection here would
// silently refund heap charges and could change the next identity allocated.
// Unreachable slots retain only their size until the next real collection.
void MachineImage::heap() {
  auto& gc = s.memory;
  require(gc.pinnedHandles_.empty() && gc.hostObjects_.empty() && gc.retained_.empty() &&
          gc.pendingFinalizers_.empty() && !gc.finalizing_ && gc.markStack_.empty(),
          "open resources or native handles cannot be saved");
  GcMemoryManager::InitializationHeap saved{};
  auto& since = reading() ? saved.allocationsSinceCollection : gc.allocCountSinceGc;
  auto& last = reading() ? saved.lastIdentity : gc.lastIdentity_;
  fields(since, last, gc.collections_, gc.priorAllocations_, gc.nextCollectionCheck_,
         gc.bytesAfterCollection_, gc.allocationsAfterCollection_);
  const auto& limits = gc.allocationBudget_->limits;
  require(gc.bytesAfterCollection_ <= limits.maxHeapBytes &&
          gc.allocationsAfterCollection_ <= limits.maxLiveAllocations, "invalid GC history");

  std::set<int32_t> turn;
  auto size = count(gc.turnRoots_.size(), kRefIndexMask, 4);
  if (reading()) {
    allocate(size, weakCharge);
    for (uint32_t i = 0; i < size; ++i) {
      int32_t key = 0;
      scalar(key);
      require(turn.insert(key).second);
    }
  } else {
    for (auto key : gc.turnRoots_) scalar(key);
  }
  heapBytes += size * weakCharge;
  const auto table = [this, last, &limits](auto& slots, auto& free, auto& regions, auto visit) {
    resize(slots, kRefIndexMask + 1, 4);
    require(!slots.empty(), "missing null slot");
    if (reading()) regions.ensure(slots.size() - 1);
    size_t vacant = 0;
    for (size_t i = 0; i < slots.size(); ++i) {
      auto& slot = slots[i];
      fields(slot.generation, slot.live, slot.retired);
      require(slot.generation <= kRefMaximumGeneration && (!slot.retired ||
              (!slot.live && slot.generation == kRefMaximumGeneration)), "invalid slot generation");
      if (i == 0) {
        require(!slot.live && !slot.retired && !slot.generation);
        continue;
      }
      if (!slot.live && !slot.retired) {
        ++vacant;
        continue;
      }
      if (reading()) regions.publish(i);
      if (!slot.live) continue;
      bool kept = slot.mark;
      scalar(kept);
      if (reading()) retainedSlots.push_back(kept);
      if (kept) {
        scalar(slot.identity);
        require(slot.identity <= last && (!slot.identity || identities.insert(slot.identity).second),
                "invalid or duplicate object identity");
      }
      ++allocations;
      heapBytes += slotCharge;
      (this->*visit)(slot, kept);
      require(allocations <= limits.maxLiveAllocations && heapBytes <= limits.maxHeapBytes,
              "image exceeds allocation budget");
    }
    numbers(free, vacant);
    require(free.size() == vacant, "missing free slots");
    std::vector<bool> seen(slots.size());
    for (auto index : free) {
      require(index > 0 && index < slots.size() && !seen[index] &&
              !slots[index].live && !slots[index].retired, "invalid free slot");
      seen[index] = true;
    }
  };
  try {
    if (!reading()) trace();
    table(reading() ? saved.strings : gc.stringHeap, reading() ? saved.freeStrings : gc.freeStrings,
          saved.stringRegions, &MachineImage::stringSlot);
    table(reading() ? saved.arrays : gc.arrayHeap, reading() ? saved.freeArrays : gc.freeArrays,
          saved.arrayRegions, &MachineImage::arraySlot);
    table(reading() ? saved.objects : gc.objectHeap, reading() ? saved.freeObjects : gc.freeObjects,
          saved.objectRegions, &MachineImage::objectSlot);
  } catch (...) {
    if (!reading()) clearTrace();
    throw;
  }
  if (!reading()) clearTrace();
  require(arrayBacking <= limits.maxHeapBytes, "array backing exceeds heap limit");
  if (reading()) {
    require(gc.allocationBudget_->liveAllocations == 0 && gc.turnRoots_.empty(),
            "restore requires an empty heap");
    gc.allocationBudget_->chargeBatch(heapBytes, allocations);
    gc.installInitializationHeap(std::move(saved));
    gc.turnRoots_.swap(turn);
  } else {
    require(gc.arrayBacking_ == arrayBacking && gc.allocationBudget_->liveAllocations == allocations,
            "unaccounted live allocations");
  }
  validateHeap();
}

void MachineImage::stringSlot(GcMemoryManager::StrSlot& slot, bool retained) {
  auto n = count(slot.text().size(), s.config.rootBudget.maxSingleAllocationBytes, retained ? 1 : 0);
  heapBytes += n;
  if (reading()) {
    allocate(n, 1);
    auto& text = std::get<std::string>(slot.value);
    if (retained) text.assign(reinterpret_cast<const char*>(take(n).data()), n);
    else text.resize(n);
  } else if (retained) {
    append(slot.text().data(), n);
  }
  if (!retained) return;
  fields(slot.textShape, slot.codePoints, slot.units, slot.lastPlace.unit, slot.lastPlace.byte);
  require(slot.textShape <= utf8::TextShape::WithHalves && slot.codePoints >= 0 &&
          static_cast<uint32_t>(slot.codePoints) <= n && slot.units >= -1 && slot.units <= int64_t{n} &&
          slot.lastPlace.unit >= 0 && slot.lastPlace.unit <= int64_t{n} &&
          slot.lastPlace.byte >= 0 && slot.lastPlace.byte <= int64_t{n}, "invalid string cursor");
}

void MachineImage::arraySlot(GcMemoryManager::ArrSlot& slot, bool retained) {
  auto& items = slot.items;
  auto capacity = static_cast<uint32_t>(items.appendCapacity_);
  fields(items.width_, capacity);
  const auto width = items.width_;
  require(width == 1 || width == 4 || width == 8, "invalid array width");
  const auto n = count(items.byteSize(), s.config.rootBudget.maxSingleAllocationBytes, retained ? 1 : 0);
  require(n % width == 0 && capacity % width == 0 && capacity <= INT32_MAX, "invalid array size");
  if (reading()) {
    allocate(std::max(n, capacity), 1);
    items.appendCapacity_ = capacity;
    items.bytes_.reserve(std::max(n, capacity));
    items.bytes_.resize(n);
  }
  heapBytes += n;
  arrayBacking += items.reservedBytes();
  if (!retained) return;
  fields(slot.elemTypeId, slot.elemIsRef, slot.elementKind);
  optionalNumber(slot.provisionToken);
  require(slot.elementKind <= IMemoryManager::ElementKind::Other &&
          (!slot.elemIsRef || width == 4), "invalid array element kind");
  require(!slot.provisionToken || isProvisionToken(s.program, *slot.provisionToken),
          "invalid provider token");
  if (slot.elemTypeId && slot.elemTypeId < s.program.typeIsCapability.size() &&
      s.program.typeIsCapability[slot.elemTypeId]) {
    require(width == 4 && !slot.elemIsRef, "invalid capability array");
    for (size_t i = 0; i < items.size(); ++i) {
      const auto handle = capability(reading() ? 0 : items.get(i));
      if (reading()) items.set(i, handle);
    }
  } else if (reading()) {
    if (n) std::memcpy(items.bytes_.data(), take(n).data(), n);
  } else append(items.data(), n);
}

void MachineImage::objectSlot(GcMemoryManager::ObjSlot& slot, bool retained) {
  auto payloadBytes = [&]() -> uint64_t {
    return (slot.fields.size() + slot.bigInt.size()) * uint64_t{4} +
           (slot.weak ? weakCharge * (1 + slot.weak->size()) : 0) +
           (slot.bytes ? byte_views::logicalBytes(*slot.bytes) : 0);
  };
  if (!retained) {
    auto n = count(static_cast<size_t>(payloadBytes()), s.config.rootBudget.maxHeapBytes, 0);
    if (reading() && n) {
      allocate(n, 1);
      slot.bytes = std::make_unique<byte_views::Payload>(byte_views::Buffer(n));
    }
    heapBytes += n;
    return;
  }

  fields(slot.typeId, slot.resultWritten);
  require(slot.typeId != kHostObjectTypeId, "host object is not portable");
  resize(slot.fields, UINT16_MAX, sizeof(int32_t));
  const auto* layout = slot.typeId < s.program.classLayouts.size() &&
                       s.program.classLayouts[slot.typeId].isValid ? &s.program.classLayouts[slot.typeId] : nullptr;
  for (size_t i = 0; i < slot.fields.size(); ++i) {
    auto& field = slot.fields[i];
    if (layout && i >= layout->headerSlots &&
        layout->isCapabilityField(static_cast<uint16_t>(i - layout->headerSlots))) {
      const auto handle = capability(field);
      if (reading()) field = handle;
    } else scalar(field);
  }
  task(slot.task);
  if (slot.typeId == kBigIntTypeId) {
    auto value = slot.bigInt.view();
    scalar(value.negative);
    if (reading()) {
      std::vector<uint32_t> words;
      numbers(words, bigint::maxLimbs);
      require(words.empty() ? !value.negative : words.back() != 0, "invalid integer magnitude");
      allocate(words.size() + 1, 4);
      slot.bigInt = bigint::Payload(bigint::View{value.negative, words});
    } else {
      count(value.limbs.size(), bigint::maxLimbs);
      for (auto word : value.limbs) scalar(word);
    }
  }
  if (slot.typeId == kWeakTableTypeId) {
    if (reading()) slot.weak = std::make_unique<IMemoryManager::WeakEntries>();
    require(slot.weak != nullptr);
    auto& entries = *slot.weak;
    fields(entries.stored, entries.reference);
    auto n = count(entries.size(), maxRecords, 8);
    require(n <= entries.stored && (!entries.reference || n <= 1), "invalid weak table size");
    if (reading()) {
      allocate(n, weakCharge);
      for (uint32_t i = 0; i < n; ++i) {
        int32_t key = 0, target = 0;
        fields(key, target);
        require(entries.emplace(key, target).second);
      }
    } else {
      for (const auto& entry : entries) {
        auto key = entry.first, target = entry.second;
        fields(key, target);
      }
    }
  }
  uint8_t tag = slot.bytes ? (std::holds_alternative<byte_views::Buffer>(*slot.bytes) ? 1 : 2) : 0;
  scalar(tag);
  require(tag <= 2 && (!tag || (!slot.weak && !slot.task && slot.fields.empty() &&
          slot.typeId != kBigIntTypeId)), "invalid byte payload");
  if (tag == 1) {
    if (reading()) slot.bytes = std::make_unique<byte_views::Payload>(byte_views::Buffer{});
    blob(std::get<byte_views::Buffer>(*slot.bytes), s.config.rootBudget.maxSingleAllocationBytes);
  } else if (tag == 2) {
    if (reading()) slot.bytes = std::make_unique<byte_views::Payload>(byte_views::View{});
    auto& view = std::get<byte_views::View>(*slot.bytes);
    fields(view.buffer, view.offset, view.length, view.kind);
  }
  if (!tag) {
    const auto n = slot.fields.size();
    if (slot.typeId == kWeakTableTypeId || slot.typeId == kBigIntTypeId)
      require(n == 0 && !slot.task, "invalid intrinsic object fields");
    else if (slot.typeId == kBoxTypeId)
      require(n == s.program.boxLayout.totalSlots(), "invalid scalar box layout");
    else if (slot.typeId == kResultTypeId)
      require(n == s.program.resultLayout.totalSlots(), "invalid result layout");
    else if (slot.typeId == kIfaceBoxTypeId)
      require(n == s.program.ifaceBoxLayout.totalSlots(), "invalid interface layout");
    else if (slot.typeId < s.program.valueLayouts.size() && s.program.valueLayouts[slot.typeId].isValid)
      require(n == (uint64_t{s.program.valueLayouts[slot.typeId].size} + 3) / 4, "invalid value size");
    else require(layout && n == layout->totalSlots(), "invalid object field layout");
  }
  heapBytes += payloadBytes();
}

void MachineImage::validateHeap() {
  auto& gc = s.memory;
  const auto check = [&gc](int32_t handle) {
    require(gc.isLiveReference(handle), "invalid heap reference");
  };
  for (auto key : gc.turnRoots_) check(key);
  for (const auto& a : gc.arrayHeap)
    if (a.live && a.elemIsRef)
      for (size_t i = 0; i < a.items.size(); ++i) check(a.items.get(i));
  for (const auto& obj : gc.objectHeap) {
    if (!obj.live) continue;
    if (obj.weak) {
      for (auto [key, target] : *obj.weak) {
        check(key);
        check(target);
      }
    } else if (obj.bytes) {
      if (const auto* view = std::get_if<byte_views::View>(obj.bytes.get())) {
        check(view->buffer);
        require((view->buffer & kRefTagMask) == static_cast<int32_t>(RefTag::Obj));
        const auto* payload = gc.bytePayload(static_cast<uint32_t>(view->buffer) >> 2);
        const auto* buffer = payload ? std::get_if<byte_views::Buffer>(payload) : nullptr;
        require(buffer && view->fits(buffer->size()), "invalid byte view");
      }
    } else if (obj.typeId == kResultTypeId) {
      auto& layout = s.program.resultLayout;
      auto flag = layout.payloadSlot(ResultLayout::FlagsSlot);
      auto payload = layout.payloadSlot(ResultLayout::PayloadSlot);
      require(layout.isValid && flag < obj.fields.size() && payload < obj.fields.size());
      if (obj.fields[flag] & ResultLayout::PayloadRefMask) check(obj.fields[payload]);
    } else if (obj.typeId < s.program.valueLayouts.size() &&
               s.program.valueLayouts[obj.typeId].isValid) {
      for (auto offset : s.program.valueLayouts[obj.typeId].referenceOffsets) {
        auto index = offset / sizeof(int32_t);
        require(index < obj.fields.size(), "invalid value reference index");
        check(obj.fields[index]);
      }
    } else if (obj.typeId == kIfaceBoxTypeId || obj.typeId < s.program.classLayouts.size()) {
      auto validate = [&](const auto& layout) {
        if (!layout.isValid) return;
        for (uint16_t i = 0; i < layout.fieldCount && i < layout.fieldIsRef.size(); ++i) {
          if (!layout.fieldIsRef[i]) continue;
          const auto index = layout.payloadSlot(i);
          require(index < obj.fields.size(), "invalid class reference index");
          check(obj.fields[index]);
        }
      };
      if (obj.typeId == kIfaceBoxTypeId) validate(s.program.ifaceBoxLayout);
      else validate(s.program.classLayouts[obj.typeId]);
    }
  }
}
} // namespace caldril::vm
