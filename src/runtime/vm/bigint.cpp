#include "runtime/vm/bigint.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <limits>

#include "runtime/vm/memory/allocation_budget.h"
#include "runtime/vm/preparation_work.h"
#include "runtime/vm/work_meter.h"
#include "runtime/vm/utf8_text.h"

namespace caldril::vm::bigint {

void* Scratch::do_allocate(std::size_t bytes, std::size_t alignment) {
  budget.charge(bytes);
  try {
    return std::pmr::new_delete_resource()->allocate(bytes, alignment);
  } catch (...) {
    budget.release(bytes);
    throw;
  }
}

void Scratch::do_deallocate(void* block, std::size_t bytes, std::size_t alignment) {
  std::pmr::new_delete_resource()->deallocate(block, bytes, alignment);
  budget.release(bytes);
}

// INTRINSIC-011(3), OPCODE-006: charge each limb pass before starting it. The
// preparation probe can decline a large pass and let the isolate run it fresh.
void work(uint64_t units) {
  PreparationWork::debit(units);
  metering::work(units);
}

namespace {

using Magnitude = std::span<const uint32_t>;
using Limbs = Buffer<uint32_t>;

constexpr uint64_t base = uint64_t{1} << 32;

void normalize(Value& value) {
  while (!value.limbs.empty() && value.limbs.back() == 0) {
    work(1);
    value.limbs.pop_back();
  }
  if (value.limbs.empty())
    value.negative = false;
}

uint32_t bits(Magnitude value) {
  if (value.empty())
    return 0;
  return static_cast<uint32_t>((value.size() - 1) * 32 + std::bit_width(value.back()));
}

uint32_t limb(Magnitude value, std::size_t index) {
  return index < value.size() ? value[index] : 0;
}

void resize(Limbs& value, std::size_t size) {
  work(size - value.size());
  value.resize(size);
}

Value copy(View value, std::pmr::memory_resource* scratch) {
  Value result(scratch);
  work(value.limbs.size());
  result.limbs.assign(value.limbs);
  result.negative = value.negative;
  return result;
}

int compareMagnitude(Magnitude left, Magnitude right) {
  if (left.size() != right.size())
    return left.size() < right.size() ? -1 : 1;
  for (auto at = left.size(); at > 0; --at) {
    work(1);
    if (left[at - 1] != right[at - 1])
      return left[at - 1] < right[at - 1] ? -1 : 1;
  }
  return 0;
}

Value addMagnitude(Magnitude left, Magnitude right, std::pmr::memory_resource* scratch) {
  const auto size = std::max(left.size(), right.size());
  // A full-width operand can overflow only if a carry leaves the top limb.
  // Test that before allocating the result or doing the addition.
  if (size == maxLimbs) {
    work(size);
    uint64_t carry = 0;
    for (std::size_t i = 0; i < size; ++i)
      carry = (static_cast<uint64_t>(limb(left, i)) + limb(right, i) + carry) >> 32;
    if (carry)
      throw Error::Range;
  }
  Value result(scratch);
  // Reserve the carry cell up front so push_back has no hidden limb copy.
  result.limbs.reserve(std::min<std::size_t>(size + 1, maxLimbs));
  resize(result.limbs, size);
  work(size);
  uint64_t carry = 0;
  for (std::size_t i = 0; i < size; ++i) {
    const auto sum = static_cast<uint64_t>(limb(left, i)) + limb(right, i) + carry;
    result.limbs[i] = static_cast<uint32_t>(sum);
    carry = sum >> 32;
  }
  if (carry)
    result.limbs.push_back(static_cast<uint32_t>(carry));
  return result;
}

Value subtractMagnitude(Magnitude left, Magnitude right, std::pmr::memory_resource* scratch) {
  Value result(scratch);
  resize(result.limbs, left.size());
  work(left.size());
  uint64_t borrow = 0;
  for (std::size_t i = 0; i < left.size(); ++i) {
    const auto subtrahend = static_cast<uint64_t>(limb(right, i)) + borrow;
    result.limbs[i] = static_cast<uint32_t>(left[i] - subtrahend);
    borrow = left[i] < subtrahend;
  }
  normalize(result);
  return result;
}

Value add(View left, View right, std::pmr::memory_resource* scratch) {
  if (left.negative == right.negative) {
    auto result = addMagnitude(left.limbs, right.limbs, scratch);
    result.negative = left.negative;
    return result;
  }
  const auto order = compareMagnitude(left.limbs, right.limbs);
  if (order == 0)
    return Value(scratch);
  if (order < 0)
    std::swap(left, right);
  auto result = subtractMagnitude(left.limbs, right.limbs, scratch);
  result.negative = left.negative;
  return result;
}

// Divide a little-endian magnitude by one word in place.
uint32_t divideWord(Limbs& words, uint32_t divisor) {
  work(words.size());
  uint64_t remainder = 0;
  for (auto i = words.size(); i > 0; --i) {
    const auto part = (remainder << 32) | words[i - 1];
    words[i - 1] = static_cast<uint32_t>(part / divisor);
    remainder = part % divisor;
  }
  return static_cast<uint32_t>(remainder);
}

void leftNormalize(Magnitude source, Limbs& target, unsigned count, bool extraWord) {
  resize(target, source.size() + extraWord);
  work(source.size());
  uint64_t carry = 0;
  for (std::size_t i = 0; i < source.size(); ++i) {
    const auto part = (uint64_t{source[i]} << count) | carry;
    target[i] = static_cast<uint32_t>(part);
    carry = part >> 32;
  }
  if (extraWord)
    target.back() = static_cast<uint32_t>(carry);
}

struct Quotient {
  explicit Quotient(std::pmr::memory_resource* scratch) : quotient(scratch), remainder(scratch) {}
  Value quotient;
  Value remainder;
};

// Knuth's Algorithm D in base 2^32. The normalized divisor makes each
// quotient-limb estimate at most two too large.
Quotient divide(Magnitude dividend, Magnitude divisor, std::pmr::memory_resource* scratch) {
  if (divisor.empty())
    throw Error::Range;
  Quotient result(scratch);
  if (compareMagnitude(dividend, divisor) < 0) {
    result.remainder = copy({false, dividend}, scratch);
    return result;
  }
  if (divisor.size() == 1) {
    result.quotient = copy({false, dividend}, scratch);
    const auto remainder = divideWord(result.quotient.limbs, divisor.front());
    if (remainder)
      result.remainder.limbs.push_back(remainder);
    normalize(result.quotient);
    return result;
  }

  const auto shift = static_cast<unsigned>(std::countl_zero(divisor.back()));
  const auto width = divisor.size();
  const auto quotientSize = dividend.size() - width + 1;
  Limbs top(scratch);
  Limbs bottom(scratch);
  leftNormalize(dividend, top, shift, true);
  leftNormalize(divisor, bottom, shift, false);
  resize(result.quotient.limbs, quotientSize);
  work(quotientSize * (2 * width + 4));
  for (auto offset = quotientSize; offset-- > 0;) {
    const auto head = (uint64_t{top[offset + width]} << 32) | top[offset + width - 1];
    uint64_t estimate = std::min(base - 1, head / bottom.back());
    auto remainder = head - estimate * bottom.back();
    while (remainder < base &&
           estimate * bottom[width - 2] > (remainder << 32) + top[offset + width - 2]) {
      --estimate;
      remainder += bottom.back();
    }

    uint64_t carry = 0;
    for (std::size_t i = 0; i < width; ++i) {
      const auto product = estimate * bottom[i] + carry;
      const auto part = static_cast<uint32_t>(product);
      carry = (product >> 32) + (top[offset + i] < part);
      top[offset + i] -= part;
    }
    const bool borrowed = top[offset + width] < carry;
    top[offset + width] -= static_cast<uint32_t>(carry);
    if (borrowed) {
      --estimate;
      carry = 0;
      for (std::size_t i = 0; i < width; ++i) {
        const auto sum = uint64_t{top[offset + i]} + bottom[i] + carry;
        top[offset + i] = static_cast<uint32_t>(sum);
        carry = sum >> 32;
      }
      top[offset + width] += static_cast<uint32_t>(carry);
    }
    result.quotient.limbs[offset] = static_cast<uint32_t>(estimate);
  }

  resize(result.remainder.limbs, width);
  work(width);
  for (std::size_t i = 0; i < width; ++i) {
    const auto pair = (uint64_t{top[i + 1]} << 32) | top[i];
    result.remainder.limbs[i] = static_cast<uint32_t>(pair >> shift);
  }
  normalize(result.quotient);
  normalize(result.remainder);
  return result;
}

Value multiply(View left, View right, std::pmr::memory_resource* scratch) {
  if (left.limbs.empty() || right.limbs.empty())
    return Value(scratch);
  const auto sumBits = bits(left.limbs) + bits(right.limbs);
  if (sumBits > maxBits + 1)
    throw Error::Range;
  if (sumBits == maxBits + 1) {
    // A length bound is off by one here. Compare against floor(limit / rhs)
    // so that the product itself never runs if it would be too large.
    Limbs limit(scratch);
    work(maxLimbs);
    limit.resize(maxLimbs, UINT32_MAX);
    const auto boundary = divide(limit, right.limbs, scratch);
    if (compareMagnitude(left.limbs, boundary.quotient.limbs) > 0)
      throw Error::Range;
  }

  Value result(scratch);
  resize(result.limbs, std::min<std::size_t>(left.limbs.size() + right.limbs.size(), maxLimbs));
  work(left.limbs.size() * uint64_t{right.limbs.size()});
  for (std::size_t i = 0; i < left.limbs.size(); ++i) {
    uint64_t carry = 0;
    for (std::size_t j = 0; j < right.limbs.size(); ++j) {
      const auto product = uint64_t{left.limbs[i]} * right.limbs[j] + result.limbs[i + j] + carry;
      result.limbs[i + j] = static_cast<uint32_t>(product);
      carry = product >> 32;
    }
    if (i + right.limbs.size() < result.limbs.size())
      result.limbs[i + right.limbs.size()] = static_cast<uint32_t>(carry);
  }
  normalize(result);
  result.negative = left.negative != right.negative;
  return result;
}

bool odd(Magnitude value) { return (limb(value, 0) & 1) != 0; }

Value power(View value, View exponent, std::pmr::memory_resource* scratch) {
  if (exponent.negative)
    throw Error::Range;
  if (exponent.limbs.empty())
    return fromU64(1, scratch);
  const auto width = bits(value.limbs);
  if (width < 2) {
    auto result = copy(value, scratch);
    result.negative = value.negative && odd(exponent.limbs);
    return result;
  }
  if (exponent.limbs.size() != 1 || exponent.limbs.front() > (maxBits - 1) / (width - 1))
    throw Error::Range;

  auto remaining = exponent.limbs.front();
  auto factor = copy({false, value.limbs}, scratch);
  auto result = fromU64(1, scratch);
  while (remaining) {
    work(1);
    if ((remaining & 1) != 0)
      result = multiply(result, factor, scratch);
    remaining >>= 1;
    if (remaining)
      factor = multiply(factor, factor, scratch);
  }
  result.negative = value.negative && odd(exponent.limbs);
  return result;
}

Value shiftMagnitude(View value, bool left, uint32_t count, std::pmr::memory_resource* scratch) {
  if (value.limbs.empty())
    return Value(scratch);
  const auto width = bits(value.limbs);
  const auto whole = count / 32;
  const auto part = count % 32;
  if (left) {
    if (count > maxBits - width)
      throw Error::Range;
    Value result(scratch);
    resize(result.limbs, (width + count + 31) / 32);
    work(value.limbs.size());
    uint64_t carry = 0;
    for (std::size_t i = 0; i < value.limbs.size(); ++i) {
      const auto moved = (uint64_t{value.limbs[i]} << part) | carry;
      result.limbs[i + whole] = static_cast<uint32_t>(moved);
      carry = moved >> 32;
    }
    if (carry)
      result.limbs.back() = static_cast<uint32_t>(carry);
    result.negative = value.negative;
    return result;
  }

  if (count >= width)
    return fromI64(value.negative ? -1 : 0, scratch);
  Value result(scratch);
  result.limbs.reserve(std::min<std::size_t>(value.limbs.size() - whole + 1, maxLimbs));
  resize(result.limbs, value.limbs.size() - whole);
  work(result.limbs.size());
  for (std::size_t i = 0; i < result.limbs.size(); ++i) {
    const auto pair = (uint64_t{limb(value.limbs, i + whole + 1)} << 32) | value.limbs[i + whole];
    result.limbs[i] = static_cast<uint32_t>(pair >> part);
  }
  if (value.negative && count != 0) {
    bool discarded = (value.limbs[whole] & ((uint32_t{1} << part) - 1)) != 0;
    for (std::size_t i = 0; i < whole && !discarded; ++i) {
      work(1);
      discarded = value.limbs[i] != 0;
    }
    if (discarded) {
      for (auto& word : result.limbs) {
        work(1);
        if (++word != 0) {
          discarded = false;
          break;
        }
      }
      if (discarded)
        result.limbs.push_back(1);
    }
  }
  result.negative = value.negative;
  normalize(result);
  return result;
}

struct TwosComplement {
  explicit TwosComplement(View input) : input(input), carry(input.negative) {}
  uint32_t at(std::size_t index) {
    auto value = limb(input.limbs, index);
    if (input.negative) {
      value = ~value + carry;
      carry = carry && value == 0;
    }
    return value;
  }

