#include "tools/host/cli_host.h"
#include "tools/module_search.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#elif !defined(__EMSCRIPTEN__)
#include <dlfcn.h>
#endif

#include "caldril/caldril_host.h"
#include "runtime/vm/load_details.h"
#include "runtime/vm/trap_text.h"
#include "tools/host/abi_text.h"
#include "tools/host/debugger.h"
#include "tools/host/json.h"
#include "stdhost/allow.h"
#include "stdhost/host_services.h"
#include "stdhost/terminal.h"

namespace caldril::host {

namespace {

constexpr int kInstructionBudgetExit = 3;

constexpr std::string_view kAuthorityUsage =
    "[--allow all|<service>[:<right>[,<right>...]]] [--max-isolates <n>] "
    "[--max-fibers <n>] [--max-queue <n>] [--max-heap <bytes>] [--seed <n>] [--wall-ms <ms>]";

struct Options {
  std::filesystem::path modulePath;
  std::optional<std::string> entryName;
  std::vector<std::filesystem::path> modulePaths;
  std::vector<std::filesystem::path> moduleFiles;
  std::vector<std::string> programArgs;
  bool rawConsole = false;
  std::optional<uint64_t> maxInstructions;
  bool reportInstructions = false;
  bool reportResources = false;
  std::filesystem::path resultPath;
  std::filesystem::path trapsPath;
  DebuggerOptions debugger;
  std::map<rill_service_kind, uint32_t> allowed;  // Service -> rights granted
  rill_budget budget{sizeof(rill_budget), RILL_UNLIMITED, RILL_UNLIMITED, RILL_UNLIMITED,
                     RILL_UNLIMITED};
  std::optional<int64_t> wallMs;
  std::optional<uint64_t> seed;  // Of the run's random numbers; a fresh one when not given
};

void printUsage(const char* tool, CliMode mode) {
  std::cerr << "usage: " << tool
            << " <module.rmod> [--entry <export>] [--module-path <directory>] [--module <file>] [--raw-console]\n"
               "       "
            << kAuthorityUsage
            << " [-- <args...>]\n"
               "       --module-path replaces std beside the executable (repeat for more directories)\n"
               "       imports are then sought beside the referring module\n"
               "       services: console, fs, clock, args, spawn; "
               "rights: read, write, invoke, delegate\n";
  if (mode == CliMode::Run)
    std::cerr << "       [--max-instructions <n>] [--report-instructions] [--report-resources] [--result-out <file>] [--traps-out <file>]\n";
  if (mode == CliMode::Debug) {
    std::cerr << "       [--break <file:line|function>] [--source-path <directory>] "
                 "[--start] [--dap] [--dap-pipe <path>]\n"
                 "       type help at the (caldril-debug) prompt for its commands, or --dap to "
                 "serve an editor\n"
                 "       --dap-pipe serves that protocol over a named pipe instead, "
                 "leaving the\n"
                 "       program the console it would otherwise lose to the protocol\n";
  }
}

bool parseLimit(std::string_view option, std::string_view value, uint32_t& limit,
                std::string& error) {
  uint32_t parsed = 0;
  const auto [end, status] = std::from_chars(value.data(), value.data() + value.size(), parsed);
  if (status != std::errc{} || end != value.data() + value.size() || parsed == RILL_UNLIMITED) {
    error = "invalid value for " + std::string(option) + ": " + std::string(value);
    return false;
  }
  limit = parsed;
  return true;
}

// The root's heap budget in logical bytes. Zero is refused rather than read
// as the C ABI's "default", so a heap budget is either stated or the default,
// never a silent stand-in (VM-CAP-008).
bool parseHeapLimit(std::string_view option, std::string_view value, uint32_t& limit,
                    std::string& error) {
  uint32_t parsed = 0;
  if (!parseLimit(option, value, parsed, error))
    return false;
  if (parsed == 0) {
    error = std::string(option) + " must be at least 1 byte";
    return false;
  }
  limit = parsed;
  return true;
}

// Root authority: nothing until `--allow` names a service and the rights it
// holds over it. `--max-*` bounds the root budget (VM-CAP-001, VM-CAP-006);
// `--max-heap` bounds the root subtree's heap, of which each child's default
// quota is an eighth (VM-CAP-008).
bool parseOptions(int argc, char** argv, CliMode mode, Options& options, std::string& error) {
  options.modulePath = argv[1];
  options.programArgs.push_back(options.modulePath.string());
  bool programArgs = false;
  for (int index = 2; index < argc; ++index) {
    const std::string_view argument(argv[index]);
    if (programArgs) {
      options.programArgs.emplace_back(argument);
      continue;
    }
    if (argument == "--") {
      programArgs = true;
      continue;
    }
    if (mode == CliMode::Run && argument == "--report-instructions") {
      options.reportInstructions = true;
      continue;
    }
    if (mode == CliMode::Run && argument == "--report-resources") {
      options.reportResources = true;
      continue;
    }
    if (argument == "--raw-console") {
      options.rawConsole = true;
      continue;
    }
    if (argument == "--start") {
      options.debugger.startImmediately = true;
      continue;
    }
    if (argument == "--dap") {
      options.debugger.adapterProtocol = true;
      continue;
    }
    const bool takesValue = argument == "--entry" || argument == "--module-path" ||
                            argument == "--module" ||
                            argument == "--allow" || argument == "--max-isolates" ||
                            argument == "--max-fibers" || argument == "--max-queue" ||
                            argument == "--max-heap" || argument == "--wall-ms" || argument == "--seed" || argument == "--break" || argument == "--source-path" ||
                            argument == "--dap-pipe" ||
                            (mode == CliMode::Run && (argument == "--max-instructions" ||
                                argument == "--result-out" || argument == "--traps-out"));
    if (!takesValue) {
      error = "unknown or incomplete option: " + std::string(argument);
      return false;
    }
    if (index + 1 >= argc) {
      error = argument == "--entry" || argument == "--module-path"
                  ? "unknown or incomplete option: " + std::string(argument)
                  : "missing value for " + std::string(argument);
      return false;
    }
    const std::string_view value(argv[++index]);
    if (argument == "--entry") {
      options.entryName = std::string(value);
    } else if (argument == "--module-path") {
      if (value.empty()) {
        error = "--module-path needs a directory";
        return false;
      }
      options.modulePaths.emplace_back(value);
    } else if (argument == "--module") {
      options.moduleFiles.emplace_back(value);
    } else if (argument == "--break") {
      options.debugger.breakpoints.emplace_back(value);
    } else if (argument == "--source-path") {
      options.debugger.sourcePaths.emplace_back(value);
    } else if (argument == "--dap-pipe") {
      // Naming a pipe is what asks for the protocol; it never also needs --dap.
      options.debugger.adapterProtocol = true;
      options.debugger.adapterPipe = std::string(value);
    } else if (argument == "--allow") {
      if (!parseAllow(value, options.allowed, error))
        return false;
    } else if (argument == "--result-out" || argument == "--traps-out") {
      auto& path = argument == "--result-out" ? options.resultPath : options.trapsPath;
      if (value.empty() || !path.empty()) {
        error = std::string(argument) + " needs one file";
        return false;
      }
      path = value;
    } else if (argument == "--wall-ms") {
      int64_t ms = 0;
      const auto [end, status] = std::from_chars(value.data(), value.data() + value.size(), ms);
      if (status != std::errc{} || end != value.data() + value.size() || options.wallMs) {
        error = "invalid or repeated --wall-ms";
        return false;
      }
      options.wallMs = ms;
    } else if (argument == "--max-instructions" || argument == "--seed") {
      uint64_t count = 0;
      const auto [end, status] = std::from_chars(value.data(), value.data() + value.size(), count);
      if (status != std::errc{} || end != value.data() + value.size()) {
        error = "invalid value for " + std::string(argument) + ": " + std::string(value);
        return false;
      }
      (argument == "--seed" ? options.seed : options.maxInstructions) = count;
    } else if (argument == "--max-isolates") {
      if (!parseLimit(argument, value, options.budget.isolates, error))
        return false;
    } else if (argument == "--max-fibers") {
      if (!parseLimit(argument, value, options.budget.fibers, error))
        return false;
    } else if (argument == "--max-heap") {
      if (!parseHeapLimit(argument, value, options.budget.max_heap_bytes, error))
        return false;
    } else if (!parseLimit(argument, value, options.budget.queue_capacity, error)) {
      return false;
    }
  }
  return true;
}

bool existingFile(const std::filesystem::path& candidate, std::filesystem::path& result) {
  std::error_code error;
  if (!std::filesystem::is_regular_file(candidate, error) || error)
    return false;
  result = std::filesystem::absolute(candidate, error);
  if (error)
    result = candidate;
  return true;
}

std::string diagnostic(const rill_machine* machine) {
  size_t length = 0;
  rill_machine_diagnostic(machine, nullptr, 0, &length);
  std::string text(length, '\0');
  rill_machine_diagnostic(machine, text.data(), text.size() + 1, &length);
  return text;
}

std::string utf8Path(const std::filesystem::path& path) {
  const auto text = path.u8string();
  return {reinterpret_cast<const char*>(text.data()), text.size()};
}

void unreadableModule(vm::LoadDetails* details, const std::filesystem::path& path) {
  if (details) {
    details->stage = "decode";
    details->origin = utf8Path(path);
  }
}

bool loadModule(rill_machine* machine, const std::filesystem::path& path, std::string& error,
                vm::LoadDetails* details) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    unreadableModule(details, path);
    error = "module not found: " + path.string();
    return false;
  }
  const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(input)),
                                   std::istreambuf_iterator<char>());
  if (input.bad()) {
    unreadableModule(details, path);
    error = "failed to read module: " + path.string();
    return false;
  }
  const auto origin = path.u8string();
  if (rill_machine_load_module_from(machine, bytes.data(), bytes.size(),
                                    reinterpret_cast<const char*>(origin.c_str())) != RILL_OK) {
    unreadableModule(details, path);
    error = "invalid module '" + path.string() + "': " + diagnostic(machine);
    return false;
  }
  return true;
}

