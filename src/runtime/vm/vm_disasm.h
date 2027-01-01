// VM Bytecode Disassembler
//
// This header provides functions to convert VM bytecode back into
// human-readable assembly format. This is useful for debugging bytecode
// generation, inspecting compiled code, and understanding the VM's
// instruction encoding.

#pragma once
#include <string>
#include "common/source/source_manager.h"
#include "runtime/vm/module_image.h"

namespace caldril::vm {

// Disassemble a single VM function to human-readable format
// Returns a multi-line string showing each instruction with its operands
// If sources is provided, includes source location comments
std::string disasm(const VmFunction& fn, const SourceManager* sources = nullptr);
// Disassemble a VM function with module context for token type information
// When PROVIDERS instructions are encountered, looks up the token's type
// in the module's token section and includes it in the output
std::string disasm(const VmFunction& fn, const ModuleImage& module,
                   const SourceManager* sources = nullptr);
// Disassemble a module image: one summary line with its token count. The
// instructions are listed one function at a time (VM-DIAG-006).
std::string disasm(const ModuleImage& image);
// Show defining module type indices before the linker assigns runtime numbers.
std::string disasmRmodFunction(const ModuleImage& image, size_t index);

} // namespace caldril::vm
