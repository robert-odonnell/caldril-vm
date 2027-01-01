#pragma once

#include "intrinsic_handler.h"
#include "parse_float.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/opcodes/wide_ops.h"
#include "runtime/vm/memory/handles.h"
#include <charconv>
#include <limits>
#include <system_error>

namespace caldril::vm::intrinsics {

// spec: OPCODE-006(2) — a float parse is a whole-string text walk.
// The returned prefix can be shorter than the scan (e.g. an unclosed nan payload).
template <typename T>
std::from_chars_result parseWholeFloat(std::string_view text, T& value) {
  const auto units = metering::blocks(text.size());
  PreparationWork::debit(units);
  metering::work(units);
  return parseFloat(text.data(), text.data() + text.size(), value);
}

// @string_parse_f64_or_nan(s), the method String.parse_f64_or_nan()
// (INTRINSIC-STRING-019): the whole string read as one number. Where that
// fails, for text that is not a number and for a number outside the f64
// range alike, the result is the one quiet NaN, which is also what the text
// "nan" gives. It allocates nothing and takes no type witness.
class StringParseF64OrNanHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    HandleError err{};
    std::string_view text;
    if (!getStringView(&v.memory, v.arg(0), text, err))
      trap(err.code, err.reason);

    double value{};
    const auto end = text.data() + text.size();
    const auto parsed = parseWholeFloat(text, value);
    if (parsed.ec != std::errc() || parsed.ptr != end)
      value = std::numeric_limits<double>::quiet_NaN();
    // f64ToBits stores every NaN as the one quiet NaN.
    if (!v.setResult64(opcodes::detail::f64ToBits(value)))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

} // namespace caldril::vm::intrinsics
