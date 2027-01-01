#pragma once

// caldril-debug: the source-level debugger for a Caldril program.
//
// The debugger drives a ready machine through the Host ABI's debug verbs
// (rill_debug_*) and reads nothing but what those verbs report: instruction
// boundaries, the stopped fiber's frames, and its slots. Source lines come
// from the documents the program's debug spans name, which the debugger reads
// itself — the machine finds no files.

#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "caldril/caldril_host.h"

namespace caldril::host {

struct DebuggerOptions {
  // Where each loaded module came from, in the machine's module index order.
  // A module's local names live beside it, in a `.rdbg` file the compiler
  // wrote when it compiled the module for debugging.
  std::vector<std::string> modulePaths;
  // Directories to look for a source document in when the path compiled into
  // the program no longer holds it (`--source-path`).
  std::vector<std::string> sourcePaths;
  // Breakpoints to set before the program starts, each `file:line` or a
  // function name (`--break`).
  std::vector<std::string> breakpoints;
  // Start the program at once instead of waiting at the first prompt
  // (`--start`).
  bool startImmediately = false;
  // Serve the Debug Adapter Protocol instead of running a prompt, so an
  // editor can drive the same session (`--dap`).
  bool adapterProtocol = false;
  // Serve that protocol over a named pipe at this path rather than over
  // standard input and output (`--dap-pipe`). The standard streams are then
  // the debugged program's own, so it keeps a working console.
  std::string adapterPipe;
  // Route the program's console output into a sink of the front end's
  // choosing, for a front end that owns this process's stdout itself. The
  // sink may be called from any isolate thread.
  using ConsoleSink = std::function<void(std::string_view)>;
  std::function<void(ConsoleSink, ConsoleSink)> routeConsoleOutput;
};

// Run the debugger's prompt over a ready machine until the user quits. The
// return value is the program's exit value when it ran to completion, 1 when
// it trapped, and 0 when the user quit before it ended.
int runDebugger(rill_machine* machine, const DebuggerOptions& options);

}  // namespace caldril::host
