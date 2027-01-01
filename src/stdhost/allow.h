#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <string_view>

#include "caldril/caldril_host.h"

namespace caldril::host {

// The `--allow` grammar of the standard services (SERVICE-IO-009), in one place so
// that every host that reads it reads it the same: the command-line hosts'
// `--allow` option and the browser runtime's `allow` option.
//
// One value is `all`, a service named alone, or a service narrowed to named
// rights (`console:read`, `fs:read,write`). A service named alone carries every
// right it can hold, including delegate; naming rights grants exactly those.
// Repeats accumulate into `allowed`, so `console:read` then `console:write` is
// `console:read,write`. A value that names an unknown service or right, an empty
// right, or a right its service does not carry is a usage error: `error` says
// why, `allowed` is unchanged, and the result is false.
bool parseAllow(std::string_view value, std::map<rill_service_kind, uint32_t>& allowed,
                std::string& error);

} // namespace caldril::host
