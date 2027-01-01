#pragma once

struct rill_machine;

namespace caldril::vm {
struct NativeCallSequence;
}

namespace caldril::host {

vm::NativeCallSequence& nativeCallSequence(rill_machine& machine) noexcept;

}  // namespace caldril::host
