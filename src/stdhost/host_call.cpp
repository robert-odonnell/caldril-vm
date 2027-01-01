#include "stdhost/host_call.h"

#include "caldril/services.h"

#include <algorithm>
#include <iterator>
#include <mutex>
#include <utility>

namespace caldril::host {

namespace {

HostRequest copyRequest(const rill_request_info& info) {
  HostRequest request;
  request.service = info.service;
  request.op = info.op;
  request.rights = info.rights;
  request.client = info.client;
  if (info.len != 0)
    request.bytes.assign(info.bytes, info.bytes + info.len);
  return request;
}

// A request handle from the ABI. It completes the handle exactly once: with
// the service's answer, or with a drop when the service lets go unanswered.
// The mutex keeps isEnded from touching a handle another thread released.
class AbiCall final : public HostCall {
public:
  AbiCall(rill_request* handle, const rill_request_info& info)
      : handle_(handle), request_(copyRequest(info)) {}

  ~AbiCall() override { complete(RILL_COMPLETE_DROP, 0, {}); }

  const HostRequest& request() const override { return request_; }

  bool respond(std::vector<uint8_t> response) override {
    return complete(RILL_COMPLETE_RESPONSE, 0, response);
  }

  bool fail(int32_t serviceError) override {
    return complete(RILL_COMPLETE_ERROR, serviceError, {});
  }

  bool isEnded() const override {
    std::lock_guard<std::mutex> lock(mu_);
    return !handle_ || rill_request_is_ended(handle_) != 0;
  }

private:
  bool complete(rill_completion completion, int32_t error, const std::vector<uint8_t>& bytes) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!handle_)
      return false;
    auto status =
        rill_request_complete(handle_, completion, error, bytes.data(), bytes.size());
    // A code outside the contract's positive range is refused without
    // releasing the handle; the request is dropped instead.
    if (status == RILL_E_INVALID_ARGUMENT)
      rill_request_complete(handle_, RILL_COMPLETE_DROP, 0, nullptr, 0);
    handle_ = nullptr;
    return status == RILL_OK;
  }

  mutable std::mutex mu_;
  rill_request* handle_;
  HostRequest request_;
};

// Declaration order is destruction order reversed: the service is let go
// first, and only then what it borrowed.
struct Binding {
  std::shared_ptr<void> resources;
  std::shared_ptr<HostService> service;
};

void onRequest(void* userdata, rill_request* request, const rill_request_info* info) {
  auto& binding = *static_cast<Binding*>(userdata);
  binding.service->onRequest(std::make_shared<AbiCall>(request, *info));
}

void onDiscarded(void* userdata, const rill_request_info* info, const uint8_t* response,
                 size_t len) {
  auto& binding = *static_cast<Binding*>(userdata);
  binding.service->onDiscarded(copyRequest(*info),
                               std::vector<uint8_t>(response, response + len));
}

void release(void* userdata) { delete static_cast<Binding*>(userdata); }

}  // namespace

rill_status registerHostService(rill_machine* machine, rill_service_kind kind,
                                std::shared_ptr<HostService> service,
                                std::shared_ptr<void> resources) {
  rill_service_vtable vtable{};
  vtable.struct_size = sizeof(rill_service_vtable);
  vtable.on_request = onRequest;
  vtable.on_discarded = onDiscarded;
  vtable.release = release;
  auto binding = std::make_unique<Binding>(Binding{std::move(resources), std::move(service)});
  // CONTRACT-SERVICE-004(8): declare the contract this host was built to serve.
  const auto info = std::find_if(std::begin(services::kContracts), std::end(services::kContracts),
      [kind](const auto& entry) { return entry.kind == kind; });
  if (info == std::end(services::kContracts))
    return RILL_E_INVALID_ARGUMENT;
  std::vector<rill_service_operation> operations;
  std::vector<uint32_t> waiting;
  for (const auto& entry : services::kOperations) {
    if (entry.kind != kind)
      continue;
    operations.push_back({entry.op, entry.anyOfRights});
    if (entry.waits)
      waiting.push_back(entry.op);
  }
  const rill_service_contract contract{sizeof(rill_service_contract), info->contractId,
      info->version, info->rightsDomain, static_cast<uint32_t>(operations.size()), operations.data(),
      static_cast<uint32_t>(waiting.size()), waiting.data()};
  const auto status = rill_service_register_contract(machine, info->kind, &contract, &vtable, binding.get());
  if (status == RILL_OK)
    binding.release();
  return status;
}

}  // namespace caldril::host
