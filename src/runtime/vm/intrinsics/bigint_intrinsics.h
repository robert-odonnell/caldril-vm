#pragma once

#include "intrinsic_handler.h"

namespace caldril::vm::intrinsics {

class BigIntHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  Step execute() override;

private:
  bigint::View operand(uint16_t argument);
  int32_t allocate(bigint::View value);
  void returnCell(VmCell value);
};

} // namespace caldril::vm::intrinsics
