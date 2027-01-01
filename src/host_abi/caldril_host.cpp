// Caldril Host ABI - Implementation
//
// Wraps the VM's C++ embedding interfaces (module loading, VmConfig, VmHost,
// ServiceDirectory) behind the C verbs of caldril/caldril_host.h. Every entry point
// catches C++ exceptions and reports RILL_E_INTERNAL, so none crosses the
// boundary (CONTRACT-HOST-004).

#include "caldril/caldril_host.h"
#include "caldril/caldril_native.h"
#include "host_abi/caldril_host_internal.h"
#include "runtime/vm/natives/natives.h"
#include "runtime/vm/floating_point.h"

#include "runtime/vm/isolate/execution_context.h"
#include "runtime/vm/services/reserved_contracts.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "runtime/vm/grants.h"
#include "runtime/vm/intrinsic_grants.h"
#include "runtime/vm/image_context.h"
#include "runtime/vm/module_format.h"
#include "runtime/vm/module_loader.h"
#include "runtime/vm/services/world_service.h"
#include "runtime/vm/shutdown.h"
#include "runtime/vm/vm_disasm.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/module_initialization.h"
#include "runtime/vm/vm_opcodes.h"
#include "runtime/vm/vm_traps.h"
#include "tools/tool_support.h"

namespace {

using namespace caldril;

class HostServiceAdapter;
class HostVtableExecutionContexts;

}  // namespace

// A request handle the host holds until it completes it. The handle owns
// itself through `self`; completion drops that reference, and on_cancel keeps
// a temporary one so the handle outlives the callback.
struct rill_request {
  std::shared_ptr<vm::ServiceCall> call;
  std::shared_ptr<HostServiceAdapter> adapter;
  std::shared_ptr<rill_request> self;
  std::atomic<bool> completed{false};
};

namespace {

rill_status copyText(std::string_view text, char* buf, size_t cap, size_t* len) {
  if (!len)
    return RILL_E_INVALID_ARGUMENT;
  *len = text.size();
  if (cap <= text.size())
    return RILL_E_BUFFER_TOO_SMALL;
  if (!buf)
    return RILL_E_INVALID_ARGUMENT;
  // An empty view may hold no pointer at all, and memcpy from null is
  // undefined even for no bytes.
  if (!text.empty())
    std::memcpy(buf, text.data(), text.size());
  buf[text.size()] = '\0';
  return RILL_OK;
}

rill_request_info describe(const vm::ServiceRequest& request) {
  rill_request_info info{};
  info.struct_size = sizeof(rill_request_info);
  info.service = static_cast<uint32_t>(request.service);
  info.op = request.op;
  info.rights = request.rights;
  info.client = request.client;
  info.bytes = request.bytes.data();
  info.len = request.bytes.size();
  info.deadline_ms = -1;
  if (request.deadline) {
    const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
        *request.deadline - std::chrono::steady_clock::now());
    info.deadline_ms = left.count() < 0 ? 0 : left.count();
  }
  return info;
}

// A host service registered through the C vtable.
class HostServiceAdapter final
    : public vm::WorldService,
      public std::enable_shared_from_this<HostServiceAdapter> {
public:
  HostServiceAdapter(const rill_service_vtable& vtable, void* userdata)
      : vtable_(vtable), userdata_(userdata) {}

  ~HostServiceAdapter() override {
    if (ownsUserdata_ && vtable_.release) {
      vm::HostRounding hostRounding;
      vtable_.release(userdata_);
    }
  }

  void takeUserdataOwnership() noexcept { ownsUserdata_ = true; }

  void onRequest(std::shared_ptr<vm::ServiceCall> call) override {
    auto request = std::make_shared<rill_request>();
    request->call = std::move(call);
    request->adapter = shared_from_this();
    request->self = request;
    const auto* key = &request->call->request();
    {
      std::lock_guard<std::mutex> lock(mu_);
      live_[key] = request;
    }
    const auto info = describe(*key);
    vtable_.on_request(userdata_, request.get(), &info);
  }

  void onCancel(const vm::ServiceRequest& ended) override {
    if (!vtable_.on_cancel)
      return;
    std::shared_ptr<rill_request> request;
    {
      std::lock_guard<std::mutex> lock(mu_);
      if (const auto found = live_.find(&ended); found != live_.end())
        request = found->second.lock();
    }
    if (request && !request->completed.load(std::memory_order_acquire))
      vtable_.on_cancel(userdata_, request.get());
  }

  void onDiscarded(const vm::ServiceRequest& request,
                   const std::vector<uint8_t>& response) override {
    if (!vtable_.on_discarded)
      return;
    const auto info = describe(request);
    vtable_.on_discarded(userdata_, &info, response.data(), response.size());
  }

  void forget(const vm::ServiceRequest& request) {
    std::lock_guard<std::mutex> lock(mu_);
    live_.erase(&request);
  }

private:
  bool ownsUserdata_ = false;
  rill_service_vtable vtable_;
  void* userdata_;
  std::mutex mu_;
  std::unordered_map<const vm::ServiceRequest*, std::weak_ptr<rill_request>> live_;
};

enum class Phase { Loading, Ready, Running, Debugging, Stepping, Frozen, Paused, Done, Preparing, Failed };

}  // namespace

// Mutable only while loading. All execution paths hold it through a const
// shared pointer after entry selection, including machines of a rill_program.
struct ProgramData {
  std::vector<std::string> moduleNames;
  std::vector<std::string> moduleOrigins;
  std::vector<std::array<uint8_t, 32>> moduleByteDigests;
  std::vector<std::vector<std::string>> moduleReferences;
  std::shared_ptr<const vm::NativeRegistrations> registrations;
  vm::NativeDirectory nativeDefaults;
  tools::ModuleGraph graph;
  vm::FuncRef entry;
  bool entryReturnsReference = false;
  std::string entryName;
};

struct rill_machine {
  Phase phase = Phase::Loading;
  vm::VmConfig config;
  std::string diagnostic;
  vm::LoadDetails loadDetails;
  std::string loadMessage;

  void publishLoadFailure(std::string_view stage) {
    loadDetails.stage = stage;
    loadMessage = diagnostic;
  }

  // Each module as it was read from the bytes that were hashed. The linker
  // takes these, and nothing reads a module's bytes a second time.
  std::vector<vm::ModuleImage> moduleImages;
  std::shared_ptr<vm::NativeRegistrations> registrations;
  std::shared_ptr<ProgramData> loading;
  std::shared_ptr<const ProgramData> program;
  bool fromProgram = false;

  const ProgramData& data() const { return program ? *program : *loading; }

  std::shared_ptr<vm::ServiceDirectory> services = std::make_shared<vm::ServiceDirectory>();
  // Host natives: registered libraries and their grants.
  std::shared_ptr<vm::NativeDirectory> natives = std::make_shared<vm::NativeDirectory>();
  vm::NativeCallSequence nativeCalls;
  std::array<bool, vm::kServiceKindCount> registered{};
  std::array<uint32_t, vm::kServiceKindCount> grants{};
  std::shared_ptr<vm::ShutdownSignal> shutdown = std::make_shared<vm::ShutdownSignal>();

  rill_trace_fn trace = nullptr;
  void* traceUserdata = nullptr;

  // CONTRACT-HOST-015(6): the session joins all workers before these die.
  std::mutex trapStreamMutex;
  rill_trap_stream_fn trapWriter = nullptr;
  void* trapStreamUserdata = nullptr;

  // Debugging, and the host-driven step profile: the driven session, and
  // whether it has reported its end.
  std::optional<vm::VmSession> session;
  bool debugExited = false;

  bool stepped = false;
  bool exhaustionReported = false;
  bool driveResultCollected = false;
  uint64_t stepsTaken = 0;
  bool deferred = false;
  bool lastBlocked = false;
  bool lastIdle = false;
  uint64_t stepLimit = 0;
  uint64_t requestId = 1;
  std::vector<uint8_t> snapshot;

  // Where this machine's isolates run. Null until a drive starts, which is
  // what decides the default: a thread each under run, machine-driven under
  // step (HOST-WASM-STEP).
  std::shared_ptr<HostVtableExecutionContexts> contexts;

  vm::VmExecResult result;
};

// The preparation view also provides the existing rill_machine witness
// queries to the native bind callbacks. It is never driven.
struct rill_program {
  std::unique_ptr<rill_machine> builder;
};

vm::NativeCallSequence& caldril::host::nativeCallSequence(rill_machine& machine) noexcept {
  return machine.nativeCalls;
}

namespace {

std::unique_ptr<rill_machine> makeLoadingMachine(const rill_machine_options* options) {
  auto machine = std::make_unique<rill_machine>();
  machine->loading = std::make_shared<ProgramData>();
  machine->registrations = std::make_shared<vm::NativeRegistrations>();
  if (options && options->gc_alloc_threshold != 0)
    machine->config.gcAllocThreshold = options->gc_alloc_threshold;
  return machine;
}

// spec: CONTRACT-NATIVES-004(7)
rill_status admitMachine(std::unique_ptr<rill_machine> machine, rill_machine** out) {
  machine->nativeCalls.generation = vm::nextNativeMachineGeneration();
  if (!machine->nativeCalls.generation)
    return RILL_E_STATE;
  *out = machine.release();
  return RILL_OK;
}

// A host's own contexts, reached through the C vtable it registered.
//
// The runtime hands out a std::function; the vtable takes a plain function
// pointer and a void*, so the call is heap-allocated for the crossing and
// freed by whichever side ends up owning it.
class HostVtableExecutionContexts final : public vm::IExecutionContexts {
public:
  HostVtableExecutionContexts(rill_context_vtable vtable,
                              rill_context_step_share_fn selectShare, void* userdata)
      : vtable(vtable), selectShare(selectShare), userdata(userdata) {}

  bool hasShareSelector() const { return selectShare != nullptr; }

  vm::ContextStart start(vm::IsolateId isolate, std::function<void()> body) override {
    if (!vtable.start)
      return vm::ContextStart::Refused;
    auto* call = new std::function<void()>(std::move(body));
    vm::HostRounding hostRounding;
    const auto answer = vtable.start(
        userdata,
        static_cast<uint32_t>(isolate),
        [](void* arg) {
          std::unique_ptr<std::function<void()>> owned(
              static_cast<std::function<void()>*>(arg));
          (*owned)();
        },
        call);
    if (answer == RILL_CONTEXT_STARTED)
      return vm::ContextStart::Started;
    // The context never runs, so this side still owns the call.
    delete call;
    return answer == RILL_CONTEXT_DEFERRED ? vm::ContextStart::Deferred
                                           : vm::ContextStart::Refused;
  }

  void reclaim(vm::IsolateId isolate) override {
    if (vtable.reclaim) {
      vm::HostRounding hostRounding;
      vtable.reclaim(userdata, static_cast<uint32_t>(isolate));
    }
  }

