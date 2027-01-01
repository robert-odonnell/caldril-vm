#include "byte_view_intrinsics.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

#include "runtime/vm/byte_arrays.h"
#include "runtime/vm/f64_math.h"
#include "runtime/vm/intrinsic_abi.h"

namespace caldril::vm::intrinsics {
namespace {

using byte_views::Kind;

std::optional<uint32_t> toIndex(double value) {
  const auto index = std::isnan(value) ? 0.0 : std::trunc(value);
  if (index < 0 || index > byte_views::maximumBytes)
    return std::nullopt;
  return static_cast<uint32_t>(index);
}

uint32_t relativeIndex(double value, uint32_t length) {
  const auto index = std::isnan(value) ? 0.0 : std::trunc(value);
  const auto relative = index < 0 ? length + index : index;
  return static_cast<uint32_t>(std::clamp(relative, 0.0, static_cast<double>(length)));
}

void bulkWork(uint64_t bytes) {
  PreparationWork::debit(bytes);
  metering::copyBytes(bytes);
}

void writeBits(std::span<uint8_t> bytes, uint64_t bits, bool little) {
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    bytes[little ? i : bytes.size() - 1 - i] = static_cast<uint8_t>(bits);
    bits >>= 8;
  }
}

constexpr uint32_t nan32 = 0x7fc00000;

uint32_t roundToBinary32(double number) {
  const auto bits = std::bit_cast<uint64_t>(number);
  const auto sign = static_cast<uint32_t>(bits >> 32) & 0x80000000u;
  const auto exponent = static_cast<int32_t>((bits >> 52) & 0x7ff) - 1023;
  const auto fraction = bits & ((uint64_t{1} << 52) - 1);
  if (exponent == 1024)
    return fraction ? nan32 : sign | 0x7f800000u;
  if (exponent > 127)
    return sign | 0x7f800000u;
  if (exponent < -150)
    return sign;
  const auto significand = fraction | (uint64_t{1} << 52);
  const bool normal = exponent >= -126;
  const auto shift = normal ? 29 : -exponent - 97;
  const auto truncated = significand >> shift;
  const auto half = uint64_t{1} << (shift - 1);
  const auto remainder = significand & ((half << 1) - 1);
  const auto rounded = truncated + (remainder > half || (remainder == half && (truncated & 1)));
  // The leading bit supplies one unit of exponent. A carry supplies two.
  const auto biased = normal ? static_cast<uint32_t>(exponent + 126) << 23 : 0u;
  return sign | (biased + static_cast<uint32_t>(rounded));
}

uint64_t clampByte(double number) {
  if (!(number > 0))
    return 0;
  if (number >= 255)
    return 255;
  const auto lower = static_cast<uint64_t>(number);
  const auto fraction = number - static_cast<double>(lower);
  return lower + (fraction > 0.5 || (fraction == 0.5 && (lower & 1)));
}

uint64_t encodeNumber(Kind kind, double number) {
  if (kind == Kind::Float32)
    return roundToBinary32(number);
  if (kind == Kind::Float64)
    return std::isnan(number) ? byte_views::nan64 : std::bit_cast<uint64_t>(number);
  if (kind == Kind::Uint8Clamped)
    return clampByte(number);
  if (!std::isfinite(number))
    return 0;
  const auto modulus = uint64_t{1} << (8 * byte_views::width(kind));
  const auto remainder = static_cast<int64_t>(
      f64math::remainder(std::trunc(number), static_cast<double>(modulus)));
  return static_cast<uint64_t>(remainder) & (modulus - 1);
}

uint64_t encodeInteger(bigint::View value) {
  uint64_t bits = value.limbs.empty() ? 0 : value.limbs.front();
  if (value.limbs.size() >= 2)
    bits |= uint64_t{value.limbs[1]} << 32;
  return value.negative ? 0 - bits : bits;
}

void fillLanes(std::span<uint8_t> bytes, uint32_t width, uint64_t bits) {
  bulkWork(bytes.size());
  if (width == 1) {
    std::fill(bytes.begin(), bytes.end(), static_cast<uint8_t>(bits));
    return;
  }
  for (std::size_t offset = 0; offset < bytes.size(); offset += width)
    writeBits(bytes.subspan(offset, width), bits, true);
}

void moveBytes(std::span<uint8_t> to, std::span<const uint8_t> from) {
  bulkWork(from.size());
  if (!from.empty())
    std::memmove(to.data(), from.data(), from.size());
}

} // namespace

