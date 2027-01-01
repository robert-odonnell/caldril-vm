// Spawn Manifest - Header
//
// A spawn names the child's authority in a VM-read grant manifest, separate
// from the transferred closure graph and argument bytes (VM-CAP-003). The
// manifest is an array<i32>:
//
//   []                                          no grants, inherited budget
//   [n, (service, rights) * n]                  grants, inherited budget
//   [n, (service, rights) * n, isolates, fibers, queueCapacity, requests]
//   [n, (service, rights) * n, isolates, fibers, queueCapacity, requests,
//    heapBytes]
//   [n, (service, rights) * n, isolates, fibers, queueCapacity, requests,
//    heapBytes, units]
//
// A manifest with native grants prefixes any nonempty form above with
// [-1, n, (nameBytes, rights, byte * nameBytes) * n]. Rights are uint32
// masks carried as i32 bits, including zero for a library with no required
// rights. Names match registered library names byte for byte.
//
// A count limit of -1 inherits the spawner's limit for that resource.
// heapBytes is the child's heap quota in logical bytes, reserved from the
// spawner at spawn; -1, or a manifest without the field, selects the default
// quota, one eighth of the spawner's configured heap limit
// (VM-CAP-008). Resolution validates every request
// against the spawner and never clamps: an absent grant traps GrantMissing,
// and a grant without delegate, rights the spawner lacks, or a limit or
// quota above the spawner's traps CapabilityWidening (VM-CAP-004). Malformed
// manifests trap InvalidCallArgs. Whether the quota fits in what the spawner
// has not yet reserved is the Budget's to say when the child's node is made.
// Omitted units or -1 imposes no own allowance; enclosing allowances apply.

#pragma once
#include "common/base/trap_code.h"
#include "runtime/vm/grants.h"
#include <cstdint>
#include <string>
#include <vector>

namespace caldril::vm {

class Isolate;
class ArrayStorage;

struct SpawnManifest {
  std::vector<ServiceGrant> grants;
  NativeGrants nativeGrants;
  BudgetLimits budget;
  int32_t units = -1;
};

struct SpawnManifestError {
  TrapCode code = TrapCode::None;
  std::string reason;
};

bool resolveSpawnManifest(
    const Isolate& spawner,
    const ArrayStorage& items,
    SpawnManifest& out,
    SpawnManifestError& error,
    const NativeGrants* heldNatives = nullptr);

}  // namespace caldril::vm
