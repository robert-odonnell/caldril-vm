#include "tools/host/dap.h"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "tools/host/debug_session.h"
#include "tools/host/json.h"

namespace caldril::host {

namespace {

// The protocol numbers a program's one fiber-of-interest as a thread. A
// debugged Caldril program stops on one fiber at a time, and the stop says which,
// so the adapter presents that fiber as the single thread an editor shows.
constexpr int64_t kThreadId = 1;

// Scope identifiers are (frame << 1 | kind), so a variables request says both
// which frame it means and which of its two slot files.
constexpr int64_t kLocalsScope = 0;
constexpr int64_t kRegistersScope = 1;
constexpr int64_t kModuleScope = 2;

// A value a person can open — an array, an object, a struct — gets a
// reference of its own, above every scope's. The adapter remembers what each
// one meant only until the program moves: a handle read after the program ran
// on is not the value the editor asked about.
constexpr int64_t kValueReferenceBase = 1 << 20;

std::string hexAddress(uint32_t pc) {
  static const char* digits = "0123456789abcdef";
  std::string text = "0x";
  for (int shift = 28; shift >= 0; shift -= 4)
    text.push_back(digits[(pc >> shift) & 0xF]);
  return text;
}

// A disassembly line's leading program-counter offset, in hex.
std::optional<uint32_t> parseHex(std::string_view text) {
  if (text.empty() || text.size() > 8)
    return std::nullopt;
  uint32_t value = 0;
  for (const char character : text) {
    value <<= 4;
    if (character >= '0' && character <= '9')
      value |= static_cast<uint32_t>(character - '0');
    else if (character >= 'a' && character <= 'f')
      value |= static_cast<uint32_t>(character - 'a' + 10);
    else if (character >= 'A' && character <= 'F')
      value |= static_cast<uint32_t>(character - 'A' + 10);
    else
      return std::nullopt;
  }
  return value;
}

int64_t scopeReference(size_t frame, int64_t kind) {
  return static_cast<int64_t>((frame << 2) | static_cast<size_t>(kind)) + 1;
}

std::string_view stopReasonText(DebugStopReason reason) {
  switch (reason) {
    case DebugStopReason::Breakpoint: return "breakpoint";
    case DebugStopReason::Stepped: return "step";
    case DebugStopReason::Blocked: return "pause";
    case DebugStopReason::Exited: return "exited";
    case DebugStopReason::Error: return "error";
  }
  return "step";
}

// The adapter: one request at a time, over one session.
class Adapter {
public:
  Adapter(rill_machine* machine, const DebuggerOptions& options, std::istream& in,
          std::ostream& out)
      : session(machine, options), options(options), in(in), out(out) {}

  int run();

private:
  // --- Framing ---
  std::optional<Json> readMessage();
  void send(const Json& message);
  void respond(const Json& request, Json body, bool success = true,
               std::string message = {});
  void event(std::string name, Json body);

  // --- Requests ---
  void handle(const Json& request);
  void requestInitialize(const Json& request);
  void requestLaunch(const Json& request);
  void requestSetBreakpoints(const Json& request);
  void requestThreads(const Json& request);
  void requestStackTrace(const Json& request);
  void requestScopes(const Json& request);
  void requestVariables(const Json& request);
  void requestEvaluate(const Json& request);
  void requestSource(const Json& request);
  void requestDisassemble(const Json& request);
  void requestDrive(const Json& request, DebugStopReason (DebugSession::*drive)());
  void requestStepLine(const Json& request, bool over);

  // --- Reporting ---
  void reportStop(DebugStopReason reason);
  void reportExit();
  Json sourceOf(const std::string& path);

  void captureProgramOutput();
  void flushProgramOutput();

  // The reference an editor opens a value through, or 0 for a value that
  // holds nothing further.
  int64_t referenceFor(const DebugVariable& value);
  // Fill one variable entry, giving it a reference when it can be opened.
  Json variableEntry(const DebugVariable& value);