uint32_t ByteViewsHandler::token(int32_t handle) {
  uint32_t index = 0;
  HandleError error{};
  if (!parseObjectHandle(handle, index, error))
    trap(error.code, error.reason);
  return index;
}

uint32_t ByteViewsHandler::nominal(int32_t kind) {
  if (kind < 0 || static_cast<std::size_t>(kind) >= v.program.byteViewTypeIds.size())
    trap(TrapCode::InvalidCallArgs, "invalid byte view kind");
  const auto type = v.program.byteViewTypeIds[kind];
  if (type == 0 || type >= v.program.classLayouts.size() ||
      !v.program.classLayouts[type].isValid || v.program.classLayouts[type].fieldCount != 0)
    trap(TrapCode::TypeMismatch, "byte view class is missing or has fields");
  return type;
}

std::span<uint8_t> ByteViewsHandler::buffer(int32_t handle) {
  const auto bytes = v.memory.mutableBufferBytes(token(handle));
  if (!bytes)
    trap(TrapCode::InvalidHandle, "invalid byte buffer handle");
  return *bytes;
}

ByteViewsHandler::Span ByteViewsHandler::span(int32_t handle, bool permitDataView) {
  const auto* payload = v.memory.bytePayload(token(handle));
  if (!payload)
    trap(TrapCode::InvalidHandle, "invalid byte view handle");
  const auto* view = std::get_if<View>(payload);
  if (!view || (!permitDataView && view->kind == Kind::DataView))
    trap(TrapCode::TypeMismatch, "operand is not a typed array");
  const auto bytes = buffer(view->buffer);
  if (!view->fits(bytes.size()))
    trap(TrapCode::InvalidArray, "invalid byte view extent");
  return {*view, bytes.subspan(view->offset, view->length * byte_views::width(view->kind))};
}

// INTRINSIC-013(3), INTRINSIC-013(4): subscript and DataView bounds are
// independent of the buffer length. Only DataView offsets use ToIndex.
ByteViewsHandler::Lane ByteViewsHandler::element(int32_t handle, double index,
    int32_t dataKind, bool little, bool bigInt) {
  const auto data = span(handle, true);
  const auto kind = dataKind ? static_cast<Kind>(dataKind) : data.view.kind;
  const auto width = byte_views::width(kind);
  if (width == 0 || kind == Kind::DataView || byte_views::isBigInt(kind) != bigInt)
    trap(TrapCode::TypeMismatch, "byte view operation has the wrong element kind");
  if (dataKind) {
    if (data.view.kind != Kind::DataView || kind == Kind::Uint8Clamped)
      trap(TrapCode::TypeMismatch, "operand is not a DataView");
    const auto offset = toIndex(index);
    if (!offset || *offset > data.bytes.size() || width > data.bytes.size() - *offset)
      trap(TrapCode::InvalidArray, "DataView access is outside the view");
    return {data.bytes.subspan(*offset, width), kind, little};
  }
  if (!(index >= 0 && index < data.view.length) || index != std::trunc(index))
    trap(TrapCode::InvalidArray, "typed array subscript is outside the view");
  return {data.bytes.subspan(static_cast<uint32_t>(index) * width, width), kind, true};
}

bigint::View ByteViewsHandler::integer(uint16_t argument) {
  bigint::View integer;
  if (!v.memory.tryGetBigInt(token(v.arg(argument)), integer))
    trap(TrapCode::TypeMismatch, "operand is not a bigint");
  return integer;
}

