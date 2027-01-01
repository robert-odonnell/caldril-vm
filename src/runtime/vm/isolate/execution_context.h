#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "runtime/vm/isolate/isolate_types.h"

namespace caldril::vm {

// How a host answered a request for somewhere to run an isolate.
enum class ContextStart : uint8_t {
  // The context is running. It calls the body and reclaims itself.
  Started,

  // The host has no independent context to give. The machine keeps the
  // isolate and advances it in slices of its own drive instead, and the body
  // is never called (HOST-WASM-STEP).
  Deferred,

  // The host will not start this isolate. The spawn fails, and the spawning
  // fiber traps.
  Refused,
};

// Somewhere for an isolate to run.
//
// An isolate is an independent execution context, and what a context *is*
// belongs to the host: an OS thread in the native profile
// (`HOST-NATIVE-002`, where the thread is explicitly optional), a slice of
// the host's own loop where there are no threads to give. The runtime asks
// for one rather than creating it, so a host without threads answers
// Deferred rather than being a build with isolates compiled out.
class IExecutionContexts {
public:
  virtual ~IExecutionContexts() = default;

  IExecutionContexts() = default;
  IExecutionContexts(const IExecutionContexts&) = delete;
  IExecutionContexts& operator=(const IExecutionContexts&) = delete;

  // Run `body` as an independent context. A provider that answers Started
  // owns that context until reclaim; one that answers Deferred or Refused
  // never calls `body`.
  virtual ContextStart start(IsolateId isolate, std::function<void()> body) = 0;

  // Release whatever start reserved for this isolate, once its execution has
  // ended. A provider that never started one does nothing.
  virtual void reclaim(IsolateId isolate) = 0;

  // Plan placement before a counted drive hands over a worker body.
  // An independent context must have an explicit share.
  virtual ContextStart planStepShare(IsolateId, uint64_t&) {
    return ContextStart::Refused;
  }
};

// One OS thread per live isolate: the native profile's provider
// (`HOST-NATIVE-002`). The spawn budgets bound how many exist.
std::shared_ptr<IExecutionContexts> makeThreadExecutionContexts();

// A provider with nothing to give, which refuses every isolate. A spawn then
// traps where it is made rather than part-way through the child.
std::shared_ptr<IExecutionContexts> makeRefusingExecutionContexts(std::string reason);

// A provider that hands every isolate back to the machine to time-slice. This
// is the WASM step profile's answer: the page owns the only thread, so the
// machine advances each isolate a slice at a time (HOST-WASM-STEP).
std::shared_ptr<IExecutionContexts> makeMachineDrivenExecutionContexts();

// The provider a machine uses when its config named none.
std::shared_ptr<IExecutionContexts> defaultExecutionContexts();

} // namespace caldril::vm
