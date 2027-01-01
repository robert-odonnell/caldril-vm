// Host natives through the Host ABI: scalar calls, records in
// and out, host objects and their finaliser, static natives, type witnesses
// (unexported records, a union's arms by exact type, a class by its exact
// subclass), the bind callback, the run's typed result, and refusal at load
// for natives the host does not provide, grants it did not give, and a bind
// callback's own refusal.
//
// The former Caldril frontend compiled natives.caldril with --no-stdlib.
// The tests load natives.rmod and its companion Prelude.rmod.

#include <doctest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cfenv>
#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <vector>

#include "caldril/caldril_native.h"

namespace {

std::vector<uint8_t> readFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::vector<uint8_t> fixture() { return readFile(RILL_NATIVES_FIXTURE); }

// A module constant reads its cell through the fixture's Prelude.
std::vector<uint8_t> prelude() {
  const std::string path = RILL_NATIVES_FIXTURE;
  return readFile(path.substr(0, path.find_last_of('/') + 1) + "Prelude.rmod");
}

double asDouble(rill_value cell) {
  double value = 0;
  std::memcpy(&value, &cell, sizeof(value));
  return value;
}

rill_value fromDouble(double value) {
  rill_value cell = 0;
  std::memcpy(&cell, &value, sizeof(value));
  return cell;
}

// A record or class witness as the host sees it: its name and field names.
struct Shape {
  std::string name;
  std::vector<std::string> fields;
};

struct Host {
  std::vector<uint64_t> finalized;
  const char* refusal = nullptr;
  int binds = 0;
  uint64_t issued = 0;
  bool probeRetired = false;
  unsigned reusedProbes = 0;
  std::map<uint64_t, rill_value> issuedValues;
  uint32_t library = 99;
  // Every record and class witness, by witness, as the bind callback saw it.
  std::map<rill_type, Shape> shapes;
};

Shape shapeOf(const rill_machine* machine, rill_type type) {
  Shape shape{rill_native_type_name(machine, type), {}};
  for (size_t i = 0; i < rill_native_type_items(machine, type); ++i) {
    const char* field = rill_native_type_field(machine, type, i);
    shape.fields.emplace_back(field ? field : "?");
  }
  return shape;
}

std::string text(const Shape& shape) {
  std::string out = shape.name + "(";
  for (size_t i = 0; i < shape.fields.size(); ++i)
    out += (i ? "," : "") + shape.fields[i];
  return out + ")";
}

const char* bind(void* userdata, const rill_machine* machine, uint32_t library) {
  auto& host = *static_cast<Host*>(userdata);
  ++host.binds;
  host.library = library;
  for (rill_type type = 1; type < rill_native_type_count(machine); ++type) {
    const auto kind = rill_native_type_kind(machine, type);
    if ((kind == RILL_TYPE_RECORD || kind == RILL_TYPE_CLASS) && !rill_native_type_nullable(machine, type))
      host.shapes[type] = shapeOf(machine, type);
  }
  return host.refusal;
}

int creates = 0;

int create(void*, rill_native_call call) {
  ++creates;
  rill_value object = 0;
  if (rill_new_host(call, rill_native_result_type(call), 7, &object) != 0)
    return rill_native_fail(call, "no host object");
  rill_native_return(call, object);
  return 0;
}

int count(void*, rill_native_call call) {
  uint64_t self = 0;
  if (rill_value_host_id(call, rill_native_arg(call, 0), &self) != 0 || self != 7)
    return rill_native_fail(call, "not the created sketch");
  const auto offset = static_cast<int32_t>(rill_native_arg(call, 1));
  const auto weight = asDouble(rill_native_arg(call, 2));
  rill_native_return(call, static_cast<rill_value>(static_cast<uint32_t>(offset + static_cast<int32_t>(weight))));
  return 0;
}

int addPoint(void*, rill_native_call call) {
  const auto* machine = rill_native_call_machine(call);
  const auto type = rill_native_arg_type(call, 1);
  if (text(shapeOf(machine, type)) != "Point(x,y)")
    return rill_native_fail(call, ("Point is not the record declared: " + text(shapeOf(machine, type))).c_str());
  rill_value x = 0;
  rill_value y = 0;
  if (rill_value_field(call, rill_native_arg(call, 1), type, 0, &x) != 0 ||
      rill_value_field(call, rill_native_arg(call, 1), type, 1, &y) != 0)
    return rill_native_fail(call, "unreadable point");
  rill_native_return(call, static_cast<rill_value>(static_cast<int32_t>(asDouble(x) + asDouble(y))));
  return 0;
}

int scale(void*, rill_native_call call) {
  const auto type = rill_native_arg_type(call, 1);
  const auto by = asDouble(rill_native_arg(call, 2));
  rill_value x = 0;
  rill_value y = 0;
  rill_value point = 0;
  const auto result = rill_native_result_type(call);
  if (rill_value_field(call, rill_native_arg(call, 1), type, 0, &x) != 0 ||
      rill_value_field(call, rill_native_arg(call, 1), type, 1, &y) != 0 ||
      rill_new_record(call, result, &point) != 0 ||
      rill_record_set(call, point, result, 0, fromDouble(asDouble(x) * by)) != 0 ||
      rill_record_set(call, point, result, 1, fromDouble(asDouble(y) * by)) != 0)
    return rill_native_fail(call, "cannot scale");
  rill_native_return(call, point);
  return 0;
}

int clone(void*, rill_native_call call) {
  rill_value object = 0;
  if (rill_new_host(call, rill_native_result_type(call), 8, &object) != 0)
    return rill_native_fail(call, "no host object");
  rill_native_return(call, object);
  return 0;
}

// A union of two unexported records: the arm by rill_value_member, and the
// same arm's exact witness, whose name and fields come from the module.
int area(void*, rill_native_call call) {
  const auto* machine = rill_native_call_machine(call);
  const auto shape = rill_native_arg(call, 1);
  const auto unionType = rill_native_arg_type(call, 1);
  size_t member = 99;
  if (rill_native_type_kind(machine, unionType) != RILL_TYPE_UNION ||
      rill_value_member(call, shape, unionType, &member) != 0)
    return rill_native_fail(call, "not a shape");
  const auto exact = rill_value_type(call, shape);
  if (exact == 0 || exact != rill_native_type_item(machine, unionType, member))
    return rill_native_fail(call, "the arm is not the exact type");
  const auto described = text(shapeOf(machine, exact));
  rill_value a = 0;
  rill_value b = 0;
  if (described == "Circle(radius)" && rill_value_field(call, shape, exact, 0, &a) == 0) {
    rill_native_return(call, fromDouble(3.0 * asDouble(a) * asDouble(a)));
    return 0;
  }
  if (described == "Rect(width,height)" && rill_value_field(call, shape, exact, 0, &a) == 0 &&
      rill_value_field(call, shape, exact, 1, &b) == 0) {
    rill_native_return(call, fromDouble(asDouble(a) * asDouble(b)));
    return 0;
  }
  return rill_native_fail(call, ("unexpected shape " + described).c_str());
}

// A Tagged parameter holding a Labelled: read by its exact class.
int describe(void*, rill_native_call call) {
  const auto* machine = rill_native_call_machine(call);
  const auto item = rill_native_arg(call, 1);
  const auto declared = rill_native_arg_type(call, 1);
  const auto exact = rill_value_type(call, item);
  if (text(shapeOf(machine, declared)) != "Tagged(tag)")
    return rill_native_fail(call, ("declared " + text(shapeOf(machine, declared))).c_str());
  if (text(shapeOf(machine, exact)) != "Labelled(tag,label)")
    return rill_native_fail(call, ("exact " + text(shapeOf(machine, exact))).c_str());
  rill_value tag = 0;
  rill_value label = 0;
  size_t length = 0;
  if (rill_value_field(call, item, exact, 0, &tag) != 0 ||
      rill_value_field(call, item, exact, 1, &label) != 0 ||
      !rill_value_string(call, label, &length))
    return rill_native_fail(call, "unreadable item");
  rill_native_return(call, static_cast<rill_value>(static_cast<uint32_t>(
      static_cast<int32_t>(tag) * 10 + static_cast<int32_t>(length))));
  return 0;
}

int same(void*, rill_native_call call) {
  uint64_t self = 0;
  rill_value object = 0;
  if (rill_value_host_id(call, rill_native_arg(call, 0), &self) != 0 ||
      rill_new_host(call, rill_native_result_type(call), self, &object) != 0)
    return rill_native_fail(call, "no host object");
  rill_native_return(call, object);
  return 0;
}

int fresh(void* userdata, rill_native_call call) {
  auto& host = *static_cast<Host*>(userdata);
  rill_value object = 0;
  if (rill_new_host(call, rill_native_result_type(call), 1000 + host.issued++, &object) != 0)
    return rill_native_fail(call, "no host object");
  if (host.probeRetired) {
    for (const auto id : host.finalized) {
      const auto old = host.issuedValues.find(id);
      if (old == host.issuedValues.end()) continue;
      uint64_t resolved = 0;
      if (rill_value_host_id(call, old->second, &resolved) == 0)
        return rill_native_fail(call, "retired native handle revived");
      if ((static_cast<uint32_t>(old->second) >> 2 & 0xFFFFFu) ==
          (static_cast<uint32_t>(object) >> 2 & 0xFFFFFu))
        ++host.reusedProbes;
    }
    host.issuedValues[999 + host.issued] = object;
  }
  rill_native_return(call, object);
  return 0;
}

int finalizedCount(void* userdata, rill_native_call call) {
  rill_native_return(call, static_cast<rill_value>(static_cast<Host*>(userdata)->finalized.size()));
  return 0;
}

int body(void*, rill_native_call call) {
  const auto* machine = rill_native_call_machine(call);
  const auto type = rill_native_result_type(call);
  if (std::string(rill_native_type_name(machine, type)) != "IBody")
    return rill_native_fail(call, "Body returns an IBody");
  rill_value object = 0;
  if (rill_new_host(call, type, 50, &object) != 0)
    return rill_native_fail(call, "no host object");
  rill_native_return(call, object);
  return 0;
}


int shapeArea(void*, rill_native_call call) {
  uint64_t self = 0;
  if (rill_value_host_id(call, rill_native_arg(call, 0), &self) != 0 || self != 50)
    return rill_native_fail(call, "not the body");
  rill_native_return(call, fromDouble(2.0));
  return 0;
}

int bodyVolume(void*, rill_native_call call) {
  rill_native_return(call, fromDouble(5.0));
  return 0;
}

int version(void*, rill_native_call call) {
  if (rill_native_arg_count(call) != 0)
    return rill_native_fail(call, "a static native has no receiver");
  rill_native_return(call, 1);
  return 0;
}

void finalize(void* userdata, uint64_t id) { static_cast<Host*>(userdata)->finalized.push_back(id); }

const char* const kRights[] = {"model", "write"};

struct Library {
  std::vector<rill_native_method> methods;
  std::vector<rill_native_method> shapeMethods;
  std::vector<rill_native_method> bodyMethods;
  std::vector<rill_native_interface> ifaces;
  rill_native_library library{};
};

Library library(Host& host, bool complete) {
  Library out;
  out.methods = {
      {"ISketch.Count", "i:oid", 0, count, nullptr},
      {"ISketch.AddPoint", "i:oo", 0, addPoint, nullptr},
      {"sketch.scale", "o:ood", 2u, scale, nullptr},
      {"ISketch.Area", "d:oo", 0, area, nullptr},
      {"ISketch.Describe", "i:oo", 0, describe, nullptr},
      {"ISketch.Version", "i:", 0, version, nullptr},
      {"ISketch.Same", "o:o", 0, same, nullptr},
      {"ISketch.Fresh", "o:o", 0, fresh, &host},
      {"ISketch.Finalized", "i:", 0, finalizedCount, &host},
      {"ISketch.Body", "o:o", 0, body, nullptr},
  };
  out.shapeMethods = {{"IShape.Area", "d:o", 0, shapeArea, nullptr}};
  out.bodyMethods = {{"IBody.Volume", "d:o", 0, bodyVolume, nullptr}};
  if (complete)
    out.methods.push_back({"ISketch.Clone", "o:o", 0, clone, nullptr});
  out.ifaces = {
      {"ISketch", 1u, complete ? create : nullptr, nullptr, out.methods.data(), out.methods.size()},
      {"IShape", 1u, nullptr, nullptr, out.shapeMethods.data(), out.shapeMethods.size()},
      {"IBody", 1u, nullptr, nullptr, out.bodyMethods.data(), out.bodyMethods.size()},
  };
  out.library.struct_size = sizeof(rill_native_library);
  out.library.name = "test.sketch";
  out.library.version = 1;
  out.library.rights = kRights;
  out.library.right_count = 2;
  out.library.interfaces = out.ifaces.data();
  out.library.interface_count = out.ifaces.size();
  out.library.finalize = finalize;
  out.library.bind = bind;
  out.library.userdata = &host;
  return out;
}

std::string diagnostic(rill_machine* machine) {
  char buffer[4096];
  size_t len = 0;
  rill_machine_diagnostic(machine, buffer, sizeof(buffer), &len);
  return std::string(buffer, len < sizeof(buffer) ? len : 0);
}

// Loads the fixture with `lib` registered (when given) and `rights` granted.
rill_status prepare(rill_machine** machine, const rill_native_library* lib, uint32_t rights,
                    const char* entry = "main", uint32_t gcThreshold = 0, bool spawn = false) {
  const auto bytes = fixture();
  REQUIRE_FALSE(bytes.empty());
  rill_machine_options options{};
  options.struct_size = sizeof(options);
  options.gc_alloc_threshold = gcThreshold;
  REQUIRE(rill_machine_create(&options, machine) == RILL_OK);
  REQUIRE(rill_machine_load_module(*machine, bytes.data(), bytes.size()) == RILL_OK);
  const auto runtime = prelude();
  REQUIRE_FALSE(runtime.empty());
  REQUIRE(rill_machine_load_module(*machine, runtime.data(), runtime.size()) == RILL_OK);
  if (lib) {
    REQUIRE(rill_native_register(*machine, lib) == RILL_OK);
    REQUIRE(rill_native_grant(*machine, lib->name, rights) == RILL_OK);
  }
  if (spawn)
    REQUIRE(rill_grant_root(*machine, RILL_SERVICE_SPAWN, RILL_RIGHT_INVOKE) == RILL_OK);
  return rill_machine_select_entry(*machine, entry);
}

rill_exit_record run(rill_machine* machine) {
  rill_exit_record exit{};
  exit.struct_size = sizeof(exit);
  REQUIRE(rill_machine_run(machine, &exit) == RILL_OK);
  if (exit.status != RILL_EXIT_RETURNED) {
    char message[1024];
    size_t len = 0;
    rill_exit_message(machine, message, sizeof(message), &len);
    MESSAGE("trap: " << std::string(message, len < sizeof(message) ? len : 0));
  }
  return exit;
}

}  // namespace

