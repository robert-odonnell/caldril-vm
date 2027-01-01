#pragma once

#include "runtime/vm/opcodes/call_conversion.h"

#include "runtime/vm/opcodes/opcode_handler.h"
#include "runtime/vm/closure_call_sites.h"
#include "runtime/vm/error_codes.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/intrinsic_dispatch.generated.h"
#include "runtime/vm/isolate/bootstrap_transfer.h"
#include "runtime/vm/isolate/spawn_manifest.h"
#include "runtime/vm/natives/natives.h"
#include <array>
#include <atomic>
#include <cstring>
#include <limits>

namespace caldril::vm::opcodes {

using namespace caldril::vm::intrinsics;

inline void copyArgumentToLocal(CallFrame& next,
                                const CallFrame& callerFrame,
                                uint16_t localIndex,
                                std::size_t regIndex,
                                uint32_t instructionPc) {
  if (regIndex >= callerFrame.regs.size() || localIndex >= next.locals.size())
    throw TrapException(instructionPc, TrapCode::InvalidCallArgs,
                        "invalid call args");
  next.locals[localIndex] = callerFrame.regs[regIndex];
}

// A resolved call owns no frame storage. Counted drives use the same plan
// for the charge and for dispatch.
struct CallPlan {
  const VmFunction* callee = nullptr;
  FuncRef target{};
  std::optional<int32_t> interfaceReceiver;
  uint16_t resultRegister = 0;
  uint16_t argumentBase = 1;
  const LoadedProgram::ClosurePlan* adaptation = nullptr;
};

class CallOpcodeHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  virtual CallPlan resolve(const DecodedInst& inst, uint32_t pc) = 0;

  Step execute(const DecodedInst& inst, uint32_t pc) final {
    auto plan = resolve(inst, pc);
    if (isIndirectWindow(inst.op)) {
      plan.argumentBase = inst.a;
      plan.resultRegister = inst.b;
    }
    return enter(plan, pc);
  }

  Step enter(const CallPlan& call, uint32_t pc) {
    const auto& callee = *call.callee;
    frame.returnPc = frame.pc;
    CallFrame next{};
    next.moduleIndex = call.target.moduleIndex;
    next.funcId = call.target.funcIndex;
    next.returnPc = frame.pc;
    next.resultRegister = call.resultRegister;
    // VM-EXEC-013: account for the prospective frame before pushing it.
    initializeFrameStorage(fiber, next, callee, ctx.memory, static_cast<uint32_t>(fiber.stack.size() + 1));
    if (call.interfaceReceiver) {
      next.locals[0] = *call.interfaceReceiver;
      for (uint16_t i = 1; i < callee.argCount; ++i)
        copyArgumentToLocal(next, frame, i, static_cast<std::size_t>(call.argumentBase) + i, pc);
    } else {
      // spec: VM-EXEC-017(4). A missing argument has no caller register.
      const auto supplied = callee.argCount - (call.adaptation ? call.adaptation->omitted : 0);
      for (uint16_t i = 0; i < callee.argCount; ++i) {
        metering::visitGraphNode();
        if (i >= supplied) {
          next.locals[i] = {};
          continue;
        }
        copyArgumentToLocal(next, frame, i, static_cast<std::size_t>(call.argumentBase) + i, pc);
      }
    }
    // spec: VM-EXEC-017(6). No collection until all converted locals
    // have a frame. The caller still owns every input during allocation.
    if (const auto* plan = call.adaptation) {
      next.resultConversion = plan->result;
      for (const auto& input : plan->inputs) {
        if (input.local >= callee.argCount)
          trap(pc, TrapCode::InvalidCallArgs, "invalid adapted parameter");
        auto& cell = next.locals[input.local];
        cell = convertCallCell(ctx.program, ctx.memory, input.conversion, cell, pc);
      }
    }
    fiber.stack.push_back(std::move(next));
    if (call.adaptation && !call.adaptation->inputs.empty())
      ctx.memory.maybeCollect(ctx.buildRoots);
    return Step::Continue;
  }

protected:
  // The resolved site of an indirect call, once the frame holds its window. The
  // site's argument count includes the receiver or the closure.
  template <typename Site>
  const Site& checkedSite(const Site* site, const DecodedInst& inst, uint32_t pc) {
    if (!site || site->argumentCount == 0 ||
        static_cast<std::size_t>(inst.a) + site->argumentCount > frame.regs.size())
      trap(pc, TrapCode::InvalidCallArgs, "invalid indirect call window");
    if (inst.b != kNoCallResult && inst.b >= frame.regs.size())
      trap(pc, TrapCode::InvalidReg, "invalid indirect call result register");
    return *site;
  }

