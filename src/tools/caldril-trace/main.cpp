#include "tools/host/cli_host.h"

// spec: VM-DIAG-009(3)
int main(int argc, char** argv) {
  return caldril::host::runCommandLine("caldril-trace", argc, argv, caldril::host::CliMode::Trace);
}
