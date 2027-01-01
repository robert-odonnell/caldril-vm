// The browser host (HOST-WASM-STEP).
//
// A page owns its event loop and will not give the machine a thread, so this
// host drives the machine instead of handing it one: it prepares a program,
// and then the page calls step until the drive reports that the program has
// ended. Isolates the machine is given nowhere to run are time-sliced by the
// same drive, so `Iso.spawn` works here as it does under a thread.
//
// It sees the runtime only through the Host ABI and the standard world
// services, exactly as a third-party host would. Nothing in this file reaches
// past caldril/caldril_host.h and caldril/caldril_stdhost.h, except the standard services'
// `--allow` grammar (stdhost/allow.h), which it reads exactly as the
// command-line hosts do (SERVICE-IO-009, HOST-WASM-STEP).
//
// It is a library (the rill_browser_host target) rather than a program:
// caldril-vm.js links it with an empty main, and a module that carries host
// services of its own in C or C++ links it the same way and registers them
// through caldril/caldril_browser_host.h.
//
// A page has neither of the streams a console usually is, so this host takes
// both ends: output collects here until the page drains it, a byte at a time
// as the program wrote it rather than a line at a time, so a prompt with no
// newline after it still reaches the screen; and input is whatever the page
// hands across, which is how a text box becomes standard input.

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <limits>
#include <utility>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <vector>

#include <emscripten/em_js.h>
#include <emscripten/emscripten.h>

#include "caldril/caldril_browser_host.h"
#include "caldril/caldril_native.h"
#include "caldril/caldril_host.h"
#include "caldril/caldril_stdhost.h"
#include "runtime/vm/grants.h"
#include "runtime/vm/load_details.h"
#include "stdhost/allow.h"

// JavaScript owns queued promises; C++ owns every request handle and response
// buffer. No JavaScript exception may cross the wasm boundary.
EM_JS(int, rill_browser_start_service, (uint32_t id, uint32_t kind, uint32_t op,
                                       const uint8_t* bytes, uint32_t len), {
  try {
    Module.rillServiceBridge.start(id, kind, op, HEAPU8.slice(bytes, bytes + len));
    return 0;
  } catch (_) { return 1; }
});
EM_JS(int32_t, rill_browser_poll_service, (uint32_t id), {
  try { return Module.rillServiceBridge.poll(id); } catch (_) { return -3; }
});
EM_JS(int32_t, rill_browser_service_error, (uint32_t id), {
  try { return Module.rillServiceBridge.error(id); } catch (_) { return 2147483647; }
});
EM_JS(int, rill_browser_take_service, (uint32_t id, uint8_t* out), {
  try { HEAPU8.set(Module.rillServiceBridge.take(id), out); return 0; }
  catch (_) { return 1; }
});
EM_JS(void, rill_browser_forget_service, (uint32_t id), {
  try { Module.rillServiceBridge.forget(id); } catch (_) {}
});

namespace {

// The one machine a page drives at a time. A page that wants another runs
// another instance of this module.
rill_machine* machine = nullptr;

// What the program has written and the page has not yet taken. The page
// drains it between steps; `delivered` holds the last drain so that the bytes
// the page is reading are not the bytes a step is still appending to.
enum class OutputStream : int { Stdout = 1, Stderr = 2, Trap = 3 };
struct OutputChunk {
  OutputStream stream;
  std::string bytes;
};
std::deque<OutputChunk> pending;
bool nextTrapStream = false;
std::optional<int64_t> nextWallMs;
std::optional<uint64_t> nextSeed;  // Of the next open's random numbers (TS-TEXT-009)
std::string delivered;

// SERVICE-IO-001(1): preserve stream order when several writes occur in one step.
void appendOutput(OutputStream stream, const char* bytes, size_t len) {
  if (pending.empty() || pending.back().stream != stream)
    pending.push_back({stream, {}});
  pending.back().bytes.append(bytes, len);
}

// What the drive last reported, and what the program left behind.
std::string diagnostic;
std::string loadDetails;
// The Host ABI's fixed allocation-trap report fits in 160 bytes, including
// its terminator. Full reports can also carry a bounded stack and fault notes.
std::array<char, 160> report{};
std::string extendedReport;
uint64_t instructions = 0;
int32_t exitValue = 0;
uint32_t exitStatus = RILL_EXIT_RETURNED;
std::optional<uint32_t> endState;
double idleDeadlineMs = -1;

std::string readText(rill_status (*verb)(const rill_machine*, char*, size_t, size_t*)) {
  size_t len = 0;
  if (verb(machine, nullptr, 0, &len) != RILL_OK && len == 0)
    return {};
  std::string text(len + 1, '\0');
  if (verb(machine, text.data(), text.size(), &len) != RILL_OK)
    return {};
  text.resize(len);
  return text;
}

// spec: VM-GC-003(6), CONTRACT-NATIVES-004(1)
void captureExitReport() {
  size_t len = 0;
  if (rill_exit_report(machine, report.data(), report.size(), &len) != RILL_E_BUFFER_TOO_SMALL)
    return;
  try {
    extendedReport.resize(len + 1);
    if (rill_exit_report(machine, extendedReport.data(), extendedReport.size(), &len) == RILL_OK)
      extendedReport.resize(len);
    else
      extendedReport.clear();
  } catch (const std::bad_alloc&) {
    extendedReport.clear();
    std::snprintf(report.data(), report.size(), "trap report unavailable: allocation failed\n");
  }
}

// Whole file from the Emscripten file system, which the page filled before
// asking for a run.
bool readFile(const std::string& path, std::vector<uint8_t>& out) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (!file)
    return false;
  std::fseek(file, 0, SEEK_END);
  const long size = std::ftell(file);
  std::fseek(file, 0, SEEK_SET);
  if (size < 0) {
    std::fclose(file);
    return false;
  }
  out.resize(static_cast<size_t>(size));
  const size_t read = out.empty() ? 0 : std::fread(out.data(), 1, out.size(), file);
  std::fclose(file);
  return read == out.size();
}