// spec: VM-NATIVE-003(1), VM-NATIVE-005(4), VM-NATIVE-006(1), VM-NATIVE-006(2), CONTRACT-NATIVES-001(1), CONTRACT-NATIVES-001(2), CONTRACT-NATIVES-001(3), CONTRACT-NATIVES-004(2), CONTRACT-NATIVES-004(3), CONTRACT-NATIVES-004(4), CONTRACT-NATIVES-005(2)
TEST_CASE("natives: scalar, record in and out, host objects and their finaliser") {
  Host host;
  auto lib = library(host, true);
  rill_machine* machine = nullptr;
  REQUIRE(prepare(&machine, &lib.library, 3u) == RILL_OK);
  const auto exit = run(machine);
  CHECK(exit.status == RILL_EXIT_RETURNED);
  CHECK(exit.value == 4209);

  rill_exit_result result{};
  result.struct_size = sizeof(result);
  REQUIRE(rill_machine_result(machine, &result) == RILL_OK);
  CHECK(result.kind == RILL_RESULT_SCALAR);
  CHECK(result.value_kind == RILL_TYPE_I32);
  CHECK(result.value == 4209);
  rill_machine_destroy(machine);
  // The sketch and its clone are freed when the machine closes.
  REQUIRE(host.finalized.size() == 2);
  CHECK(((host.finalized[0] == 7 && host.finalized[1] == 8) || (host.finalized[0] == 8 && host.finalized[1] == 7)));
}

// spec: VM-NATIVE-002(1), VM-NATIVE-002(2), CONTRACT-NATIVES-002(2), CONTRACT-NATIVES-002(3), CONTRACT-NATIVES-003(1), CONTRACT-NATIVES-003(2)
TEST_CASE("natives: the bind callback reads every witness from the module, exported or not") {
  Host host;
  auto lib = library(host, true);
  rill_machine* machine = nullptr;
  REQUIRE(prepare(&machine, &lib.library, 3u) == RILL_OK);
  CHECK(host.binds == 1);
  CHECK(host.library == 0);
  std::vector<std::string> seen;
  for (const auto& [type, shape] : host.shapes)
    seen.push_back(text(shape));
  std::sort(seen.begin(), seen.end());
  CHECK(seen == std::vector<std::string>{"Circle(radius)", "Labelled(tag,label)", "Point(x,y)",
                                         "Rect(width,height)", "Tagged(tag)"});

  // Each binding names its interface, symbol and witnesses; a receiver's
  // witness is the interface's.
  bool sawAddPoint = false;
  bool sawVersion = false;
  bool sawCreate = false;
  for (size_t index = 0; index < rill_native_binding_count(machine); ++index) {
    rill_native_binding binding{};
    binding.struct_size = sizeof(binding);
    REQUIRE(rill_native_binding_get(machine, index, &binding) == RILL_OK);
    const std::string symbol = binding.symbol;
    if (symbol.rfind("ISketch.", 0) == 0 || symbol.empty())
      CHECK(std::string(binding.interface_name) == "ISketch");
    if (symbol == "ISketch.AddPoint") {
      sawAddPoint = true;
      CHECK(binding.arity == 2);
      CHECK(std::string(rill_native_type_name(machine, rill_native_binding_arg(machine, index, 0))) == "ISketch");
      CHECK(text(shapeOf(machine, rill_native_binding_arg(machine, index, 1))) == "Point(x,y)");
      CHECK(rill_native_type_kind(machine, binding.result) == RILL_TYPE_I32);
    } else if (symbol == "ISketch.Version") {
      sawVersion = true;
      CHECK(binding.flags == RILL_NATIVE_STATIC);
      CHECK(binding.arity == 0);
    } else if (symbol.empty()) {
      sawCreate = true;
      CHECK(binding.flags == RILL_NATIVE_CREATE);
      CHECK(rill_native_type_kind(machine, binding.result) == RILL_TYPE_NATIVE);
    }
  }
  CHECK(sawAddPoint);
  CHECK(sawVersion);
  CHECK(sawCreate);
  rill_machine_destroy(machine);
}

// spec: VM-NATIVE-005(2), CONTRACT-NATIVES-004(5)
TEST_CASE("natives: a host id handed out twice is the same reference") {
  Host host;
  auto lib = library(host, true);
  rill_machine* machine = nullptr;
  REQUIRE(prepare(&machine, &lib.library, 3u, "identity") == RILL_OK);
  const auto exit = run(machine);
  CHECK(exit.status == RILL_EXIT_RETURNED);
  CHECK(exit.value == 1);
  rill_machine_destroy(machine);
  // One object, one finaliser call.
  CHECK(host.finalized == std::vector<uint64_t>{7});
}

// spec: VM-NATIVE-003(2), VM-NATIVE-005(4)
TEST_CASE("natives: host objects nothing reaches are finalised during the run") {
  Host host;
  host.probeRetired = true;
  auto lib = library(host, true);
  rill_machine* machine = nullptr;
  REQUIRE(prepare(&machine, &lib.library, 3u, "churn", 8) == RILL_OK);
  const auto exit = run(machine);
  CHECK(exit.status == RILL_EXIT_RETURNED);
  // Most of the 64 dropped objects are gone before the run ends.
  CHECK(exit.value > 32);
  CHECK(host.reusedProbes > 0);
  rill_machine_destroy(machine);
  // Every object is finalised exactly once: the 64, and the sketch.
  CHECK(host.finalized.size() == 65);
  std::vector<uint64_t> sorted = host.finalized;
  std::sort(sorted.begin(), sorted.end());
  CHECK(std::adjacent_find(sorted.begin(), sorted.end()) == sorted.end());
}