  View input;
  bool carry;
};

void restoreMagnitude(Value& value, bool negative, uint32_t highMask) {
  if (!value.limbs.empty()) {
    if (negative) {
      work(value.limbs.size());
      bool carry = true;
      for (auto& word : value.limbs) {
        word = ~word + carry;
        carry = carry && word == 0;
      }
    }
    value.limbs.back() &= highMask;
  }
  value.negative = negative;
  normalize(value);
}

Value bitwise(Binary operation, View left, View right, std::pmr::memory_resource* scratch) {
  const auto apply = [operation](uint32_t l, uint32_t r) {
    switch (operation) {
      case Binary::And: return l & r;
      case Binary::Or: return l | r;
      default: return l ^ r;
    }
  };
  const auto extended = std::max(left.limbs.size(), right.limbs.size()) + 1;
  const bool negative = apply(left.negative, right.negative) != 0;
  if (negative && extended > maxLimbs) {
    // The only oversized negative result at this boundary has zero low
    // limbs in two's complement and a nonzero infinite sign extension.
    TwosComplement l(left), r(right);
    bool fits = false;
    for (std::size_t i = 0; i < maxLimbs && !fits; ++i) {
      work(1);
      fits = apply(l.at(i), r.at(i)) != 0;
    }
    if (!fits)
      throw Error::Range;
  }

  Value result(scratch);
  resize(result.limbs, std::min<std::size_t>(extended, maxLimbs));
  work(result.limbs.size());
  TwosComplement l(left), r(right);
  for (std::size_t i = 0; i < result.limbs.size(); ++i)
    result.limbs[i] = apply(l.at(i), r.at(i));
  restoreMagnitude(result, negative, UINT32_MAX);
  return result;
}

bool anyLowBits(Magnitude value, uint32_t count) {
  const auto words = count / 32;
  for (uint32_t i = 0; i < words; ++i) {
    work(1);
    if (value[i] != 0)
      return true;
  }
  return (limb(value, words) & ((uint32_t{1} << (count % 32)) - 1)) != 0;
}

uint64_t leadingBits(Magnitude value, uint32_t drop) {
  const auto index = drop / 32;
  const auto start = drop % 32;
  const auto low = (uint64_t{limb(value, index + 1)} << 32) | limb(value, index);
  return (low >> start) | (start ? uint64_t{limb(value, index + 2)} << (64 - start) : 0);
}

// ECMAScript whitespace and line terminators, in code-point order.
bool whitespace(char32_t cp) {
  return (cp >= U'\t' && cp <= U'\r') || cp == U' ' || cp == 0xa0 || cp == 0x1680 ||
      (cp >= 0x2000 && cp <= 0x200a) || cp == 0x2028 || cp == 0x2029 ||
      cp == 0x202f || cp == 0x205f || cp == 0x3000 || cp == 0xfeff;
}

std::string_view trim(std::string_view text) {
  metering::ScanTally scan;
  const auto skip = [&](std::size_t at) -> std::size_t {
    const auto size = utf8::sequenceLength(text, at, &scan);
    PreparationWork::debit(size ? size : 1);
    if (!size)
      return 0;
    auto cp = static_cast<char32_t>(static_cast<uint8_t>(text[at]));
    if (size > 1) {
      cp &= (1u << (7 - size)) - 1;
      for (std::size_t i = 1; i < size; ++i)
        cp = (cp << 6) | (static_cast<uint8_t>(text[at + i]) & 0x3f);
    }
    return whitespace(cp) ? size : 0;
  };
  std::size_t first = 0;
  std::size_t last = text.size();
  while (first < last) {
    const auto size = skip(first);
    if (!size) break;
    first += size;
  }
  while (last > first) {
    auto at = last - 1;
    while (at > first && last - at < 4 &&
           utf8::isContinuation(static_cast<uint8_t>(text[at])))
      --at;
    if (skip(at) != last - at) break;
    last = at;
  }
  return text.substr(first, last - first);
}

int digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'z') return c - 'a' + 10;
  if (c >= 'A' && c <= 'Z') return c - 'A' + 10;
  return 36;
}