// Defined with the rest of the page-service bridge at the end of this
// namespace; a machine's preparation registers those services and its
// teardown releases them.
bool registerPageServices();
void abandonPageRequests();
bool serviceKindTaken(uint32_t kind);

void destroyMachine() {
  if (machine) {
    abandonPageRequests();
    rill_machine_destroy(machine);
    machine = nullptr;
  }
}

// Load the entry module, then whatever it references, from the module path.
bool loadGraph(const std::string& modulePath, const std::string& moduleDirectory) {
  std::vector<uint8_t> bytes;
  if (!readFile(modulePath, bytes)) {
    diagnostic = "could not read '" + modulePath + "'";
    return false;
  }
  if (rill_machine_load_module(machine, bytes.data(), bytes.size()) != RILL_OK) {
    diagnostic = readText(rill_machine_diagnostic);
    return false;
  }

  // Each pass names one still-missing module. The loop ends when the machine
  // reports none, and a name it cannot find is a diagnostic rather than a
  // silent link failure later.
  for (;;) {
    size_t referrer = 0;
    char name[512];
    size_t len = 0;
    if (rill_machine_unresolved_module(machine, &referrer, name, sizeof(name), &len) !=
        RILL_OK) {
      diagnostic = readText(rill_machine_diagnostic);
      return false;
    }
    if (len == 0)
      return true;

    const std::string reference(name, len);
    const std::string path = moduleDirectory.empty()
        ? reference + ".rmod"
        : moduleDirectory + "/" + reference + ".rmod";
    if (!readFile(path, bytes)) {
      diagnostic = "module not found: " + reference + " (looked in '" + path + "')";
      caldril::vm::LoadDetails details;
      details.stage = "link";
      caldril::vm::setLoadDetails(&details, "module-missing",
          {{"dependency", reference}, {"expected", reference}, {"actual", "missing"}});
      loadDetails = caldril::vm::loadDetailsJson(details, diagnostic);
      return false;
    }
    if (rill_machine_load_module(machine, bytes.data(), bytes.size()) != RILL_OK) {
      diagnostic = readText(rill_machine_diagnostic);
      return false;
    }
  }
}

bool loadModuleFile(const rill_browser_module_file& file) {
  if (!file.label || !*file.label) {
    diagnostic = "module file requires a label";
    return false;
  }
  if (!file.bytes && file.len != 0) {
    diagnostic = "invalid module: missing byte buffer [file '" + std::string(file.label) + "']";
    return false;
  }
  if (rill_machine_load_module_from(machine, file.bytes, file.len, file.label) == RILL_OK)
    return true;
  diagnostic = readText(rill_machine_diagnostic);
  return false;
}

// What the next open grants the root: the `--allow` values given since the last
// open, read with the command-line hosts' grammar and accumulated as repeated
// `--allow` options are (SERVICE-IO-009, HOST-WASM-STEP). An open, and a close, consume them.
std::map<rill_service_kind, uint32_t> allowed;

// Adds one `--allow` value to `allowed`. A value the grammar refuses is a usage
// error, reported in `diagnostic` with the command-line hosts' message.
bool addAllow(const std::string& value) {
  std::string error;
  if (!caldril::host::parseAllow(value, allowed, error)) {
    diagnostic = error;
    return false;
  }
  return true;
}

bool grantAuthority(const std::map<rill_service_kind, uint32_t>& grants) {
  for (const auto& [kind, rights] : grants) {
    if (rill_grant_root(machine, kind, rights) != RILL_OK) {
      diagnostic = "could not grant service kind " + std::to_string(kind);
      return false;
    }
  }
  return true;
}


// ---------------------------------------------------------------------------
// Services a page implements
// ---------------------------------------------------------------------------
//
// A host-defined service (CONTRACT-SERVICE-004) whose implementation is
// JavaScript in the page. The Host ABI already allows this - a vtable and a
// contract are all it asks for - so what this adds is the only part specific
// to a browser: getting from `on_request` to a function on the other side of
// the wasm boundary and back.
//
// Requests are queued and may resolve asynchronously. Completions are drained
// before the next step, never by a promise reentering a running machine.
// The runtime yields its event loop between steps so promises can settle.
//
// The page owns the wire layout. What crosses here is the contract's request
// bytes and its response bytes, and this host interprets neither.


