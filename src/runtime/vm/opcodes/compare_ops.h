#pragma once

#include "runtime/vm/opcodes/opcode_handler.h"
#include "runtime/vm/memory/handles.h"
#include <string_view>

namespace caldril::vm::opcodes {

// Comparison Operations

// spec: OPCODE-009(1): the question every `== null` asks, in one instruction.
class IsAbsentHandler : public UnaryOpHandler {
public:
  using UnaryOpHandler::UnaryOpHandler;
protected:
  int32_t compute(int32_t value, uint32_t) override { return isAbsentHandle(value) ? 1 : 0; }
};

class I32EqHandler : public CompareOpHandler {
public:
  using CompareOpHandler::CompareOpHandler;
protected:
  bool compare(int32_t lhs, int32_t rhs, uint32_t) override {
    return lhs == rhs;
  }
};

class I32NeHandler : public CompareOpHandler {
public:
  using CompareOpHandler::CompareOpHandler;
protected:
  bool compare(int32_t lhs, int32_t rhs, uint32_t) override {
    return lhs != rhs;
  }
};

class I32LtHandler : public CompareOpHandler {
public:
  using CompareOpHandler::CompareOpHandler;
protected:
  bool compare(int32_t lhs, int32_t rhs, uint32_t) override {
    return lhs < rhs;
  }
};

class BoolAndHandler : public CompareOpHandler {
public:
  using CompareOpHandler::CompareOpHandler;
protected:
  bool compare(int32_t lhs, int32_t rhs, uint32_t) override {
    return (lhs != 0) && (rhs != 0);
  }
};

class BoolOrHandler : public CompareOpHandler {
public:
  using CompareOpHandler::CompareOpHandler;
protected:
  bool compare(int32_t lhs, int32_t rhs, uint32_t) override {
    return (lhs != 0) || (rhs != 0);
  }
};

class BoolNotHandler : public UnaryOpHandler {
public:
  using UnaryOpHandler::UnaryOpHandler;
protected:
  int32_t compute(int32_t value, uint32_t) override {
    return (value == 0) ? 1 : 0;
  }
};

// String equality comparison
class StrEqHandler : public CompareOpHandler {
public:
  using CompareOpHandler::CompareOpHandler;
protected:
  bool compare(int32_t lhs, int32_t rhs, uint32_t pc) override {
    HandleError err{};
    std::string_view lhsText;
    std::string_view rhsText;
    if (!getStringView(&ctx.memory, lhs, lhsText, err) ||
        !getStringView(&ctx.memory, rhs, rhsText, err)) {
      trap(pc, err.code, err.reason);
    }
    return lhsText.size() == rhsText.size() &&
           metering::compareBytes(lhsText, rhsText) == 0;
  }
};

} // namespace caldril::vm::opcodes
