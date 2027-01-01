// Spawn Manifest - Implementation

#include "runtime/vm/work_meter.h"
#include "runtime/vm/isolate/spawn_manifest.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/memory/array_storage.h"
#include <array>
#include <string_view>

namespace caldril::vm {

namespace {

// isolates, fibers, queueCapacity, requests; then optional heap bytes and units.
constexpr std::size_t kCountLimitFields = 4;

bool fail(SpawnManifestError& error, TrapCode code, std::string reason) {
  error.code = code;
  error.reason = "isolate spawn: " + std::move(reason);
  return false;
}

// spec: VM-NATIVE-004(1)
bool resolveNativeGrants(const ArrayStorage& items, const NativeGrants* held,
                         std::size_t& next, NativeGrants& grants, SpawnManifestError& error) {
  if (items.size() < 3 || items.get(1) <= 0)
    return fail(error, TrapCode::InvalidCallArgs, "malformed native grant section");
  const auto count = static_cast<std::size_t>(items.get(1));
  next = 2;
  for (std::size_t entry = 0; entry < count; ++entry) {
    metering::visitGraphNode();
    // Leave a word for the world-service count after the last native grant.
    if (items.size() - next < 4 || items.get(next) == 0)
      return fail(error, TrapCode::InvalidCallArgs, "malformed native grant");
    // VM-CAP-003: a negated name length asks for the rights the spawner holds, and its
    // rights word is zero.
    const int64_t stated = items.get(next++);
    const bool asHeld = stated < 0;
    const auto length = static_cast<std::size_t>(asHeld ? -stated : stated);
    auto rights = static_cast<uint32_t>(items.get(next++));
    if (asHeld && rights != 0)
      return fail(error, TrapCode::InvalidCallArgs, "malformed native grant");
    if (length >= items.size() - next)
      return fail(error, TrapCode::InvalidCallArgs, "truncated native library name");
    metering::work(length);
    std::string name;
    name.reserve(length);
    const auto end = next + length;
    for (; next < end; ++next) {
      const auto byte = items.get(next);
      if (byte <= 0 || byte > 255)
        return fail(error, TrapCode::InvalidCallArgs, "invalid native library name byte");
      name.push_back(static_cast<char>(byte));
    }
    if (grants.contains(name))
      return fail(error, TrapCode::InvalidCallArgs, "duplicate native library grant");
    const auto missing = [&] {
      return fail(error, TrapCode::GrantMissing,
                  "the spawner holds no grant for the native library '" + name + "'");
    };
    if (!held)
      return missing();
    const auto parentGrant = held->find(name);
    if (parentGrant == held->end())
      return missing();
    if (asHeld)
      rights = parentGrant->second;
    if ((rights & ~parentGrant->second) != 0)
      return fail(error, TrapCode::CapabilityWidening, "native grant asks for rights the spawner lacks");
    grants.emplace(std::move(name), rights);
  }
  return true;
}

}  // namespace

bool resolveSpawnManifest(
    const Isolate& spawner,
    const ArrayStorage& items,
    SpawnManifest& out,
    SpawnManifestError& error,
    const NativeGrants* heldNatives) {
  out = SpawnManifest{};
  const BudgetLimits parentLimits =
      spawner.budget() ? spawner.budget()->limits() : BudgetLimits{};
  out.budget = parentLimits;
  // The default quota is a fixed fraction of the parent's configured limit,
  // never its scheduling-dependent current free space; the spawn reserves it
  // synchronously before the child starts (VM-CAP-008).
  out.budget.maxHeapBytes = parentLimits.maxHeapBytes / kDefaultChildHeapQuotaDivisor;
  if (items.empty())
    return true;

  std::size_t servicesStart = 0;
  auto count = items.get(0);
  if (count == -1) {
    if (!resolveNativeGrants(items, heldNatives, servicesStart, out.nativeGrants, error))
      return false;
    count = items.get(servicesStart);
  }
  // One entry per kind is the most a manifest can usefully carry; duplicates
  // are refused below.
  if (count < 0 || count > static_cast<int32_t>(kLastServiceKind))
    return fail(error, TrapCode::InvalidCallArgs, "malformed grant manifest");
  const auto grantsEnd = servicesStart + 1 + 2 * static_cast<std::size_t>(count);
  if (items.size() != grantsEnd && items.size() != grantsEnd + kCountLimitFields &&
      items.size() != grantsEnd + kCountLimitFields + 1 &&
      items.size() != grantsEnd + kCountLimitFields + 2)
    return fail(error, TrapCode::InvalidCallArgs, "malformed grant manifest");

  std::array<bool, kServiceKindCount> seen{};
  for (std::size_t index = servicesStart + 1; index < grantsEnd; index += 2) {
    metering::visitGraphNode();
    const auto service = serviceKindFromInt(items.get(index));
    if (!service)
      return fail(error, TrapCode::InvalidCallArgs, "unknown service in grant manifest");
    const auto name = serviceKindName(*service);
    const auto requested = items.get(index + 1);
    const auto rights = static_cast<uint32_t>(requested);
    // A host-defined service's rights domain lives in the contract its host
    // registered, which manifest resolution cannot reach, so only bits that
    // are not service rights at all are refused here. The containment check
    // below is strictly narrower and does the real work either way; for a
    // reserved kind the domain is known here, which buys the more specific
    // complaint rather than any extra safety.
    const auto domain = isReservedServiceKind(*service)
        ? reservedServiceRightsDomain(*service)
        : kServiceRightsSpace;
    if (requested <= 0 || (rights & ~domain) != 0)
      return fail(error, TrapCode::InvalidCallArgs, "invalid rights for the " + name + " grant");
    auto& duplicate = seen[static_cast<std::size_t>(*service)];
    if (duplicate)
      return fail(error, TrapCode::InvalidCallArgs, "duplicate " + name + " grant");
    duplicate = true;

    const auto held = spawner.ambientRights(*service);
    if (held == 0)
      return fail(error, TrapCode::GrantMissing, "the spawner holds no " + name + " grant");
    if ((held & service_rights::kDelegate) == 0)
      return fail(error, TrapCode::CapabilityWidening,
                  "the spawner's " + name + " grant cannot be delegated");
    if ((rights & ~held) != 0)
      return fail(error, TrapCode::CapabilityWidening,
                  "the " + name + " grant asks for rights the spawner lacks");
    out.grants.push_back(ServiceGrant{*service, rights});
  }

  if (items.size() == grantsEnd)
    return true;

  constexpr std::array<BudgetResource, kCountLimitFields> kOrder{
      BudgetResource::Isolates, BudgetResource::Fibers,
      BudgetResource::QueueCapacity, BudgetResource::InflightRequests};
  constexpr std::array<std::string_view, kCountLimitFields> kNames{
      "isolate", "fiber", "queue-capacity", "request"};
  for (std::size_t index = 0; index < kOrder.size(); ++index) {
    metering::visitGraphNode();
    const int32_t requested = items.get(grantsEnd + index);
    const uint32_t parentLimit = parentLimits.get(kOrder[index]);
    if (requested == -1)
      continue;
    if (requested < 0)
      return fail(error, TrapCode::InvalidCallArgs, "negative budget limit");
    if (parentLimit != kUnlimitedBudget &&
        static_cast<uint32_t>(requested) > parentLimit) {
      return fail(error, TrapCode::CapabilityWidening,
                  "the " + std::string(kNames[index]) +
                      " budget exceeds the spawner's");
    }
    out.budget.at(kOrder[index]) = static_cast<uint32_t>(requested);
  }

  if (items.size() == grantsEnd + kCountLimitFields)
    return true;
  // The heap quota is a byte count the spawner reserves for the child, so it
  // is bounded by the spawner's configured limit, never by "unlimited".
  metering::visitGraphNode();
  const int32_t quota = items.get(grantsEnd + kCountLimitFields);
  if (quota != -1) {
    if (quota < 0)
      return fail(error, TrapCode::InvalidCallArgs, "negative heap quota");
    if (static_cast<uint32_t>(quota) > parentLimits.maxHeapBytes)
      return fail(error, TrapCode::CapabilityWidening,
                  "the heap quota exceeds the spawner's heap budget");
    out.budget.maxHeapBytes = static_cast<uint32_t>(quota);
  }

  if (items.size() == grantsEnd + kCountLimitFields + 1)
    return true;
  // spec: VM-CAP-003, VM-CAP-009
  metering::visitGraphNode();
  const int32_t units = items.get(grantsEnd + kCountLimitFields + 1);
  if (units < -1)
    return fail(error, TrapCode::InvalidCallArgs, "negative unit allowance");
  const auto& held = spawner.unitAllowance();
  if (units >= 0 && held && static_cast<uint64_t>(units) > held->limit())
    return fail(error, TrapCode::CapabilityWidening,
                "the unit allowance exceeds the spawner's");
  out.units = units;
  return true;
}

}  // namespace caldril::vm