// A service kind the page says it answers, and the contract it promises. The
// contract is the page's; this host only carries it to the machine.
struct PageService {
  uint8_t kind;
  uint32_t contractId;
  uint32_t version;
  uint32_t rightsDomain;
  uint32_t grantedRights = 0;
  std::vector<rill_service_operation> operations;
  std::vector<uint32_t> waiting;
  rill_service_contract contract;
};
std::vector<PageService*> pageServices;

struct PageRequest {
  uint32_t id;
  rill_request* request;
};
std::vector<PageRequest> pageRequests;
uint32_t nextPageRequest = 0;
std::vector<uint8_t> pageAnswer;

void answerFromPage(void*, rill_request* request, const rill_request_info* info) {
  const uint32_t id = ++nextPageRequest;
  if (rill_browser_start_service(id, info->service, info->op, info->bytes,
                                static_cast<uint32_t>(info->len)) != 0) {
    rill_request_complete(request, RILL_COMPLETE_ERROR, 2147483647, nullptr, 0);
    return;
  }
  pageRequests.push_back({id, request});
}

void abandonPageRequests() {
  for (const auto& pendingRequest : pageRequests) {
    rill_browser_forget_service(pendingRequest.id);
    rill_request_complete(pendingRequest.request, RILL_COMPLETE_DROP, 0, nullptr, 0);
  }
  pageRequests.clear();
}

void drainPageRequests() {
  for (size_t i = 0; i < pageRequests.size();) {
    const auto pendingRequest = pageRequests[i];
    const bool canceled = rill_request_is_ended(pendingRequest.request) != 0;
    const int32_t length = canceled ? -3 : rill_browser_poll_service(pendingRequest.id);
    if (length == -1) { ++i; continue; }
    int32_t error = length == -2 ? rill_browser_service_error(pendingRequest.id) : 2147483647;
    if (length >= 0) {
      pageAnswer.resize(static_cast<size_t>(length));
      if (rill_browser_take_service(pendingRequest.id, pageAnswer.data()) == 0)
        error = 0;
    }
    rill_browser_forget_service(pendingRequest.id);
    rill_request_complete(pendingRequest.request,
        error == 0 ? RILL_COMPLETE_RESPONSE : RILL_COMPLETE_ERROR, error,
        error == 0 ? pageAnswer.data() : nullptr,
        error == 0 ? static_cast<size_t>(length) : 0);
    pageRequests.erase(pageRequests.begin() + static_cast<std::ptrdiff_t>(i));
  }
}

// Registers everything the page declared. Called once the machine exists and
// before it begins, because that is when a service may be registered.
bool registerPageServices() {
  for (auto* service : pageServices) {
    service->contract = {};
    service->contract.struct_size = sizeof(rill_service_contract);
    service->contract.contract_id = service->contractId;
    service->contract.version = service->version;
    service->contract.rights_domain = service->rightsDomain;
    service->contract.operation_count =
        static_cast<uint32_t>(service->operations.size());
    service->contract.operations = service->operations.data();
    service->contract.waiting_count = static_cast<uint32_t>(service->waiting.size());
    service->contract.waiting_operations = service->waiting.data();

    rill_service_vtable vtable{};
    vtable.struct_size = sizeof(vtable);
    vtable.on_request = answerFromPage;

    if (rill_service_register_contract(machine, service->kind, &service->contract,
                                       &vtable, nullptr) != RILL_OK) {
      diagnostic = "unable to register a page service";
      return false;
    }
    // Registration declares availability; authority is an explicit run option.
    if (service->grantedRights != 0 &&
        rill_grant_root(machine, static_cast<rill_service_kind>(service->kind),
                        service->grantedRights) != RILL_OK) {
      diagnostic = "unable to grant a page service";
      return false;
    }
  }
  return true;
}

void forgetPageServices() {
  for (auto* service : pageServices)
    delete service;
  pageServices.clear();
}


// ---------------------------------------------------------------------------
// Services this module implements
// ---------------------------------------------------------------------------
//
// A host service written in C or C++ and linked into the same module
// (rill_browser_add_native_service). Nothing crosses the wasm
// boundary: the machine calls the service's vtable directly, as it would in a
// native host, so all this adds is keeping the registration from one machine
// to the next, as the page's declarations are kept.
//
// The machine is handed the service's vtable without its release, because a
// machine is torn down on every open and the registration is not; the
// service's own release runs once, when the page closes the host.

struct NativeService {
  uint8_t kind;
  std::vector<rill_service_operation> operations;
  std::vector<uint32_t> waiting;
  rill_service_contract contract;
  rill_service_vtable vtable;
  void* userdata;
  uint32_t grantedRights;
};
std::vector<std::unique_ptr<NativeService>> nativeServices;

// The exported function the next open runs; empty is main.
std::string entryName;

// The entry's typed result (rill_machine_result), kept past close.
bool exitHasResult = false;
rill_exit_result exitResult{};