  vm::ContextStart planStepShare(vm::IsolateId isolate, uint64_t& units) override {
    if (!selectShare)
      return vm::ContextStart::Refused;
    vm::HostRounding hostRounding;
    switch (selectShare(userdata, static_cast<uint32_t>(isolate), &units)) {
      case RILL_CONTEXT_STARTED: return vm::ContextStart::Started;
      case RILL_CONTEXT_DEFERRED: return vm::ContextStart::Deferred;
      default: return vm::ContextStart::Refused;
    }
  }

private:
  rill_context_vtable vtable{};
  rill_context_step_share_fn selectShare;
  void* userdata = nullptr;
};

// Run `body`, turning any escaping exception into RILL_E_INTERNAL.
template <typename Body>
rill_status guarded(Body&& body) noexcept {
  try {
    return body();
  } catch (...) {
    return RILL_E_INTERNAL;
  }
}

std::optional<vm::ServiceKind> serviceKind(rill_service_kind kind) {
  return vm::serviceKindFromInt(static_cast<int32_t>(kind));
}


std::string_view stringAt(const vm::ModuleImage& image, uint32_t sid) {
  return sid < image.stringPool.size() ? std::string_view(image.stringPool[sid])
                                       : std::string_view{};
}

// Everything a machine fixes before it starts may still be set while it is
// loading or ready, and never once it is running, debugging, or done.
bool beforeRun(Phase phase) { return phase == Phase::Loading || phase == Phase::Ready; }

const vm::ModuleImage* imageAt(const rill_machine* machine, uint32_t moduleIndex) {
  if (!machine)
    return nullptr;
  const auto& modules = machine->data().graph.loadResult.program.modules;
  if (moduleIndex >= modules.size())
    return nullptr;
  return modules[moduleIndex].image;
}

const vm::VmFunction* functionAt(const rill_machine* machine, uint32_t moduleIndex,
                                 uint32_t functionIndex) {
  const auto* image = imageAt(machine, moduleIndex);
  if (!image || functionIndex >= image->functions.size())
    return nullptr;
  return &image->functions[functionIndex];
}

// Fill a caller's slot struct, keeping the size it declared.
void fillSlot(rill_debug_slot& out, const vm::VmSlotValue& value) {
  const auto size = out.struct_size;
  out = rill_debug_slot{};
  out.struct_size = size;
  out.value_type = static_cast<uint32_t>(value.type);
  out.has_type = value.hasType ? 1u : 0u;
  out.in_memory = 0;
  out.bits = value.bits;
}

// The same, for the 1.2 struct, which also carries the declared type.
void fillValueSlot(rill_debug_value_slot& out, const vm::VmSlotValue& value) {
  const auto size = out.struct_size;
  out = rill_debug_value_slot{};
  out.struct_size = size;
  out.value_type = static_cast<uint32_t>(value.type);
  out.has_type = value.hasType ? 1u : 0u;
  out.in_memory = 0;
  out.type_id = value.typeId;
  out.bits = value.bits;
}

std::optional<vm::VmSlotKind> slotKindOf(rill_debug_slot_kind kind) {
  switch (kind) {
    case RILL_DEBUG_SLOT_REGISTER:
      return vm::VmSlotKind::Register;
    case RILL_DEBUG_SLOT_LOCAL:
      return vm::VmSlotKind::Local;
  }
  return std::nullopt;
}

// The configuration a start uses: the host's settings plus the root grants it
// bound. A run and a debugged run fix authority identically.
vm::VmConfig runConfig(const rill_machine& machine) {
  auto config = machine.config;
  config.rootGrants.clear();
  for (std::size_t kind = 1; kind < vm::kServiceKindCount; ++kind) {
    if (machine.grants[kind] != 0)
      config.rootGrants.push_back(
          vm::ServiceGrant{static_cast<vm::ServiceKind>(kind), machine.grants[kind]});
  }
  config.shutdown = machine.shutdown;
  config.contexts = machine.contexts;
  return config;
}

void fillExitRecord(const rill_machine& machine, rill_exit_record* out) {
  const auto& result = machine.result;
  const auto size = out->struct_size;
  *out = rill_exit_record{};
  out->struct_size = size;
  if (result.trapped) {
    out->status = RILL_EXIT_TRAPPED;
    out->trap_code = static_cast<uint32_t>(result.code);
    out->frame_count = result.stack.size();
  } else if (result.cancelled) {
    out->status = RILL_EXIT_SHUTDOWN;
  } else {
    out->status = RILL_EXIT_RETURNED;
    // A returned object went with its store: its reference is no value, and caldril-run would report
    // it as the process status (CONTRACT-HOST-004(3)).
    out->value = machine.program && machine.program->entryReturnsReference ? 0 : result.value;
  }
}

// One drive of a debugged machine: a single instruction boundary, or a run up
// to the next breakpoint. Both report where the machine now stands.
template <typename Drive>
rill_status drive(rill_machine* machine, rill_debug_stop* out, Drive&& run) {
  if (!machine || !out || out->struct_size < sizeof(rill_debug_stop))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    if (!vm::hasCanonicalFloatingPointEnvironment()) {
      machine->diagnostic = vm::kFloatingPointEntryError;
      return RILL_E_STATE;
    }
    vm::VmStepInfo step;
    const auto kind = run(*machine->session, step);
    const auto size = out->struct_size;
    *out = rill_debug_stop{};
    out->struct_size = size;
    out->opcode_name = "";
    switch (kind) {
      case vm::VmStepKind::Stepped:
      case vm::VmStepKind::Yielded:
        out->reason = step.atBreakpoint ? RILL_DEBUG_BREAKPOINT : RILL_DEBUG_STEPPED;
        break;
      case vm::VmStepKind::Blocked:
        out->reason = RILL_DEBUG_BLOCKED;
        break;
      case vm::VmStepKind::Finished:
      case vm::VmStepKind::Faulted:
      case vm::VmStepKind::Trapped:
        out->reason = RILL_DEBUG_EXITED;
        machine->debugExited = true;
        break;
    }
    // A drive that never reached an instruction boundary — everything rests,
    // or the program had already ended — leaves the position at zero rather
    // than naming a boundary it did not visit.
    if (step.frameDepth != 0) {
      out->module_index = step.moduleIndex;
      out->function_index = step.funcId;
      out->pc = step.pc;
      out->opcode = step.opcode;
      out->opcode_name = vm::opName(static_cast<vm::Op>(step.opcode));
      out->fiber_id = step.fiberId;
      out->frame_depth = step.frameDepth;
      if (step.span && step.span->source) {
        out->source_id = step.span->source.raw();
        out->span_start = step.span->start;
        out->span_end = step.span->end;
      }
    }
    return RILL_OK;
  });
}

void traceStep(const rill_machine& machine, const vm::VmStepInfo& step) {
  std::string moduleName = "<module>";
  std::string functionName = "<function>";
  const auto& modules = machine.data().graph.loadResult.program.modules;
  if (step.moduleIndex < modules.size() && modules[step.moduleIndex].image) {
    const auto& image = *modules[step.moduleIndex].image;
    if (const auto name = image.functionModule(step.funcId); !name.empty())
      moduleName = name;
    if (step.funcId < image.functions.size() && !image.functions[step.funcId].name.empty())
      functionName = image.functions[step.funcId].name;
  }
  rill_trace_step out{};
  out.struct_size = sizeof(rill_trace_step);
  out.module_name = moduleName.c_str();
  out.function_name = functionName.c_str();
  out.opcode_name = vm::opName(static_cast<vm::Op>(step.opcode));
  out.pc = step.pc;
  if (step.span && step.span->source) {
    out.source_id = step.span->source.raw();
    out.span_start = step.span->start;
    out.span_end = step.span->end;
  }
  machine.trace(machine.traceUserdata, &out);
}

}  // namespace

extern "C" {

uint32_t rill_abi_version(void) { return RILL_ABI_VERSION; }

int rill_has_feature(const char* name) {
  if (!name)
    return 0;
  const std::string_view feature(name);
  return feature == "trace" || feature == "debug" || feature == "step" || feature == "step-poll" ||
         feature == "program" || feature == "program-init" || feature == "native-string-array" ||
         feature == "trap-details" || feature == "trap-stream" || feature == "load-details" ||
         feature == "module-origins" || feature == "native-isolates" || feature == "provisions" ||
         feature == "service-waits" || feature == "random-seed" || feature == "debug-task-object" ||
         feature == "function-origin" || feature == "machine-image" ? 1 : 0;
}

rill_status rill_machine_create(const rill_machine_options* options, rill_machine** out) {
  if (!out)
    return RILL_E_INVALID_ARGUMENT;
  *out = nullptr;
  if (options && options->struct_size < sizeof(rill_machine_options))
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] {
    return admitMachine(makeLoadingMachine(options), out);
  });
}

void rill_machine_destroy(rill_machine* machine) {
  if (!machine)
    return;
  // The run's host object outlived the heap for the host to read
  // (rill_machine_result); its finaliser runs last.
  const bool hostResult = machine->result.hasHostResult;
  const auto library = machine->result.hostResultLibrary;
  const auto id = machine->result.hostResultId;
  const auto natives = machine->natives;
  const auto instance = std::move(machine->result.hostResultInstance);
  delete machine;
  if (hostResult && natives) {
    try {
      natives->finalize(library, id, instance ? instance->value : nullptr);
    } catch (...) {
      // Like heap finalization, result cleanup cannot throw into the host.
    }
  }
}

rill_status rill_machine_diagnostic(const rill_machine* machine, char* buf, size_t cap,
                                    size_t* len) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  return copyText(machine->diagnostic, buf, cap, len);
}

// CONTRACT-HOST-004(2), CONTRACT-HOST-006(4)
rill_status rill_machine_load_details(const rill_machine* machine, char* buf, size_t cap,
                                      size_t* len) {
  static_assert(vm::kLoadDetailsBytes == RILL_LOAD_DETAILS_MAX_BYTES);
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] {
    return copyText(vm::loadDetailsJson(machine->loadDetails, machine->loadMessage), buf, cap, len);
  });
}

rill_status rill_machine_load_module(rill_machine* machine, const uint8_t* bytes, size_t len) {
  return rill_machine_load_module_from(machine, bytes, len, nullptr);
}

// spec: VM-LOAD-003, CONTRACT-HOST-003
rill_status rill_machine_load_module_from(rill_machine* machine, const uint8_t* bytes,
                                          size_t len, const char* origin_utf8) {
  if (!machine || (!bytes && len != 0))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Loading)
    return RILL_E_STATE;
  return guarded([&] {
    std::vector<uint8_t> data;
    if (len != 0)
      data.assign(bytes, bytes + len);
    vm::ModuleImage image;
    vm::LoadDetails details;
    std::string error;
    // CONTRACT-HOST-004(8): copy the label and use the appropriate escaping
    // when rendering it for the diagnostic text or JSON protocol.
    const std::string origin = origin_utf8 ? origin_utf8 : "";
    const auto fail = [&](std::string message) {
      machine->diagnostic = std::move(message) + vm::moduleOriginSuffix(origin);
      details.module = stringAt(image, image.moduleNameSid);
      details.origin = origin;
      machine->loadDetails = std::move(details);
      machine->publishLoadFailure(machine->loadDetails.stage.empty() ? "decode" : machine->loadDetails.stage);
      return RILL_E_MODULE;
    };
    if (!vm::readModuleFile(data, image, &error, &details))
      return fail("invalid module: " + error);
    std::string name(stringAt(image, image.moduleNameSid));
    if (name.empty())
      return fail("invalid module: the module has no name");
    auto& dataToLoad = *machine->loading;
    // The content digest leaves out the pins. Without pins it is the bytes' own.
    const auto digest = image.dependencyDigests.empty()
        ? image.contentDigest
        : vm::moduleSha256(std::string_view(reinterpret_cast<const char*>(data.data()), data.size()));
    for (size_t index = 0; index < dataToLoad.moduleNames.size(); ++index) {
      if (dataToLoad.moduleNames[index] != name)
        continue;
      const bool duplicateProvider = !image.provisions.empty() && digest == dataToLoad.moduleByteDigests[index];
      return fail(std::string(duplicateProvider ? "duplicate provider key in '" : "duplicate module name '") +
                  name + "'" + vm::moduleOriginSuffix(dataToLoad.moduleOrigins[index]));
    }

    std::vector<std::string> references;
    for (std::size_t index = 0; index < image.moduleReferenceNameSids.size(); ++index) {
      const auto sid = image.moduleReferenceNameSids[index];
      if (sid >= image.stringPool.size())
        return fail("invalid module reference in module '" + name + "'");
      if (!image.stringPool[sid].empty())
        references.push_back(image.stringPool[sid]);
    }
    image.origin = origin;
    // Allocate before committing this module to the parallel load-order tables.
    const auto count = dataToLoad.moduleNames.size() + 1;
    const auto grow = [count](auto& table) {
      if (count > table.capacity())
        table.reserve(count * 2);
    };
    grow(machine->moduleImages);
    grow(dataToLoad.moduleNames);
    grow(dataToLoad.moduleOrigins);
    grow(dataToLoad.moduleReferences);
    grow(dataToLoad.moduleByteDigests);
    dataToLoad.moduleNames.push_back(std::move(name));
    dataToLoad.moduleOrigins.push_back(std::move(origin));
    dataToLoad.moduleByteDigests.push_back(digest);
    machine->moduleImages.push_back(std::move(image));
    dataToLoad.moduleReferences.push_back(std::move(references));
    machine->loadDetails = {};
    return RILL_OK;
  });
}

rill_status rill_machine_unresolved_module(const rill_machine* machine, size_t* referrer,
                                           char* buf, size_t cap, size_t* len) {
  if (!machine || !referrer)
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] {
    for (std::size_t module = 0; module < machine->data().moduleReferences.size(); ++module) {
      for (const auto& reference : machine->data().moduleReferences[module]) {
        bool loaded = false;
        for (const auto& name : machine->data().moduleNames)
          loaded = loaded || name == reference;
        if (loaded)
          continue;
        *referrer = module;
        return copyText(reference, buf, cap, len);
      }
    }
    *referrer = 0;
    return copyText({}, buf, cap, len);
  });
}

