// Command-line Arguments
//
// The command-line hosts' program arguments.

#include "stdhost/args.h"

namespace caldril::host {

// Set arguments from a vector of strings
void Args::set(std::vector<std::string> args) {
  args_ = std::move(args);
}

// Get the total number of arguments
int32_t Args::count() const {
  return static_cast<int32_t>(args_.size());
}

// Get argument at the specified index
// Returns empty string_view if index is out of bounds
std::string_view Args::get(int32_t index) const {
  if (index < 0)
    return {};
  const auto idx = static_cast<std::size_t>(index);
  if (idx >= args_.size())
    return {};
  return args_[idx];
}

} // namespace caldril::host