  CallPlan directCall(const VmFunction& callee, FuncRef target,
                      const DecodedInst& inst, uint32_t pc) {
    CallPlan plan{&callee, target, {}};
    if (inst.op == Op::CALL_WINDOW || inst.op == Op::CALL_IMPORT_WINDOW) {
      plan.argumentBase = inst.b;
      plan.resultRegister = inst.c;
    }
    if (callee.argCount > callee.localCount)
      trap(pc, TrapCode::InvalidCallArgs, "invalid callee locals");
    if (static_cast<std::size_t>(plan.argumentBase) + callee.argCount > frame.regs.size())
      trap(pc, TrapCode::InvalidCallArgs, "invalid call args");
    if (plan.resultRegister != kNoCallResult && plan.resultRegister >= frame.regs.size())
      trap(pc, TrapCode::InvalidReg, "invalid call result register");
    return plan;
  }
};

// Call Operations

class CallHandler : public CallOpcodeHandler {
public:
  using CallOpcodeHandler::CallOpcodeHandler;
  
  CallPlan resolve(const DecodedInst& inst, uint32_t instPc) override {
      const auto funcId = inst.a;
      if (funcId >= currentModule.functions.size())
        trap(instPc, TrapCode::InvalidFunction,
                    "invalid function f" + std::to_string(funcId));
      const auto& callee = currentModule.functions[funcId];
      return directCall(callee, {frame.moduleIndex, funcId}, inst, instPc);
  }
};

class CallClosureHandler : public CallOpcodeHandler {
public:
  using CallOpcodeHandler::CallOpcodeHandler;
  
  CallPlan resolve(const DecodedInst& inst, uint32_t instPc) override {
      const auto& site = checkedSite(findClosureSite(fn, instPc), inst, instPc);

      HandleError err{};
      uint32_t closureHandle = 0;
      if (!parseObjectHandle(cellI32(frame.regs[inst.a]), closureHandle, err))
        trap(instPc, err.code, err.reason);

      IMemoryManager::ObjectView obj{};
      if (!ctx.memory.tryGetObject(closureHandle, obj))
        trap(instPc, TrapCode::InvalidHandle, "invalid object handle");

      if (obj.typeId >= ctx.program.closureFuncs.size())
        trap(instPc, TrapCode::InvalidFunction, "invalid closure type");
      // spec: VM-EXEC-017 — every site names its signature
      // (VM-LOAD-015(1)) and calls only a closure callable through its
      // function type.
      const auto exposed = obj.typeId < ctx.program.closureExposedTypeIds.size()
          ? ctx.program.closureExposedTypeIds[obj.typeId] : 0;
      if (!closureCallAgrees(ctx.program, site.functionTypeId, exposed))
        trap(instPc, TrapCode::TypeMismatch,
             closureCallMismatch(ctx.program, site.functionTypeId, exposed));
      const auto target = ctx.program.closureFuncs[obj.typeId];
      if (target.moduleIndex == std::numeric_limits<uint16_t>::max() ||
          target.moduleIndex >= ctx.program.modules.size()) {
        trap(instPc, TrapCode::InvalidFunction, "invalid closure target");
      }
      const auto* targetModule = ctx.program.modules[target.moduleIndex].image;
      if (!targetModule || target.funcIndex >= targetModule->functions.size()) {
        trap(instPc, TrapCode::InvalidFunction, "invalid closure target");
      }

      const auto& callee = targetModule->functions[target.funcIndex];
      if (callee.argCount > callee.localCount)
        trap(instPc, TrapCode::InvalidCallArgs, "invalid callee locals");
      // spec: VM-EXEC-017(4), VM-EXEC-006(3) — the site
      // passes a closure that takes fewer parameters the first of its
      // arguments, its environment first.
      CallPlan call{&callee, target, {}};
      if (site.functionTypeId != exposed) {
        const auto key = (uint64_t{site.functionTypeId} << 32) | exposed;
        const auto plan = ctx.program.closurePlans.find(key);
        if (plan != ctx.program.closurePlans.end()) {
          if (inst.op != Op::CALL_ADAPTED)
            trap(instPc, TrapCode::TypeMismatch, "closure needs an adapted call");
          call.adaptation = &plan->second;
        }
      }
      const auto missing = call.adaptation ? call.adaptation->omitted : 0;
      if (missing >= callee.argCount || (missing ? site.argumentCount != callee.argCount - missing
                                                 : site.argumentCount < callee.argCount))
        trap(instPc, TrapCode::InvalidCallArgs, "invalid closure args");
      return call;
  }
};