// spec: CONTRACT-NATIVES-002(1), CONTRACT-NATIVES-002(2)
static rill_status selectEntry(rill_machine* machine, const char* export_name, bool preparing) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Loading)
    return RILL_E_STATE;
  return guarded([&] {
    auto& data = *machine->loading;
    machine->loadDetails = {};
    if (data.moduleNames.empty()) {
      machine->diagnostic = "no module is loaded";
      machine->publishLoadFailure("link");
      vm::setLoadDetails(&machine->loadDetails, "entry-missing",
          {{"entry", export_name ? export_name : "main"}, {"expected", "entry module"}, {"actual", "missing"}});
      return RILL_E_MODULE;
    }
    auto& graph = data.graph;
    data.registrations = machine->registrations;
    data.nativeDefaults = {};
    if (preparing)
      machine->phase = Phase::Preparing;
    // Linking changes the modules. A machine may load a missing module or name
    // another entry after a refusal, so it links a copy; a program may not.
    const bool loaded = vm::linkAndVerifyModules(
        preparing ? std::move(machine->moduleImages) : machine->moduleImages, graph.loadResult);
    if (!loaded) {
      machine->diagnostic = std::move(graph.loadResult.error);
      machine->loadDetails = std::move(graph.loadResult.details);
      machine->loadMessage = machine->diagnostic;
      graph = tools::ModuleGraph{};
      return RILL_E_MODULE;
    }
    graph.entryModuleName = data.moduleNames.front();
    bool found = false;
    for (std::size_t index = 0; index < graph.loadResult.images.size(); ++index) {
      const auto& image = graph.loadResult.images[index];
      if (stringAt(image, image.moduleNameSid) == graph.entryModuleName) {
        graph.entryModuleIndex = static_cast<uint16_t>(index);
        found = true;
        break;
      }
    }
    const auto identifyEntry = [&] {
      machine->loadDetails.module = data.moduleNames.front();
      machine->loadDetails.origin = data.moduleOrigins.front();
    };
    if (!found) {
      identifyEntry();
      vm::setLoadDetails(&machine->loadDetails, "entry-unusable",
          {{"entry", export_name ? export_name : "main"}, {"expected", "linked entry module"}, {"actual", "missing"}});
      machine->diagnostic = "the entry module was not linked" +
                            vm::moduleOriginSuffix(data.moduleOrigins.front());
      machine->publishLoadFailure("link");
      graph = tools::ModuleGraph{};
      return RILL_E_MODULE;
    }
    // spec: VM-NATIVE-001(1)
    // Legacy machines check grants here. Prepared machines check grants for
    // each invocation when it begins its first drive.
    {
      std::string nativeError;
      if (!vm::bindNatives(graph.loadResult.program, data.registrations, data.nativeDefaults,
                           preparing ? nullptr : machine->natives.get(), &nativeError, &machine->loadDetails)) {
        machine->diagnostic = nativeError + vm::moduleFileContext(graph.loadResult.images);
        machine->publishLoadFailure("link");
        graph = tools::ModuleGraph{};
        return RILL_E_MODULE;
      }
    }
    std::optional<std::string> wanted;
    if (export_name)
      wanted = export_name;
    std::string error;
    if (!tools::findEntryFunction(graph, wanted, data.entry, error, &machine->loadDetails)) {
      identifyEntry();
      machine->diagnostic = error + vm::moduleOriginSuffix(data.moduleOrigins.front());
      machine->publishLoadFailure("link");
      graph = tools::ModuleGraph{};
      return RILL_E_NOT_FOUND;
    }
    graph.loadResult.program.entryRuns =
        tools::entryRuns(graph.loadResult.images[data.entry.moduleIndex], data.entry);
    // Then each library's bind callback, once: it resolves the witnesses it
    // needs and may refuse the program.
    if (graph.loadResult.program.natives) {
      std::vector<std::string> refusals;
      const auto& libraries = data.registrations->libraries;
      for (std::size_t index = 0; index < libraries.size(); ++index) {
        if (!libraries[index].bind)
          continue;
        const auto bind = reinterpret_cast<rill_native_bind_fn>(libraries[index].bind);
        vm::HostRounding hostRounding;
        if (const char* refusal = bind(libraries[index].userdata, machine, static_cast<uint32_t>(index)))
          refusals.push_back(libraries[index].name + ": " + refusal);
      }
      if (!refusals.empty()) {
        std::string text = "vm.load: the host refused the module (" + std::to_string(refusals.size()) + "):";
        for (const auto& refusal : refusals)
          text += "\n  - " + refusal;
        machine->diagnostic = std::move(text) + vm::moduleFileContext(graph.loadResult.images);
        machine->publishLoadFailure("link");
        graph = tools::ModuleGraph{};
        return RILL_E_MODULE;
      }
    }
    data.entryName = export_name ? export_name : "main";
    data.entryReturnsReference =
        tools::entryReturnsReference(graph.loadResult.images[data.entry.moduleIndex], data.entry.funcIndex);
    if (!export_name) {
      const auto& image = graph.loadResult.images[data.entry.moduleIndex];
      for (const auto& symbol : image.rmodExportedCallables) {
        if (symbol.bodyIsTemplate || symbol.bodyIndex != data.entry.funcIndex)
          continue;
        auto name = tools::qualifiedExportName(image, symbol);
        if (name == "main" || name.ends_with(".main")) {
          data.entryName = std::move(name);
          break;
        }
      }
    }
    if (!preparing) {
      machine->natives->implementations = data.nativeDefaults.implementations;
      machine->natives->lifecycles = data.nativeDefaults.lifecycles;
    } else {
      auto& preparedProgram = graph.loadResult.program;
      machine->diagnostic.clear();
      preparedProgram.initialized = vm::VmSession::prepareInitialization(
          preparedProgram, data.entry, machine->config.gcAllocThreshold, machine->diagnostic);
    }
    machine->moduleImages.clear();
    machine->program = std::move(machine->loading);
    machine->registrations.reset();
    machine->phase = Phase::Ready;
    return RILL_OK;
  });
}

rill_status rill_machine_select_entry(rill_machine* machine, const char* export_name) {
  return selectEntry(machine, export_name, false);
}

// spec: CONTRACT-HOST-011(1)
rill_status rill_program_create(const rill_machine_options* options, rill_program** out) {
  if (!out)
    return RILL_E_INVALID_ARGUMENT;
  *out = nullptr;
  if (options && options->struct_size < sizeof(rill_machine_options))
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] {
    auto program = std::make_unique<rill_program>();
    program->builder = makeLoadingMachine(options);
    *out = program.release();
    return RILL_OK;
  });
}

void rill_program_release(rill_program* program) { delete program; }

rill_status rill_program_load_module(rill_program* program, const uint8_t* bytes, size_t len) {
  return rill_program_load_module_from(program, bytes, len, nullptr);
}

rill_status rill_program_load_module_from(rill_program* program, const uint8_t* bytes,
                                          size_t len, const char* origin_utf8) {
  return rill_machine_load_module_from(program ? program->builder.get() : nullptr,
                                       bytes, len, origin_utf8);
}

rill_status rill_program_unresolved_module(const rill_program* program, size_t* referrer,
                                           char* buf, size_t cap, size_t* len) {
  return rill_machine_unresolved_module(program ? program->builder.get() : nullptr,
                                        referrer, buf, cap, len);
}

rill_status rill_program_prepare(rill_program* program, const char* export_name) {
  if (!program)
    return RILL_E_INVALID_ARGUMENT;
  auto* builder = program->builder.get();
  if (builder->phase != Phase::Loading)
    return RILL_E_STATE;
  const auto status = selectEntry(builder, export_name, true);
  if (status != RILL_OK)
    builder->phase = Phase::Failed;
  return status;
}

rill_status rill_program_diagnostic(const rill_program* program, char* buf, size_t cap,
                                    size_t* len) {
  return rill_machine_diagnostic(program ? program->builder.get() : nullptr, buf, cap, len);
}

// CONTRACT-HOST-011(1)
rill_status rill_program_load_details(const rill_program* program, char* buf, size_t cap,
                                      size_t* len) {
  return rill_machine_load_details(program ? program->builder.get() : nullptr, buf, cap, len);
}

// spec: CONTRACT-HOST-012(2)
rill_status rill_program_initialization(const rill_program* program,
                                        rill_program_init_mode* mode, uint64_t* units) {
  if (!program || !mode || !units)
    return RILL_E_INVALID_ARGUMENT;
  if (program->builder->phase != Phase::Ready)
    return RILL_E_STATE;
  const auto& loaded = program->builder->data().graph.loadResult.program;
  *units = loaded.initialized ? loaded.initialized->units : 0;
  *mode = loaded.initialized ? RILL_PROGRAM_INIT_SNAPSHOT
      : loaded.initializationOrder.empty() ? RILL_PROGRAM_INIT_NONE : RILL_PROGRAM_INIT_FRESH;
  return RILL_OK;
}

rill_status rill_program_identity(const rill_program* program, char* buf, size_t cap, size_t* len) {
  if (!program)
    return RILL_E_INVALID_ARGUMENT;
  if (program->builder->phase != Phase::Ready)
    return RILL_E_STATE;
  return guarded([&] {
    const auto& data = program->builder->data();
    std::string identity = std::to_string(data.entryName.size()) + ":" + data.entryName + "\n";
    constexpr char hex[] = "0123456789abcdef";
    for (const auto& digest : data.moduleByteDigests) {
      for (const auto byte : digest) {
        identity += hex[byte >> 4];
        identity += hex[byte & 15];
      }
      identity += '\n';
    }
    return copyText(identity, buf, cap, len);
  });
}

// spec: CONTRACT-HOST-013
rill_status rill_machine_providers(const rill_machine* machine, const char* token_module,
                                   const char* token_name, char* buf, size_t cap, size_t* len) {
  if (!machine || !token_module || !*token_module || !token_name || !*token_name || !len)
    return RILL_E_INVALID_ARGUMENT;
  if (!machine->program)
    return RILL_E_STATE;
  return guarded([&] {
    const auto& program = machine->data().graph.loadResult.program;
    const bool scoped = std::string_view(token_name).find('/') != std::string_view::npos;
    std::optional<uint32_t> match;
    for (const auto& loaded : program.modules) {
      if (!loaded.image)
        continue;
      const auto& image = *loaded.image;
      for (size_t index = 0; index < image.rmodTokens.size(); ++index) {
        const auto& token = image.rmodTokens[index];
        const auto& identity = token.identity;
        if (image.sourceModule(identity) != token_module ||
            (scoped ? image.scopedName(identity) : image.stringPool[identity.nameSid]) != token_name)
          continue;
        if (match || token.kind != vm::RmodTokenKind::Provision)
          return RILL_E_NOT_FOUND;
        match = image.tokens[index].globalIndex;
      }
    }
    if (!match)
      return RILL_E_NOT_FOUND;
    const auto group = program.providers.find(*match);
    if (group == program.providers.end())
      return copyText("[]", buf, cap, len);

    constexpr char hex[] = "0123456789abcdef";
    std::string json = "[";
    const auto appendString = [&](std::string_view value) {
      json += '"';
      for (const unsigned char ch : value) {
        if (ch < 0x20) {
          json += "\\u00";
          json += hex[ch >> 4];
          json += hex[ch & 15];
        } else {
          if (ch == '"' || ch == '\\')
            json += '\\';
          json += static_cast<char>(ch);
        }
      }
      json += '"';
    };
    for (const auto& provider : group->second) {
      if (json.size() != 1)
        json += ',';
      const auto& image = *program.modules[provider.module].image;
      json += R"({"module":)";
      appendString(image.stringPool[provider.moduleNameSid]);
      json += R"(,"digest":")";
      const auto digest = vm::providerDigestText(provider.digest);
      json.append(digest.data(), digest.size());
      json += R"(","type":)";
      appendString(provider.typeName);
      json += '}';
    }
    json += ']';
    return copyText(json, buf, cap, len);
  });
}

rill_status rill_program_providers(const rill_program* program, const char* token_module,
                                  const char* token_name, char* buf, size_t cap, size_t* len) {
  return rill_machine_providers(program ? program->builder.get() : nullptr,
                                token_module, token_name, buf, cap, len);
}

// spec: CONTRACT-HOST-011(2)
rill_status rill_machine_create_from_program(const rill_program* program,
                                              const rill_machine_options* options,
                                              rill_machine** out) {
  if (!out)
    return RILL_E_INVALID_ARGUMENT;
  *out = nullptr;
  if (!program || (options && options->struct_size < sizeof(rill_machine_options)))
    return RILL_E_INVALID_ARGUMENT;
  if (program->builder->phase != Phase::Ready)
    return RILL_E_STATE;
  return guarded([&] {
    auto machine = std::make_unique<rill_machine>();
    machine->program = program->builder->program;
    machine->fromProgram = true;
    machine->phase = Phase::Ready;
    machine->config = program->builder->config;
    if (options && options->gc_alloc_threshold != 0)
      machine->config.gcAllocThreshold = options->gc_alloc_threshold;
    *machine->natives = machine->program->nativeDefaults;
    return admitMachine(std::move(machine), out);
  });
}

