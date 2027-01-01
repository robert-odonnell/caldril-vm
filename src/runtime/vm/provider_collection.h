#pragma once

#include <algorithm>
#include <limits>
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/memory/handles.h"

namespace caldril::vm {

inline bool isProvisionToken(const LoadedProgram& program, uint32_t token) {
  return token < program.tokens.size() && program.tokens[token].kind == RmodTokenKind::Provision;
}

inline const ModuleImage& provisionDefinition(const LoadedProgram& program, uint32_t token, uint32_t pc) {
  if (!isProvisionToken(program, token) || token >= program.tokenDefModules.size())
    throw TrapException(pc, TrapCode::InvalidIntrinsic, "invalid provision declaration");
  const auto module = program.tokenDefModules[token];
  if (module >= program.modules.size() || !program.modules[module].image)
    throw TrapException(pc, TrapCode::InvalidIntrinsic, "invalid provision module");
  return *program.modules[module].image;
}

inline const RmodTokenDefinition& provisionDeclaration(const ModuleImage& image, uint32_t token, uint32_t pc) {
  // The loader appends a module's declarations contiguously.
  if (image.tokens.empty() || token < image.tokens.front().globalIndex)
    throw TrapException(pc, TrapCode::InvalidIntrinsic, "missing provision declaration");
  const auto local = token - image.tokens.front().globalIndex;
  if (local >= image.tokens.size() || local >= image.rmodTokens.size() ||
      image.tokens[local].globalIndex != token || image.rmodTokens[local].kind != RmodTokenKind::Provision)
    throw TrapException(pc, TrapCode::InvalidIntrinsic, "missing provision declaration");
  return image.rmodTokens[local];
}

inline int32_t allocateProviderCollection(IMemoryManager& memory, const LoadedProgram& program,
                                          uint32_t token, uint32_t pc = 0) {
  const auto& image = provisionDefinition(program, token, pc);
  const auto& declaration = provisionDeclaration(image, token, pc);
  const auto& module = image.sourceModule(declaration.identity);
  const auto name = image.scopedName(declaration.identity);
  const auto group = program.providers.find(token);
  uint64_t byteCount = module.size() + name.size();
  uint64_t fieldCount = 2;
  if (group != program.providers.end()) {
    fieldCount += uint64_t{3} * group->second.size();
    for (const auto& provider : group->second) {
      metering::visitGraphNode();
      const auto& owner = *program.modules[provider.module].image;
      byteCount += owner.stringPool[provider.moduleNameSid].size() + 64 + provider.typeName.size();
    }
  }

  if (byteCount > std::numeric_limits<int32_t>::max() ||
      fieldCount > std::numeric_limits<int32_t>::max() / 4)
    throw TrapException(pc, TrapCode::InvalidArray, "provider collection is too large");
  // Charge the same staging size on both host word widths.
  const auto staging = memory.reserveMemory(byteCount + fieldCount * 8);
  std::string bytes;
  bytes.reserve(byteCount);
  std::vector<std::size_t> lengths;
  lengths.reserve(fieldCount);
  const auto append = [&](std::string_view text) {
    metering::copyBytes(text.size());
    bytes.append(text);
    lengths.push_back(text.size());
  };
  append(module);
  append(name);
  if (group != program.providers.end()) {
    for (const auto& provider : group->second) {
      metering::visitGraphNode();
      const auto& owner = *program.modules[provider.module].image;
      append(owner.stringPool[provider.moduleNameSid]);
      const auto digest = providerDigestText(provider.digest);
      append(std::string_view(digest.data(), digest.size()));
      append(provider.typeName);
    }
  }
  const auto handle = memory.allocStringArray(program.stringTypeId, bytes, lengths);
  uint32_t index = 0;
  HandleError error{};
  if (!parseArrayHandle(handle, index, error) || !memory.sealProviderArray(index, token))
    throw TrapException(pc, TrapCode::InvalidArray, "could not seal provider collection");
  return handle;
}

inline uint32_t requireProviderCollection(IMemoryManager& memory, const LoadedProgram& program,
                                          int32_t handle, uint32_t pc) {
  IMemoryManager::ArrayView array{};
  HandleError error{};
  if (!getArrayView(&memory, handle, array, error))
    throw TrapException(pc, error.code, error.reason);
  if (!array.provisionToken || !isProvisionToken(program, *array.provisionToken) ||
      !array.elemIsRef || array.elemTypeId != program.stringTypeId)
    throw TrapException(pc, TrapCode::InvalidArray, "expected a VM-issued provider collection");
  return *array.provisionToken;
}

} // namespace caldril::vm
