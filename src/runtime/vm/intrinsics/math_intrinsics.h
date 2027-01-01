#pragma once

#include "intrinsic_handler.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/opcodes/wide_ops.h"
#include "runtime/vm/f64_math.h"

namespace caldril::vm::intrinsics {

// The f64 math functions compute identical results on every host (INTRINSIC-CORE-008,
// f64_math.h); every NaN they produce is stored as the one quiet NaN, and
// none of them traps.
template <double (*Function)(double)>
class F64UnaryHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    const auto x = opcodes::detail::f64FromBits(v.arg64(0));
    if (!v.setResult64(opcodes::detail::f64ToBits(Function(x))))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

template <double (*Function)(double, double)>
class F64BinaryHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    const auto x = opcodes::detail::f64FromBits(v.arg64(0));
    const auto y = opcodes::detail::f64FromBits(v.arg64(1));
    if (!v.setResult64(opcodes::detail::f64ToBits(Function(x, y))))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

namespace math = caldril::vm::f64math;

// spec: TS-TEXT-009
class RandomNextHandler : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    auto* random = v.isolate.random();
    if (!random)
      trap(TrapCode::GrantMissing,
           "random numbers need a seed, which the host gives with the run "
           "(caldril-run --seed <n>, seed in the browser's run options, SeedRandom or "
           "rill_machine_seed_random in an embedding host)");
    if (!v.setResult64(opcodes::detail::f64ToBits(random->next())))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

using F64SqrtHandler = F64UnaryHandler<math::sqrt>;
using F64FloorHandler = F64UnaryHandler<math::floor>;
using F64CeilHandler = F64UnaryHandler<math::ceil>;
using F64TruncHandler = F64UnaryHandler<math::trunc>;
using F64PowHandler = F64BinaryHandler<math::pow>;
using F64ExpHandler = F64UnaryHandler<math::exp>;
using F64LogHandler = F64UnaryHandler<math::log>;
using F64SinHandler = F64UnaryHandler<math::sin>;
using F64CosHandler = F64UnaryHandler<math::cos>;
using F64TanHandler = F64UnaryHandler<math::tan>;
using F64AsinHandler = F64UnaryHandler<math::asin>;
using F64Atan2Handler = F64BinaryHandler<math::atan2>;
using F64AcosHandler = F64UnaryHandler<math::acos>;
using F64AtanHandler = F64UnaryHandler<math::atan>;
using F64SinhHandler = F64UnaryHandler<math::sinh>;
using F64CoshHandler = F64UnaryHandler<math::cosh>;
using F64TanhHandler = F64UnaryHandler<math::tanh>;
using F64AsinhHandler = F64UnaryHandler<math::asinh>;
using F64AcoshHandler = F64UnaryHandler<math::acosh>;
using F64AtanhHandler = F64UnaryHandler<math::atanh>;
using F64Log2Handler = F64UnaryHandler<math::log2>;
using F64Log10Handler = F64UnaryHandler<math::log10>;
using F64Log1pHandler = F64UnaryHandler<math::log1p>;
using F64Expm1Handler = F64UnaryHandler<math::expm1>;
using F64CbrtHandler = F64UnaryHandler<math::cbrt>;

} // namespace caldril::vm::intrinsics
