// The standard services' `--allow` grammar (SERVICE-IO-009), shared by the
// command-line hosts and the browser runtime.

#include "stdhost/allow.h"

namespace caldril::host {

namespace {

struct ServiceName {
  std::string_view name;
  rill_service_kind kind;
  uint32_t rights;  // Everything the service can carry
};

constexpr ServiceName kServices[] = {
    {"console", RILL_SERVICE_CONSOLE, RILL_RIGHT_READ | RILL_RIGHT_WRITE | RILL_RIGHT_DELEGATE},
    {"fs", RILL_SERVICE_FS, RILL_RIGHT_READ | RILL_RIGHT_WRITE | RILL_RIGHT_DELEGATE},
    {"clock", RILL_SERVICE_CLOCK, RILL_RIGHT_INVOKE | RILL_RIGHT_DELEGATE},
    {"args", RILL_SERVICE_ARGS, RILL_RIGHT_INVOKE | RILL_RIGHT_DELEGATE},
    {"spawn", RILL_SERVICE_SPAWN, RILL_RIGHT_INVOKE | RILL_RIGHT_DELEGATE},
};

struct RightName {
  std::string_view name;
  uint32_t right;
};

constexpr RightName kRights[] = {
    {"read", RILL_RIGHT_READ},
    {"write", RILL_RIGHT_WRITE},
    {"invoke", RILL_RIGHT_INVOKE},
    {"delegate", RILL_RIGHT_DELEGATE},
};

} // namespace

bool parseAllow(std::string_view value, std::map<rill_service_kind, uint32_t>& allowed,
                std::string& error) {
  const auto colon = value.find(':');
  const auto serviceName = value.substr(0, colon);
  if (serviceName == "all") {
    if (colon != std::string_view::npos) {
      error = "--allow all names every service and takes no rights";
      return false;
    }
    for (const auto& service : kServices)
      allowed[service.kind] |= service.rights;
    return true;
  }

  const ServiceName* service = nullptr;
  for (const auto& candidate : kServices) {
    if (candidate.name == serviceName)
      service = &candidate;
  }
  if (!service) {
    error = "unknown service for --allow: " + std::string(serviceName);
    return false;
  }
  if (colon == std::string_view::npos) {
    allowed[service->kind] |= service->rights;
    return true;
  }

  const auto rightNames = value.substr(colon + 1);
  uint32_t rights = 0;
  for (std::size_t start = 0;;) {
    const auto comma = rightNames.find(',', start);
    const auto name = rightNames.substr(start, comma - start);
    if (name.empty()) {
      error = "missing right for --allow: " + std::string(value);
      return false;
    }
    const RightName* right = nullptr;
    for (const auto& candidate : kRights) {
      if (candidate.name == name)
        right = &candidate;
    }
    if (!right) {
      error = "unknown right for --allow: " + std::string(name);
      return false;
    }
    if ((service->rights & right->right) == 0) {
      error = "the " + std::string(serviceName) + " service carries no " + std::string(name) +
              " right";
      return false;
    }
    rights |= right->right;
    if (comma == std::string_view::npos)
      break;
    start = comma + 1;
  }
  allowed[service->kind] |= rights;
  return true;
}

} // namespace caldril::host