namespace {

// The registration both service verbs share: the contract is already decided
// by the time this runs.
rill_status registerService(
    rill_machine* machine, vm::ServiceKind service, vm::ServiceContract contract,
    const rill_service_vtable& vtable, void* userdata) {
  if (!beforeRun(machine->phase))
    return RILL_E_STATE;
  const auto index = static_cast<std::size_t>(service);
  if (machine->registered[index])
    return RILL_E_STATE;
  return guarded([&] {
    auto adapter = std::make_shared<HostServiceAdapter>(vtable, userdata);
    machine->services->add(service, adapter, std::move(contract));
    adapter->takeUserdataOwnership();
    machine->registered[index] = true;
    return RILL_OK;
  });
}

bool validVtable(const rill_service_vtable* vtable) {
  return vtable && vtable->struct_size >= sizeof(rill_service_vtable) &&
         vtable->on_request;
}

// Marks the operations the contract declares as waiting. False when it lists
// one it does not define, or differs from the contract this project publishes
// under the same identity, whose order every host must give a program.
// spec: CONTRACT-SERVICE-004(15), CONTRACT-SERVICE-004(16), CONTRACT-HOST-005
bool applyWaiting(const rill_service_contract& contract, bool listsWaiting,
                  std::vector<vm::ServiceOperationContract>& operations) {
  if (listsWaiting) {
    for (uint32_t index = 0; index < contract.waiting_count; ++index) {
      const auto found = std::find_if(operations.begin(), operations.end(), [&](const auto& entry) {
        return entry.op == contract.waiting_operations[index];
      });
      if (found == operations.end())
        return false;
      found->waits = true;
    }
  }
  const auto published = vm::publishedServiceContract(contract.contract_id);
  if (!published)
    return true;
  for (auto& operation : operations) {
    const auto* entry = published->find(operation.op);
    const bool waits = entry && entry->waits;
    if (listsWaiting && operation.waits != waits)
      return false;
    operation.waits = waits;
  }
  return true;
}

}  // namespace

rill_status rill_service_register_contract(
    rill_machine* machine, uint8_t kind, const rill_service_contract* contract,
    const rill_service_vtable* vtable, void* userdata) {
  if (!machine || !validVtable(vtable) || !contract ||
      contract->operation_count == 0 || !contract->operations) {
    return RILL_E_INVALID_ARGUMENT;
  }
  const bool listsWaiting = contract->struct_size >= sizeof(rill_service_contract);
  if (!listsWaiting && contract->struct_size != offsetof(rill_service_contract, waiting_count))
    return RILL_E_INVALID_ARGUMENT;
  if (listsWaiting && contract->waiting_count != 0 && !contract->waiting_operations)
    return RILL_E_INVALID_ARGUMENT;
  const auto service = vm::serviceKindFromInt(static_cast<int32_t>(kind));
  if (!service || *service == vm::ServiceKind::Spawn)
    return RILL_E_INVALID_ARGUMENT;
  // A rights domain outside the service rights bits, or an operation
  // admitting rights the domain does not include, would describe a service no
  // grant could ever reach.
  if (contract->rights_domain == 0 ||
      (contract->rights_domain & ~vm::kServiceRightsSpace) != 0) {
    return RILL_E_INVALID_ARGUMENT;
  }
  std::vector<vm::ServiceOperationContract> operations;
  operations.reserve(contract->operation_count);
  for (uint32_t index = 0; index < contract->operation_count; ++index) {
    const auto& operation = contract->operations[index];
    if (operation.any_of_rights == 0 ||
        (operation.any_of_rights & ~contract->rights_domain) != 0) {
      return RILL_E_INVALID_ARGUMENT;
    }
    operations.push_back(
        vm::ServiceOperationContract{operation.op, operation.any_of_rights});
  }
  if (!applyWaiting(*contract, listsWaiting, operations))
    return RILL_E_INVALID_ARGUMENT;
  return registerService(
      machine, *service,
      vm::ServiceContract(
          contract->contract_id, contract->version, contract->rights_domain,
          std::move(operations)),
      *vtable, userdata);
}

rill_status rill_service_register(rill_machine* machine, rill_service_kind kind,
                                  const rill_service_vtable* vtable, void* userdata) {
  if (!machine || !validVtable(vtable))
    return RILL_E_INVALID_ARGUMENT;
  const auto service = serviceKind(kind);
  if (!service || *service == vm::ServiceKind::Spawn)
    return RILL_E_INVALID_ARGUMENT;
  auto contract = vm::reservedServiceContract(*service, /*legacyRegistration=*/true);
  if (!contract)
    return RILL_E_INVALID_ARGUMENT;
  return registerService(machine, *service, std::move(*contract), *vtable, userdata);
}

rill_status rill_request_complete(rill_request* request, rill_completion completion,
                                  int32_t error, const uint8_t* bytes, size_t len) {
  if (!request || (!bytes && len != 0))
    return RILL_E_INVALID_ARGUMENT;
  if (completion != RILL_COMPLETE_RESPONSE && completion != RILL_COMPLETE_ERROR &&
      completion != RILL_COMPLETE_DROP) {
    return RILL_E_INVALID_ARGUMENT;
  }
  if (completion == RILL_COMPLETE_ERROR && error <= 0)
    return RILL_E_INVALID_ARGUMENT;
  if (request->completed.exchange(true, std::memory_order_acq_rel))
    return RILL_E_STATE;
  return guarded([&] {
    // The handle is released on every path below.
    auto keep = std::move(request->self);
    keep->adapter->forget(keep->call->request());
    bool delivered = false;
    switch (completion) {
      case RILL_COMPLETE_RESPONSE:
        delivered = keep->call->respond(std::vector<uint8_t>(bytes, bytes + len));
        break;
      case RILL_COMPLETE_ERROR:
        delivered = keep->call->fail(error);
        break;
      case RILL_COMPLETE_DROP:
        delivered = keep->call->drop();
        break;
    }
    return delivered ? RILL_OK : RILL_E_ENDED;
  });
}

int rill_request_is_ended(const rill_request* request) {
  return request && request->call->isEnded() ? 1 : 0;
}

rill_status rill_request_get_info(const rill_request* request, rill_request_info* out) {
  if (!request || !out || out->struct_size < sizeof(rill_request_info))
    return RILL_E_INVALID_ARGUMENT;
  *out = describe(request->call->request());
  return RILL_OK;
}

rill_status rill_native_register(rill_machine* machine, const rill_native_library* library) {
  if (!machine || !library || library->struct_size < offsetof(rill_native_library, isolate_open) || !library->name ||
      library->right_count > 32 || (library->interface_count && !library->interfaces) ||
      (library->right_count && !library->rights))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Loading)
    return RILL_E_STATE;
  return guarded([&] {
    if (machine->registrations->find(library->name)) {
      machine->diagnostic = std::string("native library ") + library->name + " is already registered";
      return RILL_E_INVALID_ARGUMENT;
    }
    vm::NativeLibraryDef def;
    def.name = library->name;
    def.version = library->version;
    for (size_t i = 0; i < library->right_count; ++i) {
      if (!library->rights[i])
        return RILL_E_INVALID_ARGUMENT;
      def.rights.emplace_back(library->rights[i]);
    }
    for (size_t i = 0; i < library->interface_count; ++i) {
      const auto& source = library->interfaces[i];
      if (!source.name || (source.method_count && !source.methods))
        return RILL_E_INVALID_ARGUMENT;
      vm::NativeInterfaceDef iface;
      iface.name = source.name;
      iface.requiredRights = source.required_rights;
      iface.create = source.create;
      iface.createUserdata = source.create_userdata;
      for (size_t m = 0; m < source.method_count; ++m) {
        const auto& method = source.methods[m];
        if (!method.symbol || !method.call)
          return RILL_E_INVALID_ARGUMENT;
        vm::NativeMethodDef def2;
        def2.symbol = method.symbol;
        def2.slots = method.slots ? method.slots : "";
        def2.requiredRights = method.required_rights;
        def2.fn = method.call;
        def2.userdata = method.userdata;
        iface.methods.push_back(std::move(def2));
      }
      def.interfaces.push_back(std::move(iface));
    }
    def.finalize = library->finalize;
    if (library->struct_size >= offsetof(rill_native_library, isolate_open) + sizeof(library->isolate_open))
      def.isolateOpen = library->isolate_open;
    if (library->struct_size >= offsetof(rill_native_library, isolate_close) + sizeof(library->isolate_close))
      def.isolateClose = library->isolate_close;
    if (library->struct_size >= offsetof(rill_native_library, isolate_finalize) + sizeof(library->isolate_finalize))
      def.isolateFinalize = library->isolate_finalize;
    def.bind = reinterpret_cast<void*>(library->bind);
    def.userdata = library->userdata;
    machine->registrations->libraries.push_back(std::move(def));
    return RILL_OK;
  });
}

rill_status rill_program_native_register(rill_program* program, const rill_native_library* library) {
  return rill_native_register(program ? program->builder.get() : nullptr, library);
}

rill_status rill_native_grant(rill_machine* machine, const char* library, uint32_t rights) {
  if (!machine || !library)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Loading && !(machine->fromProgram && machine->phase == Phase::Ready))
    return RILL_E_STATE;
  return guarded([&] {
    const auto& registrations = machine->fromProgram
        ? *machine->program->registrations : *machine->registrations;
    const auto* def = registrations.find(library);
    if (!def) {
      machine->diagnostic = std::string("native library ") + library + " is not registered";
      return RILL_E_NOT_FOUND;
    }
    const auto domain = def->rights.size() >= 32 ? 0xFFFFFFFFu : ((1u << def->rights.size()) - 1u);
    if (rights & ~domain)
      return RILL_E_INVALID_ARGUMENT;
    machine->natives->grants[library] = rights;
    return RILL_OK;
  });
}

rill_status rill_native_set_userdata(rill_machine* machine, const char* library, void* userdata) {
  if (!machine || !library)
    return RILL_E_INVALID_ARGUMENT;
  if (!machine->fromProgram || machine->phase != Phase::Ready)
    return RILL_E_STATE;
  return guarded([&] {
    std::size_t index = 0;
    if (!machine->program->registrations->find(library, &index)) {
      machine->diagnostic = std::string("native library ") + library + " is not registered";
      return RILL_E_NOT_FOUND;
    }
    for (auto& implementation : machine->natives->implementations)
      if (implementation.libraryIndex == index)
        implementation.userdata = userdata;
    if (index < machine->natives->lifecycles.size())
      machine->natives->lifecycles[index].userdata = userdata;
    return RILL_OK;
  });
}

namespace {

// The program's natives once a select has bound them, or null.
const vm::NativeProgram* boundNatives(const rill_machine* machine) {
  return machine ? machine->data().graph.loadResult.program.natives.get() : nullptr;
}

const vm::NativeTypeInfo* witness(const rill_machine* machine, rill_type type) {
  const auto* natives = boundNatives(machine);
  return natives ? natives->type(type) : nullptr;
}

// What an entry's declared return type is, as a rill_type_kind.
rill_type_kind declaredKind(const vm::LoadedProgram& program, const vm::FuncRef& entry) {
  if (entry.moduleIndex >= program.modules.size() || !program.modules[entry.moduleIndex].image)
    return RILL_TYPE_NONE;
  const auto& image = *program.modules[entry.moduleIndex].image;
  if (entry.funcIndex >= image.rmodFunctions.size())
    return RILL_TYPE_NONE;
  const auto index = image.rmodFunctions[entry.funcIndex].signature.returnType.typeIndex;
  if (index >= image.rmodTypes.size())
    return RILL_TYPE_NONE;
  const auto& type = image.rmodTypes[index];
  switch (type.kind) {
    case vm::RmodTypeKind::BuiltIn:
      switch (type.builtInKind) {
        case vm::RmodBuiltInType::Void: return RILL_TYPE_VOID;
        case vm::RmodBuiltInType::Boolean: return RILL_TYPE_BOOL;
        case vm::RmodBuiltInType::Int32: return RILL_TYPE_I32;
        case vm::RmodBuiltInType::UInt8: return RILL_TYPE_U8;
        case vm::RmodBuiltInType::Int64: return RILL_TYPE_I64;
        case vm::RmodBuiltInType::Float32: return RILL_TYPE_F32;
        case vm::RmodBuiltInType::Float64: return RILL_TYPE_F64;
        case vm::RmodBuiltInType::String: return RILL_TYPE_STRING;
        case vm::RmodBuiltInType::Object:
        case vm::RmodBuiltInType::Handle: return RILL_TYPE_OBJECT;
        default: return RILL_TYPE_OTHER;
      }
    case vm::RmodTypeKind::Nominal: {
      const auto& ids = program.modules[entry.moduleIndex].rmodTypeRuntimeIds;
      const auto rid = index < ids.size() ? ids[index] : 0u;
      if (program.natives) {
        if (const auto* info = program.natives->type(program.natives->exactType(rid)))
          return static_cast<rill_type_kind>(info->kind);
      }
      if (rid < program.runtimeTypes.size() &&
          program.runtimeTypes[rid].kind == vm::RuntimeTypeKind::Interface)
        return RILL_TYPE_NATIVE;
      if (rid < program.classLayouts.size() && program.classLayouts[rid].isValid)
        return RILL_TYPE_CLASS;
      return RILL_TYPE_OTHER;
    }
    case vm::RmodTypeKind::Array: return RILL_TYPE_ARRAY;
    case vm::RmodTypeKind::Union: return RILL_TYPE_UNION;
    case vm::RmodTypeKind::StringChoice: return RILL_TYPE_CHOICE;
    case vm::RmodTypeKind::Tuple: return RILL_TYPE_TUPLE;
    default: return RILL_TYPE_OTHER;
  }
}

}  // namespace