  DebugSession session;
  DebuggerOptions options;
  std::istream& in;
  std::ostream& out;
  std::mutex programOutputMutex;
  std::vector<std::pair<std::string_view, std::string>> programOutput;
  int64_t nextSeq = 1;
  bool disconnecting = false;
  bool reportedExit = false;
  // The values this stop handed out references for, cleared whenever the
  // program moves.
  std::vector<DebugVariable> openable;
  int64_t valueReferenceBase = kValueReferenceBase;
};

// A message is a Content-Length header, a blank line, then that many bytes of
// JSON. Any other header is read and ignored, as the protocol allows.
std::optional<Json> Adapter::readMessage() {
  std::size_t length = 0;
  bool haveLength = false;
  for (;;) {
    std::string line;
    if (!std::getline(in, line))
      return std::nullopt;
    // Tolerate CRLF, which is what the protocol actually sends.
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n'))
      line.pop_back();
    if (line.empty())
      break;
    const auto colon = line.find(':');
    if (colon == std::string::npos)
      continue;
    auto name = line.substr(0, colon);
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char character) {
      return static_cast<char>(std::tolower(character));
    });
    if (name != "content-length")
      continue;
    auto value = line.substr(colon + 1);
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string::npos)
      continue;
    if (const auto parsed = parseNumber(value.substr(first))) {
      length = *parsed;
      haveLength = true;
    }
  }
  if (!haveLength)
    return std::nullopt;

  std::string body(length, '\0');
  in.read(body.data(), static_cast<std::streamsize>(length));
  if (in.gcount() != static_cast<std::streamsize>(length))
    return std::nullopt;
  return Json::parse(body);
}

void Adapter::send(const Json& message) {
  const auto body = message.text();
  out << "Content-Length: " << body.size() << "\r\n\r\n" << body;
  out.flush();
}

void Adapter::respond(const Json& request, Json body, bool success, std::string message) {
  auto response = Json::object();
  response.set("seq", nextSeq++);
  response.set("type", "response");
  response.set("request_seq", request["seq"].asInteger());
  response.set("success", success);
  response.set("command", request["command"].asString());
  if (!message.empty())
    response.set("message", std::move(message));
  if (!body.isNull())
    response.set("body", std::move(body));
  send(response);
}

void Adapter::event(std::string name, Json body) {
  auto message = Json::object();
  message.set("seq", nextSeq++);
  message.set("type", "event");
  message.set("event", std::move(name));
  if (!body.isNull())
    message.set("body", std::move(body));
  send(message);
}

// A source, as the protocol describes one: the path the editor should open,
// which is the document the program was compiled from, or the one a search
// path found in its place.
Json Adapter::sourceOf(const std::string& path) {
  auto source = Json::object();
  if (path.empty())
    return source;
  source.set("name", fileNameOf(path));
  const auto resolved = session.sources().resolvedPath(path);
  source.set("path", resolved ? *resolved : path);
  return source;
}

void Adapter::reportStop(DebugStopReason reason) {
  flushProgramOutput();
  // The program moved, so every reference handed out for the last stop names
  // a value that may no longer be there. An editor asks again after a stop.
  valueReferenceBase += static_cast<int64_t>(openable.size());
  openable.clear();
  if (reason == DebugStopReason::Exited) {
    reportExit();
    return;
  }
  if (reason == DebugStopReason::Error) {
    event("output", [] {
      auto body = Json::object();
      body.set("category", "stderr");
      body.set("output", "the machine could not be driven\n");
      return body;
    }());
    return;
  }
  auto body = Json::object();
  body.set("reason", std::string(stopReasonText(reason)));
  body.set("threadId", kThreadId);
  body.set("allThreadsStopped", true);
  if (reason == DebugStopReason::Breakpoint && session.stop().breakpointId != 0) {
    auto ids = Json::array();
    ids.push(Json::integer(session.stop().breakpointId));
    body.set("hitBreakpointIds", std::move(ids));
  }
  event("stopped", std::move(body));
}

