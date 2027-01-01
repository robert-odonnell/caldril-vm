#pragma once

#include <cstdint>

namespace caldril::vm {

// A scheduler-local wake primitive. Notifications coalesce and may be sent
// from any thread. Each fiber scheduler owns a distinct instance so waking one
// isolate cannot interrupt an unrelated scheduler.
class SchedulerSignal final {
public:
  SchedulerSignal();
  ~SchedulerSignal();

  SchedulerSignal(const SchedulerSignal&) = delete;
  SchedulerSignal& operator=(const SchedulerSignal&) = delete;
  SchedulerSignal(SchedulerSignal&&) = delete;
  SchedulerSignal& operator=(SchedulerSignal&&) = delete;

  void notify() noexcept;

  // Wait for this signal alone. Returns true when a notification was consumed
  // and false when the timeout elapsed. A negative timeout waits indefinitely.
  bool wait(int32_t timeoutMs) noexcept;

#if defined(_WIN32)
  void* nativeWaitHandle() const noexcept;
#else
  int nativeWaitFd() const noexcept;
  void consume() noexcept;
#endif

private:
#if defined(_WIN32)
  void* event = nullptr;
#else
  int readFd = -1;
  int writeFd = -1;
#endif
};

} // namespace caldril::vm
