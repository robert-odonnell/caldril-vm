#pragma once

#include "intrinsic_handler.h"

namespace caldril::vm::intrinsics {

class ReadJsonHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  Step execute() override;
};

class RenderValueHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  Step execute() override;
};

} // namespace caldril::vm::intrinsics
