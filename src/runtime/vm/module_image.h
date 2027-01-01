// VM Module Image and Program Loading
//
// This file defines the structures that make up a VM module image and
// the loaded program. These structures represent the compiled form of
// Caldril code, ready for execution by the VM.
//
// Key structures:
// - VmFunction: A compiled function with bytecode and metadata
// - VmModule: A single compilation module with functions and types
// - ModuleImage: Serialized module for loading/linking
// - LoadedProgram: Fully loaded and linked program ready for execution

#pragma once
#include "runtime/vm/check_site.h"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <array>
#include <memory>
#include <vector>
#include <algorithm>
#include <bit>
#include <map>
#include "common/source/source_manager.h"

namespace caldril::vm {

struct LoadDetails;

// VmValueType: Value type tags for VM registers/locals
//
// These type tags are used by the verifier and runtime to track
// what kind of value is stored in each register/local.
// These tags are the verifier-visible RMOD value kinds.
enum class VmValueType : uint8_t {
  I32,     // 32-bit integer
  Bool,    // Boolean
  String,  // String reference
  Array,   // Array reference
  Handle,  // Object handle (generic reference)
  Object,  // Class instance reference
  TypeId = 7, // Type ID (for type operations); 6, an address, is retired, and hosts see these numbers
  Cap = 9,     // Capability: opaque authority-table handle, never traced
  U8,      // Unsigned byte, zero-extended in its slot
  F32,     // IEEE 754 binary32 bit pattern
  I64,     // 64-bit integer: a whole cell
  F64      // IEEE 754 binary64 bit pattern: a whole cell
};

enum class RmodValueSlotRole : uint8_t;

// Check if a VmValueType is a reference type (requires GC marking)
inline bool isRefValueType(VmValueType type) {
  switch (type) {
    case VmValueType::String:
    case VmValueType::Array:
    case VmValueType::Handle:
    case VmValueType::Object:
      return true;
    case VmValueType::I32:
    case VmValueType::Bool:
    case VmValueType::TypeId:
    case VmValueType::Cap:
    case VmValueType::U8:
    case VmValueType::F32:
    case VmValueType::I64:
    case VmValueType::F64:
      return false;
  }
  return false;
}

// VmFunction: A compiled VM function
//
// Contains the bytecode and all metadata needed for execution:
// - Bytecode instructions (code)
// - Register/local counts
// - Type information for registers/locals
// - Exception handler information
// - Debug information (source spans)
struct VmFunction {
  std::string name;       // Function name (for debugging)
  std::optional<uint32_t> originModuleSid;  // Source library in a linked image
  std::vector<StringId> namespacePath; // Namespace path (for debugging/reflection)
  uint16_t regCount = 0;  // Number of registers
  uint16_t localCount = 0; // Number of local variables
  uint16_t argCount = 0;   // Number of arguments

  // Exception handler information
  enum class HandlerKind : uint8_t {
    Catch = 0,   // Catch block (handles specific exception)
    Finally = 1  // Finally block (always executes)
  };

  struct VmHandler {
    HandlerKind kind{HandlerKind::Catch};
    uint32_t handlerPc = 0;  // PC of handler code
    uint16_t catchCode = 0;   // Code operand to catch (if Catch): 1..30 or 0x8000 + i
    // The catch code resolved once at load (VM-LOAD-017): a
    // catalogue ordinal, or a program code's runtime id.
    uint32_t catchRuntimeCode = 0;
  };

  struct VmTryRegion {
    uint32_t startPc = 0;     // Start PC of protected region
    uint32_t endPc = 0;       // End PC of protected region (half-open [start,end))
    uint16_t handlerStart = 0; // Index of first handler in handlers array
    uint16_t handlerCount = 0; // Number of handlers for this region
  };

  // Optional type tags for registers/locals
  // When present, these are used by the runtime (e.g. GC root enumeration)
  // and by the verifier for basic type checks.
  std::vector<VmValueType> regTypes;   // Type of each register (if available)
  std::vector<VmValueType> localTypes; // Type of each local (if available)
  std::vector<RmodValueSlotRole> regRoles;
  std::vector<RmodValueSlotRole> localRoles;

  // VM-GC-005(1), VM-GC-005(2). Derived at verification, never serialized.
  // Preserve the two passes (opaque identity, then typed reachability).
  struct RootRun {
    enum class Action : uint8_t { Skip, Opaque, Reference };
    Action action;
    bool local;
    uint16_t first;
    uint16_t count;
  };
  std::vector<RootRun> rootScan;
  void prepareRootScan();

  // The exact runtime type of each register and local of a stamped template
  // body, with its resolved nullability, for the load-time move check
  // (VM-VER-014). Empty for a closed function, whose slot
  // types are read from its RMOD frame, and for an in-memory function that
  // declares none.
  struct SlotType {
    uint32_t typeId = 0;
    bool nullable = false;
  };
  std::vector<SlotType> regSlotTypes;
  std::vector<SlotType> localSlotTypes;
  // A stamped body's declared result, for the load-time return check
  // (VM-VER-017).
  SlotType returnSlotType;

  std::vector<uint8_t> code;       // Bytecode instructions
  std::vector<uint32_t> labelOffsets; // Builder labels for hand-assembled code only

  std::vector<VmTryRegion> tryRegions; // Exception handler regions
  std::vector<VmHandler> handlers;     // Exception handlers

  // Debug information (optional)
  struct PcSpan {
    uint32_t pcStart = 0;  // Start PC of this span
    uint32_t pcEnd = 0;    // End PC of this span
    SourceSpan span{};     // Source location
  };

  struct VmFunctionDebug {
    std::vector<PcSpan> spans; // PC to source span mappings
  } debug;

  // Resolved dispatch evidence for ordinary virtual calls and raw-receiver
  // interface calls, sorted by instruction offset. Generic virtual calls use
  // their stamped site, which already contains only implementing classes.
  struct ReceiverSite {
    uint32_t pc = 0;
    uint32_t receiverTypeId = 0;
    uint16_t argumentCount = 0; // Verified window width, including the receiver.
  };
  std::vector<ReceiverSite> receiverSites;

  // Link-time bindings for symbolic PROVIDERS operands. Each site refers to
  // the provider's global token. Generic stamps share their template's sites.
  using TokenSites = std::map<uint32_t, uint32_t>;
  std::shared_ptr<const TokenSites> importedTokenSites;

  std::optional<uint32_t> importedTokenAt(uint32_t pc) const {
    if (importedTokenSites) {
      const auto site = importedTokenSites->find(pc);
      if (site != importedTokenSites->end())
        return site->second;
    }
    return std::nullopt;
  }

  // Loader-only: every CALL_IFACE site's evidence, resolved to runtime ids
  // (boxed sites included), checked against its interface's contract once
  // dispatch is complete and then cleared (VM-LOAD-015(3)).
  struct InterfaceCallCheck {
    uint32_t pc = 0;
    bool rawReceiver = false;
    bool virtualWindow = false;
    bool genericVirtual = false;
    uint32_t interfaceTypeId = 0;
    uint32_t slot = 0;
    std::vector<uint32_t> parameterTypeIds;
    std::vector<uint8_t> parameterNullabilities;
    std::vector<uint8_t> parameterPassings;
    std::vector<uint8_t> parameterMutabilities;
    uint32_t returnTypeId = 0;
    uint8_t returnNullability = 0;
  };
  std::vector<InterfaceCallCheck> interfaceCallChecks;

  // Virtual generic calls (VM-GEN-011): one entry per
  // CALL_VIRT with flags 1, sorted by pc, naming the program's generic
  // virtual site the loader patched into the instruction's slot operand. The
  // verifier requires an entry for every flags-1 site.
  struct GenericVirtualCallSite {
    uint32_t pc = 0;
    uint32_t site = 0;
  };
  std::vector<GenericVirtualCallSite> genericVirtualCallSites;

  // Closure calls and their site signatures (// VM-VER-019): one entry per closure call, from its
  // Closure evidence, which every site carries (VM-LOAD-015(1)), sorted by pc. The reader records each pc;
  // the loader resolves the function type the site calls through and its
  // signature, checks them at load, then keeps only the function type, which
  // execution finds by binary search and holds the closure to
  // (VM-EXEC-017).
  struct ClosureSite {
    uint32_t pc = 0;
    uint32_t functionTypeId = 0;
    std::vector<SlotType> parameters;  // loader-only, cleared once checked
    SlotType result;                   // loader-only
    uint16_t argumentCount = 0; // Includes the closure environment.
    std::vector<uint8_t> parameterPassings{}; // Loader-only.
  };
  std::vector<ClosureSite> closureSites;

