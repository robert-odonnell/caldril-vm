#include "stdhost/file_io_service.h"

#include <utility>

namespace caldril::host {

#if defined(RILL_VM_SINGLE_THREADED)

FileIoService::FileIoService() = default;

FileIoService::~FileIoService() {
  stopping = true;
}

bool FileIoService::submit(std::function<void()> work) {
  if (stopping)
    return false;
  work();
  return true;
}

#else

// spec: VM-MACH-008(4)
FileIoService::FileIoService() : worker([this] { run(); }) {}

FileIoService::~FileIoService() {
  {
    const std::lock_guard lock(queueMutex);
    stopping = true;
  }
  queueChanged.notify_all();
  if (worker.joinable())
    worker.join();
}

// spec: VM-CONF-007(1)
bool FileIoService::submit(std::function<void()> work) {
  {
    const std::lock_guard lock(queueMutex);
    if (stopping)
      return false;
    workQueue.push_back(std::move(work));
  }
  queueChanged.notify_one();
  return true;
}

void FileIoService::run() {
  for (;;) {
    std::function<void()> work;
    {
      std::unique_lock lock(queueMutex);
      queueChanged.wait(lock, [this] {
        return stopping || !workQueue.empty();
      });
      if (stopping && workQueue.empty())
        return;
      work = std::move(workQueue.front());
      workQueue.pop_front();
    }
    work();
  }
}

#endif

} // namespace caldril::host
