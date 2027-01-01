#include <caldril/caldril_native.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using Bytes = std::vector<uint8_t>;
using Modules = std::vector<Bytes>;
constexpr int warmups = 20;
constexpr int samples = 10000;
constexpr uint64_t driveBudget = 50000;
constexpr char nativeLibrary[] = "benchmark.scopes";

[[noreturn]] void fail(std::string_view message) {
  std::cerr << message << '\n';
  std::exit(1);
}

void require(rill_status status, const char* verb, rill_machine* machine = nullptr,
             rill_program* program = nullptr) {
  if (status == RILL_OK)
    return;
  char diagnostic[4096]{};
  size_t length = 0;
  if (machine)
    rill_machine_diagnostic(machine, diagnostic, sizeof(diagnostic), &length);
  else if (program)
    rill_program_diagnostic(program, diagnostic, sizeof(diagnostic), &length);
  std::cerr << verb << " status=" << status << ' ' << diagnostic << '\n';
  std::exit(1);
}

double us(Clock::time_point start, Clock::time_point end = Clock::now()) {
  return std::chrono::duration<double, std::micro>(end - start).count();
}

int returnString(rill_native_call call, std::string_view text) {
  rill_value value = 0;
  if (rill_new_string(call, text.data(), text.size(), &value) != 0)
    return rill_native_fail(call, "benchmark string allocation failed");
  rill_native_return(call, value);
  return 0;
}

int operationId(void*, rill_native_call call) {
  return returnString(call, "createOrder");
}

struct ScopeRequest {
  explicit ScopeRequest(int count) {
    for (int i = 0; i < count; ++i) {
      const std::string_view scope = i + 1 == count ? "orders.write" : "orders.read";
      bytes.append(scope);
      lengths.push_back(scope.size());
    }
  }
  std::string bytes;
  std::vector<size_t> lengths;
};

int scopes(void* userdata, rill_native_call call) {
  const auto& request = *static_cast<const ScopeRequest*>(userdata);
  return rill_native_return_string_array(call, request.bytes.data(), request.bytes.size(),
                                         request.lengths.data(), request.lengths.size());
}

int returnDecision(rill_native_call call, uint64_t id) {
  rill_value value = 0;
  if (rill_new_host(call, rill_native_result_type(call), id, &value) != 0)
    return rill_native_fail(call, "benchmark decision allocation failed");
  rill_native_return(call, value);
  return 0;
}

int allow(void*, rill_native_call call) {
  return returnDecision(call, 1);
}

int deny(void*, rill_native_call call) {
  size_t length = 0;
  const char* text = rill_value_string(call, rill_native_arg(call, 0), &length);
  if (!text || std::string_view(text, length) != "required-business-scope")
    return rill_native_fail(call, "unexpected benchmark denial reason");
  return returnDecision(call, 2);
}

const rill_native_method requestMethods[] = {
    {"IRequest.operationId", "s:", 0, operationId, nullptr},
    {"IRequest.scopes", "S:", 0, scopes, nullptr},
};
const rill_native_method decisionMethods[] = {
    {"IDecision.allow", "o:", 0, allow, nullptr},
    {"IDecision.deny", "o:s", 0, deny, nullptr},
};
const rill_native_interface interfaces[] = {
    {"IRequest", 0, nullptr, nullptr, requestMethods, std::size(requestMethods)},
    {"IDecision", 0, nullptr, nullptr, decisionMethods, std::size(decisionMethods)},
};
const rill_native_library library{
    sizeof(rill_native_library), nativeLibrary, 1, nullptr, 0, interfaces, std::size(interfaces),
    nullptr, nullptr, nullptr,
};

rill_machine* create(rill_program* program) {
  rill_machine* machine = nullptr;
  require(rill_machine_create_from_program(program, nullptr, &machine), "prepared create");
  return machine;
}

void bindRequest(rill_machine* machine, ScopeRequest* scopes) {
  if (scopes)
    require(rill_native_set_userdata(machine, nativeLibrary, scopes), "set request userdata", machine);
}

void begin(rill_machine* machine) {
  require(rill_machine_begin(machine), "begin", machine);
}