  // What each register and local holds, for the run-time storage checks of
  // field and indirect access (VM-VAL-009): a
  // SlotStorage per slot, filled at load once exact types are linked. Empty
  // when the function declares no register kinds.
  // spec: VM-LAYOUT-011(5). The linked element id for array
  // registers. Only an unequal id needs the widening check.
  std::vector<uint32_t> arrayElements;
  std::vector<uint8_t> regValueStorage;
  std::vector<uint8_t> localValueStorage;
};

// What a slot holds, as the run-time storage checks compare it
// (VM-VAL-009):
// a scalar's bits, a reference or a capability. Unknown is a slot the checks
// leave alone: a Transport staging cell, an address, or a generic ABI cell
// whose representation the loader cannot name.
enum class SlotStorage : uint8_t { Unknown = 0, Scalar = 1, Reference = 2, Capability = 3 };

// The CALL_CLOSURE site at `pc` and its site signature, or nullptr.
inline const VmFunction::ClosureSite* findClosureSite(const VmFunction& fn, uint32_t pc) {
  std::size_t low = 0;
  std::size_t high = fn.closureSites.size();
  while (low < high) {
    const auto middle = low + (high - low) / 2;
    if (fn.closureSites[middle].pc < pc)
      low = middle + 1;
    else
      high = middle;
  }
  return low < fn.closureSites.size() && fn.closureSites[low].pc == pc
      ? &fn.closureSites[low]
      : nullptr;
}

// The dispatch receiver site at `pc`, or nullptr.
inline const VmFunction::ReceiverSite* findReceiverSite(const VmFunction& fn,
                                                       uint32_t pc) {
  std::size_t low = 0;
  std::size_t high = fn.receiverSites.size();
  while (low < high) {
    const auto middle = low + (high - low) / 2;
    if (fn.receiverSites[middle].pc < pc)
      low = middle + 1;
    else
      high = middle;
  }
  return low < fn.receiverSites.size() && fn.receiverSites[low].pc == pc
      ? &fn.receiverSites[low]
      : nullptr;
}

// VmModule: A single compilation module
//
// Contains all functions and type information for a module.
// This is the intermediate representation before linking.
struct VmModule {
  static constexpr uint16_t kObjectHeaderSlots = 1; // Number of header slots in objects

  std::vector<VmFunction> functions; // All functions in this module
  uint32_t entryFunc = 0;             // Index of entry function
  std::vector<std::string> stringPool; // String constants used by functions
  std::vector<uint16_t> closureFuncs;  // Functions that are closures
  uint32_t i32TypeId = 0;             // Type ID of the built-in i32 type
  std::vector<uint8_t> typeIsRef;      // Is each type a reference type?

  // Class layout information for object allocation and GC
  struct VmClassLayout {
    bool isValid = false;              // Whether this layout entry is valid
    uint16_t headerSlots = 0;          // Number of header slots
    uint16_t fieldCount = 0;           // Number of fields
    std::vector<uint8_t> fieldIsRef;   // Per-field "is reference" flag (for GC)
    std::vector<uint8_t> fieldIsCapability; // Per-field capability flag (for isolate transfer)
    bool isCell = false;               // A capture cell: never crosses an isolate (VM-RELOC-008(2))
    // What each payload slot holds, a SlotStorage, filled at load once exact
    // types are linked: a reference-flagged slot of a type-parameter field
    // holds a scalar's bits at a scalar type argument (VM-VER-016(2)). The
    // run-time storage checks read it (VM-VAL-009).
    std::vector<uint8_t> fieldStorage;
    bool isCapabilityField(uint16_t fieldIndex) const {
      return fieldIndex < fieldIsCapability.size() && fieldIsCapability[fieldIndex] != 0;
    }
    uint16_t totalSlots() const { return static_cast<uint16_t>(headerSlots + fieldCount); }
    std::size_t payloadSlot(uint16_t fieldIndex) const {
      return static_cast<std::size_t>(headerSlots + fieldIndex);
    }
  };

  std::vector<VmClassLayout> classLayouts; // Layout info for each type ID
};

// ModuleSymbolKind: Kinds of symbols that can be imported/exported
enum class ModuleSymbolKind : uint8_t {
  Func = 0,   // Function
  Type = 1,   // Type/class
  Global = 2, // Global variable
  Token = 3   // Token
};

// ModuleFunctionSig: Function signature for imports/exports
struct ModuleFunctionSig {
  uint32_t argStart = 0;   // Start index in funcSigArgTypes
  uint16_t argCount = 0;   // Number of arguments
  uint32_t returnTypeId = 0; // Type ID of return value
};

// ModuleImportSpec: Specification for an imported symbol
struct ModuleImportSpec {
  ModuleSymbolKind kind{ModuleSymbolKind::Func}; // What kind of symbol
  uint32_t moduleNameSid = 0;  // Module name (NOT file path) - e.g., "Std", "MyLib"
  std::vector<uint32_t> namespacePath; // Namespace path (string pool indices)
  uint32_t nameSid = 0;         // Name of symbol to import
  uint32_t sigIndex = 0;         // Index in funcSigs (if function)
  uint32_t typeId = 0;           // Type ID (if type)
  uint32_t resolvedIndex = 0;    // Resolved index after linking
};

enum class RmodTokenKind : uint8_t { Invalid = 0, Provision = 1, SymbolDeclaration = 2 };

// ModuleTokenSpec: Specification for a token (P26)
struct ModuleTokenSpec {
  uint32_t nameSid = 0;         // Token name
  uint32_t serviceTypeId = 0;   // Type ID of the service type
  uint32_t globalIndex = 0;     // Global token index (assigned at load)
  RmodTokenKind kind = RmodTokenKind::Invalid;
};

// ModuleClosureInfo: Information about a closure function
struct ModuleClosureInfo {
  uint32_t typeId = 0;  // Type ID of the closure object
  uint16_t funcId = 0;  // Function the closure calls
};

// ModuleInterfaceSpec: A runtime type that is an interface
struct ModuleInterfaceSpec {
  uint32_t typeId = 0;       // Interface type ID
};

// ModuleClassItableEntry: Per-class interface method table entry
struct ModuleClassItableEntry {
  uint32_t ifaceTypeId = 0;   // Interface type ID
  uint32_t methodStart = 0;   // Start index into methods
  uint16_t methodCount = 0;   // Number of methods
};

// ModuleClassItable: Per-class interface method mapping (local function indices)
struct ModuleClassItable {
  bool isValid = false;
  std::vector<ModuleClassItableEntry> entries;
  std::vector<uint16_t> methods;
};

// ModuleClassVtable: Per-class virtual method table (local function indices)
struct ModuleClassVtable {
  bool isValid = false;
  uint32_t baseTypeId = 0;
  std::vector<uint16_t> methods;
};

// Portable structural identity records decoded from the RMOD v6 rmod
// profile. Their indices are local to one module and are never runtime-global
// type IDs.
enum class RmodTypeKind : uint8_t {
  BuiltIn = 0,
  Nominal = 1,
  Constructed = 2,
  Array = 3,
  Function = 4,
  // Contract identities (TYPES schema 2). At run time a union
  // is its carrier `object` and a string choice its carrier `string`.
  Union = 5,
  StringChoice = 6,
  // A fixed tuple: its elements in order. It is one class-like runtime type
  // in every module that spells it.
  Tuple = 7,
  // A structural object type (RMOD-IDENTITY-005): members by
  // name with exact types and flags. It is one unowned runtime interface per
  // coarsened form, program-wide, and its slot contract comes from it.
  Shape = 8,
  // A back-reference inside a shape's member types (// RMOD-IDENTITY-006): the shape `recursionDepth` levels out, 0 the
  // innermost enclosing one. A contract identity only: at run time, `object`.
  ShapeRecursion = 9,
};

// One member of a Shape identity.
enum class MemberKeyKind : uint8_t { String = 0, SymbolDeclaration = 1, WellKnownSymbol = 2 };

enum class RmodShapeMemberKind : uint8_t {
  Property = 0,
  Method = 1,
};

inline constexpr uint8_t kRmodShapeOptional = 0x01;
inline constexpr uint8_t kRmodShapeReadonly = 0x02;
// The deepest shape back-reference a reader accepts.
inline constexpr uint64_t kRmodShapeRecursionDepthLimit = 65535;

enum class RmodBuiltInType : uint8_t {
  Void = 0,
  Boolean = 1,
  Int32 = 2,
  String = 3,
  Object = 4,
  Handle = 5,
  RuntimeTypeId = 6,
  Never = 7,
  UInt8 = 8,
  Float32 = 9,
  Int64 = 10,
  Float64 = 11,
  Settlement = 12,
  BigInt = 13,
};

enum class RmodNullability : uint8_t {
  Oblivious = 0,
  NonNullable = 1,
  Nullable = 2,
};

enum class RmodPassStyle : uint8_t {
  Value = 0,
  Ref = 1,
  RefMut = 2,
};

enum class RmodMutability : uint8_t {
  Immutable = 0,
  Mutable = 1,
};

struct RmodClosedTypeUse {
  uint32_t typeIndex = 0;
  RmodNullability nullability{RmodNullability::Oblivious};
};

struct RmodParameterType {
  RmodClosedTypeUse type;
  RmodPassStyle passing{RmodPassStyle::Value};
  RmodMutability mutability{RmodMutability::Immutable};
};

struct RmodTypeRecord {
  RmodTypeKind kind{RmodTypeKind::BuiltIn};

  // BuiltIn
  RmodBuiltInType builtInKind{RmodBuiltInType::Void};

  // Nominal
  uint32_t moduleIdentitySid = 0;
  std::vector<uint32_t> namespacePath;
  uint32_t nameSid = 0;
  uint32_t genericArity = 0;
  uint32_t recursionDepth = 0;  // ShapeRecursion

  // Constructed
  uint32_t definitionTypeIndex = 0;
  std::vector<RmodClosedTypeUse> arguments;

  // Array
  RmodClosedTypeUse element;

  // Function
  RmodClosedTypeUse returnType;
  std::vector<RmodParameterType> parameters;

  // Union: at least two non-nullable members in canonical order.
  std::vector<RmodClosedTypeUse> members;

  // StringChoice: distinct value SIDs in ascending ordinal text order.
  std::vector<uint32_t> choiceSids;

  // Tuple: at least one element, in order.
  std::vector<RmodClosedTypeUse> elements;

