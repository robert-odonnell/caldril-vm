#include "runtime/vm/image_codec.h"

#include "runtime/vm/vm_decode.h"
#include "runtime/vm/intrinsic_table.generated.h"

namespace caldril::vm {

const VmFunction& MachineImage::function(uint16_t module, uint16_t id) {
  require(module < s.program.modules.size(), "invalid frame module");
  const auto* image = s.program.modules[module].image;
  require(image && id < image->functions.size(), "invalid frame function");
  return image->functions[id];
}

void MachineImage::pc(const VmFunction& fn, uint32_t position, bool allowEnd) {
  if (allowEnd && position == fn.code.size()) return;
  auto& starts = boundaries[&fn];
  if (starts.empty()) {
    allocate(fn.code.size(), 1);
    starts.resize(fn.code.size());
    uint32_t offset = 0;
    while (offset < fn.code.size()) {
      starts[offset] = 1;
      DecodedInst inst{};
      DecodeError error{};
      require(decodeInst(fn.code, offset, inst, error), "invalid code in frame");
    }
  }
  require(position < starts.size() && starts[position], "invalid instruction boundary");
}

void MachineImage::asyncStack(std::shared_ptr<const VmAsyncTrapStack>& value) {
  bool present = value != nullptr;
  scalar(present);
  if (!present) return;
  VmAsyncTrapStack saved = reading() ? VmAsyncTrapStack{} : *value;
  scalar(saved.truncated);
  resize(saved.frames, maxRecords, 9);
  for (auto& item : saved.frames) {
    fields(item.moduleIndex, item.funcId, item.pc);
    optionalNumber(item.resumePc);
    auto& fn = function(item.moduleIndex, item.funcId);
    pc(fn, item.pc, true);
    if (item.resumePc) pc(fn, *item.resumePc, true);
  }
  if (reading()) value = std::make_shared<VmAsyncTrapStack>(std::move(saved));
}

void MachineImage::exception(VmException& ex) {
  fields(ex.kind, ex.raisedInAnotherFiber, ex.code, ex.payload, ex.throwPc, ex.throwModule,
         ex.throwFuncId, ex.throwFrameId, ex.throwSpan.source.value, ex.throwSpan.start, ex.throwSpan.end);
  require(ex.kind == VmExceptionKind::Throw, "isolate cancellation in progress");
  // Task faults can appear before the last heap table has been decoded.
  if (cellI32(ex.payload) > 0) exceptionRoots.push_back(cellI32(ex.payload));
  pc(function(ex.throwModule, ex.throwFuncId), ex.throwPc, true);
  bool present = ex.message != nullptr;
  scalar(present);
  if (present) {
    std::string text = reading() ? std::string{} : *ex.message;
    blob(text);
    if (reading()) ex.message = std::make_shared<std::string>(std::move(text));
  }
  asyncStack(ex.asyncStack);
  optionalNumber(ex.joined);
}

void MachineImage::report(std::shared_ptr<const VmExecResult>& value) {
  bool present = value != nullptr;
  scalar(present);
  if (!present) return;
  auto result = reading() ? VmExecResult{} : *value;
  require(!result.hasHostResult && !result.hostResultInstance && result.allocationFailure.empty(),
          "nonportable fault report");
  auto span = [this](SourceSpan& location) {
    fields(location.source.value, location.start, location.end);
  };
  auto item = [this, &span](VmStackFrame& frame) {
    fields(frame.moduleIndex, frame.funcId, frame.pc, frame.resumePc);
    const auto& fn = function(frame.moduleIndex, frame.funcId);
    pc(fn, frame.pc, true);
    pc(fn, frame.resumePc, true);
    span(frame.span);
    blob(frame.funcName);
  };
  fields(result.trapped, result.cancelled, result.code, result.value, result.returnCell);
  blob(result.codeName);
  blob(result.trapMsg);
  optional(result.span, span);
  resize(result.stack, maxRecords, 16);
  for (auto& frame : result.stack) item(frame);
  asyncStack(result.asyncStack);
  optionalNumber(result.joined);
  resize(result.notes, maxRecords, 5);
  for (auto& note : result.notes) {
    blob(note.text);
    optional(note.at, item);
  }
  auto& u = result.usage;
  fields(u.peakHeapBytes, u.peakLiveAllocations, u.nativeCalls, u.peakCallDepth,
         u.peakIsolates, u.peakFibers, u.peakQueueCapacity, u.peakInflightRequests);
  if (reading()) value = std::make_shared<VmExecResult>(std::move(result));
}

// Heap task handles, waiters and running fibers share the same settlement.
void MachineImage::task(std::shared_ptr<TaskState>& value) {
  uint32_t index = 0;
  if (!reading() && value) {
    auto it = taskIds.try_emplace(value.get(), static_cast<uint32_t>(tasks.size() + 1)).first;
    index = it->second;
  }
  scalar(index);
  if (!index) return;
  if (index <= tasks.size()) {
    if (reading()) value = tasks[index - 1];
    return;
  }
  require(index == tasks.size() + 1 && index <= issued, "invalid task identity");
  if (reading()) {
    allocate(1, sizeof(TaskState) + 32);
    value = std::make_shared<TaskState>();
  }
  tasks.push_back(value);
  fields(value->id, value->seal, value->settled);
  require(value->id >= 0 && static_cast<uint32_t>(value->id) < issued, "unknown task fiber");
  bool fault = value->fault != nullptr;
  scalar(fault);
  if (fault) {
    if (reading()) value->fault = std::make_unique<VmException>();
    exception(*value->fault);
  }
  report(value->report);
}

void MachineImage::frame(Fiber& fiber, CallFrame& frame, uint32_t depth) {
  auto& conversion = frame.resultConversion;
  fields(frame.frameId, frame.moduleIndex, frame.funcId, frame.pc, frame.returnPc, frame.lastPc,
         frame.hasLastPc, frame.moduleInitializer, frame.resultRegister, frame.providerReceiver,
         conversion.type, conversion.extract, conversion.nullable);
  const auto& fn = function(frame.moduleIndex, frame.funcId);
  pc(fn, frame.pc, true);
  if (frame.hasLastPc) pc(fn, frame.lastPc);
  require(frame.frameId == 0 || frame.frameId < fiber.nextFrameId, "invalid frame identity");
  if (conversion.type) {
    require(depth > 1 && std::ranges::any_of(s.program.closurePlans, [&](const auto& plan) {
      const auto& result = plan.second.result;
      return result.type == conversion.type && result.extract == conversion.extract &&
             result.nullable == conversion.nullable;
    }), "invalid closure result conversion");
  }
  if (frame.providerReceiver)
    require(s.memory.isLiveReference(frame.providerReceiver), "invalid provider receiver");
  if (reading()) {
    allocate(static_cast<size_t>(fn.regCount) + fn.localCount, sizeof(VmCell));
    initializeFrameStorage(fiber, frame, fn, s.memory, depth);
  }
  auto cells = [this, &frame](CellSpan& values, const auto& types, const auto& roles, uint32_t n) {
    require(values.size() == n, "inconsistent frame length");
    for (size_t i = 0; i < n; ++i) {
      // Transport and generic ABI slots carry the kind of the last move.
      // Their static type is only a staging type, just as in the verifier.
      const bool ordinary = roles.empty() || roles[i] == RmodValueSlotRole::Ordinary;
      if (ordinary && i < types.size() && types[i] == VmValueType::Cap) {
        const auto handle = capability(cellI32(values[i]));
        if (reading()) values[i] = handle;
        continue;
      }
      scalar(values[i]);
      if (ordinary && i < types.size() && isRefValueType(types[i]) && !s.memory.isLiveReference(cellI32(values[i])))
        throw ImageError("invalid reference in function " + std::to_string(frame.funcId) +
                         (values.data() == frame.regs.data() ? " register " : " local ") +
                         std::to_string(i) + " type " + std::to_string(static_cast<int>(types[i])) +
                         " handle " + std::to_string(cellI32(values[i])));
    }
  };
  cells(frame.regs, fn.regTypes, fn.regRoles, fn.regCount);
  cells(frame.locals, fn.localTypes, fn.localRoles, fn.localCount);

  bool hasExceptions = frame.exceptions != nullptr;
  scalar(hasExceptions);
  if (!hasExceptions) return;
  auto& e = frame.exceptionState();
  const auto unwind = [this, &fn](FrameExceptions::UnwindState& u) {
    fields(u.active, u.resumePc, u.resumeIsThrow, u.originPc, u.boundaryPc, u.skipRegion, u.hasSkipRegion);
    if (!u.active) return;
    pc(fn, u.resumePc, true);
    pc(fn, u.originPc, true);
    pc(fn, u.boundaryPc);
    require(!u.hasSkipRegion || u.skipRegion < fn.tryRegions.size(), "invalid exception region");
  };
  const auto ex = [this](VmException& value) { exception(value); };
  unwind(e.unwind);
  optional(e.unwindException, ex);
  optional(e.unwindCaughtAtEntry, ex);
  resize(e.unwindStack, maxRecords, 20);
  for (auto& entry : e.unwindStack) {
    unwind(entry.state);
    optional(entry.exception, ex);
    optional(entry.caughtAtEntry, ex);
  }
  optional(e.caught, ex);
  auto n = count(e.caughtByHandler.size(), fn.code.size(), 8);
  if (reading()) {
    allocate(n, sizeof(VmException) + 48);
    for (uint32_t i = 0; i < n; ++i) {
      uint32_t handler = 0;
      scalar(handler);
      pc(fn, handler);
      auto [it, inserted] = e.caughtByHandler.try_emplace(handler);
      require(inserted, "duplicate exception handler");
      exception(it->second);
    }
  } else {
    std::set<uint32_t> keys;
    for (const auto& entry : e.caughtByHandler) keys.insert(entry.first);
    for (auto handler : keys) {
      scalar(handler);
      exception(e.caughtByHandler.at(handler));
    }
  }
}

void MachineImage::fiber(Fiber& f) {
  // Inherited guest frame IDs also affect the work billed on the next spawn.
  // These pairs contain no native frame, continuation or host handle.
  resize(f.nativeAncestors, maxRecords, 12);
  for (auto& [owner, frameId] : f.nativeAncestors) {
    fields(owner, frameId);
    require(owner >= 0 && owner < f.id && frameId != 0, "invalid spawn ancestry");
  }
  require(!f.isolateCancelPending && !f.isolateCancelUnwinding && !f.debugSkipBreakpoint,
          "isolate shutdown or debugger is active");
  require(!f.serviceDeadline && !f.serviceEnded && !f.pendingIsolateSpawn &&
          !f.blockedOnIsolate && !f.blockedOnPort && !f.reservedPortMessage && f.receivedCaps.empty(),
          "additional wake source or external handle");

  fields(f.taskHandle, f.status, f.nextFrameId, f.faultObserved, f.joinFaultFiber,
         f.pendingThrowPayload, f.blockedPc, f.reactionSource, f.startableBy, f.startedBy,
         f.waitOwnerFiber, f.result, f.resultIsRef, f.resultCell, f.cancelId, f.cancelled,
         f.waitKind, f.holdsTurn, f.waitGeneration, f.settlementSeal, f.settlementClaimed,
         f.budgetCharged);
  require(f.status <= FiberStatus::Faulted && f.nextFrameId != 0, "invalid fiber state");
  require(f.waitKind == FiberWaitKind::None || f.waitKind == FiberWaitKind::Service ||
          f.waitKind == FiberWaitKind::Join || f.waitKind == FiberWaitKind::Reaction ||
          f.waitKind == FiberWaitKind::PendingCompletion || f.waitKind == FiberWaitKind::Started,
          "timer, port or isolate wait is not portable");
  require(!f.holdsTurn || f.waitKind == FiberWaitKind::Service, "inconsistent turn owner");
  require((f.status == FiberStatus::Blocked) == (f.waitKind != FiberWaitKind::None),
          "inconsistent fiber wait state");
  require(s.memory.isLiveReference(f.taskHandle) &&
          (!f.resultIsRef || s.memory.isLiveReference(cellI32(f.resultCell))) &&
          s.memory.isLiveReference(cellI32(f.pendingThrowPayload)), "invalid fiber root");
  require(!f.budgetCharged || f.id != 0, "invalid entry fiber charge");
  if (f.budgetCharged) ++chargedFibers;
  auto index = [this](int32_t id) {
    require(id == -1 || (id >= 0 && static_cast<uint32_t>(id) < issued), "invalid fiber index");
  };
  index(f.joinFaultFiber);
  index(f.reactionSource);
  index(f.startableBy);
  index(f.startedBy);
  index(f.waitOwnerFiber);
  require(f.cancelId >= 0 && (f.cancelId == 0 || static_cast<size_t>(f.cancelId) < s.cancellations.size()),
          "invalid cancellation index");
  task(f.task);
  task(f.reactionTask);
  task(f.joinedTask);
  require(!f.task || f.task->id == f.id, "different task owner");
  const auto ex = [this](VmException& value) { exception(value); };
  optional(f.pending, ex);
  optional(f.fault, ex);
  optional(f.joinFault, ex);
  report(f.faultReport);
  optional(f.pendingThrowMessage, [this](std::string& text) { blob(text); });
  optionalNumber(f.pendingThrowJoined);
  numbers(f.joinWaiters, maxRecords);
  for (auto waiter : f.joinWaiters) {
    index(waiter);
    require(waiter >= 0);
  }
  resize(f.stack, s.config.rootBudget.maxCallDepth, 30);
  std::set<uint64_t> frameIds;
  for (size_t i = 0; i < f.stack.size(); ++i) {
    auto& fr = f.stack[i];
    frame(f, fr, static_cast<uint32_t>(i + 1));
    require(fr.frameId == 0 || frameIds.insert(fr.frameId).second, "duplicate frame identity");
    if (fr.returnPc && (!i || fr.returnPc != f.stack[i - 1].pc))
      pc(function(fr.moduleIndex, fr.funcId), fr.returnPc, true);
    if (i != 0 && !fr.moduleInitializer) {
      const auto& caller = f.stack[i - 1];
      require(fr.resultRegister == kNoCallResult || fr.resultRegister < caller.regs.size(),
              "invalid return register");
      require(!fr.providerReceiver || fr.resultRegister < caller.regs.size(),
              "invalid provider return register");
    }
  }
  if (f.waitKind == FiberWaitKind::Service) {
    require(pending < 0, "multiple calls are pending");
    require(f.status == FiberStatus::Blocked && !f.stack.empty(), "invalid waiting fiber");
    pending = f.id;
    const auto& fr = f.stack.back();
    const auto& fn = function(fr.moduleIndex, fr.funcId);
    pc(fn, f.blockedPc);
    auto pos = f.blockedPc;
    DecodedInst inst{};
    DecodeError reason{};
    require(decodeInst(fn.code, pos, inst, reason) && inst.op == Op::CALL_INTRINSIC &&
            inst.a == static_cast<uint16_t>(IntrinsicId::ServiceRequest) && fr.pc == pos &&
            fr.hasLastPc && fr.lastPc == f.blockedPc, "parked frame does not name its service request");
    if (reading()) f.parkedOperation = ParkedOperation{f.blockedPc, ParkedServiceRequest{}};
    require(f.parkedOperation && f.parkedOperation->pc == f.blockedPc &&
            std::holds_alternative<ParkedServiceRequest>(f.parkedOperation->action),
            "invalid parked operation");
  } else {
    require(!f.parkedOperation && !f.serviceCall, "another operation is parked");
  }
}

void MachineImage::fibers() {
  auto& table = s.fibers;
  auto compact = static_cast<uint32_t>(table.compactAt);
  scalar(compact);
  require(compact <= 2 * maxRecords);
  if (reading()) table.compactAt = compact;
  resize(s.cancellations, maxRecords, 5);
  for (auto& record : s.cancellations) {
    fields(record.cancelled, record.fiberId);
    require(record.fiberId == -1 || (record.fiberId >= 0 &&
            static_cast<uint32_t>(record.fiberId) < issued), "invalid cancellation target");
  }
  auto n = count(table.workers.size(), issued, 50);
  if (reading()) {
    allocate(n, sizeof(Fiber) + 48);
    for (uint32_t i = 0; i < n; ++i) {
      auto f = std::make_unique<Fiber>();
      scalar(f->id);
      require(f->id >= 0 && static_cast<uint32_t>(f->id) < issued, "invalid fiber identity");
      fiber(*f);
      const auto id = f->id;
      require(table.workers.emplace(id, std::move(f)).second, "duplicate fiber");
    }
  } else {
    for (const auto& f : table.live()) {
      scalar(f->id);
      fiber(*f);
    }
  }
  require(table[0] != nullptr && pending >= 0, "incomplete fiber table");
  for (auto ref : exceptionRoots)
    require(s.memory.isLiveReference(ref), "invalid exception payload");
  for (const auto& t : tasks)
    require(t->settled || (table[t->id] && table[t->id]->task == t), "task has no producer");
  auto reports = count(table.unobserved.size(), issued, 5);
  if (reading()) {
    allocate(reports, sizeof(VmExecResult) + 48);
    for (uint32_t i = 0; i < reports; ++i) {
      int32_t id = 0;
      scalar(id);
      require(id >= 0 && static_cast<uint32_t>(id) < issued);
      auto [it, inserted] = table.unobserved.try_emplace(id);
      require(inserted);
      report(it->second);
    }
  } else {
    for (auto& entry : table.unobserved) {
      auto id = entry.first;
      scalar(id);
      report(entry.second);
    }
  }
}

void MachineImage::scheduler() {
  FiberSchedulerState::Saved saved;
  if (!reading()) require(s.scheduler.save(saved), "scheduler is stopping");
  fields(saved.mainFinished, saved.mainResult, saved.mainResultCell);
  numbers(saved.faults, issued);
  for (auto id : saved.faults)
    require(id >= 0 && static_cast<uint32_t>(id) < issued, "invalid scheduler fault");
  numbers(s.queue.jobs_, issued);
  numbers(s.queue.tasks_, issued);
  const auto holder = s.fibers[pending]->holdsTurn ? pending : -1;
  require(holder >= 0 || s.queue.empty(), "a fiber can still run");
  std::set<int32_t> queued;
  for (auto id : s.queue.ids()) {
    require(id >= 0 && s.fibers[id] && s.fibers[id]->status == FiberStatus::Runnable &&
            queued.insert(id).second, "invalid ready queue");
  }
  if (reading()) s.scheduler.restore(std::move(saved), s.fibers, holder);
}
} // namespace caldril::vm
