#pragma once

#include <memory>
#include <mutex>
#include <unordered_map>

#include "stdhost/args.h"
#include "stdhost/console.h"
#include "stdhost/file_io_service.h"
#include "stdhost/fs.h"
#include "stdhost/time.h"
#include "stdhost/host_call.h"

namespace caldril::host {

// The standard world services in one place: process console, file system,
// monotonic clock, and process arguments, each answering the operations of
// its contract in caldril-contracts/services (CONTRACT-SERVICE-004).
//
// This is the convenience for a host that wants all four and keeps hold of
// them -- the command-line hosts reroute console output after registering.
// A host that only wants working services, and in particular one that is not
// written in C++, opts in through caldril/caldril_stdhost.h instead.
struct HostServices {
  Console console;
  FileSystem fs;
  FileIoService fileIo;
  Time time;
  Args args;

  // Register every service on the machine. The services refer to this
  // object, which must outlive the machine and every request it issued.
  rill_status registerAll(rill_machine* machine);
};

class ConsoleService final : public HostService {
public:
  explicit ConsoleService(Console& console) : console(console) {}
  void onRequest(std::shared_ptr<HostCall> call) override;

private:
  Console& console;
};

// File operations run on the ordered FileIoService worker. A handle belongs
// to the isolate that opened it; any other isolate gets InvalidHandle.
class FileSystemService final
    : public HostService,
      public std::enable_shared_from_this<FileSystemService> {
public:
  FileSystemService(FileSystem& fs, FileIoService& worker) : fs(fs), worker(worker) {}
  void onRequest(std::shared_ptr<HostCall> call) override;
  void onDiscarded(
      const HostRequest& request, const std::vector<uint8_t>& response) override;

private:
  void run(const std::shared_ptr<HostCall>& call);
  bool owns(int32_t handle, uint64_t client);

  FileSystem& fs;
  FileIoService& worker;
  std::mutex ownersMutex;
  std::unordered_map<int32_t, uint64_t> owners;
};

class ClockService final : public HostService {
public:
  explicit ClockService(Time& time) : time(time) {}
  void onRequest(std::shared_ptr<HostCall> call) override;

private:
  Time& time;
};

class ArgsService final : public HostService {
public:
  explicit ArgsService(Args& args) : args(args) {}
  void onRequest(std::shared_ptr<HostCall> call) override;

private:
  Args& args;
};

} // namespace caldril::host
