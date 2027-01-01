#pragma once
// CALL_NATIVE: a direct call of a host native bound at load.

#include <exception>
#include <new>
#include <optional>
#include <string>

#include "runtime/vm/isolate/isolate.h"
#include "runtime/vm/isolate/isolate_types.h"
#include "runtime/vm/natives/natives.h"
#include "runtime/vm/natives/native_ancestry.h"
#include "runtime/vm/opcodes/opcode_handler.h"

namespace caldril::vm::opcodes {

class CallNativeHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;

  // spec: VM-NATIVE-004(1), VM-NATIVE-003(1), VM-NATIVE-003(2), VM-NATIVE-003(3)
  Step execute(const DecodedInst& inst, uint32_t instPc) override try {
    const auto importIndex = inst.a;
    const auto argCount = inst.b;
    const auto* natives = ctx.program.natives.get();
    if (!natives || frame.moduleIndex >= natives->byImport.size() ||
        importIndex >= natives->byImport[frame.moduleIndex].size() ||
        natives->byImport[frame.moduleIndex][importIndex].binding < 0) {
      trap(instPc, TrapCode::InvalidFunction, "unbound native");
    }
    const auto& import = natives->byImport[frame.moduleIndex][importIndex];
    const auto& binding = natives->bindings[static_cast<std::size_t>(import.binding)];
    // spec: VM-NATIVE-004(1)
    if (ctx.isolate.id() != kRootIsolateId) {
      if (!ctx.host.nativeGrants.permits(binding.libraryIndex, import.rights))
        trap(instPc, TrapCode::GrantMissing, binding.label + ": isolate lacks the native grant" +
                                               (binding.library ? " for '" + binding.library->name + "'" : ""));
    }
    if (binding.library && binding.library->isolateOpen &&
        (!ctx.host.nativeInstances || !ctx.host.nativeInstances->get(binding.libraryIndex)))
      trap(instPc, TrapCode::GrantMissing, binding.label + ": isolate has no library instance");
    if (argCount != binding.arity || frame.regs.size() <= argCount)
      trap(instPc, TrapCode::InvalidCallArgs, "invalid native args");
    if ((binding.flags & (kNativeCreate | kNativeStatic)) == 0) {
      uint32_t receiver = 0;
      HandleError error{};
      IMemoryManager::ObjectView object{};
      const auto* expected = binding.parameterTypes.empty()
          ? nullptr : natives->type(binding.parameterTypes.front());
      if (!parseObjectHandle(cellI32(frame.regs[1]), receiver, error) ||
          !ctx.memory.tryGetObject(receiver, object) ||
          object.typeId != kHostObjectTypeId || !object.fields ||
          object.fields->size() < HostObjectLayout::Slots || !expected ||
          static_cast<uint32_t>((*object.fields)[HostObjectLayout::LibrarySlot]) != binding.libraryIndex ||
          !nativeInterfaceIs(ctx.program,
              static_cast<uint32_t>((*object.fields)[HostObjectLayout::InterfaceSlot]),
              expected->runtimeTypeId))
        trap(instPc, TrapCode::TypeMismatch, "native receiver does not implement the method interface");
    }
    if (!ctx.host.nativeCalls || !ctx.host.natives ||
        binding.index >= ctx.host.natives->implementations.size())
      trap(instPc, TrapCode::InvalidFunction, "unbound native implementation");
    const auto& implementation = ctx.host.natives->implementations[binding.index];

    ctx.memory.allocationBudget()->nativeCall();
    const NativeAncestry ancestry(fiber);
    NativeCallState call{ctx.program, *natives, binding, ctx.memory,
                         frame.regs.data(), frame.regs.size(), ctx.host.nativeMachine,
                         ctx.isolate.id(), 0, false, {}, ancestry};
    call.host = &ctx.host;
    int status = 0;
    try {
      status = invokeNative(implementation, *ctx.host.nativeCalls, call);
    // spec: CONTRACT-NATIVES-004(1)
    // A builder has already trapped. A later callback exception cannot
    // replace it or allocate a diagnostic for a second failure.
    } catch (TrapException& failure) {
      if (failure.code == TrapCode::FloatingPointEnvironment)
        trap(instPc, failure.code, std::move(failure.reason));
      if (!call.allocationFailed && !call.pendingTrap)
        call.pendingTrap = std::move(failure);
    } catch (const std::bad_alloc&) {
      if (!call.allocationFailed && !call.pendingTrap)
        throw;
    } catch (const std::exception& failure) {
      status = -1;
      if (!call.allocationFailed && !call.pendingTrap)
        call.failure = std::string("the host threw: ") + failure.what();
    } catch (...) {
      status = -1;
      if (!call.allocationFailed && !call.pendingTrap)
        call.failure = "the host threw";
    }
    if (call.allocationFailed)
      return allocationTrap("allocation failed while building a native result");
    if (call.pendingTrap)
      trap(instPc, call.pendingTrap->code, std::move(call.pendingTrap->reason));
    if (status != 0 && call.failureMessageAllocationFailed)
      return allocationTrap("native failed", TrapCode::NativeFailed);
    if (status != 0)
      trap(instPc, TrapCode::NativeFailed,
           binding.label + ": " + (call.failure.empty() ? "failed" : call.failure));
    const auto* result = natives->type(binding.resultType);
    if (!call.returned && (!result || result->kind != NativeTypeKind::Void))
      trap(instPc, TrapCode::NativeFailed, binding.label + ": returned no value");
    // spec: CONTRACT-NATIVES-004(10)
    if (call.returned && !native_values::referenceFits(call, binding.resultType, call.result))
      trap(instPc, TrapCode::TypeMismatch, binding.label + ": the host returned a value that is not of the declared type" +
                                               (result && !result->name.empty() ? " '" + result->name + "'" : ""));
    if (call.returned && !binding.returnsStringArray)
      native_values::validateResultStringGraph(call);
    frame.regs[0] = call.result;
    // spec: VM-GC-003(6)
    try {
      ctx.memory.maybeCollect(ctx.buildRoots);
    } catch (const std::bad_alloc&) {
      return allocationTrap("allocation failed during native return collection");
    }
    return Step::Continue;
  } catch (const std::bad_alloc&) {
    return allocationTrap("allocation failed during native dispatch");
  }

private:
  Step allocationTrap(std::string_view reason,
                      TrapCode code = TrapCode::BudgetExhausted) const {
    fiber.discardPendingThrow();
    driveResult = FiberRunResult::allocationTrap(reason, code);
    return Step::Stop;
  }
};

}  // namespace caldril::vm::opcodes