struct RadixChunk {
  uint32_t base = 1;
  uint32_t digits = 0;
};

RadixChunk chunkFor(uint32_t radix) {
  RadixChunk chunk;
  while (chunk.base <= UINT32_MAX / radix) {
    chunk.base *= radix;
    ++chunk.digits;
  }
  return chunk;
}

void accumulate(Limbs& words, uint32_t radixPower, uint32_t chunk) {
  if (words.size() == maxLimbs) {
    work(words.size());
    uint64_t carry = chunk;
    for (const auto word : words)
      carry = (uint64_t{word} * radixPower + carry) >> 32;
    if (carry)
      throw Error::Range;
  }
  work(words.size());
  uint64_t carry = chunk;
  for (auto& word : words) {
    const auto next = uint64_t{word} * radixPower + carry;
    word = static_cast<uint32_t>(next);
    carry = next >> 32;
  }
  if (carry)
    words.push_back(static_cast<uint32_t>(carry));
}

} // namespace

Value parse(std::string_view source, int radix, std::pmr::memory_resource* scratch) {
  const auto text = trim(source);
  bool negative = false;
  std::size_t at = 0;
  bool signedText = false;
  if (!text.empty() && (text.front() == '+' || text.front() == '-')) {
    negative = text.front() == '-';
    signedText = true;
    ++at;
  }
  if (radix == 0) {
    radix = 10;
    if (!signedText && text.size() >= 2 && text.front() == '0') {
      switch (text[1]) {
        case 'x': case 'X': radix = 16; at = 2; break;
        case 'o': case 'O': radix = 8; at = 2; break;
        case 'b': case 'B': radix = 2; at = 2; break;
      }
    }
  }
  if (radix < 2 || radix > 36)
    throw Error::Range;
  if (at != 0 && at == text.size())
    throw Error::Syntax;

  auto first = text.size();
  metering::ScanTally scan;
  for (auto i = at; i < text.size(); ++i) {
    PreparationWork::debit(1);
    scan.examine();
    const int n = digit(text[i]);
    if (n >= radix)
      throw Error::Syntax;
    if (first == text.size() && n != 0)
      first = i;
  }
  Value result(scratch);
  if (first == text.size())
    return result;

  const auto radixBits = static_cast<unsigned>(std::bit_width(static_cast<uint32_t>(radix - 1)));
  const auto length = text.size() - first;
  if (length - 1 > maxBits / (radixBits - (std::has_single_bit(static_cast<uint32_t>(radix)) ? 0 : 1)))
    throw Error::Range;
  if (std::has_single_bit(static_cast<uint32_t>(radix))) {
    const auto totalBits = (length - 1) * radixBits + std::bit_width(static_cast<uint32_t>(digit(text[first])));
    if (totalBits > maxBits)
      throw Error::Range;
    resize(result.limbs, (totalBits + 31) / 32);
    work(length);
    for (std::size_t i = 0; i < length; ++i) {
      const auto offset = i * radixBits;
      const auto part = static_cast<uint32_t>(digit(text[text.size() - 1 - i]));
      const auto shifted = uint64_t{part} << (offset % 32);
      result.limbs[offset / 32] |= static_cast<uint32_t>(shifted);
      if (shifted > UINT32_MAX)
        result.limbs[offset / 32 + 1] |= static_cast<uint32_t>(shifted >> 32);
    }
  } else {
    const auto chunk = chunkFor(static_cast<uint32_t>(radix));
    result.limbs.reserve(std::min<std::size_t>((length * radixBits + 31) / 32, maxLimbs));
    work(length);
    auto pos = first;
    while (pos < text.size()) {
      const auto size = std::min<std::size_t>(chunk.digits, text.size() - pos);
      uint32_t value = 0;
      uint32_t multiplier = 1;
      for (std::size_t end = pos + size; pos < end; ++pos) {
        value = value * static_cast<uint32_t>(radix) + static_cast<uint32_t>(digit(text[pos]));
        multiplier *= static_cast<uint32_t>(radix);
      }
      accumulate(result.limbs, multiplier, value);
    }
  }
  result.negative = negative;
  return result;
}

