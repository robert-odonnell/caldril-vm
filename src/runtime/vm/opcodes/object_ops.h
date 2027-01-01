#pragma once
#include "runtime/vm/natives/natives.h"

#include <limits>

#include "runtime/vm/opcodes/opcode_handler.h"
#include "runtime/vm/memory/handles.h"

namespace caldril::vm::opcodes {

// Object Operations

class NewObjHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  // spec: VM-GC-002(1)
  Step execute(const DecodedInst& inst, uint32_t instPc) override {
      const auto rd = inst.a;
      const auto typeId = inst.uimm;
      if (rd >= frame.regs.size())
        trap(instPc, TrapCode::InvalidReg,
                    "invalid reg r" + std::to_string(rd));
      if (typeId >= ctx.program.classLayouts.size() || !ctx.program.classLayouts[typeId].isValid)
        trap(instPc, TrapCode::TypeMismatch, "invalid class type");
      const auto& layout = ctx.program.classLayouts[typeId];
      frame.regs[rd] = ctx.memory.allocObject(typeId, layout.totalSlots());
      ctx.memory.maybeCollect(ctx.buildRoots);
      return Step::Continue;
  }
};

class MakeIfaceHandler : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;
  
  // spec: VM-NATIVE-005(3)
  Step execute(const DecodedInst& inst, uint32_t instPc) override {
      // make_iface rd, objReg, exactIfaceTypeReg
      const auto rd = inst.a;
      const auto objReg = inst.b;
      const auto exactTypeReg = inst.c;

      if (rd >= frame.regs.size())
        trap(instPc, TrapCode::InvalidReg,
                    "invalid reg r" + std::to_string(rd));
      if (objReg >= frame.regs.size())
        trap(instPc, TrapCode::InvalidReg,
                    "invalid reg r" + std::to_string(objReg));
      if (exactTypeReg >= frame.regs.size())
        trap(instPc, TrapCode::InvalidReg,
                    "invalid reg r" + std::to_string(exactTypeReg));

      const auto sourceValue = cellI32(frame.regs[objReg]);
      if (isAbsentHandle(sourceValue)) {
        frame.regs[rd] = sourceValue;
        return Step::Continue;
      }

      const auto rawInterfaceTypeId = cellI32(frame.regs[exactTypeReg]);
      if (rawInterfaceTypeId <= 0)
        trap(instPc, TrapCode::TypeMismatch, "invalid interface type witness");
      const auto interfaceTypeId = static_cast<uint32_t>(rawInterfaceTypeId);
      // A host object is never boxed: widening it to a base
      // native interface keeps the reference.
      {
        HandleError hostErr{};
        uint32_t hostHandle = 0;
        IMemoryManager::ObjectView host{};
        if (parseObjectHandle(sourceValue, hostHandle, hostErr) &&
            ctx.memory.tryGetObject(hostHandle, host) && host.typeId == kHostObjectTypeId) {
          if (!host.fields || host.fields->size() < HostObjectLayout::Slots ||
              !nativeInterfaceIs(ctx.program,
                                 static_cast<uint32_t>((*host.fields)[HostObjectLayout::InterfaceSlot]),
                                 interfaceTypeId))
            trap(instPc, TrapCode::TypeMismatch, "host object is not an instance of the interface");
          frame.regs[rd] = frame.regs[objReg];
          return Step::Continue;
        }
      }
      if (runtimeTypeKind(ctx.program, interfaceTypeId) != RuntimeTypeKind::Interface)
        trap(instPc, TrapCode::TypeMismatch, "type witness is not an interface");

      HandleError err{};
      uint32_t objHandle = 0;
      if (!parseObjectHandle(sourceValue, objHandle, err))
        trap(instPc, err.code, err.reason);

      IMemoryManager::ObjectView obj{};
      if (!ctx.memory.tryGetObject(objHandle, obj))
        trap(instPc, TrapCode::InvalidHandle, "invalid object handle");

      const auto& ifaceBoxLayout = ctx.program.ifaceBoxLayout;
      int32_t targetObjectValue = sourceValue;
      std::optional<std::size_t> sourceInterfaceIndex;
      if (obj.typeId == kIfaceBoxTypeId) {
        if (!ifaceBoxLayout.isValid || !obj.fields ||
            obj.fields->size() < ifaceBoxLayout.totalSlots()) {
          trap(instPc, TrapCode::InvalidHandle, "invalid interface box");
        }
        targetObjectValue =
            (*obj.fields)[ifaceBoxLayout.payloadSlot(IfaceBoxLayout::TargetObjSlot)];
        const auto rawInterfaceIndex =
            (*obj.fields)[ifaceBoxLayout.payloadSlot(IfaceBoxLayout::ItableIndexSlot)];
        if (rawInterfaceIndex < 0)
          trap(instPc, TrapCode::InvalidHandle, "invalid interface dispatch index");
        sourceInterfaceIndex = static_cast<std::size_t>(rawInterfaceIndex);
        if (!parseObjectHandle(targetObjectValue, objHandle, err))
          trap(instPc, err.code, err.reason);
        if (!ctx.memory.tryGetObject(objHandle, obj))
          trap(instPc, TrapCode::InvalidHandle, "invalid interface target object");
      }

      std::size_t interfaceIndex = 0;
      if (!tryFindInterfaceDispatch(
              ctx.program, obj.typeId, interfaceTypeId, interfaceIndex)) {
        trap(instPc, TrapCode::TypeMismatch,
                    "class does not implement interface");
      }
      if (interfaceIndex > static_cast<std::size_t>(std::numeric_limits<int32_t>::max()))
        trap(instPc, TrapCode::TypeMismatch, "interface dispatch index is too large");

      // spec: VM-LOAD-016(4) — a shape's values are never boxed: the raw class
      // handle (a box's target), with nothing allocated.
      if (isShapeType(ctx.program, interfaceTypeId)) {
        frame.regs[rd] = targetObjectValue;
        return Step::Continue;
      }

      if (sourceInterfaceIndex == interfaceIndex) {
        frame.regs[rd] = sourceValue;
        return Step::Continue;
      }

      if (!ifaceBoxLayout.isValid)
        trap(instPc, TrapCode::InvalidIntrinsic, "interface box layout missing");
      const auto boxHandle = ctx.memory.allocObject(
          kIfaceBoxTypeId, ifaceBoxLayout.totalSlots());
      if (boxHandle == 0)
        trap(instPc, TrapCode::InvalidHandle, "failed to allocate iface box");

      HandleError boxErr{};
      uint32_t boxIndex = 0;
      if (!parseObjectHandle(boxHandle, boxIndex, boxErr))
        trap(instPc, boxErr.code, boxErr.reason);

      IMemoryManager::ObjectViewMut box{};
      if (!ctx.memory.tryGetObjectMut(boxIndex, box))
        trap(instPc, TrapCode::InvalidHandle, "invalid box handle");
      if (!box.fields || box.fields->size() < ifaceBoxLayout.totalSlots())
        trap(instPc, TrapCode::InvalidHandle, "invalid box fields");

      if (!checkReferenceWrite(
              &ctx.memory,
              targetObjectValue,
              true,
              err)) {
        trap(instPc, err.code, err.reason);
      }
      (*box.fields)[ifaceBoxLayout.payloadSlot(IfaceBoxLayout::TargetObjSlot)] =
          targetObjectValue;
      (*box.fields)[ifaceBoxLayout.payloadSlot(IfaceBoxLayout::ItableIndexSlot)] =
          static_cast<int32_t>(interfaceIndex);

      frame.regs[rd] = boxHandle;
      ctx.memory.maybeCollect(ctx.buildRoots);
      return Step::Continue;
  }
};

} // namespace caldril::vm::opcodes
