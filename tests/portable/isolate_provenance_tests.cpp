// Isolate handles carry provenance (VM-ISO-010;
// note 14, item 84). Join and cancel
// resolve their operand in the executing isolate's own authority table, so an
// isolate's identifier, a handle's bits from another isolate and a capability
// of another kind all name nothing.
//
// These tests hand the VM bytecode directly: the language's types refuse an
// integer where a handle is expected, and the rule must hold without them.
// Where a test needs an isolate that legitimately holds a handle, it mints the
// binding in that isolate's table itself, standing in for the VM's own three
// issuers (spawn, closure capture and message attachment), which the native
// isolate tests and the proof programs exercise. They run natively and in
// WebAssembly (wasm.build --test).

#include <doctest.h>

#include <memory>
#include <string>
#include <vector>

#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/isolate/authority_table.h"
#include "runtime/vm/isolate/budget.h"
#include "runtime/vm/isolate/execution_context.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/vm_exec.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"

using namespace caldril::vm;

namespace {

constexpr uint16_t kJoin = static_cast<uint16_t>(IntrinsicId::IsolateJoin);
constexpr uint16_t kCancel = static_cast<uint16_t>(IntrinsicId::IsolateCancel);

// The first binding an authority table mints: index 1, generation 0.
constexpr int32_t kFirstBinding = 1 << AuthorityTable::kGenerationBits;

// entry(bytes) -> bytes: returns its argument.
VmFunction echo() {
  BytecodeBuilder code;
  code.emitLdLocal(0, 0);
  code.emitRet(0);
  return test::buildFunction("echo", 1, 1, code, 1);
}

// entry(bytes) -> bytes: joins `value` and returns what the join returned.
VmFunction joins(int32_t value) {
  BytecodeBuilder code;
  code.emitI32Const(1, value);
  code.emitIntrinsic(kJoin, 1);
  code.emitRet(0);
  return test::buildFunction("joins", 2, 1, code, 1);
}

// entry(bytes) -> bytes: cancels `value`, then returns its argument.
VmFunction cancels(int32_t value) {
  BytecodeBuilder code;
  code.emitI32Const(1, value);
  code.emitIntrinsic(kCancel, 1);
  code.emitLdLocal(0, 0);
  code.emitRet(0);
  return test::buildFunction("cancels", 2, 1, code, 1);
}

// One execution: a registry of machine-driven isolates over one module, so
// the same code runs where there are no threads.
struct Execution {
  // The program points into its images, so they live as long as it does.
  std::vector<ModuleImage> images;
  LoadedProgram program;
  std::shared_ptr<IsolateRegistry> registry = std::make_shared<IsolateRegistry>();

  explicit Execution(std::vector<VmFunction> functions) {
    images.push_back(test::buildModule(std::move(functions), 0));
    std::string error;
    REQUIRE_MESSAGE(loadProgram(images, program, &error), error);
  }

  ~Execution() { registry->shutdown(); }

  // Creates an isolate whose entry is `function`. It does not run until it
  // is driven.
  std::shared_ptr<Isolate> start(uint32_t function, std::vector<uint8_t> args = {},
                                 std::vector<ServiceGrant> grants = {}) {
    IsolateConfig config;
    config.program = &program;
    config.entryModuleIdx = 0;
    config.entryFuncId = function;
    config.isolates = registry;
    config.contexts = makeMachineDrivenExecutionContexts();
    config.grants = std::move(grants);
    config.budget = std::make_shared<Budget>(nullptr, BudgetLimits{});
    const auto id = registry->createStartedIsolate(config, ByteVec{std::move(args)});
    auto isolate = registry->get(id);
    REQUIRE(isolate);
    return isolate;
  }

  // Advances an isolate until it is done or parks. True when it is done.
  static bool drive(Isolate& isolate) {
    if (!isolate.machineDriveStarted() && !isolate.beginMachineDrive()) {
      // Preparation failed: the isolate has already published why.
      return isolate.isDone();
    }
    for (int slice = 0; slice < 64 && !isolate.isDone(); ++slice) {
      uint64_t used = 0;
      const auto kind = isolate.driveSlice(1000, used);
      if (kind == VmStepKind::Blocked)
        return false;
      if (kind != VmStepKind::Stepped && kind != VmStepKind::Yielded) {
        isolate.endMachineDrive();
        break;
      }
    }
    return isolate.isDone();
  }
};

void checkRefused(const Isolate& isolate, const std::string& reason) {
  REQUIRE(isolate.isDone());
  INFO(isolate.exit().trapMessage);
  CHECK_FALSE(isolate.exit().ok);
  CHECK(isolate.exit().code == TrapCode::InvalidCapability);
  CHECK(isolate.exit().trapMessage.find(reason) != std::string::npos);
  CHECK(isolate.exit().result.bytes.empty());
}

const char* const kNotAHandle = ": value is not an isolate handle of this isolate";
const char* const kLacksRight = ": isolate handle lacks the required right";

// Values a guest could pick without holding anything: the victim's identifier
// in the registry (1, the first isolate this execution creates), the
// attackers' own identifiers, zero, the shapes of a table value (index and
// generation), and the extremes.
const std::vector<int32_t> kGuesses = {
    1, 2, 3, 0, -1, kFirstBinding, kFirstBinding + 1, 2 * kFirstBinding,
    static_cast<int32_t>(0x7fffffff), static_cast<int32_t>(0x80000000)};

} // namespace

