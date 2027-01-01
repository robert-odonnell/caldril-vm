// Host natives.
//
// A sealed native interface is implemented only by the host. A module names
// each native it calls, and each interface it creates, in a Native IMPORTS
// entry; bindNatives resolves every one of them against the libraries the host
// registered, and checks the grants they need, before anything runs. A call is
// CALL_NATIVE: the intrinsic convention (arguments in r1..rN, a method's
// receiver in r1, the result in r0) against that binding.
//
// Types cross the boundary as witnesses: indexes into one program-wide table
// built at bind from the natives' declared signatures and the modules'
// NATIVE_TYPES sections, which carry every crossing record's and class's field
// names and declared field types. A nominal type has one witness per program
// (per nullability); the host reads names through it, never from debug data.
//
// An instance of a native interface is a host object: a heap cell of the
// built-in type kHostObjectTypeId holding the interface's runtime type, the
// library that made it and the host's 64-bit id. Its identity is the cell's.
// The host's finaliser runs once the collector frees the cell, or when the
// machine closes.
//
// No collection runs inside a native call: allocation never collects, and the
// handler offers the collector a safepoint only after the result is in r0.

#pragma once
#include "caldril/caldril_native.h"
#include "runtime/vm/work_meter.h"
#include "runtime/vm/vm_traps.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <atomic>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "runtime/vm/grants.h"
#include "runtime/vm/vm_cell.h"

namespace caldril::vm {

struct LoadDetails;

struct LoadedProgram;
class IMemoryManager;
struct NativeCallState;
class NativeAncestry;
struct VmExecResult;
struct VmHost;
struct FuncRef;

// The host object cell: [interface runtime type, library, id low, id high].
constexpr uint32_t kHostObjectTypeId = 0xFFFFFFFB;
struct HostObjectLayout {
  static constexpr uint16_t Slots = 4;
  static constexpr std::size_t InterfaceSlot = 0;
  static constexpr std::size_t LibrarySlot = 1;
  static constexpr std::size_t IdLowSlot = 2;
  static constexpr std::size_t IdHighSlot = 3;
};

// A native callback: zero on success, anything else traps NativeFailed with
// the message the host set (rill_native_fail).
using NativeFn = rill_native_fn;
using NativeFinalizer = void (*)(void* userdata, uint64_t hostId);

struct NativeMethodDef {
  std::string symbol;
  std::string slots;          // "<return>:<parameters>", receiver included; empty accepts any
  uint32_t requiredRights = 0;
  NativeFn fn = nullptr;
  void* userdata = nullptr;
};

struct NativeInterfaceDef {
  std::string name;
  uint32_t requiredRights = 0;
  NativeFn create = nullptr;  // create<T>(); null when the host offers no factory
  void* createUserdata = nullptr;
  std::vector<NativeMethodDef> methods;
};

struct NativeLibraryDef {
  std::string name;
  uint32_t version = 0;
  std::vector<std::string> rights;  // the rights domain: right i is bit i
  std::vector<NativeInterfaceDef> interfaces;
  NativeFinalizer finalize = nullptr;
  rill_native_isolate_open_fn isolateOpen = nullptr;
  rill_native_isolate_close_fn isolateClose = nullptr;
  rill_native_isolate_finalize_fn isolateFinalize = nullptr;
  // The Host ABI's rill_native_bind_fn, which it calls once the program is bound.
  void* bind = nullptr;
  void* userdata = nullptr;
};

// The library contracts and their implementation defaults, frozen at bind.
struct NativeRegistrations {
  std::vector<NativeLibraryDef> libraries;

  const NativeLibraryDef* find(const std::string& name, std::size_t* index = nullptr) const;
};

struct NativeImplementation {
  NativeFn fn = nullptr;
  void* userdata = nullptr;
  std::size_t libraryIndex = 0;
};

// One sequence per admitted machine, shared by all its execution contexts.
struct NativeCallSequence {
  uint32_t generation = 0;
  std::atomic<uint32_t> counter{0};
};

// Zero means that the loaded runtime cannot admit any more machines.
uint32_t nextNativeMachineGeneration() noexcept;

struct NativeLifecycle {
  std::string name;
  NativeFinalizer finalize = nullptr;
  void* userdata = nullptr;
  rill_native_isolate_open_fn open = nullptr;
  rill_native_isolate_close_fn close = nullptr;
  rill_native_isolate_finalize_fn isolateFinalize = nullptr;
};

// An opened instance can outlive its isolate's heap when a root result
// retains a host object. The last owner closes it after finalization.
struct NativeInstance {
  rill_native_isolate_close_fn close = nullptr;
  void* userdata = nullptr;
  uint32_t isolate = 0;
  void* value = nullptr;

