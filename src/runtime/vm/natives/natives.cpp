#include "runtime/vm/load_details.h"
// Host natives: binding at load, the witness table natives
// read and build values through, and the value helpers.

#include "runtime/vm/natives/natives.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <tuple>
#include <unordered_set>

#include "runtime/vm/floating_point.h"
#include "runtime/vm/memory/handles.h"
#include "runtime/vm/memory/memory_manager.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_exec_internal.h"
#include "runtime/vm/slot_storage.h"
#include "runtime/vm/vm_exec.h"

namespace caldril::vm {

namespace {

struct ActiveNativeCall {
  rill_native_call identity = 0;
  NativeCallState* state = nullptr;
};

// Only the driving thread can see the active callback.
thread_local ActiveNativeCall activeNativeCall;
std::atomic<uint32_t> lastMachineGeneration{0};

}  // namespace

// spec: CONTRACT-NATIVES-004(7)
uint32_t nextNativeMachineGeneration() noexcept {
  auto previous = lastMachineGeneration.load(std::memory_order_relaxed);
  do {
    if (previous == std::numeric_limits<uint32_t>::max())
      return 0;
  } while (!lastMachineGeneration.compare_exchange_weak(
      previous, previous + 1, std::memory_order_relaxed));
  return previous + 1;
}

// spec: CONTRACT-NATIVES-004(7)
int invokeNative(const NativeImplementation& implementation, NativeCallSequence& sequence,
                 NativeCallState& call) {
  auto previous = sequence.counter.load(std::memory_order_relaxed);
  do {
    if (previous == std::numeric_limits<uint32_t>::max())
      throw TrapException(0, TrapCode::BudgetExhausted, "native callback counter exhausted");
  } while (!sequence.counter.compare_exchange_weak(
      previous, previous + 1, std::memory_order_relaxed));
  const auto identity = (static_cast<rill_native_call>(sequence.generation) << 32) |
                         (previous + 1);

  struct RestoreActiveCall {
    ActiveNativeCall previous = activeNativeCall;
    ~RestoreActiveCall() { activeNativeCall = previous; }
  } restore;
  activeNativeCall = {identity, &call};
  call.executionMeter = metering::Meter::current();
  metering::Meter::Scope hostWork(nullptr);
  HostRounding hostRounding;
  const auto checkEnvironment = [] {
    if (!hasCanonicalFloatingPointEnvironment()) {
      restoreCanonicalFloatingPointEnvironment();
      throw TrapException(0, TrapCode::FloatingPointEnvironment,
                          "native left non-default floating-point controls");
    }
  };
  int status;
  try {
    status = implementation.fn(implementation.userdata, identity);
  } catch (...) {
    checkEnvironment();
    throw;
  }
  checkEnvironment();
  return status;
}

// spec: HOST-NATIVE-003(2), CONTRACT-NATIVES-004(7)
NativeCallState* resolveNativeCall(rill_native_call call) noexcept {
  return call == activeNativeCall.identity ? activeNativeCall.state : nullptr;
}

// VM-NATIVE-004(1). Registration order is the binding's libraryIndex.
void ChildNativeGrants::bind(NativeGrants grants, const NativeRegistrations* registrations) {
  indexed_.clear();
  named_ = std::move(grants);
  if (!registrations || named_.empty())
    return;
  indexed_.resize(registrations->libraries.size());
  for (std::size_t i = 0; i < indexed_.size(); ++i) {
    const auto grant = named_.find(registrations->libraries[i].name);
    if (grant != named_.end())
      indexed_[i] = {grant->second, true};
  }
}

const NativeLibraryDef* NativeRegistrations::find(const std::string& name, std::size_t* index) const {
  for (std::size_t i = 0; i < libraries.size(); ++i) {
    if (libraries[i].name == name) {
      if (index)
        *index = i;
      return &libraries[i];
    }
  }
  return nullptr;
}

// spec: VM-NATIVE-005(4)
void NativeDirectory::finalize(uint32_t library, uint64_t hostId, void* instance) const {
  if (library >= lifecycles.size())
    return;
  const auto& lifecycle = lifecycles[library];
  metering::Meter::Scope hostWork(nullptr);
  HostRounding hostRounding;
  if (lifecycle.isolateFinalize)
    lifecycle.isolateFinalize(lifecycle.userdata, instance, hostId);
  else if (lifecycle.finalize)
    lifecycle.finalize(lifecycle.userdata, hostId);
}

NativeInstance::~NativeInstance() {
  if (close) {
    metering::Meter::Scope hostWork(nullptr);
    HostRounding hostRounding;
    try {
      close(userdata, isolate, value);
    } catch (...) {
      // A teardown callback cannot prevent cleanup of other instances.
    }
  }
}

NativeInstances::NativeInstances(std::shared_ptr<const NativeDirectory> directory)
    : directory_(std::move(directory)), instances_(directory_->lifecycles.size()) {}

// spec: VM-NATIVE-004(1)
std::shared_ptr<const NativeInstances> NativeInstances::open(
    std::shared_ptr<const NativeDirectory> directory, uint32_t isolate, const NativeGrants& grants) {
  if (!directory || std::none_of(directory->lifecycles.begin(), directory->lifecycles.end(),
      [](const auto& library) { return library.open || library.isolateFinalize; }))
    return {};
  auto instances = std::shared_ptr<NativeInstances>(new NativeInstances(std::move(directory)));
  const auto& libraries = instances->directory_->lifecycles;
  metering::Meter::Scope hostWork(nullptr);
  for (std::size_t index = 0; index < libraries.size(); ++index) {
    const auto& library = libraries[index];
    if (!library.open || !grants.contains(library.name))
      continue;
    auto instance = std::make_shared<NativeInstance>();
    instance->userdata = library.userdata;
    instance->isolate = isolate;
    int status = -1;
    {
      HostRounding hostRounding;
      try {
        status = library.open(library.userdata, isolate, &instance->value);
      } catch (...) {
        // A foreign callback exception is an open refusal.
      }
    }
    if (status != 0)
      throw TrapException(0, TrapCode::NativeFailed, library.name + ": isolate open refused");
    instance->close = library.close;
    instances->instances_[index] = std::move(instance);
  }
  return instances;
}

std::shared_ptr<const NativeInstance> NativeInstances::get(uint32_t library) const {
  return library < instances_.size() ? instances_[library] : nullptr;
}

void NativeInstances::finalize(uint32_t library, uint64_t hostId) const {
  const auto instance = get(library);
  directory_->finalize(library, hostId, instance ? instance->value : nullptr);
}

namespace {

std::string stringAt(const ModuleImage& image, uint32_t sid) {
  return sid < image.stringPool.size() ? image.stringPool[sid] : std::string{};
}

std::string nominalName(const ModuleImage& image, const RmodTypeRecord& type) {
  // spec: RMOD-ORIGINS-001
  // A native's contract uses the namespace declared by the library. The
  // library qualifier used to distinguish file scopes is internal to the link.
  return image.scopedName(type.moduleIdentitySid, type.namespacePath, type.nameSid, '.');
}

const RmodNativeTypeWitness* witnessOf(const ModuleImage& image, uint32_t typeIndex) {
  const auto found = std::lower_bound(
      image.rmodNativeTypes.begin(), image.rmodNativeTypes.end(), typeIndex,
      [](const RmodNativeTypeWitness& witness, uint32_t index) { return witness.typeIndex < index; });
  return found != image.rmodNativeTypes.end() && found->typeIndex == typeIndex ? &*found : nullptr;
}

const RmodExportedType* exportOf(const ModuleImage& image, uint32_t typeIndex) {
  for (const auto& exported : image.rmodExportedTypes) {
    if (!exported.provider && exported.nominalTypeIndex == typeIndex)
      return &exported;
  }
  return nullptr;
}

bool isScalar(NativeTypeKind kind) {
  switch (kind) {
    case NativeTypeKind::Bool:
    case NativeTypeKind::I32:
    case NativeTypeKind::U8:
    case NativeTypeKind::I64:
    case NativeTypeKind::F32:
    case NativeTypeKind::F64:
      return true;
    default:
      return false;
  }
}

char slotOf(const NativeTypeInfo& type) {
  if (type.kind == NativeTypeKind::Void)
    return 'v';
  if (isScalar(type.kind) && type.nullable)
    return 'o';
  switch (type.kind) {
    case NativeTypeKind::Bool: return 'z';
    case NativeTypeKind::I32: return 'i';
    case NativeTypeKind::U8: return 'b';
    case NativeTypeKind::I64: return 'l';
    case NativeTypeKind::F32: return 'f';
    case NativeTypeKind::F64: return 'd';
    case NativeTypeKind::String:
    case NativeTypeKind::Choice: return 's';
    case NativeTypeKind::Array: return 'a';
    default: return 'o';
  }
}

// Witness ids can differ between modules; compare recursive shapes.
bool sameNativeType(const NativeProgram& p, uint32_t a, uint32_t b,
                    std::set<std::pair<uint32_t, uint32_t>>& seen) {
  if (a == b || !seen.emplace(a, b).second) return true;
  const auto& x = p.types.at(a);
  const auto& y = p.types.at(b);
  if (x.kind != y.kind || x.nullable != y.nullable || x.name != y.name ||
      x.texts != y.texts || x.items.size() != y.items.size()) return false;
  for (std::size_t i = 0; i < x.items.size(); ++i)
    if (!sameNativeType(p, x.items[i], y.items[i], seen)) return false;
  return true;
}

std::string nativeTypeText(const NativeProgram& p, uint32_t id, std::set<uint32_t> path = {}) {
  const auto& t = p.types.at(id);
  std::string text = t.name.empty() ? std::string(1, slotOf(t)) : t.name;
  text += "[kind=" + std::to_string(static_cast<unsigned>(t.kind)) + "]";
  if (t.nullable) text += "?";
  if (!path.insert(id).second) return text + "...";
  text += "{";
  for (const auto& name : t.texts) text += name + ",";
  text += ";";
  for (const auto item : t.items) text += nativeTypeText(p, item, path) + ",";
  return text + "}";
}

std::string nativeSignatureText(const NativeProgram& p, const NativeBinding& b) {
  std::string text = "(";
  for (std::size_t i = 0; i < b.parameterTypes.size(); ++i) {
    if (i) text += ", ";
    text += nativeTypeText(p, b.parameterTypes[i]);
  }
  return text + ") -> " + nativeTypeText(p, b.resultType);
}

// Builds the program's witness table. A nominal type (record, class, native
// interface) has one witness per program and nullability, found by its runtime
// type; a structural one (union, array, choice, tuple) one per module use.
class TypeBuilder {
public:
  // spec: CONTRACT-NATIVES-003(1)
  TypeBuilder(const LoadedProgram& program, NativeProgram& out) : program_(program), out_(out) {
    if (out_.types.empty())
      out_.types.emplace_back();
    for (std::size_t module = 0; module < program_.modules.size(); ++module) {
      const auto* image = program_.modules[module].image;
      if (!image)
        continue;
      const auto& ids = program_.modules[module].rmodTypeRuntimeIds;
      for (const auto& layout : image->rmodTypeLayouts) {
        if (!layout.isRecord || layout.typeIndex >= ids.size())
          continue;
        records_.try_emplace(ids[layout.typeIndex], module, &layout);
      }
      for (uint32_t index = 0; index < image->rmodTypes.size() && index < ids.size(); ++index)
        if (image->rmodTypes[index].kind == RmodTypeKind::Nominal && ids[index] != 0)
          names_.try_emplace(ids[index], nominalName(*image, image->rmodTypes[index]));
    }
  }

