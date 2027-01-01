#include <doctest.h>
#include "runtime/vm/memory/array_storage.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/spawn_manifest.h"
#include "runtime/vm/services/world_service.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"
#include "runtime/vm/intrinsic_abi.h"
using namespace caldril::vm;
// spec: VM-CAP-001(1)
TEST_CASE("sleep cannot reveal real time without a clock grant") {
  BytecodeBuilder code;
  code.emitI32Const(1, 20);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::TimerWait), 1);
  code.emitRet(0);
  auto module = test::buildModule({test::buildFunction("sleep", 2, 0, code)}, 0);
  const auto result = exec(module, 0);
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::GrantMissing);
}

// VM-CAP-001(1), VM-CAP-001(4), VM-CAP-002(1), VM-CAP-003
TEST_CASE("ambient handles preserve the first grant across sparse and dense host sets") {
  using namespace service_rights;
  Isolate parent(1);
  constexpr auto host = static_cast<ServiceKind>(255);
  for (const int extra : {0, 64, 1}) {
    std::vector<ServiceGrant> grants{{ServiceKind::Console, kRead}, {host, kInvoke | kDelegate},
                                     {host, kRead}, {ServiceKind::Console, kWrite}};
    for (int i = 0; i < extra; ++i)
      grants.push_back({static_cast<ServiceKind>(16 + i), kRead});
    metering::Meter meter;
    {
      metering::Meter::Scope scope(&meter);
      REQUIRE(parent.bindAuthority(grants, nullptr));
    }
    CHECK(meter.used() == grants.size());
    CHECK(parent.ambientRights(host) == (kInvoke | kDelegate));
    CHECK(parent.ambientRights(ServiceKind::Console) == kRead);
    CHECK(parent.ambientRights(static_cast<ServiceKind>(79)) == (extra == 64 ? kRead : 0));
    CHECK(parent.ambientCapability(ServiceKind::None) == 0);
    CHECK(parent.authority().liveCount() >= grants.size());
    SpawnManifest manifest;
    SpawnManifestError error;
    REQUIRE(resolveSpawnManifest(parent, ArrayStorage({1, 255, kInvoke}), manifest, error));
    Isolate child(2);
    REQUIRE(child.bindAuthority(manifest.grants, nullptr));
    CHECK(child.ambientRights(host) == kInvoke);
    CHECK(child.ambientRights(ServiceKind::Console) == 0);
    SpawnManifest next;
    CHECK_FALSE(resolveSpawnManifest(child, ArrayStorage({1, 255, kInvoke}), next, error));
    CHECK(error.code == TrapCode::CapabilityWidening);
  }
  REQUIRE(parent.bindAuthority({{host, kWrite}}, nullptr));
  CHECK(parent.ambientRights(host) == kWrite);
  CHECK(parent.ambientCapability(ServiceKind::Console) == 0);
  // Rebind to a smaller, out-of-order range. Neither gaps nor the old
  // endpoints can name an earlier binding (VM-CAP-001(4)).
  REQUIRE(parent.bindAuthority({{static_cast<ServiceKind>(33), kWrite},
                                {static_cast<ServiceKind>(31), kRead}}, nullptr));
  for (int kind = 16; kind <= 255; ++kind) {
    const auto expected = kind == 31 ? kRead : kind == 33 ? kWrite : 0u;
    CHECK(parent.ambientRights(static_cast<ServiceKind>(kind)) == expected);
  }
  REQUIRE(parent.bindAuthority({}, nullptr));
  CHECK(parent.ambientCapability(host) == 0);
}

// VM-CAP-002(1), CONTRACT-SERVICE-002
TEST_CASE("host operation lookup preserves first rights and registration lifetime") {
  struct Service : WorldService {
    void onRequest(std::shared_ptr<ServiceCall>) override {}
  };
  constexpr auto kind = static_cast<ServiceKind>(211);
  using namespace service_rights;
  ServiceDirectory directory;
  // The two duplicate entries bring the middle cases to 63 and 64 operations.
  for (uint32_t count : {3u, 61u, 62u, 128u}) {
    std::vector<ServiceOperationContract> ops{{UINT32_MAX, kRead}};
    for (uint32_t op = 0; op < count; ++op)
      ops.push_back({op * 173, kInvoke});
    ops.push_back({UINT32_MAX, kWrite});
    auto service = std::make_shared<Service>();
    directory.add(kind, service, ServiceContract(17, 1, kServiceRightsSpace, ops), 1);
    const auto held = directory.find(kind);
    REQUIRE(held);
    CHECK_FALSE(held->terminated());
    directory.terminate(kind);
    directory.add(kind, service, ServiceContract{}, 1);
    CHECK(held->terminated());
    CHECK_FALSE(directory.find(kind)->contract().find(0));
    const auto& contract = held->contract();
    CHECK(contract.find(UINT32_MAX) == &contract.operations().front());
    CHECK(contract.find((count - 1) * 173) == &contract.operations()[count]);
    CHECK_FALSE(contract.find(1));
  }
}
