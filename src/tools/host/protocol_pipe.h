#pragma once

// A duplex byte channel that carries the Debug Adapter Protocol somewhere
// other than this process's standard streams.
//
// Serving the protocol on standard input and output costs the debugged
// program its console: one process has one standard input, and a program that
// reads a line would be reading the protocol. Moving the protocol onto a
// channel of its own leaves the standard streams to the program, so it runs
// in a terminal exactly as it does under the prompt — echo, raw keys and all.
//
// The channel is a named pipe on Windows and a Unix domain socket elsewhere.
// Both are addressed by a path the client already knows, because the client
// chose it and passed it on the command line.

#include <iostream>
#include <memory>
#include <string>

namespace caldril::host {

class ProtocolPipe {
public:
  virtual ~ProtocolPipe() = default;

  ProtocolPipe(const ProtocolPipe&) = delete;
  ProtocolPipe& operator=(const ProtocolPipe&) = delete;

  // Creates the endpoint at `path` and waits for one client to connect.
  // Returns nothing and sets `error` when the endpoint cannot be created or
  // no client arrives.
  static std::unique_ptr<ProtocolPipe> serve(const std::string& path, std::string& error);

  virtual std::istream& in() = 0;
  virtual std::ostream& out() = 0;

protected:
  ProtocolPipe() = default;
};

}  // namespace caldril::host