Buffer<char> format(View value, int radix, std::pmr::memory_resource* scratch) {
  if (radix < 2 || radix > 36)
    throw Error::Range;
  Buffer<char> result(scratch);
  if (value.limbs.empty()) {
    result.push_back('0');
    return result;
  }
  constexpr std::string_view digits = "0123456789abcdefghijklmnopqrstuvwxyz";
  const auto radixBits = static_cast<unsigned>(std::bit_width(static_cast<uint32_t>(radix - 1)));
  const auto width = bits(value.limbs);
  if (std::has_single_bit(static_cast<uint32_t>(radix))) {
    const auto length = (width + radixBits - 1) / radixBits;
    result.reserve(length + value.negative);
    if (value.negative) result.push_back('-');
    work(length);
    for (auto i = length; i-- > 0;) {
      const auto at = i * radixBits;
      const auto pair = (uint64_t{limb(value.limbs, at / 32 + 1)} << 32) | value.limbs[at / 32];
      result.push_back(digits[(pair >> (at % 32)) & static_cast<uint64_t>(radix - 1)]);
    }

  } else {
    const auto chunk = chunkFor(static_cast<uint32_t>(radix));
    auto rest = copy(value, scratch);
    const auto maximumDigits = (width + radixBits - 2) / (radixBits - 1);
    result.reserve(maximumDigits + value.negative);
    while (!rest.limbs.empty()) {
      auto word = divideWord(rest.limbs, chunk.base);
      normalize(rest);
      work(chunk.digits);
      for (uint32_t i = 0; i < chunk.digits; ++i) {
        result.push_back(digits[word % static_cast<uint32_t>(radix)]);
        word /= static_cast<uint32_t>(radix);
        if (word == 0 && rest.limbs.empty()) break;
      }
    }
    if (value.negative)
      result.push_back('-');
    work(result.size());
    std::reverse(result.begin(), result.end());
  }
  return result;
}