double ByteViewsHandler::number(uint16_t argument) const {
  return std::bit_cast<double>(v.arg64(argument));
}

void ByteViewsHandler::result(VmCell bits, bool allocated) {
  if (!v.setResult64(bits))
    trap(TrapCode::InvalidReg, "invalid reg r0");
  if (allocated && bits != 0)
    v.memory.maybeCollect(v.buildRoots);
}

// INTRINSIC-013(5): all validation precedes any write. Identical kinds
// preserve bytes; overlapping mixed kinds snapshot the original bytes.
bool ByteViewsHandler::set(Span destination, Span source, double index) {
  const auto offset = toIndex(index);
  if (!offset || *offset > destination.view.length ||
      source.view.length > destination.view.length - *offset)
    return false;
  const auto from = source.view.kind;
  const auto to = destination.view.kind;
  if (byte_views::isBigInt(from) != byte_views::isBigInt(to))
    trap(TrapCode::TypeMismatch, "typed array set mixes numbers and bigints");
  const auto sourceWidth = byte_views::width(from);
  const auto destWidth = byte_views::width(to);
  const auto output = destination.bytes.subspan(*offset * destWidth, source.view.length * destWidth);
  if (from == to || byte_views::isBigInt(from)) {
    moveBytes(output, source.bytes);
    return true;
  }

  const auto start = *offset * destWidth + destination.view.offset;
  const auto sourceStart = source.view.offset;
  const bool overlaps = destination.view.buffer == source.view.buffer &&
      start < sourceStart + source.bytes.size() && sourceStart < start + output.size();
  auto input = std::span<const uint8_t>(source.bytes);
  HeapReservation scratch(v.memory.allocationBudget(), overlaps ? input.size() : 0);
  std::vector<uint8_t> saved;
  if (overlaps) {
    bulkWork(input.size());
    saved.assign(input.begin(), input.end());
    input = saved;
  }
  bulkWork(input.size() + output.size());
  for (uint32_t i = 0; i < source.view.length; ++i) {
    const auto bits = byte_views::readBits(input.subspan(i * sourceWidth, sourceWidth), true);
    writeBits(output.subspan(i * destWidth, destWidth), encodeNumber(to, byte_views::decodeNumber(from, bits)), true);
  }
  return true;
}

