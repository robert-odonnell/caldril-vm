#include "tools/module_search.h"

#ifdef _WIN32
#include <windows.h>
#endif

namespace caldril::tools {
namespace {
namespace fs = std::filesystem;

// argv[0] may be a bare name, a link, or supplied by the caller.
fs::path executablePath() {
  std::error_code error;
#ifdef _WIN32
  std::wstring buffer(32768, L'\0');
  const auto size = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
  if (!size || size >= buffer.size())
    return {};
  buffer.resize(size);
  return fs::canonical(buffer, error);
#elif defined(__linux__)
  return fs::canonical("/proc/self/exe", error);
#else
  return {};
#endif
}
} // namespace

ModuleSearch::ModuleSearch(const std::vector<fs::path>& directories) : directories_(directories) {
  if (directories_.empty()) {
    const auto executable = executablePath();
    if (executable.is_absolute())
      directories_.push_back(executable.parent_path() / "std");
  }
}

// spec: VM-DIAG-009(1)
// The last directory belongs to the module declaring this import. Resolve
// even a bare --module filename here, without adding a separate cwd search.
std::vector<fs::path> ModuleSearch::directoriesFor(const fs::path& referrer) const {
  auto directories = directories_;
  std::error_code error;
  const auto path = fs::absolute(referrer, error);
  if (!error)
    directories.push_back(path.parent_path());
  return directories;
}

// spec: VM-DIAG-009(1), VM-LOAD-012
// A reference is a module name, never a path supplied by the program.
// The loader verifies the selected bytes. Never retry a rejected provider.
bool ModuleSearch::resolve(const fs::path& referrer, std::string_view name,
                           fs::path& result) const {
  if (name.empty() || name.find_first_of("/\\:") != name.npos || name.find('\0') != name.npos)
    return false;
  auto file = fs::path(name);
  if (file.extension() != ".rmod")
    file += ".rmod";
  for (const auto& directory : directoriesFor(referrer)) {
    if (directory.empty())
      continue;
    std::error_code error;
    const auto candidate = directory / file;
    if (fs::is_regular_file(candidate, error)) {
      result = fs::absolute(candidate, error);
      return !error;
    }
  }
  return false;
}

std::string ModuleSearch::describe(const fs::path& referrer) const {
  std::string text = " (module search:";
  for (const auto& directory : directoriesFor(referrer)) {
    const auto path = directory.u8string();
    text += " '";
    text.append(reinterpret_cast<const char*>(path.data()), path.size());
    text += "'";
  }
  if (directories_.empty())
    text += " (cannot locate executable for std, specify --module-path)";
  return text + ")";
}

} // namespace caldril::tools
