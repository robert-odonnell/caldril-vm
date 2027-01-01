#include "runtime/vm/scheduler_signal.h"

#include <cerrno>
#include <system_error>

#if defined(_WIN32)
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#endif

namespace caldril::vm {

#if defined(_WIN32)

SchedulerSignal::SchedulerSignal() {
  event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (event == nullptr) {
    throw std::system_error(
        static_cast<int>(GetLastError()),
        std::system_category(),
        "CreateEventW for scheduler signal");
  }
}

SchedulerSignal::~SchedulerSignal() {
  if (event != nullptr)
    CloseHandle(static_cast<HANDLE>(event));
}

void SchedulerSignal::notify() noexcept {
  if (event != nullptr)
    SetEvent(static_cast<HANDLE>(event));
}

bool SchedulerSignal::wait(int32_t timeoutMs) noexcept {
  const DWORD timeout = timeoutMs < 0
      ? INFINITE
      : static_cast<DWORD>(timeoutMs);
  return WaitForSingleObject(static_cast<HANDLE>(event), timeout) ==
      WAIT_OBJECT_0;
}

void* SchedulerSignal::nativeWaitHandle() const noexcept {
  return event;
}

#else

namespace {

bool setDescriptorFlag(int fd, int getCommand, int setCommand, int flag) {
  const int current = ::fcntl(fd, getCommand);
  return current >= 0 && ::fcntl(fd, setCommand, current | flag) == 0;
}

} // namespace

SchedulerSignal::SchedulerSignal() {
  int descriptors[2] = {-1, -1};
  if (::pipe(descriptors) != 0)
    throw std::system_error(errno, std::generic_category(), "scheduler signal pipe");

  readFd = descriptors[0];
  writeFd = descriptors[1];
  if (!setDescriptorFlag(readFd, F_GETFL, F_SETFL, O_NONBLOCK) ||
      !setDescriptorFlag(writeFd, F_GETFL, F_SETFL, O_NONBLOCK) ||
      !setDescriptorFlag(readFd, F_GETFD, F_SETFD, FD_CLOEXEC) ||
      !setDescriptorFlag(writeFd, F_GETFD, F_SETFD, FD_CLOEXEC)) {
    const int error = errno;
    ::close(readFd);
    ::close(writeFd);
    readFd = -1;
    writeFd = -1;
    throw std::system_error(
        error, std::generic_category(), "configure scheduler signal pipe");
  }
}

SchedulerSignal::~SchedulerSignal() {
  if (readFd >= 0)
    ::close(readFd);
  if (writeFd >= 0)
    ::close(writeFd);
}

// spec: VM-CONF-007(1)
void SchedulerSignal::notify() noexcept {
  const uint8_t value = 1;
  ssize_t written = -1;
  do {
    written = ::write(writeFd, &value, sizeof(value));
  } while (written < 0 && errno == EINTR);

  // EAGAIN means the pipe already contains a pending wake, which is exactly
  // the coalescing behavior required by the scheduler.
}

// spec: VM-FIBER-009(3)
bool SchedulerSignal::wait(int32_t timeoutMs) noexcept {
  pollfd descriptor{};
  descriptor.fd = readFd;
  descriptor.events = POLLIN;

  int result = -1;
  do {
    result = ::poll(&descriptor, 1, timeoutMs);
  } while (result < 0 && errno == EINTR);

  if (result <= 0 ||
      (descriptor.revents & (POLLIN | POLLHUP | POLLERR)) == 0) {
    return false;
  }

  consume();
  return true;
}

int SchedulerSignal::nativeWaitFd() const noexcept {
  return readFd;
}

void SchedulerSignal::consume() noexcept {
  uint8_t buffer[64];
  for (;;) {
    const auto count = ::read(readFd, buffer, sizeof(buffer));
    if (count > 0)
      continue;
    if (count < 0 && errno == EINTR)
      continue;
    return;
  }
}

#endif

} // namespace caldril::vm