// spec: CONTRACT-NATIVES-002(3)
size_t rill_native_binding_count(const rill_machine* machine) {
  const auto* natives = boundNatives(machine);
  return natives ? natives->bindings.size() : 0;
}

// spec: CONTRACT-NATIVES-002(3)
rill_status rill_native_binding_get(const rill_machine* machine, size_t index,
                                    rill_native_binding* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_native_binding))
    return RILL_E_INVALID_ARGUMENT;
  const auto* natives = boundNatives(machine);
  if (!natives)
    return RILL_E_STATE;
  if (index >= natives->bindings.size())
    return RILL_E_NOT_FOUND;
  const auto& binding = natives->bindings[index];
  const auto size = out->struct_size;
  *out = rill_native_binding{};
  out->struct_size = size;
  out->library = binding.libraryIndex;
  out->interface_name = binding.interfaceName.c_str();
  out->symbol = binding.symbol.c_str();
  out->flags = binding.flags;
  out->arity = binding.arity;
  out->result = binding.resultType;
  return RILL_OK;
}

rill_type rill_native_binding_arg(const rill_machine* machine, size_t index, size_t argument) {
  const auto* natives = boundNatives(machine);
  if (!natives || index >= natives->bindings.size())
    return 0;
  const auto& types = natives->bindings[index].parameterTypes;
  return argument < types.size() ? types[argument] : 0;
}

rill_type rill_native_type_count(const rill_machine* machine) {
  const auto* natives = boundNatives(machine);
  return natives ? static_cast<rill_type>(natives->types.size()) : 0;
}

rill_type_kind rill_native_type_kind(const rill_machine* machine, rill_type type) {
  const auto* info = witness(machine, type);
  return info ? static_cast<rill_type_kind>(info->kind) : RILL_TYPE_NONE;
}

int rill_native_type_nullable(const rill_machine* machine, rill_type type) {
  const auto* info = witness(machine, type);
  return info && info->nullable ? 1 : 0;
}

const char* rill_native_type_name(const rill_machine* machine, rill_type type) {
  const auto* info = witness(machine, type);
  if (!info || (info->kind != vm::NativeTypeKind::Record && info->kind != vm::NativeTypeKind::Class &&
                info->kind != vm::NativeTypeKind::Native && info->kind != vm::NativeTypeKind::Map))
    return "";
  return info->name.c_str();
}

size_t rill_native_type_items(const rill_machine* machine, rill_type type) {
  const auto* info = witness(machine, type);
  return info ? info->items.size() : 0;
}

rill_type rill_native_type_item(const rill_machine* machine, rill_type type, size_t index) {
  const auto* info = witness(machine, type);
  return info && index < info->items.size() ? info->items[index] : 0;
}

const char* rill_native_type_field(const rill_machine* machine, rill_type type, size_t index) {
  const auto* info = witness(machine, type);
  if (!info || (info->kind != vm::NativeTypeKind::Record && info->kind != vm::NativeTypeKind::Class) ||
      index >= info->texts.size())
    return nullptr;
  return info->texts[index].c_str();
}

size_t rill_native_type_choices(const rill_machine* machine, rill_type type) {
  const auto* info = witness(machine, type);
  return info && info->kind == vm::NativeTypeKind::Choice ? info->texts.size() : 0;
}

const char* rill_native_type_choice(const rill_machine* machine, rill_type type, size_t index) {
  const auto* info = witness(machine, type);
  if (!info || info->kind != vm::NativeTypeKind::Choice || index >= info->texts.size())
    return nullptr;
  return info->texts[index].c_str();
}

rill_status rill_machine_result(const rill_machine* machine, rill_exit_result* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_exit_result))
    return RILL_E_INVALID_ARGUMENT;
  const bool exited = machine->phase == Phase::Done ||
      (machine->phase == Phase::Stepping && machine->session && machine->session->driveResult());
  if (!exited)
    return RILL_E_STATE;
  const auto& result = machine->result;
  const auto& program = machine->data().graph.loadResult.program;
  const auto size = out->struct_size;
  *out = rill_exit_result{};
  out->struct_size = size;
  out->value_kind = static_cast<uint32_t>(declaredKind(program, machine->data().entry));
  if (result.trapped || result.cancelled)
    return RILL_OK;
  switch (static_cast<rill_type_kind>(out->value_kind)) {
    case RILL_TYPE_NONE:
    case RILL_TYPE_VOID:
      break;
    case RILL_TYPE_BOOL:
    case RILL_TYPE_I32:
    case RILL_TYPE_U8:
    case RILL_TYPE_I64:
    case RILL_TYPE_F32:
    case RILL_TYPE_F64:
      out->kind = RILL_RESULT_SCALAR;
      out->value = static_cast<rill_value>(result.returnCell);
      break;
    default:
      if (result.hasHostResult) {
        out->kind = RILL_RESULT_HOST_OBJECT;
        out->library = result.hostResultLibrary;
        out->host_id = result.hostResultId;
        out->type = program.natives ? program.natives->exactType(result.hostResultInterface) : 0;
      } else if (!vm::isAbsentHandle(vm::cellI32(result.returnCell))) {
        out->kind = RILL_RESULT_REFERENCE;
      }
      break;
  }
  return RILL_OK;
}

rill_status rill_grant_root(rill_machine* machine, rill_service_kind kind, uint32_t rights) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  const auto service = serviceKind(kind);
  // The rights a kind may carry come from the contract its service
  // registered, so a host-defined service is granted only after it is
  // registered; a reserved kind falls back to the domain this project
  // defines, which is what answers for spawn.
  if (!service || rights == 0 ||
      (rights & ~machine->services->rightsDomain(*service)) != 0) {
    return RILL_E_INVALID_ARGUMENT;
  }
  if (!beforeRun(machine->phase))
    return RILL_E_STATE;
  machine->grants[static_cast<std::size_t>(*service)] = rights;
  return RILL_OK;
}

// The sizes a rill_budget may declare (CONTRACT-HOST-006(6)):
// ABI 2.0's four subtree limits, then
// each field boundary of 2.1's optional tail, up to the struct this library
// defines. Any other size ends inside a field or past the last one, so RILL_OK
// always means every byte the host passed was read.
static_assert(sizeof(rill_budget) == offsetof(rill_budget, max_native_calls) + sizeof(uint32_t),
              "rill_budget has no trailing padding; a new tail field joins budgetSizeEndsAtAField");
namespace {
bool budgetSizeEndsAtAField(uint32_t size) {
  constexpr std::size_t sizes[] = {
      offsetof(rill_budget, max_call_depth),        // ABI 2.0
      offsetof(rill_budget, max_heap_bytes),        // ABI 2.1's optional tail, field by field
      offsetof(rill_budget, max_single_allocation_bytes),
      offsetof(rill_budget, max_live_allocations),
      offsetof(rill_budget, max_native_calls),
      sizeof(rill_budget),
  };
  for (const auto accepted : sizes) {
    if (size == accepted)
      return true;
  }
  return false;
}
}  // namespace

rill_status rill_machine_set_budget(rill_machine* machine, const rill_budget* budget) {
  if (!machine || !budget || !budgetSizeEndsAtAField(budget->struct_size))
    return RILL_E_INVALID_ARGUMENT;
  if (!beforeRun(machine->phase))
    return RILL_E_STATE;
  vm::BudgetLimits limits;
  limits.isolates = budget->isolates;
  limits.fibers = budget->fibers;
  limits.queueCapacity = budget->queue_capacity;
  limits.inflightRequests = budget->inflight_requests;
  if (budget->struct_size >= offsetof(rill_budget, max_call_depth) + sizeof(uint32_t) && budget->max_call_depth)
    limits.maxCallDepth = budget->max_call_depth;
  if (budget->struct_size >= offsetof(rill_budget, max_heap_bytes) + sizeof(uint32_t) && budget->max_heap_bytes)
    limits.maxHeapBytes = budget->max_heap_bytes;
  if (budget->struct_size >= offsetof(rill_budget, max_single_allocation_bytes) + sizeof(uint32_t) && budget->max_single_allocation_bytes)
    limits.maxSingleAllocationBytes = budget->max_single_allocation_bytes;
  if (budget->struct_size >= offsetof(rill_budget, max_live_allocations) + sizeof(uint32_t) && budget->max_live_allocations)
    limits.maxLiveAllocations = budget->max_live_allocations;
  if (budget->struct_size >= offsetof(rill_budget, max_native_calls) + sizeof(uint32_t) && budget->max_native_calls)
    limits.maxNativeCalls = budget->max_native_calls;
  machine->config.rootBudget = limits;
  return RILL_OK;
}

rill_status rill_machine_seed_random(rill_machine* machine, uint64_t seed) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (!beforeRun(machine->phase))
    return RILL_E_STATE;
  machine->config.randomSeed = seed;
  return RILL_OK;
}

rill_status rill_machine_set_trace(rill_machine* machine, rill_trace_fn trace, void* userdata) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (!beforeRun(machine->phase))
    return RILL_E_STATE;
  machine->trace = trace;
  machine->traceUserdata = userdata;
  return RILL_OK;
}

// CONTRACT-HOST-015(1),(6)
rill_status rill_machine_set_trap_stream(rill_machine* machine, rill_trap_stream_fn write,
                                         void* userdata) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (!beforeRun(machine->phase))
    return RILL_E_STATE;
  machine->trapWriter = write;
  machine->trapStreamUserdata = userdata;
  machine->config.trapStream = write ? vm::TrapStream{
      [](void* ptr, const char* json, size_t len) {
        auto& owner = *static_cast<rill_machine*>(ptr);
        std::lock_guard lock(owner.trapStreamMutex);
        owner.trapWriter(owner.trapStreamUserdata, json, len);
      }, machine} : vm::TrapStream{};
  return RILL_OK;
}

// Visual C++ (/EHsc) takes an extern "C" function never to throw and may drop the handlers around a call to it.
// These helpers can throw, so they have C++ linkage.
extern "C++" {
// spec: CONTRACT-HOST-011(3)
static bool driveHasNativeGrants(rill_machine& machine) {
  machine.loadDetails = {};
  if (!machine.fromProgram ||
      vm::checkNativeGrants(machine.program->graph.loadResult.program,
                           *machine.natives, &machine.diagnostic, &machine.loadDetails))
    return true;
  machine.publishLoadFailure("link");
  return false;
}

// spec: HOST-STEP-005(2)
static rill_status checkDriveMode(rill_machine& machine, bool fixedShares) {
  if (!fixedShares && machine.contexts && machine.contexts->hasShareSelector()) {
    machine.diagnostic = "a context step share selector requires a fixed-share drive";
    return RILL_E_STATE;
  }
  return RILL_OK;
}

static bool checkFpDrive(rill_machine& machine) {
  if (vm::hasCanonicalFloatingPointEnvironment())
    return true;
  machine.diagnostic = vm::kFloatingPointEntryError;
  return false;
}

static rill_status openRootNatives(rill_machine& machine, vm::VmHost& host) {
  // A callback cannot reenter this machine or change its grants.
  machine.phase = Phase::Running;
  try {
    host.nativeInstances = vm::NativeInstances::open(machine.natives, vm::kRootIsolateId,
                                                     machine.natives->grants);
  } catch (const vm::TrapException& failure) {
    machine.phase = Phase::Failed;
    machine.diagnostic = failure.reason;
    machine.publishLoadFailure("link");
    return RILL_E_MODULE;
  } catch (...) {
    machine.phase = Phase::Failed;
    throw;
  }
  return RILL_OK;
}
}  // extern "C++"

