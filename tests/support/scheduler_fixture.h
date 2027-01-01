#pragma once

#include <doctest.h>
#include "runtime/vm/isolate/registry.h"
#include "runtime/vm/memory/gc_heap.h"
#include "runtime/vm/vm_interpreter.h"
#include "support/bytecode_builder.h"
#include "support/vm_test_helpers.h"
#include "support/frame_cells.h"

namespace caldril::vm::test {

struct SchedulerFixture {
  ModuleImage module;
  LoadedProgram program;
  GcMemoryManager memory{VmConfig{}};
  VmHost host;
  std::shared_ptr<IsolateRegistry> registry = std::make_shared<IsolateRegistry>();
  std::shared_ptr<Isolate> isolate;
  FiberTable fibers;
  std::vector<CancelSlot> cancelSlots{CancelSlot{}};
  ReadyQueue queue{0};

  SchedulerFixture() {
    BytecodeBuilder code;
    code.emitI32Const(0, 37);
    code.emitRet(0);
    module = test::buildModule({test::buildFunction("entry", 1, 0, code)}, 0);
    LoadedModule loaded;
    loaded.image = &module;
    program.modules.push_back(loaded);
    isolate = registry->get(registry->createIsolate());
    REQUIRE(isolate);
    REQUIRE(isolate->bindAuthority({}, nullptr));
    fibers.push_back(std::make_unique<Fiber>());
    CallFrame frame;
    resizeCells(frame.regs, 1);
    fibers[0]->stack.push_back(std::move(frame));
  }

  std::vector<int32_t> faults;

  FiberRunResult runFiberOnly() {
    InterpreterContext context{program, module, module.functions[0], memory,
        [] { return RootSetView{}; }, host, *isolate, registry, 0, nullptr, nullptr,
        fibers, cancelSlots, queue};
    context.schedulerFaults = &faults;
    return runFiber(*fibers[0], context);
  }

  VmExecResult runScheduler() {
    return runFiberScheduler(fibers, cancelSlots, queue, program, module, module.functions[0],
        memory, [] { return RootSetView{}; }, host, *isolate, registry);
  }
};

} // namespace caldril::vm::test