// spec: VM-DIAG-009(1)
// Load the entry and explicit files before resolving the remaining imports.
bool loadModuleGraph(rill_machine* machine, const Options& options,
                     std::vector<std::string>& loadedPaths, std::string& error, vm::LoadDetails* details) {
  auto requested = options.modulePath;
  if (!requested.has_extension())
    requested += ".rmod";
  std::filesystem::path entryPath;
  if (!existingFile(requested, entryPath)) {
    unreadableModule(details, options.modulePath);
    error = "module not found: " + options.modulePath.string();
    return false;
  }
  std::vector<std::filesystem::path> loaded{entryPath};
  if (!loadModule(machine, entryPath, error, details))
    return false;
  // In load order, which is the order the machine indexes its modules by.
  loadedPaths.push_back(entryPath.string());
  for (const auto& path : options.moduleFiles) {
    if (!loadModule(machine, path, error, details))
      return false;
    loaded.push_back(path);
    loadedPaths.push_back(path.string());
  }

  const tools::ModuleSearch search(options.modulePaths);
  std::set<std::string> attempted;
  for (;;) {
    size_t referrer = 0;
    std::string name = readText([&](char* buf, size_t cap, size_t* len) {
      return rill_machine_unresolved_module(machine, &referrer, buf, cap, len);
    });
    if (name.empty())
      return true;
    const auto& referrerPath = loaded[referrer];
    std::filesystem::path path;
    if (!attempted.insert(name).second ||
        !search.resolve(referrerPath, name, path)) {
      error = "module '" + name + "' referenced by '" + referrerPath.string() +
              "' was not found" + search.describe(referrerPath);
      if (details) {
        details->stage = "link";
        details->origin = utf8Path(referrerPath);
        vm::setLoadDetails(details, "module-missing", {{"dependency", name}, {"expected", name}, {"actual", "missing"}});
      }
      return false;
    }
    if (!loadModule(machine, path, error, details))
      return false;
    loaded.push_back(path);
    loadedPaths.push_back(path.string());
  }
}

