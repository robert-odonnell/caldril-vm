#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "runtime/vm/intrinsics/intrinsic_handler.h"
#include "runtime/vm/provider_collection.h"

namespace caldril::vm::intrinsics {

// A thrown trap carries at most one message and one payload, a root-owned
// heap reference (VM-TRAP-012).

// @trap_set_message attaches its argument to the next trap this fiber
// throws; the throw takes it, so a message never outlives the throw it was
// set for.
class TrapSetMessageHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    HandleError err{};
    std::string_view text;
    if (!getStringView(&v.memory, v.arg(0), text, err))
      trap(err.code, err.reason);
    c.fiber.pendingThrowMessage = std::string(text);
    metering::copyBytes(text.size());
    return Step::Continue;
  }
};

// spec: VM-TRAP-001(10)
class ProviderNotFoundHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    const auto token = requireProviderCollection(v.memory, v.program, v.arg(0), c.instPc);
    HandleError error{};
    const auto text = [&](uint16_t argument) {
      std::string_view value;
      if (!getStringView(&v.memory, v.arg(argument), value, error))
        trap(error.code, error.reason);
      return value;
    };
    const auto module = text(1);
    const auto digest = text(2);
    const auto type = text(3);
    const auto equal = [](std::string_view left, std::string_view right) {
      metering::copyBytes(std::min(left.size(), right.size()));
      return left == right;
    };
    if (const auto group = v.program.providers.find(token); group != v.program.providers.end()) {
      for (const auto& provider : group->second) {
        metering::visitGraphNode();
        const auto& owner = *v.program.modules[provider.module].image;
        const auto actualDigest = providerDigestText(provider.digest);
        if (equal(module, owner.stringPool[provider.moduleNameSid]) &&
            equal(digest, {actualDigest.data(), actualDigest.size()}) && equal(type, provider.typeName))
          trap(TrapCode::InvalidIntrinsic, "provider_not_found requires an exact-key miss");
      }
    }
    const auto& owner = provisionDefinition(v.program, token, c.instPc);
    const auto& declaration = provisionDeclaration(owner, token, c.instPc);
    const auto& library = owner.sourceModule(declaration.identity);
    const auto name = owner.scopedName(declaration.identity);
    metering::copyBytes(module.size() + digest.size() + type.size() + library.size() + name.size());
    trap(TrapCode::ProviderNotFound, "no provider " + std::string(module) + "@" + std::string(digest)
        + ":" + std::string(type) + " for " + library + ":" + name);
  }
};

// @trap_message is the message of the trap the running catch handler caught,
// or null when that trap carried none.
class TrapMessageHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    const auto* caught = c.frame.caught();
    if (!caught || !caught->message) {
      if (!v.setResult(0))
        trap(TrapCode::InvalidReg, "invalid reg r0");
      return Step::Continue;
    }
    PreparationWork::debit(caught->message->size());
    if (!v.setResult(v.memory.allocString(*caught->message)))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    v.memory.maybeCollect(v.buildRoots);
    return Step::Continue;
  }
};

// @trap_raise(code) raises a hard trap (VM-TRAP-002,
// VM-TRAP-013): a frontend's bug check, which no catch and no finally
// sees, and which ends the run from any fiber (VM-TRAP-011(2)). Its reason is
// the message @trap_set_message left pending, which it consumes. The code is
// a catalogue code other than None; anything else traps InvalidIntrinsic.
// It gives a program no new power: an unhandled THROW already ends the run
// with any catalogue code and its own message.
class TrapRaiseHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    const auto value = v.arg(0);
    if (value <= static_cast<int32_t>(TrapCode::None) ||
        value > static_cast<int32_t>(kLastTrapCode))
      trap(TrapCode::InvalidIntrinsic, "trap_raise needs a catalogue trap code other than None");
    auto message = std::exchange(c.fiber.pendingThrowMessage, std::nullopt);
    // A raise path other than THROW discards the pending payload and link
    // (VM-TRAP-012(2)).
    c.fiber.discardPendingThrow();
    trap(static_cast<TrapCode>(value),
         message.has_value() ? std::move(*message) : std::string("trap raised without a message"));
  }
};

// @trap_set_payload(value) attaches an object to the next THROW this fiber
// runs, as @trap_set_message attaches a message (VM-TRAP-012(2)).
// An absent value clears it.
// The THROW that takes it checks the code's payload contract (VM-TRAP-015).
class TrapSetPayloadHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    const auto value = v.arg(0);
    if (isAbsentHandle(value)) {
      c.fiber.pendingThrowPayload = 0;
      return Step::Continue;
    }
    validateReference(value);
    c.fiber.pendingThrowPayload = static_cast<VmCell>(static_cast<uint32_t>(value));
    return Step::Continue;
  }
};

// @trap_payload is the payload of the exception the running catch handler
// caught (CallFrame::caught), or null when it carried none or outside a
// catch. It never traps: the twin of @trap_message (VM-TRAP-012(3)).
class TrapPayloadHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;

  Step execute() override {
    const auto* caught = c.frame.caught();
    const VmCell payload = caught ? caught->payload : 0;
    if (!v.setResult(cellI32(payload)))
      trap(TrapCode::InvalidReg, "invalid reg r0");
    return Step::Continue;
  }
};

} // namespace caldril::vm::intrinsics
