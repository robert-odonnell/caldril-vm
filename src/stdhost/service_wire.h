#pragma once

// World-service wire format, version 2 (CONTRACT-SERVICE-004).
//
// A message is its contract's fields in order: an i32 is four little-endian
// bytes and an i64 eight, an f32 is its four IEEE 754 binary32 bytes and an
// f64 its eight binary64 bytes, and a variable-length field (string, bytes) is
// a little-endian uint32 byte length followed by exactly that many bytes.
//
// Version 1 let a single string or bytes field run to the end of the message,
// which fixed it at the end and made offsets static. Length prefixes retire
// that rule: a contract may carry several variable fields in any position, so
// fields are read sequentially rather than at known offsets.
//
// A decoder reads the fields its own contract declares and ignores whatever
// follows, which is what makes the format append-only: a newer client may
// send fields this host has never heard of.
//
// A request arrives from an untrusted isolate, so every read is checked. A
// truncated message, or a length that runs past the end, fails the read and
// leaves the reader failed for good, so a service can decode a whole request
// and ask ok() once before acting on it; the answer is that contract's
// BadRequest, never an out-of-bounds read.
//
// This codec deliberately knows nothing about the CLI hosts: it is the piece
// a standalone host library keeps.

#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace caldril::host::wire {

// Sequential reader over one message's bytes. The message outlives the reader.
class Reader final {
public:
  explicit Reader(const std::vector<uint8_t>& message)
      : data_(message.data()), size_(message.size()) {}

  bool i32(int32_t& value) {
    uint32_t bits = 0;
    if (!fixed(bits))
      return false;
    value = static_cast<int32_t>(bits);
    return true;
  }

  bool i64(int64_t& value) {
    uint64_t bits = 0;
    if (!fixed(bits))
      return false;
    value = static_cast<int64_t>(bits);
    return true;
  }

  bool f32(float& value) {
    uint32_t bits = 0;
    if (!fixed(bits))
      return false;
    value = std::bit_cast<float>(bits);
    return true;
  }

  bool f64(double& value) {
    uint64_t bits = 0;
    if (!fixed(bits))
      return false;
    value = std::bit_cast<double>(bits);
    return true;
  }

  // A variable-length field borrowed from the message, without copying.
  bool span(const uint8_t*& begin, std::size_t& size) {
    uint32_t length = 0;
    if (!fixed(length) || !advance(length))
      return false;
    size = static_cast<std::size_t>(length);
    begin = data_ + (cursor_ - size);
    return true;
  }

  bool text(std::string& value) {
    const uint8_t* begin = nullptr;
    std::size_t size = 0;
    if (!span(begin, size))
      return false;
    value.assign(reinterpret_cast<const char*>(begin), size);
    return true;
  }

  bool bytes(std::vector<uint8_t>& value) {
    const uint8_t* begin = nullptr;
    std::size_t size = 0;
    if (!span(begin, size))
      return false;
    value.assign(begin, begin + size);
    return true;
  }

  // False once any read has failed, and it stays false.
  bool ok() const { return ok_; }

  // Bytes past the fields read so far. A decoder ignores them.
  std::size_t remaining() const { return ok_ ? size_ - cursor_ : 0; }

private:
  template <typename Bits>
  bool fixed(Bits& bits) {
    const std::size_t width = sizeof(Bits);
    if (!advance(width))
      return false;
    bits = 0;
    for (std::size_t index = 0; index < width; ++index)
      bits |= static_cast<Bits>(data_[cursor_ - width + index]) << (8 * index);
    return true;
  }

  // uint64 arithmetic: a uint32 length must not wrap when the cursor is added.
  bool advance(std::size_t width) {
    if (!ok_ || static_cast<uint64_t>(cursor_) + width > size_) {
      ok_ = false;
      return false;
    }
    cursor_ += width;
    return true;
  }

  const uint8_t* data_ = nullptr;
  std::size_t size_ = 0;
  std::size_t cursor_ = 0;
  bool ok_ = true;
};

// Builds a message field by field. Calls chain: Writer().i32(handle).take().
class Writer final {
public:
  Writer& i32(int32_t value) { return fixed(static_cast<uint32_t>(value)); }
  Writer& i64(int64_t value) { return fixed(static_cast<uint64_t>(value)); }
  Writer& f32(float value) { return fixed(std::bit_cast<uint32_t>(value)); }
  Writer& f64(double value) { return fixed(std::bit_cast<uint64_t>(value)); }

  Writer& bytes(const uint8_t* begin, std::size_t size) {
    fixed(static_cast<uint32_t>(size));
    message_.insert(message_.end(), begin, begin + size);
    return *this;
  }

  Writer& bytes(const std::vector<uint8_t>& value) {
    return bytes(value.data(), value.size());
  }

  Writer& text(std::string_view value) {
    return bytes(reinterpret_cast<const uint8_t*>(value.data()), value.size());
  }

  const std::vector<uint8_t>& message() const { return message_; }
  std::vector<uint8_t> take() { return std::move(message_); }

private:
  template <typename Bits>
  Writer& fixed(Bits bits) {
    for (std::size_t index = 0; index < sizeof(Bits); ++index)
      message_.push_back(static_cast<uint8_t>(bits >> (8 * index)));
    return *this;
  }

  std::vector<uint8_t> message_;
};

}  // namespace caldril::host::wire