rill_status rill_machine_run(rill_machine* machine, rill_exit_record* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_exit_record))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Ready)
    return RILL_E_STATE;
  const auto status = guarded([&] {
    if (const auto ready = checkDriveMode(*machine, false); ready != RILL_OK)
      return ready;
    if (!driveHasNativeGrants(*machine))
      return RILL_E_MODULE;
    if (!checkFpDrive(*machine)) {
      machine->result.trapped = true;
      machine->result.code = vm::TrapCode::FloatingPointEnvironment;
      machine->result.trapMsg = machine->diagnostic;
      machine->phase = Phase::Running;
      machine->config.trapStream.report(nullptr, machine->result, vm::kRootIsolateId);
      machine->phase = Phase::Done;
      return RILL_OK;
    }
    const auto config = runConfig(*machine);

    vm::VmHost host;
    host.services = machine->services;
    host.natives = machine->natives;
    host.nativeMachine = machine;
    host.nativeCalls = &caldril::host::nativeCallSequence(*machine);
    if (machine->trace)
      host.trace = [machine](const vm::VmStepInfo& step) { traceStep(*machine, step); };

    if (const auto opened = openRootNatives(*machine, host); opened != RILL_OK)
      return opened;
    machine->result = vm::exec(machine->data().graph.loadResult.program, machine->data().entry, config, host);
    return RILL_OK;
  });
  if (machine->phase == Phase::Running)
    machine->phase = Phase::Done;
  if (status != RILL_OK)
    return status;

  fillExitRecord(*machine, out);
  return RILL_OK;
}

static rill_status setContexts(rill_machine* machine, const rill_context_vtable* vtable,
                               rill_context_step_share_fn selectShare, void* userdata) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (vtable && vtable->struct_size != sizeof(rill_context_vtable))
    return RILL_E_INVALID_ARGUMENT;
  // Where isolates go is settled before the drive starts; changing it part
  // way through would leave running isolates answering to a provider that no
  // longer knows them.
  if (machine->phase != Phase::Loading && machine->phase != Phase::Ready)
    return RILL_E_STATE;
  return guarded([&] {
    machine->contexts =
        vtable ? std::make_shared<HostVtableExecutionContexts>(*vtable, selectShare, userdata)
               : nullptr;
    return RILL_OK;
  });
}

rill_status rill_machine_set_contexts(rill_machine* machine,
                                      const rill_context_vtable* vtable, void* userdata) {
  return setContexts(machine, vtable, nullptr, userdata);
}

rill_status rill_machine_set_contexts_with_step_shares(
    rill_machine* machine, const rill_context_vtable* vtable,
    rill_context_step_share_fn select_share, void* userdata) {
  if (!vtable || !select_share)
    return RILL_E_INVALID_ARGUMENT;
  return setContexts(machine, vtable, select_share, userdata);
}

static rill_status beginMachine(rill_machine* machine, std::optional<uint64_t> total,
                                uint64_t rootShare = 0, bool deferred = false) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Ready)
    return RILL_E_STATE;
  const auto status = guarded([&] {
    if (const auto ready = checkDriveMode(*machine, total.has_value()); ready != RILL_OK)
      return ready;
    if (!driveHasNativeGrants(*machine))
      return RILL_E_MODULE;
    if (!checkFpDrive(*machine))
      return RILL_E_STATE;
    // The host drives, so an isolate it did not itself place belongs to the
    // machine's own drive rather than to a thread.
    if (deferred && (machine->contexts || machine->trace || !machine->natives->grants.empty() ||
                     machine->grants[static_cast<size_t>(vm::ServiceKind::Spawn)])) {
      machine->diagnostic = "deferred service mode requires one isolate without native grants, tracing or external contexts";
      return RILL_E_STATE;
    }
    auto config = runConfig(*machine);
    if (total)
      config.stepShare = vm::metering::ExecutionShare::root(*total, rootShare);
    if (!config.contexts)
      config.contexts = vm::makeMachineDrivenExecutionContexts();

    vm::VmHost host;
    host.deferServices = deferred;
    machine->deferred = deferred;
    machine->stepLimit = total.value_or(0);
    host.services = machine->services;
    host.natives = machine->natives;
    host.nativeMachine = machine;
    host.nativeCalls = &caldril::host::nativeCallSequence(*machine);
    if (machine->trace)
      host.trace = [machine](const vm::VmStepInfo& step) { traceStep(*machine, step); };
    if (const auto opened = openRootNatives(*machine, host); opened != RILL_OK)
      return opened;
    machine->phase = Phase::Failed;
    machine->session.emplace(vm::VmSession::create(machine->data().graph.loadResult.program,
                                                   machine->data().entry, config,
                                                   host));
    machine->config.stepShare = std::move(config.stepShare);
    machine->stepped = true;
    machine->phase = Phase::Stepping;
    return RILL_OK;
  });
  return status;
}

rill_status rill_machine_begin(rill_machine* machine) {
  return beginMachine(machine, std::nullopt);
}

rill_status rill_machine_begin_with_step_limit(rill_machine* machine, uint64_t limit) {
  return rill_machine_begin_with_step_shares(machine, limit, limit);
}

rill_status rill_machine_begin_with_step_shares(
    rill_machine* machine, uint64_t total, uint64_t root_share) {
  if (root_share > total)
    return RILL_E_INVALID_ARGUMENT;
  return beginMachine(machine, total, root_share);
}

const char* rill_machine_image_build(void) { return vm::machineImageBuild(); }

// spec: CONTRACT-HOST-016(1)
rill_status rill_machine_begin_deferred(rill_machine* machine, uint64_t limit) {
  return beginMachine(machine, limit, limit, true);
}

static rill_status imageFailure(rill_machine& machine, const char* reason) {
  machine.diagnostic = reason;
  return RILL_E_STATE;
}

// spec: CONTRACT-HOST-016(1)
rill_status rill_machine_pending(rill_machine* machine, rill_pending_call* out) {
  if (!machine || !out || out->struct_size != sizeof(rill_pending_call))
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] {
    if ((machine->phase != Phase::Stepping && machine->phase != Phase::Frozen) ||
        !machine->lastBlocked || !machine->deferred)
      return imageFailure(*machine, "expected a blocked deferred machine");
    const auto* request = machine->session->pendingService();
    if (!request)
      return imageFailure(*machine, "expected exactly one pending service request");
    const auto reg = machine->services->find(request->service);
    const auto* op = reg ? reg->contract().find(request->op) : nullptr;
    if (!op) return imageFailure(*machine, "unknown service operation");
    *out = {sizeof(rill_pending_call), static_cast<uint32_t>(request->service),
            machine->requestId, reg->contract().id(), reg->contract().version(),
            request->op, op->waits ? 1u : 0u, request->bytes.data(), request->bytes.size()};
    return RILL_OK;
  });
}

// spec: CONTRACT-HOST-016(1)
rill_status rill_machine_complete(rill_machine* machine, uint64_t id, int32_t error,
                                  const uint8_t* data, size_t length) {
  if (!machine || (length && (!data || error)) || error < 0 || length > INT32_MAX)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Stepping || !machine->deferred) return RILL_E_STATE;
  if (!machine->lastBlocked || id != machine->requestId || id == UINT64_MAX) return RILL_E_ENDED;
  return guarded([&] {
    std::vector<uint8_t> response;
    if (length) response.assign(data, data + length);
    if (!machine->session->completeService(error, std::move(response))) return RILL_E_ENDED;
    ++machine->requestId;
    machine->lastBlocked = false;
    return RILL_OK;
  });
}

// spec: CONTRACT-HOST-016(2)
rill_status rill_machine_request_pause(rill_machine* machine, size_t max_bytes,
                                       const uint8_t** data, size_t* length) {
  if (!machine || !data || !length) return RILL_E_INVALID_ARGUMENT;
  *data = nullptr;
  *length = 0;
  return guarded([&] {
    if (machine->phase == Phase::Stepping && machine->lastIdle)
      return imageFailure(*machine, "an idle machine or live timer cannot be paused");
    if (machine->phase != Phase::Stepping || !machine->deferred || !machine->lastBlocked)
      return imageFailure(*machine, "pause requires a blocked step in deferred mode");
    try {
      vm::SnapshotContext context{machine->data().moduleByteDigests, machine->stepLimit,
                                  machine->stepsTaken, machine->requestId, max_bytes};
      machine->session->saveImage(context, machine->snapshot);
    } catch (const vm::ImageError& e) {
      return imageFailure(*machine, e.what());
    }
    machine->phase = Phase::Frozen;
    *data = machine->snapshot.data();
    *length = machine->snapshot.size();
    return RILL_OK;
  });
}

// spec: CONTRACT-HOST-016(5)
rill_status rill_machine_confirm_pause(rill_machine* machine) {
  if (!machine) return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Frozen) return RILL_E_STATE;
  machine->phase = Phase::Paused;
  std::vector<uint8_t>().swap(machine->snapshot);
  return RILL_OK;
}

// spec: CONTRACT-HOST-016(5)
rill_status rill_machine_cancel_pause(rill_machine* machine) {
  if (!machine) return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Frozen) return RILL_E_STATE;
  machine->phase = Phase::Stepping;
  std::vector<uint8_t>().swap(machine->snapshot);
  return RILL_OK;
}

// spec: CONTRACT-HOST-016(3)
rill_status rill_machine_restore(rill_machine* machine, uint64_t limit,
                                 const uint8_t* data, size_t length) {
  if (!machine || !data || !length) return RILL_E_INVALID_ARGUMENT;
  const auto ready = beginMachine(machine, limit, limit, true);
  if (ready != RILL_OK) return ready;
  machine->phase = Phase::Failed;
  return guarded([&] {
    try {
      vm::SnapshotContext context{machine->data().moduleByteDigests, limit, 0, 0, length};
      machine->session->loadImage(context, {data, length});
      machine->stepsTaken = context.steps;
      machine->requestId = context.requestId;
      machine->lastBlocked = true;
      machine->phase = Phase::Stepping;
      return RILL_OK;
    } catch (const vm::ImageError& e) {
      return imageFailure(*machine, e.what());
    } catch (const std::exception& e) {
      return imageFailure(*machine, e.what());
    }
  });
}

// spec: HOST-STEP-001(2), HOST-STEP-001(4), HOST-STEP-004(1), HOST-STEP-004(2)
static rill_status driveMachine(rill_machine* machine, std::optional<uint64_t> budget,
                                rill_drive_result* out) {
  if (!machine || !out || out->struct_size != sizeof(rill_drive_result))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Stepping || !machine->session || machine->exhaustionReported)
    return RILL_E_STATE;
  return guarded([&] {
    if (!checkFpDrive(*machine))
      return RILL_E_STATE;
    const auto report = budget ? machine->session->drive(*budget) : machine->session->poll();
    const auto size = out->struct_size;
    *out = rill_drive_result{};
    out->struct_size = size;
    out->steps_used = report.stepsUsed;
    machine->lastIdle = report.state == vm::VmDriveState::Idle;
    machine->lastBlocked = budget.has_value() && report.state == vm::VmDriveState::Blocked;
    machine->stepsTaken = vm::metering::saturatingAdd(machine->stepsTaken, report.stepsUsed);
    out->deadline_ms = report.deadlineMs;
    out->isolates_driven = static_cast<uint64_t>(report.isolatesDriven);
    switch (report.state) {
      case vm::VmDriveState::Runnable:
        out->state = RILL_DRIVE_RUNNABLE;
        break;
      case vm::VmDriveState::Idle:
        out->state = RILL_DRIVE_IDLE;
        break;
      case vm::VmDriveState::Blocked:
        out->state = RILL_DRIVE_BLOCKED;
        break;
      case vm::VmDriveState::Exited:
      case vm::VmDriveState::Exhausted:
        out->state = report.state == vm::VmDriveState::Exited ? RILL_DRIVE_EXITED
                                                            : RILL_DRIVE_EXHAUSTED;
        if (!machine->driveResultCollected) {
          if (auto result = machine->session->driveResultWithHost()) {
            machine->result = std::move(*result);
            machine->driveResultCollected = true;
          }
        }
        machine->exhaustionReported = report.state == vm::VmDriveState::Exhausted;
        if (machine->config.stepShare)
          machine->config.stepShare->retire();
        break;
    }
    return RILL_OK;
  });
}