// Host native libraries this module implements, kept from one
// machine to the next and registered and granted on each before its entry is
// selected, which is when the machine binds them.

struct NativeLibrary {
  std::string name;
  std::vector<std::string> rights;
  std::vector<const char*> rightPointers;
  std::vector<std::string> interfaceNames;
  std::vector<std::vector<std::string>> symbols;
  std::vector<std::vector<std::string>> slots;
  std::vector<std::vector<rill_native_method>> methods;
  std::vector<rill_native_interface> interfaces;
  rill_native_library library{};
  uint32_t grantedRights = 0;
};
std::vector<std::unique_ptr<NativeLibrary>> nativeLibraries;

bool registerNativeLibraries() {
  for (const auto& native : nativeLibraries) {
    if (rill_native_register(machine, &native->library) != RILL_OK ||
        rill_native_grant(machine, native->name.c_str(), native->grantedRights) != RILL_OK) {
      diagnostic = "unable to register native library " + native->name;
      return false;
    }
  }
  return true;
}

bool serviceKindTaken(uint32_t kind) {
  for (const auto* service : pageServices)
    if (service->kind == kind)
      return true;
  for (const auto& service : nativeServices)
    if (service->kind == kind)
      return true;
  return false;
}

bool registerNativeServices() {
  for (const auto& service : nativeServices) {
    rill_service_vtable vtable = service->vtable;
    vtable.release = nullptr;
    if (rill_service_register_contract(machine, service->kind, &service->contract,
                                       &vtable, service->userdata) != RILL_OK) {
      diagnostic = "unable to register native service " + std::to_string(service->kind);
      return false;
    }
    if (service->grantedRights != 0 &&
        rill_grant_root(machine, static_cast<rill_service_kind>(service->kind),
                        service->grantedRights) != RILL_OK) {
      diagnostic = "unable to grant native service " + std::to_string(service->kind);
      return false;
    }
  }
  return true;
}

void forgetNativeServices() {
  // Taken out of the list first, so a release that reaches back into this
  // host finds nothing half-forgotten.
  auto services = std::move(nativeServices);
  nativeServices.clear();
  for (const auto& service : services)
    if (service->vtable.release)
      service->vtable.release(service->userdata);
}

// Prepare a program. `allow` is one more `--allow` value, or empty for none.
// Returns 0 on success; 2 when `allow` is a usage error, which is found before
// the module is read, as the command-line hosts read their options first; and
// 1 for any other failure. The reason is in rill_browser_diagnostic.
int openProgram(const char* allow, const char* limit, bool hasEntry, const auto& load) {
  destroyMachine();
  const auto trapStream = std::exchange(nextTrapStream, false);
  const auto wallMs = std::exchange(nextWallMs, std::nullopt);
  const auto seed = std::exchange(nextSeed, std::nullopt);
  diagnostic.clear();
  loadDetails.clear();
  report[0] = '\0';
  extendedReport.clear();
  pending.clear();
  delivered.clear();
  endState.reset();
  exitHasResult = false;
  exitResult = rill_exit_result{};
  instructions = 0;
  exitValue = 0;
  exitStatus = RILL_EXIT_RETURNED;

  const bool usable = !(allow && *allow) || addAllow(allow);
  // This open consumes the values given for it, whatever becomes of it.
  const auto grants = std::move(allowed);
  allowed.clear();
  if (!usable)
    return 2;

  std::optional<uint64_t> maxUnits;
  if (limit && *limit) {
    uint64_t units = 0;
    const auto* end = limit + std::char_traits<char>::length(limit);
    const auto parsed = std::from_chars(limit, end, units);
    if (parsed.ec != std::errc{} || parsed.ptr != end) {
      diagnostic = "invalid instruction limit";
      return 2;
    }
    maxUnits = units;
  }

  if (!hasEntry)
    return 1;
  const auto abi = rill_abi_version();
  if ((abi >> 16) != RILL_ABI_VERSION_MAJOR) {
    diagnostic = "caldril_host ABI version mismatch";
    return 1;
  }
  if (!rill_has_feature("step")) {
    diagnostic = "this caldril_host cannot be driven a step at a time";
    return 1;
  }

  rill_machine_options options{};
  options.struct_size = sizeof(options);
  if (rill_machine_create(&options, &machine) != RILL_OK) {
    diagnostic = "unable to create a machine";
    return 1;
  }

  if (!load()) {
    if (loadDetails.empty())
      loadDetails = readText(rill_machine_load_details);
    destroyMachine();
    return 1;
  }
  if (!registerNativeLibraries()) {
    destroyMachine();
    return 1;
  }
  const auto selection = rill_machine_select_entry(machine, entryName.empty() ? nullptr : entryName.c_str());
  if (selection != RILL_OK) {
    diagnostic = readText(rill_machine_diagnostic);
    loadDetails = readText(rill_machine_load_details);
    destroyMachine();
    return 1;
  }

  if (trapStream) {
    // CONTRACT-HOST-015(1),(3): preserve record boundaries and their order
    // relative to console chunks. JavaScript calls the page between steps.
    rill_machine_set_trap_stream(machine, [](void*, const char* bytes, size_t len) {
      pending.push_back({OutputStream::Trap, std::string(bytes, len)});
    }, nullptr);
  }

  // The page has no terminal, so the console's output is collected for it to
  // draw and its input is whatever the page hands over.
  rill_stdhost_console_options console{};
  console.struct_size = sizeof(console);
  console.write = [](void*, const char* bytes, size_t len) {
    appendOutput(OutputStream::Stdout, bytes, len);
  };
  // SERVICE-IO-001(1): the page drains stderr independently of stdout.
  console.write_error = [](void*, const char* bytes, size_t len) {
    appendOutput(OutputStream::Stderr, bytes, len);
  };
  if (rill_stdhost_register_console(machine, &console) != RILL_OK ||
      rill_stdhost_register_file_system(machine) != RILL_OK ||
      (wallMs ? rill_stdhost_register_fixed_clock(machine, *wallMs)
              : rill_stdhost_register_clock(machine)) != RILL_OK ||
      rill_stdhost_register_args(machine, 0, nullptr) != RILL_OK) {
    diagnostic = "unable to register the standard services";
    destroyMachine();
    return 1;
  }

  if (rill_stdhost_console_take_input(machine) != RILL_OK) {
    diagnostic = "unable to take the console's input";
    destroyMachine();
    return 1;
  }

  if (!registerPageServices() || !registerNativeServices()) {
    destroyMachine();
    return 1;
  }

  if (!grantAuthority(grants)) {
    destroyMachine();
    return 1;
  }
  if (seed)
    rill_machine_seed_random(machine, *seed);

  const auto begun = maxUnits ? rill_machine_begin_with_step_limit(machine, *maxUnits)
                              : rill_machine_begin(machine);
  if (begun != RILL_OK) {
    diagnostic = readText(rill_machine_diagnostic);
    loadDetails = readText(rill_machine_load_details);
    destroyMachine();
    return 1;
  }
  return 0;
}

} // namespace