  uint32_t fromUse(std::size_t module, uint32_t typeIndex, bool nullable) {
    const auto* image = program_.modules[module].image;
    const auto& ids = program_.modules[module].rmodTypeRuntimeIds;
    const bool nominal = image && typeIndex < image->rmodTypes.size() &&
                         (image->rmodTypes[typeIndex].kind == RmodTypeKind::Nominal ||
                          image->rmodTypes[typeIndex].kind == RmodTypeKind::Constructed) &&
                         typeIndex < ids.size() && ids[typeIndex] != 0;
    if (nominal) {
      const auto key = std::make_pair(ids[typeIndex], nullable);
      if (const auto found = nominal_.find(key); found != nominal_.end())
        return found->second;
    } else if (const auto found = memo_.find(std::make_tuple(module, typeIndex, nullable));
               found != memo_.end()) {
      return found->second;
    }
    // Reserve the witness first: a record may reach itself through its fields.
    const auto index = static_cast<uint32_t>(out_.types.size());
    out_.types.emplace_back();
    if (nominal)
      nominal_[std::make_pair(ids[typeIndex], nullable)] = index;
    else
      memo_[std::make_tuple(module, typeIndex, nullable)] = index;
    auto info = build(module, typeIndex);
    info.nullable = nullable;
    if (!nullable && info.runtimeTypeId != 0 &&
        (info.kind == NativeTypeKind::Record || info.kind == NativeTypeKind::Class ||
         info.kind == NativeTypeKind::Native || info.kind == NativeTypeKind::Map))
      out_.exactTypes.emplace(info.runtimeTypeId, index);
    out_.types[index] = std::move(info);
    return index;
  }

  uint32_t fromReference(std::size_t module, const RmodTypeReference& reference) {
    const bool nullable = reference.nullability == RmodNullability::Nullable;
    switch (reference.kind) {
      case RmodTypeReferenceKind::Closed:
        return fromUse(module, reference.closedType.typeIndex,
                       reference.closedType.nullability == RmodNullability::Nullable);
      case RmodTypeReferenceKind::Array: {
        NativeTypeInfo info;
        info.kind = NativeTypeKind::Array;
        info.nullable = nullable;
        if (!reference.components.empty())
          info.items.push_back(fromReference(module, reference.components[0]));
        return add(std::move(info));
      }
      case RmodTypeReferenceKind::Constructed: {
        NativeTypeInfo info;
        info.kind = NativeTypeKind::Class;
        info.nullable = nullable;
        const auto* image = program_.modules[module].image;
        if (image && reference.definitionTypeIndex < image->rmodTypes.size())
          info.name = nominalName(*image, image->rmodTypes[reference.definitionTypeIndex]);
        for (const auto& argument : reference.components)
          info.items.push_back(fromReference(module, argument));
        return add(std::move(info));
      }
      default: {
        NativeTypeInfo info;
        info.kind = NativeTypeKind::Other;
        info.nullable = nullable;
        return add(std::move(info));
      }
    }
  }

  // A type known only by its runtime id: a class a template stamped at load
  // (a field of Std.SourceDictionary<T>, say), or anything one reaches.
  uint32_t fromRuntime(uint32_t rid, bool nullable) {
    const auto key = std::make_pair(rid, nullable);
    if (const auto found = nominal_.find(key); found != nominal_.end())
      return found->second;
    const auto index = static_cast<uint32_t>(out_.types.size());
    out_.types.emplace_back();
    nominal_[key] = index;
    NativeTypeInfo info;
    info.runtimeTypeId = rid;
    info.nullable = nullable;
    const auto& p = program_;
    const auto* descriptor = rid < p.runtimeTypes.size() ? &p.runtimeTypes[rid] : nullptr;
    if (rid == p.boolTypeId) info.kind = NativeTypeKind::Bool;
    else if (rid == p.i32TypeId) info.kind = NativeTypeKind::I32;
    else if (rid == p.u8TypeId) info.kind = NativeTypeKind::U8;
    else if (rid == p.i64TypeId) info.kind = NativeTypeKind::I64;
    else if (rid == p.f32TypeId) info.kind = NativeTypeKind::F32;
    else if (rid == p.f64TypeId) info.kind = NativeTypeKind::F64;
    else if (rid == p.stringTypeId) info.kind = NativeTypeKind::String;
    else if (rid == p.objectTypeId || rid == p.handleTypeId) info.kind = NativeTypeKind::Object;
    else if (descriptor && descriptor->nullableScalarTypeId != 0) {
      info = out_.types[fromRuntime(descriptor->nullableScalarTypeId, true)];
    } else if (descriptor && descriptor->kind == RuntimeTypeKind::Array) {
      info.kind = NativeTypeKind::Array;
      info.items.push_back(fromRuntime(descriptor->elementTypeId, false));
    } else if (const auto record = records_.find(rid); record != records_.end()) {
      info.kind = NativeTypeKind::Record;
      info.name = nameOf(rid);
      recordFields(record->second.first, *record->second.second, info);
    } else if (rid < p.runtimeClasses.size() && p.runtimeClasses[rid].isValid) {
      templateClass(rid, info);
    } else if (rid < p.classFields.size() && p.classFields[rid].isValid) {
      info.kind = NativeTypeKind::Class;
      info.name = nameOf(rid);
      classFields(rid, info);
    } else if (descriptor && descriptor->kind == RuntimeTypeKind::Interface) {
      info.kind = NativeTypeKind::Native;
      info.name = nameOf(rid);
    } else {
      info.kind = NativeTypeKind::Other;
    }
    info.runtimeTypeId = rid;
    info.nullable = nullable;
    if (!nullable && (info.kind == NativeTypeKind::Record || info.kind == NativeTypeKind::Class ||
                      info.kind == NativeTypeKind::Map))
      out_.exactTypes.emplace(rid, index);
    out_.types[index] = std::move(info);
    return index;
  }

  // Every type a module witnesses, so each exact class and union arm the
  // program can hand a native has a witness, whether or not a signature
  // names it; then, for modules built without witnesses, every exported class
  // deriving from a class the table has.
  // spec: VM-NATIVE-002(4)
  void addWitnessedTypes() {
    // An object native can receive a checked source dictionary whose closed
    // template is absent from its static signature. Expose its stamped layout.
    const bool objectBoundary = std::any_of(out_.types.begin(), out_.types.end(),
        [](const auto& type) { return type.kind == NativeTypeKind::Object; });
    if (objectBoundary) {
      for (uint32_t rid = 1; rid < program_.runtimeClasses.size(); ++rid)
        if (program_.runtimeClasses[rid].isValid)
          fromRuntime(rid, false);
    }
    for (std::size_t module = 0; module < program_.modules.size(); ++module) {
      const auto* image = program_.modules[module].image;
      if (!image)
        continue;
      for (const auto& witness : image->rmodNativeTypes)
        fromUse(module, witness.typeIndex, false);
    }
    for (std::size_t module = 0; module < program_.modules.size(); ++module) {
      const auto* image = program_.modules[module].image;
      if (!image)
        continue;
      const auto& ids = program_.modules[module].rmodTypeRuntimeIds;
      for (const auto& exported : image->rmodExportedTypes) {
        if (exported.provider || exported.kind != RmodExportedTypeKind::Class || exported.nominalTypeIndex >= ids.size())
          continue;
        const auto rid = ids[exported.nominalTypeIndex];
        if (out_.exactTypes.count(rid))
          continue;
        auto base = rid < program_.classVtables.size() ? program_.classVtables[rid].baseTypeId : 0;
        for (int depth = 0; depth < 64 && base != 0; ++depth) {
          if (out_.exactTypes.count(base)) {
            fromUse(module, exported.nominalTypeIndex, false);
            break;
          }
          base = base < program_.classVtables.size() ? program_.classVtables[base].baseTypeId : 0;
        }
      }
    }
  }

private:
  uint32_t add(NativeTypeInfo info) {
    out_.types.push_back(std::move(info));
    return static_cast<uint32_t>(out_.types.size() - 1);
  }

  NativeTypeInfo build(std::size_t module, uint32_t typeIndex) {
    NativeTypeInfo info;
    const auto* image = program_.modules[module].image;
    if (!image || typeIndex >= image->rmodTypes.size()) {
      info.kind = NativeTypeKind::Other;
      return info;
    }
    const auto& ids = program_.modules[module].rmodTypeRuntimeIds;
    info.runtimeTypeId = typeIndex < ids.size() ? ids[typeIndex] : 0;
    const auto& type = image->rmodTypes[typeIndex];
    switch (type.kind) {
      case RmodTypeKind::BuiltIn:
        switch (type.builtInKind) {
          case RmodBuiltInType::Void: info.kind = NativeTypeKind::Void; break;
          case RmodBuiltInType::Boolean: info.kind = NativeTypeKind::Bool; break;
          case RmodBuiltInType::Int32: info.kind = NativeTypeKind::I32; break;
          case RmodBuiltInType::String: info.kind = NativeTypeKind::String; break;
          case RmodBuiltInType::UInt8: info.kind = NativeTypeKind::U8; break;
          case RmodBuiltInType::Float32: info.kind = NativeTypeKind::F32; break;
          case RmodBuiltInType::Int64: info.kind = NativeTypeKind::I64; break;
          case RmodBuiltInType::Float64: info.kind = NativeTypeKind::F64; break;
          case RmodBuiltInType::Object:
          case RmodBuiltInType::Handle: info.kind = NativeTypeKind::Object; break;
          default: info.kind = NativeTypeKind::Other; break;
        }
        return info;
      case RmodTypeKind::Nominal: {
        info.name = nominalName(*image, type);
        const auto rid = info.runtimeTypeId;
        const auto kind = rid < program_.runtimeTypes.size()
            ? program_.runtimeTypes[rid].kind : RuntimeTypeKind::Unknown;
        if (kind == RuntimeTypeKind::Interface ||
            (rid < program_.runtimeInterfaces.size() && program_.runtimeInterfaces[rid].isValid)) {
          info.kind = NativeTypeKind::Native;
          return info;
        }
        if (const auto record = records_.find(rid); record != records_.end()) {
          info.kind = NativeTypeKind::Record;
          recordFields(record->second.first, *record->second.second, info);
          return info;
        }
        if (kind == RuntimeTypeKind::Class ||
            (rid < program_.classLayouts.size() && program_.classLayouts[rid].isValid)) {
          info.kind = NativeTypeKind::Class;
          classFields(rid, info);
          return info;
        }
        // A nominal type with no layout, class or record facts: an interface
        // no class implements, which a sealed native interface always is.
        info.kind = NativeTypeKind::Native;
        return info;
      }
      case RmodTypeKind::Constructed: {
        // A class a template stamps (Std.SourceDictionary<T>, Std.Map<K, V>):
        // its fields come from the stamped class (D14).
        const auto rid = info.runtimeTypeId;
        if (rid < program_.runtimeClasses.size() && program_.runtimeClasses[rid].isValid) {
          templateClass(rid, info);
          return info;
        }
        info.kind = NativeTypeKind::Class;
        if (type.definitionTypeIndex < image->rmodTypes.size())
          info.name = nominalName(*image, image->rmodTypes[type.definitionTypeIndex]);
        return info;
      }
      case RmodTypeKind::Array:
        info.kind = NativeTypeKind::Array;
        info.items.push_back(fromUse(module, type.element.typeIndex,
                                     type.element.nullability == RmodNullability::Nullable));
        return info;
      case RmodTypeKind::Union:
        info.kind = NativeTypeKind::Union;
        for (const auto& member : type.members)
          info.items.push_back(fromUse(module, member.typeIndex,
                                       member.nullability == RmodNullability::Nullable));
        return info;
      case RmodTypeKind::StringChoice:
        info.kind = NativeTypeKind::Choice;
        for (const auto sid : type.choiceSids)
          info.texts.push_back(stringAt(*image, sid));
        return info;
      case RmodTypeKind::Tuple: {
        info.kind = NativeTypeKind::Tuple;
        std::vector<uint32_t> elements;
        for (const auto& element : type.elements)
          elements.push_back(fromUse(module, element.typeIndex,
                                     element.nullability == RmodNullability::Nullable));
        info.items = std::move(elements);
        // A tuple is a class-like heap object: its elements are its fields.
        const auto rid = info.runtimeTypeId;
        if (rid < program_.classFields.size() && program_.classFields[rid].isValid) {
          for (const auto& field : program_.classFields[rid].fields) {
            info.fieldSlots.push_back(field.slot);
            info.fieldWide.push_back(field.byteSize == 8 && !field.isReference ? 1 : 0);
          }
        }
        return info;
      }
      default:
        info.kind = NativeTypeKind::Other;
        return info;
    }
  }

