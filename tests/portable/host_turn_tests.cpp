// A host request holds its fiber's turn until the host answers, unless its
// contract says it waits (VM-FIBER-013). So a program's order, and the units it
// is charged, are the same whether the host answers inside the call or later.
// The suite runs in the native build and, under Node, in the WebAssembly build.

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "runtime/vm/shutdown.h"
#include "support/fiber_script.h"

namespace caldril::vm {
using namespace test;
namespace {

constexpr int32_t kNowMs = 1, kReadLine = 4;
constexpr uint16_t kThird = 8, kFourth = 9;

struct Services {
  std::shared_ptr<ScriptedService> clock = std::make_shared<ScriptedService>();
  std::shared_ptr<ScriptedService> console = std::make_shared<ScriptedService>();
  VmHost host;

  Services() {
    host.services = std::make_shared<ServiceDirectory>();
    addReservedService(*host.services, ServiceKind::Clock, clock);
    addReservedService(*host.services, ServiceKind::Console, console);
  }
};

// One fiber makes a request while a job, a due timer and a message are ready:
//   1 a call that leaves a job behind; 2 and 3 either side of the request, in a
//   call of its own; 4 the caller; 5 the job; 6 the timer; 7 the message.
ModuleImage busyProgram(ServiceKind service, int32_t operation) {
  return program([](Script& main) {
    main.code.emitI32Const(1, 1);
    main.intrinsic(IntrinsicId::MailboxCreate, 1);
    main.code.emitStField(kCell, kPublished, 0);
    main.call(0, kFirst);
    main.turn();  // the receiver waits now, and main no longer behind it (VM-FIBER-006(6))
    main.call(1, kSecond);
    main.call(2, kThird);
    main.call(3, kFourth);
    main.log(4);
    for (const auto fiber : {kFirst, kSecond, kThird, kFourth})
      main.on(IntrinsicId::FiberAwait, fiber);
  }, {
    [](Script& receiver) {
      receiver.untyped = true;
      receiver.turn();
      receiver.code.emitLdField(6, kCell, kPublished);
      receiver.on(IntrinsicId::MailboxReceive, 6);
      receiver.log(7);
    },
    [](Script& timer) {
      timer.timer(-1);
      timer.log(6);
    },
    [](Script& job) {
      job.log(1);
      job.turn();
      job.log(5);
    },
    [=](Script& caller) {
      caller.untyped = true;
      caller.code.emitLdField(6, kCell, kPublished);
      caller.code.emitSomeBytes();
      caller.code.emitMov(2, 0);
      caller.code.emitMov(1, 6);
      caller.intrinsic(IntrinsicId::MailboxSend, 2);
      caller.loadCell();
      caller.log(2);
      caller.request(service, operation);
      caller.log(3);
    },
  });
}

struct Outcome {
  VmExecResult result;
  uint64_t units = 0;
};

// Runs the program in slices. A request the service leaves pending is answered
// after a few drives, each of which must do nothing.
Outcome drive(const ModuleImage& module, const Services& services, ScriptedService& service,
              uint64_t budget, bool polls) {
  DrivenProgram driven(module, services.host);
  auto& session = *driven.session;
  Outcome outcome;
  for (int drives = 0; drives < 1'000'000; ++drives) {
    const auto report = session.drive(budget);
    outcome.units += report.stepsUsed;
    if (report.state == VmDriveState::Exited) {
      outcome.result = *session.driveResult();
      return outcome;
    }
    if (polls)
      outcome.units += session.poll().stepsUsed;
    if (report.state != VmDriveState::Blocked)
      continue;
    const auto call = service.takePending();
    if (!call)
      continue;
    for (int idle = 0; idle < 3; ++idle) {
      const auto held = idle == 1 ? session.poll() : session.drive(budget);
      CHECK(held.state == VmDriveState::Blocked);
      CHECK(held.stepsUsed == 0);
    }
    REQUIRE(call->respond({0, 0, 0, 0}));
  }
  FAIL("the drive did not end");
  return outcome;
}

const auto answersInside = [](std::shared_ptr<ServiceCall> call) { call->respond({0, 0, 0, 0}); };

} // namespace

// spec: VM-FIBER-013(1), VM-FIBER-013(2), VM-FIBER-013(3), VM-FIBER-013(4), VM-FIBER-006(6), HOST-STEP-004(2)
TEST_CASE("a late answer gives the order and the units of an answer inside the call") {
  const auto module = busyProgram(ServiceKind::Clock, kNowMs);
  for (const auto& [budget, polls] : {std::pair<uint64_t, bool>{1, false}, {5, false}, {1000, false}, {5, true}}) {
    INFO(budget);
    Services inside, late;
    inside.clock->handler = answersInside;
    const auto expected = drive(module, inside, *inside.clock, budget, polls);
    const auto actual = drive(module, late, *late.clock, budget, polls);
    for (const auto& outcome : {expected, actual}) {
      INFO(outcome.result.trapMsg);
      REQUIRE_FALSE(outcome.result.trapped);
      CHECK(outcome.result.value == 1234567);
    }
    CHECK(actual.units == expected.units);
  }
}

// spec: VM-FIBER-013(1), CONTRACT-SERVICE-004(15), VM-FIBER-001(2)
TEST_CASE("other fibers run while a waiting operation is pending") {
  const auto module = busyProgram(ServiceKind::Console, kReadLine);
  Services services;
  const auto outcome = drive(module, services, *services.console, 5, false);
  INFO(outcome.result.trapMsg);
  REQUIRE_FALSE(outcome.result.trapped);
  CHECK(outcome.result.value == 1245673);
}

// spec: HOST-STEP-004(1), HOST-STEP-004(2), VM-FIBER-013(2)
TEST_CASE("a hold reports its own deadline and never another fiber's timer") {
  for (const int32_t deadline : {0, 40}) {
    INFO(deadline);
    Services services;
    DrivenProgram driven(program([](Script& main) {
      main.call(0, kFirst);
      main.call(1, kSecond);
      main.on(IntrinsicId::FiberAwait, kSecond);
    }, {
      [](Script& timer) {
        timer.timer(20);
        timer.fail(); // Due before the hold ends, and still behind its caller.
      },
      [=](Script& caller) {
        caller.untyped = true;
        emitServiceRequest(caller.code, ServiceKind::Clock, kNowMs, deadline);
        caller.code.emitMov(1, 0);
        caller.intrinsic(IntrinsicId::ResultError, 1);
        caller.code.emitMov(6, 0);
        caller.loadCell();
        caller.code.emitStField(kCell, kDigits, 6);
        // End the run with a trap of its own if the hold ended at its deadline.
        caller.code.emitI32Const(3, service_result::kDeadlineExceeded);
        caller.code.emitI32Ne(3, 6, 3);
        const auto other = caller.code.newLabel();
        caller.code.emitBrTrue(3, other);
        caller.code.emitLdField(0, 3, 0);
        caller.code.bind(other);
      },
    }), services.host);
    auto& session = *driven.session;
    auto report = session.drive(1000);
    if (deadline == 0) {
      CHECK(report.state == VmDriveState::Blocked);
      CHECK(report.deadlineMs == -1);
      services.clock->pending.clear();
      continue;
    }
    CHECK(report.state == VmDriveState::Idle);
    CHECK(report.deadlineMs > 20);
    CHECK(report.deadlineMs <= deadline);
    while (report.state == VmDriveState::Idle)
      report = session.drive(1000);
    REQUIRE(report.state == VmDriveState::Exited);
    CHECK(session.driveResult()->code == TrapCode::NullDeref);
    CHECK(services.clock->cancelled.size() == 1);
    services.clock->pending.clear();
  }
}

namespace {

// Three requests in an active finally. Each must give its expected error code.
ModuleImage cleanup(ServiceKind service, int32_t operation, std::vector<int32_t> codes) {
  return program([=](Script& main) {
    main.untyped = true;
    const auto done = main.code.newLabel(), wrong = main.code.newLabel();
    main.code.emitEnterFinally(done);
    for (const auto expected : codes) {
      emitServiceRequest(main.code, service, operation);
      main.code.emitMov(1, 0);
      main.intrinsic(IntrinsicId::ResultError, 1);
      main.code.emitI32Const(3, expected);
      main.code.emitI32Ne(3, 0, 3);
      main.code.emitBrTrue(3, wrong);
    }
    main.code.emitEndFinally();
    main.code.bind(wrong);
    main.fail();
    main.code.bind(done);
  }, {});
}

} // namespace

// spec: HOST-NATIVE-004(2), HOST-NATIVE-004(4), VM-FIBER-008(1)
TEST_CASE("shutdown ends a request pending in a finally, and a second one ends what cleanup asks for later") {
  constexpr auto kEnded = service_result::kCancelled;
  for (const bool waits : {false, true}) {
    for (const bool limited : {false, true}) {
      for (const bool again : {false, true}) {
        INFO(waits);
        INFO(limited);
        INFO(again);
        Services services;
        auto& service = waits ? *services.console : *services.clock;
        auto config = grantedConfig();
        config.shutdown = std::make_shared<ShutdownSignal>();
        if (limited)
          config.stepShare = metering::ExecutionShare::root(100'000, 100'000);
        DrivenProgram driven(
            cleanup(waits ? ServiceKind::Console : ServiceKind::Clock, waits ? kReadLine : kNowMs,
                    again ? std::vector<int32_t>{kEnded, kEnded, kEnded} : std::vector<int32_t>{kEnded, 0, 0}),
            services.host, config);
        auto& session = *driven.session;
        REQUIRE(session.drive(1000).state == VmDriveState::Blocked);
        REQUIRE(service.requests == 1);

        config.shutdown->request();
        REQUIRE(session.drive(1000).state == VmDriveState::Blocked);
        CHECK(service.cancelled.size() == 1);
        CHECK(service.requests == 2);
        CHECK(session.drive(1000).state == VmDriveState::Blocked);
        service.takePending(); // The one that ended.

        if (again) {
          config.shutdown->request();
          REQUIRE(session.drive(1000).state == VmDriveState::Exited);
          CHECK(service.cancelled.size() == 2);
          CHECK(service.requests == 2); // The third was refused.
        } else {
          service.handler = answersInside;
          const auto second = service.takePending();
          REQUIRE(second);
          REQUIRE(second->respond({0, 0, 0, 0}));
          REQUIRE(session.drive(1000).state == VmDriveState::Exited);
          CHECK(service.cancelled.size() == 1);
          CHECK(service.requests == 3);
        }
        const auto* result = session.driveResult();
        INFO(result->trapMsg);
        CHECK(result->cancelled);
        CHECK_FALSE(result->trapped);
        service.pending.clear();
      }
    }
  }
}

} // namespace caldril::vm
