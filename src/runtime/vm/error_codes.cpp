// Module-scoped error codes and the exception payload.

#include "runtime/vm/error_codes.h"

#include <algorithm>
#include <limits>
#include <string_view>
#include <unordered_map>

#include "common/base/trap_code.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/memory/memory_manager.h"
#include "runtime/vm/vm_traps.h"

namespace caldril::vm {

namespace {

bool fail(std::string* error, std::string message) {
  if (error)
    *error = std::move(message);
  return false;
}

std::string_view text(const ModuleImage& image, uint32_t sid) {
  return sid < image.stringPool.size() ? std::string_view(image.stringPool[sid]) : std::string_view();
}

void appendAtom(std::string& key, std::string_view atom) {
  key += std::to_string(atom.size());
  key.push_back(':');
  key += atom;
}

// The identity key (VM-LOAD-017(2)): the length-delimited atoms of the module
// identity, the namespace path and the name, as for nominal types.
std::string identityKey(const ModuleImage& image, const RmodSymbolIdentity& identity) {
  std::string key;
  appendAtom(key, text(image, identity.ownerModuleSid));
  key += std::to_string(identity.namespacePath.size());
  key.push_back(';');
  for (const auto sid : identity.namespacePath)
    appendAtom(key, text(image, sid));
  appendAtom(key, text(image, identity.nameSid));
  return key;
}

// The display name: the module identity, the namespace path and the name,
// joined by '.' (VM-TRAP-014(3)).
std::string displayName(const ModuleImage& image, const RmodSymbolIdentity& identity) {
  // spec: RMOD-ORIGINS-001
  // The file scope locates a linked error's declaring library. Its public
  // error name is the library followed by the declared namespace and name.
  if (const auto* library = image.sourceOrigin(identity)) {
    auto name = image.stringPool[library->nameSid];
    for (size_t i = 1; i < identity.namespacePath.size(); ++i)
      name.append(".").append(text(image, identity.namespacePath[i]));
    name.append(".").append(text(image, identity.nameSid));
    return name;
  }
  return image.sourceModule(identity) + "." + image.scopedName(identity, '.');
}

bool validIdentity(const ModuleImage& image, const RmodSymbolIdentity& identity) {
  if (identity.ownerKind != RmodFunctionOwnerKind::Namespace ||
      identity.declarationKind != RmodSymbolDeclarationKind::ErrorCode ||
      identity.declaredGenericArity != 0 || text(image, identity.ownerModuleSid).empty() ||
      text(image, identity.nameSid).empty())
    return false;
  return std::all_of(identity.namespacePath.begin(), identity.namespacePath.end(),
                     [&](uint32_t sid) { return !text(image, sid).empty(); });
}

// The payload type's runtime id in module `moduleIndex`: a class, or 0 when
// the use does not name one.
uint32_t payloadClass(const LoadedProgram& out, std::size_t moduleIndex, const RmodClosedTypeUse& use) {
  const auto& mapping = out.modules[moduleIndex].rmodTypeRuntimeIds;
  if (use.typeIndex >= mapping.size() || use.nullability == RmodNullability::Nullable)
    return 0;
  const auto id = mapping[use.typeIndex];
  return runtimeTypeKind(out, id) == RuntimeTypeKind::Class ? id : 0;
}

struct Definition {
  std::string key;
  std::size_t moduleIndex = 0;
  std::size_t entryIndex = 0;
};

} // namespace

bool linkErrorCodes(std::vector<ModuleImage>& images, LoadedProgram& out, std::string* error) {
  out.errorCodes.clear();
  std::vector<Definition> definitions;
  for (std::size_t m = 0; m < images.size(); ++m) {
    const auto& image = images[m];
    if (image.rmodErrorCodes.size() > kMaxErrorCodeEntries)
      return fail(error, "vm.load: ERROR_CODES has too many entries");
    for (std::size_t e = 0; e < image.rmodErrorCodes.size(); ++e) {
      const auto& entry = image.rmodErrorCodes[e];
      if (entry.kind != RmodErrorCodeEntryKind::Definition)
        continue;
      if (!validIdentity(image, entry.identity) ||
          text(image, entry.identity.ownerModuleSid) != text(image, image.moduleNameSid))
        return fail(error, "vm.load: an error code definition is not owned by its module");
      definitions.push_back({identityKey(image, entry.identity), m, e});
    }
  }
  // spec: VM-LOAD-017(2) — canonical order, independent of load order.
  std::sort(definitions.begin(), definitions.end(),
            [](const Definition& left, const Definition& right) { return left.key < right.key; });
  if (definitions.size() > std::numeric_limits<uint32_t>::max() - kFirstProgramRuntimeCode)
    return fail(error, "vm.load: too many error codes");

  std::unordered_map<std::string, std::size_t> byKey;
  for (std::size_t m = 0; m < images.size(); ++m)
    out.modules[m].codeRuntimeIds.assign(images[m].rmodErrorCodes.size(), 0);
  for (std::size_t rank = 0; rank < definitions.size(); ++rank) {
    const auto& definition = definitions[rank];
    // spec: VM-LOAD-004(4) — one module cannot declare an error code twice.
    if (!byKey.emplace(definition.key, rank).second)
      return fail(error, "vm.load: duplicate error code " +
                             displayName(images[definition.moduleIndex],
                                         images[definition.moduleIndex].rmodErrorCodes[definition.entryIndex].identity));
    const auto& image = images[definition.moduleIndex];
    const auto& entry = image.rmodErrorCodes[definition.entryIndex];
    RuntimeErrorCode code{};
    code.displayName = displayName(image, entry.identity);
    code.moduleIndex = static_cast<uint16_t>(definition.moduleIndex);
    if (entry.payloadType) {
      code.payloadTypeId = payloadClass(out, definition.moduleIndex, *entry.payloadType);
      if (code.payloadTypeId == 0)
        return fail(error, "vm.load: error code " + code.displayName + " has a payload type that is not a class");
    }
    out.errorCodes.push_back(std::move(code));
    out.modules[definition.moduleIndex].codeRuntimeIds[definition.entryIndex] =
        kFirstProgramRuntimeCode + static_cast<uint32_t>(rank);
  }

  // spec: VM-LOAD-017(3) — imports resolve by identity against exports.
  for (std::size_t m = 0; m < images.size(); ++m) {
    const auto& image = images[m];
    for (std::size_t e = 0; e < image.rmodErrorCodes.size(); ++e) {
      const auto& entry = image.rmodErrorCodes[e];
      if (entry.kind != RmodErrorCodeEntryKind::Import)
        continue;
      if (entry.importOrdinal >= image.rmodImports.size() ||
          image.rmodImports[entry.importOrdinal].kind != RmodImportKind::ErrorCode)
        return fail(error, "vm.load: ERROR_CODES import names no ErrorCode import");
      const auto& import = image.rmodImports[entry.importOrdinal];
      if (!validIdentity(image, import.target))
        return fail(error, "vm.load: an ErrorCode import's identity is invalid");
      const auto name = displayName(image, import.target);
      const auto found = byKey.find(identityKey(image, import.target));
      if (found == byKey.end())
        return fail(error, "vm.load: ErrorCodeImportNotFound: " + name);
      const auto& definition = definitions[found->second];
      const auto& defined = images[definition.moduleIndex].rmodErrorCodes[definition.entryIndex];
      if (!defined.exported)
        return fail(error, "vm.load: ErrorCodeNotExported: " + name);
      const auto expected = import.expectedPayloadType
          ? payloadClass(out, m, *import.expectedPayloadType)
          : 0u;
      if (import.expectedPayloadType.has_value() != defined.payloadType.has_value() ||
          expected != out.errorCodes[found->second].payloadTypeId)
        return fail(error, "vm.load: ErrorCodePayloadMismatch: " + name);
      out.modules[m].codeRuntimeIds[e] = kFirstProgramRuntimeCode + static_cast<uint32_t>(found->second);
    }
  }

  // spec: VM-LOAD-017(4) — each catch code is resolved once.
  for (std::size_t m = 0; m < images.size(); ++m) {
    for (auto& function : images[m].functions) {
      for (auto& handler : function.handlers) {
        handler.catchRuntimeCode = 0;
        if (handler.kind != VmFunction::HandlerKind::Catch)
          continue;
        handler.catchRuntimeCode = resolveCodeOperand(out, static_cast<uint16_t>(m), handler.catchCode);
        if (handler.catchRuntimeCode == 0)
          return fail(error, "vm.load: a catch handler names no error code");
      }
    }
  }
  return true;
}

uint32_t resolveCodeOperand(const LoadedProgram& program, uint16_t moduleIndex, uint16_t operand) {
  if (operand >= kFirstProgramCodeOperand) {
    if (moduleIndex >= program.modules.size())
      return 0;
    const auto& ids = program.modules[moduleIndex].codeRuntimeIds;
    const auto index = static_cast<std::size_t>(operand - kFirstProgramCodeOperand);
    return index < ids.size() ? ids[index] : 0;
  }
  return operand != 0 && operand <= static_cast<uint16_t>(kLastTrapCode) ? operand : 0;
}

std::string runtimeCodeName(const LoadedProgram& program, uint32_t code) {
  if (!isProgramRuntimeCode(code))
    return trapCodeName(static_cast<TrapCode>(code));
  const auto index = code - kFirstProgramRuntimeCode;
  return index < program.errorCodes.size() ? program.errorCodes[index].displayName
                                           : std::string(trapCodeName(TrapCode::ProgramCode));
}

bool payloadMeetsContract(const LoadedProgram& program, const IMemoryManager& memory,
                          uint32_t code, VmCell payload, std::string& reason) {
  uint32_t expected = 0;
  if (isProgramRuntimeCode(code)) {
    const auto index = code - kFirstProgramRuntimeCode;
    if (index >= program.errorCodes.size()) {
      reason = "THROW names an unknown error code";
      return false;
    }
    expected = program.errorCodes[index].payloadTypeId;
  }
  const auto handle = cellI32(payload);
  if (expected == 0) {
    if (isAbsentHandle(handle))
      return true;
    reason = "THROW of " + runtimeCodeName(program, code) + " carries a payload, but the code has no payload type";
    return false;
  }
  const auto* target = runtimeTypeDescriptor(program, expected);
  const auto targetName = target != nullptr && !target->displayName.empty() ? target->displayName : "t#" + std::to_string(expected);
  if (isAbsentHandle(handle)) {
    reason = "THROW of " + runtimeCodeName(program, code) + " needs a payload of type '" + targetName + "'";
    return false;
  }
  HandleError error{};
  uint32_t index = 0;
  IMemoryManager::ObjectView object{};
  if (!parseObjectHandle(handle, index, error) || !memory.tryGetObject(index, object)) {
    reason = "THROW of " + runtimeCodeName(program, code) + " carries a payload that is not an object";
    return false;
  }
  // An interface value names its object (VM-LOAD-016): test that object.
  if (object.typeId == kIfaceBoxTypeId && object.fields != nullptr &&
      object.fields->size() > program.ifaceBoxLayout.payloadSlot(IfaceBoxLayout::TargetObjSlot)) {
    const auto inner = (*object.fields)[program.ifaceBoxLayout.payloadSlot(IfaceBoxLayout::TargetObjSlot)];
    if (!parseObjectHandle(inner, index, error) || !memory.tryGetObject(index, object)) {
      reason = "THROW of " + runtimeCodeName(program, code) + " carries an invalid interface payload";
      return false;
    }
  }
  auto typeId = object.typeId;
  for (std::size_t depth = 0; depth <= program.classVtables.size(); ++depth) {
    if (typeId == expected)
      return true;
    if (typeId >= program.classVtables.size())
      break;
    const auto base = program.classVtables[typeId].baseTypeId;
    if (base == 0 || base == typeId)
      break;
    typeId = base;
  }
  reason = "THROW of " + runtimeCodeName(program, code) + " carries a payload that is not a '" + targetName + "'";
  return false;
}

std::string codeOperandText(const ModuleImage& image, uint16_t operand) {
  if (operand < kFirstProgramCodeOperand) {
    if (operand == 0 || operand > static_cast<uint16_t>(kLastTrapCode))
      return "#" + std::to_string(operand);
    return trapCodeName(static_cast<TrapCode>(operand));
  }
  const auto index = static_cast<std::size_t>(operand - kFirstProgramCodeOperand);
  if (index >= image.rmodErrorCodes.size())
    return "error#" + std::to_string(index);
  const auto& entry = image.rmodErrorCodes[index];
  if (entry.kind == RmodErrorCodeEntryKind::Definition)
    return displayName(image, entry.identity);
  if (entry.importOrdinal < image.rmodImports.size())
    return displayName(image, image.rmodImports[entry.importOrdinal].target);
  return "error#" + std::to_string(index);
}

} // namespace caldril::vm