  ~NativeInstance();
};

// One machine's grants, dispatch functions and callback userdata.
struct NativeDirectory {
  std::vector<NativeImplementation> implementations;
  std::vector<NativeLifecycle> lifecycles;
  NativeGrants grants;

  void finalize(uint32_t library, uint64_t hostId, void* instance = nullptr) const;
};

class NativeInstances {
public:
  static std::shared_ptr<const NativeInstances> open(
      std::shared_ptr<const NativeDirectory> directory, uint32_t isolate,
      const NativeGrants& grants);

  std::shared_ptr<const NativeInstance> get(uint32_t library) const;
  void finalize(uint32_t library, uint64_t hostId) const;

private:
  explicit NativeInstances(std::shared_ptr<const NativeDirectory> directory);

  std::shared_ptr<const NativeDirectory> directory_;
  std::vector<std::shared_ptr<const NativeInstance>> instances_;
};

// The kinds a native sees a type as (rill_type_kind).
enum class NativeTypeKind : uint8_t {
  None = 0,
  Void,
  Bool,
  I32,
  U8,
  I64,
  F32,
  F64,
  String,
  Array,
  Record,
  Class,
  Union,
  Choice,
  Native,
  Tuple,
  Object,
  Other,
  Map,  // a class of the Map role (Std.Map<K, V>): items are the key and value types
};

// One witness: a type as the program declares it. Unions keep their members,
// records and classes their fields and names, nullability its flag. Index 0 is
// no type.
struct NativeTypeInfo {
  NativeTypeKind kind{NativeTypeKind::None};
  bool nullable = false;
  uint32_t runtimeTypeId = 0;
  std::string name;
  std::vector<uint32_t> items;     // union members, field types, array element, tuple elements, type arguments
  std::vector<std::string> texts;  // field names (record, class) or choices (string choice)
  std::vector<uint32_t> fieldSlots;
  std::vector<uint8_t> fieldWide;
};

// Flags of a binding, as rill_native_binding reports them.
constexpr uint32_t kNativeCreate = 1;
constexpr uint32_t kNativeStatic = 2;

struct NativeBinding {
  const NativeLibraryDef* library = nullptr;
  uint32_t libraryIndex = 0;
  uint16_t arity = 0;                    // machine arguments, receiver included
  std::vector<uint32_t> parameterTypes;  // one per machine argument; the receiver's is the interface
  uint32_t resultType = 0;
  bool returnsStringArray = false;
  uint32_t flags = 0;                    // kNativeCreate, kNativeStatic
  std::size_t index = 0;                 // in NativeProgram::bindings
  std::string interfaceName;
  std::string symbol;                    // empty for a factory
  std::string label;                     // symbol or create<Interface>, for traps
};

// The program's natives: every binding, which binding each Native import is,
// and the witness table they read and build values by.
struct NativeProgram {
  std::shared_ptr<const NativeRegistrations> registrations;
  struct RequiredGrant {
    std::size_t firstModule = 0;
    uint32_t mask = 0;
    std::set<std::string> users;
  };
  std::map<std::pair<std::string, std::string>, RequiredGrant> requiredGrants;
  std::vector<NativeBinding> bindings;
  // By module and import ordinal: the binding's index, or -1.
  struct Import {
    int32_t binding = -1;
    uint32_t rights = 0;
  };
  std::vector<std::vector<Import>> byImport;
  std::vector<NativeTypeInfo> types;  // types[0] is none
  // The non-nullable witness of each record, class and native interface by
  // runtime type, so a value's exact type has a witness: a union's arm, a
  // subclass of a declared class, the interface a host object was made as.
  std::map<uint32_t, uint32_t> exactTypes;
  // Each native interface's direct bases, by runtime type (D13).
  std::map<uint32_t, std::vector<uint32_t>> interfaceBases;

