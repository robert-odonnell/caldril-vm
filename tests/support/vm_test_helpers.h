#pragma once
#include <string>
#include <algorithm>
#include <utility>
#include <vector>
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_config.h"
#include "support/bytecode_builder.h"

namespace caldril::vm::test {

inline VmFunction buildFunction(std::string name,
                                uint16_t regs,
                                uint16_t locals,
                                BytecodeBuilder& builder,
                                uint16_t argCount = 0) {
  builder.patchLabels();
  VmFunction fn;
  fn.name = std::move(name);
  fn.regCount = regs;
  fn.localCount = locals;
  fn.argCount = argCount;
  fn.code = builder.takeCode();
  fn.labelOffsets = builder.labelOffsets();
  return fn;
}

inline ModuleImage buildModule(std::vector<VmFunction> functions, uint32_t entry) {
  (void)entry;
  ModuleImage module;
  module.functions = std::move(functions);
  module.stringPool.emplace_back("test");
  module.moduleNameSid = 0;
  return module;
}

// A configuration whose root isolate holds every world-service grant, for
// tests that exercise console, file, clock, or argument intrinsics.
inline VmConfig grantedConfig() {
  VmConfig config;
  config.rootGrants = allServiceGrants();
  return config;
}

// Every allocation collects under this configuration, so a test names the
// point of a collection by allocating there, into a register it doesn't read.
inline VmConfig collectAtEveryAllocation() {
  VmConfig config;
  config.gcAllocThreshold = 1;
  return config;
}

} // namespace caldril::vm::test

namespace caldril::vm::test {
// In-memory linker fixtures have no serialized file. Give each fixture a
// deterministic content token and pin its providers; wire tests use real bytes.
inline void pinLinkerFixtures(std::vector<ModuleImage>& images) {
  for (auto& image : images) {
    if (image.moduleNameSid >= image.stringPool.size()) continue;
    image.contentDigest = moduleSha256(image.stringPool[image.moduleNameSid]);
    image.hasContentDigest = true;
  }
  for (auto& image : images) {
    std::vector<std::string> names;
    for (const auto& ref : image.rmodModuleReferences)
      if (ref.identitySid < image.stringPool.size())
        names.push_back(image.stringPool[ref.identitySid]);
    for (const auto& import : image.rmodImports) {
      if (import.kind == RmodImportKind::Native) continue;
      uint32_t sid = import.target.ownerModuleSid;
      if (import.target.ownerKind != RmodFunctionOwnerKind::Namespace) {
        if (import.target.ownerTypeIndex >= image.rmodTypes.size()) continue;
        sid = image.rmodTypes[import.target.ownerTypeIndex].moduleIdentitySid;
      }
      if (sid < image.stringPool.size()) names.push_back(image.stringPool[sid]);
    }
    for (const auto& name : names) {
      if (image.moduleNameSid < image.stringPool.size() && name == image.stringPool[image.moduleNameSid]) continue;
      const auto provider = std::find_if(images.begin(), images.end(), [&](const auto& candidate) {
        return candidate.moduleNameSid < candidate.stringPool.size() && candidate.stringPool[candidate.moduleNameSid] == name;
      });
      uint32_t ordinal = 0;
      auto ref = std::find_if(image.rmodModuleReferences.begin(), image.rmodModuleReferences.end(), [&](const auto& candidate) {
        return candidate.identitySid < image.stringPool.size() && image.stringPool[candidate.identitySid] == name;
      });
      if (ref == image.rmodModuleReferences.end()) {
        auto sid = std::find(image.stringPool.begin(), image.stringPool.end(), name);
        if (sid == image.stringPool.end()) continue;
        ordinal = static_cast<uint32_t>(image.rmodModuleReferences.size());
        image.rmodModuleReferences.push_back({ordinal, static_cast<uint32_t>(sid - image.stringPool.begin())});
      } else ordinal = ref->ordinal;
      // Missing providers remain for the original linker rejection to diagnose.
      image.dependencyDigests[ordinal] = provider == images.end() ? moduleSha256(name) : provider->contentDigest;
    }
  }
}
inline bool loadPinnedFixtures(std::vector<ModuleImage>& images, LoadedProgram& program,
                               std::string* error, const InstantiationLimits& limits = {}) {
  pinLinkerFixtures(images);
  return loadProgram(images, program, error, limits);
}
}
