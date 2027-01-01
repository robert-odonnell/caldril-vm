// The handoff and the turn-taking await (VM-FIBER-006(6), VM-FIBER-005(5)). A
// language's async call spawns its body's fiber and hands it the caller's turn,
// so the body runs up to its first stop before the call returns. The suite runs
// in the native build and, under Node, in the WebAssembly build
// (eng/build-wasm.sh --test), so both machines are held to the same orders,
// through the straight run and through the budgeted drive (VM-FIBER-001(3)).
//
// A program's result spells the order in which its segments ran
// (support/fiber_script.h).

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "runtime/vm/shutdown.h"
#include "support/fiber_script.h"
#include "support/scheduler_fixture.h"
#include "support/frame_cells.h"

namespace caldril::vm {
using namespace test;
namespace {

// main queues body 1 (9), calls body 0, logs 2 when the call returns, then
// waits for both.
ModuleImage callBesideAQueuedFiber(const Part& body) {
  return program([](Script& main) {
    main.spawn(1, kSecond);
    main.code.emitStField(kCell, kPublished, kSecond);
    main.call(0, kFirst);
    main.log(2);
    main.on(IntrinsicId::FiberAwait, kSecond);
    main.on(IntrinsicId::FiberAwait, kFirst);
    main.log(4);
  }, {body, logs(9)});
}

} // namespace

// spec: VM-FIBER-006(6), VM-FIBER-001(2), VM-FIBER-001(3)
TEST_CASE("a handoff runs the started fiber to its first stop and then its caller") {
  SUBCASE("finish") { requireOrder(callBesideAQueuedFiber(logs(1)), 1294); }
  SUBCASE("yield") {
    requireOrder(callBesideAQueuedFiber([](Script& body) {
      body.log(1);
      body.yield();
      body.log(3);
    }), 12934);
  }
  SUBCASE("join of an unfinished fiber") {
    requireOrder(callBesideAQueuedFiber([](Script& body) {
      body.log(1);
      body.code.emitLdField(kFirst, kCell, kPublished);
      body.on(IntrinsicId::FiberAwait, kFirst);
      body.log(3);
    }), 12934);
  }
  SUBCASE("timer") {
    requireOrder(callBesideAQueuedFiber([](Script& body) {
      body.log(1);
      body.code.emitI32Const(1, 20);
      body.intrinsic(IntrinsicId::TimerWait, 1);
      body.log(3);
    }), 12934);
  }
}

// spec: VM-FIBER-006(6)
TEST_CASE("nested handoffs return in the order of the call stack") {
  requireOrder(program([](Script& main) {
    main.spawn(3, kSecond);
    main.call(0, kFirst);
    main.log(6);
    main.on(IntrinsicId::FiberAwait, kFirst);
  }, {
    [](Script& f) {
      f.log(1);
      f.call(1, kFirst);
      f.log(5);
      f.on(IntrinsicId::FiberAwait, kFirst);
      f.log(9);
    },
    [](Script& g) {
      g.log(2);
      g.call(2, kFirst);
      g.log(4);
      g.on(IntrinsicId::FiberAwait, kFirst);
      g.log(8);
    },
    [](Script& h) {
      h.log(3);
      h.yield();
      h.log(7);
    },
    [](Script&) {},
  }), 123456789);
}

// spec: VM-FIBER-006(6)
TEST_CASE("a started fiber that waits for a message keeps its callers waiting, and the others run") {
  const auto makeMailbox = [](Script& main) {
    main.code.emitI32Const(1, 2);
    main.intrinsic(IntrinsicId::MailboxCreate, 1);
    main.code.emitStField(kCell, kPublished, 0);
  };
  const auto receive = [](Script& receiver) {
    receiver.code.emitLdField(6, kCell, kPublished);
    receiver.on(IntrinsicId::MailboxReceive, 6);
    receiver.loadCell();
  };
  const Part send = [](Script& sender) {
    sender.untyped = true;
    sender.log(2);
    sender.code.emitLdField(6, kCell, kPublished);
    sender.code.emitSomeBytes();
    sender.code.emitMov(2, 0);
    sender.code.emitMov(1, 6);
    sender.intrinsic(IntrinsicId::MailboxSend, 2);
  };
  SUBCASE("one caller") {
    requireOrder(program([&](Script& main) {
      makeMailbox(main);
      main.spawn(1, kSecond);
      main.call(0, kFirst);
      main.log(4);
      main.on(IntrinsicId::FiberAwait, kFirst);
    }, {[&](Script& receiver) {
      receiver.untyped = true;
      receiver.log(1);
      receive(receiver);
      receiver.log(3);
    }, send}), 1234);
  }
  SUBCASE("a caller of the caller, and a second wait") {
    requireOrder(program([&](Script& main) {
      makeMailbox(main);
      main.spawn(1, kSecond);
      main.spawn(1, kSecond);
      main.call(2, kFirst);
      main.log(5);
      main.on(IntrinsicId::FiberAwait, kFirst);
      main.log(7);
    }, {[&](Script& receiver) {
      receiver.untyped = true;
      receiver.log(1);
      receive(receiver);
      receive(receiver);
      receiver.log(3);
    }, send, [](Script& between) {
      between.call(0, kFirst);
      between.log(4);
      between.turn();
      between.log(6);
    }}), 12234567);
  }
  SUBCASE("a fiber that has given its turn back keeps nobody") {
    requireOrder(program([&](Script& main) {
      makeMailbox(main);
      main.call(0, kFirst);
      main.turn();
      main.log(4);
      main.call(1, kSecond);
      main.on(IntrinsicId::FiberAwait, kFirst);
    }, {[&](Script& receiver) {
      receiver.untyped = true;
      receiver.log(1);
      receiver.turn();
      receive(receiver);
      receiver.log(3);
    }, send}), 1423);
  }
}

// spec: VM-FIBER-006(3), VM-FIBER-006(6), VM-FIBER-009(1)
TEST_CASE("fibers woken during a handoff wait behind its caller") {
  SUBCASE("a reaction the started fiber's finish wakes") {
    requireOrder(program([](Script& main) {
      main.spawn(1, kSecond);
      main.spawn(0, kFirst);
      main.react(2, kFirst, 8);
      main.start(kFirst);
      main.log(2);
      main.on(IntrinsicId::FiberAwait, 8);
      main.log(4);
      main.on(IntrinsicId::FiberAwait, kSecond);
    }, {logs(1), logs(5), logs(3)}), 12345);
  }
  SUBCASE("a timer that expires while the started fiber runs") {
    requireOrder(program([](Script& main) {
      main.call(1, kSecond);
      main.call(0, kFirst);
      main.log(2);
      main.on(IntrinsicId::FiberAwait, kSecond);
      main.log(4);
    }, {
      logs(1),
      [](Script& timer) {
        timer.timer(0); // Due before the started fiber runs.
        timer.log(3);
      },
    }), 1234);
  }
}

// spec: VM-FIBER-006(6)
TEST_CASE("a handoff to anything but the caller's own unstarted fiber traps with the queue unchanged") {
  test::SchedulerFixture fixture;
  for (int32_t id = 1; id <= 5; ++id) {
    auto fiber = std::make_unique<Fiber>();
    fiber->id = id;
    fixture.fibers.push_back(std::move(fiber));
  }
  fixture.fibers[1]->startableBy = 0;
  fixture.fibers[2]->startableBy = 3; // Another fiber's child.
  fixture.fibers[4]->startableBy = 0; // Startable and finished: cancellation ran it first.
  fixture.fibers[4]->status = FiberStatus::Finished;
  fixture.fibers[5]->status = FiberStatus::Finished;
  fixture.queue = {1, 2, 3};
  auto target = 0;
  std::optional<FiberStop> valid;
  std::vector<int32_t> expected{1, 2, 3};
  SUBCASE("unstarted child") { target = 1; valid = FiberStop::Handoff; }
  SUBCASE("unstarted child behind others") {
    target = 1;
    fixture.queue = {2, 1, 3};
    valid = FiberStop::Handoff;
    expected = {1, 2, 3};
  }
  SUBCASE("child cancellation already unwound") { target = 4; valid = FiberStop::Finished; }
  SUBCASE("another fiber's child") { target = 2; }
  SUBCASE("a fiber that has run") { target = 3; }
  SUBCASE("a finished fiber") { target = 5; }
  SUBCASE("the caller itself") { target = 0; }
  SUBCASE("a negative id") { target = -1; }
  SUBCASE("an id past the table") { target = 6; }

  BytecodeBuilder code;
  code.emitI32Const(1, target);
  code.emitIntrinsic(static_cast<uint16_t>(IntrinsicId::FiberStart), 1);
  code.emitI32Const(0, 0);
  code.emitRet(0);
  fixture.module.functions[0] = test::buildFunction("caller", 2, 0, code);
  test::resizeCells(fixture.fibers[0]->stack.front().regs, 2);
  const auto result = fixture.runFiberOnly();
  CHECK(result.stop == valid.value_or(FiberStop::Trapped));
  if (!valid)
    CHECK(result.trap.code == TrapCode::InvalidIntrinsic);
  CHECK(fixture.queue.ids() == expected);
  if (target == 1)
    CHECK(fixture.fibers[1]->startableBy == -1);
}

// spec: VM-FIBER-006(6)
TEST_CASE("a fiber is started at most once and never after it has run") {
  const auto twice = program([](Script& main) {
    main.call(0, kFirst);
    main.start(kFirst);
  }, {[](Script& body) { body.yield(); }});
  const auto late = program([](Script& main) {
    main.spawn(0, kFirst);
    main.yield();
    main.start(kFirst);
  }, {[](Script& body) { body.yield(); body.yield(); }});
  for (const auto* module : {&twice, &late})
    for (const auto& result : everyDrive(*module)) {
      REQUIRE(result.trapped);
      CHECK(result.code == TrapCode::InvalidIntrinsic);
    }
}

// spec: VM-FIBER-006(6), VM-FIBER-005(5), VM-FIBER-011(1), VM-FIBER-011(2)
TEST_CASE("a fault before the first stop faults the started fiber and not its caller") {
  const Part fails = [](Script& body) {
    body.log(1);
    body.fail();
  };
  // Not a braced list: GCC 15 takes its temporary Part, which captures nothing, for uninitialized.
  const std::vector<Part> bodies(1, fails);
  const auto unobserved = program([](Script& main) {
    main.call(0, kFirst);
    main.log(2);
  }, bodies);
  for (const auto& result : everyDrive(unobserved)) {
    REQUIRE(result.trapped);
    CHECK(result.code == TrapCode::AssertFail);
    REQUIRE_FALSE(result.notes.empty());
    CHECK(result.notes[0].text == "fiber 1 faulted and was never joined");
  }

  // The caller runs on to its await, whose handler catches the fault.
  uint32_t start = 0, handler = 0;
  auto observed = program([&](Script& main) {
    main.call(0, kFirst);
    main.log(2);
    main.code.emitMov(1, kFirst);
    start = static_cast<uint32_t>(main.code.code().size());
    main.intrinsic(IntrinsicId::FiberAwaitTurn, 1);
    main.log(9);
    main.finish();
    handler = static_cast<uint32_t>(main.code.code().size());
    main.log(3);
  }, bodies);
  auto& entry = observed.functions.back();
  entry.tryRegions.push_back({start, handler, 0, 1});
  entry.handlers.push_back({VmFunction::HandlerKind::Catch, handler, static_cast<uint16_t>(TrapCode::AssertFail)});
  requireOrder(observed, 123);
}

// spec: VM-DIAG-007(4), VM-FIBER-006(6)
TEST_CASE("a hard trap before the first stop reports the calls that led to it") {
  const auto module = [](bool stopsFirst) {
    return program([](Script& main) {
      main.call(0, kFirst);
      main.on(IntrinsicId::FiberAwaitTurn, kFirst);
    }, {
      [](Script& outer) {
        outer.call(1, kFirst);
        outer.on(IntrinsicId::FiberAwaitTurn, kFirst);
      },
      [=](Script& inner) {
        if (stopsFirst)
          inner.yield();
        inner.code.emitI32Const(kClosure, 0);
        inner.code.emitLdField(3, kClosure, 0);
      },
    });
  };
  // Through the waiting callers before the first stop, and through the parked
  // awaits after it: the same three functions either way.
  for (const bool stopsFirst : {false, true}) {
    INFO(stopsFirst);
    for (const auto& result : everyDrive(module(stopsFirst))) {
      REQUIRE(result.trapped);
      CHECK(result.code == TrapCode::NullDeref);
      REQUIRE(result.asyncStack);
      std::vector<uint32_t> functions;
      for (const auto& frame : result.asyncStack->frames)
        functions.push_back(frame.funcId);
      CHECK(functions == std::vector<uint32_t>{1, 0, 2});
    }
  }
}

// spec: VM-FIBER-006(6), VM-FIBER-008(2)
TEST_CASE("cancellation between a handoff and its target's first instruction runs neither") {
  const auto module = program([](Script& main) {
    main.spawn(0, kFirst);
    main.start(kFirst);
    main.log(2);
  }, {logs(1)});
  auto config = grantedConfig();
  config.shutdown = std::make_shared<ShutdownSignal>();
  bool requested = false;
  size_t after = 0;
  VmHost host;
  host.trace = [&](const VmStepInfo& step) {
    after += requested;
    // main's second intrinsic call is the handoff.
    const auto& code = module.functions[step.funcId].code;
    if (!requested && step.funcId == 1 && code[step.pc] == static_cast<uint8_t>(Op::CALL_INTRINSIC) &&
        code[step.pc + 1] == static_cast<uint8_t>(IntrinsicId::FiberStart)) {
      config.shutdown->request();
      requested = true;
    }
  };
  const auto result = exec(module, 1, config, host);
  CHECK(requested);
  CHECK(result.cancelled);
  CHECK_FALSE(result.trapped);
  CHECK(after == 0);
}

// spec: VM-FIBER-005(5)
TEST_CASE("a turn-taking await lets every ready job go first and no task") {
  const auto awaiting = [](IntrinsicId id, bool finished) {
    return program([=](Script& main) {
      main.call(0, kFirst);
      main.spawn(1, kSecond);
      main.react(2, kFirst, 9);
      main.log(2);
      main.on(id, kFirst);
      main.code.emitMov(8, 0);
      main.log(4);
      main.code.emitLdField(3, kCell, kDigits);
      main.code.emitI32TimesTen(3, 4);
      main.code.emitI32Add(3, 3, 8); // The awaited result is the last digit.
      main.code.emitStField(kCell, kDigits, 3);
      main.on(IntrinsicId::FiberAwait, kSecond);
    }, {
      [=](Script& body) {
        body.log(1);
        if (!finished) {
          body.yield();
          body.log(6);
        }
        body.code.emitI32Const(0, 7);
        body.code.emitRet(0);
      },
      logs(3), // The task.
      logs(5), // The job.
    });
  };
  // A finished target: @fiber_await reads it at once, this await after a turn.
  requireOrder(awaiting(IntrinsicId::FiberAwait, true), 124753);
  requireOrder(awaiting(IntrinsicId::FiberAwaitTurn, true), 125473);
  // An unfinished target: both park, and take no turn beyond the wake.
  requireOrder(awaiting(IntrinsicId::FiberAwait, false), 1265473);
  requireOrder(awaiting(IntrinsicId::FiberAwaitTurn, false), 1265473);
}

// spec: VM-FIBER-005(5), VM-FIBER-005(4), VM-TRAP-008
TEST_CASE("a turn-taking await of a faulted fiber rethrows after its turn") {
  uint32_t start = 0, handler = 0;
  auto module = program([&](Script& main) {
    main.call(0, kFirst);
    main.react(1, kFirst, kSecond);
    main.log(2);
    main.code.emitMov(1, kFirst);
    start = static_cast<uint32_t>(main.code.code().size());
    main.intrinsic(IntrinsicId::FiberAwaitTurn, 1);
    main.finish();
    handler = static_cast<uint32_t>(main.code.code().size());
    main.log(4);
  }, {[](Script& body) { body.log(1); body.fail(); }, logs(3)});
  auto& entry = module.functions.back();
  entry.tryRegions.push_back({start, handler, 0, 1});
  entry.handlers.push_back({VmFunction::HandlerKind::Catch, handler, static_cast<uint16_t>(TrapCode::AssertFail)});
  requireOrder(module, 1234);

  // Unhandled, it reports the original raise site and then the await's.
  entry.handlers[0].catchCode = static_cast<uint16_t>(TrapCode::TypeMismatch);
  for (const auto& result : everyDrive(module)) {
    REQUIRE(result.trapped);
    CHECK(result.code == TrapCode::AssertFail);
    CHECK(result.notes.empty());
    REQUIRE(result.stack.size() == 2);
    CHECK(result.stack[0].funcName == "body0");
    CHECK(result.stack[1].funcName == "main");
    CHECK(result.stack[1].pc == start);
  }
}

} // namespace caldril::vm