class CallImportHandler : public CallOpcodeHandler {
public:
  using CallOpcodeHandler::CallOpcodeHandler;
  
  CallPlan resolve(const DecodedInst& inst, uint32_t instPc) override {
      const auto importIndex = inst.a;
      if (frame.moduleIndex >= ctx.program.modules.size())
        trap(instPc, TrapCode::InvalidFunction, "invalid module index");
      const auto& loaded = ctx.program.modules[frame.moduleIndex];
      if (importIndex >= loaded.resolvedFuncImports.size())
        trap(instPc, TrapCode::InvalidFunction, "invalid import index");
      const auto target = loaded.resolvedFuncImports[importIndex];
      if (target.moduleIndex >= ctx.program.modules.size())
        trap(instPc, TrapCode::InvalidFunction, "invalid import target");
      const auto* targetModule = ctx.program.modules[target.moduleIndex].image;
      if (!targetModule || target.funcIndex >= targetModule->functions.size())
        trap(instPc, TrapCode::InvalidFunction, "invalid import function");
      const auto& callee = targetModule->functions[target.funcIndex];
      return directCall(callee, target, inst, instPc);
  }
};

// Spawn a closure in a new isolate: r0 <- spawn(r1 closure, r2 argument
// bytes, r3 grant manifest). The spawner needs the Spawn grant (VM-CAP-007);
// the manifest names the child's grants and budget (VM-CAP-003, VM-CAP-006).
// r0 receives the child's handle: a capability binding in the spawner's
// authority table (VM-ISO-010).
class IsolateSpawnOpcodeHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;

  // spec: VM-ISO-004(3), VM-ISO-005(1), VM-ISO-005(2)
  Step execute(
      const DecodedInst&,
      uint32_t instPc) override {
    if (frame.regs.size() < 4)
      trap(instPc, TrapCode::InvalidCallArgs, "isolate spawn requires r0..r3");
    if (!ctx.isolates)
      trap(instPc, TrapCode::InvalidHandle, "isolate registry is unavailable");

    if ((ctx.isolate.ambientRights(ServiceKind::Spawn) &
         service_rights::kInvoke) == 0) {
      trap(instPc, TrapCode::GrantMissing,
           "isolate spawn: isolate holds no spawn grant");
    }
    SpawnManifest manifest;
    {
      IMemoryManager::ArrayView items{};
      HandleError arrayError{};
      if (!getArrayView(&ctx.memory, cellI32(frame.regs[3]), items, arrayError) ||
          !items.items) {
        trap(instPc, TrapCode::InvalidCallArgs,
             "isolate spawn: grant manifest is not an array");
      }
      const auto* heldNatives = &ctx.host.nativeGrants.named();
      if (ctx.isolate.id() == kRootIsolateId)
        heldNatives = ctx.host.natives ? &ctx.host.natives->grants : nullptr;
      SpawnManifestError manifestError{};
      if (!resolveSpawnManifest(
              ctx.isolate, *items.items, manifest, manifestError, heldNatives)) {
        trap(instPc, manifestError.code, std::move(manifestError.reason));
      }
    }

    // The handle is minted once the child is ready; a table that cannot hold
    // it refuses the spawn before the child exists.
    if (!ctx.isolate.authority().hasRoom())
      trap(instPc, TrapCode::BudgetExhausted,
           "isolate spawn: authority table is full");

    ByteVec bootstrap;
    BootstrapTransferError transferError{};
    if (!encodeIsolateBootstrap(
            ctx.memory,
            ctx.program,
            ctx.isolate.authority(),
            cellI32(frame.regs[1]),
            cellI32(frame.regs[2]),
            bootstrap,
            transferError)) {
      trap(instPc, transferError.code, std::move(transferError.reason));
    }

    IsolateConfig config;
    config.program = &ctx.program;
    config.isolates = ctx.isolates;
    config.spawner = ctx.isolate.id();
    config.services = ctx.host.services;
    config.grants = std::move(manifest.grants);
    config.natives = ctx.host.natives;
    config.nativeMachine = ctx.host.nativeMachine;
    config.nativeCalls = ctx.host.nativeCalls;
    config.nativeGrants = std::move(manifest.nativeGrants);
    if (auto* random = ctx.isolate.random())
      config.randomSeed = random->nextSeed();
    // One host answer governs the whole execution: a child runs wherever its
    // parent was given to run.
    config.contexts = ctx.isolate.executionContexts();

    // The child counts against the spawner's isolate budget until it exits;
    // the child returns that charge itself, so it outlives the spawner.
    const auto& parentBudget = ctx.isolate.budget();
    if (parentBudget && !parentBudget->charge(BudgetResource::Isolates, 1))
      trap(instPc, TrapCode::BudgetExhausted,
           "isolate spawn: isolate budget exhausted");
    const auto releaseCharge = [&parentBudget] {
      if (parentBudget)
        parentBudget->release(BudgetResource::Isolates, 1);
    };

    IsolateId isolateId = kInvalidIsolateId;
    try {
      config.budget = std::make_shared<Budget>(parentBudget, manifest.budget);
      const auto& allowance = ctx.isolate.unitAllowance();
      config.unitAllowance = allowance;
      if (manifest.units >= 0) {
        config.unitAllowance = std::make_shared<metering::UnitAllowance>(manifest.units, allowance);
        config.ownsUnitAllowance = true;
      }
      isolateId = ctx.isolates->createBootstrapIsolate(
          config, std::move(bootstrap), ctx.countedDrive || ctx.isolate.stepShare() || allowance);
    } catch (const TrapException&) {
      releaseCharge();
      throw;
    } catch (const std::exception& exception) {
      releaseCharge();
      trap(
          instPc,
          TrapCode::InvalidTransfer,
          std::string("failed to start isolate bootstrap: ") +
              exception.what());
    }
    if (isolateId == kInvalidIsolateId) {
      releaseCharge();
      trap(instPc, TrapCode::InvalidHandle, "failed to create isolate");
    }

    metering::allocated();
    fiber.pendingIsolateSpawn = isolateId;
    const auto isolate = ctx.isolates->get(isolateId);
    if (isolate && isolate->isReady()) {
      frame.regs[0] = issueHandle(instPc, *isolate);
      fiber.pendingIsolateSpawn = kInvalidIsolateId;
      return Step::Continue;
    }
    return block(instPc, isolateId);
  }

  // spec: VM-ISO-005(1), VM-ISO-005(2)
  Step complete(uint32_t instPc) {
    const auto isolate = ctx.isolates->get(fiber.pendingIsolateSpawn);
    if (!isolate) {
      fiber.pendingIsolateSpawn = kInvalidIsolateId;
      trap(instPc, TrapCode::InvalidHandle, "pending isolate is unavailable");
    }
    if (isolate->isReady()) {
      frame.regs[0] = issueHandle(instPc, *isolate);
      fiber.pendingIsolateSpawn = kInvalidIsolateId;
      return Step::Continue;
    }
    if (isolate->isDone()) {
      const auto exit = isolate->exit();
      fiber.pendingIsolateSpawn = kInvalidIsolateId;
      trap(
          instPc,
          exit.code == TrapCode::None ? TrapCode::InvalidTransfer : exit.code,
          exit.trapMessage.empty()
              ? "isolate bootstrap failed"
              : exit.trapMessage);
    }
    return block(instPc, isolate->id());
  }

