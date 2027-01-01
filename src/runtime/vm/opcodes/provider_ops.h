#pragma once

#include "runtime/vm/provider_collection.h"
#include "runtime/vm/opcodes/opcode_handler.h"

namespace caldril::vm::opcodes {

class ProvidersHandler final : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;

  // spec: OPCODE-008(1), OPCODE-008(3)
  Step execute(const DecodedInst& inst, uint32_t pc) override {
    validateReg(inst.a, pc);
    auto token = fn.importedTokenAt(pc);
    if (!token && inst.uimm < currentModule.tokens.size())
      token = currentModule.tokens[inst.uimm].globalIndex;
    const auto& program = ctx.program;
    if (!token || *token >= program.tokens.size() ||
        program.tokens[*token].kind != RmodTokenKind::Provision)
      trap(pc, TrapCode::InvalidIntrinsic, "invalid provision declaration");

    frame.regs[inst.a] = allocateProviderCollection(ctx.memory, program, *token, pc);
    ctx.memory.maybeCollect(ctx.buildRoots);
    return Step::Continue;
  }
};

class ProviderCreateHandler final : public OpcodeHandler {
public:
  using OpcodeHandler::OpcodeHandler;

  // spec: OPCODE-008(2), CMP-TOKEN-003(5)
  Step execute(const DecodedInst& inst, uint32_t pc) override {
    validateReg(inst.a, pc);
    validateReg(inst.b, pc);
    validateReg(inst.c, pc);
    const auto& program = ctx.program;
    const auto token = requireProviderCollection(ctx.memory, program, cellI32(frame.regs[inst.b]), pc);
    const auto group = program.providers.find(token);
    const auto count = group == program.providers.end() ? 0 : group->second.size();
    std::size_t index = 0;
    HandleError error{};
    if (!parseArrayIndex(cellI32(frame.regs[inst.c]), count, index, error))
      trap(pc, error.code, error.reason);
    const auto& selected = group->second[index];
    const auto& module = program.modules[selected.module];
    const auto& image = *module.image;
    const auto& witness = image.interfaceConformances[selected.witnessRow];
    const auto type = module.rmodTypeRuntimeIds[witness.classType];
    const auto& constructor = image.functions[witness.constructor];
    CallFrame next{};
    next.moduleIndex = static_cast<uint16_t>(selected.module);
    next.funcId = static_cast<uint16_t>(witness.constructor);
    next.returnPc = frame.pc;
    next.resultRegister = inst.a;
    initializeFrameStorage(fiber, next, constructor, ctx.memory, static_cast<uint32_t>(stack.size() + 1));
    next.providerReceiver = ctx.memory.allocObject(
        type, program.classLayouts[type].totalSlots());
    next.locals[0] = next.providerReceiver;
    metering::visitGraphNode();
    frame.returnPc = frame.pc;
    stack.push_back(std::move(next));
    ctx.memory.maybeCollect(ctx.buildRoots);
    return Step::Continue;
  }
};

} // namespace caldril::vm::opcodes
