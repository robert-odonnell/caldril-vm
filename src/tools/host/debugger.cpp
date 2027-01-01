#include "tools/host/debugger.h"

#include <algorithm>
#include <cctype>
#include <initializer_list>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "tools/host/dap.h"
#include "tools/host/debug_session.h"
#include "tools/host/protocol_pipe.h"
#include "stdhost/terminal.h"

namespace caldril::host {

namespace {

constexpr std::string_view kPrompt = "(caldril-debug) ";

std::string hex(uint32_t value, int width = 4) {
  std::ostringstream text;
  text << "0x" << std::hex << std::setw(width) << std::setfill('0') << value;
  return text.str();
}

std::vector<std::string> words(std::string_view line) {
  std::vector<std::string> result;
  std::size_t index = 0;
  while (index < line.size()) {
    while (index < line.size() && std::isspace(static_cast<unsigned char>(line[index])))
      ++index;
    const auto start = index;
    while (index < line.size() && !std::isspace(static_cast<unsigned char>(line[index])))
      ++index;
    if (index > start)
      result.emplace_back(line.substr(start, index - start));
  }
  return result;
}

// A command matches its own name, any prefix of it at least as long as the
// prefix it reserves, or one of its aliases — the way a debugger's users
// expect `c`, `bt`, and `dis` to work.
bool isCommand(const std::string& word, std::string_view full, std::size_t shortestPrefix,
               std::initializer_list<std::string_view> aliases = {}) {
  for (const auto alias : aliases) {
    if (word == alias)
      return true;
  }
  return word.size() >= shortestPrefix && word.size() <= full.size() &&
         full.substr(0, word.size()) == word;
}

std::string_view keywordOf(LocalKind kind) {
  switch (kind) {
    case LocalKind::Parameter: return "arg";
    case LocalKind::Mutable: return "mut";
    case LocalKind::Let: return "let";
  }
  return "let";
}

// The prompt: it turns a line of input into one drive or one read of the
// stopped program, and prints what came back. Everything it knows about the
// program it asks DebugSession for.
class Prompt {
public:
  Prompt(rill_machine* machine, const DebuggerOptions& options)
      : session(machine, options), options(options) {}

  int run();

private:
  void reportStop();
  void reportLocation(const DebugLocation& location, std::string_view lead, uint32_t module,
                      uint32_t function, uint32_t pc);
  void reportDrive(DebugStopReason reason);
  bool ensureStopped();

  void commandRun();
  void commandContinue();
  void commandStepInstruction();
  void commandStep(bool over);
  void commandFinish();
  void commandBacktrace();
  void commandFrame(const std::vector<std::string>& arguments);
  void commandList(const std::vector<std::string>& arguments);
  void commandDisassemble();
  void commandBreak(const std::vector<std::string>& arguments);
  void commandDelete(const std::vector<std::string>& arguments);
  void commandInfo(const std::vector<std::string>& arguments);
  void commandPrint(const std::vector<std::string>& arguments);
  void printVariables(const std::vector<DebugVariable>& variables, std::string_view label);
  void printVariable(const DebugVariable& variable, uint32_t depth, bool withParts);
  void printHelp() const;