  // A field whose name begins '<>' is the compiler's own, such as the record of which optional
  // members an object has. Its place is kept in the layout and the host is not told of it.
  // spec: VM-NATIVE-002(2)
  static void withoutCompilerFields(NativeTypeInfo& info) {
    if (info.texts.size() != info.items.size())
      return;
    std::size_t kept = 0;
    for (std::size_t i = 0; i < info.texts.size(); ++i) {
      if (info.texts[i].rfind("<>", 0) == 0)
        continue;
      info.texts[kept] = info.texts[i];
      info.items[kept] = info.items[i];
      info.fieldSlots[kept] = info.fieldSlots[i];
      info.fieldWide[kept] = info.fieldWide[i];
      ++kept;
    }
    info.texts.resize(kept);
    info.items.resize(kept);
    info.fieldSlots.resize(kept);
    info.fieldWide.resize(kept);
  }

  // A stamped class's fields, by the names and slots the stamp recorded; a
  // class of the Map role is its own kind, whose items are K and V.
  void templateClass(uint32_t rid, NativeTypeInfo& info) {
    const auto& klass = program_.runtimeClasses[rid];
    const auto header = rid < program_.classLayouts.size() ? program_.classLayouts[rid].headerSlots : 0u;
    const auto total = rid < program_.classLayouts.size() ? program_.classLayouts[rid].totalSlots() : 0u;
    info.name = rid < program_.runtimeTypes.size() ? program_.runtimeTypes[rid].displayName : std::string{};
    std::vector<const RuntimeClassTemplateField*> fields;
    for (const auto& field : klass.fields)
      fields.push_back(&field);
    std::sort(fields.begin(), fields.end(),
              [](const auto* a, const auto* b) { return a->slot < b->slot; });
    const auto definition = rid < program_.runtimeTypes.size() ? program_.runtimeTypes[rid].classTemplateTypeId : 0u;
    if (definition != 0 && program_.runtimeTypes[definition].role == RmodIntrinsicTypeRole::Map) {
      info.kind = NativeTypeKind::Map;
      uint32_t key = 0;
      uint32_t value = 0;
      for (const auto* field : fields) {
        const auto* array = field->typeId < program_.runtimeTypes.size() ? &program_.runtimeTypes[field->typeId] : nullptr;
        if (!array || array->kind != RuntimeTypeKind::Array)
          continue;
        if (field->name == "keyAt")
          key = fromRuntime(array->elementTypeId, false);
        else if (field->name == "valueAt")
          value = fromRuntime(array->elementTypeId, false);
        else if (field->name == "entries" && array->elementTypeId < program_.runtimeClasses.size())
          for (const auto& member : program_.runtimeClasses[array->elementTypeId].fields) {
            const bool nullableScalar = member.typeId < program_.runtimeTypes.size() &&
                                        program_.runtimeTypes[member.typeId].nullableScalarTypeId != 0;
            if (member.name == "key")
              key = fromRuntime(member.typeId, nullableScalar);
            else if (member.name == "value")
              value = fromRuntime(member.typeId, nullableScalar);
          }
      }
      info.items = {key, value};
      return;
    }
    info.kind = NativeTypeKind::Class;
    std::vector<uint32_t> types;
    for (std::size_t i = 0; i < fields.size(); ++i) {
      const auto* field = fields[i];
      const auto next = i + 1 < fields.size() ? fields[i + 1]->slot + header : total;
      const auto width = next - (field->slot + header);
      const bool nullableScalar = field->typeId < program_.runtimeTypes.size() &&
                                  program_.runtimeTypes[field->typeId].nullableScalarTypeId != 0;
      types.push_back(fromRuntime(field->typeId, nullableScalar));
      info.texts.push_back(field->name);
      info.fieldSlots.push_back(header + field->slot);
      info.fieldWide.push_back(width >= 2 ? 1 : 0);
    }
    info.items = std::move(types);
  }

  // A record's fields from the layout it was laid out by, each named and typed
  // by its module's witness when it has one (the declared type: a union keeps
  // its members, a string choice its choices), else by its export, else by the
  // layout's erased type with no name.
  // spec: VM-NATIVE-002(2)
  void recordFields(std::size_t owner, const RmodModuleTypeLayout& layout, NativeTypeInfo& info) {
    const auto& image = *program_.modules[owner].image;
    const auto* witness = witnessOf(image, layout.typeIndex);
    if (witness && witness->fields.size() != layout.fields.size())
      witness = nullptr;
    const auto* exported = witness ? nullptr : exportOf(image, layout.typeIndex);
    if (exported && exported->fields.size() != layout.fields.size())
      exported = nullptr;
    // Children first: fromUse may grow the table.
    std::vector<uint32_t> fields;
    std::vector<std::string> names;
    for (std::size_t field = 0; field < layout.fields.size(); ++field) {
      const auto& slot = layout.fields[field];
      if (witness) {
        fields.push_back(fromReference(owner, witness->fields[field].type));
        names.push_back(witness->fields[field].name);
      } else if (exported) {
        fields.push_back(fromReference(owner, exported->fields[field].type));
        names.push_back(stringAt(image, exported->fields[field].nameSid));
      } else {
        bool scalar = false;
        if (slot.typeIndex < image.rmodTypes.size()) {
          const auto& fieldType = image.rmodTypes[slot.typeIndex];
          scalar = fieldType.kind == RmodTypeKind::BuiltIn &&
                   fieldType.builtInKind != RmodBuiltInType::String &&
                   fieldType.builtInKind != RmodBuiltInType::Object &&
                   fieldType.builtInKind != RmodBuiltInType::Handle;
        }
        fields.push_back(slot.typeIndex == kRmodNoFieldType
            ? 0u : fromUse(owner, slot.typeIndex, scalar && slot.isReference));
        names.emplace_back();
      }
      info.fieldSlots.push_back(slot.offset / static_cast<uint32_t>(sizeof(int32_t)));
      info.fieldWide.push_back(slot.size == 8 && !slot.isReference ? 1 : 0);
    }
    info.items = std::move(fields);
    info.texts = std::move(names);
    withoutCompilerFields(info);
  }

  // A class's fields, its bases' first: from the witness of the module that
  // lays it out, else from the exports of the class and every base.
  // spec: VM-NATIVE-002(2)
  void classFields(uint32_t rid, NativeTypeInfo& info) {
    if (rid >= program_.classFields.size() || !program_.classFields[rid].isValid)
      return;
    const auto& slots = program_.classFields[rid].fields;
    // The module that lays the class out, and its witness.
    for (std::size_t module = 0; module < program_.modules.size(); ++module) {
      const auto* image = program_.modules[module].image;
      if (!image)
        continue;
      const auto& ids = program_.modules[module].rmodTypeRuntimeIds;
      for (const auto& witness : image->rmodNativeTypes) {
        if (witness.typeIndex >= ids.size() || ids[witness.typeIndex] != rid)
          continue;
        if (witness.fields.size() != slots.size())
          return;
        std::vector<uint32_t> types;
        for (const auto& field : witness.fields)
          types.push_back(fromReference(module, field.type));
        for (std::size_t i = 0; i < slots.size(); ++i) {
          info.texts.push_back(witness.fields[i].name);
          info.fieldSlots.push_back(slots[i].slot);
          info.fieldWide.push_back(slots[i].byteSize == 8 && !slots[i].isReference ? 1 : 0);
        }
        info.items = std::move(types);
        withoutCompilerFields(info);
        return;
      }
    }
    // No witness: the class and its bases, each by the export that declares it.
    std::vector<std::pair<std::size_t, const RmodExportedType*>> chain;
    auto current = rid;
    for (int depth = 0; depth < 64 && current != 0; ++depth) {
      std::pair<std::size_t, const RmodExportedType*> found{0, nullptr};
      for (std::size_t module = 0; module < program_.modules.size() && !found.second; ++module) {
        const auto* image = program_.modules[module].image;
        if (!image)
          continue;
        const auto& ids = program_.modules[module].rmodTypeRuntimeIds;
        for (const auto& exported : image->rmodExportedTypes) {
          if (!exported.provider && exported.kind == RmodExportedTypeKind::Class && exported.nominalTypeIndex < ids.size() &&
              ids[exported.nominalTypeIndex] == current) {
            found = {module, &exported};
            break;
          }
        }
      }
      if (!found.second)
        return;
      chain.insert(chain.begin(), found);
      current = current < program_.classVtables.size() ? program_.classVtables[current].baseTypeId : 0;
    }
    std::vector<std::pair<std::size_t, const RmodExportedField*>> fields;
    for (const auto& [module, type] : chain)
      for (const auto& field : type->fields)
        fields.emplace_back(module, &field);
    if (fields.size() != slots.size())
      return;
    std::vector<uint32_t> types;
    for (const auto& [module, field] : fields)
      types.push_back(fromReference(module, field->type));
    for (std::size_t i = 0; i < fields.size(); ++i) {
      info.texts.push_back(stringAt(*program_.modules[fields[i].first].image, fields[i].second->nameSid));
      info.fieldSlots.push_back(slots[i].slot);
      info.fieldWide.push_back(slots[i].byteSize == 8 && !slots[i].isReference ? 1 : 0);
    }
    info.items = std::move(types);
  }

