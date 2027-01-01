#include <cstdint>
#include <iostream>
#include <vector>

#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_opcodes.h"

namespace {

void appendU16(std::vector<uint8_t>& code, uint16_t value) {
  code.push_back(static_cast<uint8_t>(value));
  code.push_back(static_cast<uint8_t>(value >> 8U));
}

void appendI32(std::vector<uint8_t>& code, int32_t value) {
  const auto bits = static_cast<uint32_t>(value);
  code.push_back(static_cast<uint8_t>(bits));
  code.push_back(static_cast<uint8_t>(bits >> 8U));
  code.push_back(static_cast<uint8_t>(bits >> 16U));
  code.push_back(static_cast<uint8_t>(bits >> 24U));
}

} // namespace

int main() {
  caldril::vm::VmFunction function;
  function.name = "main";
  function.regCount = 1;
  function.code.push_back(static_cast<uint8_t>(caldril::vm::Op::I32_CONST));
  appendU16(function.code, 0);
  appendI32(function.code, 42);
  function.code.push_back(static_cast<uint8_t>(caldril::vm::Op::RET));
  appendU16(function.code, 0);

  // spec: VM-DIAG-001(1)
  int traceCount = 0;
  caldril::vm::VmHost host;
  host.trace = [&traceCount](const caldril::vm::VmStepInfo&) { ++traceCount; };
  const auto result = caldril::vm::exec(function, host);
  if (result.trapped) {
    std::cerr << "unexpected trap: " << result.trapMsg << '\n';
    return 1;
  }
  if (result.value != 42) {
    std::cerr << "expected 42, got " << result.value << '\n';
    return 1;
  }
  if (traceCount != 2) {
    std::cerr << "expected two trace events, got " << traceCount << '\n';
    return 1;
  }

  return 0;
}
