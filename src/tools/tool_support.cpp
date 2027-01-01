#include "tools/tool_support.h"
#include "tools/module_search.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <limits>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "runtime/vm/module_format.h"

namespace caldril::tools {
namespace {

std::filesystem::path withRmodExtension(std::filesystem::path path) {
  if (!path.has_extension())
    path += ".rmod";
  return path;
}

bool existingPath(const std::filesystem::path& candidate,
                  std::filesystem::path& result) {
  std::error_code error;
  if (!std::filesystem::is_regular_file(candidate, error) || error)
    return false;
  result = std::filesystem::absolute(candidate, error);
  if (error)
    result = candidate;
  return true;
}

std::string moduleName(const vm::ModuleImage& image) {
  if (image.moduleNameSid >= image.stringPool.size())
    return {};
  return image.stringPool[image.moduleNameSid];
}

bool validFunctionIndex(uint32_t index) {
  return index <= std::numeric_limits<uint16_t>::max();
}

} // namespace

bool readFileBytes(const std::filesystem::path& path,
                   std::vector<uint8_t>& bytes,
                   std::string& error) {
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    error = "module not found: " + path.string();
    return false;
  }
  bytes.assign(std::istreambuf_iterator<char>(input),
               std::istreambuf_iterator<char>());
  if (input.bad()) {
    error = "failed to read module: " + path.string();
    return false;
  }
  return true;
}

bool loadModuleGraph(const std::filesystem::path& requestedEntryPath,
                     const std::vector<std::filesystem::path>& searchPaths,
                     ModuleGraph& graph,
                     std::string& error) {
  graph = ModuleGraph{};
  const ModuleSearch search(searchPaths);

  std::filesystem::path entryPath;
  if (!existingPath(withRmodExtension(requestedEntryPath), entryPath)) {
    error = "module not found: " + requestedEntryPath.string();
    return false;
  }

  std::vector<std::filesystem::path> pending{entryPath};
  std::unordered_map<std::string, std::filesystem::path> loadedNames;
  std::vector<vm::ModuleImage> images;

  while (!pending.empty()) {
    const auto path = std::move(pending.back());
    pending.pop_back();

    std::vector<uint8_t> bytes;
    if (!readFileBytes(path, bytes, error))
      return false;

    vm::ModuleImage image;
    std::string readError;
    if (!vm::readModuleFile(bytes, image, &readError)) {
      error = "invalid module '" + path.string() + "': " + readError;
      return false;
    }

    // Link diagnostics include the exact provider selected by the search.
    const auto origin = path.u8string();
    image.origin.assign(reinterpret_cast<const char*>(origin.data()), origin.size());
    const auto name = moduleName(image);
    if (name.empty()) {
      error = "module name missing in: " + path.string();
      return false;
    }

    const auto [existing, inserted] = loadedNames.emplace(name, path);
    if (!inserted) {
      std::error_code pathError;
      if (!std::filesystem::equivalent(existing->second, path, pathError) || pathError) {
        error = "duplicate module name '" + name + "' in '" +
                existing->second.string() + "' and '" + path.string() + "'";
        return false;
      }
      continue;
    }

    if (graph.entryModuleName.empty())
      graph.entryModuleName = name;

    for (std::size_t referenceIndex = 0;
         referenceIndex < image.moduleReferenceNameSids.size();
         ++referenceIndex) {
      const uint32_t referenceSid =
          image.moduleReferenceNameSids[referenceIndex];
      if (referenceSid >= image.stringPool.size()) {
        error = "invalid module reference in: " + path.string();
        return false;
      }
      const auto& referenceName = image.stringPool[referenceSid];
      if (referenceName.empty() || loadedNames.contains(referenceName))
        continue;

      std::filesystem::path referencePath;
      if (!search.resolve(path, referenceName, referencePath)) {
        error = "module '" + referenceName + "' referenced by '" + name +
                "' was not found" + search.describe(path);
        return false;
      }
      pending.push_back(std::move(referencePath));
    }
    images.push_back(std::move(image));
  }

  if (!vm::linkAndVerifyModules(std::move(images), graph.loadResult)) {
    error = graph.loadResult.error;
    return false;
  }

  bool foundEntryModule = false;
  for (std::size_t index = 0; index < graph.loadResult.images.size(); ++index) {
    if (moduleName(graph.loadResult.images[index]) != graph.entryModuleName)
      continue;
    if (index > std::numeric_limits<uint16_t>::max()) {
      error = "entry module index exceeds the VM limit";
      return false;
    }
    graph.entryModuleIndex = static_cast<uint16_t>(index);
    foundEntryModule = true;
    break;
  }
  if (!foundEntryModule) {
    error = "entry module was not loaded";
    return false;
  }
  return true;
}