// spec: VM-ISO-010(1), VM-ISO-010(3), VM-ISO-008(2), VM-ISO-001(1), VM-CAP-002(2)
TEST_CASE("a guessed isolate identifier is refused for join and for cancel") {
  std::vector<VmFunction> functions{echo()};
  for (const auto guess : kGuesses) {
    functions.push_back(joins(guess));
    functions.push_back(cancels(guess));
  }
  Execution execution(std::move(functions));

  // The victim is started and not yet done: before provenance, a join on its
  // identifier parked on it and a cancel reached it.
  const auto victim = execution.start(0, {7, 8, 9});
  REQUIRE(victim->id() == 1);
  REQUIRE(victim->isStarted());

  const auto attack = [&] {
    for (std::size_t index = 0; index != kGuesses.size(); ++index) {
      INFO("guess " << kGuesses[index]);
      const auto joiner = execution.start(static_cast<uint32_t>(1 + 2 * index));
      CHECK(Execution::drive(*joiner));
      checkRefused(*joiner, std::string("isolate join") + kNotAHandle);

      const auto canceller = execution.start(static_cast<uint32_t>(2 + 2 * index));
      CHECK(Execution::drive(*canceller));
      checkRefused(*canceller, std::string("isolate cancel") + kNotAHandle);
      CHECK_FALSE(victim->isCancelRequested());
    }
  };
  attack();

  // The victim ran to its own result, untouched.
  CHECK(Execution::drive(*victim));
  REQUIRE(victim->exit().ok);
  CHECK(victim->exit().result.bytes == std::vector<uint8_t>{7, 8, 9});

  // A finished isolate's result is not readable by its identifier either.
  attack();
}

// spec: VM-ISO-010(3), VM-CAP-002(1)
TEST_CASE("a capability of another kind is not an isolate handle") {
  Execution execution({echo(), joins(kFirstBinding), cancels(kFirstBinding)});
  const auto victim = execution.start(0);
  const std::vector<ServiceGrant> grants{
      ServiceGrant{ServiceKind::Clock, service_rights::kInvoke | service_rights::kDelegate}};

  // The value names a live binding in the attacker's own table: its clock
  // grant. It is a capability, and it is not a handle.
  for (const uint32_t function : {1u, 2u}) {
    const auto attacker = execution.start(function, {}, grants);
    CHECK(Execution::drive(*attacker));
    CHECK(attacker->ambientCapability(ServiceKind::Clock) == kFirstBinding);
    checkRefused(*attacker,
                 std::string(function == 1 ? "isolate join" : "isolate cancel") + kNotAHandle);
  }
  CHECK_FALSE(victim->isCancelRequested());
}

// spec: VM-ISO-010(1), VM-ISO-010(3), VM-ISO-006(1), VM-ISO-006(2)
TEST_CASE("a handle is accepted in the isolate that holds it and its bits name nothing elsewhere") {
  Execution execution({echo(), joins(kFirstBinding)});
  const auto target = execution.start(0, {4, 5, 6});
  const auto holder = execution.start(1);
  const auto stranger = execution.start(1);

  const auto handle = holder->authority().mint(
      CapabilityTarget::supervised(target->id()), cap_rights::kIsolateAll);
  REQUIRE(handle.has_value());
  REQUIRE(*handle == kFirstBinding);

  // The holder's join parks on the unfinished target.
  CHECK_FALSE(Execution::drive(*holder));
  CHECK_FALSE(holder->isDone());

  // The same bits, in an isolate that was handed nothing.
  CHECK(Execution::drive(*stranger));
  checkRefused(*stranger, std::string("isolate join") + kNotAHandle);

  CHECK(Execution::drive(*target));
  CHECK(Execution::drive(*holder));
  INFO(holder->exit().trapMessage);
  REQUIRE(holder->exit().ok);
  CHECK(holder->exit().result.bytes == std::vector<uint8_t>{4, 5, 6});
}