void Adapter::reportExit() {
  if (reportedExit)
    return;
  reportedExit = true;
  // The outcome as text first, since a trap's report is the useful part.
  if (!session.exitSummary().empty()) {
    auto output = Json::object();
    output.set("category", session.exitTrapped() ? "stderr" : "stdout");
    auto text = session.exitSummary();
    if (text.back() != '\n')
      text.push_back('\n');
    output.set("output", std::move(text));
    event("output", std::move(output));
  }
  auto exited = Json::object();
  exited.set("exitCode", static_cast<int64_t>(session.exitCode()));
  event("exited", std::move(exited));
  event("terminated", Json());
}

// The program writes to the console through a host service, on an isolate
// thread, while this adapter owns stdout for the protocol. Its output is
// buffered as it arrives and sent as `output` events from this thread, so a
// write can never interleave with a protocol frame.
void Adapter::captureProgramOutput() {
  if (!options.routeConsoleOutput)
    return;
  // SERVICE-IO-001(1): preserve both the DAP category and the order of writes.
  auto sink = [this](std::string_view category) {
    return [this, category](std::string_view text) {
      const std::lock_guard lock(programOutputMutex);
      if (programOutput.empty() || programOutput.back().first != category)
        programOutput.emplace_back(category, "");
      programOutput.back().second.append(text);
    };
  };
  options.routeConsoleOutput(sink("stdout"), sink("stderr"));
}

void Adapter::flushProgramOutput() {
  decltype(programOutput) chunks;
  {
    const std::lock_guard lock(programOutputMutex);
    chunks.swap(programOutput);
  }
  for (auto& [category, text] : chunks) {
    auto body = Json::object();
    body.set("category", std::string(category));
    body.set("output", std::move(text));
    event("output", std::move(body));
  }
}

void Adapter::requestInitialize(const Json& request) {
  auto body = Json::object();
  // What this adapter can actually do. Anything absent is a capability it
  // does not claim, which keeps an editor from offering it.
  body.set("supportsConfigurationDoneRequest", true);
  body.set("supportsEvaluateForHovers", true);
  body.set("supportsDisassembleRequest", true);
  body.set("supportsSteppingGranularity", true);
  body.set("supportsTerminateRequest", true);
  body.set("supportsSingleThreadExecutionRequests", false);
  // A string, an array, an object, or a struct opens in the variables view,
  // and the same value copies out whole.
  body.set("supportsValueFormattingOptions", false);
  body.set("supportsClipboardContext", true);
  respond(request, std::move(body));
  event("initialized", Json());
}

void Adapter::requestLaunch(const Json& request) {
  captureProgramOutput();
  session.index();
  if (!session.begin()) {
    respond(request, Json(), false, "the machine cannot be debugged");
    return;
  }
  for (const auto& breakpoint : options.breakpoints)
    session.addBreakpoint(breakpoint);
  respond(request, Json());
  for (const auto& problem : session.nameProblems()) {
    auto body = Json::object();
    body.set("category", "console");
    body.set("output", problem + "\n");
    event("output", std::move(body));
  }
  // The client sends configurationDone next; the program starts there, so
  // that breakpoints set during configuration are in place first.
}

void Adapter::requestSetBreakpoints(const Json& request) {
  const auto& arguments = request["arguments"];
  const auto& source = arguments["source"];
  const auto path = source["path"].asString();
  std::vector<uint32_t> lines;
  for (const auto& breakpoint : arguments["breakpoints"].asArray())
    lines.push_back(static_cast<uint32_t>(breakpoint["line"].asInteger()));
  if (lines.empty()) {
    for (const auto& line : arguments["lines"].asArray())
      lines.push_back(static_cast<uint32_t>(line.asInteger()));
  }

  const auto placed = session.setDocumentBreakpoints(path, lines);
  auto reported = Json::array();
  for (std::size_t index = 0; index < placed.size(); ++index) {
    auto entry = Json::object();
    if (placed[index]) {
      entry.set("id", static_cast<int64_t>(placed[index]->id));
      entry.set("verified", true);
      entry.set("line", static_cast<int64_t>(placed[index]->line));
      entry.set("source", sourceOf(placed[index]->path));
    } else {
      entry.set("verified", false);
      entry.set("line", static_cast<int64_t>(index < lines.size() ? lines[index] : 0));
      entry.set("message", "no code was compiled at or after this line");
    }
    reported.push(std::move(entry));
  }
  auto body = Json::object();
  body.set("breakpoints", std::move(reported));
  respond(request, std::move(body));
}

