// Module-scoped error codes and the exception payload.
//
// A program-defined code is a declaration of a module: its identity is the
// defining module's identity with a namespace path and a name, and it may
// name a payload type, a class every throw of the code carries an instance
// of. The loader links every module's ERROR_CODES into one program-wide
// table (VM-LOAD-017); THROW, handlers, reports and the payload contract read
// it (VM-TRAP-005, VM-TRAP-014, VM-TRAP-015).

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_cell.h"

namespace caldril::vm {

class IMemoryManager;

// Link every ERROR_CODES table of the program (VM-LOAD-017):
// - definitions receive runtime ids from kFirstProgramRuntimeCode upward, in
//   the canonical order of their identity keys, so ids do not depend on the
//   order modules are loaded in;
// - an ErrorCode import resolves by identity against an exported definition,
//   with ErrorCodeImportNotFound, ErrorCodeNotExported and
//   ErrorCodePayloadMismatch as its distinct failures;
// - every catch handler's code operand is resolved once into its runtime code
//   (VmHandler::catchRuntimeCode).
// Runs once every type is linked and every template body is stamped.
bool linkErrorCodes(std::vector<ModuleImage>& images, LoadedProgram& out, std::string* error);

// The runtime code a code operand names in module `moduleIndex`, or 0 when
// the operand names nothing (the verifier and the loader refuse such operands).
uint32_t resolveCodeOperand(const LoadedProgram& program, uint16_t moduleIndex, uint16_t operand);

// Whether a THROW of `code` may carry `payload` (0 for none), as VM-TRAP-015
// requires: a code with a payload type needs a non-null instance of that
// class or a subclass; any other code needs no payload. On failure `reason`
// says why, for the TypeMismatch hard trap.
bool payloadMeetsContract(const LoadedProgram& program, const IMemoryManager& memory,
                          uint32_t code, VmCell payload, std::string& reason);

// The text a code operand prints as in a disassembly: a catalogue code's
// name, an ERROR_CODES definition's display name, or an import's identity.
std::string codeOperandText(const ModuleImage& image, uint16_t operand);

} // namespace caldril::vm
