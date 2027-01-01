// Reserved service contracts - Header
//
// The contracts this project publishes for the services it defines, read out
// of the generated tables in caldril/services.h.
//
// Every registration carries its admission table. The unversioned C entry
// point describes older hosts. Stdhost registers its own build's generated
// contract explicitly through rill_service_register_contract.

#pragma once
#include "caldril/services.h"
#include "runtime/vm/grants.h"
#include "runtime/vm/services/service_contract.h"

#include <optional>
#include <utility>
#include <vector>

namespace caldril::vm {

// The published contract for a reserved kind, or nothing for a kind this
// project does not define (including spawn, which no service answers).
inline std::optional<ServiceContract> reservedServiceContract(ServiceKind kind, bool legacyRegistration = false) {
  const auto value = static_cast<uint8_t>(kind);
  const services::ServiceContractInfo* info = nullptr;
  for (const auto& candidate : services::kContracts) {
    if (candidate.kind == value)
      info = &candidate;
  }
  if (!info)
    return std::nullopt;

  // CONTRACT-SERVICE-004(8), CONTRACT-SERVICE-004(11): the original C registration carries no
  // version. Its console describes v2, even when an older binary loads a new VM.
  const bool consoleV2 = legacyRegistration && value == services::console::kKind;
  constexpr auto lastConsoleV2Op = static_cast<uint32_t>(services::console::Op::TryReadChar);
  std::vector<ServiceOperationContract> operations;
  for (const auto& operation : services::kOperations) {
    if (operation.kind == value && (!consoleV2 || operation.op <= lastConsoleV2Op))
      operations.push_back(ServiceOperationContract{operation.op, operation.anyOfRights, operation.waits});
  }
  return ServiceContract(
      info->contractId, consoleV2 ? 2u : info->version, info->rightsDomain, std::move(operations));
}

// The operations of the published contract with this identity, or nothing for
// a contract this project does not publish.
inline std::optional<ServiceContract> publishedServiceContract(uint32_t contractId) {
  for (const auto& info : services::kContracts) {
    if (info.contractId == contractId)
      return reservedServiceContract(static_cast<ServiceKind>(info.kind));
  }
  return std::nullopt;
}

}  // namespace caldril::vm