void Adapter::requestThreads(const Json& request) {
  auto thread = Json::object();
  thread.set("id", kThreadId);
  thread.set("name", session.started() ? "fiber " + std::to_string(session.stop().fiber)
                                       : std::string("fiber 0"));
  auto threads = Json::array();
  threads.push(std::move(thread));
  auto body = Json::object();
  body.set("threads", std::move(threads));
  respond(request, std::move(body));
}

void Adapter::requestStackTrace(const Json& request) {
  auto frames = Json::array();
  const auto count = session.frameCount();
  for (std::size_t index = 0; index < count; ++index) {
    const auto frame = session.frame(index);
    if (!frame)
      continue;
    auto entry = Json::object();
    entry.set("id", static_cast<int64_t>(index) + 1);
    entry.set("name", frame->functionName);
    if (frame->location.known) {
      entry.set("source", sourceOf(frame->location.path));
      entry.set("line", static_cast<int64_t>(frame->location.line));
      entry.set("column", static_cast<int64_t>(frame->location.column));
    } else {
      entry.set("line", static_cast<int64_t>(0));
      entry.set("column", static_cast<int64_t>(0));
    }
    entry.set("instructionPointerReference", hexAddress(frame->pc));
    frames.push(std::move(entry));
  }
  auto body = Json::object();
  body.set("totalFrames", static_cast<int64_t>(count));
  body.set("stackFrames", std::move(frames));
  respond(request, std::move(body));
}

void Adapter::requestScopes(const Json& request) {
  const auto frame =
      static_cast<size_t>(std::max<int64_t>(request["arguments"]["frameId"].asInteger(1) - 1, 0));
  auto scopes = Json::array();

  auto locals = Json::object();
  locals.set("name", "Locals");
  locals.set("variablesReference", scopeReference(frame, kLocalsScope));
  locals.set("presentationHint", "locals");
  locals.set("expensive", false);
  scopes.push(std::move(locals));

  // The file's top-level variables, where it has any that a function shares.
  if (!session.moduleVariables(frame).empty()) {
    auto module = Json::object();
    module.set("name", "Module");
    module.set("variablesReference", scopeReference(frame, kModuleScope));
    module.set("expensive", false);
    scopes.push(std::move(module));
  }

  auto registers = Json::object();
  registers.set("name", "Registers");
  registers.set("variablesReference", scopeReference(frame, kRegistersScope));
  registers.set("presentationHint", "registers");
  registers.set("expensive", false);
  scopes.push(std::move(registers));

  auto body = Json::object();
  body.set("scopes", std::move(scopes));
  respond(request, std::move(body));
}

int64_t Adapter::referenceFor(const DebugVariable& value) {
  if (value.expansion == DebugExpansion::None || value.childCount == 0)
    return 0;
  openable.push_back(value);
  return valueReferenceBase + static_cast<int64_t>(openable.size()) - 1;
}

Json Adapter::variableEntry(const DebugVariable& value) {
  auto entry = Json::object();
  entry.set("name", value.name);
  entry.set("value", value.value);
  entry.set("type", value.type);
  entry.set("variablesReference", referenceFor(value));
  if (value.expansion != DebugExpansion::None && value.childCount != 0) {
    // An array's parts are indexed and an object's are named, which is what
    // lets an editor page through a long one.
    entry.set(value.indexed ? "indexedVariables" : "namedVariables",
              static_cast<int64_t>(value.childCount));
  }
  return entry;
}