// spec: VM-ISO-010(6), VM-ISO-006(2)
TEST_CASE("a handle outlives its isolate's run and holds nothing alive") {
  Execution execution({echo(), joins(kFirstBinding)});
  const auto target = execution.start(0, {2, 3});
  const auto hold = [&] {
    const auto holder = execution.start(1);
    const auto handle = holder->authority().mint(
        CapabilityTarget::supervised(target->id()), cap_rights::kJoin);
    REQUIRE(handle.has_value());
    REQUIRE(*handle == kFirstBinding);
    return holder;
  };

  // The target has ended: its handle still joins, and returns the retained
  // result as often as it is asked.
  CHECK(Execution::drive(*target));
  for (int round = 0; round < 2; ++round) {
    const auto holder = hold();
    CHECK(Execution::drive(*holder));
    INFO(holder->exit().trapMessage);
    REQUIRE(holder->exit().ok);
    CHECK(holder->exit().result.bytes == std::vector<uint8_t>{2, 3});
  }

  // Once the execution no longer holds the isolate, the handle names an
  // isolate that is gone. That is a stale target, not a forged value.
  const auto targetId = target->id();
  execution.registry->remove(targetId);
  const auto late = hold();
  CHECK(Execution::drive(*late));
  REQUIRE(late->isDone());
  CHECK_FALSE(late->exit().ok);
  CHECK(late->exit().code == TrapCode::InvalidHandle);
  CHECK(late->exit().trapMessage.find("isolate not found") != std::string::npos);
}

// spec: VM-ISO-010(3), VM-ISO-007(1)
TEST_CASE("join needs the join right and cancel the cancel right") {
  Execution execution({echo(), joins(kFirstBinding), cancels(kFirstBinding)});
  const auto target = execution.start(0);
  const auto hold = [&](uint32_t function, uint32_t rights) {
    const auto holder = execution.start(function, {1});
    const auto handle =
        holder->authority().mint(CapabilityTarget::supervised(target->id()), rights);
    REQUIRE(handle.has_value());
    REQUIRE(*handle == kFirstBinding);
    return holder;
  };

  const auto cancelOnly = hold(1, cap_rights::kCancel | cap_rights::kDelegate);
  CHECK(Execution::drive(*cancelOnly));
  checkRefused(*cancelOnly, std::string("isolate join") + kLacksRight);

  const auto joinOnly = hold(2, cap_rights::kJoin | cap_rights::kDelegate);
  CHECK(Execution::drive(*joinOnly));
  checkRefused(*joinOnly, std::string("isolate cancel") + kLacksRight);
  CHECK_FALSE(target->isCancelRequested());

  // Delegate alone supervises nothing.
  const auto delegateOnly = hold(2, cap_rights::kDelegate);
  CHECK(Execution::drive(*delegateOnly));
  checkRefused(*delegateOnly, std::string("isolate cancel") + kLacksRight);
  CHECK_FALSE(target->isCancelRequested());

  const auto canceller = hold(2, cap_rights::kCancel);
  CHECK(Execution::drive(*canceller));
  INFO(canceller->exit().trapMessage);
  REQUIRE(canceller->exit().ok);
  CHECK(canceller->exit().result.bytes == std::vector<uint8_t>{1});
  CHECK(target->isCancelRequested());
}

// spec: VM-ISO-010(1), VM-ISO-010(5), VM-VAL-006(4), VM-CAP-002(1), VM-CAP-002(2), VM-PORT-008(3)
TEST_CASE("an isolate binding is its own kind of target and belongs to one table") {
  AuthorityTable table;
  const auto handle = table.mint(CapabilityTarget::supervised(5), cap_rights::kIsolateAll);
  REQUIRE(handle.has_value());
  const auto* binding = table.resolve(*handle);
  REQUIRE(binding != nullptr);
  CHECK(binding->target.kind == CapabilityKind::Isolate);
  CHECK(binding->target.isolate == 5);
  CHECK(binding->rights == (cap_rights::kJoin | cap_rights::kCancel | cap_rights::kDelegate));

  // The value is a table index, never the isolate's identifier.
  CHECK(*handle != 5);
  CHECK(table.resolve(5) == nullptr);

  // Minting is idempotent per target and rights; another isolate, other
  // rights and a mailbox whose route carries the same number are distinct.
  CHECK(table.mint(CapabilityTarget::supervised(5), cap_rights::kIsolateAll) == handle);
  const auto observer = table.mint(CapabilityTarget::supervised(5), cap_rights::kJoin);
  const auto sibling = table.mint(CapabilityTarget::supervised(6), cap_rights::kIsolateAll);
  const auto mailbox =
      table.mint(CapabilityTarget{CapabilityKind::Mailbox, PortId{5}}, cap_rights::kIsolateAll);
  REQUIRE(observer.has_value());
  REQUIRE(sibling.has_value());
  REQUIRE(mailbox.has_value());
  CHECK(*observer != *handle);
  CHECK(*sibling != *handle);
  CHECK(*mailbox != *handle);
  CHECK(table.liveCount() == 4);
  CHECK(table.resolve(*mailbox)->target.kind == CapabilityKind::Mailbox);

  // Another isolate's table recognizes none of these bits, and a table that
  // holds nothing resolves no value at all.
  AuthorityTable other;
  for (const auto value : {*handle, *observer, *sibling, *mailbox})
    CHECK(other.resolve(value) == nullptr);
  for (int32_t value = -4096; value <= 3 * kFirstBinding; ++value)
    REQUIRE(other.resolve(value) == nullptr);
  CHECK(other.hasRoom());
}
