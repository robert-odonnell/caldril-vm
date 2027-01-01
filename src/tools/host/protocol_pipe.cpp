#include "tools/host/protocol_pipe.h"

#include <array>
#include <cstring>
#include <streambuf>
#include <vector>

#if defined(_WIN32)
#include <Windows.h>
#else
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace caldril::host {

namespace {

#if defined(_WIN32)
using Channel = HANDLE;
// Not constexpr: the invalid handle is a cast from -1, not a constant.
const Channel kNoChannel = INVALID_HANDLE_VALUE;
#else
using Channel = int;
constexpr Channel kNoChannel = -1;
#endif

// A stream buffer over one duplex channel. Reads fill a buffer of their own;
// writes go straight out, because a protocol frame is already assembled in
// full before it is sent and nothing is gained by holding it back.
class ChannelBuffer : public std::streambuf {
public:
  explicit ChannelBuffer(Channel channel) : channel(channel) {
    setg(readBuffer.data(), readBuffer.data(), readBuffer.data());
  }

protected:
  int_type underflow() override {
    if (gptr() < egptr())
      return traits_type::to_int_type(*gptr());

    const auto read = readSome(readBuffer.data(), readBuffer.size());
    if (read <= 0)
      return traits_type::eof();

    setg(readBuffer.data(), readBuffer.data(), readBuffer.data() + read);
    return traits_type::to_int_type(*gptr());
  }

  std::streamsize xsputn(const char_type* text, std::streamsize size) override {
    return writeAll(text, size) ? size : 0;
  }

  int_type overflow(int_type character) override {
    if (traits_type::eq_int_type(character, traits_type::eof()))
      return traits_type::not_eof(character);
    const auto byte = traits_type::to_char_type(character);
    return writeAll(&byte, 1) ? character : traits_type::eof();
  }

private:
  std::streamsize readSome(char* into, std::size_t capacity) {
#if defined(_WIN32)
    DWORD read = 0;
    if (ReadFile(channel, into, static_cast<DWORD>(capacity), &read, nullptr) == 0)
      return 0;
    return static_cast<std::streamsize>(read);
#else
    for (;;) {
      const auto read = ::read(channel, into, capacity);
      if (read < 0 && errno == EINTR)
        continue;
      return read < 0 ? 0 : static_cast<std::streamsize>(read);
    }
#endif
  }

  bool writeAll(const char* text, std::streamsize size) {
    std::streamsize written = 0;
    while (written < size) {
#if defined(_WIN32)
      DWORD wrote = 0;
      if (WriteFile(channel, text + written, static_cast<DWORD>(size - written), &wrote,
                    nullptr) == 0 ||
          wrote == 0)
        return false;
#else
      const auto wrote = ::write(channel, text + written, static_cast<std::size_t>(size - written));
      if (wrote < 0 && errno == EINTR)
        continue;
      if (wrote <= 0)
        return false;
#endif
      written += static_cast<std::streamsize>(wrote);
    }
    return true;
  }

  Channel channel;
  std::array<char, 4096> readBuffer{};
};

class ChannelPipe : public ProtocolPipe {
public:
  ChannelPipe(Channel channel, std::string path)
      : channel(channel),
        path(std::move(path)),
        buffer(channel),
        stream(&buffer) {}

  ~ChannelPipe() override {
#if defined(_WIN32)
    if (channel != kNoChannel) {
      FlushFileBuffers(channel);
      DisconnectNamedPipe(channel);
      CloseHandle(channel);
    }
#else
    if (channel != kNoChannel)
      ::close(channel);
    if (!path.empty())
      ::unlink(path.c_str());
#endif
  }

  std::istream& in() override { return stream; }
  std::ostream& out() override { return stream; }

private:
  Channel channel;
  std::string path;
  ChannelBuffer buffer;
  std::iostream stream;
};

}  // namespace

std::unique_ptr<ProtocolPipe> ProtocolPipe::serve(const std::string& given,
                                                  std::string& error) {
#if defined(_WIN32)
  // A Windows pipe lives at `\\.\pipe\<name>`, which is unpleasant to type and
  // easy to lose a backslash from at a shell, so a bare name is taken to mean
  // a pipe of that name. A path that already names a location is left alone.
  const std::string path =
      given.find('\\') == std::string::npos && given.find('/') == std::string::npos
          ? "\\\\.\\pipe\\" + given
          : given;

  // One instance, byte mode: exactly one client drives one debugged program.
  const HANDLE pipe = CreateNamedPipeA(
      path.c_str(), PIPE_ACCESS_DUPLEX,
      PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 64 * 1024, 64 * 1024, 0,
      nullptr);
  if (pipe == INVALID_HANDLE_VALUE) {
    error = "could not create the protocol pipe '" + path + "'";
    return nullptr;
  }
  // A client that connected between creation and here is already connected,
  // which the API reports as this error rather than as success.
  if (ConnectNamedPipe(pipe, nullptr) == 0 && GetLastError() != ERROR_PIPE_CONNECTED) {
    CloseHandle(pipe);
    error = "no client connected to the protocol pipe '" + path + "'";
    return nullptr;
  }
  return std::make_unique<ChannelPipe>(pipe, path);
#else
  const std::string& path = given;
  const int listener = ::socket(AF_UNIX, SOCK_STREAM, 0);
  if (listener < 0) {
    error = "could not create the protocol socket";
    return nullptr;
  }

  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (path.size() >= sizeof(address.sun_path)) {
    ::close(listener);
    error = "the protocol socket path is too long: '" + path + "'";
    return nullptr;
  }
  std::memcpy(address.sun_path, path.c_str(), path.size());

  ::unlink(path.c_str());
  if (::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
      ::listen(listener, 1) != 0) {
    ::close(listener);
    error = "could not listen on the protocol socket '" + path + "'";
    return nullptr;
  }

  const int channel = ::accept(listener, nullptr, nullptr);
  ::close(listener);
  if (channel < 0) {
    ::unlink(path.c_str());
    error = "no client connected to the protocol socket '" + path + "'";
    return nullptr;
  }
  return std::make_unique<ChannelPipe>(channel, path);
#endif
}

}  // namespace caldril::host