extern "C" {

// Adds one `--allow` value (SERVICE-IO-009) to what the next open grants. Values
// accumulate as repeated `--allow` options do. Returns 0, or 2 for a value the
// grammar refuses, a usage error whose message is in rill_browser_diagnostic.
EMSCRIPTEN_KEEPALIVE
int rill_browser_allow(const char* value) {
  return addAllow(value ? value : "") ? 0 : 2;
}

EMSCRIPTEN_KEEPALIVE
int rill_browser_open_counted(const char* modulePath, const char* moduleDirectory,
                              const char* allow, const char* limit) {
  return openProgram(allow, limit, modulePath != nullptr, [&] {
    return loadGraph(modulePath, moduleDirectory ? moduleDirectory : std::string());
  });
}

EMSCRIPTEN_KEEPALIVE
int rill_browser_open_files(const rill_browser_module_file* entry,
                            const rill_browser_module_file* modules, size_t count,
                            const char* allow, const char* limit) {
  return openProgram(allow, limit, entry != nullptr, [&] {
    if (!modules && count != 0) {
      diagnostic = "invalid module file list";
      return false;
    }
    if (!loadModuleFile(*entry))
      return false;
    for (size_t index = 0; index < count; ++index) {
      if (!loadModuleFile(modules[index]))
        return false;
    }
    return true;
  });
}

EMSCRIPTEN_KEEPALIVE
int rill_browser_open(const char* modulePath, const char* moduleDirectory, const char* allow) {
  return rill_browser_open_counted(modulePath, moduleDirectory, allow, nullptr);
}


// spec: INTRINSIC-004(4)
EMSCRIPTEN_KEEPALIVE
const rill_machine* rill_browser_current_machine() {
  return machine;
}

// Declares a service the page answers. Called before rill_browser_open,
// because a service is registered with a machine that has not yet begun.
// `operations` is a flat array of (op, rights) pairs, which is what crosses
// from JS most simply.
EMSCRIPTEN_KEEPALIVE
int rill_browser_declare_service(uint32_t kind, uint32_t contractId, uint32_t version,
                                 uint32_t rightsDomain, const uint32_t* operations,
                                 uint32_t operationCount) {
  if (kind == 0 || kind > 255) {
    diagnostic = "a service kind is 1 to 255";
    return 1;
  }
  // CONTRACT-DISCIPLINE-004(2): the retired kind cannot be declared.
  if (!caldril::vm::serviceKindFromInt(static_cast<int32_t>(kind))) {
    diagnostic = "unknown service kind";
    return 1;
  }

  if (machine || (operationCount != 0 && operations == nullptr)) {
    diagnostic = "declare services before opening a machine";
    return 1;
  }
  if (serviceKindTaken(kind)) {
    diagnostic = "duplicate page service kind";
    return 1;
  }
  auto* service = new PageService();
  service->kind = static_cast<uint8_t>(kind);
  service->contractId = contractId;
  service->version = version;
  service->rightsDomain = rightsDomain;
  service->operations.reserve(operationCount);
  for (uint32_t i = 0; i < operationCount; ++i)
    service->operations.push_back({operations[i * 2], operations[i * 2 + 1]});
  pageServices.push_back(service);
  return 0;
}

// Declares that a declared page service's operation waits: other fibers run
// until the page answers it (CONTRACT-SERVICE-004(15)).
EMSCRIPTEN_KEEPALIVE
int rill_browser_declare_waiting_operation(uint32_t kind, uint32_t op) {
  const auto service = std::find_if(pageServices.begin(), pageServices.end(),
                                    [kind](const auto* entry) { return entry->kind == kind; });
  if (machine || service == pageServices.end()) {
    diagnostic = "declare a waiting operation after its service and before opening a machine";
    return 1;
  }
  (*service)->waiting.push_back(op);
  return 0;
}

// A service implemented in this module (caldril/caldril_browser_host.h). Called
// from C or C++ before rill_browser_open; not exported to JavaScript, which
// cannot supply a vtable.
int rill_browser_add_native_service(uint8_t kind, const rill_service_contract* contract,
                                    const rill_service_vtable* vtable, void* userdata,
                                    uint32_t grantedRights) {
  if (machine) {
    diagnostic = "add native services before opening a machine";
    return 1;
  }
  if (kind == 0) {
    diagnostic = "a service kind is 1 to 255";
    return 1;
  }
  // CONTRACT-DISCIPLINE-004(2): the retired kind cannot be declared.
  if (!caldril::vm::serviceKindFromInt(static_cast<int32_t>(kind))) {
    diagnostic = "unknown service kind";
    return 1;
  }
  if (!vtable || vtable->struct_size < sizeof(rill_service_vtable) || !vtable->on_request) {
    diagnostic = "a native service needs a vtable with on_request";
    return 1;
  }
  constexpr auto shortContract = offsetof(rill_service_contract, waiting_count);
  const bool listsWaiting = contract && contract->struct_size >= sizeof(rill_service_contract);
  if (!contract || (!listsWaiting && contract->struct_size != shortContract) ||
      contract->operation_count == 0 || !contract->operations ||
      (listsWaiting && contract->waiting_count != 0 && !contract->waiting_operations)) {
    diagnostic = "a native service needs a contract with operations";
    return 1;
  }
  if ((grantedRights & ~contract->rights_domain) != 0) {
    diagnostic = "native service grant exceeds its rights domain";
    return 1;
  }
  if (serviceKindTaken(kind)) {
    diagnostic = "duplicate service kind " + std::to_string(kind);
    return 1;
  }

  auto service = std::make_unique<NativeService>();
  service->kind = kind;
  service->operations.assign(contract->operations,
                             contract->operations + contract->operation_count);
  // The caller may be using the ABI 4.2 layout, which ends before the list.
  service->contract = {};
  std::memcpy(&service->contract, contract, shortContract);
  service->contract.struct_size = shortContract;
  service->contract.operations = service->operations.data();
  if (listsWaiting) {
    if (contract->waiting_count != 0)
      service->waiting.assign(contract->waiting_operations,
                              contract->waiting_operations + contract->waiting_count);
    service->contract.struct_size = sizeof(rill_service_contract);
    service->contract.waiting_count = contract->waiting_count;
    service->contract.waiting_operations = service->waiting.data();
  }
  service->vtable = rill_service_vtable{};
  service->vtable.struct_size = sizeof(rill_service_vtable);
  service->vtable.on_request = vtable->on_request;
  service->vtable.on_cancel = vtable->on_cancel;
  service->vtable.on_discarded = vtable->on_discarded;
  service->vtable.release = vtable->release;
  service->userdata = userdata;
  service->grantedRights = grantedRights;
  nativeServices.push_back(std::move(service));
  return 0;
}

void rill_browser_set_entry(const char* name) {
  entryName = name ? name : "";
}

int rill_browser_exit_result(rill_exit_result* out) {
  if (!exitHasResult || !out || out->struct_size < sizeof(rill_exit_result))
    return 1;
  const auto size = out->struct_size;
  *out = exitResult;
  out->struct_size = size;
  return 0;
}

int rill_browser_add_native_library(const rill_native_library* library, uint32_t grantedRights) {
  if (machine) {
    diagnostic = "add native libraries before opening a machine";
    return 1;
  }
  if (!library || library->struct_size < offsetof(rill_native_library, isolate_open) || !library->name) {
    diagnostic = "a native library needs a name";
    return 1;
  }
  auto copy = std::make_unique<NativeLibrary>();
  copy->name = library->name;
  for (size_t i = 0; i < library->right_count; ++i)
    copy->rights.emplace_back(library->rights[i] ? library->rights[i] : "");
  for (const auto& right : copy->rights)
    copy->rightPointers.push_back(right.c_str());
  const auto count = library->interface_count;
  copy->interfaceNames.resize(count);
  copy->symbols.resize(count);
  copy->slots.resize(count);
  copy->methods.resize(count);
  copy->interfaces.resize(count);
  for (size_t i = 0; i < count; ++i) {
    const auto& source = library->interfaces[i];
    copy->interfaceNames[i] = source.name ? source.name : "";
    for (size_t m = 0; m < source.method_count; ++m) {
      copy->symbols[i].emplace_back(source.methods[m].symbol ? source.methods[m].symbol : "");
      copy->slots[i].emplace_back(source.methods[m].slots ? source.methods[m].slots : "");
    }
    for (size_t m = 0; m < source.method_count; ++m) {
      auto method = source.methods[m];
      method.symbol = copy->symbols[i][m].c_str();
      method.slots = source.methods[m].slots ? copy->slots[i][m].c_str() : nullptr;
      copy->methods[i].push_back(method);
    }
    copy->interfaces[i] = source;
    copy->interfaces[i].name = copy->interfaceNames[i].c_str();
    copy->interfaces[i].methods = copy->methods[i].data();
  }
  // The caller may be using the ABI 3.0 library layout.
  std::memcpy(&copy->library, library, offsetof(rill_native_library, isolate_open));
  if (library->struct_size >= offsetof(rill_native_library, isolate_open) + sizeof(library->isolate_open))
    copy->library.isolate_open = library->isolate_open;
  if (library->struct_size >= offsetof(rill_native_library, isolate_close) + sizeof(library->isolate_close))
    copy->library.isolate_close = library->isolate_close;
  if (library->struct_size >= offsetof(rill_native_library, isolate_finalize) + sizeof(library->isolate_finalize))
    copy->library.isolate_finalize = library->isolate_finalize;
  copy->library.struct_size = sizeof(rill_native_library);
  copy->library.name = copy->name.c_str();
  copy->library.rights = copy->rightPointers.data();
  copy->library.interfaces = copy->interfaces.data();
  copy->grantedRights = grantedRights;
  nativeLibraries.push_back(std::move(copy));
  return 0;
}

void rill_browser_set_diagnostic(const char* text) {
  diagnostic = text ? text : "";
}

// Explicit authority for one declared page service, set before open().
EMSCRIPTEN_KEEPALIVE
int rill_browser_grant_service(uint32_t kind, uint32_t rights) {
  if (machine) return 1;
  for (auto* service : pageServices) {
    if (service->kind != kind) continue;
    if ((rights & ~service->rightsDomain) != 0) {
      diagnostic = "page service grant exceeds its rights domain";
      return 1;
    }
    service->grantedRights = rights;
    return 0;
  }
  diagnostic = "page service was not declared";
  return 1;
}

} // extern "C"

