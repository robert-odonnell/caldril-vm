// A child isolate's heap quota (VM-CAP-008):
// the manifest states it, or the child
// gets an eighth of its spawner's configured heap limit; either is reserved at
// spawn, so the spawner's budget is never exceeded and a child spends only its
// own quota. These run natively and in WebAssembly (wasm.build --test).

#include <doctest.h>

#include <memory>
#include <string>
#include <vector>

#include "runtime/vm/isolate/budget.h"
#include "runtime/vm/isolate/execution_context.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/isolate/spawn_manifest.h"
#include "runtime/vm/memory/array_storage.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_traps.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

using namespace caldril::vm;

namespace {

constexpr uint32_t kMiB = 1024u * 1024u;

// A spawner bound to `budget`, holding no grants: what the manifest asks of a
// computation-only child is resolved against it.
SpawnManifest resolve(const std::shared_ptr<Budget>& budget, const std::vector<int32_t>& items,
                      SpawnManifestError& error, bool& resolved) {
  Isolate spawner(1);
  REQUIRE(spawner.bindAuthority({}, budget));
  SpawnManifest manifest;
  resolved = resolveSpawnManifest(spawner, ArrayStorage(items), manifest, error);
  return manifest;
}

uint32_t resolvedQuota(const std::shared_ptr<Budget>& budget, const std::vector<int32_t>& items) {
  SpawnManifestError error;
  bool resolved = false;
  const auto manifest = resolve(budget, items, error, resolved);
  INFO(error.reason);
  REQUIRE(resolved);
  return manifest.budget.maxHeapBytes;
}

TrapCode refusal(const std::shared_ptr<Budget>& budget, const std::vector<int32_t>& items,
                 std::string& reason) {
  SpawnManifestError error;
  bool resolved = false;
  resolve(budget, items, error, resolved);
  CHECK_FALSE(resolved);
  reason = error.reason;
  return error.code;
}

std::shared_ptr<Budget> rootWithHeap(uint32_t bytes) {
  BudgetLimits limits;
  limits.maxHeapBytes = bytes;
  return std::make_shared<Budget>(nullptr, limits);
}

bool quotaRefused(const std::shared_ptr<Budget>& parent, const BudgetLimits& limits) {
  try {
    Budget child(parent, limits);
    return false;
  } catch (const TrapException& error) {
    CHECK(error.code == TrapCode::BudgetExhausted);
    CHECK(error.reason == "child heap quota exhausted");
    return true;
  }
}

} // namespace

// spec: VM-CAP-008(1), VM-CAP-008(2), VM-CAP-003, VM-CAP-004
TEST_CASE("a manifest states a child's heap quota or the child gets an eighth of its spawner's") {
  const auto root = rootWithHeap(4096);
  // No field, the four count limits alone, and -1 all select the default.
  CHECK(resolvedQuota(root, {}) == 512);
  CHECK(resolvedQuota(root, {0}) == 512);
  CHECK(resolvedQuota(root, {0, -1, -1, -1, -1}) == 512);
  CHECK(resolvedQuota(root, {0, -1, -1, -1, -1, -1}) == 512);
  // A stated quota is taken exactly, up to the spawner's whole limit.
  CHECK(resolvedQuota(root, {0, -1, -1, -1, -1, 300}) == 300);
  CHECK(resolvedQuota(root, {0, -1, -1, -1, -1, 4096}) == 4096);
  CHECK(resolvedQuota(root, {0, -1, -1, -1, -1, 0}) == 0);
  // The default is of the configured limit, not of what is free.
  CHECK(root->charge(BudgetResource::HeapBytes, 4000));
  CHECK(resolvedQuota(root, {}) == 512);
  root->release(BudgetResource::HeapBytes, 4000);
  // At the portable default of 512 MiB, a default child gets 64 MiB.
  CHECK(resolvedQuota(std::make_shared<Budget>(nullptr, BudgetLimits{}), {}) == 64 * kMiB);

  // The quota rides beside the count limits, which are unchanged.
  {
    SpawnManifestError error;
    bool resolved = false;
    const auto manifest = resolve(root, {0, 2, 3, -1, 5, 1000}, error, resolved);
    REQUIRE(resolved);
    CHECK(manifest.budget.isolates == 2);
    CHECK(manifest.budget.fibers == 3);
    CHECK(manifest.budget.queueCapacity == kUnlimitedBudget);
    CHECK(manifest.budget.inflightRequests == 5);
    CHECK(manifest.budget.maxHeapBytes == 1000);
  }

  std::string reason;
  CHECK(refusal(root, {0, -1, -1, -1, -1, 4097}, reason) == TrapCode::CapabilityWidening);
  CHECK(reason == "isolate spawn: the heap quota exceeds the spawner's heap budget");
  CHECK(refusal(root, {0, -1, -1, -1, -1, -2}, reason) == TrapCode::InvalidCallArgs);
  CHECK(reason == "isolate spawn: negative heap quota");
  CHECK(refusal(root, {0, -1, -1, -1, -1, 1, 2, 3}, reason) == TrapCode::InvalidCallArgs);
  CHECK(reason == "isolate spawn: malformed grant manifest");
  CHECK(refusal(root, {0, -1, -1, -1}, reason) == TrapCode::InvalidCallArgs);
}