  const LoadedProgram& program_;
  NativeProgram& out_;
  std::map<std::tuple<std::size_t, uint32_t, bool>, uint32_t> memo_;
  std::map<std::pair<uint32_t, bool>, uint32_t> nominal_;
  std::map<uint32_t, std::pair<std::size_t, const RmodModuleTypeLayout*>> records_;
  std::map<uint32_t, std::string> names_;  // nominal types' names, by runtime type

  std::string nameOf(uint32_t rid) const {
    if (const auto found = names_.find(rid); found != names_.end())
      return found->second;
    return rid < program_.runtimeTypes.size() ? program_.runtimeTypes[rid].displayName : std::string{};
  }
};

std::string joined(const std::vector<std::string>& items) {
  std::string text;
  for (std::size_t i = 0; i < items.size(); ++i) {
    if (i)
      text += ", ";
    text += items[i];
  }
  return text;
}

}  // namespace

// spec: VM-NATIVE-005(3)
bool nativeInterfaceIs(const LoadedProgram& program, uint32_t source, uint32_t target) {
  if (source == target)
    return true;
  if (!program.natives)
    return false;
  std::vector<uint32_t> pending{source};
  std::set<uint32_t> seen;
  metering::ScanTally scan;
  while (!pending.empty()) {
    scan.examine();
    const auto current = pending.back();
    pending.pop_back();
    if (!seen.insert(current).second)
      continue;
    const auto found = program.natives->interfaceBases.find(current);
    if (found == program.natives->interfaceBases.end())
      continue;
    for (const auto base : found->second) {
      scan.examine();
      if (base == target)
        return true;
      pending.push_back(base);
    }
  }
  return false;
}

bool programUsesNatives(const LoadedProgram& program) {
  for (const auto& module : program.modules) {
    if (!module.image)
      continue;
    for (const auto& import : module.image->rmodImports) {
      if (import.kind == RmodImportKind::Native)
        return true;
    }
  }
  return false;
}

void noteHostResult(const LoadedProgram& program, const FuncRef& entry,
                    IMemoryManager& memory, VmExecResult& result, const NativeInstances* instances) {
  if (result.trapped || result.cancelled || isAbsentHandle(cellI32(result.returnCell)))
    return;
  if (entry.moduleIndex >= program.modules.size() || !program.modules[entry.moduleIndex].image)
    return;
  const auto& image = *program.modules[entry.moduleIndex].image;
  // Only an entry declared to return a reference can hand back a host object.
  if (entry.funcIndex >= image.rmodFunctions.size())
    return;
  const auto returnIndex = image.rmodFunctions[entry.funcIndex].signature.returnType.typeIndex;
  // VM-NATIVE-006(1): use the linked return storage, including built-in object.
  const auto& typeIds = program.modules[entry.moduleIndex].rmodTypeRuntimeIds;
  if (returnIndex >= typeIds.size() || typeIds[returnIndex] >= program.typeIsRef.size() ||
      !program.typeIsRef[typeIds[returnIndex]])
    return;
  HandleError err{};
  uint32_t index = 0;
  IMemoryManager::ObjectView view{};
  if (!parseObjectHandle(cellI32(result.returnCell), index, err) || !memory.tryGetObject(index, view) ||
      view.typeId != kHostObjectTypeId || !view.fields || view.fields->size() < HostObjectLayout::Slots)
    return;
  const auto low = static_cast<uint32_t>((*view.fields)[HostObjectLayout::IdLowSlot]);
  const auto high = static_cast<uint32_t>((*view.fields)[HostObjectLayout::IdHighSlot]);
  result.hasHostResult = true;
  result.hostResultInterface = static_cast<uint32_t>((*view.fields)[HostObjectLayout::InterfaceSlot]);
  result.hostResultLibrary = static_cast<uint32_t>((*view.fields)[HostObjectLayout::LibrarySlot]);
  result.hostResultId = (static_cast<uint64_t>(high) << 32) | low;
  memory.retainHostObject(result.hostResultLibrary, result.hostResultId);
  if (instances)
    result.hostResultInstance = instances->get(result.hostResultLibrary);
}

namespace {

// spec: VM-NATIVE-001(2)
void findMissingNativeGrants(const LoadedProgram& loaded, const NativeProgram& program,
                             const NativeDirectory& directory, std::vector<std::string>& problems,
                             LoadDetails* details) {
  for (const auto& [right, required] : program.requiredGrants) {
    const auto grant = directory.grants.find(right.first);
    if (grant != directory.grants.end() && (grant->second & required.mask) == required.mask)
      continue;
    const auto users = joined(std::vector<std::string>(required.users.begin(), required.users.end()));
    if (details && problems.empty()) {
      const auto& image = *loaded.modules[required.firstModule].image;
      details->module = image.stringPool[image.moduleNameSid];
      details->origin = image.origin;
      setLoadDetails(details, "grant-missing",
          {{"library", right.first}, {"right", right.second}, {"users", users},
           {"expected", right.first + ":" + right.second}, {"actual", "missing"}});
    }
    problems.push_back("grant " + right.first + ":" + right.second + " is not given; needed by " + users);
  }
}

bool reportNativeProblems(const std::vector<std::string>& problems, std::string* outError) {
  if (problems.empty())
    return true;
  if (outError) {
    std::ostringstream text;
    text << "vm.load: the module needs natives the host does not provide (" << problems.size()
         << "):";
    for (const auto& problem : problems)
      text << "\n  - " << problem;
    *outError = text.str();
  }
  return false;
}

} // namespace

bool checkNativeGrants(const LoadedProgram& program, const NativeDirectory& directory,
                       std::string* outError, LoadDetails* details) {
  if (!program.natives)
    return true;
  std::vector<std::string> problems;
  findMissingNativeGrants(program, *program.natives, directory, problems, details);
  return reportNativeProblems(problems, outError);
}

// spec: CONTRACT-NATIVES-002(1), CONTRACT-NATIVES-002(3)
bool bindNatives(LoadedProgram& program,
                 std::shared_ptr<const NativeRegistrations> registrations,
                 NativeDirectory& defaults, const NativeDirectory* grants,
                 std::string* outError, LoadDetails* details) {
  defaults.lifecycles.clear();
  for (const auto& library : registrations->libraries) {
    defaults.lifecycles.push_back({library.name, library.finalize, library.userdata,
                                  library.isolateOpen, library.isolateClose, library.isolateFinalize});
  }
  if (!programUsesNatives(program)) {
    program.natives.reset();
    return true;
  }
  auto natives = std::make_shared<NativeProgram>();
  natives->registrations = registrations;
  std::vector<NativeImplementation> implementations;
  natives->byImport.resize(program.modules.size());
  TypeBuilder types(program, *natives);
  std::vector<std::string> problems;
  // One binding per distinct native, however many modules name it.
  using NativeKey = std::tuple<std::string, std::string, std::string, uint32_t>;
  std::map<NativeKey, std::size_t> distinct;
  // Keep declarations even when host validation refuses the first one.
  std::map<NativeKey, NativeBinding> signatures;

  for (std::size_t module = 0; module < program.modules.size(); ++module) {
    const auto* image = program.modules[module].image;
    if (!image)
      continue;
    auto& byImport = natives->byImport[module];
    byImport.resize(image->rmodImports.size());
    for (std::size_t index = 0; index < image->rmodImports.size(); ++index) {
      const auto& import = image->rmodImports[index];
      if (import.kind != RmodImportKind::Native)
        continue;
      const auto& wanted = import.native;
      const auto label = wanted.isCreate ? "create<" + wanted.interfaceName + ">" : wanted.symbol;
      const auto where = wanted.library + " " + label;
      const auto problem = [&](std::string_view code, std::string expected, std::string actual, std::string text) {
        if (details && problems.empty()) {
          details->module = image->stringPool[image->moduleNameSid];
          details->origin = image->origin;
          setLoadDetails(details, code, {{"library", wanted.library}, {"interface", wanted.interfaceName},
              {"symbol", label}, {"expected", std::move(expected)}, {"actual", std::move(actual)}});
        }
        problems.push_back(where + ": " + text);
      };
      std::size_t libraryIndex = 0;
      const auto* library = registrations->find(wanted.library, &libraryIndex);
      if (!library) {
        problem("native-binding-missing", wanted.library, "missing", "library " + wanted.library + " is not registered");
        continue;
      }
      if (library->version != wanted.version) {
        const auto expected = std::to_string(wanted.version);
        const auto actual = std::to_string(library->version);
        problem("native-binding-mismatch", expected, actual,
            "the module wants version " + expected + ", the host registered version " + actual);
        continue;
      }
      uint32_t declared = 0;
      bool rightsOk = true;
      for (const auto& right : wanted.rights) {
        const auto bit = std::find(library->rights.begin(), library->rights.end(), right);
        if (bit == library->rights.end()) {
          const auto rights = joined(library->rights);
          problem("native-binding-mismatch", right, rights,
              "right " + right + " is not in " + wanted.library + "'s rights (" + rights + ")");
          rightsOk = false;
          continue;
        }
        declared |= 1u << static_cast<uint32_t>(bit - library->rights.begin());
      }
      const auto iface = std::find_if(library->interfaces.begin(), library->interfaces.end(),
          [&](const NativeInterfaceDef& def) { return def.name == wanted.interfaceName; });
      if (iface == library->interfaces.end()) {
        problem("native-binding-missing", wanted.interfaceName, "missing",
            "interface " + wanted.interfaceName + " is not registered");
        continue;
      }
      NativeImplementation implementation{nullptr, nullptr, libraryIndex};
      NativeBinding binding;
      binding.library = library;
      binding.libraryIndex = static_cast<uint32_t>(libraryIndex);
      binding.flags = wanted.isCreate ? kNativeCreate : wanted.isStatic ? kNativeStatic : 0u;
      binding.interfaceName = wanted.interfaceName;
      binding.symbol = wanted.symbol;
      binding.label = label;
      uint32_t hostRights = iface->requiredRights;
      const NativeMethodDef* method = nullptr;
      if (wanted.isCreate) {
        if (!iface->create) {
          problem("native-binding-missing", label, "missing", "the host offers no factory for " + wanted.interfaceName);
          continue;
        }
        implementation.fn = iface->create;
        implementation.userdata = iface->createUserdata;
      } else {
        const auto found = std::find_if(iface->methods.begin(), iface->methods.end(),
            [&](const NativeMethodDef& def) { return def.symbol == wanted.symbol; });
        if (found == iface->methods.end()) {
          problem("native-binding-missing", wanted.symbol, "missing", "method " + wanted.symbol + " is not registered");
          continue;
        }
        method = &*found;
        implementation.fn = method->fn;
        implementation.userdata = method->userdata;
        hostRights |= method->requiredRights;
        if (!wanted.isStatic)
          binding.parameterTypes.push_back(types.fromReference(module, wanted.interfaceType));
      }
      for (const auto& parameter : import.signature.parameters)
        binding.parameterTypes.push_back(types.fromReference(module, parameter.type));
      binding.resultType = types.fromReference(module, import.signature.returnType);
      binding.arity = static_cast<uint16_t>(binding.parameterTypes.size());

      // Diagnose conflicting declarations before host slot validation can mask them.
      const auto key = std::make_tuple(wanted.library, wanted.interfaceName, wanted.symbol, binding.flags);
      const auto [signature, firstDeclaration] = signatures.try_emplace(key, binding);
      if (!firstDeclaration) {
        const auto& first = signature->second;
        std::set<std::pair<uint32_t, uint32_t>> seen;
        bool same = first.arity == binding.arity &&
                    sameNativeType(*natives, first.resultType, binding.resultType, seen);
        for (std::size_t i = 0; same && i < binding.parameterTypes.size(); ++i)
          same = sameNativeType(*natives, first.parameterTypes[i], binding.parameterTypes[i], seen);
        if (!same) {
          const auto expected = nativeSignatureText(*natives, first);
          const auto actual = nativeSignatureText(*natives, binding);
          problem("native-binding-mismatch", expected, actual,
              "NativeSignatureMismatch: " + expected + " versus " + actual);
          continue;
        }
      }

      if (method && !method->slots.empty()) {
        const auto& result = natives->types[binding.resultType];
        std::string slots(1, slotOf(result));
        // spec: CONTRACT-NATIVES-008(1), VM-NATIVE-001(1)
        if (method->slots.front() == 'S') {
          const auto* element = result.items.size() == 1 ? natives->type(result.items.front()) : nullptr;
          if (result.kind != NativeTypeKind::Array || result.nullable ||
              !element || element->kind != NativeTypeKind::String || element->nullable) {
            const auto actual = nativeTypeText(*natives, binding.resultType);
            problem("native-binding-mismatch", "array<string>", actual,
                "NativeSignatureMismatch: host requires array<string>, module returns " + actual);
            continue;
          }
          binding.returnsStringArray = true;
          slots.front() = 'S';
        }
        slots += ':';
        for (const auto parameter : binding.parameterTypes)
          slots += slotOf(natives->types[parameter]);
        if (slots != method->slots) {
          problem("native-binding-mismatch", slots, method->slots,
              "slot kinds differ (module " + slots + ", host " + method->slots + ")");
          continue;
        }
      }

      for (std::size_t bit = 0; bit < library->rights.size(); ++bit) {
        if ((hostRights & (1u << bit)) && !(declared & (1u << bit))) {
          problem("native-binding-mismatch", library->rights[bit], "missing",
              "the host requires right " + library->rights[bit] + ", which the declaration does not name");
          rightsOk = false;
        }
      }
      if (!rightsOk)
        continue;
      for (std::size_t bit = 0; bit < library->rights.size(); ++bit) {
        const auto mask = 1u << bit;
        if (declared & mask) {
          auto& required = natives->requiredGrants[{wanted.library, library->rights[bit]}];
          if (required.users.empty())
            required.firstModule = module;
          required.mask |= mask;
          required.users.insert(label);
        }
      }
      // Share only structurally identical native signatures.
      if (const auto existing = distinct.find(key); existing != distinct.end()) {
        byImport[index] = {static_cast<int32_t>(existing->second), declared};
        continue;
      }
      binding.index = natives->bindings.size();
      distinct.emplace(key, binding.index);
      byImport[index] = {static_cast<int32_t>(binding.index), declared};
      natives->bindings.push_back(std::move(binding));
      implementations.push_back(implementation);
    }
  }
  types.addWitnessedTypes();
  for (std::size_t module = 0; module < program.modules.size(); ++module) {
    const auto* image = program.modules[module].image;
    if (!image)
      continue;
    const auto& ids = program.modules[module].rmodTypeRuntimeIds;
    for (const auto& [type, bases] : image->rmodNativeInterfaceBases) {
      if (type >= ids.size())
        continue;
      auto& known = natives->interfaceBases[ids[type]];
      for (const auto base : bases)
        if (base < ids.size() && std::find(known.begin(), known.end(), ids[base]) == known.end())
          known.push_back(ids[base]);
    }
  }
  if (grants)
    findMissingNativeGrants(program, *natives, *grants, problems, details);
  if (!reportNativeProblems(problems, outError))
    return false;
  defaults.implementations = std::move(implementations);
  program.natives = std::move(natives);
  return true;
}

namespace native_values {

namespace {

bool object(const NativeCallState& call, VmCell value, IMemoryManager::ObjectView& out) {
  HandleError err{};
  uint32_t index = 0;
  return parseObjectHandle(cellI32(value), index, err) && call.memory.tryGetObject(index, out) &&
         out.fields;
}

bool objectMut(NativeCallState& call, VmCell value, IMemoryManager::ObjectViewMut& out) {
  HandleError err{};
  uint32_t index = 0;
  return parseObjectHandle(cellI32(value), index, err) && call.memory.tryGetObjectMut(index, out) &&
         out.fields;
}

VmCell wide(const std::vector<int32_t>& fields, std::size_t slot) {
  const auto low = static_cast<uint32_t>(fields[slot]);
  const auto high = static_cast<uint32_t>(fields[slot + 1]);
  return static_cast<VmCell>((static_cast<uint64_t>(high) << 32) | low);
}

VmCell narrow(int32_t value) { return static_cast<VmCell>(static_cast<uint32_t>(value)); }

uint32_t scalarTypeId(const LoadedProgram& program, NativeTypeKind kind) {
  switch (kind) {
    case NativeTypeKind::Bool: return program.boolTypeId;
    case NativeTypeKind::I32: return program.i32TypeId;
    case NativeTypeKind::U8: return program.u8TypeId;
    case NativeTypeKind::I64: return program.i64TypeId;
    case NativeTypeKind::F32: return program.f32TypeId;
    case NativeTypeKind::F64: return program.f64TypeId;
    default: return 0;
  }
}

bool derivesFrom(const LoadedProgram& program, uint32_t actual, uint32_t wanted) {
  for (int depth = 0; actual != 0 && depth < 64; ++depth) {
    if (actual == wanted)
      return true;
    if (actual >= program.classVtables.size())
      return false;
    actual = program.classVtables[actual].baseTypeId;
  }
  return false;
}

bool isScalarStorage(const LoadedProgram& program, uint32_t type) {
  return runtimeTypeKind(program, type) == RuntimeTypeKind::Value &&
      !(type < program.valueLayouts.size() && program.valueLayouts[type].isValid);
}

}  // namespace

bool isNull(VmCell value) { return cellI32(value) == 0; }

bool unbox(const NativeCallState& call, VmCell value, VmCell& out) {
  IMemoryManager::ObjectView view{};
  if (!object(call, value, view) || view.typeId != kBoxTypeId)
    return false;
  const auto& layout = call.program.boxLayout;
  if (view.fields->size() < layout.totalSlots())
    return false;
  const auto low = static_cast<uint32_t>((*view.fields)[layout.payloadSlot(BoxLayout::PayloadSlot)]);
  const auto high =
      static_cast<uint32_t>((*view.fields)[layout.payloadSlot(BoxLayout::PayloadHighSlot)]);
  out = static_cast<VmCell>((static_cast<uint64_t>(high) << 32) | low);
  return true;
}

bool string(const NativeCallState& call, VmCell value, std::string_view& out) {
  HandleError err{};
  uint32_t index = 0;
  return parseStringHandle(cellI32(value), index, err) && call.memory.tryGetString(index, out);
}

bool arrayLength(const NativeCallState& call, VmCell value, std::size_t& out) {
  HandleError err{};
  uint32_t index = 0;
  IMemoryManager::ArrayView view{};
  if (!parseArrayHandle(cellI32(value), index, err) || !call.memory.tryGetArray(index, view) ||
      !view.items)
    return false;
  out = view.items->size();
  return true;
}

// The element as the array holds it: null and undefined stay apart.
static bool storedElement(const NativeCallState& call, VmCell value, std::size_t at, VmCell& out,
                          bool* isReference = nullptr) {
  HandleError err{};
  uint32_t index = 0;
  IMemoryManager::ArrayView view{};
  if (!parseArrayHandle(cellI32(value), index, err) || !call.memory.tryGetArray(index, view) ||
      !view.items || at >= view.items->size())
    return false;
  out = view.items->width() == 8 ? static_cast<VmCell>(view.items->get64(at))
                                 : narrow(view.items->get(at));
  // Generic storage is handle-classified even for a closed scalar element.
  if (isReference)
    *isReference = view.elemIsRef && !isScalarStorage(call.program, view.elemTypeId);
  return true;
}

// A host has one absent value, so a reference leaves the VM as 0 for null too.
// Only a reference: 4 in a scalar or a capability is that value.
static VmCell referenceForHost(VmCell value) {
  return isAbsentHandle(cellI32(value)) ? 0 : value;
}

// spec: CONTRACT-NATIVES-004(3)
VmCell valueForHost(const NativeCallState& call, uint32_t type, VmCell value) {
  const auto* info = call.natives.type(type);
  if (!info || info->kind == NativeTypeKind::Void ||
      (!info->nullable && (isScalar(info->kind) || (info->kind == NativeTypeKind::Other &&
                                                    isScalarStorage(call.program, info->runtimeTypeId)))))
    return value;
  return referenceForHost(value);
}

bool arrayElement(const NativeCallState& call, VmCell value, std::size_t at, VmCell& out) {
  bool isReference = false;
  if (!storedElement(call, value, at, out, &isReference))
    return false;
  if (isReference)
    out = referenceForHost(out);
  return true;
}

bool field(const NativeCallState& call, VmCell value, uint32_t type, std::size_t index, VmCell& out) {
  const auto* info = call.natives.type(type);
  IMemoryManager::ObjectView view{};
  if (!info || (info->kind != NativeTypeKind::Record && info->kind != NativeTypeKind::Tuple &&
                info->kind != NativeTypeKind::Class) ||
      index >= info->fieldSlots.size() || !object(call, value, view))
    return false;
  // The value must be the witness's type, or for a class one derived from it.
  if (info->runtimeTypeId != 0 && view.typeId != info->runtimeTypeId &&
      !(info->kind == NativeTypeKind::Class && derivesFrom(call.program, view.typeId, info->runtimeTypeId)))
    return false;
  const auto slot = info->fieldSlots[index];
  const bool isWide = info->fieldWide[index] != 0;
  if (slot + (isWide ? 1u : 0u) >= view.fields->size())
    return false;
  out = isWide ? wide(*view.fields, slot) : narrow((*view.fields)[slot]);
  if (index < info->items.size())
    out = valueForHost(call, info->items[index], out);
  return true;
}

bool hostId(const NativeCallState& call, VmCell value, uint64_t& out) {
  IMemoryManager::ObjectView view{};
  if (!object(call, value, view) || view.typeId != kHostObjectTypeId ||
      view.fields->size() < HostObjectLayout::Slots)
    return false;
  out = static_cast<uint64_t>(wide(*view.fields, HostObjectLayout::IdLowSlot));
  return true;
}

uint32_t exactType(const NativeCallState& call, VmCell value) {
  IMemoryManager::ObjectView view{};
  if (isNull(value) || !object(call, value, view))
    return 0;
  if (view.typeId == kHostObjectTypeId)
    return view.fields->size() < HostObjectLayout::Slots
        ? 0u
        : call.natives.exactType(static_cast<uint32_t>((*view.fields)[HostObjectLayout::InterfaceSlot]));
  return call.natives.exactType(view.typeId);
}

std::optional<std::size_t> unionMember(const NativeCallState& call, VmCell value,
                                       uint32_t unionType) {
  const auto* type = call.natives.type(unionType);
  if (!type || type->kind != NativeTypeKind::Union || isNull(value))
    return std::nullopt;
  const auto handle = cellI32(value);
  const auto tag = static_cast<RefTag>(handle & kRefTagMask);
  const auto& members = type->items;
  auto memberKind = [&](std::size_t i) -> const NativeTypeInfo& {
    return call.natives.types[members[i]];
  };
  if (tag == RefTag::Str) {
    std::string_view text;
    const bool haveText = string(call, value, text);
    for (std::size_t i = 0; i < members.size(); ++i) {
      const auto& member = memberKind(i);
      if (member.kind == NativeTypeKind::String)
        return i;
      if (member.kind == NativeTypeKind::Choice && haveText &&
          std::find(member.texts.begin(), member.texts.end(), text) != member.texts.end())
        return i;
    }
    return std::nullopt;
  }
  if (tag == RefTag::Arr) {
    for (std::size_t i = 0; i < members.size(); ++i) {
      if (memberKind(i).kind == NativeTypeKind::Array)
        return i;
    }
    return std::nullopt;
  }
  IMemoryManager::ObjectView view{};
  if (!object(call, value, view))
    return std::nullopt;
  if (view.typeId == kBoxTypeId) {
    const auto& layout = call.program.boxLayout;
    const auto stored =
        static_cast<uint32_t>((*view.fields)[layout.payloadSlot(BoxLayout::TypeIdSlot)]);
    for (std::size_t i = 0; i < members.size(); ++i) {
      const auto& member = memberKind(i);
      if (isScalar(member.kind) && scalarTypeId(call.program, member.kind) == stored)
        return i;
    }
    return std::nullopt;
  }
  if (view.typeId == kHostObjectTypeId) {
    const auto iface = static_cast<uint32_t>((*view.fields)[HostObjectLayout::InterfaceSlot]);
    for (std::size_t i = 0; i < members.size(); ++i) {
      const auto& member = memberKind(i);
      if (member.kind == NativeTypeKind::Native && member.runtimeTypeId == iface)
        return i;
    }
    for (std::size_t i = 0; i < members.size(); ++i) {
      const auto& member = memberKind(i);
      if (member.kind == NativeTypeKind::Native && member.runtimeTypeId != 0 &&
          nativeInterfaceIs(call.program, iface, member.runtimeTypeId))
        return i;
    }
    return std::nullopt;
  }
  // A record or class by its exact type, then a class by a base.
  for (std::size_t i = 0; i < members.size(); ++i) {
    const auto& member = memberKind(i);
    if ((member.kind == NativeTypeKind::Record || member.kind == NativeTypeKind::Class) &&
        member.runtimeTypeId != 0 && member.runtimeTypeId == view.typeId)
      return i;
  }
  for (std::size_t i = 0; i < members.size(); ++i) {
    const auto& member = memberKind(i);
    if (member.kind == NativeTypeKind::Class && member.runtimeTypeId != 0 &&
        derivesFrom(call.program, view.typeId, member.runtimeTypeId))
      return i;
  }
  return std::nullopt;
}

// spec: CONTRACT-NATIVES-004(10)
bool referenceFits(const NativeCallState& call, uint32_t witness, VmCell value) {
  const auto* type = call.natives.type(witness);
  if (!type || isAbsentHandle(cellI32(value)) || (isScalar(type->kind) && !type->nullable))
    return true;
  if (type->kind == NativeTypeKind::Object || type->kind == NativeTypeKind::Other)
    return true;
  const auto tag = static_cast<RefTag>(cellI32(value) & kRefTagMask);
  IMemoryManager::ObjectView view{};
  const bool isObject = tag != RefTag::Str && tag != RefTag::Arr;
  if (isObject && !object(call, value, view))
    return false;
  const bool isHostObject = isObject && view.typeId == kHostObjectTypeId && view.fields->size() >= HostObjectLayout::Slots;
  switch (type->kind) {
    case NativeTypeKind::Native:
      return isHostObject && nativeInterfaceIs(
          call.program, static_cast<uint32_t>((*view.fields)[HostObjectLayout::InterfaceSlot]), type->runtimeTypeId);
    case NativeTypeKind::Union:
      return !isHostObject || unionMember(call, value, witness).has_value();
    case NativeTypeKind::String:
    case NativeTypeKind::Choice:
      return tag == RefTag::Str;
    case NativeTypeKind::Array:
      return tag == RefTag::Arr;
    default:
      return isObject && !isHostObject;
  }
}

namespace {

// The fields of a class of the Map role, found by name in the stamped class (D14). A map of
// columns holds its keys and its values in an array each; a map of entries, TypeScript's, holds
// them in entry objects and counts in f64 (roleShapeProblem, module_format.cpp).
struct MapFields {
  bool ofEntries = false;
  std::size_t keyAt = 0, valueAt = 0, hashAt = 0, liveAt = 0, used = 0, count = 0, slots = 0;
  uint32_t keyAtType = 0, valueAtType = 0, hashAtType = 0, liveAtType = 0, slotsType = 0;
  // Of a map of entries only: the entry objects, each entry's insertion number and the next one,
  // and the entry class with its two fields.
  std::size_t entries = 0, order = 0, next = 0, entryKey = 0, entryValue = 0;
  uint32_t entriesType = 0, orderType = 0, entryType = 0;
  bool isWideKey = false, isWideValue = false;
};

std::optional<MapFields> mapFields(const LoadedProgram& program, uint32_t rid) {
  if (rid >= program.runtimeClasses.size() || !program.runtimeClasses[rid].isValid ||
      rid >= program.classLayouts.size())
    return std::nullopt;
  const auto header = program.classLayouts[rid].headerSlots;
  MapFields out;
  int columns = 0;
  int ordered = 0;
  for (const auto& field : program.runtimeClasses[rid].fields) {
    const auto slot = static_cast<std::size_t>(header + field.slot);
    if (field.name == "keyAt") { out.keyAt = slot; out.keyAtType = field.typeId; ++columns; }
    else if (field.name == "valueAt") { out.valueAt = slot; out.valueAtType = field.typeId; ++columns; }
    else if (field.name == "hashAt") { out.hashAt = slot; out.hashAtType = field.typeId; ++columns; }
    else if (field.name == "liveAt") { out.liveAt = slot; out.liveAtType = field.typeId; ++columns; }
    else if (field.name == "count") { out.count = slot; ++columns; }
    else if (field.name == "entries") { out.entries = slot; out.entriesType = field.typeId; ++ordered; }
    else if (field.name == "hashes") { out.hashAt = slot; out.hashAtType = field.typeId; ++ordered; }
    else if (field.name == "order") { out.order = slot; out.orderType = field.typeId; ++ordered; }
    else if (field.name == "live") { out.liveAt = slot; out.liveAtType = field.typeId; ++ordered; }
    else if (field.name == "size") { out.count = slot; ++ordered; }
    else if (field.name == "next") { out.next = slot; ++ordered; }
    else if (field.name == "used") { out.used = slot; ++columns; ++ordered; }
    else if (field.name == "slots") { out.slots = slot; out.slotsType = field.typeId; ++columns; ++ordered; }
  }
  if (columns == 7)
    return out;
  if (ordered != 8 || out.entriesType >= program.runtimeTypes.size())
    return std::nullopt;
  out.ofEntries = true;
  out.entryType = program.runtimeTypes[out.entriesType].elementTypeId;
  if (out.entryType >= program.runtimeClasses.size() || !program.runtimeClasses[out.entryType].isValid ||
      out.entryType >= program.classLayouts.size())
    return std::nullopt;
  const auto& entry = program.classLayouts[out.entryType];
  const auto& members = program.runtimeClasses[out.entryType].fields;
  if (members.size() != 2)
    return std::nullopt;
  int found = 0;
  for (const auto& member : members) {
    // The other field, or the object's end, follows it.
    std::size_t end = entry.totalSlots();
    for (const auto& other : members)
      if (other.slot > member.slot)
        end = entry.headerSlots + other.slot;
    const auto slot = static_cast<std::size_t>(entry.headerSlots + member.slot);
    const bool isWide = end - slot >= 2;
    if (member.name == "key") { out.entryKey = slot; out.isWideKey = isWide; ++found; }
    else if (member.name == "value") { out.entryValue = slot; out.isWideValue = isWide; ++found; }
  }
  if (found != 2)
    return std::nullopt;
  return out;
}

VmCell fromNumber(double value) { return std::bit_cast<VmCell>(value); }

void setSlot(std::vector<int32_t>& fields, std::size_t slot, bool isWide, VmCell value) {
  fields[slot] = cellI32(value);
  if (isWide)
    fields[slot + 1] = static_cast<int32_t>(static_cast<uint64_t>(value) >> 32);
}

// A count of the map: an i32, or an f64 of a map of entries. A value no map holds gives nullopt.
std::optional<int32_t> mapCount(const MapFields& map, const std::vector<int32_t>& fields, std::size_t slot) {
  if (!map.ofEntries)
    return fields[slot] < 0 ? std::nullopt : std::optional(fields[slot]);
  const auto value = std::bit_cast<double>(wide(fields, slot));
  if (!(value >= 0 && value <= std::numeric_limits<int32_t>::max()))
    return std::nullopt;
  return static_cast<int32_t>(value);
}

void setMapCount(const MapFields& map, std::vector<int32_t>& fields, std::size_t slot, int32_t value) {
  setSlot(fields, slot, map.ofEntries, map.ofEntries ? fromNumber(value) : narrow(value));
}

std::optional<MapFields> mapOf(const NativeCallState& call, VmCell map, uint32_t mapType,
                               IMemoryManager::ObjectView& view) {
  const auto* info = call.natives.type(mapType);
  if (!info || info->kind != NativeTypeKind::Map || !object(call, map, view) ||
      view.typeId != info->runtimeTypeId)
    return std::nullopt;
  auto fields = mapFields(call.program, view.typeId);
  if (!fields || view.fields->size() < call.program.classLayouts[view.typeId].totalSlots())
    return std::nullopt;
  return fields;
}

// The key and the value of the map's entry `at`, live or not; false for one it does not have.
bool mapItem(const NativeCallState& call, const MapFields& map, const std::vector<int32_t>& fields,
             std::size_t at, VmCell& key, VmCell& value) {
  if (!map.ofEntries)
    return storedElement(call, narrow(fields[map.keyAt]), at, key) &&
           storedElement(call, narrow(fields[map.valueAt]), at, value);
  VmCell entry = 0;
  IMemoryManager::ObjectView view{};
  if (!storedElement(call, narrow(fields[map.entries]), at, entry) || !object(call, entry, view) ||
      view.typeId != map.entryType)
    return false;
  key = map.isWideKey ? wide(*view.fields, map.entryKey) : narrow((*view.fields)[map.entryKey]);
  value = map.isWideValue ? wide(*view.fields, map.entryValue) : narrow((*view.fields)[map.entryValue]);
  return true;
}

// A new array of the runtime array type `arrayRid`, `length` long.
VmCell newRuntimeArray(NativeCallState& call, uint32_t arrayRid, std::size_t length) {
  const auto& program = call.program;
  const auto element = arrayRid < program.runtimeTypes.size() ? program.runtimeTypes[arrayRid].elementTypeId : 0u;
  const bool isRef = element < program.typeIsRef.size() && program.typeIsRef[element] != 0;
  const auto width = arrayElementWidth(program, element, isRef);
  return narrow(call.memory.allocArray(element, isRef, ArrayStorage(width, length)));
}

// The arrays with one element for each entry the map has written.
struct MapColumn {
  std::size_t slot = 0;
  uint32_t type = 0;
};

std::array<MapColumn, 4> mapColumns(const MapFields& map) {
  if (map.ofEntries)
    return {{{map.entries, map.entriesType}, {map.order, map.orderType}, {map.hashAt, map.hashAtType}, {map.liveAt, map.liveAtType}}};
  return {{{map.keyAt, map.keyAtType}, {map.valueAt, map.valueAtType}, {map.hashAt, map.hashAtType}, {map.liveAt, map.liveAtType}}};
}

}  // namespace

bool mapLength(const NativeCallState& call, VmCell map, uint32_t mapType, std::size_t& out) {
  IMemoryManager::ObjectView view{};
  const auto fields = mapOf(call, map, mapType, view);
  if (!fields)
    return false;
  const auto count = mapCount(*fields, *view.fields, fields->count);
  if (!count)
    return false;
  out = static_cast<std::size_t>(*count);
  return true;
}

bool mapEntry(const NativeCallState& call, VmCell map, uint32_t mapType, std::size_t index,
              VmCell& key, VmCell& value) {
  IMemoryManager::ObjectView view{};
  const auto fields = mapOf(call, map, mapType, view);
  if (!fields)
    return false;
  const auto used = mapCount(*fields, *view.fields, fields->used);
  const auto live = narrow((*view.fields)[fields->liveAt]);
  std::size_t seen = 0;
  for (int32_t at = 0; used && at < *used; ++at) {
    VmCell alive = 0;
    if (!storedElement(call, live, static_cast<std::size_t>(at), alive))
      return false;
    if ((alive & 0xFF) == 0)
      continue;
    if (seen++ == index) {
      if (!mapItem(call, *fields, *view.fields, static_cast<std::size_t>(at), key, value))
        return false;
      const auto& items = call.natives.type(mapType)->items;
      key = valueForHost(call, items[0], key);
      value = valueForHost(call, items[1], value);
      return true;
    }
  }
  return false;
}

std::optional<VmCell> newMap(NativeCallState& call, uint32_t mapType) {
  const auto* info = call.natives.type(mapType);
  if (!info || info->kind != NativeTypeKind::Map)
    return std::nullopt;
  const auto fields = mapFields(call.program, info->runtimeTypeId);
  if (!fields)
    return std::nullopt;
  const auto rid = info->runtimeTypeId;
  const auto map = narrow(call.memory.allocObject(rid, call.program.classLayouts[rid].totalSlots()));
  // Allocate every array before writing any field: a view does not survive an allocation.
  const auto columns = mapColumns(*fields);
  std::array<VmCell, 4> made{};
  for (std::size_t i = 0; i < columns.size(); ++i)
    made[i] = newRuntimeArray(call, columns[i].type, 8);
  const auto slots = newRuntimeArray(call, fields->slotsType, 0);  // unindexed
  IMemoryManager::ObjectViewMut view{};
  if (!objectMut(call, map, view) || view.fields->size() < call.program.classLayouts[rid].totalSlots())
    return std::nullopt;
  for (std::size_t i = 0; i < columns.size(); ++i)
    (*view.fields)[columns[i].slot] = cellI32(made[i]);
  (*view.fields)[fields->slots] = cellI32(slots);
  setMapCount(*fields, *view.fields, fields->used, 0);
  setMapCount(*fields, *view.fields, fields->count, 0);
  if (fields->ofEntries)
    setMapCount(*fields, *view.fields, fields->next, 0);
  return map;
}

// spec: CONTRACT-NATIVES-004(6)
bool mapAdd(NativeCallState& call, VmCell map, uint32_t mapType, VmCell key, VmCell value) {
  IMemoryManager::ObjectView view{};
  const auto fields = mapOf(call, map, mapType, view);
  if (!fields)
    return false;
  const auto used = mapCount(*fields, *view.fields, fields->used);
  const auto count = mapCount(*fields, *view.fields, fields->count);
  const auto next = fields->ofEntries ? wide(*view.fields, fields->next) : 0;
  if (!used || !count)
    return false;
  const auto& items = call.natives.type(mapType)->items;
  if (!referenceFits(call, items[0], key) || (items.size() > 1 && !referenceFits(call, items[1], value)))
    return false;
  const auto* keyType = call.natives.type(items[0]);
  const bool isNumber = keyType && keyType->kind == NativeTypeKind::F64 && !keyType->nullable;
  // A TypeScript map holds a key of -0 as 0.
  if (fields->ofEntries && isNumber && std::bit_cast<double>(key) == 0)
    key = fromNumber(0);
  const auto columns = mapColumns(*fields);
  std::array<VmCell, 4> held{};
  for (std::size_t i = 0; i < columns.size(); ++i)
    held[i] = narrow((*view.fields)[columns[i].slot]);
  const auto live = narrow((*view.fields)[fields->liveAt]);
  // A string or number key already present is refused: the map would hold it twice.
  std::string_view text;
  const bool isText = keyType && (!isScalar(keyType->kind) || keyType->nullable) && string(call, key, text);
  if (isText || isNumber) {
    for (int32_t at = 0; at < *used; ++at) {
      metering::visitGraphNode();
      VmCell alive = 0;
      VmCell existing = 0;
      VmCell ignored = 0;
      if (!storedElement(call, live, static_cast<std::size_t>(at), alive) || (alive & 0xFF) == 0 ||
          !mapItem(call, *fields, *view.fields, static_cast<std::size_t>(at), existing, ignored))
        continue;
      if (isNumber) {
        const auto a = std::bit_cast<double>(existing);
        const auto b = std::bit_cast<double>(key);
        if (a == b || (a != a && b != b))
          return false;
        continue;
      }
      std::string_view other;
      if (string(call, existing, other) && other.size() == text.size() &&
          metering::compareBytes(other, text) == 0)
        return false;
    }
  }
  std::size_t capacity = 0;
  if (!arrayLength(call, held[0], capacity))
    return false;
  const auto at = static_cast<std::size_t>(*used);
  if (at == capacity) {
    const auto grown = capacity < 8 ? 8 : capacity * 2;
    for (std::size_t i = 0; i < columns.size(); ++i) {
      const auto to = newRuntimeArray(call, columns[i].type, grown);
      for (std::size_t from = 0; from < at; ++from) {
        metering::visitGraphNode();
        VmCell cell = 0;
        if (!storedElement(call, held[i], from, cell) || !arraySet(call, to, from, cell))
          return false;
      }
      held[i] = to;
    }
  }
  std::array<VmCell, 4> added{key, value, 0, 1};
  if (fields->ofEntries) {
    const auto entry = narrow(call.memory.allocObject(
        fields->entryType, call.program.classLayouts[fields->entryType].totalSlots()));
    IMemoryManager::ObjectViewMut item{};
    if (!objectMut(call, entry, item))
      return false;
    setSlot(*item.fields, fields->entryKey, fields->isWideKey, key);
    setSlot(*item.fields, fields->entryValue, fields->isWideValue, value);
    added = {entry, next, 0, 1};
  }
  for (std::size_t i = 0; i < columns.size(); ++i)
    if (!arraySet(call, held[i], at, added[i]))
      return false;
  // Unindexed until the map's own code indexes it on its next lookup.
  const auto slots = newRuntimeArray(call, fields->slotsType, 0);
  IMemoryManager::ObjectViewMut target{};
  if (!objectMut(call, map, target))
    return false;
  for (std::size_t i = 0; i < columns.size(); ++i)
    (*target.fields)[columns[i].slot] = cellI32(held[i]);
  (*target.fields)[fields->slots] = cellI32(slots);
  setMapCount(*fields, *target.fields, fields->used, *used + 1);
  setMapCount(*fields, *target.fields, fields->count, *count + 1);
  if (fields->ofEntries)
    setSlot(*target.fields, fields->next, true, fromNumber(std::bit_cast<double>(next) + 1));
  return true;
}

// spec: CONTRACT-NATIVES-004(4), HOST-STEP-002(2), VM-LAYOUT-003(1)
VmCell newString(NativeCallState& call, std::string_view text) {
  if (text.size() > static_cast<std::size_t>(std::numeric_limits<int32_t>::max()))
    throw TrapException(0, TrapCode::NativeFailed, "native string is too long");
  const auto budget = call.memory.allocationBudget();
  const auto heapBytes = text.size() + uint64_t{32};
  budget->checkSingle(heapBytes);
  budget->checkBatch(heapBytes, 1);
  // The copy pays for the validating pass and keeps its facts.
  const auto facts = utf8::classify(text);
  if (!utf8::isUtf8(facts.shape))
    throw TrapException(0, TrapCode::NativeFailed, "native string is not well-formed UTF-8");
  return narrow(call.memory.allocString(text, facts));
}

namespace {

bool referenceResult(const NativeCallState& call) {
  const auto* type = call.natives.type(call.binding.resultType);
  return type && type->kind != NativeTypeKind::Void &&
      (!isScalar(type->kind) || type->nullable);
}

void validateLiveString(NativeCallState& call, uint32_t index) {
  std::string_view text;
  utf8::TextFacts facts;
  if (call.memory.tryGetStringText(index, text, facts) && !utf8::isUtf8(facts.shape))
    throw TrapException(0, TrapCode::NativeFailed, "native string is not well-formed UTF-8");
}

// Some generic containers mark scalar storage as reference-shaped. A scalar's
// bits cannot make it a string. Aggregate values have real reference layouts.
}  // namespace

// spec: CONTRACT-NATIVES-004(4)
void validateStringResult(NativeCallState& call, VmCell value) {
  uint32_t index = 0;
  HandleError error{};
  if (referenceResult(call) && parseStringHandle(cellI32(value), index, error))
    validateLiveString(call, index);
}

// spec: CONTRACT-NATIVES-004(4), HOST-STEP-002(2)
void validateResultStringGraph(NativeCallState& call) {
  const auto root = cellI32(call.result);
  if (root <= 0 || !referenceResult(call))
    return;

  // The callback may still have changed a container after setting its result.
  // Follow live typed edges now, keeping the walk iterative and cycle-safe.
  std::unordered_set<int32_t> queued;
  std::vector<int32_t> pending;
  const auto follow = [&](int32_t ref) {
    uint32_t index = 0;
    HandleError error{};
    if (parseStringHandle(ref, index, error)) {
      validateLiveString(call, index);
    } else if (ref > 0 && ref != root &&
               (parseObjectHandle(ref, index, error) || parseArrayHandle(ref, index, error)) &&
               queued.insert(ref).second) {
      pending.push_back(ref);
    }
  };
  const auto scan = [&](int32_t ref) {
    HandleError error{};
    uint32_t index = 0;
    if (parseArrayHandle(ref, index, error)) {
      IMemoryManager::ArrayView array{};
      if (!call.memory.tryGetArray(index, array) || !array.items || !array.elemIsRef ||
          isScalarStorage(call.program, array.elemTypeId))
        return;
      const auto size = array.items->size();
      for (std::size_t i = 0; i < size; ++i) {
        metering::visitGraphNode();
        follow(array.items->get(i));
      }
      return;
    }

    IMemoryManager::ObjectView view{};
    if (!object(call, narrow(ref), view))
      return;
    const auto& program = call.program;
    const auto type = view.typeId;
    const auto& fields = *view.fields;
    const auto followSlot = [&](std::size_t slot) {
      if (slot < fields.size())
        follow(fields[slot]);
    };
    if (type == kIfaceBoxTypeId) {
      metering::visitGraphNode();
      followSlot(program.ifaceBoxLayout.payloadSlot(IfaceBoxLayout::TargetObjSlot));
    } else if (type == kResultTypeId) {
      const auto& layout = program.resultLayout;
      const auto flags = layout.payloadSlot(ResultLayout::FlagsSlot);
      const auto payloadType = layout.payloadSlot(ResultLayout::TypeIdSlot);
      if (layout.isValid && flags < fields.size() && payloadType < fields.size() &&
          (fields[flags] & ResultLayout::PayloadRefMask) != 0 &&
          !isScalarStorage(program, static_cast<uint32_t>(fields[payloadType]))) {
        metering::visitGraphNode();
        followSlot(layout.payloadSlot(ResultLayout::PayloadSlot));
      }
    } else if (type < program.valueLayouts.size() && program.valueLayouts[type].isValid) {
      const auto& offsets = program.valueLayouts[type].referenceOffsets;
      for (const auto offset : offsets) {
        metering::visitGraphNode();
        followSlot(offset / sizeof(int32_t));
      }
    } else if (type < program.classLayouts.size() && program.classLayouts[type].isValid) {
      const auto& layout = program.classLayouts[type];
      for (uint16_t i = 0; i < layout.fieldCount; ++i) {
        metering::visitGraphNode();
        const auto storage = fieldStorage(program, type, i);
        if (storage == SlotStorage::Reference ||
            (storage == SlotStorage::Unknown && i < layout.fieldIsRef.size() && layout.fieldIsRef[i]))
          followSlot(layout.payloadSlot(i));
      }
    }
  };

  scan(root);
  while (!pending.empty()) {
    const auto ref = pending.back();
    pending.pop_back();
    scan(ref);
  }
}

std::optional<VmCell> newArray(NativeCallState& call, uint32_t arrayType, std::size_t length) {
  const auto* type = call.natives.type(arrayType);
  if (!type || type->kind != NativeTypeKind::Array || type->items.empty())
    return std::nullopt;
  const auto& program = call.program;
  const auto& element = call.natives.types[type->items[0]];
  uint32_t elemTypeId = 0;
  bool elemIsRef = true;
  if (type->runtimeTypeId != 0 && type->runtimeTypeId < program.runtimeTypes.size() &&
      program.runtimeTypes[type->runtimeTypeId].elementTypeId != 0) {
    elemTypeId = program.runtimeTypes[type->runtimeTypeId].elementTypeId;
    elemIsRef = elemTypeId < program.typeIsRef.size() && program.typeIsRef[elemTypeId] != 0;
  } else if (isScalar(element.kind) && !element.nullable) {
    elemTypeId = scalarTypeId(program, element.kind);
    elemIsRef = false;
  } else {
    elemTypeId = element.runtimeTypeId != 0 ? element.runtimeTypeId : program.objectTypeId;
  }
  // A nullable scalar is held in its box, so the element is the box's carrier and not the scalar:
  // the program's own arrays of one are arrays of `handle?`.
  if (isScalar(element.kind) && element.nullable) {
    elemTypeId = program.handleTypeId != 0 ? program.handleTypeId : program.objectTypeId;
    elemIsRef = true;
  }
  const bool wideScalar = elemTypeId == program.i64TypeId || elemTypeId == program.f64TypeId;
  if (wideScalar && !element.nullable)
    elemIsRef = false;
  const auto width = arrayElementWidth(program, elemTypeId, elemIsRef);
  return narrow(call.memory.allocArray(elemTypeId, elemIsRef, ArrayStorage(width, length)));
}

bool arraySet(NativeCallState& call, VmCell array, std::size_t at, VmCell value) {
  HandleError err{};
  uint32_t index = 0;
  IMemoryManager::ArrayViewMut view{};
  if (!parseArrayHandle(cellI32(array), index, err) || !call.memory.tryGetArrayMut(index, view) ||
      !view.items || at >= view.items->size())
    return false;
  if (!checkArrayElementClass(call.program, call.memory, view.elemTypeId, cellI32(value), err) ||
      (view.elemIsRef && !referenceFits(call, call.natives.exactType(view.elemTypeId), value)))
    return false;
  if (view.items->width() == 8)
    view.items->set64(at, value);
  else
    view.items->set(at, cellI32(value));
  return true;
}

std::optional<VmCell> newRecord(NativeCallState& call, uint32_t type) {
  const auto* info = call.natives.type(type);
  // A tuple is a class-like heap object, made as a record is.
  if (!info || (info->kind != NativeTypeKind::Record && info->kind != NativeTypeKind::Tuple &&
                info->kind != NativeTypeKind::Class))
    return std::nullopt;
  const auto rid = info->runtimeTypeId;
  const auto& program = call.program;
  if (rid == 0 || rid >= program.classLayouts.size() || !program.classLayouts[rid].isValid)
    return std::nullopt;
  return narrow(call.memory.allocObject(rid, program.classLayouts[rid].totalSlots()));
}

bool fieldSet(NativeCallState& call, VmCell record, uint32_t type, std::size_t index, VmCell value) {
  const auto* info = call.natives.type(type);
  IMemoryManager::ObjectViewMut view{};
  if (!info || (info->kind != NativeTypeKind::Record && info->kind != NativeTypeKind::Tuple &&
                info->kind != NativeTypeKind::Class) ||
      index >= info->fieldSlots.size() || !objectMut(call, record, view))
    return false;
  if (info->runtimeTypeId != 0 && view.typeId != info->runtimeTypeId &&
      !(info->kind == NativeTypeKind::Class && derivesFrom(call.program, view.typeId, info->runtimeTypeId)))
    return false;
  const auto slot = info->fieldSlots[index];
  const bool isWide = info->fieldWide[index] != 0;
  if (slot + (isWide ? 1u : 0u) >= view.fields->size() ||
      (index < info->items.size() && !referenceFits(call, info->items[index], value)))
    return false;
  (*view.fields)[slot] = cellI32(value);
  if (isWide)
    (*view.fields)[slot + 1] = static_cast<int32_t>(static_cast<uint64_t>(value) >> 32);
  return true;
}

std::optional<VmCell> box(NativeCallState& call, uint32_t scalarType, VmCell payload) {
  const auto* type = call.natives.type(scalarType);
  if (!type || !isScalar(type->kind))
    return std::nullopt;
  const auto& layout = call.program.boxLayout;
  const auto handle = call.memory.allocObject(kBoxTypeId, layout.totalSlots());
  IMemoryManager::ObjectViewMut view{};
  if (!objectMut(call, narrow(handle), view) || view.fields->size() < layout.totalSlots())
    return std::nullopt;
  const bool isWide = type->kind == NativeTypeKind::I64 || type->kind == NativeTypeKind::F64;
  (*view.fields)[layout.payloadSlot(BoxLayout::TypeIdSlot)] =
      static_cast<int32_t>(scalarTypeId(call.program, type->kind));
  (*view.fields)[layout.payloadSlot(BoxLayout::PayloadSlot)] = cellI32(payload);
  (*view.fields)[layout.payloadSlot(BoxLayout::PayloadHighSlot)] =
      isWide ? static_cast<int32_t>(static_cast<uint64_t>(payload) >> 32) : 0;
  return narrow(handle);
}

// spec: VM-NATIVE-005(1), VM-NATIVE-005(2)
std::optional<VmCell> newHost(NativeCallState& call, uint32_t nativeType, uint64_t id, std::optional<uint32_t> targetLibrary) {
  const auto* type = call.natives.type(nativeType);
  if (!type || type->kind != NativeTypeKind::Native || type->runtimeTypeId == 0)
    return std::nullopt;
  const auto libraryIndex = targetLibrary.value_or(call.binding.libraryIndex);
  if (targetLibrary) {
    if (!call.natives.registrations || libraryIndex >= call.natives.registrations->libraries.size()) return std::nullopt;
    const auto& library = call.natives.registrations->libraries[libraryIndex];
    if (call.host && call.isolate != 1 && !call.host->nativeGrants.permits(libraryIndex, 0))
      return std::nullopt;
    if (library.isolateOpen &&
        (!call.host || !call.host->nativeInstances || !call.host->nativeInstances->get(libraryIndex)))
      return std::nullopt;
    const auto dot = type->name.rfind('.');
    const auto name = dot == std::string::npos ? type->name : type->name.substr(dot + 1);
    if (std::none_of(library.interfaces.begin(), library.interfaces.end(), [&](const auto& iface) { return iface.name == name; })) return std::nullopt;
  }
  // One host id is one object: a live cell is handed out again, so identity
  // holds and the finaliser runs once, when the last reference goes.
  if (const auto existing = call.memory.findHostObject(libraryIndex, id)) {
    IMemoryManager::ObjectView view{};
    if (!object(call, narrow(existing), view) || view.typeId != kHostObjectTypeId ||
        view.fields->size() < HostObjectLayout::Slots ||
        !nativeInterfaceIs(call.program,
                           static_cast<uint32_t>((*view.fields)[HostObjectLayout::InterfaceSlot]),
                           type->runtimeTypeId))
      return std::nullopt;
    return narrow(existing);
  }
  const auto handle =
      call.memory.allocObject(kHostObjectTypeId, HostObjectLayout::Slots);
  IMemoryManager::ObjectViewMut view{};
  if (!objectMut(call, narrow(handle), view) || view.fields->size() < HostObjectLayout::Slots)
    return std::nullopt;
  (*view.fields)[HostObjectLayout::InterfaceSlot] = static_cast<int32_t>(type->runtimeTypeId);
  (*view.fields)[HostObjectLayout::LibrarySlot] = static_cast<int32_t>(libraryIndex);
  (*view.fields)[HostObjectLayout::IdLowSlot] = static_cast<int32_t>(static_cast<uint32_t>(id));
  (*view.fields)[HostObjectLayout::IdHighSlot] = static_cast<int32_t>(id >> 32);
  call.memory.rememberHostObject(libraryIndex, id, handle);
  return narrow(handle);
}

}  // namespace native_values

}  // namespace caldril::vm
