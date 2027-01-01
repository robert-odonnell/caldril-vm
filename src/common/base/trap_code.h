#pragma once

#include <cstdint>

namespace caldril::vm {

enum class TrapCode : uint8_t {
  None = 0,
  InvalidEntry,
  FellOffEnd,
  TruncatedInstruction,
  InvalidOpcode,
  InvalidReg,
  InvalidLocal,
  InvalidString,
  InvalidArray,
  NullDeref,
  InvalidHandle,
  TypeMismatch,
  BadFieldIndex,
  InvalidFunction,
  InvalidCallArgs,
  DivByZero,
  BadBranch,
  AssertFail,
  InvalidIntrinsic,
  CrossStoreRef,  // No longer raised: an isolate has one store
  IntegerOverflow,
  InvalidTransfer,
  InvalidCapability,   // Capability value is stale or not in this isolate's table
  CapabilityWidening,  // Attenuation or delegation asked for wider authority
  GrantMissing,        // The isolate holds no grant for the requested authority
  BudgetExhausted,     // A spawn, queue, or allocation budget is exhausted
  PeerTerminated,      // A world-service peer vanished with a request in flight
  ServiceFailed,       // A world-service request failed where Std cannot report it
  ServiceContractMismatch,  // A client bound a service registered under a different contract
  NativeFailed,        // A host native reported a failure
  InvalidStore,        // No longer raised: an isolate has one store
  // A program-defined error code (VM-TRAP-014). It never
  // appears in bytecode: it names a module's code wherever only a catalogue
  // code fits (an exit's code, a catch's r1, the Host ABI's trap_code), and
  // the code's display name always accompanies it.
  ProgramCode,
  FloatingPointEnvironment,
  ProviderNotFound,
};

// Highest catalogue code a program may throw or catch; catch selectors, THROW
// operands and @trap_raise bound on it. The higher codes are runtime-only.
inline constexpr TrapCode kLastTrapCode = TrapCode::InvalidStore;

// RMOD code operands (VM-TRAP-016(1)): 1..30 name a
// catalogue code, and kFirstProgramCodeOperand + i names entry i of the
// module's ERROR_CODES. Everything else is refused at load.
inline constexpr uint16_t kFirstProgramCodeOperand = 0x8000;
inline constexpr uint32_t kMaxErrorCodeEntries = 0x8000;

// Runtime codes (VmException::code): catalogue codes keep their ordinals, and
// program codes take ids from kFirstProgramRuntimeCode upward, in canonical
// identity order (VM-LOAD-017).
inline constexpr uint32_t kFirstProgramRuntimeCode = 0x100;

inline constexpr bool isProgramRuntimeCode(uint32_t code) {
  return code >= kFirstProgramRuntimeCode;
}

// A catalogue code as a runtime code.
inline constexpr uint32_t runtimeCodeOf(TrapCode code) {
  return static_cast<uint32_t>(code);
}

// The catalogue code a runtime code reports as: itself, or ProgramCode.
inline constexpr TrapCode catalogueCodeOf(uint32_t code) {
  return isProgramRuntimeCode(code) ? TrapCode::ProgramCode
                                    : static_cast<TrapCode>(code);
}

} // namespace caldril::vm
