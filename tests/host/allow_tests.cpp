#include <doctest.h>

#include <cstdint>
#include <initializer_list>
#include <map>
#include <string>
#include <utility>

#include "stdhost/allow.h"

namespace caldril::host {

namespace {

struct Parsed {
  bool ok;
  std::map<rill_service_kind, uint32_t> allowed;
  std::string error;
};

Parsed parse(std::initializer_list<const char*> values) {
  Parsed parsed{true, {}, {}};
  for (const char* value : values) {
    if (!parseAllow(value, parsed.allowed, parsed.error)) {
      parsed.ok = false;
      break;
    }
  }
  return parsed;
}

} // namespace

// The one grammar the command-line hosts and the browser runtime read
// (HOST-WASM-STEP, Page service bridge), so a value means the same on both.
// spec: SERVICE-IO-009(2), SERVICE-IO-009(3)
TEST_CASE("An allow value grants a service whole, or exactly the rights it names") {
  const auto all = RILL_RIGHT_READ | RILL_RIGHT_WRITE | RILL_RIGHT_DELEGATE;
  CHECK(parse({"console"}).allowed == std::map<rill_service_kind, uint32_t>{{RILL_SERVICE_CONSOLE, all}});
  CHECK(parse({"console:read,write"}).allowed ==
        std::map<rill_service_kind, uint32_t>{{RILL_SERVICE_CONSOLE, RILL_RIGHT_READ | RILL_RIGHT_WRITE}});
  // Repeats accumulate.
  CHECK(parse({"console:read", "console:write"}).allowed == parse({"console:read,write"}).allowed);
  // CONTRACT-DISCIPLINE-004(2): the retired service has no grant name.
  CHECK(parse({"all"}).allowed.size() == 5);
  CHECK_FALSE(parse({"json:invoke"}).ok);
  CHECK_FALSE(parse({"json"}).ok);
}

// spec: SERVICE-IO-009(3)
TEST_CASE("An allow value that names no right, or one its service lacks, is a usage error") {
  const std::pair<const char*, const char*> refused[] = {
      {"console:", "missing right for --allow: console:"},
      {"console:read,", "missing right for --allow: console:read,"},
      {"console:read,console:write", "unknown right for --allow: console:write"},
      {"console:invoke", "the console service carries no invoke right"},
      {"all:read", "--allow all names every service and takes no rights"},
      {"bogus", "unknown service for --allow: bogus"},
      {"", "unknown service for --allow: "},
  };
  for (const auto& [value, message] : refused) {
    CAPTURE(value);
    std::map<rill_service_kind, uint32_t> allowed{{RILL_SERVICE_FS, RILL_RIGHT_READ}};
    std::string error;
    CHECK_FALSE(parseAllow(value, allowed, error));
    CHECK(error == message);
    // A refused value adds nothing to what the earlier values granted.
    CHECK(allowed == std::map<rill_service_kind, uint32_t>{{RILL_SERVICE_FS, RILL_RIGHT_READ}});
  }
}

} // namespace caldril::host