private:
  // spec: VM-ISO-010(2) — spawn returns a binding minted in the
  // spawner's own authority table, never the child's identifier. Another
  // fiber may have filled the table while this one was parked; a child whose
  // handle cannot be issued could never be joined or cancelled, so it is
  // cancelled here.
  int32_t issueHandle(uint32_t instPc, Isolate& child) {
    metering::visitGraphNode();
    const auto handle = ctx.isolate.authority().mint(
        CapabilityTarget::supervised(child.id()), cap_rights::kIsolateAll);
    if (!handle) {
      child.requestCancel();
      fiber.pendingIsolateSpawn = kInvalidIsolateId;
      trap(instPc, TrapCode::BudgetExhausted,
           "isolate spawn: authority table is full");
    }
    return *handle;
  }

  Step block(
      uint32_t instPc,
      IsolateId isolateId) {
    fiber.status = FiberStatus::Blocked;
    fiber.blockedPc = instPc;
    fiber.blockedOnIsolate = isolateId;
    fiber.waitKind = FiberWaitKind::IsolateReady;
    fiber.holdsTurn = true; // VM-FIBER-013(1), VM-ISO-004(3)
    fiber.parkedOperation = ParkedOperation{instPc, IsolateReadyCompletion{}};
    ++fiber.waitGeneration;
    driveResult.stop = FiberStop::Blocked;
    return Step::Stop;
  }
};

class CallIntrinsicHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  Step execute(const DecodedInst& inst, uint32_t instPc) override {
      const auto id = inst.a;
      const auto argCount = inst.b;
      
      // Validate arguments
      if (isRetiredIntrinsicId(id))
        trap(instPc, TrapCode::InvalidIntrinsic, "retired intrinsic " + std::to_string(id));
      const auto expectedArgCount = intrinsicArgumentCountFromId(id);
      if (!expectedArgCount)
        trap(instPc, TrapCode::InvalidIntrinsic, "invalid intrinsic");
      if (argCount != *expectedArgCount)
        trap(instPc, TrapCode::InvalidCallArgs, "invalid intrinsic args");
      if (frame.regs.size() <= static_cast<std::size_t>(argCount)) {
        trap(instPc, TrapCode::InvalidCallArgs, "invalid intrinsic args");
      }
      
      return withContext(id, argCount, instPc, [&](auto& v, auto& c) {
        return dispatchIntrinsic(static_cast<IntrinsicId>(id), v, c);
      });
  }

  template<class Complete>
  Step withContext(uint16_t id, uint16_t argCount,
                   uint32_t instPc, Complete complete) {
      IntrinsicArgs call{};
      call.id = id;
      call.argCount = argCount;
      call.instPc = instPc;
      call.regs = frame.regs.data();
      call.regCount = frame.regs.size();
      
      ValueContext v{
        call,
        ctx.program,
        currentModule,
        fn,
        ctx.memory,
        ctx.host,
        ctx.isolate,
        ctx.isolates,
        ctx.buildRoots,
        frame.regs.data(),
        frame.regs.size(),
      };
      
      auto finishFn = [this](int32_t value) {
        return finish(value);
      };
      auto faultFn = [this](VmExecResult result) {
        return fault(result);
      };
      
      ControlContext c{
        driveResult,
        fiber,
        frame,
        currentModule,
        fn,
        instPc,
        finishFn,
        faultFn,
        unwindCtx,
        ctx.fibers,
        ctx.cancelSlots,
        ctx.runQueue,
      };
      
      return complete(v, c);
  }

};

class CallIfaceHandler : public CallOpcodeHandler {
public:
  using CallOpcodeHandler::CallOpcodeHandler;
  