  DebugSession session;
  DebuggerOptions options;
  size_t selectedFrame = 0;
};

void Prompt::reportLocation(const DebugLocation& location, std::string_view lead,
                            uint32_t module, uint32_t function, uint32_t pc) {
  std::cout << lead;
  if (location.known) {
    std::cout << fileNameOf(location.path) << ':' << location.line << ':' << location.column
              << '\n';
    if (const auto text = session.sources().line(location.path, location.line))
      std::cout << std::setw(6) << location.line << " | " << *text << '\n';
    return;
  }
  std::cout << session.functionModule(module, function) << '!' << session.displayName(module, function)
            << " pc=" << hex(pc) << " (no source)\n";
}

void Prompt::reportStop() {
  const auto& stop = session.stop();
  std::ostringstream lead;
  if (stop.breakpointId != 0)
    lead << "breakpoint " << stop.breakpointId << ", ";
  lead << session.displayName(stop.module, stop.function) << " at ";
  reportLocation(stop.location, lead.str(), stop.module, stop.function, stop.pc);
  selectedFrame = 0;
}

// What a drive came back with. Only a stop is worth a location; an end is
// worth the outcome, and an error is worth saying plainly.
void Prompt::reportDrive(DebugStopReason reason) {
  switch (reason) {
    case DebugStopReason::Stepped:
    case DebugStopReason::Breakpoint:
      reportStop();
      return;
    case DebugStopReason::Exited:
      std::cout << session.exitSummary();
      if (!session.exitSummary().empty() && session.exitSummary().back() != '\n')
        std::cout << '\n';
      return;
    case DebugStopReason::Blocked:
      std::cout << "every fiber rests\n";
      return;
    case DebugStopReason::Error:
      std::cerr << "error: the machine could not be driven\n";
      return;
  }
}

bool Prompt::ensureStopped() {
  if (session.ended()) {
    std::cout << "the program has ended\n";
    return false;
  }
  if (!session.started()) {
    std::cout << "the program has not started; use run\n";
    return false;
  }
  return true;
}

void Prompt::commandRun() {
  if (session.started()) {
    std::cout << "the program has already started\n";
    return;
  }
  reportDrive(session.start());
}

void Prompt::commandContinue() {
  if (!ensureStopped())
    return;
  reportDrive(session.resume());
}

void Prompt::commandStepInstruction() {
  if (!ensureStopped())
    return;
  const auto reason = session.stepInstruction();
  if (reason != DebugStopReason::Stepped && reason != DebugStopReason::Breakpoint) {
    reportDrive(reason);
    return;
  }
  const auto& stop = session.stop();
  std::cout << session.functionModule(stop.module, stop.function) << '!'
            << session.displayName(stop.module, stop.function) << " pc=" << hex(stop.pc)
            << ' ' << (stop.opcodeName.empty() ? "?" : stop.opcodeName) << '\n';
  if (stop.location.known)
    reportLocation(stop.location, "  at ", stop.module, stop.function, stop.pc);
  selectedFrame = 0;
}

void Prompt::commandStep(bool over) {
  if (!ensureStopped())
    return;
  reportDrive(session.stepLine(over));
}

void Prompt::commandFinish() {
  if (!ensureStopped())
    return;
  if (!session.canFinishFrame()) {
    std::cout << "the outermost frame has no caller to return to\n";
    return;
  }
  reportDrive(session.finishFrame());
}

void Prompt::commandBacktrace() {
  if (!session.started() || session.ended()) {
    std::cout << "the program is not stopped\n";
    return;
  }
  const auto count = session.frameCount();
  if (count == 0) {
    std::cout << "the stopped fiber has no frames\n";
    return;
  }
  for (size_t index = 0; index < count; ++index) {
    const auto frame = session.frame(index);
    if (!frame)
      continue;
    std::cout << (index == selectedFrame ? "* " : "  ") << '#' << index << ' '
              << frame->functionName << "  ";
    if (frame->location.known) {
      std::cout << fileNameOf(frame->location.path) << ':' << frame->location.line << ':'
                << frame->location.column;
    } else {
      std::cout << session.functionModule(frame->module, frame->function);
    }
    std::cout << "  pc=" << hex(frame->pc) << '\n';
  }
}

void Prompt::commandFrame(const std::vector<std::string>& arguments) {
  if (!session.started() || session.ended()) {
    std::cout << "the program is not stopped\n";
    return;
  }
  if (arguments.size() >= 2) {
    const auto index = parseNumber(arguments[1]);
    if (!index || *index >= session.frameCount()) {
      std::cout << "no such frame\n";
      return;
    }
    selectedFrame = *index;
  }
  const auto frame = session.frame(selectedFrame);
  if (!frame) {
    std::cout << "no such frame\n";
    return;
  }
  std::ostringstream lead;
  lead << '#' << selectedFrame << ' ' << frame->functionName << " at ";
  reportLocation(frame->location, lead.str(), frame->module, frame->function, frame->pc);
}

void Prompt::commandList(const std::vector<std::string>& arguments) {
  DebugLocation location;
  if (const auto frame = session.frame(selectedFrame))
    location = frame->location;
  if (arguments.size() >= 2) {
    if (const auto line = parseNumber(arguments[1]))
      location.line = *line;
  }
  if (location.path.empty()) {
    std::cout << "no source is known here\n";
    return;
  }
  const auto count = session.sources().lineCount(location.path);
  if (!count) {
    std::cout << "the document " << location.path << " could not be read\n";
    return;
  }
  const uint32_t first = location.line > 5 ? location.line - 5 : 1;
  const uint32_t last = std::min(*count, first + 10);
  for (uint32_t line = first; line <= last; ++line) {
    const auto text = session.sources().line(location.path, line);
    if (!text)
      break;
    std::cout << (line == location.line ? "->" : "  ") << std::setw(6) << line << " | " << *text
              << '\n';
  }
}

void Prompt::commandDisassemble() {
  auto module = session.stop().module;
  auto function = session.stop().function;
  if (session.started() && !session.ended()) {
    if (const auto frame = session.frame(selectedFrame)) {
      module = frame->module;
      function = frame->function;
    }
  }
  const auto text = session.disassembly(module, function);
  if (text.empty()) {
    std::cout << "the function could not be disassembled\n";
    return;
  }
  std::cout << text;
  if (text.back() != '\n')
    std::cout << '\n';
}

void Prompt::commandBreak(const std::vector<std::string>& arguments) {
  if (arguments.size() < 2) {
    std::cout << "break takes file:line, a line, or a function name\n";
    return;
  }
  const auto breakpoint = session.addBreakpoint(arguments[1]);
  if (!breakpoint) {
    std::cout << "nothing to break on at " << arguments[1] << '\n';
    return;
  }
  std::cout << "breakpoint " << breakpoint->id << " at " << breakpoint->where << '\n';
}

void Prompt::commandDelete(const std::vector<std::string>& arguments) {
  if (arguments.size() < 2) {
    session.clearBreakpoints();
    std::cout << "every breakpoint is deleted\n";
    return;
  }
  const auto id = parseNumber(arguments[1]);
  if (!id || !session.removeBreakpoint(*id))
    std::cout << "no breakpoint " << arguments[1] << '\n';
}

// One variable on one line, indented to its depth, with what it holds shown
// under it. The prompt opens one level by itself — a person who asked to see
// a value meant its fields, not its handle — and a deeper path is asked for
// by name (`print board.rows[0]`).
void Prompt::printVariable(const DebugVariable& variable, uint32_t depth,
                           bool withParts) {
  std::cout << std::string(static_cast<std::size_t>(depth + 1) * 2, ' ');
  if (variable.named)
    std::cout << keywordOf(variable.kind) << ' ' << variable.name;
  else
    std::cout << variable.name;
  std::cout << ": " << variable.type << ' ' << variable.value << '\n';
  if (!withParts || variable.expansion == DebugExpansion::None)
    return;
  const auto parts = session.children(variable);
  for (const auto& part : parts)
    printVariable(part, depth + 1, false);
  if (parts.size() < variable.childCount) {
    std::cout << std::string(static_cast<std::size_t>(depth + 2) * 2, ' ')
              << "\u2026 " << (variable.childCount - parts.size()) << " more\n";
  }
}

void Prompt::printVariables(const std::vector<DebugVariable>& variables,
                            std::string_view label) {
  if (variables.empty()) {
    std::cout << "the frame holds no " << label << '\n';
    return;
  }
  for (const auto& variable : variables)
    printVariable(variable, 0, false);
}

void Prompt::commandPrint(const std::vector<std::string>& arguments) {
  if (!session.started() || session.ended()) {
    std::cout << "the program is not stopped\n";
    return;
  }
  if (arguments.size() < 2) {
    std::cout << "print takes a local's name, or rN or lN for a slot, and a path\n"
                 "into what it holds: x.field, x[0], board.rows[1].width\n";
    return;
  }
  const auto variable = session.variable(selectedFrame, arguments[1]);
  if (!variable) {
    if (!session.hasNames()) {
      std::cout << "this program carries no names; print a slot with lN or rN"
                   " (caldril-compile compile --debug writes names beside the module)\n";
    } else {
      std::cout << "nothing named " << arguments[1]
                << " here (a field is read as x.field, an element as x[0])\n";
    }
    return;
  }
  printVariable(*variable, 0, true);
}

void Prompt::commandInfo(const std::vector<std::string>& arguments) {
  const std::string topic = arguments.size() >= 2 ? arguments[1] : "";
  if (topic == "breakpoints" || topic == "break" || topic == "b") {
    if (session.breakpoints().empty()) {
      std::cout << "no breakpoints are set\n";
      return;
    }
    for (const auto& breakpoint : session.breakpoints()) {
      std::cout << "  " << breakpoint.id << ": " << breakpoint.where << " ("
                << session.displayName(breakpoint.module, breakpoint.function)
                << " pc=" << hex(breakpoint.pc) << ")\n";
    }
    return;
  }
  if (topic == "modules") {
    const auto count = session.moduleCount();
    for (uint32_t module = 0; module < count; ++module)
      std::cout << "  " << module << ": " << session.moduleName(module) << '\n';
    return;
  }
  if (topic == "names") {
    if (!session.hasNames()) {
      for (const auto& problem : session.nameProblems())
        std::cout << problem << '\n';
      return;
    }
    const auto count = session.moduleCount();
    for (uint32_t module = 0; module < count; ++module) {
      std::cout << "  " << module << ": " << session.moduleName(module) << ' '
                << (session.moduleHasNames(module) ? "has names" : "has no names") << '\n';
    }
    return;
  }
  if (topic == "sources") {
    if (session.documentPaths().empty()) {
      std::cout << "the program carries no source documents\n";
      return;
    }
    for (const auto& path : session.documentPaths()) {
      const auto resolved = session.sources().resolvedPath(path);
      std::cout << "  " << path;
      if (resolved && *resolved != path)
        std::cout << " (read from " << *resolved << ')';
      std::cout << '\n';
    }
    return;
  }
  if (!session.started() || session.ended()) {
    std::cout << "the program is not stopped\n";
    return;
  }
  if (topic == "locals" || topic == "l") {
    printVariables(session.locals(selectedFrame), "locals");
    return;
  }
  if (topic == "module" || topic == "m") {
    const auto variables = session.moduleVariables(selectedFrame);
    if (variables.empty())
      std::cout << "the frame's file has no named module variables with a value\n";
    else
      printVariables(variables, "module variables");
    return;
  }
  if (topic == "registers" || topic == "regs" || topic == "r") {
    printVariables(session.registers(selectedFrame), "registers");
    return;
  }
  if (topic == "frame" || topic == "f") {
    commandFrame({"frame"});
    return;
  }
  if (topic == "stop") {
    const auto& stop = session.stop();
    std::cout << "  fiber " << stop.fiber << ", depth " << stop.depth << ", "
              << session.functionModule(stop.module, stop.function) << '!'
              << session.displayName(stop.module, stop.function) << " pc=" << hex(stop.pc)
              << ' ' << (stop.opcodeName.empty() ? "?" : stop.opcodeName) << '\n';
    return;
  }
  std::cout << "info takes breakpoints, modules, sources, names, locals, module, "
               "registers, frame, or stop\n";
}

void Prompt::printHelp() const {
  std::cout <<
      "run            start the program, stopping at the first breakpoint\n"
      "continue  c    run on\n"
      "step      s    one source line, following calls\n"
      "next      n    one source line, running calls out\n"
      "finish         run the current frame out to its caller\n"
      "stepi     si   one instruction\n"
      "break     b    <file:line | line | function>\n"
      "delete    d    [id]            delete one breakpoint, or all of them\n"
      "backtrace bt   the stopped fiber's frames\n"
      "frame     f    [n]             select a frame\n"
      "list      l    [line]          source around the selected frame\n"
      "disassemble    the selected frame's function\n"
      "print     p    <name | lN | rN>  one binding, and what it holds\n"
      "               a field reads as x.field, an element as x[0]\n"
      "info           breakpoints | modules | sources | names | locals | module |\n"
      "               registers | frame | stop\n"
      "quit      q    leave the debugger\n";
}

int Prompt::run() {
  session.index();
  if (!session.begin()) {
    std::cerr << "error: the machine cannot be debugged\n";
    return 1;
  }
  for (const auto& problem : session.nameProblems())
    std::cout << "caldril-debug: " << problem << '\n';
  for (const auto& request : options.breakpoints) {
    const auto breakpoint = session.addBreakpoint(request);
    if (breakpoint)
      std::cout << "breakpoint " << breakpoint->id << " at " << breakpoint->where << '\n';
    else
      std::cout << "nothing to break on at " << request << '\n';
  }

  std::cout << "caldril-debug: the program is loaded but has not started. Type help for commands.\n";
  if (options.startImmediately)
    reportDrive(session.start());

  std::string previous;
  for (;;) {
    std::cout << kPrompt;
    std::cout.flush();
    std::string line;
    if (!std::getline(std::cin, line))
      break;
    // An empty line repeats the last command, so stepping is one keystroke.
    auto arguments = words(line);
    if (arguments.empty()) {
      if (previous.empty())
        continue;
      arguments = words(previous);
    } else {
      previous = line;
    }

    const auto& command = arguments[0];
    if (isCommand(command, "quit", 1, {"exit"}))
      break;
    if (isCommand(command, "help", 1, {"?"})) {
      printHelp();
      continue;
    }
    if (isCommand(command, "run", 1)) {
      commandRun();
      continue;
    }
    if (isCommand(command, "continue", 1)) {
      commandContinue();
      continue;
    }
    if (isCommand(command, "stepi", 5, {"si"})) {
      commandStepInstruction();
      continue;
    }
    if (isCommand(command, "step", 1)) {
      commandStep(false);
      continue;
    }
    if (isCommand(command, "next", 1)) {
      commandStep(true);
      continue;
    }
    if (isCommand(command, "finish", 3, {"fin"})) {
      commandFinish();
      continue;
    }
    if (isCommand(command, "break", 1)) {
      commandBreak(arguments);
      continue;
    }
    if (isCommand(command, "delete", 1)) {
      commandDelete(arguments);
      continue;
    }
    if (isCommand(command, "backtrace", 4, {"bt", "where"})) {
      commandBacktrace();
      continue;
    }
    if (isCommand(command, "frame", 1)) {
      commandFrame(arguments);
      continue;
    }
    if (isCommand(command, "list", 1)) {
      commandList(arguments);
      continue;
    }
    if (isCommand(command, "disassemble", 3, {"dis"})) {
      commandDisassemble();
      continue;
    }
    if (isCommand(command, "info", 1)) {
      commandInfo(arguments);
      continue;
    }
    if (isCommand(command, "print", 1, {"p"})) {
      commandPrint(arguments);
      continue;
    }
    std::cout << "unknown command: " << command << " (type help)\n";
  }
  return session.exitCode();
}

}  // namespace

// spec: VM-DIAG-009(4)
int runDebugger(rill_machine* machine, const DebuggerOptions& options) {
  // The prompt and the adapter drive the same session; only the front end
  // differs (VM-DIAG-012).
  if (options.adapterProtocol) {
    // Over a pipe, the standard streams stay the program's own, so it keeps a
    // console; the pipe carries bytes already and needs no mode change.
    if (!options.adapterPipe.empty()) {
      std::string error;
      const auto pipe = ProtocolPipe::serve(options.adapterPipe, error);
      if (!pipe) {
        std::cerr << "error: " << error << "\n";
        return 1;
      }
      return runDebugAdapter(machine, options, pipe->in(), pipe->out());
    }
    // A protocol frame is counted in bytes and separated by exactly CRLF CRLF.
    // Windows opens the standard streams in text mode, which would expand the
    // LF of every separator into CRLF on the way out -- producing CR CRLF,
    // which no client can find -- and fold CRLF back into LF on the way in,
    // shortening a body below the length its sender counted. The protocol
    // owns these streams in this mode, so both become binary before the first
    // frame moves.
    useBinaryStandardStreams();
    return runDebugAdapter(machine, options, std::cin, std::cout);
  }
  Prompt prompt(machine, options);
  return prompt.run();
}

}  // namespace caldril::host
