#pragma once

// Module state (// VM-EXEC-016): IntrinsicId::ModuleState reads the
// executing module's state object in this isolate; IntrinsicId::ModuleStatePublish
// is how the module's initializer publishes it, once per isolate.

#include "intrinsic_handler.h"
#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/memory/handles.h"

namespace caldril::vm::intrinsics {

// spec: VM-EXEC-016(4) — the state of the module whose
// code is running (a stamped instance's is its template's module), or a trap
// before that module's initializer has published it in this isolate.
class ModuleStateHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  Step execute() override {
    if (!v.requireArgs(0)) trap(TrapCode::InvalidCallArgs, "invalid module state args");
    const auto& states = v.isolate.moduleStates().states;
    const auto moduleIndex = c.frame.moduleIndex;
    if (moduleIndex >= states.size() || states[moduleIndex] == 0)
      trap(TrapCode::InvalidIntrinsic, "module state is read before its module's initializer published it");
    if (!v.setResult(states[moduleIndex])) trap(TrapCode::InvalidReg, "invalid result register");
    return Step::Continue;
  }
};

// spec: VM-EXEC-016(5) — only while the module's own
// initializer runs, once, and only an instance of exactly the module's state
// class; the published handle is the result.
class ModuleStatePublishHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  Step execute() override {
    if (!v.requireArgs(1)) trap(TrapCode::InvalidCallArgs, "invalid module state publish args");
    auto& table = v.isolate.moduleStates();
    const auto moduleIndex = c.frame.moduleIndex;
    if (table.activeModule < 0 || static_cast<uint32_t>(table.activeModule) != moduleIndex)
      trap(TrapCode::InvalidIntrinsic, "module state is published only by its module's running initializer");
    if (moduleIndex >= table.states.size() || table.states[moduleIndex] != 0)
      trap(TrapCode::InvalidIntrinsic, "module state is already published");
    const auto expected = moduleIndex < v.program.modules.size()
        ? v.program.modules[moduleIndex].moduleStateTypeId : 0u;
    const auto value = v.arg(0);
    uint32_t index = 0;
    HandleError handleError{};
    IMemoryManager::ObjectView object{};
    if (expected == 0 || value == 0 || !parseObjectHandle(value, index, handleError) ||
        !v.memory.tryGetObject(index, object) || object.typeId != expected)
      trap(TrapCode::TypeMismatch, "module state must be an instance of the module's state class");
    table.states[moduleIndex] = value;
    if (!v.setResult(value)) trap(TrapCode::InvalidReg, "invalid result register");
    return Step::Continue;
  }
};

} // namespace caldril::vm::intrinsics
