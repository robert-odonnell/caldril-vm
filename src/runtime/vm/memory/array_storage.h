// Packed array element storage.
//
// An array keeps its elements as raw little-endian bytes with a per-array
// element width: 1 for u8, 8 for i64 and f64, 4 for every other element type.
// get/set read and write 32-bit values (a 1-byte element zero-extends on read
// and keeps the low byte on write); get64/set64 read and write whole 64-bit
// cells, sign-extending a 4-byte element. The chunk view splits the storage
// into 32-bit chunks (an 8-byte element is two) for code that moves elements
// as 32-bit slots, such as isolate transfer.

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>
#include "runtime/vm/work_meter.h"
#include "runtime/vm/vm_traps.h"
#include "runtime/vm/memory/allocation_budget.h"

namespace caldril::vm {

class ArrayStorage {
  friend class MachineImage;
public:
  ArrayStorage() = default;

  // One portable byte extent, independent of the host size_t width.
  static std::size_t checkedBytes(uint8_t width, uint64_t count) {
    constexpr uint64_t maximumBytes = 0x7fffffff;
    if ((width != 1 && width != 4 && width != 8) || count > maximumBytes / width)
      throw TrapException(0, TrapCode::InvalidArray, "array byte size exceeds portable limit");
    if (activeAllocationBudget) activeAllocationBudget->checkSingle(count * width + 32);
    return static_cast<std::size_t>(count * width);
  }

  ArrayStorage(uint8_t width, std::size_t count)
      : width_(width), reservation_(reserve(width, count)),
        bytes_(checkedBytes(width, count), 0) { metering::fillCells(count, width); }

  ArrayStorage(const ArrayStorage& other)
      : width_(other.width_), reservation_(reserve(other.width_, other.size())),
        appendCapacity_(other.appendCapacity_) {
    bytes_.reserve(std::max(appendCapacity_, other.byteSize()));
    bytes_.insert(bytes_.end(), other.bytes_.begin(), other.bytes_.end());
    metering::copyBytes(byteSize());
  }
  ArrayStorage& operator=(const ArrayStorage& other) {
    if (this != &other) *this = ArrayStorage(other);
    return *this;
  }
  ArrayStorage(ArrayStorage&&) noexcept = default;
  ArrayStorage& operator=(ArrayStorage&&) noexcept = default;

  bool reservedFor(const std::shared_ptr<AllocationBudget>& budget) const {
    return reservation_ && reservation_->budget == budget && reservation_->bytes == byteSize() + 32;
  }
  void releaseReservation(bool transferred = false) {
    if (transferred) reservation_->bytes = 0;
    reservation_.reset();
  }

  // The 4-byte element form, from 32-bit values.
  explicit ArrayStorage(std::vector<int32_t> values)
      : width_(4), reservation_(reserve(4, values.size())), bytes_(checkedBytes(4, values.size())) {
    if (!values.empty())
      metering::copyBytes(bytes_.data(), values.data(), bytes_.size());
  }

  uint8_t width() const noexcept { return width_; }
  std::size_t size() const noexcept {
    // A width is 1, 4 or 8; a division here would dominate an element access.
    return bytes_.size() >> (width_ == 8 ? 3 : width_ == 4 ? 2 : 0);
  }
  bool empty() const noexcept { return bytes_.empty(); }
  std::size_t byteSize() const noexcept { return bytes_.size(); }
  uint8_t* data() noexcept { return bytes_.data(); }
  const uint8_t* data() const noexcept { return bytes_.data(); }

  int32_t get(std::size_t index) const noexcept {
    const auto* at = bytes_.data() + index * width_;
    if (width_ == 1)
      return static_cast<int32_t>(*at);
    // A 4-byte element, or the low half of an 8-byte one.
    int32_t value = 0;
    std::memcpy(&value, at, sizeof(value));
    return value;
  }

  void set(std::size_t index, int32_t value) noexcept {
    auto* at = bytes_.data() + index * width_;
    if (width_ == 1) {
      *at = static_cast<uint8_t>(static_cast<uint32_t>(value) & 0xFFu);
      return;
    }
    if (width_ == 8) {
      set64(index, value);
      return;
    }
    std::memcpy(at, &value, sizeof(value));
  }

  int64_t get64(std::size_t index) const noexcept {
    if (width_ != 8)
      return get(index);
    int64_t value = 0;
    std::memcpy(&value, bytes_.data() + index * width_, sizeof(value));
    return value;
  }

  void set64(std::size_t index, int64_t value) noexcept {
    if (width_ != 8) {
      set(index, static_cast<int32_t>(value));
      return;
    }
    std::memcpy(bytes_.data() + index * width_, &value, sizeof(value));
  }

  std::size_t chunkCount() const noexcept {
    return width_ == 8 ? size() * 2 : size();
  }

  int32_t chunk(std::size_t index) const noexcept {
    if (width_ != 8)
      return get(index);
    int32_t value = 0;
    std::memcpy(&value, bytes_.data() + index * sizeof(int32_t), sizeof(value));
    return value;
  }

  // Elements for `chunks` 32-bit chunks at `width`.
  static std::size_t elementsForChunks(uint8_t width, std::size_t chunks) noexcept {
    return width == 8 ? chunks / 2 : chunks;
  }

  // Replaces the elements with `chunks`, keeping this storage's width.
  void assignChunks(const std::vector<int32_t>& chunks) {
    if (width_ != 8) {
      assign(chunks);
      return;
    }
    metering::fillCells(bytes_, checkedBytes(4, chunks.size()), 0, 1);
    if (!chunks.empty())
      metering::copyBytes(bytes_.data(), chunks.data(), bytes_.size());
  }

  int32_t operator[](std::size_t index) const noexcept { return get(index); }