std::string trapMessage(rill_machine* machine) {
  char message[2048];
  size_t len = 0;
  rill_exit_message(machine, message, sizeof(message), &len);
  return std::string(message, len < sizeof(message) ? len : 0);
}

std::string trapName(rill_machine* machine) {
  char name[128];
  size_t len = 0;
  REQUIRE(rill_exit_trap_name(machine, name, sizeof(name), &len) == RILL_OK);
  return std::string(name, len);
}

// spec: VM-NATIVE-004(1)
TEST_CASE("natives: a child needs a grant with enough rights") {
  for (const auto& [entry, trap] : {
      std::pair{"nativeInChild", "GrantMissing"},
      std::pair{"childWithoutNativeRights", "GrantMissing"},
      std::pair{"missingNativeGrant", "GrantMissing"},
      std::pair{"widerNativeGrant", "CapabilityWidening"},
  }) {
    INFO(entry);
    const bool widensNativeGrant = std::string_view(entry) == "widerNativeGrant";
    Host host;
    auto lib = library(host, true);
    rill_machine* raw = nullptr;
    const auto status = prepare(&raw, &lib.library, 3u, entry, 0, true);
    const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
    REQUIRE(status == RILL_OK);
    if (widensNativeGrant) {
      REQUIRE(rill_grant_root(raw, RILL_SERVICE_SPAWN, RILL_RIGHT_INVOKE | RILL_RIGHT_DELEGATE) == RILL_OK);
    }
    rill_exit_record exit{};
    exit.struct_size = sizeof(exit);
    REQUIRE(rill_machine_run(raw, &exit) == RILL_OK);
    CHECK(exit.status == RILL_EXIT_TRAPPED);
    CHECK(trapName(raw) == trap);
    if (widensNativeGrant) {
      CHECK(trapMessage(raw).find("native grant asks for rights the spawner lacks") != std::string::npos);
    }
    CHECK(host.finalized.empty());
  }
}

// spec: VM-NATIVE-004(1), VM-NATIVE-004(2)
TEST_CASE("natives: a child calls its granted native") {
  Host host;
  auto lib = library(host, true);
  rill_machine* raw = nullptr;
  const auto status = prepare(&raw, &lib.library, 3u, "grantedNativeInChild", 0, true);
  const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
  REQUIRE(status == RILL_OK);
  const auto exit = run(raw);
  CHECK(exit.status == RILL_EXIT_RETURNED);
  CHECK(exit.value == 42);
  CHECK(host.finalized == std::vector<uint64_t>{7});
}

namespace {

struct ConcurrentCalls {
  const rill_machine* machine = nullptr;
  std::mutex mutex;
  std::condition_variable ready;
  std::vector<std::pair<uint32_t, rill_native_call>> calls;
};

int concurrentVersion(void* userdata, rill_native_call call) {
  auto& state = *static_cast<ConcurrentCalls*>(userdata);
  const auto isolate = rill_native_call_isolate(call);
  if (isolate <= 1 || rill_native_call_machine(call) != state.machine)
    return rill_native_fail(call, "wrong native call context");
  std::unique_lock lock(state.mutex);
  state.calls.emplace_back(isolate, call);
  state.ready.notify_all();
  if (!state.ready.wait_for(lock, std::chrono::seconds(5), [&] { return state.calls.size() == 2; }))
    return rill_native_fail(call, "callbacks did not overlap");
  const auto other = state.calls[0].second == call ? state.calls[1].second : state.calls[0].second;
  if (other == call || rill_native_call_isolate(other) != 0 || rill_native_call_isolate(call) != isolate)
    return rill_native_fail(call, "native call contexts were mixed");
  rill_native_return(call, 40 + isolate);
  return 0;
}

struct ChildCreation {
  std::mutex mutex;
  std::condition_variable ready;
  bool created = false;
};

int signalChildCreation(void* userdata, rill_native_call call) {
  if (rill_native_call_isolate(call) != 2)
    return rill_native_fail(call, "expected the first child");
  const auto status = create(nullptr, call);
  if (status == 0) {
    auto& state = *static_cast<ChildCreation*>(userdata);
    std::lock_guard lock(state.mutex);
    state.created = true;
    state.ready.notify_one();
  }
  return status;
}

int awaitChildCreation(void* userdata, rill_native_call call) {
  if (rill_native_call_isolate(call) != 1)
    return rill_native_fail(call, "expected the root isolate");
  auto& state = *static_cast<ChildCreation*>(userdata);
  std::unique_lock lock(state.mutex);
  if (!state.ready.wait_for(lock, std::chrono::seconds(5), [&] { return state.created; }))
    return rill_native_fail(call, "child did not create its host object");
  rill_native_return(call, 1);
  return 0;
}

void setVersion(Library& lib, rill_native_fn callback, void* userdata) {
  for (auto& method : lib.methods) {
    if (std::string_view(method.symbol) == "ISketch.Version") {
      method.call = callback;
      method.userdata = userdata;
      return;
    }
  }
}

}  // namespace

// spec: VM-NATIVE-004(1)
TEST_CASE("natives: two children overlap in one native library and have distinct call contexts") {
  Host host;
  ConcurrentCalls calls;
  auto lib = library(host, true);
  setVersion(lib, concurrentVersion, &calls);
  rill_machine* raw = nullptr;
  const auto status = prepare(&raw, &lib.library, 3u, "concurrentNativeChildren", 0, true);
  const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
  REQUIRE(status == RILL_OK);
  calls.machine = raw;
  const auto exit = run(raw);
  CHECK(exit.status == RILL_EXIT_RETURNED);
  CHECK(exit.value == 85);
  REQUIRE(calls.calls.size() == 2);
  CHECK(calls.calls[0].first != calls.calls[1].first);
  CHECK(rill_native_call_isolate(calls.calls[0].second) == 0);
  CHECK(rill_native_call_isolate(calls.calls[1].second) == 0);
}

// spec: VM-NATIVE-004(2)
TEST_CASE("natives: a child's host objects are finalized on traps and cancellation") {
  for (const bool cancel : {false, true}) {
    CAPTURE(cancel);
    Host host;
    ChildCreation creation;
    auto lib = library(host, true);
    lib.ifaces[0].create = signalChildCreation;
    lib.ifaces[0].create_userdata = &creation;
    setVersion(lib, awaitChildCreation, &creation);
    rill_machine* raw = nullptr;
    const auto status = prepare(&raw, &lib.library, 3u,
        cancel ? "cancelChildWithHostObject" : "childTrapsWithHostObject", 0, true);
    const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
    REQUIRE(status == RILL_OK);
    rill_exit_record exit{};
    exit.struct_size = sizeof(exit);
    REQUIRE(rill_machine_run(raw, &exit) == RILL_OK);
    if (cancel) {
      CHECK(exit.status == RILL_EXIT_RETURNED);
      CHECK(exit.value == 0);
    } else {
      CHECK(exit.status == RILL_EXIT_TRAPPED);
      CHECK(trapName(raw) == "AssertFail");
    }
    CHECK(host.finalized == std::vector<uint64_t>{7});
  }
}

namespace {

struct PluginSlot {
  uint32_t isolate = 0;
  std::thread::id context;
  unsigned opened = 0;
  unsigned closed = 0;
  unsigned finalized = 0;
  unsigned bad = 0;
};

struct Plugins {
  std::array<PluginSlot, 4> slots;
  uint32_t refuse = 0;
  std::atomic<unsigned> legacyFinalized{0};
};

int openPlugin(void* userdata, uint32_t isolate, void** out) {
  auto& plugins = *static_cast<Plugins*>(userdata);
  if (isolate == plugins.refuse || isolate >= plugins.slots.size())
    return 1;
  auto& slot = plugins.slots[isolate];
  slot.isolate = isolate;
  slot.context = std::this_thread::get_id();
  ++slot.opened;
  *out = &slot;
  return 0;
}

int createOnPlugin(void*, rill_native_call call) {
  auto* slot = static_cast<PluginSlot*>(rill_native_call_instance(call));
  if (!slot || slot->isolate != rill_native_call_isolate(call) ||
      slot->context != std::this_thread::get_id())
    return rill_native_fail(call, "wrong plugin context");
  rill_value object = 0;
  if (rill_new_host(call, rill_native_result_type(call), 7, &object) != 0)
    return rill_native_fail(call, "could not create plugin object");
  rill_native_return(call, object);
  return 0;
}

void finalizePlugin(void*, void* instance, uint64_t) {
  auto& slot = *static_cast<PluginSlot*>(instance);
  if (slot.closed || slot.context != std::this_thread::get_id())
    ++slot.bad;
  ++slot.finalized;
}

void closePlugin(void* userdata, uint32_t isolate, void* instance) {
  auto& slot = static_cast<Plugins*>(userdata)->slots[isolate];
  if (&slot != instance || slot.context != std::this_thread::get_id())
    ++slot.bad;
  ++slot.closed;
}

Library pluginLibrary(Host& host, Plugins& plugins) {
  auto lib = library(host, true);
  lib.library.userdata = &plugins;
  lib.library.bind = nullptr;
  lib.library.finalize = [](void* userdata, uint64_t) {
    ++static_cast<Plugins*>(userdata)->legacyFinalized;
  };
  lib.library.isolate_open = openPlugin;
  lib.library.isolate_close = closePlugin;
  lib.library.isolate_finalize = finalizePlugin;
  lib.ifaces[0].create = createOnPlugin;
  return lib;
}

}  // namespace