  // Shape: members in strictly ascending key order (RMOD-IDENTITY-005(1)).
  struct ShapeMember {
    uint32_t nameSid = 0;
    RmodShapeMemberKind kind{RmodShapeMemberKind::Property};
    uint8_t flags = 0;
    // A property's declared type, or a method's result.
    RmodClosedTypeUse type;
    // A method's parameters.
    std::vector<RmodClosedTypeUse> parameters;
    MemberKeyKind keyKind{MemberKeyKind::String};
  };
  std::vector<ShapeMember> shapeMembers;
};

struct RmodModuleReference {
  uint32_t ordinal = 0;
  uint32_t identitySid = 0;
};

enum class RmodFunctionOwnerKind : uint8_t {
  Namespace = 0,
  Type = 1,
};

enum class RmodSymbolDeclarationKind : uint8_t {
  FreeFunction = 0,
  StaticMethod = 1,
  InstanceMethod = 2,
  Type = 3,
  Token = 4,
  Constructor = 5,
  // A module-defined error code: only in ERROR_CODES and in
  // an ErrorCode import.
  ErrorCode = 6,
};

enum class RmodCompilerValueKind : uint8_t {
  I32 = 0,
  Bool = 1,
  Reference = 2,
  Handle = 3,
  TypeWitness = 5,
  Address = 6,
  Capability = 7,
  U8 = 8,
  F32 = 9,
  I64 = 10,
  F64 = 11,
};

enum class RmodValueSlotRole : uint8_t {
  Ordinary = 0,
  GenericAbi = 1,
  Transport = 2,
};

enum class RmodLocalStorageKind : uint8_t {
  Slot = 0,
  MemoryRange = 1,
};

enum class RmodExceptionHandlerKind : uint8_t {
  Catch = 0,
  Finally = 1,
};

struct RmodFunctionIdentity {
  RmodFunctionOwnerKind ownerKind{RmodFunctionOwnerKind::Namespace};

  // Namespace owner
  uint32_t ownerModuleSid = 0;
  std::vector<uint32_t> namespacePath;

  // Type owner
  uint32_t ownerTypeIndex = 0;

  uint32_t nameSid = 0;
  RmodSymbolDeclarationKind declarationKind{
      RmodSymbolDeclarationKind::FreeFunction};
  uint32_t declaredGenericArity = 0;
};

struct RmodFunctionSignature {
  std::vector<RmodParameterType> parameters;
  RmodClosedTypeUse returnType;
};

struct RmodValueSlotDescriptor {
  RmodCompilerValueKind kind{RmodCompilerValueKind::I32};
  RmodClosedTypeUse semanticType;
  RmodValueSlotRole role{RmodValueSlotRole::Ordinary};
};

struct RmodLocalStorage {
  RmodLocalStorageKind kind{RmodLocalStorageKind::Slot};
  uint32_t memoryOffset = 0;
  uint32_t memorySize = 0;
  uint32_t referenceRangeStart = 0;
  uint32_t referenceRangeCount = 0;
};

struct RmodFunctionFrame {
  uint32_t registerCount = 0;
  uint32_t localCount = 0;
  uint32_t argumentCount = 0;
  uint32_t localMemorySize = 0;
  uint32_t returnMemorySize = 0;
  std::vector<RmodValueSlotDescriptor> registers;
  std::vector<RmodValueSlotDescriptor> locals;
  std::vector<RmodLocalStorage> localStorage;
  std::vector<uint32_t> localMemoryReferenceOffsets;
};

// What the frame of a module that held struct values has, and no module needs now.
inline constexpr const char* kRetiredFrame =
    "a struct or an address in its frame, which modules no longer use: build the module again with a current compiler";

inline bool usesFrameMemory(uint32_t localMemorySize, uint32_t returnMemorySize,
                            const std::vector<RmodLocalStorage>& storage) {
  return localMemorySize != 0 || returnMemorySize != 0 ||
      std::any_of(storage.begin(), storage.end(),
                  [](const auto& local) { return local.kind != RmodLocalStorageKind::Slot; });
}

struct RmodTryRegion {
  uint32_t startPc = 0;
  uint32_t endPc = 0;
  uint32_t handlerRangeStart = 0;
  uint32_t handlerRangeCount = 0;
};

struct RmodExceptionHandler {
  RmodExceptionHandlerKind kind{RmodExceptionHandlerKind::Catch};
  uint32_t handlerPc = 0;
  std::optional<uint16_t> catchCode;
};

struct RmodDebugSpan {
  uint32_t pcStart = 0;
  uint32_t pcEnd = 0;
  uint32_t documentSid = 0;
  uint32_t sourceStart = 0;
  uint32_t sourceLength = 0;
};

// Exact public-contract records used by rmod IMPORTS, EXPORTS, and
// TOKENS. Unlike the linked runtime projections above, these preserve generic
// variables, nullability, and structural identities without assigning runtime
// global IDs.
enum class RmodGenericParameterOwnerKind : uint8_t {
  Type = 0,
  Function = 1,
};

struct RmodGenericParameterDeclaration {
  RmodGenericParameterOwnerKind ownerKind{
      RmodGenericParameterOwnerKind::Type};
  uint32_t ordinal = 0;
};

enum class RmodTypeReferenceKind : uint8_t {
  Closed = 0,
  GenericParameter = 1,
  Constructed = 2,
  Array = 3,
  Function = 4,
};

struct RmodTypeReference {
  RmodTypeReferenceKind kind{RmodTypeReferenceKind::Closed};

  // Closed.
  RmodClosedTypeUse closedType;

  // GenericParameter.
  RmodGenericParameterOwnerKind genericOwner{
      RmodGenericParameterOwnerKind::Type};
  uint32_t genericOrdinal = 0;

  // Constructed definition. The definition must name a nominal TYPES entry.
  uint32_t definitionTypeIndex = 0;

  // Constructed arguments; Array element (exactly one); Function return type
  // followed by parameter types.
  std::vector<RmodTypeReference> components;

  // Function parameter ABI qualifiers. These arrays have one entry for every
  // component after the return component.
  std::vector<RmodPassStyle> parameterPassings;
  std::vector<RmodMutability> parameterMutabilities;

  // GenericParameter, Constructed, Array, and Function nullability.
  RmodNullability nullability{RmodNullability::Oblivious};
};

using RmodSymbolIdentity = RmodFunctionIdentity;

struct RmodContractParameter {
  RmodTypeReference type;
  RmodPassStyle passing{RmodPassStyle::Value};
  RmodMutability mutability{RmodMutability::Immutable};
};

struct RmodContractSignature {
  std::vector<RmodContractParameter> parameters;
  RmodTypeReference returnType;
};

enum class RmodIndirectCallDispatchKind : uint8_t {
  Virtual = 0,
  Interface = 1,
  // A CALL_CLOSURE's site signature: the dispatch type is the function type
  // the site calls through, the slot is 0 and the signature is that function
  // type's (VM-LOAD-015(1)).
  Closure = 2,
};

struct RmodIndirectCallEvidence {
  uint32_t instructionOffset = 0;
  RmodIndirectCallDispatchKind kind{
      RmodIndirectCallDispatchKind::Virtual};
  RmodTypeReference dispatchType;
  uint32_t slot = 0;
  RmodContractSignature signature;
};

// Rmod executable and template records retain module-local table indices
// and symbolic identities exactly as encoded. They are intentionally separate
// from the linked/runtime IDs in the runtime projections above.
struct RmodOperandLocation {
  uint32_t instructionOffset = 0;
  uint8_t operandOrdinal = 0;
};

enum class RmodRuntimeTypeIdPurpose : uint8_t {
  ExactType = 0,
  OuterWitness = 1,
};

enum class RmodCallableBindingKind : uint8_t {
  Closed = 0,
  Template = 1,
  // A class template's vtable or interface-dispatch slot that binds its
  // base's implementation of the same slot; no payload
  // (VM-GEN-010(5)). Valid nowhere else.
  Inherited = 2,
};

struct RmodCallableBindingRecipe {
  RmodCallableBindingKind kind{RmodCallableBindingKind::Closed};
  RmodSymbolIdentity function;
  uint32_t instantiationIndex = 0;
};

enum class RmodBodyPatchKind : uint8_t {
  ConstTid = 0,
  CallTemplate = 1,
  // A CALL_VIRT with flags 1 whose request names the method template that
  // introduces a generic slot, at the dispatch class's arguments and the
  // call's own (VM-GEN-011). Its payload is CallTemplate's.
  VirtualTemplate = 2,
};

struct RmodBodyPatchSite {
  RmodBodyPatchKind kind{RmodBodyPatchKind::ConstTid};

  // ConstTid.
  RmodOperandLocation destination;
  RmodTypeReference type;
  RmodRuntimeTypeIdPurpose typeIdPurpose{
      RmodRuntimeTypeIdPurpose::ExactType};

  // CallTemplate.
  uint32_t instructionOffset = 0;
  uint32_t instantiationIndex = 0;
};

enum class RmodBodyRelocationKind : uint8_t {
  TokenIndex = 0,
  CallableIndex = 1,
};

struct RmodBodyRelocationSite {
  RmodBodyRelocationKind kind{RmodBodyRelocationKind::TokenIndex};
  RmodOperandLocation destination;

  // TokenIndex.
  RmodSymbolIdentity token;