// spec: VM-DIAG-009(3)
void printStep(void*, const rill_trace_step* step) {
  std::cerr << step->module_name << '!' << step->function_name << " pc=0x" << std::hex
            << std::setw(4) << std::setfill('0') << step->pc << std::dec << ' '
            << step->opcode_name;
  if (step->source_id != 0)
    std::cerr << " source#" << step->source_id << ':' << step->span_start << ".."
              << step->span_end;
  std::cerr << '\n';
}

using BeginWithStepLimit = decltype(&rill_machine_begin_with_step_limit);

// Link only the baseline ABI. Even an eager loader can then start this tool
// with 3.0 or 3.1 and let it diagnose a counted run before looking up a 3.2 verb.
BeginWithStepLimit findBeginWithStepLimit() {
#ifdef _WIN32
  auto library = GetModuleHandleW(L"caldril_host.dll");
  return library ? reinterpret_cast<BeginWithStepLimit>(
      GetProcAddress(library, "rill_machine_begin_with_step_limit")) : nullptr;
#elif defined(__EMSCRIPTEN__)
  return &rill_machine_begin_with_step_limit;
#else
  return reinterpret_cast<BeginWithStepLimit>(dlsym(RTLD_DEFAULT, "rill_machine_begin_with_step_limit"));
#endif
}

