#include <doctest.h>

#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <mutex>
#include <new>
#include <thread>
#include <sstream>
#include <streambuf>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "caldril/services.h"
#include "stdhost/console.h"
#include "stdhost/file_io_service.h"
#include "stdhost/fs.h"
#include "stdhost/host_services.h"
#include "stdhost/service_wire.h"

namespace caldril::host {

namespace {

class TemporaryDirectory final {
public:
  TemporaryDirectory() {
    static std::atomic<uint64_t> nextId{0};
    const auto id = nextId.fetch_add(1, std::memory_order_relaxed);
    pathValue = std::filesystem::temp_directory_path() /
        ("caldril-host-runtime-" + std::to_string(id));
    std::filesystem::create_directories(pathValue);
  }

  ~TemporaryDirectory() {
    std::error_code error;
    std::filesystem::remove_all(pathValue, error);
  }

  const std::filesystem::path& path() const { return pathValue; }

private:
  std::filesystem::path pathValue;
};

class CoutCapture final {
public:
  CoutCapture() : previous(std::cout.rdbuf(buffer.rdbuf())) {}
  ~CoutCapture() { std::cout.rdbuf(previous); }

  std::string str() const { return buffer.str(); }

private:
  std::ostringstream buffer;
  std::streambuf* previous;
};

enum class Outcome { Pending, Response, ServiceError, Dropped };

struct Completion {
  Outcome outcome = Outcome::Pending;
  int32_t error = 0;
  std::vector<uint8_t> response;
};

// A request answered by a service under test. The first answer wins, and a
// call released unanswered completes as dropped.
class TestCall final : public HostCall {
public:
  struct Box {
    std::mutex mutex;
    std::condition_variable changed;
    Completion completion;
    std::thread::id completionThread;
  };

  TestCall(HostRequest request, std::shared_ptr<Box> box)
      : request_(std::move(request)), box_(std::move(box)) {}
  ~TestCall() override { complete(Outcome::Dropped, 0, {}); }

  const HostRequest& request() const override { return request_; }
  bool respond(std::vector<uint8_t> response) override {
    return complete(Outcome::Response, 0, std::move(response));
  }
  bool fail(int32_t serviceError) override {
    return complete(Outcome::ServiceError, serviceError, {});
  }
  bool isEnded() const override {
    const std::lock_guard lock(box_->mutex);
    return box_->completion.outcome != Outcome::Pending;
  }

private:
  bool complete(Outcome outcome, int32_t error, std::vector<uint8_t> response) {
    const std::lock_guard lock(box_->mutex);
    if (box_->completion.outcome != Outcome::Pending)
      return false;
    box_->completion = Completion{outcome, error, std::move(response)};
    box_->completionThread = std::this_thread::get_id();
    box_->changed.notify_all();
    return true;
  }

