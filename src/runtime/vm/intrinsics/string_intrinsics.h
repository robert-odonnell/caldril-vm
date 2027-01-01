#pragma once

#include "intrinsic_handler.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/byte_arrays.h"
#include "runtime/vm/source_number_format.h"
#include "runtime/vm/utf16_text.h"
#include "runtime/vm/utf8_text.h"
#include "runtime/vm/unicode_case.h"
#include <bit>
#include <charconv>
#include <cmath>
#include <limits>
#include <string>

namespace caldril::vm::intrinsics {

class StringByteLenHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    HandleError err{};
    std::string_view text;
    if (!getStringView(&v.memory, v.arg(0), text, err))
      trap(err.code, err.reason);
    if (!v.setResult(static_cast<int32_t>(text.size())))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class StringByteAtHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    HandleError err{};
    std::string_view text;
    if (!getStringView(&v.memory, v.arg(0), text, err))
      trap(err.code, err.reason);
    const auto index = v.arg(1);
    if (index < 0 || static_cast<std::size_t>(index) >= text.size())
      trap(TrapCode::InvalidString, "invalid string index: use a whole number from zero to the length minus one");
    const auto byte = static_cast<uint8_t>(text[static_cast<std::size_t>(index)]);
    if (!v.setResult(static_cast<int32_t>(byte)))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class StrCatHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    HandleError err{};
    std::string_view lhsText;
    std::string_view rhsText;
    if (!getStringView(&v.memory, v.arg(0), lhsText, err) ||
        !getStringView(&v.memory, v.arg(1), rhsText, err))
      trap(err.code, err.reason);
    v.memory.checkAllocation(static_cast<uint64_t>(lhsText.size()) + rhsText.size());
    metering::ScanTally staging;
    staging.examine(lhsText.size() + rhsText.size());
    // Two halves of a pair that meet are its code point (INTRINSIC-STRING-021(2)).
    auto combined = utf16::joined(lhsText, rhsText);
    if (!v.setResult(v.memory.allocString(std::move(combined))))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }
};

class StrCmpHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    HandleError err{};
    std::string_view lhsText;
    std::string_view rhsText;
    if (!getStringView(&v.memory, v.arg(0), lhsText, err) ||
        !getStringView(&v.memory, v.arg(1), rhsText, err))
      trap(err.code, err.reason);
    // spec: INTRINSIC-STRING-005(2) — exactly -1, 0 or 1. The
    // library's magnitude is not portable: for a proper prefix, libstdc++
    // returns the length difference and libc++ returns -1 or 1, so the native
    // and WASM machines disagreed.
    const auto cmp = metering::compareBytes(lhsText, rhsText);
    const int32_t sign = cmp < 0 ? -1 : (cmp > 0 ? 1 : 0);
    if (!v.setResult(sign))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class StringStartsWithAtHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    HandleError err{};
    std::string_view text;
    std::string_view prefix;
    if (!getStringView(&v.memory, v.arg(0), text, err) ||
        !getStringView(&v.memory, v.arg(1), prefix, err))
      trap(err.code, err.reason);
    const auto index = v.arg(2);
    bool starts = false;
    if (index >= 0) {
      const auto startIndex = static_cast<std::size_t>(index);
      if (startIndex <= text.size() &&
          text.size() - startIndex >= prefix.size()) {
        starts = metering::compareBytes(text.substr(startIndex, prefix.size()), prefix) == 0;
      }
    }
    if (!v.setResult(starts ? 1 : 0))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

inline int32_t storeFormattedString(ValueContext& ctx, std::string_view text, uint64_t units = 2) {
  metering::work(units);
  return ctx.memory.allocString(text, {}, StringCopyWork::Bounded);
}

// The shortest decimal spelling that reads back as the same f32 (std::to_chars),
// so 1.0 formats as "1" and 1e20 as "1e+20"; infinities are "inf" and "-inf",
// and every NaN is "nan".
// The shortest decimal spelling that reads back as the same float
// (std::to_chars); every NaN is "nan".
inline std::string formatF32(float value) {
  if (std::isnan(value))
    return "nan";
  char buffer[32];
  const auto res = std::to_chars(buffer, buffer + sizeof(buffer), value);
  return std::string(buffer, res.ptr);
}

inline std::string formatF64(double value) {
  if (std::isnan(value))
    return "nan";
  char buffer[40];
  const auto res = std::to_chars(buffer, buffer + sizeof(buffer), value);
  return std::string(buffer, res.ptr);
}

class SourceNumberToStringHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    const auto text = formatSourceNumber(std::bit_cast<double>(v.arg64(0)));
    if (text.empty()) trap(TrapCode::InvalidIntrinsic, "source number formatting failed");
    if (!v.setResult(storeFormattedString(v, text)))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }
};

class BoolToStringHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    const auto value = v.arg(0) != 0;
    const auto text = value ? "true" : "false";
    if (!v.setResult(storeFormattedString(v, text, 0)))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }
};