namespace {

// A step of `budget` units, or with none a poll (HOST-STEP-002): the poll
// delivers what parked instructions are owed without starting a new one.
// spec: HOST-STEP-001(4)
int advance(std::optional<uint32_t> budget) {
  if (!machine)
    return RILL_DRIVE_EXITED;
  if (endState)
    return static_cast<int>(*endState);

  drainPageRequests();
  rill_drive_result drive{};
  drive.struct_size = sizeof(drive);
  const auto status = budget ? rill_machine_step(machine, *budget, &drive)
                             : rill_machine_poll(machine, &drive);
  if (status != RILL_OK) {
    diagnostic = "the machine failed to step";
    endState = RILL_DRIVE_EXITED;
    return RILL_DRIVE_EXITED;
  }
  instructions += std::min(drive.steps_used, std::numeric_limits<uint64_t>::max() - instructions);
  idleDeadlineMs = static_cast<double>(drive.deadline_ms);

  if (drive.state == RILL_DRIVE_EXITED || drive.state == RILL_DRIVE_EXHAUSTED) {
    endState = drive.state;
    rill_exit_record exit{};
    exit.struct_size = sizeof(exit);
    if (rill_machine_exit(machine, &exit) == RILL_OK) {
      exitStatus = exit.status;
      exitValue = exit.value;
      exitResult = rill_exit_result{};
      exitResult.struct_size = sizeof(exitResult);
      exitHasResult = rill_machine_result(machine, &exitResult) == RILL_OK;
      if (exit.status == RILL_EXIT_TRAPPED)
        captureExitReport();
    }
  }
  return static_cast<int>(drive.state);
}

} // namespace