// spec: VM-NATIVE-004(1), VM-NATIVE-004(2), CONTRACT-NATIVES-001(4), CONTRACT-NATIVES-004(8)
TEST_CASE("natives: each child closes its own plugin after finalization") {
  Host host;
  for (const char* entry : {"twoNativeObjects", "childTrapsWithHostObject", "cancelChildWithHostObject"}) {
    INFO(entry);
    Plugins plugins{};
    ChildCreation creation;
    auto lib = pluginLibrary(host, plugins);
    if (std::string_view(entry) == "cancelChildWithHostObject") {
      lib.ifaces[0].create_userdata = &creation;
      lib.ifaces[0].create = [](void* userdata, rill_native_call call) {
        const auto status = createOnPlugin(nullptr, call);
        if (status == 0) {
          auto& signal = *static_cast<ChildCreation*>(userdata);
          std::lock_guard lock(signal.mutex);
          signal.created = true;
          signal.ready.notify_one();
        }
        return status;
      };
      setVersion(lib, awaitChildCreation, &creation);
    }
    rill_machine* raw = nullptr;
    const auto status = prepare(&raw, &lib.library, 3u, entry, 0, true);
    const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
    REQUIRE(status == RILL_OK);
    rill_exit_record exit{};
    exit.struct_size = sizeof(exit);
    REQUIRE(rill_machine_run(raw, &exit) == RILL_OK);
    CHECK(exit.status == (std::string_view(entry) == "childTrapsWithHostObject"
                             ? RILL_EXIT_TRAPPED : RILL_EXIT_RETURNED));
    if (std::string_view(entry) == "twoNativeObjects") {
      CHECK(exit.value == 84);
      CHECK(plugins.slots[3].opened == 1);
      CHECK(plugins.slots[3].closed == 1);
      CHECK(plugins.slots[3].finalized == 1);
    }
    CHECK(plugins.slots[1].opened == 1);
    CHECK(plugins.slots[1].closed == 1);
    CHECK(plugins.slots[2].opened == 1);
    CHECK(plugins.slots[2].closed == 1);
    CHECK(plugins.slots[2].finalized == 1);
    CHECK(plugins.legacyFinalized == 0);
    for (const auto& slot : plugins.slots)
      CHECK(slot.bad == 0);
  }
}

// spec: VM-NATIVE-004(1)
TEST_CASE("natives: a refused plugin open terminates startup before guest code runs") {
  for (const uint32_t refused : {1u, 2u}) {
    std::vector<std::string> records;
    Host host;
    Plugins plugins{};
    plugins.refuse = refused;
    auto lib = pluginLibrary(host, plugins);
    rill_machine* raw = nullptr;
    const auto status = prepare(&raw, &lib.library, 3u, "twoNativeObjects", 0, true);
    const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
    REQUIRE(status == RILL_OK);
    // spec: CONTRACT-HOST-015(2)
    // This refusal happens before the child dispatches.
    REQUIRE(rill_machine_set_trap_stream(raw, [](void* user, const char* json, size_t len) {
      static_cast<std::vector<std::string>*>(user)->emplace_back(json, len);
    }, &records) == RILL_OK);
    rill_exit_record exit{};
    exit.struct_size = sizeof(exit);
    if (refused == 1) {
      CHECK(rill_machine_run(raw, &exit) == RILL_E_MODULE);
      CHECK(diagnostic(raw).find("isolate open refused") != std::string::npos);
      CHECK(records.empty()); // Root binding refused the drive before an isolate existed.
    } else {
      REQUIRE(rill_machine_run(raw, &exit) == RILL_OK);
      CHECK(exit.status == RILL_EXIT_TRAPPED);
      CHECK(exit.trap_code == RILL_TRAP_NATIVE_FAILED);
      CHECK(plugins.slots[1].closed == 1);
      REQUIRE(records.size() == 2);
      CHECK(records[0].starts_with(R"({"type":"trap","isolate":2,"parent":1,)"));
      CHECK(records[0].find(R"("frames":[])") != std::string::npos);
      CHECK(records[0].find(R"("name":"NativeFailed")") != std::string::npos);
      CHECK(records[1].starts_with(R"({"type":"trap","isolate":1,"parent":null,)"));
    }
    CHECK(plugins.slots[refused].opened == 0);
    CHECK(plugins.slots[refused].closed == 0);
    CHECK(plugins.slots[3].opened == 0);
  }
}

// spec: VM-NATIVE-004(2), VM-NATIVE-006(2)
TEST_CASE("natives: a returned root object keeps its plugin until destruction") {
  Host host;
  Plugins plugins{};
  auto lib = pluginLibrary(host, plugins);
  rill_machine* raw = nullptr;
  const auto status = prepare(&raw, &lib.library, 3u, "sketchOf");
  std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
  REQUIRE(status == RILL_OK);
  const auto exit = run(raw);
  REQUIRE(exit.status == RILL_EXIT_RETURNED);
  CHECK(plugins.slots[1].finalized == 1);  // The original object dies with the heap.
  CHECK(plugins.slots[1].closed == 0);
  machine.reset();
  CHECK(plugins.slots[1].finalized == 2);
  CHECK(plugins.slots[1].closed == 1);
  CHECK(plugins.slots[1].bad == 0);
}

#if !defined(__wasm__)
// spec: VM-EXEC-018(1), VM-EXEC-018(2), CONTRACT-NATIVES-004(9), VM-TRAP-001(9)
TEST_CASE("natives: non-default floating-point controls refuse a drive or trap a native") {
  struct RestoreEnvironment {
    std::fenv_t saved;
    ~RestoreEnvironment() { std::fesetenv(&saved); }
  } environment{};
  REQUIRE(std::fegetenv(&environment.saved) == 0);
  for (const bool corruptAtEntry : {false, true}) {
    Host host;
    auto lib = library(host, true);
    if (!corruptAtEntry) {
      setVersion(lib, [](void*, rill_native_call call) {
        std::fesetround(FE_UPWARD);
        rill_native_return(call, 1);
        return 0;
      }, nullptr);
    }
    rill_machine* raw = nullptr;
    const auto status = prepare(&raw, &lib.library, 3u, "shapes");
    const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
    REQUIRE(status == RILL_OK);
    REQUIRE(std::fesetround(corruptAtEntry ? FE_UPWARD : FE_TONEAREST) == 0);
    rill_exit_record exit{};
    exit.struct_size = sizeof(exit);
    REQUIRE(rill_machine_run(raw, &exit) == RILL_OK);
    CHECK(exit.status == RILL_EXIT_TRAPPED);
    CHECK(exit.trap_code == RILL_TRAP_FLOATING_POINT_ENVIRONMENT);
    CHECK(trapName(raw) == "FloatingPointEnvironment");
    CHECK(std::fegetround() == (corruptAtEntry ? FE_UPWARD : FE_TONEAREST));
    REQUIRE(std::fesetround(FE_TONEAREST) == 0);
  }
}

// spec: VM-EXEC-018(1)
TEST_CASE("a child refuses a context with non-default floating-point controls") {
  Host host;
  auto lib = library(host, true);
  std::thread worker;
  const rill_context_vtable contexts{
      sizeof(contexts),
      [](void* userdata, uint32_t, void (*entry)(void*), void* arg) -> uint32_t {
        auto& thread = *static_cast<std::thread*>(userdata);
        thread = std::thread([entry, arg] {
          std::fesetround(FE_UPWARD);
          entry(arg);
        });
        return RILL_CONTEXT_STARTED;
      },
      [](void* userdata, uint32_t) { static_cast<std::thread*>(userdata)->join(); },
  };
  rill_machine* raw = nullptr;
  const auto status = prepare(&raw, &lib.library, 3u, "grantedNativeInChild", 0, true);
  const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
  REQUIRE(status == RILL_OK);
  REQUIRE(rill_machine_set_contexts(raw, &contexts, &worker) == RILL_OK);
  rill_exit_record exit{};
  exit.struct_size = sizeof(exit);
  REQUIRE(rill_machine_run(raw, &exit) == RILL_OK);
  CHECK(exit.status == RILL_EXIT_TRAPPED);
  CHECK(exit.trap_code == RILL_TRAP_FLOATING_POINT_ENVIRONMENT);
  CHECK(host.finalized.empty());
}
#endif

// spec: VM-NATIVE-004(2), VM-NATIVE-004(1)
TEST_CASE("natives: a host object cannot be sent to another isolate") {
  Host host;
  auto lib = library(host, true);
  rill_machine* machine = nullptr;
  REQUIRE(prepare(&machine, &lib.library, 3u, "hostObjectToChild", 0, true) == RILL_OK);
  rill_exit_record exit{};
  exit.struct_size = sizeof(exit);
  REQUIRE(rill_machine_run(machine, &exit) == RILL_OK);
  CHECK(exit.status == RILL_EXIT_TRAPPED);
  CHECK(trapName(machine) == "InvalidTransfer");
  CHECK(trapMessage(machine).find("a host object cannot cross to another isolate") != std::string::npos);
  rill_machine_destroy(machine);
}

// spec: VM-NATIVE-005(3)
TEST_CASE("natives: a native interface extends another") {
  Host host;
  auto lib = library(host, true);
  rill_machine* machine = nullptr;
  REQUIRE(prepare(&machine, &lib.library, 3u, "inheritance") == RILL_OK);
  const auto exit = run(machine);
  CHECK(exit.status == RILL_EXIT_RETURNED);
  CHECK(exit.value == 14);
  rill_machine_destroy(machine);
}

// spec: VM-NATIVE-002(3), CONTRACT-NATIVES-004(4)
TEST_CASE("natives: a union's arms and a class's exact subclass, none of them exported") {
  Host host;
  auto lib = library(host, true);
  rill_machine* machine = nullptr;
  REQUIRE(prepare(&machine, &lib.library, 3u, "shapes") == RILL_OK);
  const auto exit = run(machine);
  CHECK(exit.status == RILL_EXIT_RETURNED);
  CHECK(exit.value == 9751);
  rill_machine_destroy(machine);
}

