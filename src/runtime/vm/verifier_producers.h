// What writes a typed register keeps its kind (// VM-VER-015).
//
// VM-VER-013 holds a move to its two slots' kinds. This is the same rule for
// the other instructions that write bits into a register, or read them out of
// one, without a move: constants, the i32 and bool arithmetic, comparison and
// unary families, string constants, object construction, the indirect loads
// and stores, the one-slot field access, and a closure call's result. It needs
// only a function's declared register kinds and roles, so it runs with the
// rest of verification; what needs exact types runs at load
// (register_moves.h).
//
// Only Ordinary registers are held to it. A Transport register stays an
// untyped staging cell (VM-CAP-002(4)); a GenericAbi cell holds its exact
// type's representation, which only the loader knows.

#pragma once

#include <optional>
#include <string>

#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_decode.h"

namespace caldril::vm {

// The message for an instruction whose registers' kinds disagree with what it
// writes or reads, or nothing when they agree or the function declares no
// register kinds. The caller adds the function and pc.
std::optional<std::string> producerKindError(const VmFunction& fn, const DecodedInst& inst);

}  // namespace caldril::vm
