// VM Trap Formatting
//
// This file implements trap formatting, stack trace collection,
// and error message utilities for the Caldril VM execution engine.

#include "runtime/vm/vm_traps.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/utf8_text.h"
#include "runtime/vm/load_details.h"
#include "runtime/vm/work_meter.h"

#include <algorithm>
#include <iomanip>
#include <cstdio>
#include <sstream>
#include <string>

namespace caldril::vm {

// Format a program counter as a 4-digit hex string for error messages
std::string hexPc(uint32_t pc) {
  std::ostringstream out;
  out << std::hex << std::nouppercase << std::setw(4) << std::setfill('0') << pc;
  return out.str();
}

// Convert a trap code enum to its string representation
const char* trapCodeName(TrapCode code) {
  switch (code) {
    case TrapCode::None: return "None";
    case TrapCode::InvalidEntry: return "InvalidEntry";
    case TrapCode::FellOffEnd: return "FellOffEnd";
    case TrapCode::TruncatedInstruction: return "TruncatedInstruction";
    case TrapCode::InvalidOpcode: return "InvalidOpcode";
    case TrapCode::InvalidReg: return "InvalidReg";
    case TrapCode::InvalidLocal: return "InvalidLocal";
    case TrapCode::InvalidString: return "InvalidString";
    case TrapCode::InvalidArray: return "InvalidArray";
    case TrapCode::NullDeref: return "NullDeref";
    case TrapCode::InvalidHandle: return "InvalidHandle";
    case TrapCode::TypeMismatch: return "TypeMismatch";
    case TrapCode::BadFieldIndex: return "BadFieldIndex";
    case TrapCode::InvalidFunction: return "InvalidFunction";
    case TrapCode::InvalidCallArgs: return "InvalidCallArgs";
    case TrapCode::DivByZero: return "DivByZero";
    case TrapCode::BadBranch: return "BadBranch";
    case TrapCode::AssertFail: return "AssertFail";
    case TrapCode::InvalidIntrinsic: return "InvalidIntrinsic";
    case TrapCode::CrossStoreRef: return "CrossStoreRef";
    case TrapCode::IntegerOverflow: return "IntegerOverflow";
    case TrapCode::InvalidTransfer: return "InvalidTransfer";
    case TrapCode::InvalidCapability: return "InvalidCapability";
    case TrapCode::CapabilityWidening: return "CapabilityWidening";
    case TrapCode::GrantMissing: return "GrantMissing";
    case TrapCode::BudgetExhausted: return "BudgetExhausted";
    case TrapCode::PeerTerminated: return "PeerTerminated";
    case TrapCode::ServiceFailed: return "ServiceFailed";
    case TrapCode::ServiceContractMismatch: return "ServiceContractMismatch";
    case TrapCode::NativeFailed: return "NativeFailed";
    case TrapCode::InvalidStore: return "InvalidStore";
    case TrapCode::ProgramCode: return "ProgramCode";
    case TrapCode::FloatingPointEnvironment: return "FloatingPointEnvironment";
    case TrapCode::ProviderNotFound: return "ProviderNotFound";
  }
  return "Unknown";
}

// Format a source span as "file:line:col" for error messages
std::string formatSpan(const SourceManager& sources, const SourceSpan& span) {
  std::ostringstream out;
  if (!span.source || span.source.raw() > sources.sources.size()) {
    out << "<unknown>";
    return out.str();
  }
  sources.view(span.source);
  const auto& code = sources.sources[span.source];
  std::string_view name = "<source>";
  if (sources.strings && code.pathOrName)
    name = sources.strings->view(code.pathOrName);
  if (!code.lineStarts.empty()) {
    const auto it = std::upper_bound(code.lineStarts.begin(), code.lineStarts.end(), span.start);
    const auto index = static_cast<uint32_t>(
        it == code.lineStarts.begin() ? 0
                                      : static_cast<uint32_t>(it - code.lineStarts.begin() - 1));
    const auto line = index + 1;
    const auto col = span.start - code.lineStarts[index] + 1;
    out << name << ":" << line << ":" << col;
    return out.str();
  }
  out << name << ":" << span.start << ".." << span.end;
  return out.str();
}

// Extract the trap message without the "vm.trap: " prefix and "at pc=" suffix
static std::string_view trapMessageView(std::string_view msg) {
  constexpr std::string_view kPrefix = "vm.trap: ";
  if (msg.rfind(kPrefix, 0) == 0)
    msg.remove_prefix(kPrefix.size());
  const auto atPos = msg.rfind(" at pc=");
  if (atPos != std::string_view::npos)
    msg = msg.substr(0, atPos);
  return msg;
}

std::string extractTrapMessage(std::string_view msg) {
  return std::string(trapMessageView(msg));
}

std::string fixedTrapMessage(std::string_view trapMsg) {
  return fixedTrapText(trapMessageView(trapMsg), kTrapMessageLimit);
}

std::string exitTrapName(const VmExecResult& result) {
  if (!result.trapped)
    return {};
  return result.codeName.empty() ? std::string(trapCodeName(result.code)) :
      fixedTrapText(result.codeName, kTrapNameLimit);
}

std::string exitTrapMessage(const VmExecResult& result) {
  if (!result.allocationFailure.empty())
    return std::string(result.allocationFailure);
  return result.trapped ? fixedTrapMessage(result.trapMsg) : std::string{};
}

namespace {

// One frame as a report writes it: its function, its pc and its source span.
void writeFrame(std::ostringstream& out, const LoadedProgram& program,
                const VmStackFrame& frame, const SourceManager* sources) {
  const ModuleImage* module = nullptr;
  if (frame.moduleIndex < program.modules.size())
    module = program.modules[frame.moduleIndex].image;
  std::string name;
  if (!frame.funcName.empty()) {
    name = frame.funcName;
  } else if (module && frame.funcId < module->functions.size()) {
    name = module->functions[frame.funcId].name;
  }
  out << (name.empty() ? "<anon>" : fixedTrapText(name, kTrapNameLimit));
  out << " pc=0x" << hexPc(frame.pc);
  const bool hasSpan = frame.span.end > frame.span.start;
  const bool spanOk = frame.span.source &&
                      (!sources || frame.span.source.raw() <= sources->sources.size());
  if (sources && hasSpan && spanOk) {
    out << " " << formatSpan(*sources, frame.span);
  } else if (hasSpan && frame.span.source) {
    out << " " << "source#" << frame.span.source.raw() << ":"
        << frame.span.start << ".." << frame.span.end;
  } else {
    out << " <unknown>";
  }
}

std::string_view trapSource(const ModuleImage* image, const SourceSpan& span) {
  if (!image || !span.source || span.source.raw() > image->stringPool.size() ||
      span.end <= span.start)
    return {};
  return image->stringPool[span.source.raw() - 1];
}

void appendLocation(std::string& out, std::string_view file, const SourceSpan& span) {
  if (file.empty()) {
    out += "null";
    return;
  }
  out += "{\"file\":";
  appendJsonString(out, file);
  out += ",\"start\":" + std::to_string(span.start) +
         ",\"end\":" + std::to_string(span.end) + "}";
}

// VM-DIAG-008(3), CONTRACT-HOST-015(3): reserve the largest record prefix
// in either form, so the size limit selects the same fields and frames.
constexpr std::string_view largestRecordPrefix =
    R"({"type":"trap","isolate":4294967295,"parent":4294967295,)";

std::string nullableId(std::optional<uint32_t> id) {
  return id ? std::to_string(*id) : "null";
}

// VM-DIAG-007(4), CONTRACT-HOST-004(7)
std::string trapDetailsJson(const LoadedProgram* program, const VmExecResult& result,
                            uint32_t isolate, uint32_t parent) {
  if (!result.trapped)
    return {};
  std::string tail = "],\"name\":";
  appendJsonString(tail, exitTrapName(result));
  tail += ",\"code\":" + std::to_string(static_cast<uint32_t>(result.code));
  tail += ",\"message\":";
  appendJsonString(tail, exitTrapMessage(result));
  tail += ",\"joined\":" + nullableId(result.joined) + ",\"truncated\":";
  constexpr std::string_view complete = "false}";
  const auto tailBytes = tail.size() + complete.size();
  std::string out = "{";
  if (isolate != 0) {
    out += "\"type\":\"trap\",\"isolate\":" + std::to_string(isolate);
    out += ",\"parent\":" + nullableId(parent ? std::optional{parent} : std::nullopt) + ',';
  }
  const auto bound = kTrapDetailsBytes - (largestRecordPrefix.size() - out.size());
  out += "\"frames\":[";
  const auto finish = [&](bool truncated) {
    out += tail;
    out += truncated ? "true}" : complete;
    return std::move(out);
  };
  auto append = [&](VmTrapFrame frame, const SourceSpan* span, std::string_view name) {
    const auto* image = program && frame.moduleIndex < program->modules.size()
        ? program->modules[frame.moduleIndex].image : nullptr;
    const auto* function = image && frame.funcId < image->functions.size()
        ? &image->functions[frame.funcId] : nullptr;
    const auto module = image ? image->functionModule(frame.funcId) : std::string_view{};
    if (name.empty() && function)
      name = function->name;
    if (!span && function)
      span = lookupSpan(*function, frame.pc);
    const auto* continuation = function && frame.resumePc
        ? lookupSpan(*function, *frame.resumePc) : nullptr;
    const auto file = span ? trapSource(image, *span) : std::string_view{};
    const auto resumeFile = continuation ? trapSource(image, *continuation) : std::string_view{};
    if (module.size() + name.size() + file.size() + resumeFile.size() > kTrapDetailsBytes)
      return false;
    std::string row = "{\"module\":";
    appendJsonString(row, module);
    row += ",\"function\":";
    appendJsonString(row, name.empty() ? "<anon>" : name);
    row += ",\"pc\":" + std::to_string(frame.pc) + ",\"source\":";
    appendLocation(row, file, span ? *span : SourceSpan{});
    row += ",\"resume\":";
    if (frame.resumePc) {
      row += "{\"pc\":" + std::to_string(*frame.resumePc) + ",\"source\":";
      appendLocation(row, resumeFile, continuation ? *continuation : SourceSpan{});
      row += '}';
    } else {
      row += "null";
    }
    row += '}';
    if (out.size() + row.size() + 1 + tailBytes > bound)
      return false;
    if (out.back() != '[')
      out += ',';
    out += row;
    return true;
  };
  if (result.asyncStack) {
    for (const auto& frame : result.asyncStack->frames)
      if (!append(frame, nullptr, {}))
        return finish(true);
    if (result.asyncStack->truncated)
      return finish(true);
  } else {
    const auto count = std::min(result.stack.size(), kTrapReportFrames);
    for (std::size_t i = 0; i < count; ++i) {
      const auto& frame = result.stack[i];
      if (!append({frame.moduleIndex, frame.funcId, frame.pc, {}}, &frame.span, frame.funcName))
        return finish(true);
    }
    if (result.stack.size() > count)
      return finish(true);
  }
  return finish(false);
}

} // namespace

std::string trapDetailsJson(const LoadedProgram& program, const VmExecResult& result) {
  return trapDetailsJson(&program, result, 0, 0);
}

// CONTRACT-HOST-015(7): neither formatting nor the writer may turn the trap
// into a different failure. A stack buffer keeps the cause link under OOM.
void TrapStream::report(const LoadedProgram* program, const VmExecResult& result,
                        uint32_t isolate, uint32_t parent) const noexcept {
  if (!write || !result.trapped)
    return;

  metering::Meter::Scope hostWork(nullptr);
  std::string json;
  try {
    json = trapDetailsJson(program, result, isolate, parent);
  } catch (...) {
    // The normal record could not be formed.
  }

  char fallback[256];
  const char* bytes = json.c_str();
  size_t len = json.size();
  if (json.empty()) {
    char parentText[11] = "null";
    char joinedText[11] = "null";
    if (parent)
      std::snprintf(parentText, sizeof(parentText), "%u", parent);
    if (result.joined)
      std::snprintf(joinedText, sizeof(joinedText), "%u", *result.joined);
    const auto size = std::snprintf(fallback, sizeof(fallback),
        R"({"type":"trap","isolate":%u,"parent":%s,"frames":[],"name":"","code":%u,"message":"","joined":%s,"truncated":true})",
        isolate, parentText, static_cast<uint32_t>(result.code), joinedText);
    if (size < 0 || static_cast<size_t>(size) >= sizeof(fallback))
      return;
    bytes = fallback;
    len = static_cast<size_t>(size);
  }
  try {
    write(userdata, bytes, len);
  } catch (...) {
    // Do not call the writer a second time.
  }
}

// Format a trap result with stack trace for display. A task fault's notes
// follow the last stack line (VM-FIBER-011). The text is fixed in form and
// bounded (CONTRACT-HOST-004(6)): the program's own text is written by
// fixedTrapText, and a deep stack or many faults are listed in part, with a
// line counting what was left out.
// spec: VM-MACH-009(2)
std::string formatTrap(const LoadedProgram& program, const VmExecResult& result,
                       const SourceManager* sources) {
  std::ostringstream out;
  const auto name = result.codeName.empty()
      ? std::string(trapCodeName(result.code))
      : fixedTrapText(result.codeName, kTrapNameLimit);
  out << "trap " << name << ": ";
  if (result.allocationFailure.empty())
    out << fixedTrapMessage(result.trapMsg);
  else
    out << result.allocationFailure;
  out << "\n";
  out << "stack:\n";
  const auto frames = result.stack.size();
  const auto outer = kTrapReportFrames - kTrapReportInnerFrames;
  for (std::size_t index = 0; index < frames; ++index) {
    if (frames > kTrapReportFrames && index == kTrapReportInnerFrames) {
      out << "  ... " << (frames - kTrapReportFrames) << " frames omitted\n";
      index = frames - outer - 1;
      continue;
    }
    out << "  at ";
    writeFrame(out, program, result.stack[index], sources);
    out << "\n";
  }
  const auto notes = result.notes.size();
  for (std::size_t index = 0; index < notes && index < kTrapReportNotes; ++index) {
    const auto& note = result.notes[index];
    out << note.text;
    if (note.at) {
      out << " at ";
      writeFrame(out, program, *note.at, sources);
    }
    out << "\n";
  }
  if (notes > kTrapReportNotes)
    out << "... " << (notes - kTrapReportNotes) << " notes omitted\n";
  return out.str();
}

} // namespace caldril::vm