  // CallableIndex.
  RmodCallableBindingRecipe callable;
};

struct RmodFunctionBody {
  uint32_t codeSize = 0;
  std::vector<RmodTryRegion> tryRegions;
  std::vector<RmodExceptionHandler> handlers;
  std::vector<RmodDebugSpan> debugSpans;
  std::vector<RmodBodyPatchSite> patches;
  std::vector<RmodBodyRelocationSite> relocations;
  std::vector<RmodIndirectCallEvidence> indirectCalls;
};

struct RmodFunctionRecord {
  RmodFunctionIdentity identity;
  RmodFunctionSignature signature;
  RmodFunctionFrame frame;
  RmodFunctionBody body;
};

struct RmodTemplateValueSlotDescriptor {
  RmodCompilerValueKind kind{RmodCompilerValueKind::I32};
  RmodTypeReference semanticType;
  RmodValueSlotRole role{RmodValueSlotRole::Ordinary};
};

struct RmodTemplateFunctionFrame {
  uint32_t registerCount = 0;
  uint32_t localCount = 0;
  uint32_t argumentCount = 0;
  uint32_t localMemorySize = 0;
  uint32_t returnMemorySize = 0;
  std::vector<RmodTemplateValueSlotDescriptor> registers;
  std::vector<RmodTemplateValueSlotDescriptor> locals;
  std::vector<RmodLocalStorage> localStorage;
  std::vector<uint32_t> localMemoryReferenceOffsets;
};

struct RmodTemplateFunctionBody {
  RmodTemplateFunctionFrame frame;
  std::vector<uint8_t> code;
  std::vector<RmodTryRegion> tryRegions;
  std::vector<RmodExceptionHandler> handlers;
  std::vector<RmodDebugSpan> debugSpans;
  std::vector<RmodBodyPatchSite> patches;
  std::vector<RmodBodyRelocationSite> relocations;
  std::vector<RmodIndirectCallEvidence> indirectCalls;
};

struct RmodTemplateBody {
  RmodSymbolIdentity identity;
  RmodContractSignature signature;
  std::vector<RmodGenericParameterDeclaration> genericParameters;
  RmodTemplateFunctionBody body;
};

enum class RmodInstantiationTargetKind : uint8_t {
  Callable = 0,
  Type = 1,
};

struct RmodInstantiationRequest {
  RmodInstantiationTargetKind targetKind{
      RmodInstantiationTargetKind::Callable};
  RmodSymbolIdentity callableTarget;
  uint32_t typeTargetIndex = 0;
  std::vector<RmodTypeReference> typeArguments;
};

struct RmodTypeTemplateField {
  uint32_t ordinal = 0;
  uint32_t nameSid = 0;
  RmodTypeReference type;
  RmodCompilerValueKind storage{RmodCompilerValueKind::I32};
  bool isMutable = false;
};

struct RmodTypeTemplateLayout {
  uint32_t headerSize = 0;
  uint32_t minimumAlignment = 0;
  std::vector<RmodTypeTemplateField> fields;
};

struct RmodTypeTemplateClassMethod {
  RmodSymbolIdentity identity;
  std::vector<RmodGenericParameterDeclaration> genericParameters;
  RmodContractSignature signature;
  RmodSymbolIdentity bodyDefinition;
};

struct RmodTypeTemplateInterfaceMember {
  RmodSymbolIdentity identity;
  std::vector<RmodGenericParameterDeclaration> genericParameters;
  RmodContractSignature signature;
  uint32_t slot = 0;
};

struct RmodTypeTemplateVTableEntry {
  uint32_t slot = 0;
  RmodContractSignature signature;
  RmodCallableBindingRecipe implementation;
};

struct RmodTypeTemplateInterfaceDispatch {
  RmodTypeReference interfaceType;
  std::vector<RmodContractSignature> signatures;
  std::vector<RmodCallableBindingRecipe> methodsBySlot;
};

enum class RmodTypeTemplateKind : uint8_t {
  Class = 0,
  Interface = 1,
};

struct RmodTypeTemplateDefinition {
  RmodTypeTemplateKind kind{RmodTypeTemplateKind::Class};
  // A Class template every instance of which is a capture cell (wire kind 2,
  // VM-RELOC-008(2)); only in a module that requires relocating stores.
  bool isCell = false;
  uint32_t identityTypeIndex = 0;
  std::vector<RmodGenericParameterDeclaration> genericParameters;

  // Class.
  std::optional<RmodTypeReference> baseType;
  std::vector<RmodTypeReference> interfaces;
  RmodTypeTemplateLayout layout;
  std::vector<RmodTypeTemplateClassMethod> methods;
  std::vector<RmodTypeTemplateVTableEntry> vtable;
  std::vector<RmodTypeTemplateInterfaceDispatch> interfaceDispatch;
  std::optional<RmodCallableBindingRecipe> closureBody;

  // Interface.
  std::vector<RmodTypeReference> baseInterfaces;
  std::vector<RmodTypeTemplateInterfaceMember> members;
};

struct RmodClosureDefinition {
  uint32_t environmentTypeIndex = 0;
  uint32_t functionIndex = 0;
};

enum class RmodModuleLayoutKind : uint8_t {
  Struct = 0,
  HeapObject = 1,
  Enum = 2,
};

inline constexpr uint32_t kRmodNoFieldType = 0xFFFFFFFFu;

struct RmodModuleFieldLayout {
  uint32_t offset = 0;
  uint32_t size = 0;
  uint32_t alignment = 0;
  bool isReference = false;
  bool isCapability = false;  // Untraced authority-table binding
  // A struct or record field's module type index, read by structural
  // equality and hashing; kRmodNoFieldType otherwise.
  uint32_t typeIndex = kRmodNoFieldType;
  uint32_t outputNameSid = UINT32_MAX;
  uint32_t presenceField = UINT32_MAX;
  uint32_t presenceMask = 0;
  bool lookupOnly = false;
  // RMOD-SECTIONS-007. Zero conveys no write permission.
  uint32_t writePrefix = 0;
};

struct RmodModuleTypeLayout {
  uint32_t typeIndex = 0;
  RmodModuleLayoutKind kind{RmodModuleLayoutKind::Struct};
  bool isRecord = false;  // A heap object compared structurally
  bool isCell = false;    // A capture cell (layout kind 4, VM-RELOC-008(2))
  uint32_t headerSize = 0;
  uint32_t size = 0;
  uint32_t alignment = 0;
  bool jsonData = false;
  uint32_t displayPrefixSid = UINT32_MAX;
  uint32_t orderField = UINT32_MAX;
  uint8_t access = 0;
  std::vector<RmodModuleFieldLayout> fields;
  std::vector<uint32_t> referenceOffsets;
};

inline constexpr uint32_t kRmodImportedDispatchTargetTag = 1u << 31;
// The all-ones word: the class's base's implementation of the same slot, the
// way a closed class inherits a slot from a base it cannot name by function
// (VM-GEN-010(9)). An older reader refuses it as an import
// index out of range.
inline constexpr uint32_t kRmodInheritedDispatchTarget = 0xFFFFFFFFu;

enum class RmodDispatchTargetKind : uint8_t {
  Local = 0,
  Imported = 1,
  Inherited = 2,
};

struct RmodDispatchTarget {
  RmodDispatchTargetKind kind{RmodDispatchTargetKind::Local};
  uint32_t index = 0;

  bool operator==(const RmodDispatchTarget&) const = default;
};

struct RmodModuleInterfaceDispatch {
  uint32_t interfaceTypeIndex = 0;
  std::vector<RmodFunctionSignature> signatures;
  std::vector<RmodDispatchTarget> methods;
};

struct RmodModuleClassDispatch {
  uint32_t classTypeIndex = 0;
  std::optional<uint32_t> baseTypeIndex;
  std::vector<RmodFunctionSignature> vtableSignatures;
  std::vector<RmodDispatchTarget> vtable;
  std::vector<RmodModuleInterfaceDispatch> interfaces;
};

// A class's generic slots (GENERIC_DISPATCH, VM-GEN-011): a
// complete projection, the base's slots first. A slot is bound to a method
// template of the class itself with type parameters of its own (kind 0, a
// TEMPLATES index), or to the base's binding of the same slot (kind 2).
enum class RmodGenericSlotKind : uint8_t {
  Template = 0,
  Inherited = 2,
};

struct RmodGenericSlot {
  RmodGenericSlotKind kind{RmodGenericSlotKind::Template};
  uint32_t templateIndex = 0;
};

struct RmodGenericDispatch {
  uint32_t classTypeIndex = 0;  // a closed class, or a class type template's identity
  std::vector<RmodGenericSlot> slots;
};

// MODULE_INIT (RMOD-SECTIONS-008):
// the module's initializer, the class of its per-isolate state object, whether
// its initialization is effectful (with the producer's reason) and the modules
// whose initialization precedes its own, by MODULE_REFERENCES ordinal.
enum class RmodModuleEffect : uint8_t {
  Inert = 0,
  Effectful = 1,
};

struct RmodModuleInitialization {
  uint32_t initializer = 0;     // FUNCTIONS index
  uint32_t stateTypeIndex = 0;  // TYPES index of a nominal class this module owns
  RmodModuleEffect effect{RmodModuleEffect::Inert};
  uint32_t reasonSid = 0;       // empty for an inert module
  std::vector<uint32_t> dependencies;  // MODULE_REFERENCES ordinals, ascending
};

struct RmodTypeContractFingerprint {
  bool operator==(const RmodTypeContractFingerprint&) const = default;
  uint64_t a = 0;
  uint64_t b = 0;
  uint64_t c = 0;
  uint64_t d = 0;
};

enum class RmodImportKind : uint8_t {
  Callable = 0,
  Type = 1,
  Token = 2,
  // A host native: a method of a sealed native interface, a
  // static native, or the interface's factory (`create<T>()`), resolved at
  // load against the libraries the host registered. It names no module symbol.
  Native = 3,
  // A module-defined error code: its identity and expected
  // payload type, resolved by identity against an exported definition.
  ErrorCode = 4,
};

// A Native import's payload. The signature (in RmodImport) lists the declared
// parameters without the receiver; the arity counts the receiver for a method.
struct RmodNativeImport {
  std::string library;
  uint32_t version = 0;
  std::string interfaceName;
  RmodTypeReference interfaceType;  // closed: the receiver's and a factory's type
  std::string symbol;        // the method's symbol; empty for a factory
  bool isCreate = false;
  bool isStatic = false;     // a static native: no receiver
  std::vector<std::string> rights; // interface and method requirements together

