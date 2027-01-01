// Host world services
//
// Each service decodes its contract's request layout (caldril/services.h),
// performs the host operation, and completes the call. Console output, the
// clock, and arguments answer inline; line reads answer when input arrives;
// file operations answer from the ordered file worker.
//
// Fields are read in contract order through a wire::Reader (service_wire.h),
// never at fixed offsets: a variable-length field carries its own length, so
// where the next field begins depends on the bytes before it. A request that
// does not decode is that contract's BadRequest.

#include "stdhost/host_services.h"

#include <cstdint>
#include <string>
#include <utility>

#include "caldril/services.h"
#include "stdhost/service_wire.h"

namespace caldril::host {

// ---------------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------------

void ConsoleService::onRequest(std::shared_ptr<HostCall> call) {
  using Op = services::console::Op;
  using Error = services::console::Error;
  const auto& request = call->request();
  wire::Reader fields(request.bytes);
  switch (static_cast<Op>(request.op)) {
    case Op::Write: {
      std::string text;
      if (!fields.text(text))
        break;
      console.write(text);
      call->respond({});
      return;
    }
    case Op::WriteLine: {
      std::string text;
      if (!fields.text(text))
        break;
      console.writeLine(text);
      call->respond({});
      return;
    }
    // SERVICE-IO-001(1), SERVICE-IO-004(2): validate the field before writing.
    case Op::WriteErrorLine: {
      std::string text;
      if (!fields.text(text))
        break;
      if (console.writeErrorLine(text))
        call->respond({});
      else
        call->fail(static_cast<int32_t>(Error::IoFailed));
      return;
    }
    case Op::WriteByte: {
      int32_t value = 0;
      if (!fields.i32(value))
        break;
      console.writeByte(value);
      call->respond({});
      return;
    }
    case Op::ReadLine: {
      std::weak_ptr<HostCall> waiting = call;
      console.readLine(
          [call](std::string line) {
            call->respond(wire::Writer().text(line).take());
          },
          [waiting] {
            const auto live = waiting.lock();
            return !live || live->isEnded();
          });
      return;
    }
    case Op::CanRead:
      call->respond(wire::Writer().i32(console.canRead() ? 1 : 0).take());
      return;
    case Op::TryReadChar:
      call->respond(wire::Writer().i32(console.tryReadChar()).take());
      return;
  }
  call->fail(static_cast<int32_t>(Error::BadRequest));
}

// ---------------------------------------------------------------------------
// File system
// ---------------------------------------------------------------------------

void FileSystemService::onRequest(std::shared_ptr<HostCall> call) {
  using Error = services::fs::Error;
  // Queued work keeps the service alive until it has run.
  if (!worker.submit([self = shared_from_this(), call] { self->run(call); }))
    call->fail(static_cast<int32_t>(Error::IoFailed));
}

bool FileSystemService::owns(int32_t handle, uint64_t client) {
  const std::lock_guard lock(ownersMutex);
  const auto owner = owners.find(handle);
  return owner != owners.end() && owner->second == client;
}

void FileSystemService::run(const std::shared_ptr<HostCall>& call) {
  using Op = services::fs::Op;
  using Error = services::fs::Error;
  const auto fail = [&call](Error error) { call->fail(static_cast<int32_t>(error)); };
  const auto& request = call->request();
  // Work for a request that already ended is skipped, not merely discarded. A
  // close still runs, or the file would stay open (HOST-NATIVE-004(2)).
  if (call->isEnded() && static_cast<Op>(request.op) != Op::Close)
    return;
  wire::Reader fields(request.bytes);
  int32_t handle = 0;

  if (static_cast<Op>(request.op) == Op::Open) {
    int32_t mode = 0;
    std::string path;
    if (!fields.i32(mode) || !fields.text(path))
      return fail(Error::BadRequest);
    const auto needed = mode == 1 ? services::kRightRead : services::kRightWrite;
    if ((request.rights & needed) == 0)
      return fail(Error::Denied);
    const auto opened = fs.open(path, mode);
    if (opened <= 0)
      return fail(Error::OpenFailed);
    {
      const std::lock_guard lock(ownersMutex);
      owners[opened] = request.client;
    }
    // An ended request's response is discarded, which closes the handle.
    call->respond(wire::Writer().i32(opened).take());
    return;
  }

  if (!fields.i32(handle))
    return fail(Error::BadRequest);
  if (!owns(handle, request.client))
    return fail(Error::InvalidHandle);

  switch (static_cast<Op>(request.op)) {
    case Op::Close: {
      fs.close(handle);
      {
        const std::lock_guard lock(ownersMutex);
        owners.erase(handle);
      }
      call->respond({});
      return;
    }
    case Op::Read: {
      int32_t count = 0;
      if (!fields.i32(count) || count < 0)
        return fail(Error::BadRequest);
      std::vector<uint8_t> data(static_cast<std::size_t>(count));
      const auto read = fs.read(handle, data.data(), count);
      if (read < 0)
        return fail(Error::IoFailed);
      data.resize(static_cast<std::size_t>(read));
      call->respond(wire::Writer().bytes(data).take());
      return;
    }
    case Op::Write: {
      const uint8_t* data = nullptr;
      std::size_t size = 0;
      // A payload longer than the count a write reports is malformed, not
      // silently truncated.
      if (!fields.span(data, size) || size > static_cast<std::size_t>(INT32_MAX))
        return fail(Error::BadRequest);
      const auto written = fs.write(handle, data, static_cast<int32_t>(size));
      if (written < 0)
        return fail(Error::IoFailed);
      call->respond(wire::Writer().i32(written).take());
      return;
    }
    case Op::Seek: {
      int32_t offset = 0;
      int32_t whence = 0;
      if (!fields.i32(offset) || !fields.i32(whence))
        return fail(Error::BadRequest);
      const auto position = fs.seek(handle, offset, whence);
      if (position < 0)
        return fail(Error::IoFailed);
      call->respond(wire::Writer().i32(position).take());
      return;
    }
    case Op::Open:
      break;
  }
  fail(Error::BadRequest);
}

// spec: SERVICE-IO-008
void FileSystemService::onDiscarded(
    const HostRequest& request, const std::vector<uint8_t>& response) {
  // A handle opened for a request nobody waits for any more is closed. The
  // open response is a lone i32, which every wire version encodes alike.
  int32_t handle = 0;
  wire::Reader fields(response);
  if (static_cast<services::fs::Op>(request.op) != services::fs::Op::Open ||
      !fields.i32(handle)) {
    return;
  }
  fs.close(handle);
  const std::lock_guard lock(ownersMutex);
  owners.erase(handle);
}

// ---------------------------------------------------------------------------
// Clock and arguments
// ---------------------------------------------------------------------------

// spec: VM-FIBER-009(2)
void ClockService::onRequest(std::shared_ptr<HostCall> call) {
  using Op = services::clock::Op;
  switch (static_cast<Op>(call->request().op)) {
    case Op::NowMs:
      call->respond(wire::Writer().i64(time.nowMs()).take());
      return;
    case Op::WallMs:
      call->respond(wire::Writer().i64(time.wallMs()).take());
      return;
  }
  call->fail(static_cast<int32_t>(services::clock::Error::BadRequest));
}

void ArgsService::onRequest(std::shared_ptr<HostCall> call) {
  using Op = services::args::Op;
  const auto& request = call->request();
  wire::Reader fields(request.bytes);
  switch (static_cast<Op>(request.op)) {
    case Op::Count:
      call->respond(wire::Writer().i32(args.count()).take());
      return;
    case Op::Get: {
      int32_t index = 0;
      if (!fields.i32(index))
        break;
      call->respond(wire::Writer().text(args.get(index)).take());
      return;
    }
  }
  call->fail(static_cast<int32_t>(services::args::Error::BadRequest));
}

// ---------------------------------------------------------------------------
// Directory
// ---------------------------------------------------------------------------

rill_status HostServices::registerAll(rill_machine* machine) {
  const std::pair<rill_service_kind, std::shared_ptr<HostService>> services[] = {
      {RILL_SERVICE_CONSOLE, std::make_shared<ConsoleService>(console)},
      {RILL_SERVICE_FS, std::make_shared<FileSystemService>(fs, fileIo)},
      {RILL_SERVICE_CLOCK, std::make_shared<ClockService>(time)},
      {RILL_SERVICE_ARGS, std::make_shared<ArgsService>(args)},
  };
  for (const auto& [kind, service] : services) {
    if (const auto status = registerHostService(machine, kind, service); status != RILL_OK)
      return status;
  }
  return RILL_OK;
}

} // namespace caldril::host