std::string qualifiedExportName(const vm::ModuleImage& image,
                                const vm::RmodExportedCallable& symbol) {
  std::string result;
  for (const uint32_t namespaceSid : symbol.identity.namespacePath) {
    if (namespaceSid >= image.stringPool.size())
      return {};
    if (!result.empty())
      result.push_back('.');
    result += image.stringPool[namespaceSid];
  }
  if (symbol.identity.nameSid >= image.stringPool.size())
    return {};
  if (!result.empty())
    result.push_back('.');
  result += image.stringPool[symbol.identity.nameSid];
  return result;
}

// spec: CONTRACT-HOST-004(9)
std::vector<vm::FuncRef> entryRuns(const vm::ModuleImage& image, vm::FuncRef entry) {
  const auto textAt = [&](uint32_t sid) {
    return sid < image.stringPool.size() ? std::string_view(image.stringPool[sid]) : std::string_view();
  };
  const vm::RmodExportedCallable* declared = nullptr;
  for (const auto& symbol : image.rmodExportedCallables)
    if (!symbol.bodyIsTemplate && symbol.bodyIndex == entry.funcIndex) {
      declared = &symbol;
      break;
    }
  if (!declared)
    return {};
  const auto& path = declared->identity.namespacePath;
  const vm::RmodExportedCallable* file = nullptr;
  const vm::RmodExportedCallable* providing = nullptr;
  for (const auto& symbol : image.rmodExportedCallables) {
    if (symbol.bodyIsTemplate || symbol.identity.ownerKind != vm::RmodFunctionOwnerKind::Namespace ||
        textAt(symbol.identity.nameSid) != kFileRunName || symbol.bodyIndex == entry.funcIndex ||
        symbol.bodyIndex >= image.functions.size() || image.functions[symbol.bodyIndex].argCount != 0)
      continue;
    const auto& own = symbol.identity.namespacePath;
    if (own.size() == 1 && textAt(own.front()) == kModuleNamespace)
      providing = &symbol;
    // A namespace in the file is below the file's own.
    else if (own.size() <= path.size() && (!file || own.size() > file->identity.namespacePath.size()) &&
             std::equal(own.begin(), own.end(), path.begin(),
                        [&](uint32_t left, uint32_t right) { return textAt(left) == textAt(right); }))
      file = &symbol;
  }
  std::vector<vm::FuncRef> runs;
  for (const auto* symbol : {providing, file})
    if (symbol)
      runs.push_back({entry.moduleIndex, static_cast<uint16_t>(symbol->bodyIndex)});
  return runs;
}