  std::size_t receiverCount() const { return isCreate || isStatic ? 0u : 1u; }
};

// A NATIVE_TYPES entry: a record or class a native boundary
// reaches, with each layout field's source name and declared type.
struct RmodNativeTypeField {
  std::string name;
  RmodTypeReference type;
};

struct RmodNativeTypeWitness {
  uint32_t typeIndex = 0;
  std::vector<RmodNativeTypeField> fields;
};

struct RmodImport {
  RmodImportKind kind{RmodImportKind::Callable};
  RmodSymbolIdentity target;

  // Callable.
  std::vector<RmodGenericParameterDeclaration> genericParameters;
  RmodContractSignature signature;

  // Type.
  uint32_t expectedTypeIndex = 0;
  RmodTypeContractFingerprint expectedFingerprint;

  // Token.
  RmodClosedTypeUse expectedServiceType;
  RmodTokenKind expectedTokenKind = RmodTokenKind::Invalid;

  // Native.
  RmodNativeImport native;

  // ErrorCode: the expected payload type, absent for a code without one.
  std::optional<RmodClosedTypeUse> expectedPayloadType;
};

// ERROR_CODES (CONTRACT-RMOD 6.10): the codes this module
// defines and the ones it imports. A code operand 0x8000 + i names entry i.
enum class RmodErrorCodeEntryKind : uint8_t {
  Definition = 0,
  Import = 1,
};

inline constexpr uint8_t kRmodErrorCodeExported = 0x01;
inline constexpr uint8_t kRmodErrorCodeHasPayload = 0x02;

struct RmodErrorCodeEntry {
  RmodErrorCodeEntryKind kind{RmodErrorCodeEntryKind::Definition};
  // Definition: a namespace-owned identity of declaration kind ErrorCode.
  RmodSymbolIdentity identity;
  bool exported = false;
  std::optional<RmodClosedTypeUse> payloadType;
  // Import: the IMPORTS ordinal of an ErrorCode import.
  uint32_t importOrdinal = 0;
};

struct RmodTokenDefinition {
  RmodSymbolIdentity identity;
  RmodClosedTypeUse serviceType;
  RmodTokenKind kind = RmodTokenKind::Invalid;
};

enum class RmodExportedTypeKind : uint8_t {
  Class = 0,
  Interface = 1,
  Struct = 2,
  Record = 3,
  Enum = 4,
  Alias = 5,
};

enum class RmodIntrinsicTypeRole : uint8_t {
  Ordinary = 0,
  Token = 1,
  ResultCarrier = 2,
  RuntimeTypeWitness = 3,
  Task = 4,
  Awaitable = 5,
  Capability = 6,
  // VM-LOAD-009(6): a type with one of the roles below has the shape its role needs.
  TypedResult = 7,
  Undefined = 8,
  Map = 9,
  Dictionary = 10,
  Providers = 11,
  // The buffer and views of INTRINSIC-013, in the order of byte_views::Kind.
  ArrayBuffer = 12,
  Int8Array = 13,
  Uint8Array = 14,
  Uint8ClampedArray = 15,
  Int16Array = 16,
  Uint16Array = 17,
  Int32Array = 18,
  Uint32Array = 19,
  Float32Array = 20,
  Float64Array = 21,
  BigInt64Array = 22,
  BigUint64Array = 23,
  DataView = 24,
};

constexpr bool isByteStorageRole(RmodIntrinsicTypeRole role) {
  return role >= RmodIntrinsicTypeRole::ArrayBuffer && role <= RmodIntrinsicTypeRole::DataView;
}

struct RmodExportedField {
  uint32_t nameSid = 0;
  RmodTypeReference type;
  RmodCompilerValueKind storage{RmodCompilerValueKind::I32};
  bool isMutable = false;
  std::optional<RmodTypeReference> defaultRecord;
  std::optional<uint32_t> symbolKeySid{};
  std::optional<uint32_t> wellKnownKey;
};

struct RmodExportedMethod {
  RmodSymbolIdentity identity;
  uint32_t nameSid = 0;
  std::vector<RmodGenericParameterDeclaration> genericParameters;
  RmodContractSignature signature;
  std::optional<uint32_t> virtualSlot;
  std::optional<uint32_t> interfaceSlot;
  std::optional<uint32_t> symbolKeySid{};
  std::optional<uint32_t> wellKnownKey;
};

struct ModuleImage;

enum class RmodTypeExportBody : uint8_t { Closed, Template, ReExport };

struct RmodExportedType {
  RmodSymbolIdentity identity;
  uint32_t nominalTypeIndex = 0;
  bool bodyIsTemplate = false;
  uint32_t bodyIndex = 0;
  std::shared_ptr<const ModuleImage> provider;
  uint32_t providerExport = 0;
  RmodExportedTypeKind kind{RmodExportedTypeKind::Class};
  RmodIntrinsicTypeRole intrinsicRole{RmodIntrinsicTypeRole::Ordinary};
  std::optional<RmodTypeReference> baseType;
  std::vector<RmodTypeReference> interfaces;
  std::vector<RmodExportedField> fields;
  std::vector<RmodExportedMethod> methods;
  std::optional<RmodTypeReference> aliasTarget;
  RmodTypeContractFingerprint fingerprint;
};

struct RmodExportedCallable {
  RmodSymbolIdentity identity;
  std::vector<RmodGenericParameterDeclaration> genericParameters;
  RmodContractSignature signature;
  bool bodyIsTemplate = false;
  uint32_t bodyIndex = 0;
};

struct RmodExportedToken {
  RmodSymbolIdentity identity;
  uint32_t tokenIndex = 0;
  RmodClosedTypeUse serviceType;
};

struct RmodProvision {
  uint32_t tokenReference = 0;
  uint32_t witnessRow = 0;
};

// spec: RMOD-ORIGINS-001
struct RmodOrigin {
  uint32_t nameSid = 0;
  std::array<uint8_t, 32> digest{};
  RmodModuleEffect effect{RmodModuleEffect::Inert};
};

struct LinkedProvider {
  size_t module = 0;  // Loaded image containing the constructor and witness
  uint32_t witnessRow = 0;
  uint32_t moduleNameSid = 0;  // Declaring library, for the provider key
  std::array<uint8_t, 32> digest{};
  std::string typeName;  // Exported name, qualified by its scope
};

struct RmodInterfaceConformance {
  uint32_t exportedType = 0, classType = 0, interfaceType = 0, constructor = 0;
  std::vector<RmodDispatchTarget> members;
};

inline std::array<char, 64> providerDigestText(const std::array<uint8_t, 32>& digest) {
  constexpr char hex[] = "0123456789abcdef";
  std::array<char, 64> text{};
  for (std::size_t i = 0; i < digest.size(); ++i) {
    text[2 * i] = hex[digest[i] >> 4];
    text[2 * i + 1] = hex[digest[i] & 15];
  }
  return text;
}

std::string moduleOriginSuffix(std::string_view origin, std::string_view label = "file");

// ModuleImage: Serialized module image for loading
//
// This is the on-disk representation of a compiled module,
// containing all the information needed for execution and linking.
struct ModuleImage {
  std::vector<CheckSite> sites;
  std::string origin;  // Host-supplied diagnostic label, outside the RMOD bytes.
  std::vector<VmFunction> functions;       // All functions
  std::vector<std::string> stringPool;     // String constants
  std::vector<ModuleFunctionSig> funcSigs; // Function signatures
  std::vector<uint32_t> funcSigArgTypes;   // Flattened argument types
  std::vector<ModuleImportSpec> imports;    // Import specifications
  std::vector<ModuleTokenSpec> tokens;      // Tokens
  std::vector<ModuleClosureInfo> closures;  // Closure information
  std::vector<ModuleInterfaceSpec> interfaces; // Interface definitions
  std::vector<ModuleClassItable> classItables; // Per-class interface method tables
  std::vector<ModuleClassVtable> classVtables; // Per-class virtual method tables
  std::vector<VmModule::VmClassLayout> classLayouts; // Class layouts
  std::vector<uint8_t> typeIsRef;           // Per-type "is reference" flag
  uint32_t i32TypeId = 0;                    // Built-in i32 type ID
  uint32_t moduleNameSid = 0;               // Module name (from project) - e.g., "Std", "MyApp"
  std::vector<uint32_t> moduleReferenceNameSids; // Module-level references (string pool indices)
  std::array<uint8_t, 32> contentDigest{};
  bool hasContentDigest = false;
  std::map<uint32_t, std::array<uint8_t, 32>> dependencyDigests;
  std::vector<RmodOrigin> origins;
  std::map<uint32_t, uint32_t> originByScope;  // STRINGS index of qualified file -> ORIGINS row
  std::vector<RmodModuleReference> rmodModuleReferences;
  std::vector<RmodTypeRecord> rmodTypes;
  // Per TYPES entry: the structural class of its runtime (erased) form, in
  // which a union is `object` and a string choice is `string`.
  std::vector<uint32_t> rmodErasedTypeClasses;
  std::optional<uint32_t> rmodI32TypeIndex;
  std::vector<RmodFunctionRecord> rmodFunctions;
  std::vector<RmodTemplateBody> rmodTemplates;
  std::vector<RmodTypeTemplateDefinition> rmodTypeTemplates;
  std::vector<RmodInstantiationRequest> rmodInstantiations;
  std::vector<uint32_t> rmodInstantiationRoots;
  std::vector<RmodClosureDefinition> rmodClosures;
  std::vector<RmodModuleTypeLayout> rmodTypeLayouts;
  std::vector<RmodModuleClassDispatch> rmodDispatchTables;
  // GENERIC_DISPATCH (VM-GEN-011): each class's generic slots.
  std::vector<RmodGenericDispatch> rmodGenericDispatch;
  // MODULE_INIT: absent for a module
  // with no module state and no initializer.
  std::optional<RmodModuleInitialization> moduleInitialization;
  // DECLARATIONS: how many scopes the section holds, 0
  // without one. Only its structure is checked; the importing compiler reads it.
  size_t declarationScopes = 0;
  std::vector<RmodImport> rmodImports;
  std::vector<RmodErrorCodeEntry> rmodErrorCodes;  // ERROR_CODES
  // Header flag 0x0004, which compilers still set. An isolate has one store,
  // so it only admits capture cells (VM-RELOC-008(2)).
  std::vector<RmodInterfaceConformance> interfaceConformances;
  std::vector<RmodProvision> provisions;
  std::vector<RmodNativeTypeWitness> rmodNativeTypes;  // NATIVE_TYPES
  // NATIVE_TYPES' interface bases: type index -> bases.
  std::vector<std::pair<uint32_t, std::vector<uint32_t>>> rmodNativeInterfaceBases;
  std::vector<RmodTokenDefinition> rmodTokens;
  std::vector<RmodExportedType> rmodExportedTypes;
  std::vector<RmodExportedCallable> rmodExportedCallables;
  std::vector<RmodExportedToken> rmodExportedTokens;
  // EXPORTS schema 4: shape obligations, each a (source,
  // target) pair of Shape TYPES indices this module converts between.
  std::vector<std::pair<uint32_t, uint32_t>> rmodShapeObligations;

