#pragma once

#include "intrinsic_handler.h"

#include "runtime/vm/utf16_text.h"

namespace caldril::vm::intrinsics {

class RegexHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  Step execute() override;

private:
  utf16::Text units(int32_t handle);
};

} // namespace caldril::vm::intrinsics
