// VM Traps and Error Reporting
//
// This file provides utility functions for formatting trap information
// and creating execution results with stack traces. These functions are
// used by the interpreter when errors occur during execution.

#pragma once

#include <cstdint>
#include <cstddef>
#include <string>
#include <string_view>
#include <optional>
#include <utility>

#include "common/base/trap_code.h"
#include "runtime/vm/trap_text.h"
#include "common/source/source_manager.h"

namespace caldril::vm {

struct LoadedProgram;
struct VmExecResult;

// TrapException: Used for control flow when a trap occurs
struct TrapException {
  uint32_t pc;
  TrapCode code;
  std::string reason;
  // A program code's display name when code is ProgramCode: a joined
  // isolate's fault (VM-ISO-006(3)).
  std::string codeName;
  std::optional<uint32_t> joined; // CONTRACT-HOST-015(4)

  TrapException(uint32_t p, TrapCode c, std::string r)
    : pc(p), code(c), reason(std::move(r)) {}
  TrapException(uint32_t p, TrapCode c, std::string r, std::string name,
                std::optional<uint32_t> joinedIsolate = {})
    : pc(p), code(c), reason(std::move(r)), codeName(std::move(name)), joined(joinedIsolate) {}
};

// Format a program counter as a 4-digit hex string for error messages
// Example: pc=42 returns "002a"
std::string hexPc(uint32_t pc);

// Convert a trap code enum to its string representation
// Example: TrapCode::NullDeref returns "NullDeref"
const char* trapCodeName(TrapCode code);

// Format a source span as "file:line:col" for error messages
// Uses the source manager to resolve the span to file, line, and column
std::string formatSpan(const SourceManager& sources, const SourceSpan& span);

// Extract the trap message without the "vm.trap: " prefix and "at pc=" suffix
// Useful for displaying clean error messages to users
std::string extractTrapMessage(std::string_view msg);

inline constexpr std::size_t kTrapMessageLimit = 4096;
// A report lists at most this many frames: the innermost
// kTrapReportInnerFrames and the outermost ones, with one line between them
// counting the frames left out.
inline constexpr std::size_t kTrapReportFrames = 64;
inline constexpr std::size_t kTrapReportInnerFrames = 48;
// And at most this many task-fault notes (VM-FIBER-011), likewise.
inline constexpr std::size_t kTrapReportNotes = 16;

// The message rill_exit_message reports: extractTrapMessage, then fixed.
std::string fixedTrapMessage(std::string_view trapMsg);

std::string exitTrapName(const VmExecResult&);
std::string exitTrapMessage(const VmExecResult&);

inline constexpr std::size_t kTrapDetailsBytes = 16384;
std::string trapDetailsJson(const LoadedProgram& program, const VmExecResult& result);

} // namespace caldril::vm
