// Interface call sites (VM-LOAD-015).
//
// Every CALL_VIRT, CALL_IFACE and CALL_CLOSURE carries one indirect-call
// evidence record (a CALL_CLOSURE's is its site signature).
// The loader checks that evidence structurally for every body, resolves each
// CALL_IFACE's interface from it (closed bodies through the module's type
// mapping, template bodies per instantiation), keeps the interface of every
// raw-receiver (flags 1) site in its function's site table, and, once dispatch
// is complete, checks each site's slot and signature against its interface's
// program-wide contract. One C++ implementation serves native and WASM.

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "runtime/vm/module_image.h"

namespace caldril::vm {

// D3.1: exactly one record per CALL_VIRT, CALL_IFACE or CALL_CLOSURE of
// `code` (a CALL_CLOSURE's of kind Closure, slot 0, a signature taking the
// call's arguments after the closure), none anywhere else, no duplicates, the kind matching the opcode and the slot
// the encoded slot. Code that does not decode is left to the verifier.
bool indirectCallEvidenceIsValid(
    const std::vector<uint8_t>& code,
    const std::vector<RmodIndirectCallEvidence>& evidence);

// D3.1 for every closed function and template body of `image`; the error is
// "vm.load: indirect-call evidence is invalid".
bool validateModuleIndirectCallEvidence(const ModuleImage& image,
                                        std::string* outError);

using InterfaceSiteTypeResolver =
    std::function<std::optional<uint32_t>(const RmodTypeReference&)>;
using InterfaceSiteNullabilityResolver =
    std::function<RmodNullability(const RmodTypeReference&)>;

// Resolves ordinary virtual receiver classes (VM-VER-014(7)) and every
// CALL_IFACE record of one body (D3.2). Each raw-receiver interface site
// gets a site-table entry (sorted by pc), and every site a check for D3.3.
// Resolution can stamp instantiations, so it never holds a VmFunction: the
// caller stores the results. False when a type does not resolve (the
// resolver has set the error).
bool resolveReceiverSites(
    const std::vector<uint8_t>& code,
    const std::vector<RmodIndirectCallEvidence>& evidence,
    const InterfaceSiteTypeResolver& resolveType,
    const InterfaceSiteNullabilityResolver& resolveNullability,
    std::vector<VmFunction::ReceiverSite>& sites,
    std::vector<VmFunction::InterfaceCallCheck>& checks);

// D3.2's kind rule and D3.3's contract check, once dispatch is complete, for
// every function of every image; it clears the checks.
bool checkInterfaceCallSites(std::vector<ModuleImage>& images,
                             const LoadedProgram& program,
                             std::string* outError);

}  // namespace caldril::vm
