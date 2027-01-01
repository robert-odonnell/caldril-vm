#pragma once

#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <thread>

namespace caldril::host {

// Runs file-system work away from isolate scheduler threads. One ordered
// queue preserves submission order for operations that share a file handle.
// The requesting fiber holds its isolate's turn meanwhile (SERVICE-IO-006(1)).
//
// A build without threads (RILL_VM_SINGLE_THREADED) has no worker to hand the
// work to and runs it on the caller instead. Submission order is still the
// order the work runs in, so a file handle sees its operations in sequence;
// what the caller loses is the overlap, not the ordering.
class FileIoService final {
public:
  FileIoService();
  ~FileIoService();

  FileIoService(const FileIoService&) = delete;
  FileIoService& operator=(const FileIoService&) = delete;
  FileIoService(FileIoService&&) = delete;
  FileIoService& operator=(FileIoService&&) = delete;

  // Queue work for the worker thread. Returns false once the service is
  // stopping; the work is then dropped without running.
  bool submit(std::function<void()> work);

private:
#if !defined(RILL_VM_SINGLE_THREADED)
  void run();

  std::mutex queueMutex;
  std::condition_variable queueChanged;
  std::deque<std::function<void()>> workQueue;
#endif
  bool stopping = false;
#if !defined(RILL_VM_SINGLE_THREADED)
  // Declared last, so constructed last: the thread starts running in this
  // member's initializer and reads every member above. Declared before
  // `stopping`, it could read that flag before its initializer ran, see
  // garbage, and exit, leaving every submitted request unanswered.
  std::thread worker;
#endif
};

} // namespace caldril::host
