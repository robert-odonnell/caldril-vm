#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

namespace caldril::host {

// Process console. Output is written synchronously. Input is read by a
// background thread, started on first use, into a buffer that the
// non-blocking queries read; a pending line read is answered as soon as a
// line (or the end of input) arrives, so no scheduler thread ever waits on
// stdin.
class Console {
public:
  Console();
  ~Console();

  Console(const Console&) = delete;
  Console& operator=(const Console&) = delete;

  void write(std::string_view text);
  void writeLine(std::string_view text);
  bool writeErrorLine(std::string_view text);
  void writeByte(int32_t byte);

  // Send output somewhere other than this process's stdout. A front end that
  // owns stdout itself — the debug adapter speaks a protocol over it — takes
  // the program's output this way instead. The sink may be called from any
  // isolate thread, under this console's output lock. Passing nothing
  // restores stdout.
  void sendOutputTo(std::function<void(std::string_view)> sink);

  // SERVICE-IO-001(1): an empty error sink restores process stderr.
  void sendErrorTo(std::function<void(std::string_view)> sink);

  // Give up this process's standard input: every read from here on reports
  // end of input, and the reader thread is never started. A front end that
  // owns standard input itself — the debug adapter reads protocol frames from
  // it — closes input this way, because a reader thread would otherwise race
  // the front end for the same handle and consume bytes that are not the
  // program's. Closing input twice is harmless.
  void closeInput();

  // Supply this console's input instead of the process's standard input: the
  // reader thread is never started, and reads report that nothing has arrived
  // yet rather than end of input, until pushInput says otherwise. A host with
  // no standard input to read — a browser page, whose input is a text box —
  // takes input this way rather than closing it, because a closed input is at
  // its end for good. Taking input twice is harmless.
  void takeInput();

  // Hand the console input bytes, as the reader thread would have read them,
  // and say whether that is the last of them. Taking input first is implied,
  // so a host that only ever pushes need not ask twice.
  void pushInput(const uint8_t* bytes, std::size_t size, bool endOfInput);

  // The next input byte, -1 when none has arrived yet, or -2 at end of input.
  int32_t tryReadChar();

  // True when a byte is buffered or input has ended.
  bool canRead();

  // Deliver the next line (without its line ending; the remainder at end of
  // input) now or once it arrives. deliver may run on the reader thread. A
  // waiter whose abandoned() turns true gives up its place without taking a
  // line.
  void readLine(std::function<void(std::string)> deliver,
                std::function<bool()> abandoned);

  struct InputState;

private:
  void ensureReader();

  std::mutex outputMutex;
  std::function<void(std::string_view)> outputSink;
  std::function<void(std::string_view)> errorSink;
  std::shared_ptr<InputState> input;
};

} // namespace caldril::host