// spec: CONTRACT-HOST-016(4)
rill_status rill_machine_step_reserved(rill_machine* machine, uint64_t slice, uint64_t reserved,
                                        rill_work_refill refill, void* context, rill_drive_result* out) {
  if (!machine || !slice || slice > reserved) return RILL_E_INVALID_ARGUMENT;
  const auto& share = machine->config.stepShare;
  if (!machine->deferred || !share || share->reservation) return RILL_E_STATE;
  vm::metering::WorkReservation work{reserved, refill, context};
  share->reservation = &work;
  const auto status = driveMachine(machine, slice, out);
  share->reservation = nullptr;
  if (!work.refused) return status;
  machine->phase = Phase::Failed;
  return guarded([&] { return imageFailure(*machine, "host work reservation exhausted"); });
}

rill_status rill_machine_step(rill_machine* machine, uint64_t budget, rill_drive_result* out) {
  return driveMachine(machine, budget, out);
}

rill_status rill_machine_poll(rill_machine* machine, rill_drive_result* out) {
  return driveMachine(machine, std::nullopt, out);
}

rill_status rill_machine_exit(rill_machine* machine, rill_exit_record* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_exit_record))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Stepping || !machine->session)
    return RILL_E_STATE;
  if (machine->session->driveResult() == nullptr)
    return RILL_E_STATE;
  return guarded([&] {
    machine->phase = Phase::Done;
    fillExitRecord(*machine, out);
    return RILL_OK;
  });
}

rill_status rill_machine_request_shutdown(rill_machine* machine) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] {
    machine->shutdown->request();
    return RILL_OK;
  });
}

// spec: CONTRACT-HOST-009(1), CONTRACT-HOST-009(2)
rill_status rill_machine_accounting(const rill_machine* machine, rill_accounting* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_accounting))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase == Phase::Loading || machine->phase == Phase::Ready ||
      machine->phase == Phase::Running)
    return RILL_E_STATE;
  return guarded([&] {
    // A driven or debugged session still holds its heap and budgets, so it
    // answers for itself; a finished blocking run kept its counts.
    const auto usage = machine->session ? machine->session->resourceUsage()
                                        : machine->result.usage;
    const auto size = out->struct_size;
    *out = rill_accounting{};
    out->struct_size = size;
    if (machine->stepped) {
      out->flags = RILL_ACCOUNTING_STEPS;
      out->steps = machine->stepsTaken;
    }
    out->peak_heap_bytes = usage.peakHeapBytes;
    out->peak_live_allocations = usage.peakLiveAllocations;
    out->native_calls = usage.nativeCalls;
    out->peak_call_depth = usage.peakCallDepth;
    out->peak_isolates = usage.peakIsolates;
    out->peak_fibers = usage.peakFibers;
    out->peak_queue_capacity = usage.peakQueueCapacity;
    out->peak_inflight_requests = usage.peakInflightRequests;
    return RILL_OK;
  });
}

// spec: CONTRACT-HOST-009(5)
rill_status rill_machine_step_accounting(const rill_machine* machine, rill_step_accounting* out) {
  if (!machine || !out || out->struct_size != sizeof(rill_step_accounting))
    return RILL_E_INVALID_ARGUMENT;
  if (!machine->config.stepShare)
    return RILL_E_STATE;
  return guarded([&] {
    const auto accounting = machine->config.stepShare->accounting();
    *out = {sizeof(rill_step_accounting), 0, accounting.used, accounting.available};
    return RILL_OK;
  });
}

rill_status rill_exit_trap_name(const rill_machine* machine, char* buf, size_t cap,
                                size_t* len) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Done)
    return RILL_E_STATE;
  if (!machine->result.trapped)
    return copyText({}, buf, cap, len);
  if (machine->result.codeName.empty())
    return copyText(vm::trapCodeName(machine->result.code), buf, cap, len);
  return guarded([&] { return copyText(vm::exitTrapName(machine->result), buf, cap, len); });
}

rill_status rill_exit_message(const rill_machine* machine, char* buf, size_t cap,
                              size_t* len) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Done)
    return RILL_E_STATE;
  if (!machine->result.allocationFailure.empty())
    return copyText(machine->result.allocationFailure, buf, cap, len);
  return guarded([&] {
    return copyText(vm::exitTrapMessage(machine->result), buf, cap, len);
  });
}

rill_status rill_exit_report(const rill_machine* machine, char* buf, size_t cap,
                             size_t* len) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Done)
    return RILL_E_STATE;
  if (const auto reason = machine->result.allocationFailure; !reason.empty()) {
    char report[160];
    const auto size = std::snprintf(report, sizeof(report), "trap %s: %.*s\nstack:\n",
        vm::trapCodeName(machine->result.code), static_cast<int>(reason.size()), reason.data());
    return size < 0 || static_cast<size_t>(size) >= sizeof(report)
        ? RILL_E_INTERNAL : copyText({report, static_cast<size_t>(size)}, buf, cap, len);
  }
  return guarded([&] {
    if (!machine->result.trapped)
      return copyText({}, buf, cap, len);
    return copyText(vm::formatTrap(machine->data().graph.loadResult.program, machine->result),
                    buf, cap, len);
  });
}

rill_status rill_exit_trap_details(const rill_machine* machine, char* buf, size_t cap,
                                   size_t* len) {
  static_assert(vm::kTrapDetailsBytes == RILL_TRAP_DETAILS_MAX_BYTES);
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Done)
    return RILL_E_STATE;
  return guarded([&] {
    return copyText(vm::trapDetailsJson(machine->data().graph.loadResult.program, machine->result),
                    buf, cap, len);
  });
}

rill_status rill_exit_frame(const rill_machine* machine, size_t index, rill_frame* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_frame))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Done)
    return RILL_E_STATE;
  if (index >= machine->result.stack.size())
    return RILL_E_INVALID_ARGUMENT;
  const auto& frame = machine->result.stack[index];
  const auto size = out->struct_size;
  *out = rill_frame{};
  out->struct_size = size;
  out->module_index = frame.moduleIndex;
  out->pc = frame.pc;
  if (frame.span.source && frame.span.end > frame.span.start) {
    out->source_id = frame.span.source.raw();
    out->span_start = frame.span.start;
    out->span_end = frame.span.end;
  }
  return RILL_OK;
}

rill_status rill_exit_frame_function(const rill_machine* machine, size_t index, char* buf,
                                     size_t cap, size_t* len) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Done)
    return RILL_E_STATE;
  if (index >= machine->result.stack.size())
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] {
    const auto& frame = machine->result.stack[index];
    std::string name = frame.funcName;
    const auto& modules = machine->data().graph.loadResult.program.modules;
    if (name.empty() && frame.moduleIndex < modules.size() && modules[frame.moduleIndex].image &&
        frame.funcId < modules[frame.moduleIndex].image->functions.size()) {
      name = modules[frame.moduleIndex].image->functions[frame.funcId].name;
    }
    return copyText(name.empty() ? std::string_view("<anon>") : std::string_view(name), buf,
                    cap, len);
  });
}

/* --- Program inspection --- */

rill_status rill_module_count(const rill_machine* machine, size_t* out) {
  if (!machine || !out)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase == Phase::Loading)
    return RILL_E_STATE;
  *out = machine->data().graph.loadResult.program.modules.size();
  return RILL_OK;
}

rill_status rill_module_name(const rill_machine* machine, uint32_t module_index, char* buf,
                             size_t cap, size_t* len) {
  const auto* image = imageAt(machine, module_index);
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase == Phase::Loading)
    return RILL_E_STATE;
  if (!image)
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] { return copyText(stringAt(*image, image->moduleNameSid), buf, cap, len); });
}

rill_status rill_module_required_grant_count(const rill_machine* machine, uint32_t module_index,
                                            size_t* out) {
  if (!machine || !out)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase == Phase::Loading)
    return RILL_E_STATE;
  const auto* image = imageAt(machine, module_index);
  if (!image)
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] {
    *out = caldril::vm::requiredIntrinsicGrants(*image).size();
    return RILL_OK;
  });
}

rill_status rill_module_required_grant(const rill_machine* machine, uint32_t module_index,
                                      size_t index, rill_required_grant* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_required_grant))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase == Phase::Loading)
    return RILL_E_STATE;
  const auto* image = imageAt(machine, module_index);
  if (!image)
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] {
    const auto grants = caldril::vm::requiredIntrinsicGrants(*image);
    if (index >= grants.size())
      return RILL_E_NOT_FOUND;
    const auto size = out->struct_size;
    *out = rill_required_grant{};
    out->struct_size = size;
    out->kind = static_cast<uint32_t>(grants[index].service);
    out->rights = grants[index].rights;
    return RILL_OK;
  });
}

// spec: CONTRACT-HOST-009(3)
rill_status rill_module_digest_get(const rill_machine* machine, uint32_t module_index,
                                  rill_module_digest* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_module_digest))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase == Phase::Loading)
    return RILL_E_STATE;
  const auto* image = imageAt(machine, module_index);
  if (!image || !image->hasContentDigest)
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] {
    // The program numbers modules in link order; the bytes' digests were
    // taken in load order, and module names are unique, so the name joins them.
    const auto name = stringAt(*image, image->moduleNameSid);
    for (std::size_t loaded = 0; loaded < machine->data().moduleNames.size(); ++loaded) {
      if (machine->data().moduleNames[loaded] != name)
        continue;
      const auto size = out->struct_size;
      *out = rill_module_digest{};
      out->struct_size = size;
      std::memcpy(out->content_sha256, image->contentDigest.data(), 32);
      std::memcpy(out->bytes_sha256, machine->data().moduleByteDigests[loaded].data(), 32);
      return RILL_OK;
    }
    return RILL_E_INTERNAL;
  });
}

rill_status rill_module_source_path(const rill_machine* machine, uint32_t module_index,
                                    uint32_t source_id, char* buf, size_t cap, size_t* len) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase == Phase::Loading)
    return RILL_E_STATE;
  const auto* image = imageAt(machine, module_index);
  // A span's source id is its document's string-pool index, counted from one
  // so that zero can mean "no span".
  if (!image || source_id == 0 || source_id > image->stringPool.size())
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] { return copyText(stringAt(*image, source_id - 1), buf, cap, len); });
}

rill_status rill_function_count(const rill_machine* machine, uint32_t module_index,
                               size_t* out) {
  if (!machine || !out)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase == Phase::Loading)
    return RILL_E_STATE;
  const auto* image = imageAt(machine, module_index);
  if (!image)
    return RILL_E_INVALID_ARGUMENT;
  *out = image->functions.size();
  return RILL_OK;
}

rill_status rill_function_name(const rill_machine* machine, uint32_t module_index,
                              uint32_t function_index, char* buf, size_t cap, size_t* len) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase == Phase::Loading)
    return RILL_E_STATE;
  const auto* fn = functionAt(machine, module_index, function_index);
  if (!fn)
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] {
    return copyText(fn->name.empty() ? std::string_view("<anon>") : std::string_view(fn->name),
                    buf, cap, len);
  });
}

// spec: CONTRACT-HOST-006(5)
rill_status rill_function_module_name(const rill_machine* machine, uint32_t module_index,
                                     uint32_t function_index, char* buf, size_t cap, size_t* len) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase == Phase::Loading)
    return RILL_E_STATE;
  const auto* image = imageAt(machine, module_index);
  if (!image || function_index >= image->functions.size())
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] { return copyText(image->functionModule(function_index), buf, cap, len); });
}

rill_status rill_function_span_count(const rill_machine* machine, uint32_t module_index,
                                    uint32_t function_index, size_t* out) {
  if (!machine || !out)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase == Phase::Loading)
    return RILL_E_STATE;
  const auto* fn = functionAt(machine, module_index, function_index);
  if (!fn)
    return RILL_E_INVALID_ARGUMENT;
  *out = fn->debug.spans.size();
  return RILL_OK;
}

rill_status rill_function_span(const rill_machine* machine, uint32_t module_index,
                              uint32_t function_index, size_t index, rill_debug_span* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_debug_span))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase == Phase::Loading)
    return RILL_E_STATE;
  const auto* fn = functionAt(machine, module_index, function_index);
  if (!fn || index >= fn->debug.spans.size())
    return RILL_E_INVALID_ARGUMENT;
  const auto& span = fn->debug.spans[index];
  const auto size = out->struct_size;
  *out = rill_debug_span{};
  out->struct_size = size;
  out->pc_start = span.pcStart;
  out->pc_end = span.pcEnd;
  out->source_id = span.span.source.raw();
  out->span_start = span.span.start;
  out->span_end = span.span.end;
  return RILL_OK;
}

rill_status rill_function_disassembly(const rill_machine* machine, uint32_t module_index,
                                     uint32_t function_index, char* buf, size_t cap,
                                     size_t* len) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase == Phase::Loading)
    return RILL_E_STATE;
  const auto* image = imageAt(machine, module_index);
  const auto* fn = functionAt(machine, module_index, function_index);
  if (!image || !fn)
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] { return copyText(vm::disasm(*fn, *image), buf, cap, len); });
}

