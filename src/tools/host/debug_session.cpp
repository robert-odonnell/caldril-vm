#include "tools/host/debug_session.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <thread>
#include <functional>
#include <set>

#ifdef _WIN32
#include <windows.h>
#elif !defined(__EMSCRIPTEN__)
#include <dlfcn.h>
#endif

#include "runtime/vm/memory/handles.h"
#include "tools/host/abi_text.h"
#include "tools/host/typescript_values.h"

namespace caldril::host {

namespace {

// A step that never leaves its source line gives up rather than running for
// ever inside one statement.
constexpr int64_t kStepInstructionLimit = 2'000'000;

std::string hex(uint32_t value, int width = 4) {
  std::ostringstream text;
  text << "0x" << std::hex << std::setw(width) << std::setfill('0') << value;
  return text.str();
}

// Paths compare by their tail, so `numbers.caldril:12` names a document the
// program recorded by its absolute path. Windows paths compare case-blind and
// treat both separators alike.
char normalized(char value) {
  if (value == '\\')
    return '/';
  return static_cast<char>(std::tolower(static_cast<unsigned char>(value)));
}

bool isTypeScriptPath(std::string_view path) {
  for (const std::string_view extension : {".ts", ".tsx", ".mts", ".cts"})
    if (path.ends_with(extension))
      return true;
  return false;
}

bool pathEndsWith(std::string_view path, std::string_view tail) {
  if (tail.empty() || tail.size() > path.size())
    return false;
  const auto offset = path.size() - tail.size();
  for (std::size_t index = 0; index < tail.size(); ++index) {
    if (normalized(path[offset + index]) != normalized(tail[index]))
      return false;
  }
  // Either the whole path, or a path whose next character up is a separator:
  // `bers.caldril` does not name `numbers.caldril`.
  return offset == 0 || normalized(path[offset - 1]) == '/';
}

// The RMOD value kinds a slot can hold, in the order CONTRACT-RMOD numbers
// them (vm::VmValueType).
enum class SlotType : uint32_t {
  I32 = 0,
  Bool,
  String,
  Array,
  Handle,
  Object,
  Addr,
  TypeId,
  Token,
  Cap,
  U8,
  F32,
  I64,
  F64,
};

// How much of a string a rendered value shows before it says how much more
// there is.
constexpr uint32_t kStringPreview = 160;
// How much of a value's contents a collapsed line shows: enough to recognize
// it by, not enough to push what follows off the line.
constexpr std::size_t kPreviewParts = 4;
constexpr std::size_t kPreviewWidth = 72;

// A string as it reads in source: quoted, with the characters that would not
// survive a line of output written as escapes.
std::string quoted(std::string_view text, bool truncated) {
  std::string result;
  result.reserve(text.size() + 2);
  result.push_back('"');
  for (const auto byte : text) {
    switch (byte) {
      case '"': result += "\\\""; break;
      case '\\': result += "\\\\"; break;
      case '\n': result += "\\n"; break;
      case '\r': result += "\\r"; break;
      case '\t': result += "\\t"; break;
      default:
        if (static_cast<unsigned char>(byte) < 0x20) {
          // A control byte, as two hex digits; the program's own UTF-8 passes
          // through untouched.
          static const char* digits = "0123456789abcdef";
          result += "\\x";
          result.push_back(digits[(static_cast<unsigned char>(byte) >> 4) & 0xF]);
          result.push_back(digits[static_cast<unsigned char>(byte) & 0xF]);
        } else {
          result.push_back(byte);
        }
    }
  }
  if (truncated)
    result += "…";
  result.push_back('"');
  return result;
}

// Both slot structs carry the same reading of a value; only the 1.2 one also
// names the type it was declared with, which is read separately.
struct SlotView {
  uint32_t value_type = 0;
  uint32_t has_type = 0;
  int64_t bits = 0;
};

SlotView viewOf(const rill_debug_value_slot& slot) {
  return SlotView{slot.value_type, slot.has_type, slot.bits};
}

std::string slotText(const SlotView& slot) {
  if (!slot.has_type) {
    std::ostringstream text;
    text << slot.bits << " (" << hex(static_cast<uint32_t>(slot.bits), 8) << ")";
    return text.str();
  }
  const auto low = static_cast<int32_t>(slot.bits);
  std::ostringstream text;
  switch (static_cast<SlotType>(slot.value_type)) {
    case SlotType::I32:
      text << low;
      break;
    case SlotType::Bool:
      text << (low != 0 ? "true" : "false");
      break;
    case SlotType::U8:
      text << static_cast<uint32_t>(static_cast<uint8_t>(low));
      break;
    case SlotType::I64:
      text << slot.bits;
      break;
    case SlotType::F32: {
      float value = 0.0f;
      const auto bits = static_cast<uint32_t>(low);
      std::memcpy(&value, &bits, sizeof(value));
      text << value;
      break;
    }
    case SlotType::F64: {
      double value = 0.0;
      const auto bits = static_cast<uint64_t>(slot.bits);
      std::memcpy(&value, &bits, sizeof(value));
      text << value;
      break;
    }
    case SlotType::String:
      text << "<string #" << low << ">";
      break;
    case SlotType::Array:
      text << "<array #" << low << ">";
      break;
    case SlotType::Object:
      text << "<object #" << low << ">";
      break;
    case SlotType::Handle:
      text << "<handle #" << low << ">";
      break;
    case SlotType::Addr:
      text << "<address " << hex(static_cast<uint32_t>(low), 8) << ">";
      break;
    case SlotType::TypeId:
      text << "<type #" << low << ">";
      break;
    case SlotType::Token:
      text << "<token #" << low << ">";
      break;
    case SlotType::Cap:
      text << "<capability #" << low << ">";
      break;
    default:
      text << low;
      break;
  }
  return text.str();
}

std::string slotTypeName(const SlotView& slot) {
  if (!slot.has_type)
    return "?";
  switch (static_cast<SlotType>(slot.value_type)) {
    case SlotType::I32: return "i32";
    case SlotType::Bool: return "bool";
    case SlotType::String: return "string";
    case SlotType::Array: return "array";
    case SlotType::Handle: return "handle";
    case SlotType::Object: return "object";
    case SlotType::Addr: return "addr";
    case SlotType::TypeId: return "type";
    case SlotType::Token: return "token";
    case SlotType::Cap: return "cap";
    case SlotType::U8: return "u8";
    case SlotType::F32: return "f32";
    case SlotType::I64: return "i64";
    case SlotType::F64: return "f64";
  }
  return "?";
}

// Whether a part reads under its name on its value's one line: an element, and a
// set's or a map's entry that says its own key, reads by itself.
bool isNamed(const DebugVariable& value, const DebugVariable& part) {
  return !value.indexed && !part.name.starts_with('[');
}

}  // namespace

std::optional<uint32_t> parseNumber(std::string_view text) {
  uint32_t value = 0;
  const auto* end = text.data() + text.size();
  const auto [stop, status] = std::from_chars(text.data(), end, value);
  if (status != std::errc{} || stop != end)
    return std::nullopt;
  return value;
}

std::string fileNameOf(const std::string& path) {
  const auto cut = path.find_last_of("/\\");
  return cut == std::string::npos ? path : path.substr(cut + 1);
}

DebugSession::DebugSession(rill_machine* machine, DebuggerOptions options)
    : machine(machine), options(std::move(options)) {
  for (const auto& directory : this->options.sourcePaths)
    sourceDocuments.addSearchPath(directory);
}

std::string DebugSession::moduleName(uint32_t module) const {
  auto name = readText([&](char* buf, size_t cap, size_t* len) {
    return rill_module_name(machine, module, buf, cap, len);
  });
  return name.empty() ? "<module>" : name;
}

// spec: CONTRACT-HOST-006(5)
// Older major-5 hosts load only images without linked origins.
std::string DebugSession::functionModule(uint32_t module, uint32_t function) const {
  using Query = decltype(&rill_function_module_name);
  static const auto query = []() -> Query {
    if (!rill_has_feature("function-origin"))
      return nullptr;
#ifdef _WIN32
    const auto library = GetModuleHandleW(L"caldril_host.dll");
    return library ? reinterpret_cast<Query>(GetProcAddress(library, "rill_function_module_name")) : nullptr;
#elif defined(__EMSCRIPTEN__)
    return &rill_function_module_name;
#else
    return reinterpret_cast<Query>(dlsym(RTLD_DEFAULT, "rill_function_module_name"));
#endif
  }();
  if (!query)
    return moduleName(module);
  auto name = readText([&](char* buf, size_t cap, size_t* len) {
    return query(machine, module, function, buf, cap, len);
  });
  return name.empty() ? moduleName(module) : name;
}

std::string DebugSession::functionName(uint32_t module, uint32_t function) const {
  auto name = readText([&](char* buf, size_t cap, size_t* len) {
    return rill_function_name(machine, module, function, buf, cap, len);
  });
  return name.empty() ? "<anon>" : name;
}

std::string DebugSession::sourcePath(uint32_t module, uint32_t sourceId) const {
  if (sourceId == 0)
    return {};
  return readText([&](char* buf, size_t cap, size_t* len) {
    return rill_module_source_path(machine, module, sourceId, buf, cap, len);
  });
}

const char* DebugSession::absentText(int32_t handle) const {
  if (handle == vm::kNullHandle)
    return "null";
  return isTypeScript ? "undefined" : "null";
}

size_t DebugSession::moduleCount() const {
  size_t count = 0;
  if (rill_module_count(machine, &count) != RILL_OK)
    return 0;
  return count;
}

bool DebugSession::moduleHasNames(uint32_t module) const { return names.hasModule(module); }

// A function's record. One the loader stamped from a generic body has none of
// its own: it is found by its name and the source its code starts at, which
// every stamp of one body shares.
// spec: CMP-DRIVER-005(7)
const FunctionNames* DebugSession::recordOf(uint32_t module, uint32_t function) const {
  const auto [known, isNew] = records.try_emplace({module, function}, nullptr);
  if (!isNew)
    return known->second;
  known->second = names.function(module, function);
  rill_debug_span span{};
  span.struct_size = sizeof(span);
  if (!known->second && names.hasModule(module) &&
      rill_function_span(machine, module, function, 0, &span) == RILL_OK) {
    known->second =
        names.genericFunction(module, functionName(module, function), span.span_start);
  }
  return known->second;
}

const std::vector<LocalName>& DebugSession::namesOf(uint32_t module, uint32_t function) const {
  static const std::vector<LocalName> none;
  const auto* record = recordOf(module, function);
  return record ? record->locals : none;
}

// Whether a function is one the compiler made to run another.
// spec: CMP-DRIVER-005(12)
bool DebugSession::isHidden(uint32_t module, uint32_t function) const {
  if (!isTypeScript)
    return false;
  if (const auto* record = recordOf(module, function);
      record && (record->isAdapter || !record->name.empty()))
    return record->isAdapter;
  const auto name = functionName(module, function);
  return name.find("<>worker") != std::string::npos ||
         (name.starts_with('<') && typeScriptFunction(name) != kAnonymousFunction);
}

std::string DebugSession::displayName(uint32_t module, uint32_t function) const {
  const auto name = functionName(module, function);
  if (!isTypeScript)
    return name;
  const auto* record = recordOf(module, function);
  return record && !record->name.empty() ? record->name : typeScriptFunction(name);
}

// Read the sidecar beside each module, and say which modules go without names
// and why. A sidecar of another build would name the wrong slots.
// spec: CMP-DRIVER-005(9)
void DebugSession::loadNames() {
  std::string missing;
  for (uint32_t module = 0; module < options.modulePaths.size(); ++module) {
    const auto& path = options.modulePaths[module];
    rill_module_digest digest{};
    digest.struct_size = sizeof(digest);
    std::string text;
    if (rill_module_digest_get(machine, module, &digest) == RILL_OK) {
      static const char* digits = "0123456789abcdef";
      for (const auto byte : digest.bytes_sha256) {
        text.push_back(digits[byte >> 4]);
        text.push_back(digits[byte & 0xF]);
      }
    }
    switch (names.load(module, path, text)) {
      case DebugNamesStatus::Loaded:
        break;
      case DebugNamesStatus::Missing:
        missing += (missing.empty() ? "" : ", ") + moduleName(module);
        break;
      case DebugNamesStatus::Mismatched:
        nameProblems_.push_back(DebugNames::sidecarPath(path) + " is not used: it is not from the build of " +
                                moduleName(module) + " that is loaded. Compile the module again with --debug.");
        break;
      case DebugNamesStatus::Unreadable:
        nameProblems_.push_back(DebugNames::sidecarPath(path) + " is not used: it is damaged, or written by "
                                "another version of the compiler. Compile " + moduleName(module) + " again with --debug.");
        break;
    }
  }
  if (!missing.empty())
    nameProblems_.push_back("no variable names for " + missing +
                            ": there is no .rdbg file beside the module, which caldril-compile compile --debug writes.");
}

DebugLocation DebugSession::locate(uint32_t module, uint32_t sourceId,
                                   uint32_t offset) const {
  DebugLocation location;
  location.path = sourcePath(module, sourceId);
  if (location.path.empty())
    return location;
  if (module < options.modulePaths.size()) {
    const auto resolved = sourceDocuments.resolvedPath(location.path, options.modulePaths[module]);
    if (!resolved)
      return location;
    location.path = *resolved;  // DAP breakpoints name the file the editor actually opened.
  }
  const auto position = sourceDocuments.position(location.path, offset);
  if (!position)
    return location;
  location.known = true;
  location.line = position->line;
  location.column = position->column;
  return location;
}

// Every statement boundary the program carries, grouped by document, so a
// breakpoint can name a line instead of a program counter. The names each
// module carries are read here too, from the sidecar beside it.
void DebugSession::index() {
  loadNames();

  const auto modules = moduleCount();
  for (uint32_t module = 0; module < modules; ++module) {
    size_t functions = 0;
    if (rill_function_count(machine, module, &functions) != RILL_OK)
      continue;
    for (uint32_t function = 0; function < functions; ++function) {
      // A line belongs to the function written on it, not to one that runs it.
      if (const auto* record = recordOf(module, function); record && record->isAdapter)
        continue;
      size_t spans = 0;
      if (rill_function_span_count(machine, module, function, &spans) != RILL_OK)
        continue;
      for (size_t index = 0; index < spans; ++index) {
        rill_debug_span span{};
        span.struct_size = sizeof(span);
        if (rill_function_span(machine, module, function, index, &span) != RILL_OK)
          continue;
        if (module == 0 && !isTypeScript)
          isTypeScript = isTypeScriptPath(sourcePath(module, span.source_id));
        const auto location = locate(module, span.source_id, span.span_start);
        if (!location.known)
          continue;
        auto& lines = linesByPath[location.path];
        if (lines.empty())
          documents_.push_back(location.path);
        lines.push_back(CodeLine{module, function, span.pc_start, location.line});
      }
    }
  }
  for (auto& [path, lines] : linesByPath) {
    std::sort(lines.begin(), lines.end(), [](const CodeLine& left, const CodeLine& right) {
      if (left.line != right.line)
        return left.line < right.line;
      if (left.module != right.module)
        return left.module < right.module;
      if (left.function != right.function)
        return left.function < right.function;
      return left.pc < right.pc;
    });
  }
}

bool DebugSession::begin() { return rill_debug_begin(machine) == RILL_OK; }

// One drive of the machine. A program resting on a timer, a service, or a peer
// is waited out: there is nothing to decide while every fiber rests, and the
// host services answer on their own threads.
bool DebugSession::drive(std::optional<UntilDepth> until) {
  stackValue.reset();
  for (;;) {
    rill_debug_stop stop{};
    stop.struct_size = sizeof(stop);
    const auto status =
        until ? rill_debug_resume_to(machine, until->fiber, until->depth, &stop)
              : rill_debug_resume(machine, &stop);
    if (status != RILL_OK) {
      stopValue = DebugStop{};
      stopValue.reason = DebugStopReason::Error;
      return false;
    }

    stopValue = DebugStop{};
    stopValue.module = stop.module_index;
    stopValue.function = stop.function_index;
    stopValue.pc = stop.pc;
    stopValue.opcode = stop.opcode;
    stopValue.opcodeName = stop.opcode_name ? stop.opcode_name : "";
    stopValue.fiber = stop.fiber_id;
    stopValue.depth = stop.frame_depth;
    stopValue.location = locate(stop.module_index, stop.source_id, stop.span_start);
    stopSpanStart = stop.span_start;
    stopSpanEnd = stop.span_end;

    if (stop.reason == RILL_DEBUG_EXITED) {
      stopValue.reason = DebugStopReason::Exited;
      collectExit();
      return false;
    }
    if (stop.reason == RILL_DEBUG_BREAKPOINT) {
      stopValue.reason = DebugStopReason::Breakpoint;
      if (const auto* hit = breakpointAt(stop.module_index, stop.function_index, stop.pc))
        stopValue.breakpointId = hit->id;
      return true;
    }
    if (stop.reason == RILL_DEBUG_STEPPED) {
      stopValue.reason = DebugStopReason::Stepped;
      return true;
    }
    stopValue.reason = DebugStopReason::Blocked;
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
}

void DebugSession::collectExit() {
  endedValue = true;
  rill_exit_record exit{};
  exit.struct_size = sizeof(exit);
  if (rill_debug_exit(machine, &exit) != RILL_OK) {
    exitSummaryValue = "the program ended but its outcome could not be read";
    exitCodeValue = 1;
    exitTrappedValue = true;
    return;
  }
  if (exit.status == RILL_EXIT_TRAPPED) {
    exitSummaryValue = readText([&](char* buf, size_t cap, size_t* len) {
      return rill_exit_report(machine, buf, cap, len);
    });
    exitCodeValue = 1;
    exitTrappedValue = true;
    return;
  }
  if (exit.status == RILL_EXIT_SHUTDOWN) {
    exitSummaryValue = "the program was shut down";
    exitCodeValue = 1;
    exitTrappedValue = true;
    return;
  }
  exitSummaryValue = "the program returned " + std::to_string(exit.value);
  exitCodeValue = exit.value;
}

bool DebugSession::atUserBreakpoint() const {
  return stopValue.reason == DebugStopReason::Breakpoint && stopValue.breakpointId != 0;
}

DebugStopReason DebugSession::start() {
  startedValue = true;
  drive(std::nullopt);
  return stopValue.reason;
}

DebugStopReason DebugSession::resume() {
  drive(std::nullopt);
  return stopValue.reason;
}

DebugStopReason DebugSession::stepInstruction() {
  drive(kNextInstruction);
  return stopValue.reason;
}

int32_t DebugSession::awaiting(int32_t fiber) const {
  int32_t waiter = -1;
  return rill_debug_awaiting_fiber(machine, fiber, &waiter) == RILL_OK ? waiter : -1;
}

bool DebugSession::hasEnded(int32_t fiber) const {
  rill_debug_task task{};
  task.struct_size = sizeof(task);
  return rill_debug_task_info(machine, fiber, &task) != RILL_OK ||
         task.state != RILL_DEBUG_TASK_RUNNING;
}

// Whether the program stands on something the source says, rather than in a
// function that has no source or on an instruction the compiler added, such as
// the return at a function's end, which is given the function's whole source.
bool DebugSession::inSource() const {
  if (!stopValue.location.known || isHidden(stopValue.module, stopValue.function))
    return false;
  const auto* record = isTypeScript ? recordOf(stopValue.module, stopValue.function) : nullptr;
  return !record || !record->span ||
         *record->span != std::pair(stopSpanStart, stopSpanEnd);
}

bool DebugSession::follow(int32_t& fiber, uint32_t depth, int32_t waiter) {
  // With nothing waiting, the machine stops at whatever runs next.
  const auto target = !hasEnded(fiber) ? UntilDepth{fiber, depth}
                      : UntilDepth{waiter >= 0 ? waiter : fiber, UINT32_MAX};
  if ((stopValue.fiber != target.fiber || target.fiber == fiber) &&
      (!drive(target) || atUserBreakpoint()))
    return false;
  fiber = stopValue.fiber;
  return true;
}

DebugStopReason DebugSession::stepIntoSource() {
  auto fiber = stopValue.fiber;
  for (int64_t executed = 0; executed < kStepInstructionLimit && isTypeScript && !inSource();
       ++executed) {
    const auto waiter = awaiting(fiber);
    if (!drive(kNextInstruction) || atUserBreakpoint() ||
        (hasLeft(fiber) && !follow(fiber, UINT32_MAX, waiter)))
      break;
  }
  return stopValue.reason;
}

// Step by source line. Stepping over runs a call out at full speed; stepping
// into follows it. Either way the program stops at the next boundary that
// belongs to a different line, or as soon as the frame it started in returns.
// While the fiber waits, at an await, others run and the step waits too.
// spec: VM-DIAG-012(1), VM-DIAG-012(13)
DebugStopReason DebugSession::stepLine(bool over) {
  const auto startLocation = stopValue.location;
  const auto startDepth = stopValue.depth;
  const auto startFiber = stopValue.fiber;
  const auto startSpan = std::pair(stopSpanStart, stopSpanEnd);
  const auto startFunction = std::pair(stopValue.module, stopValue.function);
  bool wentAround = false;

  for (int64_t executed = 0; executed < kStepInstructionLimit; ++executed) {
    const auto waiter = awaiting(startFiber);
    if (!drive(kNextInstruction) || atUserBreakpoint())
      return stopValue.reason;

    if (hasLeft(startFiber)) {
      // An async function runs on a fiber of its own, which the function the
      // call names starts and waits behind until the first await.
      if (!over && awaiting(stopValue.fiber) == startFiber && !hasEnded(startFiber)) {
        size_t ignored = 0;
        rill_debug_frame_info caller{};
        caller.struct_size = sizeof(caller);
        const bool isCall = rill_debug_inspect_fiber(machine, startFiber) == RILL_OK &&
                            rill_debug_frame_count(machine, &ignored) == RILL_OK &&
                            ignored > startDepth &&
                            rill_debug_frame(machine, 0, &caller) == RILL_OK;
        rill_debug_inspect_fiber(machine, stopValue.fiber);
        // One the library runs is stepped through, and the step goes on in the
        // caller once it has its turn back.
        const auto callee = stopValue.fiber;
        while (isCall && !hasLeft(callee))
          if (inSource() || !drive(kNextInstruction) || atUserBreakpoint())
            return stopValue.reason;
      }
      auto fiber = startFiber;
      if (!follow(fiber, over ? startDepth : UINT32_MAX, waiter))
        return stopValue.reason;
      if (fiber != startFiber)
        return stepIntoSource();
    } else if (over && stopValue.depth > startDepth) {
      // Run the call out: stop where the frame we started in goes on, whether
      // the call returned or threw.
      if (!drive(UntilDepth{startFiber, startDepth}) || atUserBreakpoint())
        return stopValue.reason;
      if (stopValue.fiber != startFiber)
        return stepIntoSource();
    }

    // Leaving the frame that started the step always stops, so a step at the
    // end of a function lands in its caller rather than running on.
    if (stopValue.depth < startDepth)
      return stepIntoSource();
    if (!inSource())
      continue;
    // Nor does a step stop on the statement around the one it left, whose own
    // work there is the compiler's: the end of a `try`, or a call once its
    // arguments are ready. A loop comes back from there to where it was.
    if (isTypeScript && startFunction == std::pair(stopValue.module, stopValue.function) &&
        stopValue.depth == startDepth && stopSpanStart < startSpan.first &&
        stopSpanEnd >= startSpan.second) {
      wentAround = wentAround || stopValue.location.line != startLocation.line;
      continue;
    }
    if (wentAround || !startLocation.known || stopValue.location.line != startLocation.line ||
        stopValue.location.path != startLocation.path ||
        (isTypeScript && stopValue.depth > startDepth)) {
      return stopValue.reason;
    }
  }
  return stopValue.reason;
}

bool DebugSession::canFinishFrame() const {
  return stopValue.depth > 1 || (isTypeScript && awaiting(stopValue.fiber) >= 0);
}

DebugStopReason DebugSession::finishFrame() {
  if (!canFinishFrame() || !drive(UntilDepth{stopValue.fiber, stopValue.depth - 1}) ||
      atUserBreakpoint())
    return stopValue.reason;
  return stepIntoSource();
}

// spec: VM-DIAG-011(8)
const std::vector<DebugSession::FramePlace>& DebugSession::stack() const {
  if (stackValue)
    return *stackValue;
  auto& places = stackValue.emplace();
  if (!startedValue || endedValue)
    return places;
  std::set<int32_t> seen;
  for (auto fiber = stopValue.fiber; fiber >= 0 && seen.insert(fiber).second;
       fiber = isTypeScript ? awaiting(fiber) : -1) {
    size_t count = 0;
    // The stopped fiber is the one the machine already reads.
    if ((fiber != stopValue.fiber && rill_debug_inspect_fiber(machine, fiber) != RILL_OK) ||
        rill_debug_frame_count(machine, &count) != RILL_OK)
      break;
    for (size_t index = 0; index < count; ++index) {
      rill_debug_frame_info raw{};
      raw.struct_size = sizeof(raw);
      // The frame the program stands in is always shown, whatever it is.
      if (!isTypeScript || places.empty() ||
          (rill_debug_frame(machine, index, &raw) == RILL_OK &&
           !isHidden(raw.module_index, raw.function_index)))
        places.push_back({fiber, index});
    }
  }
  rill_debug_inspect_fiber(machine, stopValue.fiber);
  return places;
}

std::optional<size_t> DebugSession::placeOf(size_t frame) const {
  const auto& places = stack();
  if (frame >= places.size() ||
      rill_debug_inspect_fiber(machine, places[frame].fiber) != RILL_OK)
    return std::nullopt;
  return places[frame].index;
}

size_t DebugSession::frameCount() const { return stack().size(); }

std::optional<DebugFrame> DebugSession::frame(size_t index) const {
  rill_debug_frame_info raw{};
  raw.struct_size = sizeof(raw);
  const auto place = placeOf(index);
  if (!place || rill_debug_frame(machine, *place, &raw) != RILL_OK)
    return std::nullopt;
  DebugFrame frame;
  frame.index = static_cast<uint32_t>(index);
  frame.module = raw.module_index;
  frame.function = raw.function_index;
  frame.pc = raw.pc;
  frame.resumePc = raw.resume_pc;
  frame.functionName = displayName(raw.module_index, raw.function_index);
  frame.location = locate(raw.module_index, raw.source_id, raw.span_start);
  return frame;
}

// One of a stopped frame's slots as the 1.2 verbs report a value: the same
// reading, plus the type the module declares for that slot.
rill_debug_value_slot DebugSession::valueSlotOf(const rill_debug_slot& slot, size_t frameIndex,
                                                rill_debug_slot_kind kind,
                                                uint32_t index) const {
  rill_debug_value_slot value{};
  value.struct_size = sizeof(value);
  value.value_type = slot.value_type;
  value.has_type = slot.has_type;
  value.bits = slot.bits;
  uint32_t typeId = 0;
  const auto place = placeOf(frameIndex);
  if (place && rill_debug_slot_type(machine, *place, kind, index, &typeId) == RILL_OK)
    value.type_id = typeId;
  return value;
}

// --- Values, as a front end shows them ---

// What the source called one field of a type. A module names a field only
// when the field belongs to a generic class it stamped; every other name
// comes from the `.rdbg` sidecar beside the module, keyed by the name the
// machine reports for the type. Failing both, the ordinal stands in.
std::string DebugSession::fieldName(const std::string& typeName, uint32_t ordinal) const {
  if (const auto* named = names.field(typeName, ordinal))
    return *named;
  return "field" + std::to_string(ordinal);
}

std::optional<std::string> DebugSession::stringValue(int32_t handle) const {
  if (vm::isAbsentHandle(handle))
    return std::nullopt;
  std::string text;
  size_t length = 0;
  // Ask for the length first: a string is whatever the program made, and
  // nothing here caps how long that is.
  const auto status = rill_debug_string_read(machine, handle, 0, nullptr, 0, &length);
  if (status != RILL_OK && status != RILL_E_BUFFER_TOO_SMALL)
    return std::nullopt;
  text.resize(length + 1);
  size_t written = 0;
  if (rill_debug_string_read(machine, handle, 0, text.data(), text.size(), &written) !=
      RILL_OK) {
    return std::nullopt;
  }
  text.resize(written);
  return text;
}

std::string DebugSession::stringPreview(int32_t handle, uint32_t length) const {
  auto text = stringValue(handle).value_or(std::string{});
  text.resize(std::min<size_t>(text.size(), kStringPreview));
  const auto truncated = length > text.size();
  return quoted(text, truncated) +
         (truncated ? " (" + std::to_string(length) + " bytes)" : std::string{});
}

std::string DebugSession::fullValue(const DebugVariable& value) const {
  std::set<int32_t> active;
  std::function<std::string(DebugVariable)> format = [&](DebugVariable part) -> std::string {
    if (const auto text = stringValue(part.handle))
      return quoted(*text, false);
    if (part.expansion == DebugExpansion::None || part.isWhole)
      return part.value;
    if (part.handle != 0 && !active.insert(part.handle).second)
      return "<cycle>";
    if (part.expansion == DebugExpansion::Handle && !isTypeScript) {
      rill_debug_value info{};
      info.struct_size = sizeof(info);
      if (rill_debug_value_info(machine, part.handle, &info) == RILL_OK)
        part.childCount = info.length;
    }
    std::string result = part.prefix.empty() ? "" : part.prefix + " ";
    result += part.indexed ? "[" : "{ ";
    bool first = true;
    for (const auto& child : childrenOf(part, false)) {
      if (!first) result += ", ";
      first = false;
      if (isNamed(part, child)) result += child.name + (part.isMap && !part.isRecord ? " => " : ": ");
      result += format(child);
    }
    result += part.indexed ? "]" : " }";
    if (part.handle != 0) active.erase(part.handle);
    return result;
  };
  return format(value);
}

std::string DebugSession::preview(const DebugVariable& value) const {
  const auto parts = childrenOf(value, false);
  const auto array = value.indexed;
  std::string text = value.prefix.empty() ? "" : value.prefix + " ";
  text += array ? "[" : "{ ";
  std::size_t shown = 0;
  for (const auto& part : parts) {
    if (shown == kPreviewParts || text.size() > kPreviewWidth)
      break;
    if (shown != 0)
      text += ", ";
    if (isNamed(value, part))
      text += part.name + (value.isMap && !value.isRecord ? " => " : ": ");
    text += part.value;
    ++shown;
  }
  if (shown < value.childCount) {
    text += shown == 0 ? "\u2026" : ", \u2026";
    text += " (" + std::to_string(value.childCount - shown) + " omitted)";
  }
  text += array ? "]" : " }";
  return text;
}

std::string DebugSession::typeName(uint32_t typeId) const {
  return typeId == 0 ? std::string{} : readText([&](char* buf, size_t cap, size_t* len) {
    return rill_type_name(machine, typeId, buf, cap, len);
  });
}

DebugVariable DebugSession::describeSlot(const rill_debug_value_slot& slot,
                                         std::string name) const {
  const auto view = viewOf(slot);
  DebugVariable variable;
  variable.name = std::move(name);
  variable.type = slotTypeName(view);
  variable.value = slotText(view);
  // The type the source declared, when the module records one: `Board` reads
  // better than `object`, and `Std.String` better than `string`.
  if (auto declared = typeName(slot.type_id); !declared.empty())
    variable.type = std::move(declared);
  return variable;
}

DebugVariable DebugSession::describe(const rill_debug_value_slot& slot, std::string name,
                                     bool withPreview, const std::string& declared) const {
  if (isTypeScript)
    return describeTypeScript(slot, std::move(name), withPreview, declared);
  const auto view = viewOf(slot);
  auto variable = describeSlot(slot, std::move(name));
  if (!view.has_type)
    return variable;

  // A reference slot holds a handle. Read what it points at, so the value
  // reads as a string, an array, or an object rather than a number.
  const auto handle = static_cast<int32_t>(view.bits);
  switch (static_cast<SlotType>(view.value_type)) {
    case SlotType::String:
    case SlotType::Array:
    case SlotType::Object:
    case SlotType::Handle:
      break;
    default:
      return variable;
  }
  if (vm::isAbsentHandle(handle)) {
    variable.value = absentText(handle);
    return variable;
  }
  rill_debug_value info{};
  info.struct_size = sizeof(info);
  if (rill_debug_value_info(machine, handle, &info) != RILL_OK)
    return variable;
  if (!info.alive) {
    // The handle outlived what it pointed at: say so rather than show bytes
    // that are no longer anyone's.
    variable.value = "<collected>";
    return variable;
  }
  // What the value shows may be shortened; the handle stays, so a front end
  // that wants the whole of it can ask again.
  variable.handle = handle;
  if (info.kind == RILL_DEBUG_REF_OBJECT) {
    if (auto runtime = typeName(info.type_id); !runtime.empty())
      variable.type = std::move(runtime);
  }

  switch (info.kind) {
    case RILL_DEBUG_REF_STRING:
      variable.value = stringPreview(handle, info.length);
      break;
    case RILL_DEBUG_REF_ARRAY: {
      const auto element = typeName(info.type_id);
      if (element.empty())
        variable.type = "array";
      else if (variable.type == "array" || variable.type == "handle")
        variable.type = element + "[]";
      variable.value = std::to_string(info.length) +
                       (info.length == 1 ? " element" : " elements");
      variable.expansion = DebugExpansion::Handle;
      variable.handle = handle;
      variable.childCount = std::min(info.length, kMaxDebugChildren);
      variable.indexed = true;
      if (withPreview && variable.childCount != 0)
        variable.value = preview(variable);
      break;
    }
    case RILL_DEBUG_REF_OBJECT: {
      variable.value = "#" + std::to_string(static_cast<uint32_t>(handle));
      if (info.length != 0) {
        variable.expansion = DebugExpansion::Handle;
        variable.handle = handle;
        variable.childCount = std::min(info.length, kMaxDebugChildren);
        if (withPreview)
          variable.value = preview(variable);
      }
      break;
    }
    default:
      break;
  }
  return variable;
}

// spec: VM-DIAG-013(6)
std::vector<DebugVariable> DebugSession::children(const DebugVariable& value) const {
  return childrenOf(value, isTypeScript);
}

std::vector<DebugVariable> DebugSession::childrenOf(const DebugVariable& value,
                                                    bool withPreview) const {
  std::vector<DebugVariable> result;
  if (value.expansion != DebugExpansion::Handle || value.handle == 0)
    return result;
  rill_debug_bytes bytes{};
  bytes.struct_size = sizeof(bytes);
  if (isTypeScript && rill_debug_byte_view(machine, value.handle, &bytes) == RILL_OK)
    return byteParts(value.handle, bytes);
  if (isTypeScript && !value.indexed)
    return typeScriptParts(value, withPreview);

  rill_debug_value info{};
  info.struct_size = sizeof(info);
  if (rill_debug_value_info(machine, value.handle, &info) != RILL_OK || !info.alive)
    return result;
  const auto count = std::min(info.length, kMaxDebugChildren);
  for (uint32_t index = 0; index < count; ++index) {
    rill_debug_value_slot slot{};
    slot.struct_size = sizeof(slot);
    std::string name;
    if (info.kind == RILL_DEBUG_REF_ARRAY) {
      if (rill_debug_array_element(machine, value.handle, index, &slot) != RILL_OK)
        continue;
      name = "[" + std::to_string(index) + "]";
    } else if (info.kind == RILL_DEBUG_REF_OBJECT) {
      if (rill_debug_object_field(machine, value.handle, index, &slot) != RILL_OK)
        continue;
      name = readText([&](char* buf, size_t cap, size_t* len) {
        return rill_debug_object_field_name(machine, value.handle, index, buf, cap, len);
      });
      if (name.empty())
        name = fieldName(value.type, index);
    } else {
      break;
    }
    auto child = describe(slot, std::move(name), withPreview);
    child.slot = index;
    result.push_back(std::move(child));
  }
  return result;
}

std::optional<DebugVariable> DebugSession::step(const DebugVariable& value,
                                                std::string_view selector) const {
  if (selector.empty())
    return std::nullopt;
  const auto parts = children(value);
  // A map answers to its keys, a string with its quotes or without.
  if (value.isMap) {
    const auto text = '"' + std::string(selector) + '"';
    for (const auto& part : parts)
      if (part.name == selector || part.name == text)
        return part;
  }
  // An index selects by position, a name by what the field is called; an
  // object also answers to a position, which is how an unnamed field is read.
  if (const auto index = parseNumber(selector)) {
    if (*index < parts.size())
      return parts[*index];
    return std::nullopt;
  }
  for (const auto& part : parts) {
    if (part.name == selector)
      return part;
  }
  return std::nullopt;
}

// One slot of a frame, as a variable of that name.
std::optional<DebugVariable> DebugSession::slotVariable(size_t frameIndex,
                                                        rill_debug_slot_kind kind, uint32_t slot,
                                                        std::string name,
                                                        const std::string& declared) const {
  rill_debug_slot value{};
  value.struct_size = sizeof(value);
  const auto place = placeOf(frameIndex);
  if (!place || rill_debug_slot_read(machine, *place, kind, slot, &value) != RILL_OK)
    return std::nullopt;
  auto variable = describe(valueSlotOf(value, frameIndex, kind, slot), std::move(name), true, declared);
  variable.slot = slot;
  return variable;
}

// A variable where its record says the frame keeps it: the slot itself, or a
// field reached from the object the slot holds.
std::optional<DebugVariable> DebugSession::namedVariable(size_t frameIndex,
                                                         const LocalName& local) const {
  // What the frame holds on the way is a cell or an environment, whatever the
  // variable's type is.
  if (!local.fields.empty()) {
    rill_debug_slot held{};
    held.struct_size = sizeof(held);
    const auto place = placeOf(frameIndex);
    if (!place || rill_debug_slot_read(machine, *place, RILL_DEBUG_SLOT_LOCAL, local.slot,
                                       &held) != RILL_OK)
      return std::nullopt;
    auto handle = static_cast<int32_t>(held.bits);
    rill_debug_value_slot field{};
    for (const auto ordinal : local.fields) {
      field = {};
      field.struct_size = sizeof(field);
      if (vm::isAbsentHandle(handle) ||
          rill_debug_object_field(machine, handle, ordinal, &field) != RILL_OK)
        return std::nullopt;
      handle = static_cast<int32_t>(field.bits);
    }
    auto variable = describe(field, local.name, true, local.type);
    variable.slot = local.slot;
    variable.named = true;
    variable.kind = local.kind;
    return variable;
  }
  auto variable = slotVariable(frameIndex, RILL_DEBUG_SLOT_LOCAL, local.slot, local.name, local.type);
  if (variable) {
    variable->named = true;
    variable->kind = local.kind;
  }
  return variable;
}

// A variable is listed where it holds a value. A slot no record names is listed
// by its number; one whose variable is out of scope or not yet set is not.
// spec: VM-DIAG-011(4)
std::vector<DebugVariable> DebugSession::slots(size_t frameIndex,
                                               rill_debug_slot_kind kind) const {
  std::vector<DebugVariable> variables;
  const auto at = frame(frameIndex);
  uint32_t count = 0;
  if (!at || rill_debug_slot_count(machine, *placeOf(frameIndex), kind, &count) != RILL_OK)
    return variables;
  // A slot of a TypeScript function that no record names holds a value of the
  // compiler's own. It still answers to its number.
  const auto onlyNamed =
      isTypeScript && kind == RILL_DEBUG_SLOT_LOCAL && names.hasModule(at->module);
  static const std::vector<LocalName> none;
  const auto& named = kind == RILL_DEBUG_SLOT_LOCAL ? namesOf(at->module, at->function) : none;
  for (uint32_t slot = 0; slot < count; ++slot) {
    bool isNamed = false;
    for (const auto& local : named) {
      if (local.slot != slot)
        continue;
      isNamed = true;
      if (!local.holdsAt(at->pc))
        continue;
      if (auto variable = namedVariable(frameIndex, local))
        variables.push_back(std::move(*variable));
    }
    if (isNamed || onlyNamed)
      continue;
    if (auto variable = slotVariable(
            frameIndex, kind, slot,
            (kind == RILL_DEBUG_SLOT_REGISTER ? "r" : "l") + std::to_string(slot))) {
      variables.push_back(std::move(*variable));
    }
  }
  return variables;
}

std::vector<DebugVariable> DebugSession::locals(size_t frame) const {
  return slots(frame, RILL_DEBUG_SLOT_LOCAL);
}

std::vector<DebugVariable> DebugSession::registers(size_t frame) const {
  return slots(frame, RILL_DEBUG_SLOT_REGISTER);
}

// A file's top-level variables are fields of its module object, which the
// module's state holds. One is listed once its declaration has run and, where a
// flag says so, once it has been assigned.
// spec: VM-DIAG-011(4), CMP-DRIVER-005(11)
std::vector<DebugVariable> DebugSession::moduleVariables(size_t frameIndex) const {
  std::vector<DebugVariable> variables;
  rill_debug_frame_info at{};
  at.struct_size = sizeof(at);
  const auto place = placeOf(frameIndex);
  if (!place || rill_debug_frame(machine, *place, &at) != RILL_OK)
    return variables;
  // The document as the module stores it, not where it was found on this disk.
  const auto* file = names.moduleFile(at.module_index, sourcePath(at.module_index, at.source_id));
  int32_t state = 0;
  if (!file || rill_debug_module_state(machine, at.module_index, &state) != RILL_OK || state == 0)
    return variables;
  const auto read = [&](int32_t handle, uint32_t field) -> std::optional<rill_debug_value_slot> {
    rill_debug_value_slot slot{};
    slot.struct_size = sizeof(slot);
    if (handle == 0 || rill_debug_object_field(machine, handle, field, &slot) != RILL_OK)
      return std::nullopt;
    return slot;
  };
  const auto object = read(state, file->field);
  if (!object)
    return variables;
  const auto handle = static_cast<int32_t>(object->bits);
  const auto stage = read(handle, file->stage);
  if (!stage || static_cast<SlotType>(stage->value_type) != SlotType::F64)
    return variables;
  double declared = 0.0;
  std::memcpy(&declared, &stage->bits, sizeof(declared));
  for (const auto& name : file->variables) {
    if (declared < name.ordinal)
      continue;
    if (name.assigned) {
      const auto flag = read(handle, *name.assigned);
      if (!flag || static_cast<int32_t>(flag->bits) == 0)
        continue;
    }
    const auto value = read(handle, name.field);
    if (!value)
      continue;
    auto variable = describe(*value, name.name, true, name.type);
    variable.named = true;
    variable.kind = name.kind;
    variables.push_back(std::move(variable));
  }
  return variables;
}

// spec: VM-DIAG-012(11)
std::optional<DebugVariable> DebugSession::variable(size_t frameIndex,
                                                    const std::string& request) const {
  const auto at = frame(frameIndex);
  if (!at)
    return std::nullopt;

  // A request is a slot and then a path into what it holds: `board.rows[0]`.
  auto head = request.find_first_of(".[");
  std::string base = request.substr(0, head);
  if (base.empty())
    return std::nullopt;

  // The source's name first: a program may call a variable `r1`.
  std::optional<DebugVariable> found;
  bool isNamed = false;
  for (const auto& local : namesOf(at->module, at->function)) {
    if (local.name != base || !local.holdsAt(at->pc))
      continue;
    isNamed = true;
    found = namedVariable(frameIndex, local);
  }
  // Then the file's own variables. A static field's name, `Counter.total`, has
  // a dot in it, so each name is matched whole.
  if (!isNamed) {
    for (auto& candidate : moduleVariables(frameIndex)) {
      if (!request.starts_with(candidate.name))
        continue;
      const auto end = candidate.name.size();
      if (end != request.size() && request[end] != '.' && request[end] != '[')
        continue;
      isNamed = true;
      base = candidate.name;
      head = end == request.size() ? std::string::npos : end;
      found = std::move(candidate);
      break;
    }
  }
  if (!isNamed && base.size() > 1 && (base[0] == 'r' || base[0] == 'l')) {
    if (const auto index = parseNumber(std::string_view(base).substr(1))) {
      found = slotVariable(frameIndex,
                           base[0] == 'r' ? RILL_DEBUG_SLOT_REGISTER : RILL_DEBUG_SLOT_LOCAL,
                           *index, base);
    }
  }
  if (!found || head == std::string::npos)
    return found;
  auto variable = std::move(*found);

  // Walk the path one selector at a time, so a wrong name reads as nothing
  // rather than as the value it was reached through.
  std::string_view rest(request);
  rest.remove_prefix(head);
  std::string shown = base;
  while (!rest.empty()) {
    std::string_view selector;
    if (rest.front() == '.') {
      rest.remove_prefix(1);
      const auto end = rest.find_first_of(".[");
      selector = rest.substr(0, end);
      rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end);
      shown += "." + std::string(selector);
    } else if (rest.front() == '[') {
      const auto close = rest.find(']');
      if (close == std::string_view::npos)
        return std::nullopt;
      selector = rest.substr(1, close - 1);
      shown += "[" + std::string(selector) + "]";
      rest = rest.substr(close + 1);
    } else {
      return std::nullopt;
    }
    const auto next = step(variable, selector);
    if (!next)
      return std::nullopt;
    variable = *next;
    variable.name = shown;
    variable.named = false;
  }
  return variable;
}

std::string DebugSession::disassembly(uint32_t module, uint32_t function) const {
  return readText([&](char* buf, size_t cap, size_t* len) {
    return rill_function_disassembly(machine, module, function, buf, cap, len);
  });
}

const DebugBreakpoint* DebugSession::breakpointAt(uint32_t module, uint32_t function,
                                                  uint32_t pc) const {
  for (const auto& breakpoint : breakpointList) {
    if (breakpoint.module == module && breakpoint.function == function && breakpoint.pc == pc)
      return &breakpoint;
  }
  return nullptr;
}

// The named line, or the first line after it that carries code — a breakpoint
// on a blank line or a comment belongs to the statement below it.
std::optional<DebugSession::ResolvedLine> DebugSession::resolveLine(const std::string& path,
                                                                    uint32_t line) const {
  // A line is only meaningful against a document. Resolving one without a path
  // meant scanning every document in an unordered map and keeping the first
  // match, so two documents with code on the same line handed the breakpoint to
  // whichever the map happened to yield first — a different file between runs.
  // A caller that cannot name a document is refused instead.
  if (path.empty())
    return std::nullopt;

  std::optional<ResolvedLine> chosen;
  for (const auto& [documentPath, lines] : linesByPath) {
    if (!pathEndsWith(documentPath, path))
      continue;
    for (const auto& entry : lines) {
      if (entry.line < line)
        continue;
      if (!chosen || entry.line < chosen->line.line)
        chosen = ResolvedLine{entry, documentPath};
      break;
    }
  }
  return chosen;
}

// A function with source goes before one without: the entry function is a starter
// the compiler added, and the entry file's own statements share its name.
std::optional<DebugSession::CodeLine> DebugSession::resolveFunction(
    std::string_view name) const {
  std::optional<CodeLine> withoutSource;
  const auto modules = moduleCount();
  for (uint32_t module = 0; module < modules; ++module) {
    size_t functions = 0;
    if (rill_function_count(machine, module, &functions) != RILL_OK)
      continue;
    for (uint32_t function = 0; function < functions; ++function) {
      if (functionName(module, function) != name && displayName(module, function) != name)
        continue;
      if (isHidden(module, function))
        continue;
      if (hasSource(module, function))
        return CodeLine{module, function, 0, 0};
      if (!withoutSource)
        withoutSource = CodeLine{module, function, 0, 0};
    }
  }
  return withoutSource;
}

bool DebugSession::hasSource(uint32_t module, uint32_t function) const {
  return std::ranges::any_of(linesByPath, [&](const auto& document) {
    return std::ranges::any_of(document.second, [&](const CodeLine& line) {
      return line.module == module && line.function == function;
    });
  });
}

DebugBreakpoint DebugSession::record(const CodeLine& line, const std::string& path) {
  DebugBreakpoint breakpoint;
  breakpoint.id = nextBreakpointId++;
  breakpoint.module = line.module;
  breakpoint.function = line.function;
  breakpoint.pc = line.pc;
  breakpoint.path = path;
  breakpoint.line = line.line;
  breakpoint.where = line.line != 0
                         ? fileNameOf(path) + ':' + std::to_string(line.line)
                         : displayName(line.module, line.function);
  breakpointList.push_back(breakpoint);
  return breakpoint;
}

std::optional<DebugBreakpoint> DebugSession::addBreakpoint(std::string_view request) {
  std::string path;
  std::optional<uint32_t> line;
  const auto colon = request.rfind(':');
  if (colon != std::string_view::npos) {
    line = parseNumber(request.substr(colon + 1));
    path = std::string(request.substr(0, colon));
  } else if (const auto bare = parseNumber(request)) {
    line = bare;
    if (const auto here = frame(0))
      path = here->location.path;
  }

  CodeLine chosen;
  std::string chosenPath;
  if (line) {
    // The document the program carries, not the tail the caller typed.
    const auto resolved = resolveLine(path, *line);
    if (!resolved)
      return std::nullopt;
    chosen = resolved->line;
    chosenPath = resolved->path;
  } else {
    const auto resolved = resolveFunction(request);
    if (!resolved)
      return std::nullopt;
    chosen = *resolved;
  }
  if (rill_debug_breakpoint_add(machine, chosen.module, chosen.function, chosen.pc) !=
      RILL_OK) {
    return std::nullopt;
  }
  return record(chosen, chosenPath);
}

// An editor owns every breakpoint in a document at once: it sends the whole
// set each time, so the ones that were there before are dropped first.
std::vector<std::optional<DebugBreakpoint>> DebugSession::setDocumentBreakpoints(
    const std::string& path, const std::vector<uint32_t>& lines) {
  for (auto entry = breakpointList.begin(); entry != breakpointList.end();) {
    if (!entry->path.empty() && pathEndsWith(entry->path, path)) {
      rill_debug_breakpoint_remove(machine, entry->module, entry->function, entry->pc);
      entry = breakpointList.erase(entry);
      continue;
    }
    ++entry;
  }

  std::vector<std::optional<DebugBreakpoint>> placed;
  placed.reserve(lines.size());
  for (const auto line : lines) {
    const auto chosen = resolveLine(path, line);
    if (!chosen || rill_debug_breakpoint_add(machine, chosen->line.module,
                                             chosen->line.function, chosen->line.pc) !=
                       RILL_OK) {
      placed.push_back(std::nullopt);
      continue;
    }
    placed.push_back(record(chosen->line, chosen->path));
  }
  return placed;
}

bool DebugSession::removeBreakpoint(uint32_t id) {
  const auto found = std::find_if(
      breakpointList.begin(), breakpointList.end(),
      [&](const DebugBreakpoint& breakpoint) { return breakpoint.id == id; });
  if (found == breakpointList.end())
    return false;
  rill_debug_breakpoint_remove(machine, found->module, found->function, found->pc);
  breakpointList.erase(found);
  return true;
}

void DebugSession::clearBreakpoints() {
  for (const auto& breakpoint : breakpointList)
    rill_debug_breakpoint_remove(machine, breakpoint.module, breakpoint.function,
                                 breakpoint.pc);
  breakpointList.clear();
}

}  // namespace caldril::host