Value fromU64(uint64_t value, std::pmr::memory_resource* scratch) {
  Value result(scratch);
  if (value > UINT32_MAX)
    result.limbs = {static_cast<uint32_t>(value), static_cast<uint32_t>(value >> 32)};
  else if (value != 0)
    result.limbs = {static_cast<uint32_t>(value)};
  return result;
}

Value fromI64(int64_t value, std::pmr::memory_resource* scratch) {
  const auto bits = static_cast<uint64_t>(value);
  auto result = fromU64(value < 0 ? uint64_t{0} - bits : bits, scratch);
  result.negative = value < 0;
  return result;
}

Value fromF64(double value, std::pmr::memory_resource* scratch) {
  if (!std::isfinite(value) || std::trunc(value) != value)
    throw Error::Range;
  if (value == 0)
    return Value(scratch);
  const auto raw = std::bit_cast<uint64_t>(value);
  const auto significand = (uint64_t{1} << 52) | (raw & ((uint64_t{1} << 52) - 1));
  const auto exponent = static_cast<int>((raw >> 52) & 0x7ff) - 1023 - 52;
  auto result = fromU64(exponent < 0 ? significand >> -exponent : significand, scratch);
  result.negative = value < 0;
  if (exponent > 0)
    return shiftMagnitude(result, true, static_cast<uint32_t>(exponent), scratch);
  return result;
}

