#pragma once

// A C++ face for world services implemented through the Host ABI. A
// HostService sees each request as a HostCall; the ABI binding in
// host_call.cpp maps the rill_service_vtable callbacks and rill_request
// completion onto it, and tests drive services with their own HostCall.
//
// Nothing here knows the machine's insides: caldril/caldril_host.h is the whole of
// what it uses, so a service written against it links against the shipped
// caldril_host library like any third party's would.

#include <cstdint>
#include <memory>
#include <vector>

#include "caldril/caldril_host.h"

namespace caldril::host {

struct HostRequest {
  uint32_t service = 0;
  uint32_t op = 0;
  uint32_t rights = 0;
  uint64_t client = 0;  // Opaque token of the requesting isolate
  std::vector<uint8_t> bytes;
};

// One request a service owns until it answers. The first answer wins; an
// answer after the requester stopped waiting is discarded (and reaches
// HostService::onDiscarded). Letting go of the last reference without
// answering drops the request, so the requester traps PeerTerminated.
class HostCall {
public:
  virtual ~HostCall() = default;

  virtual const HostRequest& request() const = 0;
  virtual bool respond(std::vector<uint8_t> response) = 0;
  virtual bool fail(int32_t serviceError) = 0;
  virtual bool isEnded() const = 0;
};

class HostService {
public:
  virtual ~HostService() = default;

  // Runs on an isolate thread and must not block.
  virtual void onRequest(std::shared_ptr<HostCall> call) = 0;

  // A response for a request that had already ended.
  virtual void onDiscarded(const HostRequest& request, const std::vector<uint8_t>& response) {
    (void)request;
    (void)response;
  }
};

// Register `service` for `kind` on the machine. The machine keeps the service
// alive until it and every request no longer need it.
//
// `resources` is whatever the service borrows by reference and nobody else
// outlives -- the Console or FileSystem the rill_stdhost verbs make for a
// caller who never sees them. It is released only after the service has been
// let go, never before: a file worker still draining its queue holds the last
// reference to the service, and its thread must be joined from the machine's
// thread rather than from inside itself. A caller that owns the resources
// itself, as the command-line hosts do so they can reroute console output
// after registering, passes nothing.
rill_status registerHostService(rill_machine* machine, rill_service_kind kind,
                                std::shared_ptr<HostService> service,
                                std::shared_ptr<void> resources = nullptr);

}  // namespace caldril::host
