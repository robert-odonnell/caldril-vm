#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/vm_exec_state.h"
#include "runtime/vm/vm_traps.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/preparation_work.h"

namespace caldril::vm::intrinsics {

using caldril::vm::ValueContext;
using caldril::vm::ControlContext;
using caldril::vm::Step;
using caldril::vm::FiberStop;
using caldril::vm::TrapCode;

class IntrinsicHandler {
protected:
  ValueContext& v;
  ControlContext& c;
  
public:
  IntrinsicHandler(ValueContext& valueCtx, ControlContext& controlCtx)
    : v(valueCtx), c(controlCtx) {}
  
  virtual ~IntrinsicHandler() = default;
  
  virtual Step execute() = 0;
  
protected:
  void validateReference(int32_t value) {
    if (isAbsentHandle(value))
      return;
    const auto index = static_cast<uint32_t>(value) >> 2;
    bool valid = false;
    if (value > 0 && index != 0) {
      switch (static_cast<RefTag>(value & kRefTagMask)) {
        case RefTag::Str: {
          std::string_view text;
          valid = v.memory.tryGetString(index, text);
          break;
        }
        case RefTag::Arr: {
          IMemoryManager::ArrayView array{};
          valid = v.memory.tryGetArray(index, array);
          break;
        }
        case RefTag::Obj: {
          IMemoryManager::ObjectView object{};
          valid = v.memory.tryGetObject(index, object);
          break;
        }
      }
    }
    if (!valid)
      trap(TrapCode::InvalidHandle, "invalid runtime value handle");
  }

  void visit() {
    PreparationWork::debit(1);
    metering::visitGraphNode();
  }

  void meterBytes(uint64_t bytes) {
    PreparationWork::debit(bytes);
    textScan_.examine(bytes);
  }

  metering::ScanTally textScan_;

  [[noreturn]] void trap(TrapCode code, std::string reason) {
    throw TrapException(c.instPc, code, std::move(reason));
  }
};

} // namespace caldril::vm::intrinsics