extern "C" {

// Advance by at most `budget` units (HOST-STEP-002). Returns the drive
// state; when it is IDLE, rill_browser_deadline_ms says how long the page may
// wait before there is any point asking again.
EMSCRIPTEN_KEEPALIVE
int rill_browser_step(uint32_t budget) {
  return advance(budget);
}

// Poll without starting an instruction, as caldril-run does once its count has
// reached its limit (VM-DIAG-014(3)): a completion the program is owed is
// delivered and charged, so both count the same.
EMSCRIPTEN_KEEPALIVE
int rill_browser_poll(void) {
  return advance(std::nullopt);
}

EMSCRIPTEN_KEEPALIVE
void rill_browser_enable_trap_stream() { nextTrapStream = true; }

EMSCRIPTEN_KEEPALIVE
void rill_browser_fix_wall_ms(uint32_t high, uint32_t low) {
  nextWallMs = static_cast<int64_t>(uint64_t{high} << 32 | low);
}

EMSCRIPTEN_KEEPALIVE
void rill_browser_seed_random(uint32_t high, uint32_t low) {
  nextSeed = uint64_t{high} << 32 | low;
}

// Take what the program has written since the last call. The page reads
// `rill_browser_output_length` bytes from `rill_browser_output_data`, which
// stay put until it takes the next lot. Bytes rather than a string, because a
// console writes bytes: a page that decodes them as it goes can be handed the
// halves of one character in two drains and still draw it once.
EMSCRIPTEN_KEEPALIVE
void rill_browser_take_output() {
  // The original API collects stdout. Its callers receive stderr on fd 2.
  delivered.clear();
  for (const auto& chunk : pending) {
    if (chunk.stream == OutputStream::Stderr)
      std::fwrite(chunk.bytes.data(), 1, chunk.bytes.size(), stderr);
    else if (chunk.stream == OutputStream::Stdout)
      delivered.append(chunk.bytes);
  }
  pending.clear();
}

EMSCRIPTEN_KEEPALIVE
int rill_browser_take_console_chunk() {
  if (pending.empty())
    return 0;
  const auto stream = static_cast<int>(pending.front().stream);
  delivered.swap(pending.front().bytes);
  pending.pop_front();
  return stream;
}

EMSCRIPTEN_KEEPALIVE
const char* rill_browser_output_data() { return delivered.data(); }

EMSCRIPTEN_KEEPALIVE
size_t rill_browser_output_length() { return delivered.size(); }

// Hand the program input, as a terminal would have. The page calls this when
// someone types: what a line-reading program waits for is a trailing newline,
// so the page sends one.
EMSCRIPTEN_KEEPALIVE
int rill_browser_push_input(const char* bytes, int len) {
  if (!machine || len < 0)
    return 1;
  return rill_stdhost_console_push_input(
             machine, bytes, static_cast<size_t>(len), 0) == RILL_OK
      ? 0
      : 1;
}

// Say that is the last of the input, which is what a program polling for a
// line sees as end of input rather than as nothing yet.
EMSCRIPTEN_KEEPALIVE
int rill_browser_end_input() {
  if (!machine)
    return 1;
  return rill_stdhost_console_push_input(machine, nullptr, 0, 1) == RILL_OK ? 0 : 1;
}

// How long the page may wait after a step reported IDLE. -1 means the
// machine named no deadline.
EMSCRIPTEN_KEEPALIVE
double rill_browser_deadline_ms() { return idleDeadlineMs; }

// Decimal text preserves the full counter across JavaScript's number boundary.
EMSCRIPTEN_KEEPALIVE
const char* rill_browser_instructions() {
  static char text[std::numeric_limits<uint64_t>::digits10 + 2];
  const auto end = std::to_chars(text, text + sizeof(text) - 1, instructions).ptr;
  *end = '\0';
  return text;
}

// The program's exit code, once a step has reported that it ended. A trapped
// or shut-down program reports 1, as the command-line hosts do.
EMSCRIPTEN_KEEPALIVE
int rill_browser_exit_code() {
  if (endState == RILL_DRIVE_EXHAUSTED)
    return 3;
  if (exitStatus == RILL_EXIT_TRAPPED || exitStatus == RILL_EXIT_SHUTDOWN)
    return 1;
  return exitValue;
}

// The trap report, or "" when the program returned.
EMSCRIPTEN_KEEPALIVE
const char* rill_browser_report() {
  return extendedReport.empty() ? report.data() : extendedReport.c_str();
}

EMSCRIPTEN_KEEPALIVE
const char* rill_browser_trap_details() {
  static std::array<char, RILL_TRAP_DETAILS_MAX_BYTES + 1> details{};
  if (!machine || exitStatus != RILL_EXIT_TRAPPED)
    return "";
  const auto abi = rill_abi_version();
  if ((abi >> 16) != RILL_ABI_VERSION_MAJOR ||
      !rill_has_feature("trap-details"))
    return "";
  size_t size = 0;
  return rill_exit_trap_details(machine, details.data(), details.size(), &size) == RILL_OK
      ? details.data() : "";
}

// Why open() refused, when it did.
EMSCRIPTEN_KEEPALIVE
const char* rill_browser_diagnostic() { return diagnostic.c_str(); }

// CONTRACT-HOST-004(2)
EMSCRIPTEN_KEEPALIVE
const char* rill_browser_load_details() { return loadDetails.c_str(); }

// Cancel a running program cooperatively; the next step reports its end.
EMSCRIPTEN_KEEPALIVE
void rill_browser_request_shutdown() {
  if (machine)
    rill_machine_request_shutdown(machine);
}

EMSCRIPTEN_KEEPALIVE
void rill_browser_close() {
  destroyMachine();
  // Values given for an open that never came are not carried into the next.
  allowed.clear();
  // The page declares its services before a program is opened, and opening one
  // tears down whatever machine was there first - so the declarations outlive a
  // machine deliberately, and are released only when the page is done.
  forgetPageServices();
  // So are the module's own services, whose release runs here and only here.
  forgetNativeServices();
  nativeLibraries.clear();
}

} // extern "C"