// Keep the default slice in step with the browser runner. The total spans
// every slice, including work in module initializers and deferred isolates.
int runCounted(rill_machine* machine, const Options& options, BeginWithStepLimit beginLimited,
               rill_exit_record& exit, uint64_t& count) {
  const auto begun = options.maxInstructions
      ? beginLimited(machine, *options.maxInstructions)
      : rill_machine_begin(machine);
  if (begun != RILL_OK)
    return 1;
  constexpr uint64_t slice = 50000;
  for (;;) {
    rill_drive_result drive{};
    drive.struct_size = sizeof(drive);
    const auto status = rill_machine_step(machine, slice, &drive);
    if (status != RILL_OK)
      return 1;
    count += std::min(drive.steps_used, std::numeric_limits<uint64_t>::max() - count);
    if (drive.state == RILL_DRIVE_EXITED) {
      if (rill_machine_exit(machine, &exit) != RILL_OK)
        return 1;
      return 0;
    }
    if (drive.state == RILL_DRIVE_EXHAUSTED)
      break;
    // Host completions can precede a timer. Poll briefly while the drive
    // is parked, charging only the boundaries the next step actually takes.
    if (drive.state == RILL_DRIVE_BLOCKED || drive.state == RILL_DRIVE_IDLE)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  std::cerr << "instruction budget " << *options.maxInstructions << " exhausted at " << count << '\n';
  return kInstructionBudgetExit;
}

// Resolve the additive verb only when the runtime advertises it (CONTRACT-HOST-006(4)).
std::string readLoadDetails(const rill_machine* machine) {
  if (!machine || !rill_has_feature("load-details"))
    return {};
  using Query = decltype(&rill_machine_load_details);
#ifdef _WIN32
  const auto library = GetModuleHandleW(L"caldril_host.dll");
  const auto query = library ? reinterpret_cast<Query>(GetProcAddress(library, "rill_machine_load_details")) : nullptr;
#elif defined(__EMSCRIPTEN__)
  const auto query = &rill_machine_load_details;
#else
  const auto query = reinterpret_cast<Query>(dlsym(RTLD_DEFAULT, "rill_machine_load_details"));
#endif
  return query ? readText([&](char* buf, size_t cap, size_t* len) { return query(machine, buf, cap, len); }) : std::string{};
}

// VM-DIAG-009(6). This host file uses the existing drive's accounting.
void writeResult(const std::filesystem::path& path, int exitCode, const rill_machine* machine,
                 const rill_exit_record* exit, uint64_t instructions, std::string_view hostMessage,
                 vm::LoadDetails hostDetails) {
  std::ofstream file(path, std::ios::binary);
  std::string_view status = exitCode == kInstructionBudgetExit ? "exhausted" : "refused";
  if (exit) {
    switch (exit->status) {
      case RILL_EXIT_RETURNED: status = "returned"; break;
      case RILL_EXIT_TRAPPED: status = "trapped"; break;
      case RILL_EXIT_SHUTDOWN: status = "shutdown"; break;
    }
  }
  file << "{\"status\":\"" << status << "\",\"exitCode\":" << exitCode << ",\"instructions\":" << instructions;
  if (exit && exit->status == RILL_EXIT_RETURNED)
    file << ",\"value\":" << exit->value;
  if (exit && exit->status == RILL_EXIT_TRAPPED && rill_has_feature("trap-details")) {
    const auto trap = readText([&](char* buf, size_t cap, size_t* len) {
      return rill_exit_trap_details(machine, buf, cap, len);
    });
    if (!trap.empty())
      file << ",\"trap\":" << trap;
  }
  if (!exit) {
    auto load = readLoadDetails(machine);
    if (load.empty() && !hostDetails.stage.empty())
      load = vm::loadDetailsJson(hostDetails, hostMessage);
    if (!load.empty())
      file << ",\"load\":" << load;
  }
  rill_accounting used{};
  used.struct_size = sizeof(used);
  if (machine && rill_machine_accounting(machine, &used) == RILL_OK)
    file << ",\"resources\":{\"steps\":" << used.steps << ",\"peakHeapBytes\":" << used.peak_heap_bytes
         << ",\"peakLiveAllocations\":" << used.peak_live_allocations << ",\"nativeCalls\":" << used.native_calls
         << ",\"peakCallDepth\":" << used.peak_call_depth << ",\"peakIsolates\":" << used.peak_isolates
         << ",\"peakFibers\":" << used.peak_fibers << ",\"peakQueueCapacity\":" << used.peak_queue_capacity
         << ",\"peakInflightRequests\":" << used.peak_inflight_requests << '}';
  file << "}\n";
  file.close();
  if (!file)
    std::cerr << "error: unable to write result to '" << path.string() << "'\n";
}

using SetTrapStream = decltype(&rill_machine_set_trap_stream);

SetTrapStream findSetTrapStream() {
  if (!rill_has_feature("trap-stream"))
    return nullptr;
#ifdef _WIN32
  const auto library = GetModuleHandleW(L"caldril_host.dll");
  return library ? reinterpret_cast<SetTrapStream>(GetProcAddress(library, "rill_machine_set_trap_stream")) : nullptr;
#elif defined(__EMSCRIPTEN__)
  return &rill_machine_set_trap_stream;
#else
  return reinterpret_cast<SetTrapStream>(dlsym(RTLD_DEFAULT, "rill_machine_set_trap_stream"));
#endif
}

struct TrapOutput {
  // A supervisor can outlive any number of failed children, so only the latest
  // records are held for the text; the file gets every one.
  static constexpr std::size_t kHeldRecords = 1024;

  std::ofstream file;
  std::mutex mutex;
  std::deque<Json> records;

  // VM-DIAG-009(7)
  static void receive(void* userdata, const char* bytes, size_t len) {
    auto& output = *static_cast<TrapOutput*>(userdata);
    if (output.file.is_open()) {
      output.file.write(bytes, static_cast<std::streamsize>(len));
      output.file.put('\n');
      output.file.flush();
    }
    auto record = Json::parse({bytes, len});
    if (record && (*record)["type"].asString() == "trap") {
      std::lock_guard lock(output.mutex);
      if (output.records.size() == kHeldRecords)
        output.records.pop_front();
      output.records.push_back(std::move(*record));
    }
  }

  // VM-DIAG-009(8): follow `joined` from the root, printing only its causes.
  void printCauses() {
    std::deque<Json> held;
    {
      std::lock_guard lock(mutex);
      held.swap(records);
    }
    const auto find = [&](int64_t isolate) {
      const auto at = std::find_if(held.begin(), held.end(), [&](const Json& record) {
        return record["isolate"].asInteger() == isolate;
      });
      return at == held.end() ? nullptr : &*at;
    };
    // A module chooses its names, so they are escaped as trap text escapes them.
    const auto name = [](const Json& text) {
      return vm::fixedTrapText(text.asString(), vm::kTrapNameLimit);
    };
    const auto* record = find(1);
    // A child ends before its joiner, so the chain visits each record once.
    for (auto steps = held.size(); record && steps > 0; --steps) {
      const auto cause = (*record)["joined"].asInteger();
      if (cause == 0)
        return;
      std::cerr << "caused by isolate " << cause << ":\n";
      record = find(cause);
      if (!record) {
        std::cerr << "  (its trap record was not kept)\n";
        return;
      }
      std::cerr << (*record)["name"].asString() << ": " << (*record)["message"].asString() << '\n';
      for (const auto& frame : (*record)["frames"].asArray()) {
        std::cerr << "  at " << name(frame["module"]) << '!' << name(frame["function"]) << " pc=0x"
                  << std::hex << std::setw(4) << std::setfill('0') << frame["pc"].asInteger()
                  << std::dec << std::setfill(' ');
        const auto& source = frame["source"];
        if (source.isNull())
          std::cerr << " <unknown>\n";
        else
          std::cerr << ' ' << name(source["file"]) << ':' << source["start"].asInteger() << ".."
                    << source["end"].asInteger() << '\n';
      }
    }
  }
};

struct MachineOwner {
  rill_machine* machine = nullptr;
  ~MachineOwner() { rill_machine_destroy(machine); }
};

// spec: VM-DIAG-012(14). An editor closes a terminal whose process has ended, and
// the program's output would go with it.
void keepTerminalOpen(Console& console) {
  // Input that the program left unread is not an answer.
  while (console.tryReadChar() >= 0) {
  }
  console.write("\nThe debug session has ended. Press Enter to close this terminal.\n");
  std::promise<void> answered;
  console.readLine([&answered](std::string) { answered.set_value(); }, [] { return false; });
  answered.get_future().wait();
}

}  // namespace