// spec: CONTRACT-NATIVES-004(4)
TEST_CASE("natives: malformed borrowed strings cannot return through a union or record") {
  const std::string fixturePath = RILL_NATIVES_FIXTURE;
  const auto directory = fixturePath.substr(0, fixturePath.find_last_of('/') + 1);
  const auto program = readFile(directory + "native_borrowed_strings.rmod");
  const auto runtime = prelude();
  REQUIRE_FALSE(program.empty());
  REQUIRE_FALSE(runtime.empty());

  int calls = 0;
  const auto echo = [](void* userdata, rill_native_call call) -> int {
    ++*static_cast<int*>(userdata);
    rill_native_return(call, rill_native_arg(call, 0));
    return 0;
  };
  const rill_native_method methods[] = {
      {"IRequest.unionValue", "o:o", 0, echo, &calls},
      {"IRequest.envelope", "o:o", 0, echo, &calls},
  };
  const rill_native_interface iface{"IRequest", 0, nullptr, nullptr, methods, 2};
  const rill_native_library library{sizeof(library), "test.borrowed-string", 1, nullptr, 0,
                                    &iface, 1, nullptr, nullptr, nullptr};
  for (const char* entry : {"main", "nestedEntry"}) {
    CAPTURE(entry);
    rill_machine* raw = nullptr;
    REQUIRE(rill_machine_create(nullptr, &raw) == RILL_OK);
    const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
    REQUIRE(rill_machine_load_module(raw, program.data(), program.size()) == RILL_OK);
    REQUIRE(rill_machine_load_module(raw, runtime.data(), runtime.size()) == RILL_OK);
    REQUIRE(rill_native_register(raw, &library) == RILL_OK);
    REQUIRE(rill_machine_select_entry(raw, entry) == RILL_OK);
    const auto exit = run(raw);
    CHECK(exit.status == RILL_EXIT_TRAPPED);
    CHECK(exit.trap_code == RILL_TRAP_NATIVE_FAILED);
    CHECK(trapMessage(raw) == "native string is not well-formed UTF-8");
  }
  CHECK(calls == 2);
}

// spec: VM-NATIVE-006(1), CONTRACT-NATIVES-005(1), CONTRACT-NATIVES-005(2), CONTRACT-NATIVES-005(3)
TEST_CASE("natives: an entry's host object is the run's result") {
  Host host;
  auto lib = library(host, true);
  rill_machine* machine = nullptr;
  REQUIRE(prepare(&machine, &lib.library, 3u, "sketchOf") == RILL_OK);
  rill_exit_result early{};
  early.struct_size = sizeof(early);
  CHECK(rill_machine_result(machine, &early) == RILL_E_STATE);
  const auto exit = run(machine);
  CHECK(exit.status == RILL_EXIT_RETURNED);
  rill_exit_result result{};
  result.struct_size = sizeof(result);
  REQUIRE(rill_machine_result(machine, &result) == RILL_OK);
  CHECK(result.kind == RILL_RESULT_HOST_OBJECT);
  CHECK(result.value_kind == RILL_TYPE_NATIVE);
  CHECK(result.library == 0);
  CHECK(result.host_id == 8);
  CHECK(std::string(rill_native_type_name(machine, result.type)) == "ISketch");
  CHECK(rill_native_type_kind(machine, result.type) == RILL_TYPE_NATIVE);
  // Not finalised before the host could read it: the sketch (7) is gone, the
  // result (8) is not.
  CHECK(std::find(host.finalized.begin(), host.finalized.end(), 8u) == host.finalized.end());
  rill_machine_destroy(machine);
  // The destroy finalises the result too: a host keeps its own reference.
  CHECK(std::find(host.finalized.begin(), host.finalized.end(), 8u) != host.finalized.end());
}

static std::string loadDetails(const rill_machine* machine) {
  char text[RILL_LOAD_DETAILS_MAX_BYTES + 1];
  size_t length = 0;
  REQUIRE(rill_machine_load_details(machine, text, sizeof(text), &length) == RILL_OK);
  return {text, length};
}

// spec: CONTRACT-HOST-004(2), VM-NATIVE-001(2), VM-NATIVE-001(3)
TEST_CASE("natives: the same module is refused without a grant it needs") {
  Host host;
  auto lib = library(host, true);
  rill_machine* machine = nullptr;
  CHECK(prepare(&machine, &lib.library, 1u) == RILL_E_MODULE);
  const auto message = diagnostic(machine);
  CHECK(message.find("grant test.sketch:write is not given; needed by sketch.scale") != std::string::npos);
  CHECK(message.find("(1)") != std::string::npos);
  CHECK(loadDetails(machine).find("\"code\":\"grant-missing\"") != std::string::npos);
  CHECK(loadDetails(machine).find("\"right\":\"write\"") != std::string::npos);
  CHECK(host.binds == 0);
  rill_machine_destroy(machine);
}

// spec: CONTRACT-HOST-004(2), VM-NATIVE-001(1), VM-NATIVE-001(3), CONTRACT-NATIVES-002(1)
TEST_CASE("natives: refusal at load names everything missing") {
  Host host;
  auto partial = library(host, false);
  rill_machine* machine = nullptr;
  CHECK(prepare(&machine, &partial.library, 3u) == RILL_E_MODULE);
  auto message = diagnostic(machine);
  CHECK(message.find("create<ISketch>: the host offers no factory for ISketch") != std::string::npos);
  CHECK(message.find("ISketch.Clone: method ISketch.Clone is not registered") != std::string::npos);
  CHECK(message.find("(2)") != std::string::npos);  // no factory, no Clone
  rill_machine_destroy(machine);

  // Nothing registered: every native is named.
  CHECK(prepare(&machine, nullptr, 0) == RILL_E_MODULE);
  message = diagnostic(machine);
  CHECK(message.find("(14)") != std::string::npos);
  CHECK(message.find("library test.sketch is not registered") != std::string::npos);
  CHECK(loadDetails(machine).find("\"code\":\"native-binding-missing\"") != std::string::npos);
  rill_machine_destroy(machine);
}

// spec: CONTRACT-HOST-004(2)
TEST_CASE("natives: a version mismatch carries both versions") {
  Host host;
  auto lib = library(host, true);
  lib.library.version += 1;
  rill_machine* machine = nullptr;
  REQUIRE(prepare(&machine, &lib.library, 3u) == RILL_E_MODULE);
  const auto details = loadDetails(machine);
  CHECK(details.find("\"code\":\"native-binding-mismatch\"") != std::string::npos);
  CHECK(details.find("\"actual\":\"" + std::to_string(lib.library.version) + "\"") != std::string::npos);
  CHECK(details.find("\"expected\":\"" + std::to_string(lib.library.version - 1) + "\"") != std::string::npos);
  rill_machine_destroy(machine);
}

// spec: VM-NATIVE-001(4), CONTRACT-NATIVES-002(2)
TEST_CASE("natives: a bind callback refuses the program with its own text") {
  Host host;
  host.refusal = "Point has no z";
  auto lib = library(host, true);
  rill_machine* machine = nullptr;
  CHECK(prepare(&machine, &lib.library, 3u) == RILL_E_MODULE);
  CHECK(diagnostic(machine).find("test.sketch: Point has no z") != std::string::npos);
  CHECK(host.binds == 1);
  rill_machine_destroy(machine);
}

// spec: VM-NATIVE-003(3), VM-TRAP-001(6), CONTRACT-NATIVES-004(1)
TEST_CASE("natives: a failing native traps NativeFailed with its message") {
  Host host;
  auto lib = library(host, true);
  rill_machine* machine = nullptr;
  REQUIRE(prepare(&machine, &lib.library, 3u, "failing") == RILL_OK);
  rill_exit_record exit{};
  exit.struct_size = sizeof(exit);
  REQUIRE(rill_machine_run(machine, &exit) == RILL_OK);
  CHECK(exit.status == RILL_EXIT_TRAPPED);
  CHECK(exit.trap_code == RILL_TRAP_NATIVE_FAILED);
  CHECK(trapMessage(machine).find("ISketch.Describe: exact Tagged(tag)") != std::string::npos);
  rill_machine_destroy(machine);
}

// spec: CONTRACT-NATIVES-001(1), CONTRACT-NATIVES-001(2), CONTRACT-NATIVES-001(3), VM-NATIVE-001(1)
TEST_CASE("natives: registration refuses a second library, rights outside the domain, and other slot kinds") {
  Host host;
  auto lib = library(host, true);
  const auto bytes = fixture();
  const auto runtime = prelude();
  rill_machine* machine = nullptr;
  REQUIRE(rill_machine_create(nullptr, &machine) == RILL_OK);
  REQUIRE(rill_machine_load_module(machine, bytes.data(), bytes.size()) == RILL_OK);
  REQUIRE(rill_machine_load_module(machine, runtime.data(), runtime.size()) == RILL_OK);
  REQUIRE(rill_native_register(machine, &lib.library) == RILL_OK);
  CHECK(rill_native_register(machine, &lib.library) != RILL_OK);
  CHECK(rill_native_grant(machine, "test.sketch", 4u) == RILL_E_INVALID_ARGUMENT);
  CHECK(rill_native_grant(machine, "unknown.library", 1u) == RILL_E_NOT_FOUND);
  rill_machine_destroy(machine);

  auto wrong = library(host, true);
  wrong.methods[0].slots = "i:oii";  // Count takes an f64 weight
  wrong.ifaces[0].methods = wrong.methods.data();
  CHECK(prepare(&machine, &wrong.library, 3u) == RILL_E_MODULE);
  CHECK(diagnostic(machine).find("ISketch.Count: slot kinds differ (module i:oid, host i:oii)") != std::string::npos);
  rill_machine_destroy(machine);
}

namespace {

// A factory whose object the tests below only call through.
int makeHostObject(void*, rill_native_call call) {
  rill_value object = 0;
  if (rill_new_host(call, rill_native_result_type(call), 1, &object) != 0)
    return rill_native_fail(call, "no host object");
  rill_native_return(call, object);
  return 0;
}

}  // namespace

namespace {

// Gives the tuple or array it was passed back, copied part by part. A tuple's elements are its
// fields, and a nullable scalar is a box in both.
int copyBack(void*, rill_native_call call) {
  const auto* machine = rill_native_call_machine(call);
  const auto from = rill_native_arg(call, 1);
  const auto type = rill_native_arg_type(call, 1);
  const auto result = rill_native_result_type(call);
  const auto kind = rill_native_type_kind(machine, type);
  const bool isTuple = kind == RILL_TYPE_TUPLE;
  size_t count = rill_native_type_items(machine, type);
  rill_value copy = 0;
  if (!isTuple && (kind != RILL_TYPE_ARRAY || rill_value_length(call, from, &count) != 0))
    return rill_native_fail(call, "neither a tuple nor an array");
  if ((isTuple ? rill_new_record(call, result, &copy) : rill_new_array(call, result, count, &copy)) != 0)
    return rill_native_fail(call, "cannot make the copy");
  for (size_t i = 0; i < count; ++i) {
    rill_value part = 0;
    const auto partType = rill_native_type_item(machine, type, isTuple ? i : 0);
    if ((isTuple ? rill_value_field(call, from, type, i, &part) : rill_value_element(call, from, i, &part)) != 0)
      return rill_native_fail(call, "unreadable part");
    rill_value payload = 0;
    if (part != 0 && rill_native_type_kind(machine, partType) == RILL_TYPE_F64 &&
        (rill_value_unbox(call, part, &payload) != 0 || rill_box(call, partType, payload, &part) != 0))
      return rill_native_fail(call, "cannot box the part");
    if ((isTuple ? rill_record_set(call, copy, result, i, part) : rill_array_set(call, copy, i, part)) != 0)
      return rill_native_fail(call, "cannot set the part");
  }
  rill_native_return(call, copy);
  return 0;
}

}  // namespace

