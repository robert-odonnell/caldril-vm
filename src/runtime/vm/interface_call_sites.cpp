// Interface call sites (VM-LOAD-015). See the header.

#include "runtime/vm/interface_call_sites.h"

#include <algorithm>
#include <map>
#include <set>

#include "runtime/vm/vm_decode.h"
#include "runtime/vm/vm_opcodes.h"

namespace caldril::vm {

namespace {

bool setError(std::string* outError, std::string message) {
  if (outError)
    *outError = std::move(message);
  return false;
}

template<class Member>
bool signatureMatches(const VmFunction::InterfaceCallCheck& check, const Member& member) {
  const auto count = check.parameterTypeIds.size();
  if (member.parameterTypeIds != check.parameterTypeIds ||
      member.parameterNullabilities.size() != count || member.parameterPassings.size() != count ||
      member.parameterMutabilities.size() != count || member.returnTypeId != check.returnTypeId ||
      static_cast<uint8_t>(member.returnNullability) != check.returnNullability)
    return false;
  for (std::size_t i = 0; i < count; ++i) {
    if (static_cast<uint8_t>(member.parameterNullabilities[i]) != check.parameterNullabilities[i] ||
        static_cast<uint8_t>(member.parameterPassings[i]) != check.parameterPassings[i] ||
        static_cast<uint8_t>(member.parameterMutabilities[i]) != check.parameterMutabilities[i])
      return false;
  }
  return true;
}

}  // namespace

// spec: VM-LOAD-015(1)
bool indirectCallEvidenceIsValid(
    const std::vector<uint8_t>& code,
    const std::vector<RmodIndirectCallEvidence>& evidence) {
  std::map<uint32_t, const RmodIndirectCallEvidence*> byPc;
  for (const auto& record : evidence) {
    if (!byPc.emplace(record.instructionOffset, &record).second)
      return false;  // two records for one instruction
  }
  std::size_t matched = 0;
  uint32_t pc = 0;
  while (pc < code.size()) {
    const auto start = pc;
    DecodedInst instruction{};
    DecodeError error{DecodeError::None};
    if (!decodeInst(code, pc, instruction, error))
      return true;  // the verifier refuses code that does not decode
    // spec: VM-LOAD-015(1) — every closure call names its site signature
    // (made mandatory by the owner, 14 item 64): one Closure
    // record, slot 0, whose signature takes the call's arguments after the
    // closure.
    if (instruction.op == Op::CALL_ADAPTED || instruction.op == Op::CALL_CLOSURE_WINDOW) {
      const auto found = byPc.find(start);
      if (found == byPc.end())
        return false;  // a closure call without its site signature
      if (found->second->kind != RmodIndirectCallDispatchKind::Closure ||
          found->second->slot != 0 ||
          found->second->signature.parameters.size() >= UINT16_MAX) {
        return false;
      }
      ++matched;
      continue;
    }
    if (instruction.op != Op::CALL_VIRT_WINDOW && instruction.op != Op::CALL_IFACE_WINDOW)
      continue;
    const auto found = byPc.find(start);
    if (found == byPc.end())
      return false;  // an indirect call without evidence
    const auto expected = instruction.op == Op::CALL_VIRT_WINDOW
        ? RmodIndirectCallDispatchKind::Virtual
        : RmodIndirectCallDispatchKind::Interface;
    if (found->second->kind != expected ||
        found->second->slot != instruction.uimm ||
        found->second->signature.parameters.size() >= UINT16_MAX) {
      return false;
    }
    ++matched;
  }
  // Every record must name an indirect call: none is stray.
  return matched == byPc.size();
}

bool validateModuleIndirectCallEvidence(const ModuleImage& image,
                                        std::string* outError) {
  const auto closed = std::min(image.rmodFunctions.size(), image.functions.size());
  for (std::size_t index = 0; index < closed; ++index) {
    if (!indirectCallEvidenceIsValid(image.functions[index].code,
                                     image.rmodFunctions[index].body.indirectCalls))
      return setError(outError, "vm.load: indirect-call evidence is invalid");
  }
  for (const auto& templ : image.rmodTemplates) {
    if (!indirectCallEvidenceIsValid(templ.body.code, templ.body.indirectCalls))
      return setError(outError, "vm.load: indirect-call evidence is invalid");
  }
  return true;
}

// spec: VM-LOAD-015(2)
bool resolveReceiverSites(
    const std::vector<uint8_t>& code,
    const std::vector<RmodIndirectCallEvidence>& evidence,
    const InterfaceSiteTypeResolver& resolveType,
    const InterfaceSiteNullabilityResolver& resolveNullability,
    std::vector<VmFunction::ReceiverSite>& sites,
    std::vector<VmFunction::InterfaceCallCheck>& checks) {
  sites.clear();
  checks.clear();
  for (const auto& record : evidence) {
    if (record.kind == RmodIndirectCallDispatchKind::Closure)
      continue;
    // The structural check has matched the record to its opcode.
    uint32_t pc = record.instructionOffset;
    DecodedInst instruction{};
    DecodeError error{DecodeError::None};
    if (pc >= code.size() || !decodeInst(code, pc, instruction, error))
      continue;  // the verifier refuses it
    if (record.kind == RmodIndirectCallDispatchKind::Virtual && instruction.op != Op::CALL_VIRT_WINDOW) {
      if (instruction.c == 0) {
        const auto receiver = resolveType(record.dispatchType);
        if (!receiver)
          return false;
        sites.push_back({record.instructionOffset, *receiver});
      }
      continue;
    }
    VmFunction::InterfaceCallCheck check;
    check.pc = record.instructionOffset;
    check.virtualWindow = instruction.op == Op::CALL_VIRT_WINDOW;
    check.genericVirtual = check.virtualWindow && instruction.c == 1;
    check.rawReceiver = !check.virtualWindow && instruction.c == 1;
    check.slot = record.slot;
    const auto interfaceType = resolveType(record.dispatchType);
    if (!interfaceType)
      return false;
    check.interfaceTypeId = *interfaceType;
    for (const auto& parameter : record.signature.parameters) {
      const auto type = resolveType(parameter.type);
      if (!type)
        return false;
      check.parameterTypeIds.push_back(*type);
      check.parameterNullabilities.push_back(
          static_cast<uint8_t>(resolveNullability(parameter.type)));
      check.parameterPassings.push_back(static_cast<uint8_t>(parameter.passing));
      check.parameterMutabilities.push_back(static_cast<uint8_t>(parameter.mutability));
    }
    const auto result = resolveType(record.signature.returnType);
    if (!result)
      return false;
    check.returnTypeId = *result;
    check.returnNullability =
        static_cast<uint8_t>(resolveNullability(record.signature.returnType));
    sites.push_back({check.pc, check.interfaceTypeId, static_cast<uint16_t>(record.signature.parameters.size() + 1)});
    checks.push_back(std::move(check));
  }
  auto byPc = [](const auto& left, const auto& right) { return left.pc < right.pc; };
  std::sort(sites.begin(), sites.end(), byPc);
  std::sort(checks.begin(), checks.end(), byPc);
  return true;
}

// spec: VM-LOAD-015(2), VM-LOAD-015(3)
bool checkInterfaceCallSites(std::vector<ModuleImage>& images,
                             const LoadedProgram& program,
                             std::string* outError) {
  // Native interfaces hold host objects, never class instances: a raw-receiver
  // call through one could only trap, so it is refused.
  std::set<uint32_t> nativeInterfaces;
  for (std::size_t moduleIndex = 0;
       moduleIndex < images.size() && moduleIndex < program.modules.size();
       ++moduleIndex) {
    const auto& image = images[moduleIndex];
    const auto& mapping = program.modules[moduleIndex].rmodTypeRuntimeIds;
    auto note = [&](uint32_t typeIndex) {
      if (typeIndex < mapping.size())
        nativeInterfaces.insert(mapping[typeIndex]);
    };
    for (const auto& import : image.rmodImports) {
      if (import.kind == RmodImportKind::Native &&
          import.native.interfaceType.kind == RmodTypeReferenceKind::Closed)
        note(import.native.interfaceType.closedType.typeIndex);
    }
    for (const auto& [typeIndex, bases] : image.rmodNativeInterfaceBases) {
      note(typeIndex);
      for (const auto base : bases)
        note(base);
    }
  }

  for (auto& image : images) {
    for (auto& function : image.functions) {
      for (const auto& check : function.interfaceCallChecks) {
        const auto id = check.interfaceTypeId;
        if (check.virtualWindow) {
          const RuntimeDispatchSignature* signature = nullptr;
          if (check.genericVirtual) {
            const auto& sites = function.genericVirtualCallSites;
            const auto site = std::lower_bound(sites.begin(), sites.end(), check.pc,
                [](const auto& candidate, uint32_t pc) { return candidate.pc < pc; });
            if (site != sites.end() && site->pc == check.pc && site->site < program.genericVirtualSites.size()) {
              const auto& target = program.genericVirtualSites[site->site];
              if (target.dispatchTypeId == id && target.slot == check.slot)
                signature = &target.signature;
            }
          } else if (id < program.classVtables.size()) {
            const auto& table = program.classVtables[id].vtableSignatures;
            if (check.slot < table.size() && table[check.slot].slot == check.slot)
              signature = &table[check.slot];
          }
          if (!signature || !signatureMatches(check, *signature))
            return setError(outError, "vm.load: virtual call window evidence does not match its method");
          continue;
        }
        if (check.rawReceiver) {
          const auto kind = runtimeTypeKind(program, id);
          if ((kind != RuntimeTypeKind::Interface && kind != RuntimeTypeKind::Reference) ||
              nativeInterfaces.contains(id)) {
            return setError(outError,
                            "vm.load: interface call site does not name an interface");
          }
        }
        // An interface without a fixed contract has no implementing class:
        // a call through it can only trap TypeMismatch.
        if (id >= program.runtimeInterfaces.size() || !program.runtimeInterfaces[id].isValid)
          continue;
        const auto& members = program.runtimeInterfaces[id].members;
        if (check.slot >= members.size() || members[check.slot].slot != check.slot ||
            !signatureMatches(check, members[check.slot])) {
          return setError(outError,
                          "vm.load: interface call evidence does not match its interface");
        }
      }
    }
  }
  return true;
}

}  // namespace caldril::vm
