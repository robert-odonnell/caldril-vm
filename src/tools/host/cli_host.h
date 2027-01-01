#pragma once

// The command-line hosts (caldril-run, caldril-trace, caldril-debug): parse the command line, load the
// module graph, register the host services, bind root authority, and run the
// program, all through the Host ABI (caldril/caldril_host.h).

namespace caldril::host {

enum class CliMode {
  Run,    // caldril-run: the exit code is the entry's return value
  Trace,  // caldril-trace: also print every instruction boundary and the exit value
  Debug,  // caldril-debug: stop at instruction boundaries and take commands instead
};

int runCommandLine(const char* tool, int argc, char** argv, CliMode mode);

}  // namespace caldril::host