class StringToBytesUtf8Handler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    HandleError err{};
    std::string_view text;
    if (!getStringView(&v.memory, v.arg(0), text, err))
      trap(err.code, err.reason);
    const auto bytes = allocByteArray(
        v.memory, v.program, reinterpret_cast<const uint8_t*>(text.data()), text.size());
    if (!v.setResult(bytes))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }
};

class StringFromBytesUtf8Handler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  
  Step execute() override {
    HandleError err{};
    IMemoryManager::ArrayView arr{};
    if (!getArrayView(&v.memory, v.arg(0), arr, err))
      trap(err.code, err.reason);
    // The string this builds must fit the heap; check before staging any
    // copy of its bytes, so a refused conversion allocates nothing.
    if (arr.items)
      v.memory.allocationBudget()->check(static_cast<uint64_t>(arr.items->size()) + 32);
    std::vector<uint8_t> bytes;
    if (!readByteArray(arr, v.program, bytes))
      trap(TrapCode::TypeMismatch, "invalid byte array");
    std::string text(bytes.begin(), bytes.end());
    metering::copyBytes(text.size());
    if (!v.setResult(v.memory.allocString(std::move(text))))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }
};

// The code-point intrinsics (INTRINSIC-STRING-014 to INTRINSIC-STRING-017):
// utf8_text.h defines their results, over the string's cached text shape.
// Every failure is a hard trap, InvalidString (VM-TRAP-002(2)): ill-formed
// text and offsets that are not boundaries are refused, never reinterpreted.
// None allocates.
class CodePointIntrinsicHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