// spec: CONTRACT-NATIVES-003(2), CONTRACT-NATIVES-004(6)
TEST_CASE("natives: a host makes tuples and arrays of nullable scalars") {
  const std::string fixturePath = RILL_NATIVES_FIXTURE;
  const auto program = readFile(fixturePath.substr(0, fixturePath.find_last_of('/') + 1) + "native_structures.rmod");
  REQUIRE_FALSE(program.empty());
  std::vector<rill_native_method> methods = {
      {"IStructures.Pair", "o:oo", 0, copyBack, nullptr},
      {"IStructures.Gaps", "a:oa", 0, copyBack, nullptr},
  };
  rill_native_interface iface{"IStructures", 0, makeHostObject, nullptr, methods.data(), methods.size()};
  rill_native_library library{};
  library.struct_size = sizeof(library);
  library.name = "test.structures";
  library.version = 1;
  library.interfaces = &iface;
  library.interface_count = 1;
  rill_machine* machine = nullptr;
  REQUIRE(rill_machine_create(nullptr, &machine) == RILL_OK);
  REQUIRE(rill_machine_load_module(machine, program.data(), program.size()) == RILL_OK);
  REQUIRE(rill_native_register(machine, &library) == RILL_OK);
  const auto status = rill_machine_select_entry(machine, "main");
  if (status != RILL_OK)
    MESSAGE(diagnostic(machine));
  REQUIRE(status == RILL_OK);
  const auto exit = run(machine);
  CHECK(exit.status == RILL_EXIT_RETURNED);
  CHECK(exit.value == 111);
  rill_machine_destroy(machine);
}

namespace {

int sumTable(void*, rill_native_call call) {
  const auto table = rill_native_arg(call, 1);
  const auto map = rill_native_arg_type(call, 1);
  size_t count = 0;
  double sum = 0;
  if (rill_native_type_kind(rill_native_call_machine(call), map) != RILL_TYPE_MAP ||
      rill_value_map_length(call, table, map, &count) != 0)
    return rill_native_fail(call, "not a map");
  for (size_t i = 0; i < count; ++i) {
    rill_value key = 0, value = 0;
    if (rill_value_map_entry(call, table, map, i, &key, &value) != 0)
      return rill_native_fail(call, "unreadable entry");
    sum += asDouble(value) * static_cast<double>(i + 1);
  }
  rill_native_return(call, fromDouble(sum));
  return 0;
}

int fillTable(void*, rill_native_call call) {
  const auto table = rill_native_arg(call, 1);
  const auto map = rill_native_arg_type(call, 1);
  rill_value key = 0;
  for (int i = 0; i < 10; ++i) {
    const auto name = "k" + std::to_string(i);
    if (rill_new_string(call, name.data(), name.size(), &key) != 0 ||
        rill_map_add(call, table, map, key, fromDouble(i)) != 0)
      return rill_native_fail(call, "cannot add an entry");
  }
  if (rill_new_string(call, "k3", 2, &key) != 0 || rill_map_add(call, table, map, key, fromDouble(1)) == 0)
    return rill_native_fail(call, "a repeated text key was accepted");
  return 0;
}

int makeTable(void*, rill_native_call call) {
  const auto map = rill_native_result_type(call);
  rill_value table = 0, b = 0, z = 0;
  const auto add = [&](double key, rill_value value) { return rill_map_add(call, table, map, fromDouble(key), value) == 0; };
  if (rill_new_map(call, map, &table) != 0 || rill_new_string(call, "b", 1, &b) != 0 || rill_new_string(call, "z", 1, &z) != 0 ||
      !add(2, b) || !add(-0.0, z) || !add(std::nan(""), b))
    return rill_native_fail(call, "cannot build a table");
  if (add(0, b) || add(std::nan(""), b))
    return rill_native_fail(call, "a repeated number key was accepted");
  rill_native_return(call, table);
  return 0;
}

}  // namespace

// spec: CONTRACT-NATIVES-004(6), VM-LOAD-009(6)
TEST_CASE("natives: a map laid out as TypeScript's is read and built") {
  const std::string fixturePath = RILL_NATIVES_FIXTURE;
  const auto program = readFile(fixturePath.substr(0, fixturePath.find_last_of('/') + 1) + "natives_entry_map.rmod");
  REQUIRE_FALSE(program.empty());
  std::vector<rill_native_method> methods = {
      {"ITable.Sum", "d:oo", 0, sumTable, nullptr},
      {"ITable.Fill", "v:oo", 0, fillTable, nullptr},
      {"ITable.Make", "o:o", 0, makeTable, nullptr},
  };
  rill_native_interface iface{"ITable", 0, makeHostObject, nullptr, methods.data(), methods.size()};
  rill_native_library library{};
  library.struct_size = sizeof(library);
  library.name = "test.table";
  library.version = 1;
  library.interfaces = &iface;
  library.interface_count = 1;
  rill_machine* machine = nullptr;
  REQUIRE(rill_machine_create(nullptr, &machine) == RILL_OK);
  REQUIRE(rill_machine_load_module(machine, program.data(), program.size()) == RILL_OK);
  REQUIRE(rill_native_register(machine, &library) == RILL_OK);
  const auto status = rill_machine_select_entry(machine, "main");
  if (status != RILL_OK)
    MESSAGE(diagnostic(machine));
  REQUIRE(status == RILL_OK);
  const auto exit = run(machine);
  CHECK(exit.status == RILL_EXIT_RETURNED);
  CHECK(exit.value == 3376515);
  rill_machine_destroy(machine);
}


// spec: VM-CAP-006
TEST_CASE("natives: count budgets are configurable and omitted ABI fields reset defaults") {
  for (int mode : {0,1,2,3,4}) {
    Host host;
    auto lib = library(host, true);
    rill_machine* machine = nullptr;
    REQUIRE(prepare(&machine, &lib.library, 3u) == RILL_OK);
    rill_budget budget{};
    budget.struct_size = sizeof(budget);
    budget.isolates = budget.fibers = budget.queue_capacity = budget.inflight_requests = UINT32_MAX;
    budget.max_native_calls = mode == 1 ? 0 : 1;
    budget.max_live_allocations = mode == 1 ? 1 : 0;
    REQUIRE(rill_machine_set_budget(machine, &budget) == RILL_OK);
    if (mode >= 2) {
      budget.max_native_calls = 0;
      if (mode == 3) budget.struct_size = 20; // Original ABI.
      if (mode == 4) budget.struct_size = 32; // Byte-budget ABI.
      REQUIRE(rill_machine_set_budget(machine, &budget) == RILL_OK);
    }
    const auto exit = run(machine);
    if (mode < 2) {
      CHECK(exit.status == RILL_EXIT_TRAPPED);
      char message[1024]{};
      size_t length = 0;
      REQUIRE(rill_exit_message(machine, message, sizeof(message), &length) == RILL_OK);
      CHECK(std::string(message, length).find("count budget exhausted") != std::string::npos);
    } else {
      CHECK(exit.status == RILL_EXIT_RETURNED);
      CHECK(exit.value == 4209);
    }
    rill_machine_destroy(machine);
  }
}

namespace {

std::string hex(const uint8_t (&digest)[32]) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  for (const auto byte : digest) {
    out += kHex[byte >> 4];
    out += kHex[byte & 0xF];
  }
  return out;
}

rill_accounting accounting(rill_machine* machine) {
  rill_accounting used{};
  used.struct_size = sizeof(used);
  REQUIRE(rill_machine_accounting(machine, &used) == RILL_OK);
  return used;
}

}  // namespace