// spec: VM-CAP-003, VM-CAP-009(1)
TEST_CASE("the unit field follows heap bytes and older manifests have no own allowance") {
  const auto root = rootWithHeap(4096);
  SpawnManifestError error;
  bool resolved = false;
  CHECK(resolve(root, {}, error, resolved).units == -1);
  REQUIRE(resolved);
  CHECK(resolve(root, {0, -1, -1, -1, -1, 256}, error, resolved).units == -1);
  REQUIRE(resolved);
  const auto manifest = resolve(root, {0, -1, -1, -1, -1, -1, 0}, error, resolved);
  REQUIRE(resolved);
  CHECK(manifest.units == 0);
  CHECK(manifest.budget.maxHeapBytes == 512);
}

// spec: VM-CAP-008(2), VM-CAP-008(3), VM-CAP-006
TEST_CASE("seven default children and the spawner's own eighth fit and the spawner's budget is never exceeded") {
  const auto root = std::make_shared<Budget>(nullptr, BudgetLimits{});
  const auto limit = root->limit(BudgetResource::HeapBytes);
  SpawnManifestError error;
  bool resolved = false;
  const auto manifest = resolve(root, {}, error, resolved);
  REQUIRE(resolved);
  // The spawner's own frames and objects.
  REQUIRE(root->charge(BudgetResource::HeapBytes, 4 * kMiB));
  std::vector<std::shared_ptr<Budget>> children;
  for (int index = 0; index < 7; ++index) {
    children.push_back(std::make_shared<Budget>(root, manifest.budget));
    CHECK(root->used(BudgetResource::HeapBytes) == 4 * kMiB + children.size() * 64 * kMiB);
    CHECK(root->used(BudgetResource::HeapBytes) <= limit);
  }
  // The eighth does not fit beside the spawner's own bytes, and is refused
  // before anything is charged.
  CHECK(quotaRefused(root, manifest.budget));
  CHECK(root->used(BudgetResource::HeapBytes) == 4 * kMiB + 7 * 64 * kMiB);
  // Once one child's storage is gone its quota returns and another fits.
  children.pop_back();
  CHECK(root->used(BudgetResource::HeapBytes) == 4 * kMiB + 6 * 64 * kMiB);
  CHECK_FALSE(quotaRefused(root, manifest.budget));
  children.clear();
  root->release(BudgetResource::HeapBytes, 4 * kMiB);
  CHECK(root->used(BudgetResource::HeapBytes) == 0);
}

