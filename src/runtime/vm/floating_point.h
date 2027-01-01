#pragma once

#include <cfenv>

#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <cstdint>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#endif

#if !defined(__wasm__)
#include <utility>
#endif

namespace caldril::vm {

#if !defined(__wasm__)
namespace floating_point {

#if defined(__x86_64__) || defined(_M_X64)
class State {
public:
  static State read() noexcept { return {_mm_getcsr(), readX87()}; }

  bool isCanonical() const noexcept {
    // The low MXCSR bits are accrued exception flags, not controls.
    return (mxcsr_ & 0xffc0u) == 0x1f80u && (x87_ & 0x0c3fu) == 0x003fu;
  }

  // spec: VM-EXEC-019(5)
  static void setCanonical() noexcept {
    // Nearest-even, gradual underflow, all exceptions masked.
    State{0x1f80, 0x037f}.restore();
  }

  void restore() const noexcept {
    writeX87(x87_);
    _mm_setcsr(mxcsr_);
  }

private:
  unsigned int mxcsr_;
  unsigned short x87_;

  State(unsigned int mxcsr, unsigned short x87) noexcept : mxcsr_(mxcsr), x87_(x87) {}

  static unsigned short readX87() noexcept {
#if defined(_MSC_VER)
    // The x64 CRT's control-word functions only access MXCSR.
    alignas(16) unsigned short image[256];
    _fxsave64(image);
    return image[0];
#else
    unsigned short control;
    asm volatile("fnstcw %0" : "=m"(control) : : "memory");
    return control;
#endif
  }

#if defined(_MSC_VER)
  // Keep the save and restore in one call with no live compiler FP values.
  __declspec(noinline)
#endif
  static void writeX87(unsigned short control) noexcept {
#if defined(_MSC_VER)
    alignas(16) unsigned short image[256];
    _fxsave64(image);
    if (image[0] != control) {
      image[0] = control;
      _fxrstor64(image);
    }
#else
    asm volatile("fldcw %0" : : "m"(control) : "memory");
#endif
  }
};
#elif defined(__aarch64__) || defined(_M_ARM64)
class State {
public:
  static State read() noexcept {
#if defined(_MSC_VER)
    return State{static_cast<std::uint64_t>(_ReadStatusReg(fpcrRegister))};
#else
    std::uint64_t control;
    asm volatile("mrs %0, fpcr" : "=r"(control) : : "memory");
    return State{control};
#endif
  }

  static void setCanonical() noexcept {
    // Nearest-even, gradual underflow, all exceptions masked, standard NaNs.
    State{0}.restore();
  }

  bool isCanonical() const noexcept { return control_ == 0; }

  void restore() const noexcept {
#if defined(_MSC_VER)
    _WriteStatusReg(fpcrRegister, static_cast<__int64>(control_));
#else
    asm volatile("msr fpcr, %0" : : "r"(control_) : "memory");
#endif
  }

private:
#if defined(_MSC_VER)
  static constexpr int fpcrRegister = 0x5a20; // S3_3_C4_C4_0
#endif
  std::uint64_t control_;

  explicit State(std::uint64_t control) noexcept : control_(control) {}
};
#else
class State {
public:
  static State read() noexcept {
    State state{};
    std::fegetenv(&state.env_);
    return state;
  }

  bool isCanonical() const noexcept { return std::fegetround() == FE_TONEAREST; }
  static void setCanonical() noexcept { std::fesetenv(FE_DFL_ENV); }
  void restore() const noexcept { std::fesetenv(&env_); }

private:
  std::fenv_t env_;
};
#endif

} // namespace floating_point
#endif

inline bool hasCanonicalFloatingPointEnvironment() noexcept {
#if defined(__wasm__)
  return true;
#else
  return std::fegetround() == FE_TONEAREST && floating_point::State::read().isCanonical();
#endif
}

inline void restoreCanonicalFloatingPointEnvironment() noexcept {
#if !defined(__wasm__)
  std::fesetenv(FE_DFL_ENV);
  floating_point::State::setCanonical();
#endif
}

inline constexpr char kFloatingPointEntryError[] =
    "FloatingPointEnvironment: the execution context has non-default floating-point controls";

// spec: VM-EXEC-018(1), VM-EXEC-018(2)
// Each fiber drive runs with canonical FP controls. A host callback suspends
// this scope, so a reentrant drive saves the callback's current controls.
class HostRounding;
class InterpreterRounding {
public:
  InterpreterRounding() noexcept {
#if !defined(__wasm__)
    floating_point::State::setCanonical();
#endif
  }

  ~InterpreterRounding() {
#if !defined(__wasm__)
    active_ = previous_;
    hostState_.restore();
#endif
  }

  InterpreterRounding(const InterpreterRounding&) = delete;
  InterpreterRounding& operator=(const InterpreterRounding&) = delete;

private:
#if !defined(__wasm__)
  friend class HostRounding;
  static inline thread_local const InterpreterRounding* active_ = nullptr;
  floating_point::State hostState_ = floating_point::State::read();
  const InterpreterRounding* previous_ = std::exchange(active_, this);
#endif
};

class HostRounding {
public:
  HostRounding() noexcept {
#if !defined(__wasm__)
    if (interpreter_)
      interpreter_->hostState_.restore();
#endif
  }

  ~HostRounding() {
#if !defined(__wasm__)
    resumeState_.restore();
    InterpreterRounding::active_ = interpreter_;
#endif
  }

  HostRounding(const HostRounding&) = delete;
  HostRounding& operator=(const HostRounding&) = delete;

private:
#if !defined(__wasm__)
  const InterpreterRounding* interpreter_ = std::exchange(InterpreterRounding::active_, nullptr);
  // Bind and teardown callbacks can also run outside a fiber drive.
  floating_point::State resumeState_ = floating_point::State::read();
#endif
};

} // namespace caldril::vm
