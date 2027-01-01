// Console I/O
//
// Output goes straight to stdout under a lock. Input is owned by a reader
// thread that blocks on stdin and appends to a shared buffer; readers of the
// buffer never block. The reader state is shared with the thread, which is
// detached: a process that exits while the thread waits on stdin simply ends.

#include "stdhost/console.h"

#include <cstdint>
#include <cstdio>
#include <deque>
#include <iostream>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <conio.h>
#if !defined(NOMINMAX)
#define NOMINMAX
#endif
#include <Windows.h>
#else
#include <cerrno>
#include <unistd.h>
#endif

namespace caldril::host {

struct Console::InputState {
  std::mutex mutex;
  bool started = false;
  bool ended = false;
  std::deque<uint8_t> bytes;
  struct LineWaiter {
    std::function<void(std::string)> deliver;
    std::function<bool()> abandoned;
  };
  std::deque<LineWaiter> lineWaiters;

  // Drop waiters that stopped waiting. Caller holds mutex.
  void dropAbandoned() {
    while (!lineWaiters.empty() && lineWaiters.front().abandoned())
      lineWaiters.pop_front();
  }

  // Remove the next line from the buffer if one is complete, or the remainder
  // once input has ended. Caller holds mutex.
  bool takeLine(std::string& line) {
    for (std::size_t index = 0; index < bytes.size(); ++index) {
      if (bytes[index] != '\n')
        continue;
      line.clear();
      for (std::size_t at = 0; at < index; ++at) {
        if (bytes[at] != '\r')
          line.push_back(static_cast<char>(bytes[at]));
      }
      bytes.erase(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(index) + 1);
      return true;
    }
    if (!ended)
      return false;
    line.clear();
    for (const auto byte : bytes) {
      if (byte != '\r')
        line.push_back(static_cast<char>(byte));
    }
    bytes.clear();
    return true;
  }