// spec: VM-CAP-008(3), VM-CAP-008(4)
TEST_CASE("a child spends only its own quota and stated quotas never sum past the spawner's budget") {
  const auto root = rootWithHeap(1000);
  BudgetLimits quota;
  quota.maxHeapBytes = 400;
  auto first = std::make_shared<Budget>(root, quota);
  auto second = std::make_shared<Budget>(root, quota);
  CHECK(root->used(BudgetResource::HeapBytes) == 800);
  // A third stated quota of 400 would take the spawner to 1200.
  CHECK(quotaRefused(root, quota));
  CHECK(root->used(BudgetResource::HeapBytes) == 800);
  // A smaller one still fits in what is unreserved.
  quota.maxHeapBytes = 200;
  CHECK_FALSE(quotaRefused(root, quota));

  // The first child fills its quota; the spawner and its sibling are untouched.
  CHECK(first->charge(BudgetResource::HeapBytes, 400));
  CHECK_FALSE(first->charge(BudgetResource::HeapBytes, 1));
  CHECK(root->used(BudgetResource::HeapBytes) == 800);
  CHECK(second->charge(BudgetResource::HeapBytes, 400));
  CHECK(root->charge(BudgetResource::HeapBytes, 200));
  CHECK_FALSE(root->charge(BudgetResource::HeapBytes, 1));
  root->release(BudgetResource::HeapBytes, 200);

  // A grandchild's quota comes out of its parent's, never the root's.
  first->release(BudgetResource::HeapBytes, 400);
  quota.maxHeapBytes = 100;
  {
    Budget grandchild(first, quota);
    CHECK(first->used(BudgetResource::HeapBytes) == 100);
    CHECK(root->used(BudgetResource::HeapBytes) == 800);
  }
  CHECK(first->used(BudgetResource::HeapBytes) == 0);
  second->release(BudgetResource::HeapBytes, 400);
  first.reset();
  second.reset();
  CHECK(root->used(BudgetResource::HeapBytes) == 0);
}

namespace {

// Reserve all of the echo children's quotas before starting any child. A
// threaded child can release its reservation as soon as it starts.
struct Children {
  // The program points into its images, so they live as long as it does.
  std::vector<ModuleImage> images;
  LoadedProgram program;
  std::shared_ptr<IsolateRegistry> registry = std::make_shared<IsolateRegistry>();
  std::vector<IsolateConfig> reserved;
  std::vector<std::shared_ptr<Isolate>> isolates;

  explicit Children(std::vector<ModuleImage> modules) : images(std::move(modules)) {
    REQUIRE(loadProgram(images, program, nullptr));
  }

  // One child's spawn up to its creation: the manifest resolved and the
  // quota reserved from the spawner's budget.
  void reserve(const std::shared_ptr<Budget>& root, const std::vector<int32_t>& manifestItems,
               bool driven) {
    SpawnManifestError error;
    bool resolved = false;
    const auto manifest = resolve(root, manifestItems, error, resolved);
    REQUIRE(resolved);
    IsolateConfig config;
    config.program = &program;
    config.isolates = registry;
    config.contexts = driven ? makeMachineDrivenExecutionContexts() : makeThreadExecutionContexts();
    // As ISOLATE_SPAWN does: the child counts against the spawner's isolate
    // budget, and returns that charge when it exits.
    REQUIRE(root->charge(BudgetResource::Isolates, 1));
    config.budget = std::make_shared<Budget>(root, manifest.budget);
    reserved.push_back(std::move(config));
  }

  // The rest of every reserved child's spawn: created and started, in order.
  void start() {
    for (const auto& config : reserved) {
      const auto id = registry->createStartedIsolate(config, ByteVec{std::vector<uint8_t>{1, 2, 3}});
      isolates.push_back(registry->get(id));
      REQUIRE(isolates.back());
    }
    reserved.clear();
  }

  void finish(bool driven) {
    for (const auto& child : isolates) {
      if (driven) {
        // A child whose preparation failed is already done and never drives.
        if (child->beginMachineDrive()) {
          for (int slice = 0; slice < 100 && !child->isDone(); ++slice) {
            uint64_t used = 0;
            child->driveSlice(100, used);
          }
        }
        child->endMachineDrive();
      }
      child->join();
      REQUIRE(child->isDone());
    }
  }
};

std::vector<ModuleImage> echoModule() {
  BytecodeBuilder code;
  code.emitLdLocal(0, 0);
  code.emitRet(0);
  return {test::buildModule({test::buildFunction("child", 1, 1, code, 1)}, 0)};
}

} // namespace