rill_drive_result step(rill_machine* machine, uint64_t budget) {
  rill_drive_result report{};
  report.struct_size = sizeof(report);
  require(rill_machine_step(machine, budget, &report), "step", machine);
  if (report.state != RILL_DRIVE_RUNNABLE && report.state != RILL_DRIVE_EXITED)
    fail("Guest unexpectedly blocked");
  return report;
}

void stepInitializer(rill_machine* machine, uint64_t units) {
  const auto report = step(machine, units);
  if (report.state != RILL_DRIVE_RUNNABLE || report.steps_used != units)
    fail("Initializer slice did not stop at its calibrated budget");
}

rill_exit_result collectResult(rill_machine* machine) {
  rill_exit_record out{};
  out.struct_size = sizeof(out);
  require(rill_machine_exit(machine, &out), "exit", machine);
  if (out.status != RILL_EXIT_RETURNED) {
    char message[4096]{};
    size_t length = 0;
    rill_exit_message(machine, message, sizeof(message), &length);
    std::cerr << "guest exit status=" << out.status << ' ' << message << '\n';
    std::exit(1);
  }
  rill_exit_result result{};
  result.struct_size = sizeof(result);
  require(rill_machine_result(machine, &result), "typed result", machine);
  return result;
}

rill_exit_result finish(rill_machine* machine) {
  while (step(machine, driveBudget).state != RILL_DRIVE_EXITED) {}
  return collectResult(machine);
}

void checkDecision(const rill_exit_result& result, const ScopeRequest* scopes) {
  if (scopes && (result.kind != RILL_RESULT_HOST_OBJECT || result.library != 0 ||
                 result.host_id != (scopes->lengths.empty() ? 2u : 1u)))
    fail("Unexpected scope policy decision");
}

rill_accounting accounting(rill_machine* machine) {
  rill_accounting used{};
  used.struct_size = sizeof(used);
  require(rill_machine_accounting(machine, &used), "accounting", machine);
  if (!(used.flags & RILL_ACCOUNTING_STEPS))
    fail("Stepped accounting is unavailable");
  return used;
}

void printUsage(const rill_accounting& used) {
  std::cout << " steps=" << used.steps << " peak_heap_bytes=" << used.peak_heap_bytes
            << " peak_live_allocations=" << used.peak_live_allocations
            << " native_calls=" << used.native_calls << '\n';
}

struct Initializer {
  std::string module;
  rill_accounting through;
  uint64_t units;
};

struct Trace {
  unsigned boundaries = 0;
  enum { Other, InitStart, InitReturn } event = Other;
  std::string module;
};

void traceStep(void* userdata, const rill_trace_step* step) {
  auto& trace = *static_cast<Trace*>(userdata);
  ++trace.boundaries;
  if (std::string_view(step->function_name) != "<init>")
    return;
  trace.module = step->module_name;
  if (step->pc == 0)
    trace.event = Trace::InitStart;
  if (std::string_view(step->opcode_name) == "RET")
    trace.event = Trace::InitReturn;
}

// The TypeScript frontend names its MODULE_INIT function <init>. One-unit
// slices can overdraw for a C0 charge, so verify each slice dispatched one
// boundary and use its actual cumulative accounting at the initializer RET.
std::vector<Initializer> calibrate(rill_program* program, ScopeRequest* scopes, rill_accounting& total) {
  auto* machine = create(program);
  bindRequest(machine, scopes);
  Trace trace;
  require(rill_machine_set_trace(machine, traceStep, &trace), "trace calibration", machine);
  begin(machine);
  std::vector<Initializer> initializers;
  std::optional<std::string> active;
  uint64_t previousUnits = 0;
  uint64_t stepsBefore = 0;
  for (;;) {
    trace.boundaries = 0;
    trace.event = Trace::Other;
    const auto report = step(machine, 1);
    if (trace.boundaries != 1)
      fail("Calibration requires a synchronous, single-fiber guest");
    if (trace.event == Trace::InitStart) {
      if (active || stepsBefore != previousUnits)
        fail("An initializer did not start at the preceding boundary");
      active = trace.module;
    }
    stepsBefore += report.steps_used;
    if (trace.event == Trace::InitReturn) {
      if (active != trace.module)
        fail("Return occurred outside its initializer");
      const auto used = accounting(machine);
      initializers.push_back({trace.module, used, used.steps - previousUnits});
      previousUnits = used.steps;
      active.reset();
    }
    if (report.state == RILL_DRIVE_EXITED)
      break;
  }
  if (active)
    fail("Calibration left an initializer unfinished");
  checkDecision(collectResult(machine), scopes);
  total = accounting(machine);
  rill_machine_destroy(machine);
  return initializers;
}

