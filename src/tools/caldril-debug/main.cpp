#include "tools/host/cli_host.h"

// spec: VM-DIAG-009(4)
int main(int argc, char** argv) {
  return caldril::host::runCommandLine("caldril-debug", argc, argv, caldril::host::CliMode::Debug);
}
