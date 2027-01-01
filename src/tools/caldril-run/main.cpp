#include "tools/host/cli_host.h"

// spec: VM-DIAG-009(2)
int main(int argc, char** argv) {
  return caldril::host::runCommandLine("caldril-run", argc, argv, caldril::host::CliMode::Run);
}
