#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace caldril::tools {

// spec: VM-DIAG-009(1)
// Shared by the Host ABI command-line driver and the standalone graph loader.
class ModuleSearch {
 public:
  explicit ModuleSearch(const std::vector<std::filesystem::path>& directories);
  bool resolve(const std::filesystem::path& referrer, std::string_view name,
               std::filesystem::path& result) const;
  std::string describe(const std::filesystem::path& referrer) const;

 private:
  std::vector<std::filesystem::path> directoriesFor(const std::filesystem::path& referrer) const;
  std::vector<std::filesystem::path> directories_;
};

} // namespace caldril::tools