  HostRequest request_;
  std::shared_ptr<Box> box_;
};

// Issue one request and wait (two seconds at most) for its answer.
Completion invoke(const std::shared_ptr<HostService>& service, HostRequest request) {
  auto box = std::make_shared<TestCall::Box>();
  service->onRequest(std::make_shared<TestCall>(std::move(request), box));
  std::unique_lock lock(box->mutex);
  box->changed.wait_for(lock, std::chrono::seconds(2),
                        [&] { return box->completion.outcome != Outcome::Pending; });
  return box->completion;
}

HostRequest fsRequest(
    services::fs::Op op, std::vector<uint8_t> bytes, uint64_t client = 1,
    uint32_t rights = services::kRightRead | services::kRightWrite) {
  HostRequest request;
  request.service = services::fs::kKind;
  request.op = static_cast<uint32_t>(op);
  request.rights = rights;
  request.client = client;
  request.bytes = std::move(bytes);
  return request;
}

HostRequest consoleRequest(services::console::Op op, std::vector<uint8_t> bytes) {
  HostRequest request;
  request.service = services::console::kKind;
  request.op = static_cast<uint32_t>(op);
  request.rights = services::kRightRead | services::kRightWrite;
  request.client = 1;
  request.bytes = std::move(bytes);
  return request;
}

HostRequest argsRequest(services::args::Op op, std::vector<uint8_t> bytes) {
  HostRequest request;
  request.service = services::args::kKind;
  request.op = static_cast<uint32_t>(op);
  request.rights = services::kRightInvoke;
  request.client = 1;
  request.bytes = std::move(bytes);
  return request;
}

void appendI32(std::vector<uint8_t>& bytes, int32_t value) {
  const auto bits = static_cast<uint32_t>(value);
  for (int shift = 0; shift < 32; shift += 8)
    bytes.push_back(static_cast<uint8_t>(bits >> shift));
}

std::vector<uint8_t> i32s(std::initializer_list<int32_t> values) {
  std::vector<uint8_t> bytes;
  for (const auto value : values)
    appendI32(bytes, value);
  return bytes;
}

// Wire v2: a variable-length field is a little-endian u32 byte length and then
// exactly that many bytes, wherever the field sits (CONTRACT-SERVICE-004).
void appendLength(std::vector<uint8_t>& bytes, uint32_t length) {
  appendI32(bytes, static_cast<int32_t>(length));
}

void appendVariable(std::vector<uint8_t>& bytes, std::string_view value) {
  appendLength(bytes, static_cast<uint32_t>(value.size()));
  bytes.insert(bytes.end(), value.begin(), value.end());
}

std::vector<uint8_t> variable(std::string_view value) {
  std::vector<uint8_t> bytes;
  appendVariable(bytes, value);
  return bytes;
}

std::vector<uint8_t> openRequest(int32_t mode, const std::filesystem::path& path) {
  auto bytes = i32s({mode});
  appendVariable(bytes, path.string());
  return bytes;
}

std::vector<uint8_t> writeRequest(int32_t handle, std::string_view data) {
  auto bytes = i32s({handle});
  appendVariable(bytes, data);
  return bytes;
}

int32_t responseI32(const Completion& completion) {
  REQUIRE(completion.response.size() >= 4);
  return static_cast<int32_t>(
      static_cast<uint32_t>(completion.response[0]) |
      (static_cast<uint32_t>(completion.response[1]) << 8) |
      (static_cast<uint32_t>(completion.response[2]) << 16) |
      (static_cast<uint32_t>(completion.response[3]) << 24));
}

// A response whose one field is a string or bytes: length, then the bytes.
std::string responseText(const Completion& completion) {
  const auto length = static_cast<std::size_t>(
      static_cast<uint32_t>(responseI32(completion)));
  REQUIRE(completion.response.size() == length + 4);
  return std::string(
      completion.response.begin() + 4, completion.response.end());
}

} // namespace

// spec: CONTRACT-SERVICE-004(2), CONTRACT-SERVICE-004(3)
TEST_CASE("Service wire round-trips every field type in contract order") {
  const std::vector<uint8_t> payload{0x00, 0xff, 0x7f};
  wire::Writer writer;
  writer.i32(-7)
      .text("path")
      .i64(-1234567890123LL)
      .bytes(payload)
      .f32(1.0f)
      .f64(-2.25)
      .text("")
      .i32(9);
  const auto message = writer.take();

  // A variable field is not confined to the end, and what follows it is read
  // as usual; the floats are their little-endian IEEE 754 patterns.
  CHECK(message[4] == 4);
  // 4 (i32) + 4 + 4 ("path") + 8 (i64) + 4 + 3 (payload) = 27.
  CHECK(std::vector<uint8_t>(message.begin() + 27, message.begin() + 31) ==
        std::vector<uint8_t>{0x00, 0x00, 0x80, 0x3f});
  CHECK(message.size() == 47);

  wire::Reader reader(message);
  int32_t first = 0;
  std::string text;
  int64_t wide = 0;
  std::vector<uint8_t> raw;
  float single = 0.0f;
  double wideFloat = 0.0;
  std::string empty = "untouched";
  int32_t last = 0;
  CHECK(reader.i32(first));
  CHECK(reader.text(text));
  CHECK(reader.i64(wide));
  CHECK(reader.bytes(raw));
  CHECK(reader.f32(single));
  CHECK(reader.f64(wideFloat));
  CHECK(reader.text(empty));
  CHECK(reader.i32(last));
  CHECK(reader.ok());
  CHECK(reader.remaining() == 0);

  CHECK(first == -7);
  CHECK(text == "path");
  CHECK(wide == -1234567890123LL);
  CHECK(raw == payload);
  CHECK(single == 1.0f);
  CHECK(wideFloat == -2.25);
  CHECK(empty.empty());
  CHECK(last == 9);
}

// spec: CONTRACT-SERVICE-004(3)
TEST_CASE("Service wire reader fails instead of reading past the message") {
  SUBCASE("a fixed field the message does not hold") {
    const std::vector<uint8_t> message{1, 2, 3};
    wire::Reader reader(message);
    int32_t value = 0;
    CHECK_FALSE(reader.i32(value));
    CHECK_FALSE(reader.ok());
  }

  SUBCASE("an i64 with only an i32 behind it") {
    const auto message = wire::Writer().i32(1).take();
    wire::Reader reader(message);
    int64_t value = 0;
    CHECK_FALSE(reader.i64(value));
    CHECK_FALSE(reader.ok());
  }

  SUBCASE("a length prefix that runs past the end") {
    std::vector<uint8_t> message;
    appendLength(message, 16);
    message.insert(message.end(), {'s', 'h', 'o', 'r', 't'});
    wire::Reader reader(message);
    std::string text = "untouched";
    CHECK_FALSE(reader.text(text));
    CHECK(text == "untouched");
    CHECK_FALSE(reader.ok());
  }

  SUBCASE("a length prefix no message could satisfy") {
    std::vector<uint8_t> message;
    appendLength(message, 0xffffffffu);
    wire::Reader reader(message);
    std::vector<uint8_t> raw;
    CHECK_FALSE(reader.bytes(raw));
    CHECK_FALSE(reader.ok());
  }

  SUBCASE("a failed read stays failed") {
    auto message = wire::Writer().i32(1).take();
    wire::Reader reader(message);
    int64_t wide = 0;
    int32_t narrow = 0;
    CHECK_FALSE(reader.i64(wide));
    // The first four bytes are still there, but a failed reader is done.
    CHECK_FALSE(reader.i32(narrow));
    CHECK(reader.remaining() == 0);
  }
}

// spec: CONTRACT-SERVICE-004(5)
TEST_CASE("Service wire reader ignores bytes beyond the fields it declares") {
  auto message = wire::Writer().text("hello").i32(3).take();
  message.insert(message.end(), {'l', 'a', 't', 'e', 'r'});

  wire::Reader reader(message);
  std::string text;
  int32_t value = 0;
  CHECK(reader.text(text));
  CHECK(reader.i32(value));
  CHECK(reader.ok());
  CHECK(text == "hello");
  CHECK(value == 3);
  // Append-only: a newer sender's fields are simply left unread.
  CHECK(reader.remaining() == 5);
}

TEST_CASE("Host console keeps concurrent line writes intact") {
  constexpr int32_t writerCount = 8;
  constexpr int32_t linesPerWriter = 64;
  std::string output;

  {
    CoutCapture capture;
    Console console;
    std::vector<std::future<void>> writers;
    writers.reserve(writerCount);
    for (int32_t writer = 0; writer < writerCount; ++writer) {
      writers.push_back(std::async(std::launch::async, [&, writer] {
        for (int32_t line = 0; line < linesPerWriter; ++line) {
          console.writeLine(
              "writer-" + std::to_string(writer) + "-line-" +
              std::to_string(line));
        }
      }));
    }
    for (auto& writer : writers)
      writer.get();
    output = capture.str();
  }

  std::unordered_set<std::string> actual;
  std::istringstream input(output);
  for (std::string line; std::getline(input, line);)
    actual.insert(std::move(line));

  REQUIRE(actual.size() == writerCount * linesPerWriter);
  for (int32_t writer = 0; writer < writerCount; ++writer) {
    for (int32_t line = 0; line < linesPerWriter; ++line) {
      CHECK(actual.contains(
          "writer-" + std::to_string(writer) + "-line-" +
          std::to_string(line)));
    }
  }
}

// spec: CONTRACT-SERVICE-004(3)
TEST_CASE("Host console writes exactly the text its request's length declares") {
  using Op = services::console::Op;
  HostServices host;
  auto console = std::make_shared<ConsoleService>(host.console);
  std::string output;

  {
    CoutCapture capture;
    // Trailing bytes stand for fields a newer contract version adds: the
    // console reads `text` by its length and ignores the rest.
    auto request = variable("hello");
    request.insert(request.end(), {'l', 'a', 't', 'e', 'r'});
    CHECK(invoke(console, consoleRequest(Op::Write, request)).outcome ==
          Outcome::Response);
    CHECK(invoke(console, consoleRequest(Op::WriteLine, variable("line"))).outcome ==
          Outcome::Response);
    CHECK(invoke(console, consoleRequest(Op::Write, variable(""))).outcome ==
          Outcome::Response);
    output = capture.str();
  }

  CHECK(output == "helloline\n");
}

// spec: SERVICE-IO-001(1), SERVICE-IO-004(2)
TEST_CASE("Console line writes reach their own sink after decoding") {
  using Op = services::console::Op;
  HostServices host;
  auto console = std::make_shared<ConsoleService>(host.console);
  std::string out, err;
  host.console.sendOutputTo([&](std::string_view text) { out.append(text); });
  host.console.sendErrorTo([&](std::string_view text) { err.append(text); });
  CHECK(invoke(console, consoleRequest(Op::WriteLine, variable("out"))).outcome == Outcome::Response);
  CHECK(invoke(console, consoleRequest(Op::WriteErrorLine, variable("err"))).outcome == Outcome::Response);
  CHECK(invoke(console, consoleRequest(Op::WriteErrorLine, variable(""))).outcome == Outcome::Response);
  const auto bad = invoke(console, consoleRequest(Op::WriteErrorLine, {5, 0, 0, 0, 'x'}));
  CHECK(bad.outcome == Outcome::ServiceError);
  CHECK(bad.error == static_cast<int32_t>(services::console::Error::BadRequest));
  host.console.sendErrorTo([](std::string_view) { throw std::ios_base::failure("closed"); });
  const auto failed = invoke(console, consoleRequest(Op::WriteErrorLine, variable("undelivered")));
  CHECK(failed.outcome == Outcome::ServiceError);
  CHECK(failed.error == static_cast<int32_t>(services::console::Error::IoFailed));
  CHECK(out == "out\n");
  CHECK(err == "err\n\n");
}

// spec: SERVICE-IO-004(2)
TEST_CASE("Host console rejects a malformed request instead of reading past it") {
  using Op = services::console::Op;
  const auto badRequest = static_cast<int32_t>(services::console::Error::BadRequest);
  HostServices host;
  auto console = std::make_shared<ConsoleService>(host.console);
  CoutCapture capture;

  SUBCASE("no length prefix at all") {
    const auto answer = invoke(console, consoleRequest(Op::Write, {}));
    CHECK(answer.outcome == Outcome::ServiceError);
    CHECK(answer.error == badRequest);
  }

  SUBCASE("a length that runs past the end") {
    std::vector<uint8_t> request;
    appendLength(request, 64);
    request.insert(request.end(), {'s', 'h', 'o', 'r', 't'});
    const auto answer = invoke(console, consoleRequest(Op::WriteLine, request));
    CHECK(answer.outcome == Outcome::ServiceError);
    CHECK(answer.error == badRequest);
  }

  SUBCASE("a length no message could satisfy") {
    std::vector<uint8_t> request;
    appendLength(request, 0xffffffffu);
    const auto answer = invoke(console, consoleRequest(Op::Write, request));
    CHECK(answer.outcome == Outcome::ServiceError);
    CHECK(answer.error == badRequest);
  }

  SUBCASE("a writeByte with a truncated i32") {
    const auto answer = invoke(console, consoleRequest(Op::WriteByte, {1, 2}));
    CHECK(answer.outcome == Outcome::ServiceError);
    CHECK(answer.error == badRequest);
  }

  CHECK(capture.str().empty());
}

// spec: CONTRACT-SERVICE-004(3)
TEST_CASE("Host console answers a line read with a length-prefixed line") {
  using Op = services::console::Op;
  HostServices host;
  // Without a console of its own the test would wait on this process's stdin.
  host.console.closeInput();
  auto console = std::make_shared<ConsoleService>(host.console);

  const auto line = invoke(console, consoleRequest(Op::ReadLine, {}));
  REQUIRE(line.outcome == Outcome::Response);
  CHECK(line.response == std::vector<uint8_t>{0, 0, 0, 0});
  CHECK(responseText(line).empty());

  const auto canRead = invoke(console, consoleRequest(Op::CanRead, {}));
  REQUIRE(canRead.outcome == Outcome::Response);
  CHECK(responseI32(canRead) == 1);
}

// spec: CONTRACT-SERVICE-004(3), CONTRACT-SERVICE-004(5), SERVICE-IO-004(2)
TEST_CASE("Host args service answers with length-prefixed values") {
  using Op = services::args::Op;
  HostServices host;
  host.args.set({"caldril-run", "one", ""});
  auto args = std::make_shared<ArgsService>(host.args);

  const auto count = invoke(args, argsRequest(Op::Count, {}));
  REQUIRE(count.outcome == Outcome::Response);
  CHECK(responseI32(count) == 3);

  // The index is followed by a byte no field of this contract declares.
  auto request = i32s({1});
  request.push_back(0);
  const auto value = invoke(args, argsRequest(Op::Get, request));
  REQUIRE(value.outcome == Outcome::Response);
  CHECK(responseText(value) == "one");

  const auto empty = invoke(args, argsRequest(Op::Get, i32s({2})));
  REQUIRE(empty.outcome == Outcome::Response);
  CHECK(empty.response == std::vector<uint8_t>{0, 0, 0, 0});

  const auto truncated = invoke(args, argsRequest(Op::Get, {0, 0}));
  CHECK(truncated.outcome == Outcome::ServiceError);
  CHECK(truncated.error == static_cast<int32_t>(services::args::Error::BadRequest));
}

// spec: SERVICE-IO-004(2)
TEST_CASE("Host file-system service rejects a malformed request instead of reading past it") {
  using Op = services::fs::Op;
  const auto badRequest = static_cast<int32_t>(services::fs::Error::BadRequest);
  TemporaryDirectory temporary;
  HostServices host;
  auto fs = std::make_shared<FileSystemService>(host.fs, host.fileIo);

  SUBCASE("an open whose path is missing") {
    const auto answer = invoke(fs, fsRequest(Op::Open, i32s({2})));
    CHECK(answer.outcome == Outcome::ServiceError);
    CHECK(answer.error == badRequest);
  }

  SUBCASE("an open whose path length runs past the end") {
    auto request = i32s({2});
    appendLength(request, 64);
    request.insert(request.end(), {'s', 'h', 'o', 'r', 't'});
    const auto answer = invoke(fs, fsRequest(Op::Open, request));
    CHECK(answer.outcome == Outcome::ServiceError);
    CHECK(answer.error == badRequest);
  }

  SUBCASE("an empty request where a handle belongs") {
    const auto answer = invoke(fs, fsRequest(Op::Close, {}));
    CHECK(answer.outcome == Outcome::ServiceError);
    CHECK(answer.error == badRequest);
  }

  SUBCASE("operations on a real handle") {
    const auto opened = invoke(
        fs, fsRequest(Op::Open, openRequest(2, temporary.path() / "malformed.bin")));
    REQUIRE(opened.outcome == Outcome::Response);
    const auto handle = responseI32(opened);

    // A write whose data length nothing could satisfy, one whose data is
    // shorter than it claims, a read with no count, and a seek with no whence.
    auto oversized = i32s({handle});
    appendLength(oversized, 0xffffffffu);
    oversized.insert(oversized.end(), {'a', 'b'});
    auto short_ = i32s({handle});
    appendLength(short_, 8);
    short_.insert(short_.end(), {'a', 'b'});
    const std::vector<std::vector<uint8_t>> malformed{
        oversized, short_, i32s({handle}), i32s({handle, 0})};
    const std::vector<services::fs::Op> ops{
        Op::Write, Op::Write, Op::Read, Op::Seek};
    for (std::size_t index = 0; index < malformed.size(); ++index) {
      const auto answer = invoke(fs, fsRequest(ops[index], malformed[index]));
      CHECK(answer.outcome == Outcome::ServiceError);
      CHECK(answer.error == badRequest);
    }

    CHECK(invoke(fs, fsRequest(Op::Close, i32s({handle}))).outcome ==
          Outcome::Response);
  }
}

// spec: CONTRACT-SERVICE-004(3)
TEST_CASE("Host file-system service reads a variable field by its length, not to the end") {
  using Op = services::fs::Op;
  TemporaryDirectory temporary;
  const auto path = temporary.path() / "prefixed.bin";
  HostServices host;
  auto fs = std::make_shared<FileSystemService>(host.fs, host.fileIo);

  // Bytes beyond the fields the contract declares are ignored, so the path
  // ends where its length says. Under the old trailing-field rule this would
  // have opened a file named "prefixed.bin and then some".
  auto opening = openRequest(2, path);
  const std::string trailing = " and then some";
  opening.insert(opening.end(), trailing.begin(), trailing.end());
  const auto opened = invoke(fs, fsRequest(Op::Open, opening));
  REQUIRE(opened.outcome == Outcome::Response);
  const auto handle = responseI32(opened);

  // Likewise a write payload: only the declared bytes reach the file.
  auto writing = writeRequest(handle, "caldril");
  appendI32(writing, 1234);
  const auto written = invoke(fs, fsRequest(Op::Write, writing));
  REQUIRE(written.outcome == Outcome::Response);
  CHECK(responseI32(written) == 7);

  // A zero-length payload is a write of nothing, not a malformed request.
  const auto nothing = invoke(fs, fsRequest(Op::Write, writeRequest(handle, "")));
  REQUIRE(nothing.outcome == Outcome::Response);
  CHECK(responseI32(nothing) == 0);
  CHECK(invoke(fs, fsRequest(Op::Close, i32s({handle}))).outcome ==
        Outcome::Response);

  REQUIRE(std::filesystem::exists(path));
  std::ifstream input(path, std::ios::binary);
  const std::string actual{
      std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
  CHECK(actual == "caldril");
}

// spec: SERVICE-IO-007
TEST_CASE("Host file handle table supports concurrent open and close") {
  constexpr int32_t workerCount = 8;
  constexpr int32_t filesPerWorker = 32;
  TemporaryDirectory temporary;
  FileSystem fileSystem;
  std::vector<std::future<bool>> workers;
  workers.reserve(workerCount);

  for (int32_t worker = 0; worker < workerCount; ++worker) {
    workers.push_back(std::async(std::launch::async, [&, worker] {
      for (int32_t file = 0; file < filesPerWorker; ++file) {
        const auto contents =
            "worker-" + std::to_string(worker) + "-file-" +
            std::to_string(file);
        const auto path = temporary.path() /
            (contents + ".bin");
        const auto handle = fileSystem.open(path.string(), 2);
        if (handle <= 0)
          return false;
        const auto written = fileSystem.write(
            handle,
            reinterpret_cast<const uint8_t*>(contents.data()),
            static_cast<int32_t>(contents.size()));
        fileSystem.close(handle);
        if (written != static_cast<int32_t>(contents.size()))
          return false;
      }
      return true;
    }));
  }

  for (auto& worker : workers)
    REQUIRE(worker.get());

  for (int32_t worker = 0; worker < workerCount; ++worker) {
    for (int32_t file = 0; file < filesPerWorker; ++file) {
      const auto contents =
          "worker-" + std::to_string(worker) + "-file-" +
          std::to_string(file);
      const auto path = temporary.path() / (contents + ".bin");
      std::ifstream input(path, std::ios::binary);
      const std::string actual{
          std::istreambuf_iterator<char>(input),
          std::istreambuf_iterator<char>()};
      CHECK(actual == contents);
    }
  }
}

// spec: SERVICE-IO-007(1)
TEST_CASE("Host file IO worker runs submitted work in order off the caller") {
  FileIoService worker;
  const auto caller = std::this_thread::get_id();
  std::mutex mutex;
  std::vector<int32_t> order;
  std::promise<void> done;
  for (int32_t index = 0; index < 8; ++index) {
    REQUIRE(worker.submit([&, index] {
      CHECK(std::this_thread::get_id() != caller);
      const std::lock_guard lock(mutex);
      order.push_back(index);
    }));
  }
  REQUIRE(worker.submit([&] { done.set_value(); }));
  REQUIRE(done.get_future().wait_for(std::chrono::seconds(2)) ==
          std::future_status::ready);
  CHECK(order == std::vector<int32_t>{0, 1, 2, 3, 4, 5, 6, 7});
}

// spec: SERVICE-IO-007(1)
TEST_CASE("Host file IO worker is whole before its thread reads it") {
  // The worker's thread starts in a member initializer. Built over storage
  // that is not zero, a thread that read a member before its initializer had
  // run would see a stopping flag of garbage and exit, and the work would
  // never run: on Linux, about half the time, every file request hung.
  for (int attempt = 0; attempt < 256; ++attempt) {
    alignas(FileIoService) unsigned char storage[sizeof(FileIoService)];
    std::memset(storage, 0xFF, sizeof storage);
    auto* worker = new (storage) FileIoService();
    std::promise<void> done;
    const bool submitted = worker->submit([&] { done.set_value(); });
    const auto status = submitted
        ? done.get_future().wait_for(std::chrono::seconds(2))
        : std::future_status::deferred;
    worker->~FileIoService();
    REQUIRE(submitted);
    REQUIRE(status == std::future_status::ready);
  }
}

// spec: CONTRACT-SERVICE-004(2)
TEST_CASE("Host file-system service round-trips open, write, seek, read, and close") {
  TemporaryDirectory temporary;
  const auto path = temporary.path() / "service.bin";
  HostServices host;
  auto fs = std::make_shared<FileSystemService>(host.fs, host.fileIo);
  using Op = services::fs::Op;

  const auto openedForWrite = invoke(fs, fsRequest(Op::Open, openRequest(2, path)));
  REQUIRE(openedForWrite.outcome == Outcome::Response);
  const auto writeHandle = responseI32(openedForWrite);
  const auto written = invoke(fs, fsRequest(Op::Write, writeRequest(writeHandle, "caldril")));
  REQUIRE(written.outcome == Outcome::Response);
  CHECK(responseI32(written) == 7);
  CHECK(invoke(fs, fsRequest(Op::Close, i32s({writeHandle}))).outcome ==
        Outcome::Response);

  const auto openedForRead = invoke(fs, fsRequest(Op::Open, openRequest(1, path)));
  REQUIRE(openedForRead.outcome == Outcome::Response);
  const auto readHandle = responseI32(openedForRead);
  const auto sought = invoke(fs, fsRequest(Op::Seek, i32s({readHandle, 1, 0})));
  REQUIRE(sought.outcome == Outcome::Response);
  CHECK(responseI32(sought) == 1);
  const auto read = invoke(fs, fsRequest(Op::Read, i32s({readHandle, 16})));
  REQUIRE(read.outcome == Outcome::Response);
  // The data a read answers with is length-prefixed like any variable field.
  CHECK(responseText(read) == "aldril");
  CHECK(invoke(fs, fsRequest(Op::Close, i32s({readHandle}))).outcome ==
        Outcome::Response);
}

// spec: SERVICE-IO-007(3), SERVICE-IO-007(4)
TEST_CASE("Host file handles belong to the isolate that opened them") {
  TemporaryDirectory temporary;
  HostServices host;
  auto fs = std::make_shared<FileSystemService>(host.fs, host.fileIo);
  using Op = services::fs::Op;

  const auto opened = invoke(
      fs, fsRequest(Op::Open, openRequest(2, temporary.path() / "owned.bin"), 1));
  REQUIRE(opened.outcome == Outcome::Response);
  const auto handle = responseI32(opened);

  const auto foreign = invoke(
      fs, fsRequest(Op::Read, i32s({handle, 4}), 2));
  CHECK(foreign.outcome == Outcome::ServiceError);
  CHECK(foreign.error == static_cast<int32_t>(services::fs::Error::InvalidHandle));
  CHECK(invoke(fs, fsRequest(Op::Close, i32s({handle}), 1)).outcome ==
        Outcome::Response);
}

// spec: SERVICE-IO-005(2)
TEST_CASE("Host file-system service enforces the binding's read and write rights") {
  TemporaryDirectory temporary;
  HostServices host;
  auto fs = std::make_shared<FileSystemService>(host.fs, host.fileIo);
  using Op = services::fs::Op;

  const auto denied = invoke(
      fs, fsRequest(Op::Open, openRequest(2, temporary.path() / "denied.bin"), 1,
                    services::kRightRead));
  CHECK(denied.outcome == Outcome::ServiceError);
  CHECK(denied.error == static_cast<int32_t>(services::fs::Error::Denied));
}

// spec: SERVICE-IO-008, CONTRACT-SERVICE-002
TEST_CASE("Host file-system service closes a handle whose open response was discarded") {
  TemporaryDirectory temporary;
  const auto abandonedPath = temporary.path() / "abandoned.bin";
  const auto replacementPath = temporary.path() / "replacement.bin";
  HostServices host;
  auto fs = std::make_shared<FileSystemService>(host.fs, host.fileIo);
  using Op = services::fs::Op;

  const auto request = fsRequest(Op::Open, openRequest(2, abandonedPath));
  const auto opened = invoke(fs, request);
  REQUIRE(opened.outcome == Outcome::Response);
  const auto abandonedHandle = responseI32(opened);

  // The VM discards a response whose requester stopped waiting.
  fs->onDiscarded(request, opened.response);

  const auto replacementHandle = host.fs.open(replacementPath.string(), 2);
  CHECK(replacementHandle == abandonedHandle);
  host.fs.close(replacementHandle);
}

// spec: HOST-NATIVE-004(2)
TEST_CASE("Host file-system service closes a file whose close request ended before it ran") {
  TemporaryDirectory temporary;
  HostServices host;
  auto fs = std::make_shared<FileSystemService>(host.fs, host.fileIo);
  using Op = services::fs::Op;
  const auto handle = responseI32(invoke(fs, fsRequest(Op::Open, openRequest(2, temporary.path() / "kept.bin"))));

  std::promise<void> release;
  REQUIRE(host.fileIo.submit([released = release.get_future().share()] { released.wait(); }));
  const auto close = std::make_shared<TestCall>(fsRequest(Op::Close, i32s({handle})), std::make_shared<TestCall::Box>());
  fs->onRequest(close);
  close->fail(1); // The shutdown that ends it.
  release.set_value();
  // The worker is ordered, so this answer comes after the close.
  invoke(fs, fsRequest(Op::Seek, {}));

  const auto replacement = host.fs.open((temporary.path() / "replacement.bin").string(), 2);
  CHECK(replacement == handle);
  host.fs.close(replacement);
}

// spec: SERVICE-IO-007(2)
TEST_CASE("Host file streams serialize concurrent writes to one handle") {
  constexpr int32_t writerCount = 8;
  constexpr int32_t recordsPerWriter = 128;
  constexpr int32_t payloadSize = 63;
  TemporaryDirectory temporary;
  const auto path = temporary.path() / "shared.bin";
  FileSystem fileSystem;
  const auto handle = fileSystem.open(path.string(), 2);
  REQUIRE(handle > 0);

  std::vector<std::future<bool>> writers;
  writers.reserve(writerCount);
  for (int32_t writer = 0; writer < writerCount; ++writer) {
    writers.push_back(std::async(std::launch::async, [&, writer] {
      std::string record(
          static_cast<std::size_t>(payloadSize),
          static_cast<char>('A' + writer));
      record.push_back('\n');
      for (int32_t index = 0; index < recordsPerWriter; ++index) {
        const auto written = fileSystem.write(
            handle,
            reinterpret_cast<const uint8_t*>(record.data()),
            static_cast<int32_t>(record.size()));
        if (written != static_cast<int32_t>(record.size()))
          return false;
      }
      return true;
    }));
  }

  for (auto& writer : writers)
    REQUIRE(writer.get());
  fileSystem.close(handle);

  std::ifstream input(path, std::ios::binary);
  int32_t recordCount = 0;
  for (std::string record; std::getline(input, record);) {
    REQUIRE(record.size() == payloadSize);
    const auto value = record.front();
    CHECK(value >= 'A');
    CHECK(value < 'A' + writerCount);
    CHECK(record.find_first_not_of(value) == std::string::npos);
    ++recordCount;
  }
  CHECK(recordCount == writerCount * recordsPerWriter);
}

// spec: SERVICE-IO-004(1)
TEST_CASE("World services reject unknown operations with their contract-declared error") {
  HostServices host;
  HostRequest request;
  request.op = 0xffffffffu;
  request.rights = services::kRightRead | services::kRightWrite | services::kRightInvoke;
  const auto checkError = [&](const std::shared_ptr<HostService>& service, uint8_t kind, int32_t expected) {
    request.service = kind;
    const auto answer = invoke(service, request);
    CHECK(answer.outcome == Outcome::ServiceError);
    CHECK(answer.error == expected);
  };
  checkError(std::make_shared<ConsoleService>(host.console), services::console::kKind,
             static_cast<int32_t>(services::console::Error::BadRequest));
  checkError(std::make_shared<FileSystemService>(host.fs, host.fileIo), services::fs::kKind,
             static_cast<int32_t>(services::fs::Error::BadRequest));
  checkError(std::make_shared<ClockService>(host.time), services::clock::kKind,
             static_cast<int32_t>(services::clock::Error::BadRequest));
  checkError(std::make_shared<ArgsService>(host.args), services::args::kKind,
             static_cast<int32_t>(services::args::Error::BadRequest));
}

// spec: CONTRACT-SERVICE-004(5)
TEST_CASE("A fixed wall clock serves signed Unix milliseconds per host") {
  HostServices a, b;
  a.time.fixWallMs(-1234567890123);
  b.time.fixWallMs(0);
  HostRequest read;
  read.service = services::clock::kKind;
  read.rights = services::kRightInvoke;
  read.op = static_cast<uint32_t>(services::clock::Op::WallMs);
  const auto clock = std::make_shared<ClockService>(a.time);
  const auto answer = invoke(clock, read);
  REQUIRE(answer.outcome == Outcome::Response);
  CHECK(answer.response == wire::Writer().i64(-1234567890123).take());
  CHECK(invoke(std::make_shared<ClockService>(b.time), read).response ==
        wire::Writer().i64(0).take());
  read.op = static_cast<uint32_t>(services::clock::Op::NowMs);
  CHECK(invoke(clock, read).response != answer.response);
}

// spec: SERVICE-IO-006(1)
TEST_CASE("Nonblocking world operations complete before returning to the caller") {
  HostServices host;
  host.console.closeInput();
  host.console.sendOutputTo([](std::string_view) {});
  auto console = std::make_shared<ConsoleService>(host.console);
  auto clock = std::make_shared<ClockService>(host.time);
  auto args = std::make_shared<ArgsService>(host.args);
  const auto checkInline = [](const std::shared_ptr<HostService>& service, HostRequest request) {
    auto box = std::make_shared<TestCall::Box>();
    service->onRequest(std::make_shared<TestCall>(std::move(request), box));
    const std::lock_guard lock(box->mutex);
    CHECK(box->completion.outcome == Outcome::Response);
    CHECK(box->completionThread == std::this_thread::get_id());
  };
  checkInline(console, consoleRequest(services::console::Op::Write, variable("text")));
  checkInline(console, consoleRequest(services::console::Op::WriteLine, variable("line")));
  checkInline(console, consoleRequest(services::console::Op::WriteByte, i32s({65})));
  checkInline(console, consoleRequest(services::console::Op::CanRead, {}));
  checkInline(console, consoleRequest(services::console::Op::TryReadChar, {}));
  HostRequest now;
  now.service = services::clock::kKind;
  now.op = static_cast<uint32_t>(services::clock::Op::NowMs);
  now.rights = services::kRightInvoke;
  checkInline(clock, now);
  now.op = static_cast<uint32_t>(services::clock::Op::WallMs);
  checkInline(clock, now);
  checkInline(args, argsRequest(services::args::Op::Count, {}));
  checkInline(args, argsRequest(services::args::Op::Get, i32s({0})));
}

// spec: SERVICE-IO-006(3)
TEST_CASE("Every file operation queues on the file worker without blocking its caller") {
  HostServices host;
  auto service = std::make_shared<FileSystemService>(host.fs, host.fileIo);
  std::promise<void> release;
  const auto released = release.get_future().share();
  REQUIRE(host.fileIo.submit([released] { released.wait(); }));
  std::vector<std::shared_ptr<TestCall::Box>> requests;
  for (const auto op : {services::fs::Op::Open, services::fs::Op::Close,
                       services::fs::Op::Read, services::fs::Op::Write, services::fs::Op::Seek}) {
    auto box = std::make_shared<TestCall::Box>();
    service->onRequest(std::make_shared<TestCall>(fsRequest(op, {}), box));
    requests.push_back(box);
    const std::lock_guard lock(box->mutex);
    CHECK(box->completion.outcome == Outcome::Pending);
  }
  // The caller reached this point while the worker was held on an independent job.
  release.set_value();
  for (const auto& box : requests) {
    std::unique_lock lock(box->mutex);
    REQUIRE(box->changed.wait_for(lock, std::chrono::seconds(2), [&] {
      return box->completion.outcome != Outcome::Pending;
    }));
    CHECK(box->completionThread != std::this_thread::get_id());
    CHECK(box->completion.outcome == Outcome::ServiceError);
    CHECK(box->completion.error == static_cast<int32_t>(services::fs::Error::BadRequest));
  }
}

} // namespace caldril::host