void printModuleUsage(rill_program* program, const std::vector<Initializer>& initializers) {
  auto* machine = create(program);
  size_t count = 0;
  require(rill_module_count(machine, &count), "module count", machine);
  for (uint32_t i = 0; i < count; ++i) {
    char name[512]{};
    size_t length = 0;
    require(rill_module_name(machine, i, name, sizeof(name), &length), "module name", machine);
    if (std::none_of(initializers.begin(), initializers.end(), [&](const auto& initializer) {
          return initializer.module == name;
        }))
      std::cout << "no initializer " << name << '\n';
  }
  for (const auto& initializer : initializers) {
    std::cout << "init " << initializer.module << " charged_units=" << initializer.units
              << " cumulative";
    printUsage(initializer.through);
  }
  rill_machine_destroy(machine);
}

void printTimes(const std::string& label, std::vector<double>& times) {
  std::sort(times.begin(), times.end());
  const auto n = times.size();
  const auto median = (times[(n - 1) / 2] + times[n / 2]) / 2;
  const auto p95 = times[(95 * n + 99) / 100 - 1];
  const auto p99 = times[(99 * n + 99) / 100 - 1];
  std::cout << label << " n=" << n << " median_us=" << median << " p95_us=" << p95
            << " p99_us=" << p99 << '\n';
}

struct Scenario {
  Scenario(rill_program* program, std::optional<int> count = {}, bool wholeOnly = false) {
    if (count) scopes.emplace(*count);
    if (!wholeOnly) {
      initializers = calibrate(program, request(), usage);
      initializerTimes.resize(initializers.size());
    }
  }

  ScopeRequest* request() { return scopes ? &*scopes : nullptr; }
  uint64_t initUnits() const { return initializers.empty() ? 0 : initializers.back().through.steps; }

  std::optional<ScopeRequest> scopes;
  std::vector<Initializer> initializers;
  std::vector<std::vector<double>> initializerTimes;
  std::vector<double> total, ready, configureAndBegin, init, entry, teardown;
  rill_accounting usage{};
  rill_exit_result result{};
};

// Rotate the first case and reverse the order on alternate rounds so that
// each path runs both before and after the others.
size_t alternatingIndex(int round, size_t position, size_t size) {
  const auto order = round % 2 == 0 ? position : size - position - 1;
  return (round / 2 + order) % size;
}

void measureWhole(rill_program* program, Scenario& scenario, bool timed, bool establishUsage = false) {
  const auto start = Clock::now();
  auto* machine = create(program);
  bindRequest(machine, scenario.request());
  begin(machine);
  const auto result = finish(machine);
  const auto elapsed = us(start);
  checkDecision(result, scenario.request());
  const auto used = accounting(machine);
  if (establishUsage)
    scenario.usage = used;
  if (used.steps != scenario.usage.steps || used.peak_heap_bytes != scenario.usage.peak_heap_bytes ||
      used.peak_live_allocations != scenario.usage.peak_live_allocations ||
      used.native_calls != scenario.usage.native_calls)
    fail("Untraced accounting differs from calibration");
  if (scenario.scopes && used.native_calls != 3)
    fail("Unexpected native-call count");
  const auto destroyStart = Clock::now();
  rill_machine_destroy(machine);
  const auto teardown = us(destroyStart);
  scenario.result = result;
  if (timed) {
    scenario.total.push_back(elapsed);
    scenario.teardown.push_back(teardown);
  }
}

