#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "runtime/vm/module_loader.h"

namespace caldril::tools {

struct ModuleGraph {
  vm::ModuleLoadResult loadResult;
  std::string entryModuleName;
  uint16_t entryModuleIndex = 0;
};

bool readFileBytes(const std::filesystem::path& path,
                   std::vector<uint8_t>& bytes,
                   std::string& error);

bool loadModuleGraph(const std::filesystem::path& entryPath,
                     const std::vector<std::filesystem::path>& searchPaths,
                     ModuleGraph& graph,
                     std::string& error);

bool findEntryFunction(const ModuleGraph& graph,
                       const std::optional<std::string>& exportName,
                       vm::FuncRef& entry,
                       std::string& error, vm::LoadDetails* details = nullptr);

// What precedes the name of a TypeScript program's own export in the entry it publishes for it.
// No source identifier contains the colon, so nothing else has the name.
inline const std::string kProgramEntryPrefix = "entry:";

// The function that builds a file of a TypeScript library, once, with what the file imports. It stands in
// the file's namespace; the one for the library's files with `provide` stands in `<module>`.
inline const std::string kFileRunName = "run:";
inline const std::string kModuleNamespace = "<module>";

// What runs before the entry, in order: the files with `provide` of its library, and then the file that
// declares it. Empty for any other module: a program's own entries run its files themselves.
std::vector<vm::FuncRef> entryRuns(const vm::ModuleImage& image, vm::FuncRef entry);

// Whether the entry returns an object, whose reference means nothing once the program has ended.
bool entryReturnsReference(const vm::ModuleImage& image, uint32_t functionIndex);

std::string qualifiedExportName(const vm::ModuleImage& image,
                                const vm::RmodExportedCallable& symbol);

} // namespace caldril::tools
