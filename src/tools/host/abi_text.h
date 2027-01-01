#pragma once

// Text out of the Host ABI.
//
// Every ABI verb that produces text takes (buf, cap, len): it reports the
// full length and copies the text only when it fits (CONTRACT-HOST-003).
// This asks once for the length, then once for the text.

#include <cstddef>
#include <string>

#include "caldril/caldril_host.h"

namespace caldril::host {

template <typename Read>
std::string readText(Read read) {
  size_t length = 0;
  if (read(nullptr, 0, &length) != RILL_E_BUFFER_TOO_SMALL || length == 0)
    return {};
  std::string text(length, '\0');
  read(text.data(), text.size() + 1, &length);
  return text;
}

}  // namespace caldril::host