/* --- Debugging --- */

rill_status rill_debug_begin(rill_machine* machine) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Ready)
    return RILL_E_STATE;
  const auto status = guarded([&] {
    if (const auto ready = checkDriveMode(*machine, false); ready != RILL_OK)
      return ready;
    if (!driveHasNativeGrants(*machine))
      return RILL_E_MODULE;
    if (!checkFpDrive(*machine))
      return RILL_E_STATE;
    vm::VmHost host;
    host.services = machine->services;
    host.natives = machine->natives;
    host.nativeMachine = machine;
    host.nativeCalls = &caldril::host::nativeCallSequence(*machine);
    if (machine->trace)
      host.trace = [machine](const vm::VmStepInfo& step) { traceStep(*machine, step); };
    if (const auto opened = openRootNatives(*machine, host); opened != RILL_OK)
      return opened;
    machine->phase = Phase::Failed;
    machine->session.emplace(vm::VmSession::create(machine->data().graph.loadResult.program,
                                                   machine->data().entry, runConfig(*machine), host));
    machine->phase = Phase::Debugging;
    return RILL_OK;
  });
  return status;
}

rill_status rill_debug_step(rill_machine* machine, rill_debug_stop* out) {
  return drive(machine, out, [](auto& session, auto& step) { return session.step(step); });
}

rill_status rill_debug_resume(rill_machine* machine, rill_debug_stop* out) {
  return drive(machine, out, [](auto& session, auto& step) { return session.resume(step); });
}

rill_status rill_debug_resume_to(rill_machine* machine, int32_t fiber_id, uint32_t depth,
                                 rill_debug_stop* out) {
  return drive(machine, out, [&](auto& session, auto& step) {
    return session.resumeTo(fiber_id, depth, step);
  });
}

rill_status rill_debug_exit(rill_machine* machine, rill_exit_record* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_exit_record))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  if (!machine->debugExited)
    return RILL_E_STATE;
  const auto status = guarded([&] {
    // A session at a terminal outcome repeats it, so this collects the same
    // record a straight run would have produced (VM-DIAG-003).
    machine->result = machine->session->run();
    return RILL_OK;
  });
  machine->phase = Phase::Done;
  machine->session.reset();
  if (status != RILL_OK)
    return status;
  fillExitRecord(*machine, out);
  return RILL_OK;
}

rill_status rill_debug_breakpoint_add(rill_machine* machine, uint32_t module_index,
                                     uint32_t function_index, uint32_t pc) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  const auto* fn = functionAt(machine, module_index, function_index);
  if (!fn || pc >= fn->code.size())
    return RILL_E_INVALID_ARGUMENT;
  return guarded([&] {
    machine->session->breakpoints().add(static_cast<uint16_t>(module_index),
                                        static_cast<uint16_t>(function_index), pc);
    return RILL_OK;
  });
}

rill_status rill_debug_breakpoint_remove(rill_machine* machine, uint32_t module_index,
                                        uint32_t function_index, uint32_t pc) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    return machine->session->breakpoints().remove(static_cast<uint16_t>(module_index),
                                                  static_cast<uint16_t>(function_index), pc)
               ? RILL_OK
               : RILL_E_NOT_FOUND;
  });
}

rill_status rill_debug_breakpoint_clear(rill_machine* machine) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  machine->session->breakpoints().clear();
  return RILL_OK;
}

rill_status rill_debug_frame_count(const rill_machine* machine, size_t* out) {
  if (!machine || !out)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  *out = machine->session->frameCount();
  return RILL_OK;
}

rill_status rill_debug_frame(const rill_machine* machine, size_t index,
                            rill_debug_frame_info* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_debug_frame_info))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    vm::VmStackFrame frame;
    if (!machine->session->frame(index, frame))
      return RILL_E_INVALID_ARGUMENT;
    const auto size = out->struct_size;
    *out = rill_debug_frame_info{};
    out->struct_size = size;
    out->module_index = frame.moduleIndex;
    out->function_index = frame.funcId;
    out->pc = frame.pc;
    out->resume_pc = frame.resumePc;
    if (frame.span.source && frame.span.end > frame.span.start) {
      out->source_id = frame.span.source.raw();
      out->span_start = frame.span.start;
      out->span_end = frame.span.end;
    }
    return RILL_OK;
  });
}

rill_status rill_debug_frame_function(const rill_machine* machine, size_t index, char* buf,
                                     size_t cap, size_t* len) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    vm::VmStackFrame frame;
    if (!machine->session->frame(index, frame))
      return RILL_E_INVALID_ARGUMENT;
    return copyText(frame.funcName.empty() ? std::string_view("<anon>")
                                           : std::string_view(frame.funcName),
                    buf, cap, len);
  });
}

rill_status rill_debug_slot_count(const rill_machine* machine, size_t frame,
                                 rill_debug_slot_kind kind, uint32_t* out) {
  if (!machine || !out)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  const auto slotKind = slotKindOf(kind);
  if (!slotKind)
    return RILL_E_INVALID_ARGUMENT;
  uint32_t count = 0;
  if (!machine->session->slotCount(frame, *slotKind, count))
    return RILL_E_INVALID_ARGUMENT;
  *out = count;
  return RILL_OK;
}

rill_status rill_debug_slot_read(const rill_machine* machine, size_t frame,
                                rill_debug_slot_kind kind, uint32_t index,
                                rill_debug_slot* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_debug_slot))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  const auto slotKind = slotKindOf(kind);
  if (!slotKind)
    return RILL_E_INVALID_ARGUMENT;
  vm::VmSlotValue value;
  if (!machine->session->slot(frame, *slotKind, index, value))
    return RILL_E_INVALID_ARGUMENT;
  fillSlot(*out, value);
  return RILL_OK;
}


/* --- Reading a value a stopped program holds (ABI 1.2) --- */

rill_status rill_debug_slot_type(const rill_machine* machine, size_t frame,
                                rill_debug_slot_kind kind, uint32_t index, uint32_t* out) {
  if (!machine || !out)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  const auto slotKind = slotKindOf(kind);
  if (!slotKind)
    return RILL_E_INVALID_ARGUMENT;
  vm::VmSlotValue value;
  if (!machine->session->slot(frame, *slotKind, index, value))
    return RILL_E_INVALID_ARGUMENT;
  *out = value.typeId;
  return RILL_OK;
}

// spec: VM-DIAG-013(2)
rill_status rill_debug_value_info(const rill_machine* machine, int32_t handle,
                                 rill_debug_value* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_debug_value))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    vm::VmValueInfo info;
    if (!machine->session->valueInfo(handle, info))
      return RILL_E_INVALID_ARGUMENT;
    const auto size = out->struct_size;
    *out = rill_debug_value{};
    out->struct_size = size;
    out->kind = static_cast<uint32_t>(info.kind);
    out->alive = info.alive ? 1u : 0u;
    out->type_id = info.typeId;
    out->length = info.length;
    out->store_id = 0;
    return RILL_OK;
  });
}

rill_status rill_type_name(const rill_machine* machine, uint32_t type_id, char* buf,
                          size_t cap, size_t* len) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] { return copyText(machine->session->typeName(type_id), buf, cap, len); });
}

rill_status rill_debug_string_read(const rill_machine* machine, int32_t handle,
                                  uint32_t offset, char* buf, size_t cap, size_t* len) {
  if (!machine || !len)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    std::string text;
    uint32_t total = 0;
    // Ask for everything from the offset on; copyText reports the length a
    // buffer would have needed, which is the size of what comes back.
    if (!machine->session->stringBytes(handle, offset, std::numeric_limits<uint32_t>::max(),
                                       text, total)) {
      return RILL_E_INVALID_ARGUMENT;
    }
    return copyText(text, buf, cap, len);
  });
}

rill_status rill_debug_array_element(const rill_machine* machine, int32_t handle,
                                    uint32_t index, rill_debug_value_slot* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_debug_value_slot))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    vm::VmSlotValue value;
    if (!machine->session->arrayElement(handle, index, value))
      return RILL_E_INVALID_ARGUMENT;
    fillValueSlot(*out, value);
    return RILL_OK;
  });
}

// spec: VM-DIAG-013(4)
rill_status rill_debug_object_field(const rill_machine* machine, int32_t handle,
                                   uint32_t index, rill_debug_value_slot* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_debug_value_slot))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    vm::VmFieldValue field;
    if (!machine->session->objectField(handle, index, field))
      return RILL_E_INVALID_ARGUMENT;
    fillValueSlot(*out, field.value);
    return RILL_OK;
  });
}

rill_status rill_debug_object_field_name(const rill_machine* machine, int32_t handle,
                                        uint32_t index, char* buf, size_t cap,
                                        size_t* len) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    vm::VmFieldValue field;
    if (!machine->session->objectField(handle, index, field))
      return RILL_E_INVALID_ARGUMENT;
    return copyText(field.name, buf, cap, len);
  });
}

// spec: VM-DIAG-007(4), VM-DIAG-011(1)
rill_status rill_debug_awaiting_fiber(const rill_machine* machine, int32_t fiber_id,
                                      int32_t* out) {
  if (!machine || !out)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    int32_t waiting = -1;
    if (!machine->session->awaitingFiber(fiber_id, waiting))
      return RILL_E_NOT_FOUND;
    *out = waiting;
    return RILL_OK;
  });
}

rill_status rill_debug_inspect_fiber(rill_machine* machine, int32_t fiber_id) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    return machine->session->inspectFiber(fiber_id) ? RILL_OK : RILL_E_NOT_FOUND;
  });
}

rill_status rill_debug_task_info(const rill_machine* machine, int32_t fiber_id,
                                 rill_debug_task* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_debug_task))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    vm::VmTaskState task;
    if (!machine->session->taskState(fiber_id, task))
      return RILL_E_NOT_FOUND;
    out->state = static_cast<uint32_t>(task.kind);
    out->thrown = task.payload;
    return RILL_OK;
  });
}

// spec: CONTRACT-HOST-006(3), VM-DIAG-013(7)
rill_status rill_debug_task_object(const rill_machine* machine, int32_t handle,
                                   rill_debug_task* out, rill_debug_value_slot* result) {
  if (!machine || !out || out->struct_size < sizeof(*out) || !result ||
      result->struct_size < sizeof(*result))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    vm::VmTaskState task;
    vm::VmSlotValue value;
    if (!machine->session->taskObject(handle, task, value))
      return RILL_E_NOT_FOUND;
    out->state = static_cast<uint32_t>(task.kind);
    out->thrown = task.payload;
    fillValueSlot(*result, value);
    return RILL_OK;
  });
}

// spec: VM-DIAG-013(2)
rill_status rill_debug_unbox(const rill_machine* machine, int32_t handle,
                             rill_debug_value_slot* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_debug_value_slot))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    vm::VmSlotValue value;
    if (!machine->session->unbox(handle, value))
      return RILL_E_NOT_FOUND;
    fillValueSlot(*out, value);
    return RILL_OK;
  });
}

// spec: VM-DIAG-013(8)
rill_status rill_debug_byte_view(const rill_machine* machine, int32_t handle,
                                 rill_debug_bytes* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_debug_bytes))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    vm::VmByteView view;
    if (!machine->session->byteView(handle, view))
      return RILL_E_NOT_FOUND;
    out->kind = view.kind;
    out->length = view.length;
    out->byte_offset = view.offset;
    return RILL_OK;
  });
}

rill_status rill_debug_byte_element(const rill_machine* machine, int32_t handle, uint32_t index,
                                    rill_debug_value_slot* out) {
  if (!machine || !out || out->struct_size < sizeof(rill_debug_value_slot))
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    vm::VmSlotValue value;
    if (!machine->session->byteElement(handle, index, value))
      return RILL_E_NOT_FOUND;
    fillValueSlot(*out, value);
    return RILL_OK;
  });
}

rill_status rill_debug_bigint_text(const rill_machine* machine, int32_t handle, char* buf,
                                   size_t cap, size_t* len) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    std::string text;
    if (!machine->session->bigIntText(handle, text))
      return RILL_E_NOT_FOUND;
    return copyText(text, buf, cap, len);
  });
}

// spec: VM-DIAG-013(4)
rill_status rill_debug_module_state(const rill_machine* machine, uint32_t module_index,
                                    int32_t* out) {
  if (!machine || !out)
    return RILL_E_INVALID_ARGUMENT;
  if (machine->phase != Phase::Debugging || !machine->session)
    return RILL_E_STATE;
  return guarded([&] {
    int32_t state = 0;
    if (!machine->session->moduleState(module_index, state))
      return RILL_E_NOT_FOUND;
    *out = state;
    return RILL_OK;
  });
}

}  // extern "C"