  // spec: RMOD-ORIGINS-001
  // The first segment is a file scope. Only an exact entry in the verified
  // origin table changes its display, never the local symbol used in linking.
  const RmodOrigin* sourceOrigin(uint32_t ownerSid, const std::vector<uint32_t>& path) const {
    if (path.empty() || originByScope.empty())
      return nullptr;
    if (ownerSid != moduleNameSid &&
        (ownerSid >= stringPool.size() || moduleNameSid >= stringPool.size() ||
         stringPool[ownerSid] != stringPool[moduleNameSid]))
      return nullptr;
    const auto found = originByScope.find(path.front());
    return found == originByScope.end() ? nullptr : &origins[found->second];
  }

  const RmodOrigin* sourceOrigin(const RmodTypeRecord& type) const {
    const auto& owner = type.kind == RmodTypeKind::Constructed && type.definitionTypeIndex < rmodTypes.size()
        ? rmodTypes[type.definitionTypeIndex] : type;
    return owner.kind == RmodTypeKind::Nominal ? sourceOrigin(owner.moduleIdentitySid, owner.namespacePath) : nullptr;
  }

  const RmodOrigin* sourceOrigin(const RmodSymbolIdentity& identity) const {
    if (identity.ownerKind == RmodFunctionOwnerKind::Type)
      return identity.ownerTypeIndex < rmodTypes.size() ? sourceOrigin(rmodTypes[identity.ownerTypeIndex]) : nullptr;
    return sourceOrigin(identity.ownerModuleSid, identity.namespacePath);
  }

  const std::string& sourceModule(const RmodSymbolIdentity& identity) const {
    if (const auto* library = sourceOrigin(identity))
      return stringPool[library->nameSid];
    return stringPool[identity.ownerKind == RmodFunctionOwnerKind::Namespace ? identity.ownerModuleSid : moduleNameSid];
  }

  std::string_view functionModule(size_t index) const {
    const auto sid = index < functions.size() ? functions[index].originModuleSid.value_or(moduleNameSid)
                                               : moduleNameSid;
    return sid < stringPool.size() ? std::string_view(stringPool[sid]) : std::string_view{};
  }

  std::string scopedName(uint32_t ownerSid, const std::vector<uint32_t>& path,
                         uint32_t nameSid, char separator) const {
    if (nameSid >= stringPool.size())
      return {};
    const auto* library = sourceOrigin(ownerSid, path);
    auto prefix = library ? stringPool[library->nameSid].size() + 1 : 0;
    std::string name;
    for (const auto sid : path) {
      if (sid >= stringPool.size())
        return {};
      name.append(stringPool[sid], prefix);
      prefix = 0;
      name += separator;
    }
    name += stringPool[nameSid];
    return name;
  }

  std::string scopedName(const RmodSymbolIdentity& identity, char separator = '/') const {
    return scopedName(identity.ownerModuleSid, identity.namespacePath, identity.nameSid, separator);
  }
};

// FuncRef: Reference to a function across modules
//
// Used for cross-module calls and as entry points
struct FuncRef {
  uint16_t moduleIndex = 0; // Index of the module
  uint16_t funcIndex = 0;  // Index of the function within the module

  bool operator==(const FuncRef&) const = default;
};

// ItableEntry: Per-class interface table entry
//
// Maps an interface type ID to its implementation in a class
struct ItableEntry {
  uint32_t ifaceTypeId = 0;      // Interface type ID
  uint32_t itableIndex = 0;      // Index into the itable methods blob
  uint16_t methodCount = 0;      // Number of methods in this interface

  bool operator==(const ItableEntry&) const = default;
};

// ClassVtables: Per-class vtable and itable data
//
// Contains the virtual method table and interface tables for a class.
// Used by CALL_VIRT and CALL_IFACE instructions for dynamic dispatch.
struct RuntimeDispatchSignature {
  uint32_t slot = 0;
  std::vector<uint32_t> parameterTypeIds;
  std::vector<RmodNullability> parameterNullabilities;
  std::vector<RmodPassStyle> parameterPassings;
  std::vector<RmodMutability> parameterMutabilities;
  uint32_t returnTypeId = 0;
  RmodNullability returnNullability{RmodNullability::Oblivious};

  bool operator==(const RuntimeDispatchSignature&) const = default;
};

struct ClassVtables {
  uint32_t baseTypeId = 0;
  std::vector<RuntimeDispatchSignature> vtableSignatures;
  std::vector<FuncRef> vtable;            // Virtual method table (for CALL_VIRT)
  std::vector<ItableEntry> itableOffsets; // Interface table offsets
  std::vector<FuncRef> itableMethods;     // Flattened interface method tables
};

// RuntimeTypeKind: Loader-owned classification for a concrete runtime type ID.
//
// The runtime type table is dense and records reference storage separately from
// class/interface identity.  Cast and type-test need both facts so they can
// validate an exact type witness without treating an arbitrary integer as a
// class ID.
enum class RuntimeTypeKind : uint8_t {
  Unknown = 0,
  Value,
  Reference,
  Object,
  String,
  BigInt,
  Handle,
  Array,
  Function,
  Class,
  Interface,
};

// RuntimeTypeDescriptor: Loader-owned semantic metadata for one runtime slot.
//
// RMOD type indices are module-local.  The loader structurally
// interns them into these program-wide slots and retains the small amount of
// shape information required by runtime type tests and diagnostics.
struct RuntimeTypeDescriptor {
  RuntimeTypeKind kind{RuntimeTypeKind::Unknown};
  std::string displayName;
  uint32_t elementTypeId = 0; // Array element type, otherwise zero.
  bool elementNullable = false;
  RmodIntrinsicTypeRole role{RmodIntrinsicTypeRole::Ordinary}; // As its module declares it.
  uint32_t nullableScalarTypeId = 0; // Box payload type for a nullable scalar carrier.
  std::string canonicalIdentity; // Loader-owned length-delimited structural key.
  // A stamped class's class type template: the runtime id of the template's
  // generic definition, otherwise zero (VM-LAYOUT-008(4)).
  uint32_t classTemplateTypeId = 0;
  // Whether this runtime type is a class type template's generic definition,
  // a witness `@type_test` answers for any instantiation (VM-LAYOUT-008(4)).
  bool isClassTemplateDefinition = false;
  // A function type stamped at load, one no module's TYPES spells:
  // the runtime
  // types of its result, then of each parameter in order, and whether each is
  // nullable, so that VM-VER-017(3) is decided for it as for a closed one.
  // Empty for every other type.
  std::vector<uint32_t> functionShapeTypeIds;
  std::vector<uint8_t> functionShapeNullable;
  std::vector<uint8_t> functionParameterPassings{};
  // A closed type of the Token role. Its values are token indexes, not handles.
  // INTRINSIC-RESULT-001(3). Only a closed type of the TypedResult role has this witness.
  uint32_t resultPayloadTypeId = 0;
};

// RuntimeInterfaceMember: Closed signature metadata for one concrete
// interface slot. Generic type-template recipes are substituted before these
// records become visible to runtime dispatch and verification.
struct RuntimeInterfaceMember {
  uint32_t slot = 0;
  std::vector<uint32_t> parameterTypeIds;
  std::vector<RmodNullability> parameterNullabilities;
  std::vector<RmodPassStyle> parameterPassings;
  std::vector<RmodMutability> parameterMutabilities;
  uint32_t returnTypeId = 0;
  RmodNullability returnNullability{RmodNullability::Oblivious};
};

// RuntimeInterfaceType: Loader projection of a closed interface template.
// Interfaces deliberately have no heap layout; their runtime metadata is the
// ordered base-interface set and member-slot signatures only.
struct RuntimeInterfaceType {
  bool isValid = false;
  std::vector<uint32_t> baseTypeIds;
  std::vector<RuntimeInterfaceMember> members;
};

struct RuntimeClassTemplateField {
  uint32_t ordinal = 0;
  uint32_t typeId = 0;
  RmodCompilerValueKind storage{RmodCompilerValueKind::I32};
  uint32_t offset = 0;
  bool isMutable = false;
  bool isReference = false;
  // The field's payload slot in the instance, and what the source called it.
  // A debugger reads an object's fields by these; execution
  // reads none of them, and a module that names no field leaves it empty.
  uint32_t slot = 0;
  std::string name;
};

// RuntimeClassTemplateType: Closed metadata retained for a stamped class.
// VmClassLayout remains the execution/GC projection; this record preserves the
// byte layout and exact substituted field/method facts used to validate it.
// Methods contains only callables that are concrete after substituting the
// class arguments. Function-generic method definitions remain in the rmod
// template tables until a direct call supplies their remaining arguments.
struct RuntimeClassTemplateType {
  bool isValid = false;
  uint32_t baseTypeId = 0;
  uint32_t size = 0;
  uint32_t alignment = 0;
  std::vector<uint32_t> interfaceTypeIds;
  std::vector<RuntimeClassTemplateField> fields;
  std::vector<uint32_t> referenceOffsets;
  std::vector<FuncRef> methods;
};

// StructuralShape: a struct's or record's fields in declaration order, each
// with its first payload slot and exact runtime type, which @equals_builtin
// and @hash_builtin walk. A record's slots index its heap
// object including the header; a struct's index its aggregate storage.
struct StructuralField {
  uint32_t slot = 0;
  uint32_t typeId = 0;
  // What the source called the field, when the module's type template names
  // it. Structural equality and hashing ignore it; a debugger shows it.
  std::string name;
};

struct StructuralShape {
  bool isValid = false;
  bool isRecord = false;
  std::vector<StructuralField> fields;
};

// ClassFieldSlot: one field of a heap object, as its module's layout records
// it. Execution reads a field by the slot the compiler chose; this says which
// slot that is, how wide the field is, and whether it holds a reference, so a
// debugger can read a stopped object's fields without guessing.
// Public output keys live separately on the class. Debug names never select storage.
struct ClassFieldSlot {
  uint32_t slot = 0;       // 32-bit slot within the object, header included
  uint32_t byteSize = 0;   // 8 for a 64-bit field, 4 otherwise
  bool isReference = false;
  uint32_t typeId = 0;     // The field's exact type, or 0 when the module has none

