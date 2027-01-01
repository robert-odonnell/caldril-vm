// The register stack of a fiber.
//
// Every frame of a fiber keeps its registers and locals here, one frame's
// directly above the last, so a call allocates nothing. The stack grows by
// adding a chunk and never moves a cell: a frame, a resolved address or a
// parked operation may hold a pointer into it for as long as its frame lives.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "runtime/vm/vm_cell.h"

namespace caldril::vm {

// Cells owned by something else: a frame's registers or its locals.
class CellSpan {
public:
  CellSpan() = default;
  CellSpan(VmCell* cells, std::size_t size) : cells_(cells), size_(size) {}

  std::size_t size() const { return size_; }
  bool empty() const { return size_ == 0; }
  VmCell* data() { return cells_; }
  const VmCell* data() const { return cells_; }
  VmCell& operator[](std::size_t index) { return cells_[index]; }
  const VmCell& operator[](std::size_t index) const { return cells_[index]; }
  VmCell* begin() { return cells_; }
  VmCell* end() { return cells_ + size_; }
  const VmCell* begin() const { return cells_; }
  const VmCell* end() const { return cells_ + size_; }

private:
  VmCell* cells_ = nullptr;
  std::size_t size_ = 0;
};

// The same cells, to read: what a collection sees of a frame.
class CellView {
public:
  CellView() = default;
  CellView(const CellSpan& cells) : cells_(cells.data()), size_(cells.size()) {}
  CellView(const std::vector<VmCell>& cells) : cells_(cells.data()), size_(cells.size()) {}

  std::size_t size() const { return size_; }
  const VmCell* data() const { return cells_; }
  const VmCell& operator[](std::size_t index) const { return cells_[index]; }

private:
  const VmCell* cells_ = nullptr;
  std::size_t size_ = 0;
};

class CellStack {
public:
  CellStack() = default;
  CellStack(const CellStack&) = delete;  // frames hold its address
  CellStack& operator=(const CellStack&) = delete;

  // One frame's cells, given back when the frame goes. Frames go from the top
  // down; when several go at once their order does not matter.
  class Lease {
  public:
    Lease() = default;
    Lease(Lease&& other) noexcept
        : stack_(std::exchange(other.stack_, nullptr)), chunk_(other.chunk_), cells_(other.cells_) {}
    Lease& operator=(Lease&& other) noexcept {
      std::swap(stack_, other.stack_);
      std::swap(chunk_, other.chunk_);
      std::swap(cells_, other.cells_);
      return *this;
    }
    ~Lease() { if (stack_) stack_->release(chunk_, cells_); }

    VmCell* cells() const { return cells_; }

  private:
    friend class CellStack;
    Lease(CellStack& stack, std::size_t chunk, VmCell* cells)
        : stack_(&stack), chunk_(chunk), cells_(cells) {}
    CellStack* stack_ = nullptr;
    std::size_t chunk_ = 0;
    VmCell* cells_ = nullptr;
  };

  // `count` cells above every live frame's, not cleared.
  Lease take(std::size_t count) {
    if (chunks_.empty() || static_cast<std::size_t>(end_ - top_) < count)
      enterChunk(count);
    Lease lease(*this, current_, top_);
    top_ += count;
    return lease;
  }

  // Returns the storage of a fiber whose frames have all gone.
  void clear() {
    std::vector<Chunk>().swap(chunks_);
    current_ = 0;
    top_ = end_ = nullptr;
  }

  // The cells it holds, in use or not.
  std::size_t capacity() const {
    std::size_t cells = 0;
    for (const auto& chunk : chunks_)
      cells += chunk.size;
    return cells;
  }

private:
  struct Chunk {
    std::unique_ptr<VmCell[]> cells;
    std::size_t size = 0;
    VmCell* top = nullptr;  // where the frames in it end, while a higher chunk is in use
  };
  static constexpr std::size_t kFirstChunk = 32;
  static constexpr std::size_t kSmallChunk = 512;
  static constexpr std::size_t kLargestStep = 4096;  // a larger frame gets a chunk of its own size

  void enterChunk(std::size_t count) {
    const std::size_t next = chunks_.empty() ? 0 : current_ + 1;
    if (next != 0)
      chunks_[current_].top = top_;
    if (next == chunks_.size() || chunks_[next].size < count) {
      const std::size_t step = chunks_.empty()
          ? kFirstChunk : std::min(2 * chunks_[current_].size, kLargestStep);
      const std::size_t size = std::max(count, step);
      chunks_.reserve(next + 1);
      Chunk chunk{std::make_unique_for_overwrite<VmCell[]>(size), size, nullptr};
      chunks_.resize(next);
      chunks_.push_back(std::move(chunk));
    }
    current_ = next;
    top_ = chunks_[next].cells.get();
    end_ = top_ + chunks_[next].size;
  }

  void release(std::size_t chunk, VmCell* cells) {
    if (chunk > current_)
      return;  // a lower frame has already gone, and its cells with it
    if (chunk == current_) {
      top_ = std::min(top_, cells);
      if (chunk == 0 || top_ != chunks_[chunk].cells.get())
        return;
      // The chunk is empty, so the frames below go on where they stopped.
      enterLower(chunk - 1, chunks_[chunk - 1].top);
      return;
    }
    enterLower(chunk, cells);
  }

  void enterLower(std::size_t chunk, VmCell* top) {
    current_ = chunk;
    top_ = top;
    end_ = chunks_[chunk].cells.get() + chunks_[chunk].size;
    // One empty chunk stays, so that a call at the boundary does not allocate
    // each time. It is no charged memory, so it may not be out of proportion.
    const bool spare = chunks_[chunk + 1].size <= std::max(2 * chunks_[chunk].size, kSmallChunk);
    chunks_.resize(chunk + (spare ? 2 : 1));
  }

  std::vector<Chunk> chunks_;
  std::size_t current_ = 0;
  VmCell* top_ = nullptr;
  VmCell* end_ = nullptr;
};

}  // namespace caldril::vm