void Adapter::requestVariables(const Json& request) {
  const auto reference = request["arguments"]["variablesReference"].asInteger();
  if (reference <= 0) {
    respond(request, Json(), false, "no such scope");
    return;
  }
  std::vector<DebugVariable> values;
  if (reference >= kValueReferenceBase) {
    const auto index = static_cast<size_t>(reference - valueReferenceBase);
    if (index >= openable.size()) {
      // The program moved on since the editor was given this reference.
      respond(request, Json(), false, "that value is no longer being shown");
      return;
    }
    values = session.children(openable[index]);
  } else {
    const auto packed = static_cast<size_t>(reference - 1);
    const auto frame = packed >> 2;
    const auto kind = static_cast<int64_t>(packed & 3u);
    values = kind == kLocalsScope   ? session.locals(frame)
             : kind == kModuleScope ? session.moduleVariables(frame)
                                    : session.registers(frame);
  }

  auto variables = Json::array();
  for (const auto& value : values)
    variables.push(variableEntry(value));
  auto body = Json::object();
  body.set("variables", std::move(variables));
  respond(request, std::move(body));
}

void Adapter::requestEvaluate(const Json& request) {
  const auto& arguments = request["arguments"];
  const auto expression = arguments["expression"].asString();
  const auto frame =
      static_cast<size_t>(std::max<int64_t>(arguments["frameId"].asInteger(1) - 1, 0));
  const auto value = session.variable(frame, expression);
  if (!value) {
    respond(request, Json(), false,
            session.hasNames() ? "no local by that name in this frame"
                               : "this program carries no names; use lN or rN");
    return;
  }
  auto body = Json::object();
  // Copying a string to the clipboard should give the text, not a preview of
  // it: the value shown in the watch view stops at what fits on a line.
  if (arguments["context"].asString() == "clipboard") {
    if (const auto text = session.stringValue(value->handle)) {
      body.set("result", *text);
      body.set("type", value->type);
      body.set("variablesReference", static_cast<int64_t>(0));
      respond(request, std::move(body));
      return;
    }
    body.set("result", session.fullValue(*value));
    body.set("type", value->type);
    body.set("variablesReference", static_cast<int64_t>(0));
    respond(request, std::move(body));
    return;
  }
  body.set("result", value->value);
  body.set("type", value->type);
  body.set("variablesReference", referenceFor(*value));
  respond(request, std::move(body));
}

void Adapter::requestSource(const Json& request) {
  const auto path = request["arguments"]["source"]["path"].asString();
  const auto count = session.sources().lineCount(path);
  if (!count) {
    respond(request, Json(), false, "the document could not be read");
    return;
  }
  std::string content;
  for (uint32_t line = 1; line <= *count; ++line) {
    if (const auto text = session.sources().line(path, line)) {
      content += *text;
      content += '\n';
    }
  }
  auto body = Json::object();
  body.set("content", std::move(content));
  respond(request, std::move(body));
}

void Adapter::requestDisassemble(const Json& request) {
  const auto frame = session.frame(0);
  if (!frame) {
    respond(request, Json(), false, "the program is not stopped");
    return;
  }
  // The whole function, one instruction per line. A disassembly line opens
  // with its program-counter offset (VM-DIAG-004), which is the address the
  // protocol wants; the header and any source comment carry none.
  const auto text = session.disassembly(frame->module, frame->function);
  auto instructions = Json::array();
  std::size_t start = 0;
  while (start < text.size()) {
    auto end = text.find('\n', start);
    if (end == std::string::npos)
      end = text.size();
    auto line = text.substr(start, end - start);
    start = end + 1;
    while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
      line.pop_back();
    if (line.empty())
      continue;
    const auto colon = line.find(':');
    if (colon == std::string::npos)
      continue;
    const auto offset = parseHex(std::string_view(line).substr(0, colon));
    if (!offset)
      continue;
    const auto mnemonic = line.find_first_not_of(' ', colon + 1);
    if (mnemonic == std::string::npos)
      continue;
    auto entry = Json::object();
    entry.set("address", hexAddress(*offset));
    entry.set("instruction", line.substr(mnemonic));
    instructions.push(std::move(entry));
  }
  auto body = Json::object();
  body.set("instructions", std::move(instructions));
  respond(request, std::move(body));
}