  // Read-only iteration over the elements as 32-bit values.
  class const_iterator {
  public:
    using value_type = int32_t;
    using difference_type = std::ptrdiff_t;

    const_iterator(const ArrayStorage* storage, std::size_t index) noexcept
        : storage_(storage), index_(index) {}
    int32_t operator*() const noexcept { return storage_->get(index_); }
    const_iterator& operator++() noexcept {
      ++index_;
      return *this;
    }
    bool operator==(const const_iterator& other) const noexcept {
      return index_ == other.index_;
    }
    bool operator!=(const const_iterator& other) const noexcept {
      return index_ != other.index_;
    }

  private:
    const ArrayStorage* storage_;
    std::size_t index_;
  };

  const_iterator begin() const noexcept { return {this, 0}; }
  const_iterator end() const noexcept { return {this, size()}; }
  int32_t back() const noexcept { return get(size() - 1); }

  // A new storage of the same width holding elements [offset, offset + count).
  ArrayStorage slice(std::size_t offset, std::size_t count) const {
    ArrayStorage out(width_, count);
    if (count != 0)
      metering::copyBytes(out.bytes_.data(), bytes_.data() + offset * width_, count * width_);
    return out;
  }

  // A new storage of the same width with `count` elements, copying the prefix
  // that fits and zero-filling the rest.
  ArrayStorage resized(std::size_t count) const {
    ArrayStorage out(width_, count);
    const auto copied = (count < size() ? count : size()) * width_;
    if (copied != 0)
      metering::copyBytes(out.bytes_.data(), bytes_.data(), copied);
    return out;
  }

  // spec: INTRINSIC-ARRAY-009(3). The threshold uses the same
  // logical capacity as grow, independent of vector's growth policy.
  std::size_t reservedBytes() const { return std::max(appendCapacity_, byteSize()); }

  std::size_t growthBytes(std::size_t added) const {
    const auto next = checkedBytes(1, static_cast<uint64_t>(byteSize()) + added);
    const auto current = reservedBytes();
    if (next <= current) return 0;
    return std::min<uint64_t>(0x7fffffff, std::max<uint64_t>(next, 2 * uint64_t{current})) - current;
  }

  std::size_t replacementBytes(std::size_t count) const {
    const auto capacity = std::max(appendCapacity_, byteSize());
    const auto live = checkedBytes(width_, count);
    return capacity > 65536 && live <= (capacity - 1) / 4 ? 2 * live : 0;
  }

  void truncate(std::size_t count) {
    if (!count) {
      std::vector<uint8_t>().swap(bytes_);
      appendCapacity_ = 0;
      return;
    }
    const auto live = checkedBytes(width_, count);
    if (const auto keep = replacementBytes(count)) {
      std::vector<uint8_t> replacement;
      replacement.reserve(keep);
      replacement.insert(replacement.end(), bytes_.begin(), bytes_.begin() + live);
      metering::copyBytes(live);
      bytes_.swap(replacement);
      appendCapacity_ = keep;
      return;
    }
    appendCapacity_ = std::max(appendCapacity_, byteSize());
    bytes_.resize(live);
  }

  void appendElement(int64_t value) {
    const auto index = size();
    grow(width_);
    set64(index, value);
  }

  void append(const ArrayStorage& source) {
    const auto originalBytes = byteSize();
    const auto addedBytes = source.byteSize();
    grow(addedBytes);
    // For self-append the retained prefix is now in the new backing buffer.
    if (addedBytes != 0)
      metering::copyBytes(bytes_.data() + originalBytes, source.data(), addedBytes);
  }

private:
  // Use a logical capacity to make backing moves independent of STL growth.
  void grow(std::size_t addedBytes) {
    const auto originalBytes = byteSize();
    const auto newBytes = checkedBytes(1, static_cast<uint64_t>(originalBytes) + addedBytes);
    if (const auto extra = growthBytes(addedBytes)) {
      const auto grown = reservedBytes() + extra;
      std::vector<uint8_t> replacement;
      replacement.reserve(static_cast<std::size_t>(grown));
      replacement.insert(replacement.end(), bytes_.begin(), bytes_.end());
      metering::copyBytes(originalBytes);
      bytes_.swap(replacement);
      appendCapacity_ = static_cast<std::size_t>(grown);
    }
    metering::fillCells(addedBytes, 1);
    bytes_.resize(newBytes);
  }

public:
  // The elements as 32-bit values.
  std::vector<int32_t> values() const {
    std::vector<int32_t> out(size());
    for (std::size_t index = 0; index < out.size(); ++index)
      out[index] = get(index);
    metering::copyBytes(byteSize());
    return out;
  }

  // Replaces the elements with `values`, keeping this storage's width.
  void assign(const std::vector<int32_t>& values) {
    metering::fillCells(bytes_, checkedBytes(width_, values.size()), 0, 1);
    for (std::size_t index = 0; index < values.size(); ++index)
      set(index, values[index]);
    metering::copyBytes(byteSize());
  }

  void clear() noexcept {
    std::vector<uint8_t>().swap(bytes_);
    width_ = 4;
    appendCapacity_ = 0;
  }

private:
  static std::shared_ptr<MemoryCharge> reserve(uint8_t width, std::size_t count) {
    const auto bytes = checkedBytes(width, count);
    PreparationWork::debit(bytes);
    return activeAllocationBudget
      ? std::make_shared<MemoryCharge>(activeAllocationBudget->shared_from_this(), bytes + 32)
      : nullptr;
  }
  uint8_t width_ = 4;
  std::shared_ptr<MemoryCharge> reservation_;
  std::vector<uint8_t> bytes_;
  std::size_t appendCapacity_ = 0;
};

} // namespace caldril::vm