  CallPlan resolve(const DecodedInst& inst, uint32_t instPc) override {
      const auto& site = checkedSite(findReceiverSite(fn, instPc), inst, instPc);
      const auto ifaceReg = inst.a;
      const auto flags = inst.c;
      const auto ifaceMethodSlot = inst.uimm;

      if (flags == 1)
        return resolveRawReceiver(site, ifaceReg, ifaceMethodSlot, instPc);
      if (flags != 0)
        trap(instPc, TrapCode::InvalidIntrinsic, "call_iface flags must be 0 or 1");

      HandleError err{};
      uint32_t ifaceBoxHandle = 0;
      if (!parseObjectHandle(cellI32(frame.regs[ifaceReg]), ifaceBoxHandle, err))
        trap(instPc, err.code, err.reason);

      IMemoryManager::ObjectView ifaceBox{};
      if (!ctx.memory.tryGetObject(ifaceBoxHandle, ifaceBox))
        trap(instPc, TrapCode::InvalidHandle, "invalid iface box handle");
      if (ifaceBox.typeId != kIfaceBoxTypeId)
        trap(instPc, TrapCode::TypeMismatch, "not an iface box");
      if (!ifaceBox.fields || ifaceBox.fields->size() < 2)
        trap(instPc, TrapCode::InvalidHandle, "invalid iface box fields");

      const auto& ifaceBoxLayout = ctx.program.ifaceBoxLayout;
      const auto targetObjHandleValue = (*ifaceBox.fields)[ifaceBoxLayout.payloadSlot(IfaceBoxLayout::TargetObjSlot)];
      const auto itableIndex = (*ifaceBox.fields)[ifaceBoxLayout.payloadSlot(IfaceBoxLayout::ItableIndexSlot)];
      if (itableIndex < 0)
        trap(instPc, TrapCode::InvalidIntrinsic, "invalid itable index");

      HandleError targetErr{};
      uint32_t targetObjHandle = 0;
      if (!parseObjectHandle(targetObjHandleValue, targetObjHandle, targetErr))
        trap(instPc, targetErr.code, targetErr.reason);

      IMemoryManager::ObjectView targetObj{};
      if (!ctx.memory.tryGetObject(targetObjHandle, targetObj))
        trap(instPc, TrapCode::InvalidHandle, "invalid target object handle");
      return resolveMethod(site, ifaceMethodSlot, targetObj.typeId,
                      static_cast<std::size_t>(itableIndex), targetObjHandleValue, instPc);
  }

private:
  // spec: VM-EXEC-015 — flags 1: the receiver is the raw handle (a box is
  // unwrapped and its index ignored); the interface is the site's, resolved
  // at load from its evidence. Nothing is allocated, and
  // every trap comes before a frame is pushed.
  CallPlan resolveRawReceiver(const VmFunction::ReceiverSite& site, uint16_t receiverReg,
                                                   uint32_t ifaceMethodSlot, uint32_t instPc) {
    auto receiverValue = cellI32(frame.regs[receiverReg]);
    HandleError err{};
    uint32_t handle = 0;
    if (!parseObjectHandle(receiverValue, handle, err))
      trap(instPc, err.code, err.reason);
    IMemoryManager::ObjectView receiver{};
    if (!ctx.memory.tryGetObject(handle, receiver))
      trap(instPc, TrapCode::InvalidHandle, "invalid object handle");

    if (receiver.typeId == kIfaceBoxTypeId) {
      const auto& boxLayout = ctx.program.ifaceBoxLayout;
      if (!receiver.fields || receiver.fields->size() < boxLayout.totalSlots())
        trap(instPc, TrapCode::InvalidHandle, "invalid iface box fields");
      receiverValue = (*receiver.fields)[boxLayout.payloadSlot(IfaceBoxLayout::TargetObjSlot)];
      if (!parseObjectHandle(receiverValue, handle, err))
        trap(instPc, err.code, err.reason);
      if (!ctx.memory.tryGetObject(handle, receiver))
        trap(instPc, TrapCode::InvalidHandle, "invalid interface target object");
    }

    if (runtimeTypeKind(ctx.program, receiver.typeId) != RuntimeTypeKind::Class)
      trap(instPc, TrapCode::TypeMismatch, "interface call receiver is not a class instance");

    std::size_t interfaceIndex = 0;
    if (!tryFindInterfaceDispatch(ctx.program, receiver.typeId, site.receiverTypeId, interfaceIndex)) {
      auto name = [&](uint32_t typeId) {
        const auto* descriptor = runtimeTypeDescriptor(ctx.program, typeId);
        return descriptor ? descriptor->displayName : "#" + std::to_string(typeId);
      };
      trap(instPc, TrapCode::TypeMismatch,
           "class `" + name(receiver.typeId) + "` does not implement interface `" +
               name(site.receiverTypeId) + "`");
    }
    return resolveMethod(site, ifaceMethodSlot, receiver.typeId, interfaceIndex, receiverValue, instPc);
  }