// spec: VM-CAP-009(3)
TEST_CASE("an instruction admitted with credit is charged whole to its own and enclosing allowances") {
  // One child that makes two strings of 100 bytes, stopped by its allowances.
  const auto stop = [](uint64_t ownLimit, uint64_t enclosingLimit) {
    BytecodeBuilder code;
    code.emitStringConst(0, 1);
    code.emitStringConst(0, 1);
    code.emitThrow(static_cast<uint16_t>(TrapCode::AssertFail));
    auto module = test::buildModule({test::buildFunction("child", 1, 1, code, 1)}, 0);
    module.stringPool.push_back(std::string(100, 'x'));
    Children children({module});
    children.reserve(std::make_shared<Budget>(nullptr, BudgetLimits{}), {}, true);
    const auto enclosing = std::make_shared<metering::UnitAllowance>(enclosingLimit, nullptr);
    const auto own = std::make_shared<metering::UnitAllowance>(ownLimit, enclosing);
    children.reserved.back().unitAllowance = own;
    children.start();
    children.finish(true);
    const auto& exit = children.isolates.back()->exit();
    INFO(exit.trapMessage);
    CHECK(exit.code == TrapCode::BudgetExhausted);
    const auto& limit = ownLimit < enclosingLimit ? own : enclosing;
    CHECK(exit.trapMessage.find("isolate unit allowance " + std::to_string(limit->limit()) + " exhausted at " +
                                std::to_string(limit->used())) != std::string::npos);
    CHECK(own->used() == enclosing->used());
    return own->used();
  };
  // One unit of credit admits the first string, whose whole work is then owed.
  const auto one = stop(1, 1000000);
  CHECK(one > 1);
  // Credit spent exactly admits nothing more; one unit over admits the second.
  CHECK(stop(one, 1000000) == one);
  CHECK(stop(one + 1, 1000000) == 2 * one);
  // The enclosing allowance stops it at the same boundaries.
  CHECK(stop(1000000, 1) == one);
  CHECK(stop(1000000, one + 1) == 2 * one);
}

// spec: VM-CAP-008(2), VM-CAP-008(3)
TEST_CASE("three default children hold their quotas at once and all complete") {
  for (bool driven : {true, false}) {
#ifdef __EMSCRIPTEN__
    if (!driven) continue;
#endif
    const auto root = std::make_shared<Budget>(nullptr, BudgetLimits{});
    {
      Children children(echoModule());
      for (int index = 0; index < 3; ++index)
        children.reserve(root, {}, driven);
      // Every default quota is held at once, before any child exists.
      CHECK(root->used(BudgetResource::HeapBytes) == 3 * 64 * kMiB);
      CHECK(root->used(BudgetResource::HeapBytes) <= root->limit(BudgetResource::HeapBytes));
      children.start();
      children.finish(driven);
      for (const auto& child : children.isolates) {
        CHECK(child->exit().ok);
        CHECK(child->exit().result.bytes == std::vector<uint8_t>{1, 2, 3});
      }
      // Each finished child returned its unused quota and keeps only its
      // published result reserved.
      CHECK(root->used(BudgetResource::HeapBytes) == 3 * 3);
      children.registry->shutdown();
    }
  }
}

// spec: VM-CAP-008(1), VM-CAP-008(3), VM-CAP-008(4)
TEST_CASE("a child whose stated quota is too small exits BudgetExhausted and its sibling completes") {
  for (bool driven : {true, false}) {
#ifdef __EMSCRIPTEN__
    if (!driven) continue;
#endif
    const auto root = std::make_shared<Budget>(nullptr, BudgetLimits{});
    {
      Children children(echoModule());
      // Too small for the child's entry frame.
      children.reserve(root, {0, -1, -1, -1, -1, 64}, driven);
      CHECK(root->used(BudgetResource::HeapBytes) == 64);
      children.reserve(root, {0, -1, -1, -1, -1, 1 * static_cast<int32_t>(kMiB)}, driven);
      // Each stated quota is reserved exactly, before either child exists: a
      // child started in its own thread may otherwise have exited and returned
      // its quota by the time the spawner looks.
      CHECK(root->used(BudgetResource::HeapBytes) == 64 + kMiB);
      children.start();
      children.finish(driven);
      const auto& starved = children.isolates[0]->exit();
      CHECK_FALSE(starved.ok);
      CHECK(starved.code == TrapCode::BudgetExhausted);
      CHECK(starved.trapMessage.find("heap byte budget exhausted") != std::string::npos);
      CHECK(children.isolates[1]->exit().ok);
      CHECK(children.isolates[1]->exit().result.bytes == std::vector<uint8_t>{1, 2, 3});
      CHECK(root->used(BudgetResource::HeapBytes) == 3);
      children.registry->shutdown();
    }
  }
}
