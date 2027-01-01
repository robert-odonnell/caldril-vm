// Program-wide shape identities (RMOD-IDENTITY-005,
// VM-LOAD-016): the coarsened runtime form of a TYPES kind-8 identity.
//
// A shape keeps exact member types for contracts; at run time each member is
// reduced to its carrier, and every shape with one runtime form is one
// runtime interface, whatever module spells it. Its slot contract is derived
// here from the identity, never trusted from a contributor. One C++
// implementation serves the reader, the loader, native and WASM.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "runtime/vm/module_image.h"

namespace caldril::vm {

// RMOD-IDENTITY-005(1). An empty name denotes an unassigned or reserved id.
const std::string& wellKnownSymbolName(uint32_t id);
const std::string& shapeKeyText(const ModuleImage& image, const RmodTypeRecord::ShapeMember& member);

// The carrier a member use travels as (D2): a non-nullable built-in scalar
// or string is its own; everything else is the nullable `object` carrier.
enum class ShapeCarrier : uint8_t { Bool, I32, U8, F32, I64, F64, String, Void, Object };

ShapeCarrier shapeCarrier(const ModuleImage& image, const RmodClosedTypeUse& use);

// The carrier's built-in type, and its text in runtime forms and names.
RmodBuiltInType shapeCarrierBuiltIn(ShapeCarrier carrier);
const char* shapeCarrierText(ShapeCarrier carrier);

// One derived slot: its parameters' carriers and its result's.
struct ShapeSlot {
  std::vector<ShapeCarrier> parameters;
  ShapeCarrier result = ShapeCarrier::Void;
};

// The slot contract, in member order: a property `x` with carrier `c` has
// `get:x(): c`, then `set:x(c): void`; a method has one slot over its
// parameters' carriers; an optional method has `has:m(): bool` first.
std::vector<ShapeSlot> shapeSlots(const ModuleImage& image, const RmodTypeRecord& shape);

// The runtime-form encoding: names (length-prefixed), kinds, optional-method
// flags and carriers. Readonly, an optional property's flag and exact types
// are not in it. The managed writer and verifier spell it byte for byte.
std::string shapeRuntimeForm(const ModuleImage& image, const RmodTypeRecord& shape);

// The runtime display name, such as `{area(): f64; kind: string; r: f64}`,
// truncated at 256 bytes.
std::string shapeDisplayName(const ModuleImage& image, const RmodTypeRecord& shape);

// D3: a shape is never the type of an executable position (a register,
// local or parameter slot; a field; a FUNCTIONS, TEMPLATES, VTABLES or ITABLES
// signature; an instantiation's type argument; a closure environment), nor a
// layout, a class, an interface's base, a native interface, a Type import's
// target, an exported type's definition or an EXPORT_CONFORMANCE row. The
// error is "vm.load: a shape is not a storage type".
bool validateShapePositions(const ModuleImage& image, std::string* outError);

}  // namespace caldril::vm
