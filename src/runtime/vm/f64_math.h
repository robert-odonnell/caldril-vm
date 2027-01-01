#pragma once

#include <cmath>

#include "ieee754/ieee754.h"

// The f64 math behind the @f64_* intrinsics (INTRINSIC-CORE-008).
//
// Host math libraries can differ in the last bit. Native and WebAssembly
// builds use the same fdlibm port (third_party/ieee754) for transcendental
// functions. Only correctly rounded sqrt and the exactly representable
// floor, ceil, trunc, round and fmod results come from the host library.
// Both builds check the same recorded f64 results.
namespace caldril::vm::f64math {

// Exact operations.
inline double sqrt(double x) { return std::sqrt(x); }
inline double floor(double x) { return std::floor(x); }
inline double ceil(double x) { return std::ceil(x); }
// Halfway cases round away from zero (C's round, not ECMAScript's Math.round).
inline double round(double x) { return std::round(x); }
inline double trunc(double x) { return std::trunc(x); }
// The truncated-quotient remainder, exact: C's fmod and ECMAScript's %.
inline double remainder(double x, double y) { return std::fmod(x, y); }

// Bundled transcendental functions.
inline double pow(double x, double y) { return caldril::ieee754::pow(x, y); }
inline double exp(double x) { return caldril::ieee754::exp(x); }
inline double expm1(double x) { return caldril::ieee754::expm1(x); }
inline double log(double x) { return caldril::ieee754::log(x); }
inline double log2(double x) { return caldril::ieee754::log2(x); }
inline double log10(double x) { return caldril::ieee754::log10(x); }
inline double log1p(double x) { return caldril::ieee754::log1p(x); }
inline double cbrt(double x) { return caldril::ieee754::cbrt(x); }
inline double sin(double x) { return caldril::ieee754::sin(x); }
inline double cos(double x) { return caldril::ieee754::cos(x); }
inline double tan(double x) { return caldril::ieee754::tan(x); }
inline double asin(double x) { return caldril::ieee754::asin(x); }
inline double acos(double x) { return caldril::ieee754::acos(x); }
inline double atan(double x) { return caldril::ieee754::atan(x); }
inline double atan2(double y, double x) { return caldril::ieee754::atan2(y, x); }
inline double sinh(double x) { return caldril::ieee754::sinh(x); }
inline double cosh(double x) { return caldril::ieee754::cosh(x); }
inline double tanh(double x) { return caldril::ieee754::tanh(x); }
inline double asinh(double x) { return caldril::ieee754::asinh(x); }
inline double acosh(double x) { return caldril::ieee754::acosh(x); }
inline double atanh(double x) { return caldril::ieee754::atanh(x); }

} // namespace caldril::vm::f64math