bool toU64(View value, uint64_t& result) {
  if (value.negative || value.limbs.size() > 2)
    return false;
  result = (uint64_t{limb(value.limbs, 1)} << 32) | limb(value.limbs, 0);
  return true;
}

bool toI64(View value, int64_t& result) {
  uint64_t magnitude = 0;
  if (!toU64({false, value.limbs}, magnitude) ||
      magnitude > static_cast<uint64_t>(INT64_MAX) + value.negative)
    return false;
  result = std::bit_cast<int64_t>(value.negative ? uint64_t{0} - magnitude : magnitude);
  return true;
}

double toF64(View value) {
  const auto width = bits(value.limbs);
  if (width == 0)
    return 0;
  const auto negative = uint64_t{value.negative} << 63;
  if (width > 1024)
    return std::bit_cast<double>(negative | (uint64_t{0x7ff} << 52));
  if (width <= 53) {
    const auto rounded = static_cast<double>(leadingBits(value.limbs, 0));
    return value.negative ? -rounded : rounded;
  }

  const auto drop = width - 53;
  auto kept = leadingBits(value.limbs, drop);
  const auto halfway = (limb(value.limbs, (drop - 1) / 32) >> ((drop - 1) % 32)) & 1;
  if (halfway && ((kept & 1) != 0 || anyLowBits(value.limbs, drop - 1)))
    ++kept;
  const auto exponent = static_cast<uint64_t>(width - 1 + 1023 - 1);
  return std::bit_cast<double>(negative | ((exponent << 52) + kept));
}

