// Grants - Header
//
// World authority an isolate may use. An isolate reaches exactly the services
// named by its grants (VM-CAP-001): the host binds the root isolate's grants
// before it starts, and a spawn manifest names each child's grants, which must
// be contained by the spawner's. Budgets bound the resources a subtree of
// isolates may hold at once (VM-CAP-006).

#pragma once
#include <cstdint>
#include <cstddef>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace caldril::vm {

// Presence grants access to the library even when it needs no rights.
using NativeGrants = std::map<std::string, uint32_t, std::less<>>;

struct NativeRegistrations;

// VM-NATIVE-004(1). Only the child owns this translation. Keep the names
// for manifest delegation and opening instances, even without imports.
class ChildNativeGrants {
public:
  void bind(NativeGrants grants, const NativeRegistrations* registrations);
  const NativeGrants& named() const { return named_; }

  bool permits(uint32_t library, uint32_t required) const {
    return library < indexed_.size() && indexed_[library].present &&
           (indexed_[library].rights & required) == required;
  }

private:
  struct Entry {
    uint32_t rights = 0;
    bool present = false;
  };
  NativeGrants named_;
  std::vector<Entry> indexed_;
};

// World services reachable through ambient grants. The numbering is the
// spawn-manifest and `Std.Service` encoding.
//
// The kind space is open: 1 through kLastReservedServiceKind
// are the services this project defines and names here, and the rest are
// host-defined, so a ServiceKind may legally hold any value a host registered.
// Only the reserved kinds have names and compiled-in rights domains; anything
// a host defines carries its own in its contract.
enum class ServiceKind : uint8_t {
  None = 0,
  Console = 1,
  FileSystem = 2,
  Clock = 3,
  Args = 4,
  Spawn = 5,
};

// The reserved range ends well past the kinds in use, so a service this
// project adds later does not collide with one a host already shipped.
inline constexpr uint8_t kLastReservedServiceKind = 15;
inline constexpr uint8_t kLastServiceKind = 255;
inline constexpr std::size_t kServiceKindCount = 256;

// Service rights share one bit space with mailbox rights (`cap_rights`); the
// delegate bit (1 << 2) means the same thing for both.
namespace service_rights {
inline constexpr uint32_t kDelegate = 1u << 2;
inline constexpr uint32_t kInvoke = 1u << 4;  // Clock, Args, Spawn
inline constexpr uint32_t kRead = 1u << 5;    // Console input, file open for read
inline constexpr uint32_t kWrite = 1u << 6;   // Console output, file open for write
}  // namespace service_rights

// Every right a grant may carry for a service, whoever defines it. A
// host-defined service narrows this in its contract; nothing widens it,
// because these are the only bits a service binding has ever meant.
inline constexpr uint32_t kServiceRightsSpace =
    service_rights::kDelegate | service_rights::kInvoke | service_rights::kRead |
    service_rights::kWrite;

// Rights a grant for a reserved service may carry, including delegate. Zero
// for a kind this project does not define, whose domain comes from the
// contract its host registered (ServiceDirectory::rightsDomain).
constexpr uint32_t reservedServiceRightsDomain(ServiceKind service) {
  using namespace service_rights;
  switch (service) {
    case ServiceKind::Console:
    case ServiceKind::FileSystem:
      return kRead | kWrite | kDelegate;
    case ServiceKind::Clock:
    case ServiceKind::Args:
    // Spawn is answered by the machine rather than by a registered service,
    // so its domain has no contract to come from and stays here.
    case ServiceKind::Spawn:
      return kInvoke | kDelegate;
    case ServiceKind::None:
      break;
  }
  return 0;
}

constexpr bool isReservedServiceKind(ServiceKind service) {
  const auto value = static_cast<uint8_t>(service);
  return value >= 1 && value <= kLastReservedServiceKind;
}