// spec: VM-DIAG-009(1), VM-DIAG-009(2), VM-DIAG-009(3)
int runCommandLine(const char* tool, int argc, char** argv, CliMode mode) {
  // Preserve the bytes written by the program, including LF and CRLF.
  useBinaryStandardStreams();
  if (argc < 2) {
    printUsage(tool, mode);
    return 2;
  }
  const auto abi = rill_abi_version();
  if ((abi >> 16) != RILL_ABI_VERSION_MAJOR) {
    std::cerr << "error: caldril_host ABI version mismatch\n";
    return 1;
  }

  Options options;
  std::string error;
  if (!parseOptions(argc, argv, mode, options, error)) {
    std::cerr << "error: " << error << "\n";
    printUsage(tool, mode);
    return 2;
  }

  // Declared before the machine so the services outlive it.
  HostServices services;
  TrapOutput traps;
  MachineOwner owner;
  vm::LoadDetails hostDetails;
  uint64_t count = 0;
  const auto finish = [&](int code, const rill_exit_record* exit = nullptr, std::string_view message = {}) {
    if (!options.resultPath.empty())
      writeResult(options.resultPath, code, owner.machine, exit, count, message, std::move(hostDetails));
    return code;
  };

  BeginWithStepLimit beginLimited = nullptr;
  if (options.maxInstructions) {
    beginLimited = findBeginWithStepLimit();
    if (!beginLimited) {
      constexpr auto message = "caldril_host is missing rill_machine_begin_with_step_limit";
      std::cerr << "error: " << message << '\n';
      return finish(1, nullptr, message);
    }
  }

  if (options.wallMs)
    services.time.fixWallMs(*options.wallMs);
  services.args.set(std::move(options.programArgs));
  if (rill_machine_create(nullptr, &owner.machine) != RILL_OK) {
    constexpr auto message = "unable to create a machine";
    std::cerr << "error: " << message << '\n';
    return finish(1, nullptr, message);
  }
  auto* machine = owner.machine;

  if (!loadModuleGraph(machine, options, options.debugger.modulePaths, error,
                       options.resultPath.empty() ? nullptr : &hostDetails)) {
    std::cerr << "error: " << error << "\n";
    return finish(1, nullptr, error);
  }
  if (rill_machine_select_entry(
          machine, options.entryName ? options.entryName->c_str() : nullptr) != RILL_OK) {
    error = diagnostic(machine);
    std::cerr << "error: " << error << "\n";
    hostDetails.stage = "link";
    return finish(1, nullptr, error);
  }

  if (services.registerAll(machine) != RILL_OK) {
    constexpr auto message = "unable to register host services";
    std::cerr << "error: " << message << '\n';
    return finish(1, nullptr, message);
  }
  // The root holds only the rights --allow named; with none it is
  // computation-only (VM-CAP-001).
  for (const auto& [kind, rights] : options.allowed)
    rill_grant_root(machine, kind, rights);
  // The whole ABI 2.1 struct. A refused budget stops the run rather than
  // running without the limits --max-* asked for (CONTRACT-HOST-006(6)).
  if (rill_machine_set_budget(machine, &options.budget) != RILL_OK) {
    constexpr auto message = "unable to set the root budget";
    std::cerr << "error: " << message << '\n';
    return finish(1, nullptr, message);
  }
  // spec: TS-TEXT-009. Each run has random numbers of its own, unless --seed repeats those of
  // another.
  if (!options.seed) {
    std::random_device device;
    options.seed = uint64_t{device()} << 32 | device();
  }
  if (rill_machine_seed_random(machine, *options.seed) != RILL_OK) {
    constexpr auto message = "unable to seed the random numbers";
    std::cerr << "error: " << message << '\n';
    return finish(1, nullptr, message);
  }
  if (mode == CliMode::Trace)
    rill_machine_set_trace(machine, printStep, nullptr);
  if (mode == CliMode::Run) {
    const auto setTrapStream = findSetTrapStream();
    if (!options.trapsPath.empty()) {
      if (!setTrapStream) {
        constexpr auto message = "this caldril_host does not support --traps-out";
        std::cerr << "error: " << message << '\n';
        return finish(1, nullptr, message);
      }
      traps.file.open(options.trapsPath, std::ios::binary);
      if (!traps.file) {
        const auto message = "unable to open traps output '" + options.trapsPath.string() + "'";
        std::cerr << "error: " << message << '\n';
        return finish(1, nullptr, message);
      }
    }
    if (setTrapStream)
      setTrapStream(machine, TrapOutput::receive, &traps);
  }

  if (options.rawConsole)
    enableRawConsoleIfTerminal();

  // A debugged program is driven from the prompt rather than run.
  if (mode == CliMode::Debug) {
    // Who owns the standard streams decides what the program's console can
    // do. Over a pipe the protocol has its own channel, so the streams stay
    // the program's: it writes to the terminal and reads from it, exactly as
    // it does under the prompt. On standard input and output the protocol
    // owns both, so the program's output is relayed as protocol output
    // instead, and its input is closed -- a reader thread would otherwise
    // race the adapter for one handle and take protocol frames for the
    // program's input.
    if (options.debugger.adapterProtocol && options.debugger.adapterPipe.empty()) {
      options.debugger.routeConsoleOutput =
          [&services](auto sink, auto errorSink) {
            services.console.sendErrorTo(std::move(errorSink));
            services.console.sendOutputTo(std::move(sink));
          };
      services.console.closeInput();
    }
    if (!rill_has_feature("debug")) {
      std::cerr << "error: this caldril_host library cannot debug\n";
      return 1;
    }
    const int code = runDebugger(machine, options.debugger);
    if (!options.debugger.adapterPipe.empty() && standardStreamsAreTerminal())
      keepTerminalOpen(services.console);
    return code;
  }

  rill_exit_record exit{};
  exit.struct_size = sizeof(rill_exit_record);
  const int status = options.maxInstructions || options.reportInstructions ||
                             options.reportResources
      ? runCounted(machine, options, beginLimited, exit, count)
      : (rill_machine_run(machine, &exit) == RILL_OK ? 0 : 1);
  if (status == kInstructionBudgetExit)
    return finish(status);
  if (status != 0) {
    constexpr auto message = "the machine failed to run";
    std::cerr << "error: " << message << '\n';
    return finish(1, nullptr, message);
  }
  if (exit.status == RILL_EXIT_TRAPPED) {
    std::cerr << readText([&](char* buf, size_t cap, size_t* len) {
      return rill_exit_report(machine, buf, cap, len);
    });
    traps.printCauses();
  } else if (exit.status == RILL_EXIT_SHUTDOWN) {
    std::cerr << "error: the program was shut down\n";
  }
  if (options.reportInstructions)
    std::cerr << "instructions: " << count << '\n';
  // What the run used, from the Host ABI's accounting verb (ABI 2.2).
  if (options.reportResources) {
    rill_accounting used{};
    used.struct_size = sizeof(used);
    if (rill_machine_accounting(machine, &used) == RILL_OK)
      std::cerr << "resources: steps=" << used.steps << " peak-heap-bytes=" << used.peak_heap_bytes
                << " peak-live-allocations=" << used.peak_live_allocations
                << " native-calls=" << used.native_calls << " peak-call-depth=" << used.peak_call_depth
                << " peak-isolates=" << used.peak_isolates << " peak-fibers=" << used.peak_fibers
                << " peak-queue-capacity=" << used.peak_queue_capacity
                << " peak-inflight-requests=" << used.peak_inflight_requests << '\n';
  }
  if (exit.status != RILL_EXIT_RETURNED)
    return finish(1, &exit);
  if (mode == CliMode::Trace)
    std::cerr << "exit " << exit.value << '\n';
  return finish(exit.value, &exit);
}

}  // namespace caldril::host