void measureSplit(rill_program* program, Scenario& scenario, bool timed) {
  const auto start = Clock::now();
  auto* machine = create(program);
  const auto ready = Clock::now();
  bindRequest(machine, scenario.request());
  begin(machine);
  const auto initStart = Clock::now();
  const auto units = scenario.initUnits();
  if (units)
    stepInitializer(machine, units);
  const auto entryStart = Clock::now();
  const auto result = finish(machine);
  const auto end = Clock::now();
  checkDecision(result, scenario.request());
  if (accounting(machine).steps != scenario.usage.steps)
    fail("Split request accounting differs from calibration");
  rill_machine_destroy(machine);
  if (timed) {
    scenario.ready.push_back(us(start, ready));
    scenario.configureAndBegin.push_back(us(ready, initStart));
    scenario.init.push_back(units ? us(initStart, entryStart) : 0);
    scenario.entry.push_back(us(entryStart, end));
  }
}

void measureModules(rill_program* program, Scenario& scenario, bool timed) {
  auto* machine = create(program);
  bindRequest(machine, scenario.request());
  begin(machine);
  for (size_t i = 0; i < scenario.initializers.size(); ++i) {
    const auto start = Clock::now();
    stepInitializer(machine, scenario.initializers[i].units);
    const auto elapsed = us(start);
    if (timed)
      scenario.initializerTimes[i].push_back(elapsed);
  }
  checkDecision(finish(machine), scenario.request());
  rill_machine_destroy(machine);
}

rill_machine* createFresh(const Modules& modules) {
  rill_machine* machine = nullptr;
  require(rill_machine_create(nullptr, &machine), "fresh create");
  for (const auto& module : modules)
    require(rill_machine_load_module(machine, module.data(), module.size()), "fresh load", machine);
  require(rill_machine_select_entry(machine, nullptr), "fresh select", machine);
  return machine;
}

void compareSetup(rill_program* program, const Modules& modules) {
  constexpr int setupSamples = 200;
  std::vector<double> fresh, prepared;
  for (int round = 0; round < warmups + setupSamples; ++round) {
    for (size_t i = 0; i < 2; ++i) {
      const bool reuse = (round + i) % 2 == 0;
      const auto start = Clock::now();
      auto* machine = reuse ? create(program) : createFresh(modules);
      const auto elapsed = us(start);
      begin(machine);
      finish(machine);
      rill_machine_destroy(machine);
      if (round >= warmups)
        (reuse ? prepared : fresh).push_back(elapsed);
    }
  }
  printTimes("setup comparison: fresh to Ready", fresh);
  printTimes("setup comparison: prepared to Ready", prepared);
}

uint64_t rssKiB() {
  std::ifstream maps("/proc/self/smaps_rollup");
  std::string field;
  while (maps >> field) {
    if (field == "Rss:") {
      uint64_t rss = 0;
      if (maps >> rss)
        return rss;
    }
    maps.ignore(4096, '\n');
  }
  fail("Cannot read Rss from /proc/self/smaps_rollup");
}

void measureRss(rill_program* program, Scenario& scenario) {
  const auto baseline = rssKiB();
  std::cout << "rss_kib after 0 machines=" << baseline << '\n';
  for (int batch = 1; batch <= 10; ++batch) {
    for (int i = 0; i < 1000; ++i) {
      auto* machine = create(program);
      bindRequest(machine, scenario.request());
      begin(machine);
      checkDecision(finish(machine), scenario.request());
      rill_machine_destroy(machine);
    }
    const auto rss = rssKiB();
    std::cout << "rss_kib after " << batch * 1000 << " machines=" << rss
              << " delta_from_start_kib=" << static_cast<int64_t>(rss) - static_cast<int64_t>(baseline)
              << '\n';
  }
}

void measure(rill_program* program, std::vector<Scenario>& scenarios) {
  for (int round = 0; round < warmups + samples; ++round) {
    const bool timed = round >= warmups;
    for (size_t i = 0; i < scenarios.size(); ++i) {
      auto& scenario = scenarios[alternatingIndex(round, i, scenarios.size())];
      const size_t paths = 2 + !scenario.initializers.empty();
      for (size_t path = 0; path < paths; ++path) {
        switch (alternatingIndex(round, path, paths)) {
          case 0: measureWhole(program, scenario, timed); break;
          case 1: measureSplit(program, scenario, timed); break;
          case 2: measureModules(program, scenario, timed); break;
        }
      }
    }
  }
}