// spec: CONTRACT-HOST-009(1), CONTRACT-HOST-009(2), CONTRACT-HOST-009(3)
TEST_CASE("accounting: a run reports its steps, peaks and native calls through the ABI") {
  Host host;
  auto lib = library(host, true);

  // The stepped drive: every boundary counted, readable part way and after.
  rill_machine* stepped = nullptr;
  REQUIRE(prepare(&stepped, &lib.library, 3u) == RILL_OK);
  rill_accounting early{};
  early.struct_size = sizeof(early);
  CHECK(rill_machine_accounting(stepped, &early) == RILL_E_STATE);
  REQUIRE(rill_machine_begin(stepped) == RILL_OK);
  uint64_t steps = 0;
  rill_drive_result drive{};
  drive.struct_size = sizeof(drive);
  REQUIRE(rill_machine_step(stepped, 10, &drive) == RILL_OK);
  steps += drive.steps_used;
  const auto partWay = accounting(stepped);
  CHECK(partWay.flags == RILL_ACCOUNTING_STEPS);
  CHECK(partWay.steps == steps);
  while (drive.state != RILL_DRIVE_EXITED) {
    REQUIRE(rill_machine_step(stepped, 1000, &drive) == RILL_OK);
    steps += drive.steps_used;
  }
  rill_exit_record exit{};
  exit.struct_size = sizeof(exit);
  REQUIRE(rill_machine_exit(stepped, &exit) == RILL_OK);
  REQUIRE(exit.value == 4209);
  const auto used = accounting(stepped);
  CHECK(used.flags == RILL_ACCOUNTING_STEPS);
  CHECK(used.steps == steps);
  CHECK(used.steps > partWay.steps);
  CHECK(used.native_calls == 5);  // create, Count, Scale, Clone, AddPoint
  CHECK(used.peak_call_depth >= 1);
  CHECK(used.peak_heap_bytes > 0);
  CHECK(used.peak_live_allocations > 0);
  CHECK(used.peak_fibers == 0);
  CHECK(used.peak_isolates == 0);
  CHECK(used.reserved == 0);
  rill_machine_destroy(stepped);

  // Blocking runs expose resource peaks with the legacy steps flag unset.
  rill_machine* blocking = nullptr;
  REQUIRE(prepare(&blocking, &lib.library, 3u) == RILL_OK);
  REQUIRE(run(blocking).value == 4209);
  const auto ran = accounting(blocking);
  CHECK(ran.flags == 0);
  CHECK(ran.steps == 0);
  CHECK(ran.native_calls == used.native_calls);
  CHECK(ran.peak_call_depth == used.peak_call_depth);
  CHECK(ran.peak_heap_bytes == used.peak_heap_bytes);
  CHECK(ran.peak_live_allocations == used.peak_live_allocations);

  // A loaded module's identity: its name, the content digest importers pin
  // and the digest of the exact bytes loaded, which CMake hashed on its own.
  size_t modules = 0;
  REQUIRE(rill_module_count(blocking, &modules) == RILL_OK);
  REQUIRE(modules == 2);
  std::map<std::string, rill_module_digest> digests;
  for (uint32_t index = 0; index < modules; ++index) {
    char name[256];
    size_t length = 0;
    REQUIRE(rill_module_name(blocking, index, name, sizeof(name), &length) == RILL_OK);
    rill_module_digest digest{};
    digest.struct_size = sizeof(digest);
    REQUIRE(rill_module_digest_get(blocking, index, &digest) == RILL_OK);
    digests[std::string(name, length)] = digest;
  }
  rill_module_digest none{};
  none.struct_size = sizeof(none);
  CHECK(rill_module_digest_get(blocking, 2, &none) == RILL_E_INVALID_ARGUMENT);
  REQUIRE(digests.size() == 2);
  for (const auto& [name, digest] : digests) {
    INFO(name);
    if (name == "Prelude") {
      // No dependency digests to zero: the content is the bytes.
      CHECK(hex(digest.bytes_sha256) == RILL_NATIVES_PRELUDE_SHA256);
      CHECK(hex(digest.content_sha256) == RILL_NATIVES_PRELUDE_SHA256);
    } else {
      // It pins Prelude, so its content digest leaves that pin out.
      CHECK(hex(digest.bytes_sha256) == RILL_NATIVES_FIXTURE_SHA256);
      CHECK(hex(digest.content_sha256) != RILL_NATIVES_FIXTURE_SHA256);
    }
  }
  rill_machine_destroy(blocking);
}

namespace {

using Machine = std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)>;

Machine spawnMachine(const char* modulePath, const char* entry) {
  const auto module = readFile(modulePath);
  const auto dependency = prelude();
  rill_machine* raw = nullptr;
  REQUIRE(rill_machine_create(nullptr, &raw) == RILL_OK);
  Machine machine(raw, rill_machine_destroy);
  REQUIRE(rill_machine_load_module(raw, module.data(), module.size()) == RILL_OK);
  REQUIRE(rill_machine_load_module(raw, dependency.data(), dependency.size()) == RILL_OK);
  REQUIRE(rill_machine_select_entry(raw, entry) == RILL_OK);
  REQUIRE(rill_grant_root(raw, RILL_SERVICE_SPAWN, RILL_RIGHT_INVOKE) == RILL_OK);
  return machine;
}

struct ShareProvider {
  std::vector<uint64_t> shares;
  size_t offered = 0;
  std::map<uint32_t, std::thread> workers;
};

const rill_context_vtable shareProvider{
    sizeof(rill_context_vtable),
    [](void* data, uint32_t id, void (*entry)(void*), void* arg) -> uint32_t {
      static_cast<ShareProvider*>(data)->workers.try_emplace(id, entry, arg);
      return RILL_CONTEXT_STARTED;
    },
    [](void* data, uint32_t id) {
      auto& worker = static_cast<ShareProvider*>(data)->workers.at(id);
      if (worker.joinable())
        worker.join();
    }};

uint32_t selectShare(void* data, uint32_t, uint64_t* share) {
  auto& provider = *static_cast<ShareProvider*>(data);
  if (provider.offered == provider.shares.size())
    return RILL_CONTEXT_REFUSED;
  *share = provider.shares[provider.offered++];
  return RILL_CONTEXT_STARTED;
}

rill_step_accounting stepAccounting(const rill_machine* machine) {
  rill_step_accounting out{};
  out.struct_size = sizeof(out);
  REQUIRE(rill_machine_step_accounting(machine, &out) == RILL_OK);
  return out;
}

uint32_t finishStepping(rill_machine* machine, uint64_t slice) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  rill_drive_result drive{};
  drive.struct_size = sizeof(drive);
  do {
    REQUIRE(rill_machine_step(machine, slice, &drive) == RILL_OK);
    if (drive.state >= RILL_DRIVE_EXITED)
      return drive.state;
    if (drive.state == RILL_DRIVE_BLOCKED || drive.state == RILL_DRIVE_IDLE)
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  } while (std::chrono::steady_clock::now() < deadline);
  FAIL("stepped machine did not finish");
  return drive.state;
}

rill_exit_record stepExit(rill_machine* machine) {
  rill_exit_record exit{};
  exit.struct_size = sizeof(exit);
  REQUIRE(rill_machine_exit(machine, &exit) == RILL_OK);
  return exit;
}

std::string exitMessage(rill_machine* machine) {
  char message[512]{};
  size_t length = 0;
  REQUIRE(rill_exit_message(machine, message, sizeof(message), &length) == RILL_OK);
  return message;
}

}  // namespace

// spec: HOST-STEP-003(6), HOST-STEP-005(2), VM-ISO-001(3), CONTRACT-HOST-009(5)
TEST_CASE("independent contexts reserve credit before start and return unused credit at join") {
  constexpr uint64_t root = 1024;
  ShareProvider provider{{16, 14}, 0, {}};
  auto machine = spawnMachine(RILL_STEP_SHARES_FIXTURE, "reuse");
  SUBCASE("an unaffordable share never calls start") {
    REQUIRE(rill_machine_set_contexts_with_step_shares(
        machine.get(), &shareProvider, selectShare, &provider) == RILL_OK);
    REQUIRE(rill_machine_begin_with_step_shares(machine.get(), root + 15, root) == RILL_OK);
    REQUIRE(finishStepping(machine.get(), 5000) == RILL_DRIVE_EXITED);
    CHECK(stepExit(machine.get()).status == RILL_EXIT_TRAPPED);
    CHECK(exitMessage(machine.get()).find("share exceeds the remaining machine total") != std::string::npos);
    CHECK(provider.workers.empty());
    CHECK(stepAccounting(machine.get()).available == root + 15 - accounting(machine.get()).steps);
  }
  SUBCASE("a provider without a share selector is refused") {
    REQUIRE(rill_machine_set_contexts(machine.get(), &shareProvider, &provider) == RILL_OK);
    REQUIRE(rill_machine_begin_with_step_limit(machine.get(), root) == RILL_OK);
    REQUIRE(finishStepping(machine.get(), 5000) == RILL_DRIVE_EXITED);
    CHECK(stepExit(machine.get()).status == RILL_EXIT_TRAPPED);
    CHECK(exitMessage(machine.get()).find("requires an explicit step share") != std::string::npos);
    CHECK(provider.workers.empty());
  }
  SUBCASE("the next reservation can use a joined worker's refund") {
    REQUIRE(rill_machine_set_contexts_with_step_shares(
        machine.get(), &shareProvider, selectShare, &provider) == RILL_OK);
    REQUIRE(rill_machine_begin_with_step_shares(machine.get(), root + 16, root) == RILL_OK);
    CHECK(stepAccounting(machine.get()).available == 16);
    REQUIRE(finishStepping(machine.get(), 5000) == RILL_DRIVE_EXITED);
    CHECK(stepExit(machine.get()).status == RILL_EXIT_RETURNED);
    CHECK(provider.workers.size() == 2);
    const auto all = stepAccounting(machine.get());
    CHECK(all.steps == accounting(machine.get()).steps + 4);
    CHECK(all.available == root + 16 - all.steps);
  }
}

// spec: HOST-STEP-003(6), CONTRACT-HOST-009(5)
TEST_CASE("a finished unjoined context holds its credit until drive exit") {
  constexpr uint64_t root = 1024;
  constexpr uint64_t total = root + 16;
  ShareProvider provider{{16, 14}, 0, {}};
  auto machine = spawnMachine(RILL_STEP_SHARES_FIXTURE, "unjoined");
  REQUIRE(rill_machine_set_contexts_with_step_shares(
      machine.get(), &shareProvider, selectShare, &provider) == RILL_OK);
  REQUIRE(rill_machine_begin_with_step_shares(machine.get(), total, root) == RILL_OK);

  rill_drive_result drive{};
  drive.struct_size = sizeof(drive);
  for (uint64_t step = 0; step < root && provider.workers.empty(); ++step) {
    REQUIRE(rill_machine_step(machine.get(), 1, &drive) == RILL_OK);
    REQUIRE(drive.state < RILL_DRIVE_EXITED);
  }
  REQUIRE(provider.workers.size() == 1);
  // Wait from the host so the worker is definitely finished before the next
  // spawn, while the guest has never joined it.
  provider.workers.begin()->second.join();
  CHECK(stepAccounting(machine.get()).available == 0);
  REQUIRE(finishStepping(machine.get(), root) == RILL_DRIVE_EXITED);
  CHECK(stepExit(machine.get()).status == RILL_EXIT_TRAPPED);
  CHECK(exitMessage(machine.get()).find("share exceeds the remaining machine total") != std::string::npos);
  CHECK(provider.offered == 2);
  CHECK(provider.workers.size() == 1);
  const auto used = stepAccounting(machine.get());
  CHECK(used.available == total - used.steps);
}