  uint32_t presenceSlot = 0, presenceMask = 0;
  uint32_t writePrefix = 0, nameRank = 0;
  bool operator==(const ClassFieldSlot&) const = default;
};

struct ClassFieldTable {
  bool isValid = false;
  std::vector<ClassFieldSlot> fields;
  std::vector<std::pair<std::string, uint32_t>> outputMembers{};
  // If there are lookup-only names this is the complete lookup index.
  // Otherwise lookup shares outputMembers, including the empty table.
  std::vector<std::pair<std::string, uint32_t>> lookupMembers{};
  uint8_t access = 0;
  std::vector<uint32_t> declarationOrder{};
  bool jsonData = false;
  std::optional<std::string> displayPrefix{};
  uint32_t orderSlot = UINT32_MAX;
  uint32_t writeModule = UINT32_MAX;
  std::vector<uint32_t> orderNames{}; // owner string ids in field order
  bool operator==(const ClassFieldTable&) const = default;
};

// RuntimeValueLayout: Loader projection of one closed structural value layout.
// Sizes and reference offsets remain byte-based because aggregate box/unbox
// copy to and from VM local-memory ranges.
struct RuntimeValueLayout {
  bool isValid = false;
  uint32_t size = 0;
  uint32_t alignment = 0;
  std::vector<uint32_t> referenceOffsets;
};

// IfaceBoxLayout: Runtime interface value representation
//
// Describes the layout of the IfaceBox heap object used to
// represent interface values at runtime.
struct IfaceBoxLayout {
  bool isValid = true;
  uint16_t headerSlots = 0;
  uint16_t fieldCount = 2;  // targetObj (handle), itableIndex (i32)
  std::vector<uint8_t> fieldIsRef; // {true, false} - targetObj is ref, itableIndex is value
  uint16_t totalSlots() const { return static_cast<uint16_t>(headerSlots + fieldCount); }
  std::size_t payloadSlot(uint16_t fieldIndex) const {
    return static_cast<std::size_t>(headerSlots + fieldIndex);
  }
  static constexpr std::size_t TargetObjSlot = 0;
  static constexpr std::size_t ItableIndexSlot = 1;
};

// BoxLayout: Runtime boxed value representation
//
// Describes the layout of the Box heap object used to
// represent boxed value types at runtime.
struct BoxLayout {
  bool isValid = true;
  uint16_t headerSlots = 0;
  uint16_t fieldCount = 3;  // typeId, payload, payload high half
  std::vector<uint8_t> fieldIsRef; // {false, false, false}
  uint16_t totalSlots() const { return static_cast<uint16_t>(headerSlots + fieldCount); }
  std::size_t payloadSlot(uint16_t fieldIndex) const {
    return static_cast<std::size_t>(headerSlots + fieldIndex);
  }
  static constexpr std::size_t TypeIdSlot = 0;
  static constexpr std::size_t PayloadSlot = 1;
  static constexpr std::size_t PayloadHighSlot = 2;
};

// ResultLayout: Runtime result value representation
//
// Describes the layout of the Result heap object used to
// carry ok/err + payload at runtime.
struct ResultLayout {
  bool isValid = true;
  uint16_t headerSlots = 0;
  uint16_t fieldCount = 5;  // flags, payload, err, typeId, payload high half
  std::vector<uint8_t> fieldIsRef; // {false, false, false, false}
  uint16_t totalSlots() const { return static_cast<uint16_t>(headerSlots + fieldCount); }
  std::size_t payloadSlot(uint16_t fieldIndex) const {
    return static_cast<std::size_t>(headerSlots + fieldIndex);
  }
  static constexpr std::size_t FlagsSlot = 0;
  static constexpr std::size_t PayloadSlot = 1;
  static constexpr std::size_t ErrSlot = 2;
  static constexpr std::size_t TypeIdSlot = 3;
  // The payload's high half, set for an i64 or f64 payload.
  static constexpr std::size_t PayloadHighSlot = 4;
  static constexpr int32_t OkMask = 0x1;
  static constexpr int32_t PayloadRefMask = 0x2;
};

// Built-in type ID for the IfaceBox class
// Reserve a special type ID for IfaceBox (avoids collision with user types)
constexpr uint32_t kIfaceBoxTypeId = 0xFFFFFFFE;
// Built-in type ID for the Box class
// Reserve a special type ID for Box (avoids collision with user types)
constexpr uint32_t kBoxTypeId = 0xFFFFFFFD;
// Built-in type ID for the Result class
// Reserve a special type ID for Result (avoids collision with user types)
constexpr uint32_t kResultTypeId = 0xFFFFFFFC;
// VM-GC-006: opaque object slot, with no bytecode field layout.
constexpr uint32_t kWeakTableTypeId = 0xFFFFFFFA;
// VM-VAL-008, VM-GC-006: opaque, immutable content in an object slot.
constexpr uint32_t kBigIntTypeId = 0xFFFFFFF9;

// LoadedModule: A loaded module with resolved imports
//
// After linking, imports are resolved to actual function indices.
struct LoadedModule {
  const ModuleImage* image = nullptr;             // Original module image
  std::vector<FuncRef> resolvedFuncImports;       // Resolved import targets
  // Rmod TYPES index -> loader-owned runtime type slot.
  std::vector<uint32_t> rmodTypeRuntimeIds;
  // Rmod INST requests targeting type templates resolve to concrete
  // loader-owned slots here. Callable requests and unresolved entries are 0.
  std::vector<uint32_t> rmodInstantiationTypeRuntimeIds;
  // ERROR_CODES entry -> runtime code (VM-LOAD-017).
  std::vector<uint32_t> codeRuntimeIds;
  // MODULE_INIT, linked (VM-LOAD-018): the runtime
  // class of the module's state object, 0 for a module with no initializer.
  uint32_t moduleStateTypeId = 0;
};

// A program-defined error code after linking (VM-LOAD-017).
struct RuntimeErrorCode {
  // The defining module's identity, namespace path and name, joined by '.'.
  std::string displayName;
  // The payload contract: a class runtime type, or 0 for a code thrown
  // without a payload (VM-TRAP-015).
  uint32_t payloadTypeId = 0;
  uint16_t moduleIndex = 0;
};

// LoadedProgram: Fully loaded and linked program
//
// Contains all modules after linking, with shared type information
// and vtables/itables for dynamic dispatch.
struct LoadedProgram;

// The byte width of one element of an array of `elemTypeId`:
// u8 elements pack to one byte and i64/f64 elements take eight. An array whose
// elements are flagged as references (including conservative generic handle
// storage) keeps 4 bytes.
inline uint8_t arrayElementWidth(const LoadedProgram& program,
                                 uint32_t elemTypeId,
                                 bool elemIsRef);

struct NativeProgram;

// A program-wide generic virtual site (VM-GEN-011): a
// generic slot of a dispatch class at the call's own type arguments, and the
// implementation every class below the dispatch class has there, stamped at
// load (a closed world: the load set), sorted by class runtime type id.
struct GenericVirtualSite {
  uint32_t dispatchTypeId = 0;
  uint32_t slot = 0;
  std::vector<uint32_t> methodTypeArgs;
  std::vector<std::pair<uint32_t, FuncRef>> targets;
  RuntimeDispatchSignature signature; // Resolved slot contract while verifying callers.
};

// The implementation a site dispatches to for a receiver of `classTypeId`,
// or nullptr when the class has none there (VM-GEN-011).
const FuncRef* findGenericVirtualTarget(const GenericVirtualSite& site, uint32_t classTypeId) noexcept;

struct ModuleInitializationSnapshot;

struct LoadedProgram {
#ifdef RILL_VM_RECORD_LIMIT
  std::shared_ptr<const struct InterpreterRecords> records;
#endif
  std::vector<GenericVirtualSite> genericVirtualSites;  // VM-GEN-011
  // The modules that carry MODULE_INIT, in the order every isolate runs their
  // initializers (VM-LOAD-018).
  std::vector<uint16_t> initializationOrder;
  // What every isolate runs after them for the selected entry: the files of a TypeScript library
  // that an export needs (CONTRACT-HOST-004(9)). Set where the entry is selected.
  std::vector<FuncRef> entryRuns;
  std::shared_ptr<const ModuleInitializationSnapshot> initialized;
  // The verified loader owns the frozen images. Direct, borrowed programs
  // leave this empty and copy literal bytes into the heap.
  std::shared_ptr<const std::vector<ModuleImage>> ownedImages;
  std::vector<LoadedModule> modules;           // All loaded modules
  std::vector<VmModule::VmClassLayout> classLayouts; // Unified class layouts
  // INTRINSIC-013(1): the class of each byte-storage role, by kind.
  std::array<uint32_t, 13> byteViewTypeIds{};
  std::vector<uint8_t> typeIsRef;             // Unified "is reference" flags
  std::vector<uint8_t> typeIsCapability;      // Runtime types bound to the Capability role
  // Runtime interfaces that are shapes: their values are never
  // boxed (VM-LOAD-016).
  std::vector<uint8_t> typeIsShape;
  std::vector<RuntimeTypeKind> runtimeTypeKinds; // Loader-owned type-ID metadata
  std::vector<RuntimeTypeDescriptor> runtimeTypes; // Loader-owned type descriptors
  std::vector<RuntimeInterfaceType> runtimeInterfaces; // Closed interface metadata
  std::vector<RuntimeClassTemplateType> runtimeClasses; // Closed class metadata
  std::vector<RuntimeValueLayout> valueLayouts; // Closed value layouts by runtime type
  std::vector<StructuralShape> structuralShapes; // Struct and record fields by runtime type
  std::vector<ClassFieldTable> classFields;   // Heap-object fields by runtime type, for reading
  std::vector<FuncRef> closureFuncs;          // Closure function references
  // Heap-object runtime type -> source-visible function type for closure
  // environments. Zero means the object is not a closure value.
  std::vector<uint32_t> closureExposedTypeIds;
  // The pairs (function type << 32 | a closure's exposed function type) of a
  // function type and a different exposed type that is callable through it
  // (VM-VER-017(3)),
  // over every function type and every closure of the program, sorted: what
  // a CALL_CLOSURE with a site signature (VM-EXEC-017), a type test or cast
  // (VM-LAYOUT-010(5)) accept besides the exposed type itself. Filled once at load.
  std::vector<uint64_t> closureCallAgreements;
  // spec: VM-VER-017(3). Only pairs needing work have a plan. The
  // local includes the environment at position zero.
  struct Conversion {
    uint32_t type = 0;
    bool extract = false;
    bool nullable = false;
  };
  struct ClosurePlan {
    struct Input { uint16_t local; Conversion conversion; };
    std::vector<Input> inputs;
    uint16_t omitted = 0;
    Conversion result;
  };
  std::map<uint64_t, ClosurePlan> closurePlans;
  // Program codes by runtime id - kFirstProgramRuntimeCode (VM-LOAD-017).
  std::vector<RuntimeErrorCode> errorCodes;
  std::vector<ModuleTokenSpec> tokens;        // Global token table
  std::map<uint32_t, std::vector<LinkedProvider>> providers; // Ascending program token id
  std::vector<uint16_t> tokenDefModules;      // Global token -> defining module index
  uint32_t settlementTypeId = 0;                // Private deferred-task capability
  uint32_t i32TypeId = 0;                      // Built-in i32 type ID
  uint32_t boolTypeId = 0;                     // Built-in bool type ID (scalar boxes)
  uint32_t u8TypeId = 0;                       // Built-in u8 type ID (packed arrays)
  uint32_t f32TypeId = 0;                      // Built-in f32 type ID (scalar boxes)
  uint32_t i64TypeId = 0;                      // Built-in i64 type ID (8-byte elements)
  uint32_t f64TypeId = 0;                      // Built-in f64 type ID (8-byte elements)
  uint32_t objectTypeId = 0;                   // Built-in object runtime slot
  uint32_t stringTypeId = 0;                   // Built-in string runtime slot
  uint32_t bigIntTypeId = 0;                   // Built-in bigint runtime slot
  uint32_t handleTypeId = 0;                   // Built-in handle runtime slot

