#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace caldril::host {

class Args {
public:
  void set(std::vector<std::string> args);
  int32_t count() const;
  std::string_view get(int32_t index) const;

private:
  std::vector<std::string> args_;
};

} // namespace caldril::host
