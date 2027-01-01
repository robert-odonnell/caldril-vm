// Register moves keep their exact types (VM-VER-014), and so
// does what else writes a typed register.
//
// The verifier's kind rules (VM-VER-013, VM-VER-015)
// need only a function's declared slot kinds. This load-time pass adds what
// needs the linked program: the exact runtime type of each slot. Once runtime
// types and class chains are complete, every function with declared slot
// types is checked, a Transport staging cell never:
// - MOV, LD_LOCAL and ST_LOCAL are held to the types their slots declare
//   (VM-VER-014): a GenericAbi cell carries its exact type's representation,
//   two class slots must name the same class or one an ancestor of the other,
//   two array slots must have element types that can hold the same values,
//   and two function types must be able to hold the same closure: a closure
//   of one is callable through the other, which may take more parameters or
//   want no result
//   (VM-VER-017(3));
// - a constant or an integer result written into a GenericAbi cell of a
//   reference type, and a reference into one of a scalar type, are refused
//   (VM-VER-015(8));
// - LD_FIELD and ST_FIELD through a register of a class type move what the
//   field's slot holds, of a type that agrees with the field's
//   (VM-VER-016);
// - RET returns the function's declared type, and a call that writes its
//   result straight into a typed r0 writes its callee's declared type
//   (VM-VER-017(1), (2)), a struct as its box (VM-VER-020(1));
// - a CALL_CLOSURE that names its site signature is held to it: a function
//   type whose signature it is, agreeing with a typed closure or result
//   register
//   (VM-VER-019).
// A closed function's slot types come from its RMOD frame through the
// module's type mapping, a stamped body's from its instantiation. A function
// that declares no slot types (an in-memory test image) is not checked. One
// C++ implementation serves native and WASM.

#pragma once

#include <string>
#include <vector>

#include "runtime/vm/module_image.h"

namespace caldril::vm {

// Every function of every image, once `program`'s runtime types are built.
// The error is "vm.load: fn <name> <message> at pc=0x<pc>", for a move
// "<op> cannot move <source> into <destination> storage".
bool checkRegisterMoves(const std::vector<ModuleImage>& images,
                        const LoadedProgram& program,
                        std::string* outError);

// After checkRegisterMoves, what the verifier's run-time
// storage checks read, computed once by the same
// representation rules:
// - each function's register and local storage (a SlotStorage per slot), for
//   field and indirect access (VM-VAL-009);
// - each class layout's payload-slot storage, a type-parameter field at a
//   scalar type argument holding a scalar;
// - the pairs of a function type and a different closure's exposed function
//   type callable through it, over every function type of the program: what
//   a closure call (VM-EXEC-017), a type test or cast
//   (VM-LAYOUT-010(5)) and a promotion witness accept;
// 
// - whether each closure call's site discards the result (its signature
//   returns void or never, VM-EXEC-017(5)).
void prepareRunTimeSlotChecks(std::vector<ModuleImage>& images, LoadedProgram& program);

}  // namespace caldril::vm