protected:
  std::string_view text(int32_t handle, utf8::TextFacts& facts) {
    HandleError err{};
    std::string_view value;
    if (!getStringText(&v.memory, handle, value, facts, err))
      trap(err.code, err.reason);
    refuseOversized(value);
    return value;
  }

  // Offsets are i32: a longer string has offsets no argument can name.
  void refuseOversized(std::string_view value) {
    if (value.size() > static_cast<std::size_t>(std::numeric_limits<int32_t>::max()))
      trap(TrapCode::InvalidString, "string is too long for i32 offsets");
  }

  Step answer(const utf8::Outcome& outcome) {
    if (!outcome.ok)
      trap(TrapCode::InvalidString, outcome.reason);
    if (!v.setResult(outcome.value))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class StringCodePointsHandler final : public CodePointIntrinsicHandler {
public:
  using CodePointIntrinsicHandler::CodePointIntrinsicHandler;

  Step execute() override {
    utf8::TextFacts facts{};
    const auto value = text(v.arg(0), facts);
    return answer(utf8::codePoints(value, facts, v.arg(1), v.arg(2)));
  }
};

class StringAdvanceHandler final : public CodePointIntrinsicHandler {
public:
  using CodePointIntrinsicHandler::CodePointIntrinsicHandler;

  Step execute() override {
    utf8::TextFacts facts{};
    const auto value = text(v.arg(0), facts);
    return answer(utf8::advance(value, facts, v.arg(1), v.arg(2)));
  }
};

// A byte search needs no text shape.
class StringIndexOfHandler final : public CodePointIntrinsicHandler {
public:
  using CodePointIntrinsicHandler::CodePointIntrinsicHandler;

  Step execute() override {
    HandleError err{};
    std::string_view value;
    std::string_view needle;
    if (!getStringView(&v.memory, v.arg(0), value, err) ||
        !getStringView(&v.memory, v.arg(1), needle, err))
      trap(err.code, err.reason);
    refuseOversized(value);
    return answer(utf8::indexOf(value, needle, v.arg(2)));
  }
};

// @string_cut(s, fromByte, toByte) (INTRINSIC-STRING-018): the
// bytes [fromByte, toByte) as a new string, refused unless both offsets are
// code-point boundaries in order. It cannot split a code point, so a piece of
// well-formed text is itself well formed.
class StringCutHandler final : public CodePointIntrinsicHandler {
public:
  using CodePointIntrinsicHandler::CodePointIntrinsicHandler;

  Step execute() override {
    HandleError err{};
    std::string_view value;
    if (!getStringView(&v.memory, v.arg(0), value, err))
      trap(err.code, err.reason);
    refuseOversized(value);
    const auto outcome = utf8::cut(value, v.arg(1), v.arg(2));
    if (!outcome.ok)
      trap(TrapCode::InvalidString, outcome.reason);
    const auto piece = value.substr(static_cast<std::size_t>(v.arg(1)), static_cast<std::size_t>(outcome.value));
    if (!v.setResult(v.memory.allocString(piece)))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }
};

// INTRINSIC-STRING-020.
template<bool Upper>
class StringCaseHandler final : public CodePointIntrinsicHandler {
public:
  using CodePointIntrinsicHandler::CodePointIntrinsicHandler;

  Step execute() override {
    utf8::TextFacts facts{};
    const auto value = text(v.arg(0), facts);
    const bool ascii = facts.shape == utf8::TextShape::Ascii;
    const auto size = ascii ? value.size() : converted(value, facts, nullptr);
    if (size > std::numeric_limits<int32_t>::max())
      trap(TrapCode::InvalidString, "case conversion exceeds i32 string length");
    MemoryCharge scratch(v.memory.allocationBudget(), size + 1);
    std::string result;
    result.reserve(static_cast<std::size_t>(size));
    if (ascii)
      unicode::convert(value, Upper, true, &result);
    else
      converted(value, facts, &result);
    if (!v.setResult(v.memory.allocString(result)))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }

private:
  // Half of a pair has no other case, and stays between what is converted around it.
  static std::size_t converted(std::string_view value, const utf8::TextFacts& facts, std::string* out) {
    if (facts.shape != utf8::TextShape::WithHalves)
      return unicode::convert(value, Upper, false, out);
    std::size_t size = 0;
    while (true) {
      std::size_t half = 0;
      while (half < value.size() && utf8::sequenceLength(value, half) != 0)
        half += utf8::sequenceLength(value, half);
      size += unicode::convert(value.substr(0, half), Upper, false, out);
      if (half == value.size())
        return size;
      if (out)
        out->append(value.substr(half, 3));
      size += 3;
      value.remove_prefix(half + 3);
    }
  }
};

using StringToUpperCaseHandler = StringCaseHandler<true>;
using StringToLowerCaseHandler = StringCaseHandler<false>;

// Text by UTF-16 units (INTRINSIC-STRING-021 to INTRINSIC-STRING-024): utf16_text.h has their results. Every failure is a hard trap,
// InvalidString: an index or a range outside the string, and bytes that are no text.
class UnitIntrinsicHandler : public CodePointIntrinsicHandler {
public:
  using CodePointIntrinsicHandler::CodePointIntrinsicHandler;

protected:
  utf16::Text units(int32_t handle) {
    HandleError err{};
    utf16::Text text;
    if (!getStringUnits(&v.memory, handle, text, err))
      trap(err.code, err.reason);
    refuseOversized(text.bytes);
    if (text.facts.shape == utf8::TextShape::IllFormed)
      trap(TrapCode::InvalidString, utf16::kNotText);
    return text;
  }

  Step gives(std::string_view text) {
    if (!v.setResult(v.memory.allocString(text)))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }
};

class StringUnitLengthHandler final : public UnitIntrinsicHandler {
public:
  using UnitIntrinsicHandler::UnitIntrinsicHandler;
  Step execute() override { return answer(utf8::Outcome::success(units(v.arg(0)).units())); }
};

class StringUnitAtHandler final : public UnitIntrinsicHandler {
public:
  using UnitIntrinsicHandler::UnitIntrinsicHandler;
  Step execute() override { return answer(utf16::unitAt(units(v.arg(0)), v.arg(1))); }
};

class StringUnitSliceHandler final : public UnitIntrinsicHandler {
public:
  using UnitIntrinsicHandler::UnitIntrinsicHandler;

  Step execute() override {
    const auto text = units(v.arg(0));
    std::string piece;
    if (!utf16::slice(text, v.arg(1), v.arg(2), piece))
      trap(TrapCode::InvalidString, utf16::kReversed);
    return gives(piece);
  }
};

class StringUnitIndexOfHandler final : public UnitIntrinsicHandler {
public:
  using UnitIntrinsicHandler::UnitIntrinsicHandler;
  Step execute() override { return answer(utf16::indexOf(units(v.arg(0)), units(v.arg(1)), v.arg(2))); }
};

class StringUnitLastIndexOfHandler final : public UnitIntrinsicHandler {
public:
  using UnitIntrinsicHandler::UnitIntrinsicHandler;

  Step execute() override {
    const auto text = units(v.arg(0));
    const auto needle = units(v.arg(1));
    // Both are copied twice at most, with a pair as six bytes for four.
    MemoryCharge scratch(v.memory.allocationBudget(), (text.bytes.size() + needle.bytes.size()) * 3 + 1);
    return answer(utf16::lastIndexOf(text, needle, v.arg(2)));
  }
};

class StringUnitCompareHandler final : public UnitIntrinsicHandler {
public:
  using UnitIntrinsicHandler::UnitIntrinsicHandler;
  Step execute() override { return answer(utf8::Outcome::success(utf16::compare(units(v.arg(0)).bytes, units(v.arg(1)).bytes))); }
};

class StringWellFormedHandler final : public UnitIntrinsicHandler {
public:
  using UnitIntrinsicHandler::UnitIntrinsicHandler;

  Step execute() override {
    const auto text = units(v.arg(0));
    if (text.facts.shape == utf8::TextShape::WithHalves)
      return gives(utf16::wellFormed(text.bytes));
    if (!v.setResult(v.arg(0)))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

class StringFromUnitHandler final : public UnitIntrinsicHandler {
public:
  using UnitIntrinsicHandler::UnitIntrinsicHandler;

  Step execute() override {
    const auto unit = v.arg(0);
    if (unit < 0 || unit > 0xFFFF)
      trap(TrapCode::InvalidString, "a UTF-16 unit is a whole number from 0 to 65535");
    std::string text;
    utf16::append(text, unit);
    return gives(text);
  }
};

} // namespace caldril::vm::intrinsics