  // spec: CONTRACT-NATIVES-003(1)
  const NativeTypeInfo* type(uint32_t witness) const {
    return witness != 0 && witness < types.size() ? &types[witness] : nullptr;
  }
  uint32_t exactType(uint32_t runtimeTypeId) const {
    const auto found = exactTypes.find(runtimeTypeId);
    return found == exactTypes.end() ? 0u : found->second;
  }
};

// Resolve every native import and capture its default implementation. The
// legacy load path supplies grants so its combined diagnostic is preserved.
bool bindNatives(LoadedProgram& program,
                 std::shared_ptr<const NativeRegistrations> registrations,
                 NativeDirectory& defaults, const NativeDirectory* grants,
                 std::string* outError, LoadDetails* details = nullptr);

bool checkNativeGrants(const LoadedProgram& program, const NativeDirectory& directory,
                       std::string* outError, LoadDetails* details = nullptr);

// True when the native interface `source` is `target` or extends it.
bool nativeInterfaceIs(const LoadedProgram& program, uint32_t source, uint32_t target);

// True when some module of the program imports a native.
bool programUsesNatives(const LoadedProgram& program);

// When `entry`, declared to return a reference, returned a host object, note
// its library, id and interface in `result`, read before the heap is gone.
// The heap then leaves that object's finaliser to the Host ABI.
void noteHostResult(const LoadedProgram& program, const FuncRef& entry,
                    IMemoryManager& memory, VmExecResult& result,
                    const NativeInstances* instances = nullptr);

// The VM state behind the active callback's opaque C API identity.
struct NativeCallState {
  const LoadedProgram& program;
  const NativeProgram& natives;
  const NativeBinding& binding;
  IMemoryManager& memory;
  const VmCell* regs = nullptr;  // r0..; arguments in r1..rN
  std::size_t regCount = 0;
  // The Host ABI machine the call runs on (rill_native_call_machine).
  const void* machine = nullptr;
  uint32_t isolate = 0;
  VmCell result = 0;
  bool returned = false;
  std::string failure;
  const NativeAncestry& invocationChain;
  std::optional<TrapException> pendingTrap = std::nullopt;
  metering::Meter* executionMeter = nullptr;
  bool allocationFailed = false;
  bool failureMessageAllocationFailed = false;
  const VmHost* host = nullptr;
};

int invokeNative(const NativeImplementation& implementation, NativeCallSequence& sequence,
                 NativeCallState& call);
NativeCallState* resolveNativeCall(rill_native_call call) noexcept;

// The value helpers the C API is made of. Each returns false / nullopt for a
// value that is not what the call asked for; the C API turns that into a
// failure.
namespace native_values {

bool isNull(VmCell value);
// A cell of the witnessed type as a host reads it: null and undefined are both 0.
VmCell valueForHost(const NativeCallState& call, uint32_t type, VmCell value);
// The payload cell of a scalar box; false when the value is not a box.
bool unbox(const NativeCallState& call, VmCell value, VmCell& out);
bool string(const NativeCallState& call, VmCell value, std::string_view& out);
bool arrayLength(const NativeCallState& call, VmCell value, std::size_t& out);
bool arrayElement(const NativeCallState& call, VmCell value, std::size_t index, VmCell& out);
bool field(const NativeCallState& call, VmCell value, uint32_t type, std::size_t field, VmCell& out);
bool hostId(const NativeCallState& call, VmCell value, uint64_t& out);
// The exact witness of a record, class instance or host object; 0 otherwise.
uint32_t exactType(const NativeCallState& call, VmCell value);
// The union member `value` is an instance of, or nullopt.
std::optional<std::size_t> unionMember(const NativeCallState& call, VmCell value, uint32_t unionType);

// A map, a class of the Map role: its live entries in insertion order,
// read and built without the host knowing the map's layout. A built map is
// left unindexed; the map's own code indexes it on its first lookup.
bool mapLength(const NativeCallState& call, VmCell map, uint32_t mapType, std::size_t& out);
bool mapEntry(const NativeCallState& call, VmCell map, uint32_t mapType, std::size_t index,
              VmCell& key, VmCell& value);
std::optional<VmCell> newMap(NativeCallState& call, uint32_t mapType);
bool mapAdd(NativeCallState& call, VmCell map, uint32_t mapType, VmCell key, VmCell value);

VmCell newString(NativeCallState& call, std::string_view text);
void validateStringResult(NativeCallState& call, VmCell value);
// Whether a value that a host hands back is a reference of the declared type: a native reference is a live
// host object of that interface or of one derived from it, and no other type takes a host object for its own.
bool referenceFits(const NativeCallState& call, uint32_t witness, VmCell value);
void validateResultStringGraph(NativeCallState& call);
std::optional<VmCell> newArray(NativeCallState& call, uint32_t arrayType, std::size_t length);
bool arraySet(NativeCallState& call, VmCell array, std::size_t index, VmCell value);
// A record, or a class instance with no constructor run.
std::optional<VmCell> newRecord(NativeCallState& call, uint32_t type);
bool fieldSet(NativeCallState& call, VmCell record, uint32_t type, std::size_t field, VmCell value);
std::optional<VmCell> box(NativeCallState& call, uint32_t scalarType, VmCell payload);
std::optional<VmCell> newHost(NativeCallState& call, uint32_t nativeType, uint64_t hostId,
                              std::optional<uint32_t> libraryIndex = std::nullopt);

}  // namespace native_values

}  // namespace caldril::vm