  // Per-class vtables and itables for dynamic dispatch
  std::vector<ClassVtables> classVtables;

  // IfaceBox layout (cached for fast allocation)
  IfaceBoxLayout ifaceBoxLayout;
  // Box layout (cached for fast allocation)
  BoxLayout boxLayout;
  // Result layout (cached for fast allocation)
  ResultLayout resultLayout;

  // Host natives bound at load (natives/natives.h); null when the program
  // imports none.
  std::shared_ptr<const NativeProgram> natives;
};

inline uint8_t arrayElementWidth(const LoadedProgram& program,
                                 uint32_t elemTypeId,
                                 bool elemIsRef) {
  if (elemIsRef || elemTypeId == 0)
    return 4;
  if (elemTypeId == program.u8TypeId)
    return 1;
  if (elemTypeId == program.i64TypeId || elemTypeId == program.f64TypeId)
    return 8;
  return 4;
}

// The name a runtime code reports under: a catalogue code's
// name, or a program code's display name.
std::string runtimeCodeName(const LoadedProgram& program, uint32_t code);

// Whether a runtime type is a shape interface.
inline bool isShapeType(const LoadedProgram& program, uint32_t typeId) noexcept {
  return typeId < program.typeIsShape.size() && program.typeIsShape[typeId] != 0;
}

// Return the loader-owned classification for an exact runtime type ID.
// Type ID zero and IDs outside the loaded type universe are Unknown.
RuntimeTypeKind runtimeTypeKind(const LoadedProgram& program,
                                uint32_t typeId) noexcept;

// Return the loader-owned descriptor for an exact runtime type ID. Invalid
// IDs return nullptr.
const RuntimeTypeDescriptor* runtimeTypeDescriptor(
    const LoadedProgram& program, uint32_t typeId) noexcept;

// Rebuild the stable SHA-256 contract fingerprint from an exported type's
// normalized identity/descriptor and its exact closed layout/dispatch or
// type-template recipe. The loader uses decoded evidence instead of trusting
// provider-supplied fingerprint bytes during Type linking.
bool rebuildRmodSignatureFingerprint(const ModuleImage& image, const RmodFunctionSignature& signature,
    RmodTypeContractFingerprint& fingerprint, std::string* outError);

bool rebuildRmodTypeContractFingerprint(
    const ModuleImage& image,
    const RmodExportedType& exported,
    RmodTypeContractFingerprint& fingerprint,
    std::string* outError);

// Both classes are named by linked runtime IDs. Walk the actual class's base chain.
bool classAssignableTo(const LoadedProgram& program, uint32_t actualTypeId, uint32_t targetTypeId);

// Resolve an exact interface runtime slot in a class dispatch table. Both IDs
// are loader-owned structural slots; module-local rmod indices are never
// accepted here.
bool tryFindInterfaceDispatch(const LoadedProgram& program,
                              uint32_t actualTypeId,
                              uint32_t interfaceTypeId,
                              std::size_t& interfaceIndex);

// spec: VM-LAYOUT-008(4) — whether the runtime type is a class type template's
// generic definition, and whether a class, or a class on its base chain, is a
// stamping of that template: `@type_test` against the definition answers for
// any instantiation.
bool isClassTemplateDefinition(const LoadedProgram& program, uint32_t typeId) noexcept;
bool instantiatesClassTemplate(const LoadedProgram& program,
                               uint32_t classTypeId,
                               uint32_t definitionTypeId);

// Resource budgets for one loader instantiation transaction. These limits
// apply across callable and type-template caches so an expanding dependency
// graph cannot evade a budget by alternating between the two kinds.
struct InstantiationLimits {
  std::size_t maximumDepth = 256;
  std::size_t maximumNewKeys = 4096;
  std::size_t maximumStampedCodeBytes = 16 * 1024 * 1024;
  std::size_t maximumPatchWork = 1024 * 1024;
};

// Load a program from module images
//
// Links all modules together, resolving imports and exports,
// and prepares the program for execution.
//
// Parameters:
//   images: Module images to load
//   out: Receives the loaded program
//   outError: Receives error message if loading fails
//
// Returns:
//   true if loading succeeded, false otherwise
std::array<uint8_t, 32> moduleSha256(std::string_view bytes);

// Draws `units` on the work allowance of the load in progress on this thread
// (VM-LOAD-019(3)): for the passes of a load, in this
// file or another, whose work can grow faster than the modules they read. A
// load that exhausts its allowance fails with "vm.load: loader work budget
// exhausted"; outside a load the call does nothing.
void chargeLoaderWork(uint64_t units);

// spec: VM-LOAD-020(2)
constexpr uint64_t providerSortWork(uint64_t count) {
  return count < 2 ? 0 : count * std::bit_width(count - 1);
}

bool loadProgram(std::vector<ModuleImage>& images, LoadedProgram& out,
                 std::string* outError);

bool loadProgram(std::vector<ModuleImage>& images, LoadedProgram& out,
                 std::string* outError,
                 const InstantiationLimits& instantiationLimits,
                 bool* hasFileContext = nullptr, LoadDetails* details = nullptr);

// Standalone metadata must pass the ordinary local loader checks.
bool verifyLocalModuleMetadata(const ModuleImage&, std::string* error = nullptr);

} // namespace caldril::vm