// spec: HOST-STEP-005(2)
TEST_CASE("a share selector requires a fixed-share drive") {
  constexpr uint64_t root = 1024;
  ShareProvider provider{{16, 14}, 0, {}};
  auto machine = spawnMachine(RILL_STEP_SHARES_FIXTURE, "reuse");
  REQUIRE(rill_machine_set_contexts_with_step_shares(
      machine.get(), &shareProvider, selectShare, &provider) == RILL_OK);
  rill_exit_record exit{};
  exit.struct_size = sizeof(exit);
  REQUIRE(rill_machine_run(machine.get(), &exit) == RILL_E_STATE);
  REQUIRE(rill_machine_begin(machine.get()) == RILL_E_STATE);
  REQUIRE(rill_debug_begin(machine.get()) == RILL_E_STATE);
  CHECK(provider.offered == 0);
  CHECK(provider.workers.empty());

  REQUIRE(rill_machine_begin_with_step_shares(machine.get(), root + 16, root) == RILL_OK);
  REQUIRE(finishStepping(machine.get(), root) == RILL_DRIVE_EXITED);
  CHECK(stepExit(machine.get()).status == RILL_EXIT_RETURNED);
}

// spec: HOST-STEP-002(5), HOST-STEP-002(6), HOST-STEP-003(4)
TEST_CASE("root return and trap stand at a spent share with deferred cleanup pending") {
  for (const auto& [entry, limit, expectedCount, status] : {
      std::tuple{"returned", 157u, 157u, RILL_EXIT_RETURNED},
      std::tuple{"trapped", 156u, 156u, RILL_EXIT_TRAPPED}}) {
    CAPTURE(entry);
    auto machine = spawnMachine(RILL_STEP_SHARES_FIXTURE, entry);
    REQUIRE(rill_machine_begin_with_step_limit(machine.get(), limit) == RILL_OK);
    REQUIRE(finishStepping(machine.get(), 1) == RILL_DRIVE_EXITED);
    CHECK(stepAccounting(machine.get()).steps == expectedCount);
    const auto exit = stepExit(machine.get());
    CHECK(exit.status == status);
    if (status == RILL_EXIT_RETURNED)
      CHECK(exit.value == 7);
    else
      CHECK(exitMessage(machine.get()) == "unhandled exception");
  }
}

// spec: HOST-STEP-002(5), HOST-STEP-003(6)
TEST_CASE("a worker charges its ready service delivery before publishing share exhaustion") {
  // The request dispatch spends the twelfth unit and leaves its response owed.
  constexpr uint64_t child = 12;
  constexpr uint64_t root = 2048;
  std::array<uint64_t, 2> workerSteps{};
  for (size_t i = 0; i < workerSteps.size(); ++i) {
    ShareProvider provider{{child}, 0, {}};
    std::atomic<rill_request*> owed{nullptr};
    auto machine = spawnMachine(RILL_STEP_SHARES_FIXTURE, "owed");
    const rill_service_vtable calls{
        sizeof(rill_service_vtable),
        [](void* data, rill_request* request, const rill_request_info*) {
          static_cast<std::atomic<rill_request*>*>(data)->store(request);
        }, nullptr, nullptr, nullptr};
    const rill_service_operation operation{1, 16};
    const rill_service_contract contract{sizeof(contract), 1, 1, 20, 1, &operation, 0, nullptr};
    const auto kind = static_cast<rill_service_kind>(32);
    REQUIRE(rill_service_register_contract(machine.get(), 32, &contract, &calls, &owed) == RILL_OK);
    REQUIRE(rill_grant_root(machine.get(), kind, 20) == RILL_OK);
    REQUIRE(rill_machine_set_contexts_with_step_shares(
        machine.get(), &shareProvider, selectShare, &provider) == RILL_OK);
    REQUIRE(rill_machine_begin_with_step_shares(machine.get(), root + child, root) == RILL_OK);

    rill_drive_result drive{};
    drive.struct_size = sizeof(drive);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!owed.load() && std::chrono::steady_clock::now() < deadline) {
      REQUIRE(rill_machine_step(machine.get(), 50000, &drive) == RILL_OK);
      REQUIRE(drive.state < RILL_DRIVE_EXITED);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    auto* request = owed.exchange(nullptr);
    REQUIRE(request != nullptr);
    const std::vector<uint8_t> bytes(i * 8000);
    REQUIRE(rill_request_complete(request, RILL_COMPLETE_RESPONSE, 0, bytes.data(), bytes.size()) == RILL_OK);
    REQUIRE(finishStepping(machine.get(), 50000) == RILL_DRIVE_EXITED);
    CHECK(stepExit(machine.get()).status == RILL_EXIT_TRAPPED);
    CHECK(exitMessage(machine.get()).find("instruction budget 12 exhausted at") != std::string::npos);
    workerSteps[i] = stepAccounting(machine.get()).steps - accounting(machine.get()).steps;
  }
  CHECK(workerSteps[0] == 31);
  CHECK(workerSteps[1] == workerSteps[0] + 1000);
}

// spec: HOST-STEP-001(4), HOST-STEP-002(6)
TEST_CASE("exhaustion is reported once and the exit record stays accessible") {
  auto machine = spawnMachine(RILL_CONTEXT_TOTAL_FIXTURE, nullptr);
  REQUIRE(rill_machine_begin_with_step_limit(machine.get(), 1) == RILL_OK);
  REQUIRE(finishStepping(machine.get(), 1) == RILL_DRIVE_EXHAUSTED);
  rill_drive_result drive{};
  drive.struct_size = sizeof(drive);
  CHECK(rill_machine_poll(machine.get(), &drive) == RILL_E_STATE);
  CHECK(rill_machine_step(machine.get(), 1, &drive) == RILL_E_STATE);
  CHECK(stepExit(machine.get()).status == RILL_EXIT_TRAPPED);
  // The first instruction allocates the spawned function: one unit, and nine for the object.
  CHECK(exitMessage(machine.get()) == "instruction budget 1 exhausted at 10");
  CHECK(stepAccounting(machine.get()).steps == 10);
}

// spec: CONTRACT-HOST-006(2), CONTRACT-HOST-009(2)
TEST_CASE("the 3.0 stepped drive still reports only its own step work") {
  ShareProvider provider{};
  auto machine = spawnMachine(RILL_CONTEXT_TOTAL_FIXTURE, nullptr);
  REQUIRE(rill_machine_set_contexts(machine.get(), &shareProvider, &provider) == RILL_OK);
  REQUIRE(rill_machine_begin(machine.get()) == RILL_OK);
  REQUIRE(finishStepping(machine.get(), 1) == RILL_DRIVE_EXITED);
  CHECK(stepExit(machine.get()).status == RILL_EXIT_RETURNED);
  CHECK(accounting(machine.get()).steps == 148);
  rill_step_accounting unused{};
  unused.struct_size = sizeof(unused);
  CHECK(rill_machine_step_accounting(machine.get(), &unused) == RILL_E_STATE);
}

// A Describe whose failure message is everything a host should not log as
// it stands: a line break, a terminal escape, a backslash, a bidirectional
// override, a byte that is not UTF-8, well-formed text that is kept, and
// far more of it than a message may hold.
int hostileDescribe(void*, rill_native_call call) {
  std::string message = "line\nbreak \x1b[31m red \\ \xE2\x80\xAE" "evil \xFF caf\xC3\xA9";
  message += std::string(10000, 'x');
  return rill_native_fail(call, message.c_str());
}

// spec: CONTRACT-HOST-004(6)
TEST_CASE("trap text: a program's message and name are escaped and bounded") {
  Host host;
  auto lib = library(host, true);
  for (auto& method : lib.methods)
    if (std::string(method.symbol) == "ISketch.Describe")
      method.call = hostileDescribe;
  rill_machine* machine = nullptr;
  REQUIRE(prepare(&machine, &lib.library, 3u, "failing") == RILL_OK);
  REQUIRE(run(machine).status == RILL_EXIT_TRAPPED);
  char buffer[8192];
  size_t length = 0;
  REQUIRE(rill_exit_message(machine, buffer, sizeof(buffer), &length) == RILL_OK);
  const std::string message(buffer, length);
  const std::string expected =
      "ISketch.Describe: line\\x0Abreak \\x1B[31m red \\\\ \\u{202E}evil \\xFF caf\xC3\xA9";
  CHECK(message.rfind(expected, 0) == 0);
  CHECK(message.size() <= 4096 + 24);
  CHECK(message.find('\n') == std::string::npos);
  // The cut is counted in the original's bytes.
  CHECK(message.substr(message.size() - 14) == " [+5975 bytes]");
  REQUIRE(rill_exit_report(machine, buffer, sizeof(buffer), &length) == RILL_OK);
  const std::string report(buffer, length);
  CHECK(report.rfind("trap NativeFailed: " + message + "\nstack:\n  at ", 0) == 0);
  rill_machine_destroy(machine);
}

// VM-NATIVE-004(1), VM-NATIVE-004(2), CONTRACT-NATIVES-001(3)
TEST_CASE("two machines share prepared bindings but check their own replacement grants") {
  Host host;
  auto lib = library(host, true);
  rill_program* program = nullptr;
  REQUIRE(rill_program_create(nullptr, &program) == RILL_OK);
  const std::unique_ptr<rill_program, decltype(&rill_program_release)> owner(program, rill_program_release);
  for (const auto& bytes : {fixture(), prelude()})
    REQUIRE(rill_program_load_module(program, bytes.data(), bytes.size()) == RILL_OK);
  REQUIRE(rill_program_native_register(program, &lib.library) == RILL_OK);
  REQUIRE(rill_program_prepare(program, "grantedNativeInChild") == RILL_OK);
  rill_machine* allowed = nullptr;
  rill_machine* denied = nullptr;
  REQUIRE(rill_machine_create_from_program(program, nullptr, &allowed) == RILL_OK);
  const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> a(allowed, rill_machine_destroy);
  REQUIRE(rill_machine_create_from_program(program, nullptr, &denied) == RILL_OK);
  const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> b(denied, rill_machine_destroy);
  for (auto* machine : {allowed, denied}) {
    REQUIRE(rill_grant_root(machine, RILL_SERVICE_SPAWN, RILL_RIGHT_INVOKE) == RILL_OK);
    REQUIRE(rill_native_grant(machine, lib.library.name, 3) == RILL_OK);
  }
  REQUIRE(rill_native_grant(denied, lib.library.name, 0) == RILL_OK);
  rill_exit_record exit{};
  exit.struct_size = sizeof(exit);
  CHECK(rill_machine_run(denied, &exit) == RILL_E_MODULE);
  CHECK(host.finalized.empty());
  CHECK(run(allowed).value == 42);
  CHECK(host.binds == 1);
  CHECK(host.finalized == std::vector<uint64_t>{7});
}