// Whole requests also run against the benchmark VM without C0. Its positive
// slices cannot do the per-boundary calibration needed for the phase timings.
void measureWholeBatch(rill_program* program, std::vector<Scenario>& scenarios, int count) {
  rill_program_init_mode mode{};
  uint64_t units = 0;
  require(rill_program_initialization(program, &mode, &units), "initialization", nullptr, program);
  if (mode == RILL_PROGRAM_INIT_FRESH || units >= driveBudget)
    fail("Whole-request benchmark needs the prepared initializer prefix to fit its first slice");
  std::cout << "initialization_mode=" << mode << " initialization_units=" << units << '\n';
  for (auto& scenario : scenarios)
    measureWhole(program, scenario, false, true);
  for (int round = 0; round < warmups + count; ++round) {
    for (size_t i = 0; i < scenarios.size(); ++i)
      measureWhole(program, scenarios[alternatingIndex(round, i, scenarios.size())], round >= warmups);
  }
  for (const auto& scenario : scenarios) {
    const auto label = scenario.scopes ? std::to_string(scenario.scopes->lengths.size()) : "set";
    std::cout << "case=" << label << " result kind=" << scenario.result.kind
              << " value=" << scenario.result.value << " host_id=" << scenario.result.host_id;
    printUsage(scenario.usage);
    for (const auto elapsed : scenario.total)
      std::cout << "request_sample_us " << label << ' ' << elapsed << '\n';
  }
}

void printScenario(rill_program* program, Scenario& scenario) {
  if (scenario.scopes)
    std::cout << "scopes=" << scenario.scopes->lengths.size() << '\n';
  printModuleUsage(program, scenario.initializers);
  printTimes("prepared create to typed result", scenario.total);
  printTimes("prepared create to Ready", scenario.ready);
  printTimes("Ready through begin", scenario.configureAndBegin);
  printTimes("all module initializers", scenario.init);
  for (size_t i = 0; i < scenario.initializers.size(); ++i)
    printTimes("initializer " + scenario.initializers[i].module, scenario.initializerTimes[i]);
  printTimes("entry to typed result", scenario.entry);
  printTimes("destroy after result", scenario.teardown);
  const auto initCalls = scenario.initializers.empty() ? 0 : scenario.initializers.back().through.native_calls;
  std::cout << "entry charged_units=" << scenario.usage.steps - scenario.initUnits()
            << " native_calls=" << scenario.usage.native_calls - initCalls << '\n';
  std::cout << "request accounting";
  printUsage(scenario.usage);
  std::cout << "result kind=" << scenario.result.kind << " value=" << scenario.result.value
            << " host_id=" << scenario.result.host_id << '\n';
  measureRss(program, scenario);
}

// Named call sites let perf report samples under the selected phase, excluding
// the surrounding setup and teardown needed to repeat it on a new machine.
[[gnu::noinline]] void profilePhase(std::string_view phase, rill_machine* machine,
                                    Scenario& scenario, rill_program* program) {
  if (phase == "init") {
    stepInitializer(machine, scenario.initUnits());
  } else if (phase == "entry") {
    checkDecision(finish(machine), scenario.request());
  } else if (phase == "begin") {
    bindRequest(machine, scenario.request());
    begin(machine);
  } else {
    rill_machine_destroy(create(program));
  }
}

void profile(rill_program* program, Scenario& scenario, std::string_view phase, int count) {
  if (phase == "init" && !scenario.initUnits())
    fail("This program has no initializer to profile");
  for (int i = 0; i < count; ++i) {
    if (phase == "create-destroy") {
      profilePhase(phase, nullptr, scenario, program);
      continue;
    }
    auto* machine = create(program);
    if (phase != "begin") {
      bindRequest(machine, scenario.request());
      begin(machine);
    }
    if (phase == "entry" && scenario.initUnits())
      stepInitializer(machine, scenario.initUnits());
    profilePhase(phase, machine, scenario, program);
    rill_machine_destroy(machine);
  }
  std::cout << "profile phase=" << phase << " iterations=" << count << '\n';
}

} // namespace