  void append(const uint8_t* data, std::size_t size, bool endOfInput) {
    std::vector<std::pair<std::function<void(std::string)>, std::string>> ready;
    {
      const std::lock_guard lock(mutex);
      if (data != nullptr && size != 0)
        bytes.insert(bytes.end(), data, data + size);
      ended = ended || endOfInput;
      std::string line;
      dropAbandoned();
      while (!lineWaiters.empty() && takeLine(line)) {
        ready.emplace_back(std::move(lineWaiters.front().deliver), std::move(line));
        lineWaiters.pop_front();
        dropAbandoned();
      }
    }
    for (auto& [deliver, line] : ready)
      deliver(std::move(line));
  }
};

namespace {

#if !defined(RILL_VM_SINGLE_THREADED)

void readInput(std::shared_ptr<Console::InputState> state) {
  for (;;) {
    uint8_t chunk[4096];
    std::size_t count = 0;
    bool endOfInput = false;
#if defined(_WIN32)
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    if (input == nullptr || input == INVALID_HANDLE_VALUE) {
      endOfInput = true;
    } else if (GetConsoleMode(input, &mode) != 0 && (mode & ENABLE_LINE_INPUT) == 0) {
      // Only raw terminals need unechoed keystrokes. _getch disables line
      // editing and returns a bare CR for Enter, which cannot finish a line.
      const int value = _getch();
      if (value == EOF) {
        endOfInput = true;
      } else {
        chunk[0] = static_cast<uint8_t>(value);
        count = 1;
      }
    } else {
      // SERVICE-IO-006(2): let the console echo and edit the line, delivering
      // CRLF on Enter. ReadFile also preserves redirected input as bytes.
      DWORD read = 0;
      if (ReadFile(input, chunk, sizeof(chunk), &read, nullptr) == 0 || read == 0)
        endOfInput = true;
      count = read;
    }
#else
    const ssize_t read = ::read(STDIN_FILENO, chunk, sizeof(chunk));
    if (read < 0 && errno == EINTR)
      continue;
    if (read <= 0)
      endOfInput = true;
    else
      count = static_cast<std::size_t>(read);
#endif
    state->append(chunk, count, endOfInput);
    if (endOfInput)
      return;
  }
}

#endif

} // namespace

Console::Console() : input(std::make_shared<InputState>()) {}

Console::~Console() = default;

void Console::sendOutputTo(std::function<void(std::string_view)> sink) {
  const std::lock_guard lock(outputMutex);
  outputSink = std::move(sink);
}

void Console::sendErrorTo(std::function<void(std::string_view)> sink) {
  const std::lock_guard lock(outputMutex);
  errorSink = std::move(sink);
}

// SERVICE-IO-001(1): keep the text and its newline together.
bool Console::writeErrorLine(std::string_view text) try {
  const std::lock_guard lock(outputMutex);
  if (errorSink) {
    errorSink(text);
    errorSink("\n");
    return true;
  }
  std::cerr << text << '\n' << std::flush;
  return std::cerr.good();
} catch (...) {
  // A host-provided sink can report a write failure by throwing.
  return false;
}

void Console::write(std::string_view text) {
  const std::lock_guard lock(outputMutex);
  if (outputSink) {
    outputSink(text);
    return;
  }
  std::cout << text;
  std::cout.flush();
}

void Console::writeLine(std::string_view text) {
  const std::lock_guard lock(outputMutex);
  if (outputSink) {
    outputSink(text);
    outputSink("\n");
    return;
  }
  std::cout << text << "\n";
  std::cout.flush();
}

void Console::writeByte(int32_t byte) {
  const std::lock_guard lock(outputMutex);
  const char character = static_cast<char>(static_cast<unsigned char>(byte));
  if (outputSink) {
    outputSink(std::string_view(&character, 1));
    return;
  }
  std::cout.put(character);
  std::cout.flush();
}

void Console::ensureReader() {
  {
    const std::lock_guard lock(input->mutex);
    if (input->started)
      return;
    input->started = true;
  }
#if defined(RILL_VM_SINGLE_THREADED)
  // There is no thread to read standard input with, so input is at its end
  // from the start: a read answers rather than waiting for one that can never
  // arrive. This is what closeInput does, reached by having no reader instead
  // of by the host asking.
  input->append(nullptr, 0, true);
#else
  std::thread(readInput, input).detach();
#endif
}

void Console::closeInput() {
  {
    const std::lock_guard lock(input->mutex);
    // Marking input started is what keeps ensureReader from ever launching
    // the reader thread.
    input->started = true;
  }
  // Ending input answers the reads that follow, and any waiter already
  // queued, rather than leaving one outstanding forever.
  input->append(nullptr, 0, true);
}

void Console::takeInput() {
  const std::lock_guard lock(input->mutex);
  // Marking input started is what keeps ensureReader from starting the reader
  // thread, and -- where there is no thread to start -- from declaring input
  // over before the host has handed any across.
  input->started = true;
}

void Console::pushInput(const uint8_t* bytes, std::size_t size, bool endOfInput) {
  takeInput();
  input->append(bytes, size, endOfInput);
}

int32_t Console::tryReadChar() {
  ensureReader();
  const std::lock_guard lock(input->mutex);
  if (!input->bytes.empty()) {
    const auto byte = input->bytes.front();
    input->bytes.pop_front();
    return static_cast<int32_t>(byte);
  }
  return input->ended ? -2 : -1;
}

bool Console::canRead() {
  ensureReader();
  const std::lock_guard lock(input->mutex);
  return !input->bytes.empty() || input->ended;
}

// spec: VM-CONF-007(1)
void Console::readLine(
    std::function<void(std::string)> deliver, std::function<bool()> abandoned) {
  ensureReader();
  std::string line;
  {
    const std::lock_guard lock(input->mutex);
    input->dropAbandoned();
    if (!input->lineWaiters.empty() || !input->takeLine(line)) {
      input->lineWaiters.push_back(
          InputState::LineWaiter{std::move(deliver), std::move(abandoned)});
      return;
    }
  }
  deliver(std::move(line));
}

} // namespace caldril::host