  // The slot of the class's itable entry, then the frame: local 0 is the
  // class instance, and arguments 1 to argc - 1 are copied as for every call.
  CallPlan resolveMethod(const VmFunction::ReceiverSite& site, uint32_t ifaceMethodSlot,
                                         uint32_t targetObjTypedId, std::size_t itableIndex,
                                         int32_t targetObjHandleValue, uint32_t instPc) {
      if (targetObjTypedId >= ctx.program.classVtables.size())
        trap(instPc, TrapCode::TypeMismatch, "object type has no vtable/itable");

      const auto& classVtables = ctx.program.classVtables[targetObjTypedId];
      if (itableIndex >= classVtables.itableOffsets.size())
        trap(instPc, TrapCode::InvalidIntrinsic, "invalid itable index for class");

      const auto& itableEntry = classVtables.itableOffsets[itableIndex];
      // A boxed interface receiver names an itable itself. The call uses the
      // method signature verified for the interface named at the site.
      if (itableEntry.ifaceTypeId != site.receiverTypeId)
        trap(instPc, TrapCode::TypeMismatch, "interface receiver does not match the call site");
      if (ifaceMethodSlot >= itableEntry.methodCount)
        trap(instPc, TrapCode::InvalidIntrinsic, "invalid iface method slot");

      const auto methodTableIndex = static_cast<std::size_t>(itableEntry.itableIndex + ifaceMethodSlot);
      if (methodTableIndex >= classVtables.itableMethods.size())
        trap(instPc, TrapCode::InvalidIntrinsic, "invalid itable method index");

      const auto target = classVtables.itableMethods[methodTableIndex];
      if (target.moduleIndex >= ctx.program.modules.size())
        trap(instPc, TrapCode::InvalidFunction, "invalid target module");
      const auto* targetModule = ctx.program.modules[target.moduleIndex].image;
      if (!targetModule || target.funcIndex >= targetModule->functions.size())
        trap(instPc, TrapCode::InvalidFunction, "invalid target function");

      const auto& callee = targetModule->functions[target.funcIndex];
      if (callee.argCount != site.argumentCount)
        trap(instPc, TrapCode::InvalidCallArgs, "arg count mismatch");
      if (callee.argCount > callee.localCount)
        trap(instPc, TrapCode::InvalidCallArgs, "invalid callee locals");

      return {&callee, target, targetObjHandleValue, 0};
  }
};

class CallVirtHandler : public CallOpcodeHandler {
public:
  using CallOpcodeHandler::CallOpcodeHandler;
  
  CallPlan resolve(const DecodedInst& inst, uint32_t instPc) override {
      const auto& site = checkedSite(findReceiverSite(fn, instPc), inst, instPc);
      const auto objReg = inst.a;
      const auto flags = inst.c;
      const auto vtableSlot = inst.uimm;

      if (flags > 1)
        trap(instPc, TrapCode::InvalidIntrinsic,
                    "call_virt flags must be 0 or 1");

      HandleError err{};
      uint32_t objHandle = 0;
      if (!parseObjectHandle(cellI32(frame.regs[objReg]), objHandle, err))
        trap(instPc, err.code, err.reason);

      IMemoryManager::ObjectView obj{};
      if (!ctx.memory.tryGetObject(objHandle, obj))
        trap(instPc, TrapCode::InvalidHandle, "invalid object handle");
      if (obj.typeId >= ctx.program.classVtables.size())
        trap(instPc, TrapCode::TypeMismatch, "object type has no vtable");

      FuncRef target{};
      if (flags == 1) {
        // spec: VM-GEN-011(6) — a generic virtual site: the receiver's
        // class's implementation, stamped at load.
        if (vtableSlot >= ctx.program.genericVirtualSites.size())
          trap(instPc, TrapCode::InvalidIntrinsic, "invalid generic virtual site");
        const auto* found = findGenericVirtualTarget(ctx.program.genericVirtualSites[vtableSlot], obj.typeId);
        if (found == nullptr)
          trap(instPc, TrapCode::TypeMismatch, "class has no implementation at the generic virtual site");
        target = *found;
      } else {
        if (!classAssignableTo(ctx.program, obj.typeId, site.receiverTypeId))
          trap(instPc, TrapCode::TypeMismatch, "call_virt receiver is not an instance of the dispatch class");
        const auto& classVtables = ctx.program.classVtables[obj.typeId];
        if (vtableSlot >= classVtables.vtable.size())
          trap(instPc, TrapCode::InvalidIntrinsic, "invalid vtable slot");
        target = classVtables.vtable[vtableSlot];
      }
      if (target.moduleIndex >= ctx.program.modules.size())
        trap(instPc, TrapCode::InvalidFunction, "invalid target module");
      const auto* targetModule = ctx.program.modules[target.moduleIndex].image;
      if (!targetModule || target.funcIndex >= targetModule->functions.size())
        trap(instPc, TrapCode::InvalidFunction, "invalid target function");

      const auto& callee = targetModule->functions[target.funcIndex];
      if (callee.argCount != site.argumentCount)
        trap(instPc, TrapCode::InvalidCallArgs, "arg count mismatch");
      if (callee.argCount > callee.localCount)
        trap(instPc, TrapCode::InvalidCallArgs, "invalid callee locals");

      return {&callee, target, {}};
  }
};

} // namespace caldril::vm::opcodes