Step ByteViewsHandler::execute() {
  switch (static_cast<IntrinsicId>(v.args.id)) {
    case IntrinsicId::ByteStorageNew: {
      const auto kind = v.arg(1);
      const std::optional<Kind> view = kind == 0 ? std::nullopt : std::optional(static_cast<Kind>(kind));
      if (view == Kind::DataView)
        trap(TrapCode::InvalidCallArgs, "DataView needs a backing buffer");
      const auto type = nominal(kind);
      const auto width = view ? byte_views::width(*view) : 1u;
      const auto length = toIndex(number(0));
      if (!length || *length > byte_views::maximumBytes / width) {
        result(0);
        break;
      }
      const auto bufferType = view ? nominal(0) : type;
      result(v.memory.allocByteBuffer(bufferType, *length * width, {},
          view ? std::optional(IMemoryManager::InitialByteView{type, *view}) : std::nullopt), true);
      break;
    }
    case IntrinsicId::ByteStorageView: {
      const auto kind = static_cast<Kind>(v.arg(4));
      const auto type = nominal(v.arg(4));
      const auto width = byte_views::width(kind);
      if (!width)
        trap(TrapCode::InvalidCallArgs, "invalid byte view kind");
      const auto bytes = buffer(v.arg(0));
      const auto offset = toIndex(number(1));
      if (!offset || *offset > bytes.size() || *offset % width != 0) {
        result(0);
        break;
      }
      const auto remaining = bytes.size() - *offset;
      const auto length = v.arg(3) ? std::optional(static_cast<uint32_t>(remaining / width)) : toIndex(number(2));
      if (!length || *length > remaining / width || (v.arg(3) && remaining % width != 0)) {
        result(0);
        break;
      }
      result(v.memory.allocByteView(type, {v.arg(0), *offset, *length, kind}), true);
      break;
    }
    case IntrinsicId::ByteStorageMetadata: {
      const auto handle = v.arg(0);
      const auto* payload = v.memory.bytePayload(token(handle));
      const auto property = v.arg(1);
      if (!payload)
        trap(TrapCode::InvalidHandle, "invalid buffer or view handle");
      if (property < 0 || property > 2)
        trap(TrapCode::InvalidCallArgs, "unknown byte view property");
      uint32_t value = 0;
      if (const auto* bytes = std::get_if<byte_views::Buffer>(payload)) {
        if (property != 1)
          trap(TrapCode::TypeMismatch, "ArrayBuffer has only byte length");
        value = static_cast<uint32_t>(bytes->size());
      } else {
        const auto data = span(handle, true);
        value = property == 0 ? data.view.length : property == 1 ?
            static_cast<uint32_t>(data.bytes.size()) : data.view.offset;
      }
      result(std::bit_cast<VmCell>(static_cast<double>(value)));
      break;
    }
    case IntrinsicId::ByteStorageBuffer:
      result(span(v.arg(0), true).view.buffer);
      break;
    case IntrinsicId::ByteStorageReadNumber: {
      const auto lane = element(v.arg(0), number(1), v.arg(2), v.arg(3) != 0, false);
      result(std::bit_cast<VmCell>(byte_views::decodeNumber(lane.kind, byte_views::readBits(lane.bytes, lane.little))));
      break;
    }
    case IntrinsicId::ByteStorageWriteNumber: {
      const auto lane = element(v.arg(0), number(1), v.arg(3), v.arg(4) != 0, false);
      writeBits(lane.bytes, encodeNumber(lane.kind, number(2)), lane.little);
      break;
    }
    case IntrinsicId::ByteStorageReadBigInt: {
      const auto lane = element(v.arg(0), number(1), v.arg(2), v.arg(3) != 0, true);
      const auto bits = byte_views::readBits(lane.bytes, lane.little);
      bigint::Scratch scratch(*v.memory.allocationBudget());
      const auto value = lane.kind == Kind::BigInt64 ?
          bigint::fromI64(std::bit_cast<int64_t>(bits), &scratch) : bigint::fromU64(bits, &scratch);
      result(v.memory.allocBigInt(value), true);
      break;
    }
    case IntrinsicId::ByteStorageWriteBigInt: {
      const auto lane = element(v.arg(0), number(1), v.arg(3), v.arg(4) != 0, true);
      writeBits(lane.bytes, encodeInteger(integer(2)), lane.little);
      break;
    }
    case IntrinsicId::ByteStorageRange: {
      const auto handle = v.arg(0);
      const auto* payload = v.memory.bytePayload(token(handle));
      if (!payload)
        trap(TrapCode::InvalidHandle, "invalid ranged buffer or view");
      if (const auto* bytes = std::get_if<byte_views::Buffer>(payload)) {
        if (v.arg(3))
          trap(TrapCode::TypeMismatch, "ArrayBuffer cannot create an alias");
        const auto start = relativeIndex(number(1), static_cast<uint32_t>(bytes->size()));
        const auto end = relativeIndex(number(2), static_cast<uint32_t>(bytes->size()));
        const auto length = end > start ? end - start : 0;
        result(v.memory.allocByteBuffer(nominal(0), length,
            std::span<const uint8_t>(*bytes).subspan(start, length)), true);
      } else {
        const auto data = span(handle);
        const auto start = relativeIndex(number(1), data.view.length);
        const auto end = relativeIndex(number(2), data.view.length);
        const auto count = end > start ? end - start : 0;
        const auto width = byte_views::width(data.view.kind);
        const auto type = nominal(static_cast<int32_t>(data.view.kind));
        if (v.arg(3))
          result(v.memory.allocByteView(type,
              {data.view.buffer, data.view.offset + start * width, count, data.view.kind}), true);
        else
          result(v.memory.allocByteBuffer(nominal(0), count * width,
              data.bytes.subspan(start * width, count * width),
              IMemoryManager::InitialByteView{type, data.view.kind}), true);
      }
      break;
    }
    case IntrinsicId::ByteStorageSet: {
      const auto destination = span(v.arg(0));
      const auto source = span(v.arg(1));
      result(set(destination, source, number(2)));
      break;
    }
    case IntrinsicId::ByteStorageFillNumber:
    case IntrinsicId::ByteStorageFillBigInt: {
      const auto data = span(v.arg(0));
      const bool bigInt = static_cast<IntrinsicId>(v.args.id) == IntrinsicId::ByteStorageFillBigInt;
      if (byte_views::isBigInt(data.view.kind) != bigInt)
        trap(TrapCode::TypeMismatch, "typed array fill has the wrong value kind");
      const auto start = relativeIndex(number(2), data.view.length);
      const auto end = std::max(start, relativeIndex(number(3), data.view.length));
      const auto width = byte_views::width(data.view.kind);
      const auto bits = bigInt ? encodeInteger(integer(1)) : encodeNumber(data.view.kind, number(1));
      fillLanes(data.bytes.subspan(start * width, (end - start) * width), width, bits);
      break;
    }
    case IntrinsicId::ByteStorageCopyWithin: {
      const auto data = span(v.arg(0));
      const auto target = relativeIndex(number(1), data.view.length);
      const auto start = relativeIndex(number(2), data.view.length);
      const auto end = std::max(start, relativeIndex(number(3), data.view.length));
      const auto width = byte_views::width(data.view.kind);
      const auto count = std::min(end - start, data.view.length - target);
      moveBytes(data.bytes.subspan(target * width, count * width),
                data.bytes.subspan(start * width, count * width));
      break;
    }
    case IntrinsicId::ByteStorageFromBytes: {
      uint32_t index = 0;
      HandleError error{};
      IMemoryManager::ArrayView array;
      if (!parseArrayHandle(v.arg(0), index, error))
        trap(error.code, error.reason);
      if (!v.memory.tryGetArray(index, array))
        trap(TrapCode::InvalidHandle, "invalid byte array handle");
      if (!array.items || array.elemIsRef || array.elemTypeId != v.program.u8TypeId || array.items->width() != 1)
        trap(TrapCode::TypeMismatch, "operand is not array<u8>");
      const auto length = static_cast<uint32_t>(array.items->size());
      result(v.memory.allocByteBuffer(nominal(0), length, {array.items->data(), length},
          IMemoryManager::InitialByteView{nominal(static_cast<int32_t>(Kind::Uint8)), Kind::Uint8}), true);
      break;
    }
    case IntrinsicId::ByteStorageToBytes: {
      const auto data = span(v.arg(0));
      if (data.view.kind != Kind::Uint8)
        trap(TrapCode::TypeMismatch, "operand is not Uint8Array");
      bulkWork(data.bytes.size());
      AllocationScope scope(v.memory.allocationBudget().get());
      ArrayStorage bytes(1, data.bytes.size());
      if (!data.bytes.empty())
        std::memcpy(bytes.data(), data.bytes.data(), data.bytes.size());
      result(v.memory.allocArray(v.program.u8TypeId, false, std::move(bytes)), true);
      break;
    }
    case IntrinsicId::ByteStorageReverse: {
      const auto data = span(v.arg(0));
      const auto width = byte_views::width(data.view.kind);
      bulkWork(data.bytes.size());
      for (uint32_t left = 0; left < data.view.length / 2; ++left) {
        const auto right = data.view.length - 1 - left;
        std::swap_ranges(data.bytes.begin() + left * width,
            data.bytes.begin() + (left + 1) * width, data.bytes.begin() + right * width);
      }
      break;
    }
    default:
      trap(TrapCode::InvalidIntrinsic, "unknown byte storage intrinsic");
  }
  return Step::Continue;
}

} // namespace caldril::vm::intrinsics
