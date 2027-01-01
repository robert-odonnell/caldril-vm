// The C face of the standard world services (caldril/caldril_stdhost.h).
//
// Each verb builds the service's resources, hands the service to the machine,
// and hands the resources along with it: a host that opts in this way never
// sees a Console or a FileSystem, so nothing but the machine is left to own
// them. The services themselves are the same objects the command-line hosts
// use, which keeps one implementation rather than one per caller shape.

#include "caldril/caldril_stdhost.h"

#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "stdhost/args.h"
#include "stdhost/console.h"
#include "stdhost/file_io_service.h"
#include "stdhost/fs.h"
#include "stdhost/host_call.h"
#include "stdhost/host_services.h"
#include "stdhost/terminal.h"
#include "stdhost/time.h"

namespace {

using caldril::host::Args;
using caldril::host::ArgsService;
using caldril::host::ClockService;
using caldril::host::Console;
using caldril::host::ConsoleService;
using caldril::host::FileIoService;
using caldril::host::FileSystem;
using caldril::host::FileSystemService;
using caldril::host::registerHostService;
using caldril::host::Time;

// The caller's output sink, kept alive by the console that calls it and freed
// once through release when the console lets go.
struct OutputSink {
  void (*release)(void*) = nullptr;
  void* userdata = nullptr;

  OutputSink() = default;
  OutputSink(const OutputSink&) = delete;
  OutputSink& operator=(const OutputSink&) = delete;

  ~OutputSink() {
    if (release)
      release(userdata);
  }
};

// The console a machine was given, so that a host which supplies input can
// reach it again. Each registration erases its own entry before destroying
// the console. Another machine's registration never reclaims its storage.
std::mutex consolesMutex;
std::map<rill_machine*, std::shared_ptr<Console>> consoles;

struct ConsoleRegistration {
  std::shared_ptr<Console> console = std::make_shared<Console>();
  rill_machine* machine = nullptr;

  ~ConsoleRegistration() {
    if (machine) {
      const std::lock_guard lock(consolesMutex);
      const auto entry = consoles.find(machine);
      // A request can retain an old registration after its machine is gone.
      // Its cleanup must leave a registration at the reused address alone.
      if (entry != consoles.end() && entry->second == console)
        consoles.erase(entry);
    }
  }
};

std::shared_ptr<Console> consoleFor(rill_machine* machine) {
  const std::lock_guard lock(consolesMutex);
  const auto entry = consoles.find(machine);
  return entry == consoles.end() ? nullptr : entry->second;
}

// The file service's resources. The worker runs its work against the
// FileSystem, so it is declared after it and therefore joined before it goes
// away.
struct FileResources {
  FileSystem fs;
  FileIoService worker;
};

}  // namespace

extern "C" {

rill_status rill_stdhost_register_console(rill_machine* machine,
                                          const rill_stdhost_console_options* options) try {
  // The original options end immediately before the optional stderr callback.
  const bool hasErrorSinkField = options && options->struct_size == sizeof(*options);
  if (!machine || (options && !hasErrorSinkField &&
                   options->struct_size != offsetof(rill_stdhost_console_options, write_error)))
    return RILL_E_INVALID_ARGUMENT;

  auto registration = std::make_shared<ConsoleRegistration>();
  auto& console = *registration->console;
  const auto writeError = hasErrorSinkField ? options->write_error : nullptr;
  if (options && (options->write || writeError)) {
    auto sink = std::make_shared<OutputSink>();
    sink->release = options->release;
    sink->userdata = options->userdata;
    auto route = [sink](auto write) {
      return [sink, write](std::string_view text) {
        write(sink->userdata, text.empty() ? "" : text.data(), text.size());
      };
    };
    if (options->write)
      console.sendOutputTo(route(options->write));
    if (writeError)
      console.sendErrorTo(route(writeError));
  }
  if (options && options->close_standard_input)
    console.closeInput();
  if (options && options->raw_terminal)
    caldril::host::enableRawConsoleIfTerminal();

  auto service = std::make_shared<ConsoleService>(console);
  // Allocate the lookup entry before registering the service so an
  // allocation failure cannot leave a registered console without input.
  decltype(consoles) pending;
  auto entry = pending.extract(pending.emplace(machine, registration->console).first);
  const rill_status status = registerHostService(
      machine, RILL_SERVICE_CONSOLE, std::move(service), registration);
  if (status == RILL_OK) {
    const std::lock_guard lock(consolesMutex);
    const auto inserted = consoles.insert(std::move(entry));
    if (!inserted.inserted)
      inserted.position->second = registration->console;
    registration->machine = machine;
  }
  return status;
} catch (...) {
  return RILL_E_INTERNAL;
}

rill_status rill_stdhost_console_take_input(rill_machine* machine) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  const auto console = consoleFor(machine);
  if (!console)
    return RILL_E_STATE;
  console->takeInput();
  return RILL_OK;
}

rill_status rill_stdhost_console_push_input(rill_machine* machine, const void* bytes,
                                            size_t len, int32_t end_of_input) {
  if (!machine || (len != 0 && !bytes))
    return RILL_E_INVALID_ARGUMENT;
  const auto console = consoleFor(machine);
  if (!console)
    return RILL_E_STATE;
  console->pushInput(static_cast<const uint8_t*>(bytes), len, end_of_input != 0);
  return RILL_OK;
}

rill_status rill_stdhost_register_file_system(rill_machine* machine) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  auto files = std::make_shared<FileResources>();
  auto service = std::make_shared<FileSystemService>(files->fs, files->worker);
  return registerHostService(machine, RILL_SERVICE_FS, std::move(service), std::move(files));
}

static rill_status registerClock(rill_machine* machine, const int64_t* fixed) {
  if (!machine)
    return RILL_E_INVALID_ARGUMENT;
  auto time = std::make_shared<Time>();
  if (fixed)
    time->fixWallMs(*fixed);
  auto service = std::make_shared<ClockService>(*time);
  return registerHostService(machine, RILL_SERVICE_CLOCK, std::move(service), std::move(time));
}

rill_status rill_stdhost_register_clock(rill_machine* machine) {
  return registerClock(machine, nullptr);
}

rill_status rill_stdhost_register_fixed_clock(rill_machine* machine, int64_t wall_ms) {
  return registerClock(machine, &wall_ms);
}

rill_status rill_stdhost_register_args(rill_machine* machine, int32_t count,
                                       const char* const* args) {
  if (!machine || count < 0 || (count > 0 && !args))
    return RILL_E_INVALID_ARGUMENT;
  std::vector<std::string> copied;
  copied.reserve(static_cast<size_t>(count));
  for (int32_t index = 0; index < count; ++index) {
    if (!args[index])
      return RILL_E_INVALID_ARGUMENT;
    copied.emplace_back(args[index]);
  }
  auto values = std::make_shared<Args>();
  values->set(std::move(copied));
  auto service = std::make_shared<ArgsService>(*values);
  return registerHostService(machine, RILL_SERVICE_ARGS, std::move(service), std::move(values));
}

}  // extern "C"