Value unary(Unary operation, View input, std::pmr::memory_resource* scratch) {
  switch (operation) {
    case Unary::Negate: {
      auto result = copy(input, scratch);
      result.negative = !input.negative && !input.limbs.empty();
      return result;
    }
    case Unary::Not: {
      const std::array<uint32_t, 1> one{1};
      if (input.negative)
        return subtractMagnitude(input.limbs, one, scratch);
      auto result = addMagnitude(input.limbs, one, scratch);
      result.negative = true;
      return result;
    }
  }
  throw Error::Range;
}

Value binary(Binary operation, View left, View right, std::pmr::memory_resource* scratch) {
  switch (operation) {
    case Binary::Add: return add(left, right, scratch);
    case Binary::Subtract:
      right.negative = !right.negative && !right.limbs.empty();
      return add(left, right, scratch);
    case Binary::Multiply: return multiply(left, right, scratch);
    case Binary::Divide:
    case Binary::Remainder: {
      auto result = divide(left.limbs, right.limbs, scratch);
      result.quotient.negative = !result.quotient.limbs.empty() && left.negative != right.negative;
      result.remainder.negative = !result.remainder.limbs.empty() && left.negative;
      return operation == Binary::Divide ? std::move(result.quotient) : std::move(result.remainder);
    }
    case Binary::Power: return power(left, right, scratch);
    case Binary::And:
    case Binary::Or:
    case Binary::Xor: return bitwise(operation, left, right, scratch);
    case Binary::LeftShift:
    case Binary::RightShift: {
      const bool leftward = (operation == Binary::LeftShift) != right.negative;
      const auto count = right.limbs.size() > 1 ? maxBits + 1 : limb(right.limbs, 0);
      return shiftMagnitude(left, leftward, count, scratch);
    }
  }
  throw Error::Range;
}

Value narrow(double width, View value, bool signedResult, std::pmr::memory_resource* scratch) {
  width = std::isnan(width) ? 0 : std::trunc(width);
  if (width < 0 || width > 9007199254740991.0)
    throw Error::Range;
  if (width == 0 || value.limbs.empty())
    return Value(scratch);
  if (width > maxBits) {
    if (signedResult || !value.negative)
      return copy(value, scratch);
    throw Error::Range;
  }
  const auto count = static_cast<uint32_t>(width);
  const auto size = (count + 31) / 32;
  const auto topBit = uint32_t{1} << ((count - 1) % 32);
  const auto topMask = topBit | (topBit - 1);
  if ((!value.negative || signedResult) && bits(value.limbs) < count)
    return copy(value, scratch);

  Value result(scratch);
  resize(result.limbs, size);
  work(size);
  TwosComplement words(value);
  for (std::size_t i = 0; i < size; ++i)
    result.limbs[i] = words.at(i);
  const auto negative = signedResult && (result.limbs.back() & topBit) != 0;
  restoreMagnitude(result, negative, topMask);
  return result;
}

int compare(View left, View right) {
  if (left.negative != right.negative)
    return left.negative ? -1 : 1;
  const auto order = compareMagnitude(left.limbs, right.limbs);
  return left.negative ? -order : order;
}

int compareNumber(View left, double right, std::pmr::memory_resource* scratch) {
  if (std::isnan(right))
    return unordered;
  if (std::isinf(right))
    return right < 0 ? 1 : -1;
  const auto integral = std::trunc(right);
  const auto order = compare(left, fromF64(integral, scratch));
  if (order != 0 || integral == right)
    return order;
  return right < 0 ? 1 : -1;
}

int32_t hash(View value) {
  uint32_t result = 2166136261u ^ static_cast<uint32_t>(value.negative);
  work(value.limbs.size());
  for (const auto word : value.limbs)
    result = (result ^ word) * 16777619u;
  return std::bit_cast<int32_t>(result);
}

} // namespace caldril::vm::bigint
