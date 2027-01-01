// Service contracts - Header
//
// What a registered service promises: the operations it answers, the rights
// each one demands, and the identity a client can check against
// (CONTRACT-SERVICE-004). Before host-defined services the VM compiled this
// table in; now the host that implements a service also declares it, so one
// registration carries its own admission table and there is a single code
// path for every service rather than a general one beside a privileged one.
//
// The host was already trusted with the service's behaviour and with issuing
// its grants, so declaring its own operations grants it no new authority. It
// cannot reach past its own kind: the VM still checks that the binding is the
// calling isolate's, and consults only the contract of the kind the binding
// names.

#pragma once
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

namespace caldril::vm {

// One admissible operation: the binding must hold at least one of anyOfRights
// (CONTRACT-SERVICE-002).
struct ServiceOperationContract {
  uint32_t op = 0;
  uint32_t anyOfRights = 0;
  // Other fibers run while a request is parked. Without it, the request holds
  // its fiber's turn (VM-FIBER-013, CONTRACT-SERVICE-004(15)).
  bool waits = false;
};

class ServiceContract {
public:
  ServiceContract() = default;
  ServiceContract(
      uint32_t id, uint32_t version, uint32_t rightsDomain,
      std::vector<ServiceOperationContract> operations)
      : id_(id),
        version_(version),
        rightsDomain_(rightsDomain),
        operations_(std::move(operations)) {
    // VM-CAP-002(1). Preserve declaration order and first-match semantics.
    // Store offsets so copies and moves of the contract remain independent.
    constexpr std::size_t indexThreshold = 64;
    if (operations_.size() >= indexThreshold) {
      index_.reserve(operations_.size());
      for (std::size_t i = 0; i < operations_.size(); ++i)
        index_.try_emplace(operations_[i].op, i);
    }
  }

  // The FNV-1a hash of the contract's qualified name, and the version it was
  // registered at. A client checks both when it binds.
  uint32_t id() const { return id_; }
  uint32_t version() const { return version_; }

  // Every right a grant for this service may carry, including delegate.
  uint32_t rightsDomain() const { return rightsDomain_; }

  // The operation's contract, or null when the service does not answer it.
  // Small contracts retain the linear scan.
  const ServiceOperationContract* find(uint32_t op) const {
    if (!index_.empty()) {
      const auto it = index_.find(op);
      return it == index_.end() ? nullptr : &operations_[it->second];
    }
    for (const auto& operation : operations_) {
      if (operation.op == op)
        return &operation;
    }
    return nullptr;
  }

  const std::vector<ServiceOperationContract>& operations() const { return operations_; }

private:
  uint32_t id_ = 0;
  uint32_t version_ = 0;
  uint32_t rightsDomain_ = 0;
  std::vector<ServiceOperationContract> operations_;
  std::unordered_map<uint32_t, std::size_t> index_;
};

}  // namespace caldril::vm
