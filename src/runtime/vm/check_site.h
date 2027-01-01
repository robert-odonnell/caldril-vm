#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include "common/base/trap_code.h"

namespace caldril::vm {

// spec: RMOD-SECTIONS-012(1)
struct CheckSite {
  uint32_t file = 0, line = 0, column = 0, endLine = 0, endColumn = 0, reason = 0;
  TrapCode code = TrapCode::None;
  bool unpositioned = false;

  bool valid(const std::vector<std::string>& strings) const {
    const bool range = unpositioned
        ? !file && !line && !column && !endLine && !endColumn
        : file < strings.size() && !strings[file].empty() && line && column && endColumn &&
          (line < endLine || (line == endLine && column <= endColumn));
    return range && reason < strings.size() && !strings[reason].empty() &&
        (code == TrapCode::InvalidArray || code == TrapCode::TypeMismatch ||
         code == TrapCode::NullDeref || code == TrapCode::FellOffEnd);
  }
};

} // namespace caldril::vm
