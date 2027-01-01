// VM Module Loader Implementation
//
// Implements high-level module loading with deserialization, linking, and verification

#include "runtime/vm/module_loader.h"
#ifdef RILL_VM_RECORD_LIMIT
#include "runtime/vm/interpreter_records.h"
#endif
#include "runtime/vm/module_format.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/verifier.h"

#include <sstream>

namespace caldril::vm {

bool loadModuleFromBytes(const std::vector<uint8_t>& data, ModuleImage& out, std::string* error) {
  return readModuleFile(data, out, error) && verifyLocalModuleMetadata(out, error);
}

// spec: VM-LOAD-001(1), VM-LOAD-001(2)
bool loadModules(const std::vector<std::vector<uint8_t>>& moduleFiles, ModuleLoadResult& result,
                 const std::vector<std::string>& origins) {
  result = ModuleLoadResult{};
  
  if (moduleFiles.empty()) {
    result.error = "No module files provided";
    return false;
  }
  
  // Step 1: Deserialize all modules
  std::vector<ModuleImage> images;
  images.reserve(moduleFiles.size());
  
  for (size_t i = 0; i < moduleFiles.size(); ++i) {
    ModuleImage image;
    std::string deserError;
    if (!readModuleFile(moduleFiles[i], image, &deserError, &result.details)) {
      if (result.details.stage.empty())
        result.details.stage = "decode";
      if (image.moduleNameSid < image.stringPool.size())
        result.details.module = image.stringPool[image.moduleNameSid];
      if (!origins.empty())
        result.details.origin = origins[i];
      std::ostringstream oss;
      oss << "Failed to deserialize module " << i << ": " << deserError;
      result.error = oss.str() + (origins.empty() ? "" : moduleOriginSuffix(origins[i]));
      return false;
    }
    if (!origins.empty())
      image.origin = origins[i];
    images.push_back(std::move(image));
  }
  
  return linkAndVerifyModules(std::move(images), result);
}

std::string moduleFileContext(std::span<const ModuleImage> images) {
  std::string context;
  for (const auto& image : images)
    context += moduleOriginSuffix(image.origin);
  return context;
}

// VM-GC-005(1), VM-GC-005(2), VM-GC-010(2). A run is a sparse index
// for isolated roots and a linear scan for adjacent roots. Keep ranges
// into the verified offset table so shared layouts are never expanded.
void VmFunction::prepareRootScan() {
  rootScan.clear();
  if (regTypes.size() != regCount || localTypes.size() != localCount ||
      (!regRoles.empty() && regRoles.size() != regCount) ||
      (!localRoles.empty() && localRoles.size() != localCount))
    return;
  using Action = RootRun::Action;
  const auto append = [&](Action action, bool local, uint16_t index) {
    if (!rootScan.empty()) {
      auto& last = rootScan.back();
      if (last.action == action && last.local == local && last.first + last.count == index) {
        ++last.count;
        return;
      }
    }
    rootScan.push_back({action, local, index, 1});
  };
  const auto roles = [&](const auto& cells, bool local) {
    for (uint16_t i = 0; i < cells.size(); ++i)
      append(cells[i] == RmodValueSlotRole::Ordinary ? Action::Skip : Action::Opaque, local, i);
  };
  roles(regRoles, false);
  roles(localRoles, true);
  const auto typed = [&](const auto& types, bool local) {
    for (uint16_t i = 0; i < types.size(); ++i)
      append(isRefValueType(types[i]) ? Action::Reference : Action::Skip, local, i);
  };
  typed(regTypes, false);
  typed(localTypes, true);
}

// spec: VM-LOAD-001(1), VM-LOAD-001(2), VM-LOAD-001(3)
bool linkAndVerifyModules(std::vector<ModuleImage> images, ModuleLoadResult& result) {
  result = ModuleLoadResult{};
  if (images.empty()) {
    result.error = "No module files provided";
    return false;
  }

  // Step 2: Link modules (resolve imports/exports)
  std::string linkError;
  bool hasFileContext = false;
  if (!loadProgram(images, result.program, &linkError, InstantiationLimits{}, &hasFileContext, &result.details)) {
    result.details.stage = "link";
    if (result.details.module.empty() && images.size() == 1) {
      const auto& image = images.front();
      if (image.moduleNameSid < image.stringPool.size())
        result.details.module = image.stringPool[image.moduleNameSid];
      result.details.origin = image.origin;
    }
    std::ostringstream oss;
    oss << "Module linking failed: " << linkError;
    result.error = oss.str();
    if (!hasFileContext)
      result.error += moduleFileContext(images);
    return false;
  }
  
  // Keep the linked image pointers valid even on verification failure.
  // This local is the only mutable owner, gone before publication.
  auto linked = std::make_shared<std::vector<ModuleImage>>(std::move(images));
  result.program.ownedImages = linked;
  result.images = *linked;
  for (size_t i = 0; i < linked->size(); ++i) {
    auto& image = (*linked)[i];

    // Verify each function in the module
    for (size_t funcIdx = 0; funcIdx < image.functions.size(); ++funcIdx) {
      auto& func = image.functions[funcIdx];
      std::string verifyError;
      
      if (!verifyFunction(image, func, &verifyError, &result.details)) {
        result.details.stage = "verify";
        result.details.module = image.stringPool[image.moduleNameSid];
        result.details.origin = image.origin;
        std::ostringstream oss;
        oss << "Verification failed for module " << i 
            << ", function " << funcIdx;
        if (!func.name.empty()) {
          oss << " (" << func.name << ")";
        }
        oss << ": " << verifyError;
        result.error = oss.str() + moduleOriginSuffix(image.origin);
        return false;
      }
      func.prepareRootScan();
    }
    
  }
  
#ifdef RILL_VM_RECORD_LIMIT
  prepareInterpreterRecords(result.program);
#endif
  // Step 5: Success!
  result.success = true;
  return true;
}

// spec: VM-MACH-001(2)
bool loadSingleModule(const std::vector<uint8_t>& moduleFile, ModuleLoadResult& result) {
  std::vector<std::vector<uint8_t>> modules;
  modules.push_back(moduleFile);
  return loadModules(modules, result);
}

} // namespace caldril::vm