bool findEntryFunction(const ModuleGraph& graph,
                       const std::optional<std::string>& requestedName,
                       vm::FuncRef& entry,
                       std::string& error, vm::LoadDetails* details) {
  const std::string_view wanted = requestedName ? std::string_view(*requestedName) : std::string_view("main");
  const auto refuse = [&](std::string_view code, std::string actual, std::string message) {
    return vm::codedLoadError(&error, details, code, std::move(message),
        {{"entry", std::string(wanted)}, {"expected", "one function with no VM register arguments"},
         {"actual", std::move(actual)}});
  };
  if (graph.entryModuleIndex >= graph.loadResult.images.size()) {
    return refuse("entry-unusable", "invalid module index", "entry module index is invalid");
  }

  const auto& image = graph.loadResult.images[graph.entryModuleIndex];
  std::optional<uint32_t> functionIndex;
  std::string names;  // The exports the name fits, for a refusal

  // Each pass is tried only when the one before it matches nothing. Two exports that fit one pass
  // are refused by name: the caller states which.
  const auto select = [&](auto&& fits) {
    if (functionIndex)
      return true;
    bool ambiguous = false;
    for (const auto& symbol : image.rmodExportedCallables) {
      if (symbol.bodyIsTemplate)
        continue;
      const auto name = qualifiedExportName(image, symbol);
      if (!fits(symbol, name))
        continue;
      ambiguous |= functionIndex && *functionIndex != symbol.bodyIndex;
      functionIndex = symbol.bodyIndex;
      names += (names.empty() ? "'" : ", '") + name + "'";
    }
    return !ambiguous;
  };
  bool selected = select([&](const auto& symbol, const std::string& name) {
    return name == wanted || (!requestedName && !image.sourceOrigin(symbol.identity) && name.ends_with(".main"));
  });
  if (requestedName) {
    // spec: CONTRACT-HOST-004(9). A TypeScript program publishes `entry:x` for its export x, which
    // runs the program's top-level code and then x.
    selected = selected && select([&](const auto&, const std::string& name) {
      return name == kProgramEntryPrefix + *requestedName;
    });
    // A host can keep using the original file-qualified export. If two
    // libraries publish it, the full library/file.export name is required.
    selected = selected && select([&](const auto& symbol, const std::string&) {
      return symbol.identity.ownerKind == vm::RmodFunctionOwnerKind::Namespace &&
             image.sourceOrigin(symbol.identity) && image.scopedName(symbol.identity, '.') == wanted;
    });
    // A function of any file or namespace, by its own name alone.
    selected = selected && select([&](const auto& symbol, const std::string&) {
      return symbol.identity.ownerKind == vm::RmodFunctionOwnerKind::Namespace &&
             symbol.identity.nameSid < image.stringPool.size() && image.stringPool[symbol.identity.nameSid] == wanted;
    });
  }
  if (!selected)
    return refuse("entry-unusable", "ambiguous", "entry function '" + std::string(wanted) + "' is ambiguous: " + names);

  if (!functionIndex && !requestedName) {
    for (std::size_t index = 0; index < image.functions.size(); ++index) {
      if (image.functions[index].originModuleSid || image.functions[index].name != wanted)
        continue;
      if (functionIndex) {
        return refuse("entry-unusable", "ambiguous", "multiple main functions in entry module");
      }
      functionIndex = static_cast<uint32_t>(index);
    }
  }

  if (!functionIndex) {
    return refuse("entry-missing", "missing", requestedName ? "exported entry function not found: " + *requestedName
                                                           : "entry function not found: main");
  }
  if (!validFunctionIndex(*functionIndex) || *functionIndex >= image.functions.size()) {
    return refuse("entry-unusable", "invalid function index", "entry function index is invalid");
  }
  if (image.functions[*functionIndex].argCount != 0) {
    return refuse("entry-unusable", std::to_string(image.functions[*functionIndex].argCount),
        "entry function must not take VM register arguments");
  }

  entry = vm::FuncRef{graph.entryModuleIndex,
                      static_cast<uint16_t>(*functionIndex)};
  return true;
}

bool entryReturnsReference(const vm::ModuleImage& image, uint32_t functionIndex) {
  if (functionIndex >= image.rmodFunctions.size())
    return false;
  const auto& function = image.rmodFunctions[functionIndex];
  const auto typeIndex = function.signature.returnType.typeIndex;
  if (typeIndex >= image.rmodTypes.size())
    return false;
  const auto& type = image.rmodTypes[typeIndex];
  switch (type.kind) {
    case vm::RmodTypeKind::BuiltIn:
      return type.builtInKind == vm::RmodBuiltInType::String || type.builtInKind == vm::RmodBuiltInType::Object ||
             type.builtInKind == vm::RmodBuiltInType::BigInt;
    case vm::RmodTypeKind::Nominal:
      // A class or an enumeration: the registers that hold one say which.
      return std::ranges::any_of(function.frame.registers, [&](const auto& slot) {
        return slot.semanticType.typeIndex == typeIndex && slot.kind == vm::RmodCompilerValueKind::Reference;
      });
    default:
      return true;
  }
}

} // namespace caldril::tools
