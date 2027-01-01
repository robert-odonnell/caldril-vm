#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <memory_resource>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace caldril::vm {

struct AllocationBudget;

namespace bigint {

inline constexpr uint32_t maxBits = 1'048'576;
inline constexpr uint32_t maxLimbs = maxBits / 32;

// VM-VAL-008, VM-GC-006: bigints are normalized signed magnitudes. The low
// limb comes first, and zero has an empty magnitude and a positive sign.
struct View {
  bool negative = false;
  std::span<const uint32_t> limbs;
};

// The content of a heap slot, one pointer wide so that every other object slot
// pays no more. The first cell holds the limb count and the sign bit.
class Payload {
public:
  Payload() = default;
  explicit Payload(View value)
      : cells(std::make_unique_for_overwrite<uint32_t[]>(value.limbs.size() + 1)) {
    cells[0] = static_cast<uint32_t>(value.limbs.size()) | (value.negative ? signBit : 0);
    std::copy(value.limbs.begin(), value.limbs.end(), cells.get() + 1);
  }
  Payload(const Payload& source) : Payload(source.cells ? Payload(source.view()) : Payload()) {}
  Payload(Payload&&) noexcept = default;
  Payload& operator=(Payload&&) noexcept = default;

  std::size_t size() const { return cells ? cells[0] & ~signBit : 0; }
  View view() const {
    return cells ? View{(cells[0] & signBit) != 0, {cells.get() + 1, size()}} : View{};
  }

private:
  static constexpr uint32_t signBit = 0x80000000;
  std::unique_ptr<uint32_t[]> cells;
};

void work(uint64_t units);

// Capacity is logical and explicit. The host library's vector growth and
// short string representation must not change either budget.
template <class T>
class Buffer {
public:
  explicit Buffer(std::pmr::memory_resource* scratch) : scratch(scratch) {}
  ~Buffer() { release(); }
  Buffer(const Buffer&) = delete;
  Buffer& operator=(const Buffer&) = delete;
  Buffer(Buffer&& other) noexcept : scratch(other.scratch) { swap(other); }
  Buffer& operator=(Buffer&& other) noexcept {
    swap(other);
    return *this;
  }
  Buffer& operator=(std::initializer_list<T> values) {
    reserve(values.size());
    length = values.size();
    std::copy(values.begin(), values.end(), storage);
    return *this;
  }

  T* data() { return storage; }
  const T* data() const { return storage; }
  T* begin() { return storage; }
  const T* begin() const { return storage; }
  T* end() { return length ? storage + length : storage; }
  const T* end() const { return length ? storage + length : storage; }
  std::size_t size() const { return length; }
  bool empty() const { return length == 0; }
  const T& back() const { return storage[length - 1]; }
  T& back() { return storage[length - 1]; }
  const T& operator[](std::size_t n) const { return storage[n]; }
  T& operator[](std::size_t n) { return storage[n]; }
  void pop_back() { --length; }
  void push_back(T item) {
    reserve(length + 1);
    storage[length++] = item;
  }
  void reserve(std::size_t requested) {
    if (requested <= capacity)
      return;
    work(length);
    auto next = static_cast<T*>(scratch->allocate(requested * sizeof(T), alignof(T)));
    if (length)
      std::copy_n(storage, length, next);
    release();
    storage = next;
    capacity = requested;
  }
  void resize(std::size_t requested, T item = {}) {
    reserve(requested);
    if (requested > length)
      std::fill_n(storage + length, requested - length, item);
    length = requested;
  }
  void assign(std::span<const T> source) {
    reserve(source.size());
    length = source.size();
    if (length)
      std::copy(source.begin(), source.end(), storage);
  }

private:
  void release() {
    if (storage)
      scratch->deallocate(storage, capacity * sizeof(T), alignof(T));
  }
  void swap(Buffer& other) noexcept {
    std::swap(scratch, other.scratch);
    std::swap(storage, other.storage);
    std::swap(length, other.length);
    std::swap(capacity, other.capacity);
  }

  std::pmr::memory_resource* scratch;
  T* storage = nullptr;
  std::size_t length = 0;
  std::size_t capacity = 0;
};

struct Value {
  explicit Value(std::pmr::memory_resource* scratch) : limbs(scratch) {}
  operator View() const { return {negative, {limbs.data(), limbs.size()}}; }

  bool negative = false;
  Buffer<uint32_t> limbs;
};

// INTRINSIC-011(3), OPCODE-006: scratch bytes are charged before allocation.
class Scratch final : public std::pmr::memory_resource {
public:
  explicit Scratch(AllocationBudget& budget) : budget(budget) {}

private:
  void* do_allocate(std::size_t bytes, std::size_t alignment) override;
  void do_deallocate(void* block, std::size_t bytes, std::size_t alignment) override;
  bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }

  AllocationBudget& budget;
};

enum class Error { Range = 1, Syntax = 2 };

enum class Unary : int32_t { Negate, Not };
enum class Binary : int32_t {
  Add, Subtract, Multiply, Divide, Remainder, Power, And, Or, Xor, LeftShift, RightShift
};

Value fromU64(uint64_t value, std::pmr::memory_resource* scratch);
Value fromI64(int64_t value, std::pmr::memory_resource* scratch);
Value fromF64(double value, std::pmr::memory_resource* scratch);
bool toU64(View value, uint64_t& result);
bool toI64(View value, int64_t& result);
double toF64(View value);

Value parse(std::string_view source, int radix, std::pmr::memory_resource* scratch);
Buffer<char> format(View value, int radix, std::pmr::memory_resource* scratch);
Value unary(Unary operation, View input, std::pmr::memory_resource* scratch);
Value binary(Binary operation, View left, View right, std::pmr::memory_resource* scratch);
Value narrow(double width, View value, bool signedResult, std::pmr::memory_resource* scratch);
int compare(View left, View right);
int compareNumber(View left, double right, std::pmr::memory_resource* scratch);
int32_t hash(View value);

// The comparison against NaN is unordered.
inline constexpr int unordered = 2;

} // namespace bigint
} // namespace caldril::vm
