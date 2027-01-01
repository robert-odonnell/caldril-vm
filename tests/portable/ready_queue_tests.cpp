// The two classes of the ready queue (VM-FIBER-001). Every job runs before the
// next task: a job continues work the program's own completions made ready, and
// a task is new work, a yield, or something from outside. The suite runs in the
// native build and, under Node, in the WebAssembly build
// (eng/build-wasm.sh --test), straight and in small slices.
//
// A program's result spells the order in which its segments ran
// (support/fiber_script.h).

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "runtime/vm/isolate/authority_table.h"
#include "runtime/vm/isolate/budget.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/shutdown.h"
#include "support/fiber_script.h"

namespace caldril::vm {
using namespace test;
namespace {

constexpr int32_t kReadLine = 4, kArgsCount = 1;

// Waits for `fiber`, and then for the fiber at kSecond.
void joinBoth(Script& main, uint16_t fiber) {
  main.on(IntrinsicId::FiberAwait, fiber);
  main.on(IntrinsicId::FiberAwait, kSecond);
}

// Logs 1, takes `turns` turns, logs 2: a chain of jobs with nothing from outside in it.
void chain(Script& script, int32_t turns = 3) {
  script.log(1);
  for (int32_t index = 0; index < turns; ++index)
    script.turn();
  script.log(2);
}

// A console whose readLine stays pending until the program's request to the
// args service answers it. So the read ends at a point the program fixes.
VmHost consoleAnsweredByArgs() {
  VmHost host;
  host.services = std::make_shared<ServiceDirectory>();
  auto console = std::make_shared<ScriptedService>();
  auto args = std::make_shared<ScriptedService>();
  args->handler = [console](std::shared_ptr<ServiceCall> call) {
    const auto read = console->takePending();
    REQUIRE(read);
    REQUIRE(read->respond({0, 0, 0, 0}));
    REQUIRE(call->respond({0, 0, 0, 0}));
  };
  addReservedService(*host.services, ServiceKind::Console, console);
  addReservedService(*host.services, ServiceKind::Args, args);
  return host;
}

const Part readsALine = [](Script& reader) {
  reader.request(ServiceKind::Console, kReadLine);
  reader.log(3);
};

} // namespace

// spec: VM-FIBER-001(2), VM-FIBER-005(2), VM-FIBER-006(3)
TEST_CASE("a fiber's own completions wake jobs, which run before a spawned task") {
  SUBCASE("a join") {
    requireOrder(program([](Script& main) {
      main.spawn(0, kFirst);
      main.spawn(1, kSecond);
      main.on(IntrinsicId::FiberAwait, kFirst);
      main.log(2);
      main.on(IntrinsicId::FiberAwait, kSecond);
    }, {logs(1), logs(3)}), 123);
  }
  SUBCASE("a reaction on a finished fiber") {
    requireOrder(program([](Script& main) {
      main.call(0, kFirst);
      main.spawn(1, kSecond);
      main.react(2, kFirst, 8);
      main.log(2);
      joinBoth(main, 8);
    }, {logs(1), logs(4), logs(3)}), 1234);
  }
  SUBCASE("a settled completion") {
    // The capability takes a register of its own kind, so the settling body is untyped.
    requireOrder(program([](Script& main) {
      main.untyped = true;
      main.code.emitUnary(Op::FIBER_PENDING, 6, 8);
      main.react(0, 6, 9);
      main.spawn(1, kSecond);
      main.log(1);
      main.code.emitTernary(Op::FIBER_CLAIM, 3, 6, 8);
      main.code.emitUnary(Op::FIBER_FULFILL, 6, 8);
      joinBoth(main, 9);
    }, {logs(2), logs(3)}), 123);
  }
}

// spec: VM-DIAG-003(6)
TEST_CASE("stepping resumes the same fiber until it gives way, and reading it writes nothing") {
  const auto module = program([](Script& main) {
    main.spawn(0, kFirst);
    main.spawn(1, kSecond);
    main.log(1);
    main.log(2);
    main.yield();
    main.log(5);
    joinBoth(main, kFirst);
  }, {logs(3), logs(4)});
  const auto expected = run(module);
  REQUIRE_FALSE(expected.trapped);
  CHECK(expected.value == 12345);

  std::vector<ModuleImage> images{module};
  LoadedProgram loaded;
  REQUIRE(loadProgram(images, loaded, nullptr));
  auto session = VmSession::create(loaded, FuncRef{0, static_cast<uint16_t>(module.functions.size() - 1)},
                                   grantedConfig());
  for (int steps = 0;; ++steps) {
    REQUIRE(steps < 10000);
    VmStepInfo info;
    const auto kind = session.step(info);
    if (kind == VmStepKind::Finished)
      break;
    REQUIRE(kind != VmStepKind::Trapped);
    REQUIRE(kind != VmStepKind::Faulted);
    for (uint32_t reg = 0; reg != 10; ++reg) {
      VmSlotValue slot;
      session.slot(0, VmSlotKind::Register, reg, slot);
    }
  }
  CHECK(session.run().value == expected.value);
}

// spec: VM-FIBER-005(6), VM-FIBER-001(2)
TEST_CASE("a turn goes behind the ready jobs and ahead of every task") {
  requireOrder(program([](Script& main) {
    main.spawn(1, kSecond);
    main.call(0, kFirst);
    main.log(2);
    main.turn();
    main.log(4);
    joinBoth(main, kFirst);
  }, {
    [](Script& body) {
      body.log(1);
      body.turn();
      body.log(3);
      body.turn();
      body.log(5);
    },
    logs(6),
  }), 123456);
}

// spec: VM-FIBER-001(2), VM-FIBER-006(1)
TEST_CASE("a yield lets the ready jobs and the tasks already queued go first") {
  requireOrder(program([](Script& main) {
    main.call(0, kFirst);
    main.spawn(1, kSecond);
    main.log(2);
    main.yield();
    main.log(5);
    main.on(IntrinsicId::FiberAwait, kSecond);
  }, {
    [](Script& body) {
      body.log(1);
      body.turn();
      body.log(3);
    },
    logs(4),
  }), 12345);
}

// spec: VM-FIBER-007(1), VM-FIBER-001(2)
TEST_CASE("a cancelled fiber resumes as a task") {
  auto module = program([](Script& main) {
    main.untyped = true;
    main.intrinsic(IntrinsicId::FiberCancelSourceNew, 0);
    main.code.emitMov(8, 0);
    main.closure(0);
    main.code.emitMov(9, kCell);
    main.code.emitMov(1, kClosure);
    main.code.emitMov(2, 8);
    main.intrinsic(IntrinsicId::FiberSpawnWithCancel, 2);
    main.code.emitMov(kCell, 9);
    main.code.emitMov(kFirst, 0);
    main.start(kFirst);
    main.spawn(1, kSecond);
    main.on(IntrinsicId::FiberCancel, 8);
    main.log(1);
    main.turn();
    main.log(2);
    joinBoth(main, kFirst);
  }, {
    [](Script& sleeper) {
      sleeper.timer(1'000'000);
      sleeper.log(4);
    },
    logs(3),
  });
  auto& sleeper = module.functions[0];
  sleeper.argCount = sleeper.localCount = 2;
  sleeper.localTypes.push_back(VmValueType::I32);
  requireOrder(module, 1234);
}

// spec: VM-FIBER-002(1), VM-FIBER-009(4), VM-FIBER-012(2)
TEST_CASE("nothing from outside runs before a ready job") {
  SUBCASE("a due timer") {
    requireOrder(program([](Script& main) {
      main.call(0, kFirst);
      chain(main);
      main.on(IntrinsicId::FiberAwait, kFirst);
    }, {[](Script& timer) {
      timer.timer(0);
      timer.log(3);
    }}), 123);
  }
  SUBCASE("each due timer's jobs run before the next timer") {
    const auto timer = [](int32_t digit) {
      return [=](Script& body) {
        body.timer(-1);
        body.log(digit);
        body.turn();
        body.log(digit + 1);
      };
    };
    requireOrder(program([](Script& main) {
      main.call(0, kFirst);
      main.call(1, kSecond);
      joinBoth(main, kFirst);
    }, {timer(1), timer(3)}), 1234);
  }
  SUBCASE("a console line that arrives during the chain") {
    requireOrder(program([](Script& main) {
      main.call(0, kFirst);
      main.call(1, kSecond);
      chain(main);
      main.on(IntrinsicId::FiberAwait, kFirst);
    }, {
      readsALine,
      [](Script& answers) { answers.request(ServiceKind::Args, kArgsCount); },
    }), 123, consoleAnsweredByArgs);
  }
  SUBCASE("a message that arrives during the chain") {
    requireOrder(program([](Script& main) {
      main.code.emitI32Const(1, 1);
      main.intrinsic(IntrinsicId::MailboxCreate, 1);
      main.code.emitStField(kCell, kPublished, 0);
      main.call(0, kFirst);
      main.turn();  // the receiver waits now, and main no longer behind it (VM-FIBER-006(6))
      main.call(1, kSecond);
      chain(main);
      main.on(IntrinsicId::FiberAwait, kFirst);
    }, {
      [](Script& receiver) {
        receiver.untyped = true;
        receiver.turn();
        receiver.code.emitLdField(6, kCell, kPublished);
        receiver.on(IntrinsicId::MailboxReceive, 6);
        receiver.log(3);
      },
      [](Script& sender) {
        sender.untyped = true;
        sender.code.emitLdField(6, kCell, kPublished);
        sender.code.emitSomeBytes();
        sender.code.emitMov(2, 0);
        sender.code.emitMov(1, 6);
        sender.intrinsic(IntrinsicId::MailboxSend, 2);
      },
    }), 123);
  }
}

// spec: VM-FIBER-002(1), VM-FIBER-001(2)
TEST_CASE("an isolate that ends during a chain of jobs wakes its joiner after them") {
  auto module = program([](Script& main) {
    main.call(0, kFirst);
    main.turn();
    chain(main, 400);
    main.on(IntrinsicId::FiberAwait, kFirst);
    // An isolate's entry gives bytes, so it checks the order itself.
    const auto wrong = main.code.newLabel();
    main.code.emitLdField(3, kCell, kDigits);
    main.code.emitI32Const(4, 123);
    main.code.emitI32Ne(3, 3, 4);
    main.code.emitBrTrue(3, wrong);
    main.code.emitLdLocal(0, 0);
    main.code.emitRet(0);
    main.code.bind(wrong);
    main.fail();
  }, {
    [](Script& joiner) {
      joiner.untyped = true;
      joiner.turn();
      joiner.code.emitI32Const(1, 1 << AuthorityTable::kGenerationBits);
      joiner.intrinsic(IntrinsicId::IsolateJoin, 1);
      joiner.log(3);
    },
    // The child isolate's entry: it gives its argument.
    [](Script& child) {
      child.code.emitLdLocal(0, 0);
      child.code.emitRet(0);
    },
  }, 1);
  module.functions.back().regTypes.clear();
  module.functions.back().localTypes.clear();
  {
    BytecodeBuilder echo;
    echo.emitLdLocal(0, 0);
    echo.emitRet(0);
    module.functions[1] = buildFunction("child", 1, 1, echo, 1);
  }

  std::vector<ModuleImage> images{module};
  LoadedProgram loaded;
  std::string error;
  REQUIRE_MESSAGE(loadProgram(images, loaded, &error), error);
  auto registry = std::make_shared<IsolateRegistry>();
  const auto start = [&](uint32_t function) {
    IsolateConfig config;
    config.program = &loaded;
    config.entryModuleIdx = 0;
    config.entryFuncId = function;
    config.isolates = registry;
    config.contexts = makeMachineDrivenExecutionContexts();
    config.budget = std::make_shared<Budget>(nullptr, BudgetLimits{});
    return registry->get(registry->createStartedIsolate(config, ByteVec{{7}}));
  };
  const auto drive = [](Isolate& isolate, uint64_t budget) {
    uint64_t used = 0;
    const auto kind = isolate.driveSlice(budget, used);
    if (kind == VmStepKind::Finished || kind == VmStepKind::Faulted || kind == VmStepKind::Trapped)
      isolate.endMachineDrive();
    return kind;
  };

  const auto child = start(1), parent = start(2);
  REQUIRE(child);
  REQUIRE(parent);
  const auto handle = parent->authority().mint(CapabilityTarget::supervised(child->id()), cap_rights::kIsolateAll);
  REQUIRE(handle == 1 << AuthorityTable::kGenerationBits);
  REQUIRE(parent->beginMachineDrive());
  // Into the chain, past the joiner's stop, and well short of its 400 turns.
  for (int slice = 0; slice < 30; ++slice)
    REQUIRE(drive(*parent, 10) != VmStepKind::Blocked);
  REQUIRE(child->beginMachineDrive());
  while (!child->isDone())
    drive(*child, 1000);
  REQUIRE_FALSE(parent->isDone());
  for (int slice = 0; slice < 10'000 && !parent->isDone(); ++slice)
    drive(*parent, 10);
  REQUIRE(parent->isDone());
  INFO(parent->exit().trapMessage);
  CHECK(parent->exit().ok);
  registry->shutdown();
}

// spec: VM-FIBER-001(2), VM-FIBER-006(1)
TEST_CASE("a yielding loop and a chain of spawns never hold off a timer") {
  const auto setsTheFlag = [](Script& timer) {
    timer.timer(1);
    timer.code.emitI32Const(3, 1);
    timer.code.emitStField(kCell, kPublished, 3);
  };
  SUBCASE("yields") {
    requireOrder(program([](Script& main) {
      main.call(0, kFirst);
      const auto loop = main.code.newLabel(), done = main.code.newLabel();
      main.code.bind(loop);
      main.code.emitLdField(3, kCell, kPublished);
      main.code.emitBrTrue(3, done);
      main.yield();
      main.code.emitBr(loop);
      main.code.bind(done);
      main.log(1);
    }, {setsTheFlag}), 1);
  }
  SUBCASE("spawns") {
    requireOrder(program([](Script& main) {
      main.call(0, kFirst);
      main.spawn(1, kSecond);
      main.on(IntrinsicId::FiberAwait, kFirst);
      main.log(1);
    }, {setsTheFlag, [](Script& link) {
      const auto done = link.code.newLabel();
      link.code.emitLdField(3, kCell, kPublished);
      link.code.emitBrTrue(3, done);
      // Its own closure, which main's store holds: this fiber's store ends with it.
      link.code.emitMov(1, kClosure);
      link.intrinsic(IntrinsicId::FiberSpawn, 1);
      link.code.bind(done);
    }}), 1);
  }
}

// spec: VM-FIBER-001(3)
TEST_CASE("a task stopped by its step budget resumes before the jobs it queued") {
  requireOrder(program([](Script& main) {
    main.call(0, kFirst);
    main.spawn(1, kSecond);
    main.code.emitStField(kCell, kPublished, kFirst);
    main.on(IntrinsicId::FiberAwait, kSecond);
    main.log(4);
  }, {
    [](Script&) {},
    [](Script& task) {
      task.code.emitLdField(kFirst, kCell, kPublished);
      task.react(2, kFirst, kSecond);
      task.log(1);
      task.log(2);
      task.on(IntrinsicId::FiberAwait, kSecond); // Its store holds the job's closure.
    },
    logs(3),
  }), 1234);
}

namespace {

// Two chains that never end: one fiber's turns, and reactions that each start the
// next. A due timer beside them reads a field of null, so it would end the run if it ran.
std::vector<ModuleImage> endlessChains() {
  const Part timer = [](Script& body) {
    body.timer(0);
    body.code.emitI32Const(kClosure, 0);
    body.code.emitLdField(3, kClosure, 0);
  };
  const Part turns = [](Script& body) {
    const auto loop = body.code.newLabel();
    body.code.bind(loop);
    body.turn();
    body.code.emitBr(loop);
  };
  const Part reacts = [](Script& body) {
    body.code.emitLdField(kFirst, kCell, kPublished);
    // Its own closure, which main's store holds: this fiber's store ends with it.
    body.code.emitTernary(Op::FIBER_REACT, kSecond, kFirst, kClosure);
  };
  std::vector<ModuleImage> modules;
  for (const auto& link : {turns, reacts})
    modules.push_back(program([](Script& main) {
      main.call(0, kFirst);
      main.call(2, kFirst);
      main.code.emitStField(kCell, kPublished, kFirst);
      main.react(1, kFirst, kSecond);
    }, {timer, link, [](Script&) {}}));
  return modules;
}

} // namespace

// spec: VM-FIBER-001(4), HOST-STEP-002(6)
TEST_CASE("an instruction limit ends an endless chain of jobs") {
  for (const auto& module : endlessChains()) {
    const auto limited = [] {
      auto config = grantedConfig();
      config.stepShare = metering::ExecutionShare::root(5000, 5000);
      return config;
    };
    const auto entry = static_cast<uint16_t>(module.functions.size() - 1);
    const auto straight = exec(module, entry, limited());
    INFO(straight.trapMsg);
    REQUIRE(straight.trapped);
    CHECK(straight.code == TrapCode::BudgetExhausted);

    // A stepped root whose credit is spent hands the drive back instead.
    DrivenProgram driven(module, {}, limited());
    int drives = 0;
    auto state = VmDriveState::Runnable;
    while (state == VmDriveState::Runnable) {
      REQUIRE(++drives < 5000);
      state = driven.session->drive(7).state;
    }
    CHECK(state == VmDriveState::Exhausted);
  }
}

// spec: VM-FIBER-001(4), VM-FIBER-002(1), VM-FIBER-008(1)
TEST_CASE("cancellation from outside ends an endless chain of jobs") {
  for (const auto& module : endlessChains()) {
    auto config = grantedConfig();
    config.shutdown = std::make_shared<ShutdownSignal>();
    uint64_t steps = 0;
    VmHost host;
    host.trace = [&](const VmStepInfo&) {
      if (++steps == 2000)
        config.shutdown->request();
    };
    const auto straight = exec(module, static_cast<uint16_t>(module.functions.size() - 1), config, host);
    CHECK(straight.cancelled);
    CHECK_FALSE(straight.trapped);
    // One turn of the chain at most separates two looks at the request.
    CHECK(steps < 2100);

    config.shutdown = std::make_shared<ShutdownSignal>();
    DrivenProgram driven(module, {}, config);
    for (int drives = 0; drives < 500; ++drives)
      REQUIRE(driven.session->drive(3).state == VmDriveState::Runnable);
    config.shutdown->request();
    int drives = 0;
    while (driven.session->drive(3).state != VmDriveState::Exited)
      REQUIRE(++drives < 100);
    CHECK(driven.session->driveResult()->cancelled);
  }
}

// spec: VM-FIBER-002(1), HOST-STEP-002(5)
TEST_CASE("a poll delivers a finished request while jobs wait, and its fiber keeps its place") {
  auto console = std::make_shared<ScriptedService>();
  VmHost host;
  host.services = std::make_shared<ServiceDirectory>();
  addReservedService(*host.services, ServiceKind::Console, console);
  DrivenProgram driven(program([](Script& main) {
    main.call(0, kFirst);
    main.spawn(1, kSecond);
    chain(main, 200);
    joinBoth(main, kFirst);
  }, {
    [](Script& reader) {
      reader.request(ServiceKind::Console, kReadLine);
      reader.log(4);
    },
    logs(3),
  }), host);
  auto& session = *driven.session;
  while (!console->requests)
    REQUIRE(session.drive(5).state == VmDriveState::Runnable);
  for (int drives = 0; drives < 20; ++drives)
    REQUIRE(session.drive(5).state == VmDriveState::Runnable);
  CHECK(session.poll().stepsUsed == 0);

  const auto read = console->takePending();
  REQUIRE(read);
  REQUIRE(read->respond({0, 0, 0, 0}));
  const auto delivery = session.poll();
  CHECK(delivery.state == VmDriveState::Runnable);
  CHECK(delivery.stepsUsed > 0);
  CHECK(session.poll().stepsUsed == 0);

  // The chain, the task queued before the answer came, then the reader.
  const auto result = driven.finish(5);
  INFO(result.trapMsg);
  REQUIRE_FALSE(result.trapped);
  CHECK(result.value == 1234);
}

} // namespace caldril::vm