constexpr std::optional<ServiceKind> serviceKindFromInt(int32_t value) {
  // CONTRACT-DISCIPLINE-004(2): service kind 6 is retired.
  if (value < 1 || value == 6 || value > static_cast<int32_t>(kLastServiceKind))
    return std::nullopt;
  return static_cast<ServiceKind>(value);
}

// A name for diagnostics. A host-defined kind has none, so it reads as its
// number, which is what the manifest and the grant carry anyway.
inline std::string serviceKindName(ServiceKind service) {
  switch (service) {
    case ServiceKind::Console: return "console";
    case ServiceKind::FileSystem: return "fs";
    case ServiceKind::Clock: return "clock";
    case ServiceKind::Args: return "args";
    case ServiceKind::Spawn: return "spawn";
    case ServiceKind::None: return "none";
  }
  return "service " + std::to_string(static_cast<uint32_t>(service));
}

struct ServiceGrant {
  ServiceKind service = ServiceKind::None;
  uint32_t rights = 0;
};

// Every reserved service with every right it can carry, including delegate.
// A host-defined service is not included: nothing here knows what a host
// registered, and a test that wants one grants it by name.
inline std::vector<ServiceGrant> allServiceGrants() {
  std::vector<ServiceGrant> grants;
  for (uint8_t kind = 1; kind <= kLastReservedServiceKind; ++kind) {
    const auto service = static_cast<ServiceKind>(kind);
    const auto rights = reservedServiceRightsDomain(service);
    if (rights != 0)
      grants.push_back(ServiceGrant{service, rights});
  }
  return grants;
}

enum class BudgetResource : uint8_t {
  Isolates = 0,       // Live descendant isolates
  Fibers = 1,         // Live spawned fibers (entry fibers ride on the isolate)
  QueueCapacity = 2,  // Sum of open mailbox capacities
  InflightRequests = 3,  // Live world-service requests
  HeapBytes = 4,         // Logical heap and frame bytes in the subtree
};

inline constexpr std::size_t kBudgetResourceCount = 5;
inline constexpr uint32_t kUnlimitedBudget = std::numeric_limits<uint32_t>::max();

// A child whose manifest states no heap quota gets this fraction of its
// spawner's configured heap limit, reserved at spawn: one eighth, so seven
// default children and the spawner's own eighth fit at once
// (VM-CAP-008).
inline constexpr uint32_t kDefaultChildHeapQuotaDivisor = 8;

struct BudgetLimits {
  uint32_t isolates = kUnlimitedBudget;
  uint32_t fibers = kUnlimitedBudget;
  uint32_t queueCapacity = kUnlimitedBudget;
  uint32_t inflightRequests = kUnlimitedBudget;

  // Portable execution limits. Spawn inherits the count/depth/single limits;
  // the child's fixed heap quota (its maxHeapBytes: the manifest's, or the
  // default fraction above) is carved from its parent before starting.
  uint32_t maxCallDepth = 4096;
  uint32_t maxHeapBytes = 512u * 1024u * 1024u;
  uint32_t maxSingleAllocationBytes = 64u * 1024u * 1024u;
  uint32_t maxLiveAllocations = 1024000;
  uint32_t maxNativeCalls = 1000000;

  uint32_t get(BudgetResource resource) const {
    switch (resource) {
      case BudgetResource::Isolates: return isolates;
      case BudgetResource::Fibers: return fibers;
      case BudgetResource::QueueCapacity: return queueCapacity;
      case BudgetResource::InflightRequests: return inflightRequests;
      case BudgetResource::HeapBytes: return maxHeapBytes;
    }
    return 0;
  }

  uint32_t& at(BudgetResource resource) {
    switch (resource) {
      case BudgetResource::Isolates: return isolates;
      case BudgetResource::Fibers: return fibers;
      case BudgetResource::QueueCapacity: return queueCapacity;
      case BudgetResource::InflightRequests: break;
      case BudgetResource::HeapBytes: return maxHeapBytes;
    }
    return inflightRequests;
  }
};

}  // namespace caldril::vm
