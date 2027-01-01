#pragma once

#include "intrinsic_handler.h"

namespace caldril::vm::intrinsics {

class ByteViewsHandler final : public IntrinsicHandler {
public:
  using IntrinsicHandler::IntrinsicHandler;
  Step execute() override;

private:
  using Kind = byte_views::Kind;
  using View = byte_views::View;
  struct Span {
    View view;
    std::span<uint8_t> bytes;
  };
  struct Lane {
    std::span<uint8_t> bytes;
    Kind kind;
    bool little;
  };

  uint32_t token(int32_t handle);
  uint32_t nominal(int32_t kind);
  std::span<uint8_t> buffer(int32_t handle);
  Span span(int32_t handle, bool permitDataView = false);
  Lane element(int32_t handle, double index, int32_t dataKind, bool little, bool bigInt);
  bigint::View integer(uint16_t argument);
  double number(uint16_t argument) const;
  void result(VmCell bits, bool allocated = false);
  bool set(Span destination, Span source, double index);
};

} // namespace caldril::vm::intrinsics