int main(int argc, char** argv) {
  const std::string usage = std::string("usage: ") + argv[0] +
      " [--scopes] [--whole COUNT | --profile {create-destroy|begin|init|entry} COUNT]"
      " POLICY.rmod [DEPENDENCY.rmod ...]";
  int arg = 1;
  const bool scopes = arg < argc && std::string_view(argv[arg]) == "--scopes";
  if (scopes)
    ++arg;
  std::string_view phase;
  int profileCount = 0;
  int wholeCount = 0;
  if (arg < argc && std::string_view(argv[arg]) == "--whole") {
    if (arg + 2 >= argc)
      fail(usage);
    const std::string_view count = argv[++arg];
    const auto [end, error] = std::from_chars(count.data(), count.data() + count.size(), wholeCount);
    if (error != std::errc{} || end != count.data() + count.size() ||
        wholeCount <= 0 || wholeCount > samples)
      fail(usage);
    ++arg;
  } else if (arg < argc && std::string_view(argv[arg]) == "--profile") {
    if (arg + 3 >= argc)
      fail(usage);
    phase = argv[++arg];
    if (phase != "create-destroy" && phase != "begin" && phase != "init" && phase != "entry")
      fail(usage);
    const std::string_view count = argv[++arg];
    const auto [end, error] = std::from_chars(count.data(), count.data() + count.size(), profileCount);
    if (error != std::errc{} || end != count.data() + count.size() || profileCount <= 0)
      fail(usage);
    ++arg;
  }
  if (arg == argc || std::string_view(argv[arg]).starts_with("--"))
    fail(usage);
  const auto abi = rill_abi_version();
  if ((abi >> 16) != RILL_ABI_VERSION_MAJOR)
    fail("caldril_host ABI version mismatch");

  Modules modules;
  for (; arg < argc; ++arg) {
    std::ifstream file(argv[arg], std::ios::binary);
    if (!file)
      fail(std::string("Unable to open ") + argv[arg]);
    modules.emplace_back(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    std::cout << argv[arg] << ' ' << modules.back().size() << " bytes\n";
  }

  const auto prepareStart = Clock::now();
  rill_program* program = nullptr;
  require(rill_program_create(nullptr, &program), "program create");
  if (scopes)
    require(rill_program_native_register(program, &library), "register scope facade", nullptr, program);
  for (const auto& module : modules)
    require(rill_program_load_module(program, module.data(), module.size()), "program load", nullptr, program);
  require(rill_program_prepare(program, scopes ? "scopes.ts.check" : nullptr), "program prepare", nullptr, program);
  const auto prepareElapsed = us(prepareStart);
  std::cout << std::fixed << std::setprecision(4)
            << "ABI=" << (abi >> 16) << '.' << (abi & 0xffff)
            << " one-off create/register/load/prepare us=" << prepareElapsed << '\n';

  if (!phase.empty()) {
    Scenario scenario(program, scopes ? std::optional<int>(30) : std::nullopt);
    profile(program, scenario, phase, profileCount);
    rill_program_release(program);
    return 0;
  }

  std::vector<Scenario> scenarios;
  if (scopes) {
    for (const int count : {0, 3, 10, 30})
      scenarios.emplace_back(program, count, wholeCount != 0);
  } else {
    scenarios.emplace_back(program, std::nullopt, wholeCount != 0);
  }
  if (wholeCount) {
    measureWholeBatch(program, scenarios, wholeCount);
    rill_program_release(program);
    return 0;
  }
  measure(program, scenarios);
  for (auto& scenario : scenarios)
    printScenario(program, scenario);
  if (!scopes)
    compareSetup(program, modules);

  auto* retained = create(program);
  rill_program_release(program);
  auto* request = scenarios.front().request();
  bindRequest(retained, request);
  begin(retained);
  checkDecision(finish(retained), request);
  rill_machine_destroy(retained);
  std::cout << "machine ran after native program release\n";
}