// A drive answers its request first, then reports where it stopped, which is
// the order the protocol expects: a continue or a step is acknowledged at
// once, and the stop arrives as an event.
void Adapter::requestDrive(const Json& request, DebugStopReason (DebugSession::*drive)()) {
  if (!session.started() || session.ended()) {
    respond(request, Json(), false, "the program is not stopped");
    return;
  }
  auto body = Json::object();
  if (request["command"].asString() == "continue")
    body.set("allThreadsContinued", true);
  respond(request, std::move(body));
  reportStop((session.*drive)());
}

void Adapter::requestStepLine(const Json& request, bool over) {
  if (!session.started() || session.ended()) {
    respond(request, Json(), false, "the program is not stopped");
    return;
  }
  respond(request, Json());
  // An editor can ask for instruction granularity on any stepping request.
  const auto granularity = request["arguments"]["granularity"].asString();
  reportStop(granularity == "instruction" ? session.stepInstruction()
                                          : session.stepLine(over));
}

void Adapter::handle(const Json& request) {
  const auto command = request["command"].asString();
  if (command == "initialize") {
    requestInitialize(request);
    return;
  }
  if (command == "launch" || command == "attach") {
    requestLaunch(request);
    return;
  }
  if (command == "setBreakpoints") {
    requestSetBreakpoints(request);
    return;
  }
  if (command == "setExceptionBreakpoints") {
    // A trap ends the program; there is nothing to break on before it.
    auto body = Json::object();
    body.set("breakpoints", Json::array());
    respond(request, std::move(body));
    return;
  }
  if (command == "configurationDone") {
    respond(request, Json());
    // Every breakpoint is in place, so the program may start.
    if (!session.started())
      reportStop(session.start());
    return;
  }
  if (command == "threads") {
    requestThreads(request);
    return;
  }
  if (command == "stackTrace") {
    requestStackTrace(request);
    return;
  }
  if (command == "scopes") {
    requestScopes(request);
    return;
  }
  if (command == "variables") {
    requestVariables(request);
    return;
  }
  if (command == "evaluate") {
    requestEvaluate(request);
    return;
  }
  if (command == "source") {
    requestSource(request);
    return;
  }
  if (command == "disassemble") {
    requestDisassemble(request);
    return;
  }
  if (command == "continue") {
    requestDrive(request, &DebugSession::resume);
    return;
  }
  if (command == "next") {
    requestStepLine(request, true);
    return;
  }
  if (command == "stepIn") {
    requestStepLine(request, false);
    return;
  }
  if (command == "stepOut") {
    if (session.started() && !session.ended() && !session.canFinishFrame()) {
      respond(request, Json(), false, "the outermost frame has no caller to return to");
      return;
    }
    requestDrive(request, &DebugSession::finishFrame);
    return;
  }
  if (command == "pause") {
    // Nothing runs unless this adapter drives it, so the program is already
    // where the client wants it.
    respond(request, Json());
    reportStop(session.stop().reason);
    return;
  }
  if (command == "disconnect" || command == "terminate") {
    respond(request, Json());
    disconnecting = true;
    return;
  }
  respond(request, Json(), false, "this adapter does not serve " + command);
}

int Adapter::run() {
  while (!disconnecting) {
    const auto message = readMessage();
    if (!message)
      break;
    if ((*message)["type"].asString() != "request")
      continue;
    try {
      handle(*message);
    } catch (const std::exception& error) {
      respond(*message, Json(), false, error.what());
    } catch (...) {
      respond(*message, Json(), false, "the adapter could not serve this request");
    }
  }
  return session.exitCode();
}

}  // namespace

int runDebugAdapter(rill_machine* machine, const DebuggerOptions& options, std::istream& in,
                    std::ostream& out) {
  Adapter adapter(machine, options, in, out);
  return adapter.run();
}

}  // namespace caldril::host
