#include "stdhost/terminal.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#if defined(_WIN32)
#include <Windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <csignal>
#include <termios.h>
#include <unistd.h>
#endif

namespace caldril::host {
namespace {

#if defined(_WIN32)
HANDLE inputHandle = INVALID_HANDLE_VALUE;
DWORD originalMode = 0;
std::atomic_bool hasOriginalMode{false};

void restoreTerminal() {
  if (hasOriginalMode.exchange(false)) {
    SetConsoleMode(inputHandle, originalMode);
  }
}

BOOL WINAPI handleConsoleSignal(DWORD signal) {
  switch (signal) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
    case CTRL_LOGOFF_EVENT:
    case CTRL_SHUTDOWN_EVENT:
      restoreTerminal();
      return FALSE;
    default:
      return FALSE;
  }
}
#else
termios originalMode{};
std::atomic_bool hasOriginalMode{false};

void restoreTerminal() {
  if (hasOriginalMode.exchange(false)) {
    ::tcsetattr(STDIN_FILENO, TCSANOW, &originalMode);
  }
}

void handleTerminalSignal(int signal) {
  restoreTerminal();
  std::_Exit(128 + signal);
}
#endif

} // namespace

void enableRawConsoleIfTerminal() {
  static std::mutex mutex;
  static bool enabled = false;
  const std::lock_guard lock(mutex);
  if (enabled)
    return;

#if defined(_WIN32)
  inputHandle = GetStdHandle(STD_INPUT_HANDLE);
  if (inputHandle == nullptr || inputHandle == INVALID_HANDLE_VALUE)
    return;

  DWORD mode = 0;
  if (GetConsoleMode(inputHandle, &mode) == 0)
    return;

  originalMode = mode;
  hasOriginalMode = true;
  const DWORD rawMode = mode & ~(ENABLE_ECHO_INPUT | ENABLE_LINE_INPUT);
  if (SetConsoleMode(inputHandle, rawMode) == 0) {
    hasOriginalMode = false;
    return;
  }
  SetConsoleCtrlHandler(handleConsoleSignal, TRUE);
#else
  if (::isatty(STDIN_FILENO) == 0)
    return;

  termios mode{};
  if (::tcgetattr(STDIN_FILENO, &mode) != 0)
    return;

  originalMode = mode;
  hasOriginalMode = true;
  mode.c_lflag &= static_cast<tcflag_t>(~(ICANON | ECHO));
  mode.c_cc[VMIN] = 0;
  mode.c_cc[VTIME] = 0;
  if (::tcsetattr(STDIN_FILENO, TCSANOW, &mode) != 0) {
    hasOriginalMode = false;
    return;
  }
  std::signal(SIGINT, handleTerminalSignal);
  std::signal(SIGTERM, handleTerminalSignal);
  std::signal(SIGHUP, handleTerminalSignal);
#endif

  std::atexit(restoreTerminal);
  enabled = true;
}

bool standardStreamsAreTerminal() {
#if defined(_WIN32)
  DWORD mode = 0;
  return GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) != 0 &&
         GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &mode) != 0;
#else
  return ::isatty(STDIN_FILENO) != 0 && ::isatty(STDOUT_FILENO) != 0;
#endif
}

void useBinaryStandardStreams() {
#if defined(_WIN32)
  ::_setmode(::_fileno(stdin), _O_BINARY);
  ::_setmode(::_fileno(stdout), _O_BINARY);
#endif
}

} // namespace caldril::host
