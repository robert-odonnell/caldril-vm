// Register moves keep their exact types (VM-VER-014), and so
// do the field accesses, constructions, returns and call results the
// verifier's kind rule cannot see whole (// VM-VER-015, VM-VER-016,
// VM-VER-017). See the header.

#include "runtime/vm/register_moves.h"

#include <algorithm>
#include <iomanip>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "runtime/vm/memory/handles.h"
#include "runtime/vm/vm_decode.h"
#include "runtime/vm/vm_opcodes.h"

namespace caldril::vm {

namespace {

// One register or local as the move check sees it: its declared kind and
// role, and its exact runtime type (zero when the module names none).
struct Slot {
  VmValueType kind{VmValueType::I32};
  RmodValueSlotRole role{RmodValueSlotRole::Ordinary};
  uint32_t type = 0;
  bool nullable = false;
};

// What a slot's cell holds: a scalar's bits or a reference. A GenericAbi cell
// holds whatever its exact type is; an ordinary one what its kind says.
enum class Representation : uint8_t { Unknown, Scalar, Reference };

const char* kindName(VmValueType kind) {
  switch (kind) {
    case VmValueType::I32: return "i32";
    case VmValueType::Bool: return "bool";
    case VmValueType::String: return "string";
    case VmValueType::Array: return "array";
    case VmValueType::Handle: return "handle";
    case VmValueType::Object: return "object";
    case VmValueType::TypeId: return "typeid";
    case VmValueType::Cap: return "cap";
    case VmValueType::U8: return "u8";
    case VmValueType::F32: return "f32";
    case VmValueType::I64: return "i64";
    case VmValueType::F64: return "f64";
  }
  return "unknown";
}

std::string lower(const char* name) {
  std::string text(name);
  for (auto& character : text) {
    if (character >= 'A' && character <= 'Z')
      character = static_cast<char>(character - 'A' + 'a');
  }
  return text;
}

// An exact type with its nullability: a function type's parameter or result,
// or a function's declared result.
struct Cell {
  uint32_t type = 0;
  bool nullable = false;
  RmodPassStyle passing = RmodPassStyle::Value;
};

struct FunctionShape {
  std::vector<Cell> parameters;
  Cell result;
  bool stamped = false;  // recorded at load, not spelled by a module's TYPES
};

// The linked program, with what the checks read from every module's TYPES:
// each function type's shape, and the runtime ids of void and never.
struct Program {
  const std::vector<ModuleImage>& images;
  const LoadedProgram& linked;
  std::unordered_map<uint32_t, FunctionShape> functionShapes;
  std::vector<uint32_t> voidTypes;
  std::unordered_set<uint32_t> tokenTypes;
  uint32_t witnessType = 0;

  Program(const std::vector<ModuleImage>& moduleImages, const LoadedProgram& program)
      : images(moduleImages), linked(program) {
    std::unordered_set<uint32_t> tokenDefinitions;
    for (std::size_t moduleIndex = 0; moduleIndex < images.size() && moduleIndex < linked.modules.size(); ++moduleIndex) {
      const auto& mapping = linked.modules[moduleIndex].rmodTypeRuntimeIds;
      for (const auto& exported : images[moduleIndex].rmodExportedTypes)
        if (!exported.provider && exported.intrinsicRole == RmodIntrinsicTypeRole::Token &&
            exported.nominalTypeIndex < mapping.size())
          tokenDefinitions.insert(mapping[exported.nominalTypeIndex]);
    }
    for (std::size_t moduleIndex = 0;
         moduleIndex < images.size() && moduleIndex < linked.modules.size(); ++moduleIndex) {
      const auto& types = images[moduleIndex].rmodTypes;
      const auto& mapping = linked.modules[moduleIndex].rmodTypeRuntimeIds;
      auto cell = [&](const RmodClosedTypeUse& use) {
        return Cell{component(use.typeIndex < mapping.size() ? mapping[use.typeIndex] : 0),
                    use.nullability == RmodNullability::Nullable};
      };
      for (std::size_t typeIndex = 0; typeIndex < types.size() && typeIndex < mapping.size();
           ++typeIndex) {
        const auto& type = types[typeIndex];
        const auto runtimeType = mapping[typeIndex];
        if (runtimeType == 0)
          continue;
        const auto definition = type.kind == RmodTypeKind::Constructed ? type.definitionTypeIndex : typeIndex;
        if (definition < mapping.size() && tokenDefinitions.contains(mapping[definition]))
          tokenTypes.insert(runtimeType);
        if (type.kind == RmodTypeKind::BuiltIn &&
            (type.builtInKind == RmodBuiltInType::Void ||
             type.builtInKind == RmodBuiltInType::Never)) {
          voidTypes.push_back(runtimeType);
        } else if (type.kind == RmodTypeKind::BuiltIn && type.builtInKind == RmodBuiltInType::RuntimeTypeId) {
          witnessType = runtimeType;
        } else if (type.kind == RmodTypeKind::Function &&
                   functionShapes.find(runtimeType) == functionShapes.end()) {
          FunctionShape shape;
          for (const auto& parameter : type.parameters) {
            auto slot = cell(parameter.type);
            slot.passing = parameter.passing;
            shape.parameters.push_back(slot);
          }
          shape.result = cell(type.returnType);
          functionShapes.emplace(runtimeType, std::move(shape));
        }
      }
    }
    // A function type stamped at load records its shape on its descriptor.
    for (std::size_t runtimeType = 0; runtimeType < linked.runtimeTypes.size(); ++runtimeType) {
      const auto& descriptor = linked.runtimeTypes[runtimeType];
      const auto& ids = descriptor.functionShapeTypeIds;
      if (ids.empty() || ids.size() != descriptor.functionShapeNullable.size() ||
          ids.size() - 1 != descriptor.functionParameterPassings.size() ||
          functionShapes.find(static_cast<uint32_t>(runtimeType)) != functionShapes.end())
        continue;
      FunctionShape shape;
      shape.stamped = true;
      shape.result = Cell{component(ids[0]), descriptor.functionShapeNullable[0] != 0};
      for (std::size_t index = 1; index < ids.size(); ++index)
        shape.parameters.push_back(Cell{component(ids[index]), descriptor.functionShapeNullable[index] != 0,
            static_cast<RmodPassStyle>(descriptor.functionParameterPassings.at(index - 1))});
      functionShapes.emplace(static_cast<uint32_t>(runtimeType), std::move(shape));
    }
  }

  // spec: VM-LOAD-016(1), VM-VER-019(2) — a parameter's or result's type inside a function type,
  // where a shape is `object`. Function types that differ only in that spelling are one runtime
  // type, so its recorded signature must not depend on which module or entry spelled it first.
  uint32_t component(uint32_t type) const {
    return linked.objectTypeId != 0 && isShapeType(linked, type) ? linked.objectTypeId : type;
  }

  bool isVoid(uint32_t type) const {
    return std::find(voidTypes.begin(), voidTypes.end(), type) != voidTypes.end();
  }
};

bool isAggregate(const LoadedProgram& program, uint32_t type) {
  return type < program.valueLayouts.size() && program.valueLayouts[type].isValid;
}

bool isNullableCarrier(const LoadedProgram& program, uint32_t type) {
  const auto* descriptor = runtimeTypeDescriptor(program, type);
  return descriptor != nullptr && descriptor->nullableScalarTypeId != 0;
}

// A non-nullable scalar type: its values are bits, never a reference.
bool isScalarType(const LoadedProgram& program, uint32_t type) {
  return runtimeTypeKind(program, type) == RuntimeTypeKind::Value &&
      !isAggregate(program, type) && !isNullableCarrier(program, type);
}

// What a GenericAbi cell of an exact type holds.
Representation cellRepresentation(const LoadedProgram& program, uint32_t type, bool nullable) {
  if (type == 0)
    return Representation::Unknown;
  // A nullable scalar and an aggregate travel in a generic ABI cell as a box.
  if (nullable)
    return Representation::Reference;
  switch (runtimeTypeKind(program, type)) {
    case RuntimeTypeKind::Unknown:
      return Representation::Unknown;
    case RuntimeTypeKind::Value:
      return isScalarType(program, type) ? Representation::Scalar : Representation::Reference;
    default:
      return Representation::Reference;
  }
}

Representation representation(const LoadedProgram& program, const Slot& slot) {
  if (slot.role != RmodValueSlotRole::GenericAbi) {
    return isRefValueType(slot.kind) ? Representation::Reference
                                     : Representation::Scalar;
  }
  return cellRepresentation(program, slot.type, slot.nullable);
}

// The base of a class, by the dispatch chain a cast walks, or by its stamped
// class record.
uint32_t baseOf(const LoadedProgram& program, uint32_t type) {
  if (type < program.classVtables.size() && program.classVtables[type].baseTypeId != 0)
    return program.classVtables[type].baseTypeId;
  if (type < program.runtimeClasses.size() && program.runtimeClasses[type].isValid)
    return program.runtimeClasses[type].baseTypeId;
  return 0;
}

bool derivesFrom(const LoadedProgram& program, uint32_t type, uint32_t ancestor) {
  for (std::size_t depth = 0; depth <= program.runtimeTypeKinds.size(); ++depth) {
    if (type == ancestor)
      return true;
    const auto base = baseOf(program, type);
    if (base == 0 || base == type)
      return false;
    type = base;
  }
  return false;
}

bool referencesOverlap(const Program& program, uint32_t first, uint32_t second,
                       std::size_t depth = 0);

// Whether two cells of exact types can hold the same value: the same
// representation, and for scalars the same type.
bool cellsAgree(const Program& program, const Cell& first, const Cell& second,
                std::size_t depth) {
  const auto firstRepresentation =
      cellRepresentation(program.linked, first.type, first.nullable);
  const auto secondRepresentation =
      cellRepresentation(program.linked, second.type, second.nullable);
  if (firstRepresentation == Representation::Unknown ||
      secondRepresentation == Representation::Unknown)
    return true;
  if (firstRepresentation != secondRepresentation)
    return false;
  if (firstRepresentation == Representation::Scalar)
    return first.type == second.type;
  return referencesOverlap(program, first.type, second.type, depth + 1);
}

// spec: VM-VER-017(3). Derive both directions from closed types.
// A checked extract can fail and must run before entering the callee.
LoadedProgram::Conversion conversionAtCall(const LoadedProgram& program, const Cell& value, const Cell& slot) {
  if (!value.type || !slot.type || value.passing != RmodPassStyle::Value || slot.passing != RmodPassStyle::Value)
    return {};
  auto scalar = [&](const Cell& cell) {
    return !cell.nullable && (cell.type == program.f64TypeId || cell.type == program.boolTypeId);
  };
  if (scalar(value) && slot.type == program.objectTypeId)
    return {value.type};
  if (value.type == program.objectTypeId && (scalar(slot) || slot.type == program.stringTypeId ||
      runtimeTypeKind(program, slot.type) == RuntimeTypeKind::Class ||
      runtimeTypeKind(program, slot.type) == RuntimeTypeKind::Function))
    return {slot.type, true, slot.nullable};
  return {};
}

enum class Callable : uint8_t { No, Yes, Unknown };

// spec: VM-VER-017(3) — whether a closure whose exposed
// function type is `exposed` may be called through function type `through`:
// trailing parameters absent at the site must take undefined. Each
// shared parameter agrees with the one at its position as two GenericAbi
// cells would; and its result agrees with `through`'s likewise, unless that is
// void or never, which takes any result, the call discarding it
// (VM-EXEC-017(5)). A void or never result is no value: it agrees only with a
// void or never `through`. Unknown when either shape is (none is, once every
// function type records its shape).
Callable callableThrough(const Program& program, uint32_t exposed, uint32_t through,
                         std::size_t depth) {
  if (exposed == through)
    return Callable::Yes;
  const auto exposedShape = program.functionShapes.find(exposed);
  const auto throughShape = program.functionShapes.find(through);
  if (exposedShape == program.functionShapes.end() || throughShape == program.functionShapes.end())
    return Callable::Unknown;
  const auto& closure = exposedShape->second;
  const auto& site = throughShape->second;
  for (std::size_t index = 0; index < closure.parameters.size(); ++index) {
    if (index >= site.parameters.size()) {
      const auto& parameter = closure.parameters[index];
      if (parameter.passing != RmodPassStyle::Value || !parameter.nullable)
        return Callable::No;
      continue;
    }
    if (site.parameters[index].passing != closure.parameters[index].passing ||
        (site.parameters[index].passing != RmodPassStyle::Value &&
         site.parameters[index].type != closure.parameters[index].type) ||
        (!cellsAgree(program, site.parameters[index], closure.parameters[index], depth) &&
         !conversionAtCall(program.linked, site.parameters[index], closure.parameters[index]).type))
      return Callable::No;
  }
  if (program.isVoid(site.result.type))
    return Callable::Yes;
  if (program.isVoid(closure.result.type))
    return Callable::No;
  return (cellsAgree(program, closure.result, site.result, depth) ||
          conversionAtCall(program.linked, closure.result, site.result).type) ? Callable::Yes : Callable::No;
}

// spec: VM-VER-017(3) — two function types can hold the
// same closure when a closure of one is callable through the other, in either
// direction: a widening, or a narrowing the compiler proved, as for two
// classes (VM-VER-014(3)). A function type whose shape is unknown agrees with
// every function type.
bool functionsOverlap(const Program& program, uint32_t first, uint32_t second,
                      std::size_t depth) {
  const auto forward = callableThrough(program, first, second, depth);
  const auto backward = callableThrough(program, second, first, depth);
  return forward != Callable::No || backward != Callable::No;
}

// Whether some value can have both types. Classes, arrays and function types
// are told apart: every other pair of reference types may share a value (an
// erased object or handle, an interface, a union and its members), and the
// run-time handle checks keep strings, arrays and objects apart (VM-VAL-003).
bool referencesOverlap(const Program& program, uint32_t first, uint32_t second,
                       std::size_t depth) {
  if (first == 0 || second == 0 || first == second || depth > 64)
    return true;
  const auto& linked = program.linked;
  const auto firstKind = runtimeTypeKind(linked, first);
  const auto secondKind = runtimeTypeKind(linked, second);
  if (firstKind == RuntimeTypeKind::Class && secondKind == RuntimeTypeKind::Class)
    return derivesFrom(linked, first, second) || derivesFrom(linked, second, first);
  if (firstKind == RuntimeTypeKind::Array && secondKind == RuntimeTypeKind::Array) {
    const auto* firstArray = runtimeTypeDescriptor(linked, first);
    const auto* secondArray = runtimeTypeDescriptor(linked, second);
    if (firstArray == nullptr || secondArray == nullptr)
      return true;
    const auto firstElement = firstArray->elementTypeId;
    const auto secondElement = secondArray->elementTypeId;
    if (firstElement == 0 || secondElement == 0 || firstElement == secondElement)
      return true;
    // Scalar elements are bits: only the same type reads them the same way.
    if (isScalarType(linked, firstElement) || isScalarType(linked, secondElement))
      return false;
    return referencesOverlap(program, firstElement, secondElement, depth + 1);
  }
  if (firstKind == RuntimeTypeKind::Function && secondKind == RuntimeTypeKind::Function)
    return functionsOverlap(program, first, second, depth);
  // spec: VM-VER-017(3) — a class holds a function
  // value only as a closure, of the function type it exposes (VM-LAYOUT-010(3)),
  // which must be callable through the function type: a closure of that class
  // is every value the class's slot holds.
  if ((firstKind == RuntimeTypeKind::Function && secondKind == RuntimeTypeKind::Class) ||
      (firstKind == RuntimeTypeKind::Class && secondKind == RuntimeTypeKind::Function)) {
    const auto closure = firstKind == RuntimeTypeKind::Class ? first : second;
    const auto function = firstKind == RuntimeTypeKind::Class ? second : first;
    const auto exposed = closure < linked.closureExposedTypeIds.size()
        ? linked.closureExposedTypeIds[closure] : 0;
    return exposed != 0 && callableThrough(program, exposed, function, depth + 1) != Callable::No;
  }
  return true;
}

std::string describe(const LoadedProgram& program, const Slot& slot) {
  std::string text;
  if (const auto* descriptor = runtimeTypeDescriptor(program, slot.type);
      descriptor != nullptr && !descriptor->displayName.empty()) {
    text = descriptor->displayName;
    if (slot.nullable)
      text += "?";
  } else {
    text = kindName(slot.kind);
  }
  if (slot.role == RmodValueSlotRole::GenericAbi)
    text += " (generic ABI)";
  return text;
}

std::string describe(const LoadedProgram& program, const Cell& cell) {
  if (const auto* descriptor = runtimeTypeDescriptor(program, cell.type);
      descriptor != nullptr && !descriptor->displayName.empty())
    return descriptor->displayName + (cell.nullable ? "?" : "");
  return "t#" + std::to_string(cell.type);
}

std::string hexPc(uint32_t pc) {
  std::ostringstream out;
  out << std::hex << std::nouppercase << std::setw(4) << std::setfill('0') << pc;
  return out.str();
}

bool reportFailure(std::string* outError, const VmFunction& fn, uint32_t pc,
                   const std::string& message) {
  if (outError) {
    *outError = "vm.load: fn " + (fn.name.empty() ? std::string("<anon>") : fn.name) + " " +
        message + " at pc=0x" + hexPc(pc);
  }
  return false;
}

// The move rule for one pair of slots (VM-VER-014(2) to (4)).
bool moveAgrees(const Program& program, const Slot& destination, const Slot& source) {
  // A Transport slot is an untyped staging cell (VM-VER-005, VM-VER-011).
  if (destination.role == RmodValueSlotRole::Transport ||
      source.role == RmodValueSlotRole::Transport)
    return true;
  if (destination.role != RmodValueSlotRole::GenericAbi &&
      source.role != RmodValueSlotRole::GenericAbi) {
    // Kinds are the verifier's (VM-VER-013); here, the exact reference types.
    return !isRefValueType(destination.kind) || !isRefValueType(source.kind) ||
        referencesOverlap(program, destination.type, source.type);
  }
  const auto into = representation(program.linked, destination);
  const auto from = representation(program.linked, source);
  if (into == Representation::Unknown || from == Representation::Unknown)
    return true;
  if (into != from)
    return false;
  if (into == Representation::Scalar)
    return destination.type == 0 || source.type == 0 || destination.type == source.type;
  return referencesOverlap(program, destination.type, source.type);
}

// A function's slots, or false when it declares no exact types to check.
bool slotsOf(const ModuleImage& image, const LoadedProgram& program, std::size_t moduleIndex,
             std::size_t functionIndex, std::vector<Slot>& registers,
             std::vector<Slot>& locals) {
  const auto& fn = image.functions[functionIndex];
  if (fn.regTypes.size() != fn.regCount)
    return false;
  registers.assign(fn.regCount, Slot{});
  locals.assign(fn.localCount, Slot{});
  for (std::size_t index = 0; index < fn.regCount; ++index) {
    registers[index].kind = fn.regTypes[index];
    if (index < fn.regRoles.size())
      registers[index].role = fn.regRoles[index];
  }
  const bool localKinds = fn.localTypes.size() == fn.localCount;
  for (std::size_t index = 0; index < fn.localCount; ++index) {
    // A local without a declared kind is left to the verifier.
    if (localKinds)
      locals[index].kind = fn.localTypes[index];
    if (index < fn.localRoles.size() || !localKinds)
      locals[index].role = localKinds ? fn.localRoles[index] : RmodValueSlotRole::Transport;
  }

  if (functionIndex < image.rmodFunctions.size()) {
    const auto& frame = image.rmodFunctions[functionIndex].frame;
    if (frame.registers.size() != fn.regCount || frame.locals.size() != fn.localCount ||
        moduleIndex >= program.modules.size())
      return false;
    const auto& mapping = program.modules[moduleIndex].rmodTypeRuntimeIds;
    auto exact = [&](const RmodValueSlotDescriptor& descriptor, Slot& slot) {
      const auto typeIndex = descriptor.semanticType.typeIndex;
      slot.type = typeIndex < mapping.size() ? mapping[typeIndex] : 0;
      slot.nullable = descriptor.semanticType.nullability == RmodNullability::Nullable;
    };
    for (std::size_t index = 0; index < fn.regCount; ++index)
      exact(frame.registers[index], registers[index]);
    for (std::size_t index = 0; index < fn.localCount; ++index)
      exact(frame.locals[index], locals[index]);
    return true;
  }
  if (fn.regSlotTypes.size() != fn.regCount || fn.localSlotTypes.size() != fn.localCount)
    return false;
  for (std::size_t index = 0; index < fn.regCount; ++index) {
    registers[index].type = fn.regSlotTypes[index].typeId;
    registers[index].nullable = fn.regSlotTypes[index].nullable;
  }
  for (std::size_t index = 0; index < fn.localCount; ++index) {
    locals[index].type = fn.localSlotTypes[index].typeId;
    locals[index].nullable = fn.localSlotTypes[index].nullable;
  }
  return true;
}

// A function's declared result: a closed function's from its RMOD signature,
// a stamped body's from its instantiation; type zero when neither is known.
Cell returnOf(const Program& program, std::size_t moduleIndex, std::size_t functionIndex) {
  if (moduleIndex >= program.images.size() || moduleIndex >= program.linked.modules.size())
    return {};
  const auto& image = program.images[moduleIndex];
  if (functionIndex < image.rmodFunctions.size()) {
    const auto& result = image.rmodFunctions[functionIndex].signature.returnType;
    const auto& mapping = program.linked.modules[moduleIndex].rmodTypeRuntimeIds;
    return Cell{result.typeIndex < mapping.size() ? mapping[result.typeIndex] : 0,
                result.nullability == RmodNullability::Nullable};
  }
  if (functionIndex < image.functions.size()) {
    const auto& stamped = image.functions[functionIndex].returnSlotType;
    return Cell{stamped.typeId, stamped.nullable};
  }
  return {};
}

Slot cellSlot(const Cell& cell) {
  Slot slot{};
  slot.kind = VmValueType::Handle;
  slot.role = RmodValueSlotRole::GenericAbi;
  slot.type = cell.type;
  slot.nullable = cell.nullable;
  return slot;
}

// What a field's payload slot holds, by the class's layout.
enum class Storage : uint8_t { Unknown, Scalar, Reference, Capability };

const char* storageName(Storage storage) {
  switch (storage) {
    case Storage::Unknown: return "unknown";
    case Storage::Scalar: return "scalar";
    case Storage::Reference: return "reference";
    case Storage::Capability: return "capability";
  }
  return "unknown";
}

Storage storageOf(const LoadedProgram& program, const Slot& slot) {
  if (slot.role == RmodValueSlotRole::Transport)
    return Storage::Unknown;
  if (slot.role == RmodValueSlotRole::GenericAbi) {
    if (slot.type < program.typeIsCapability.size() && program.typeIsCapability[slot.type] != 0)
      return Storage::Capability;
    switch (representation(program, slot)) {
      case Representation::Unknown: return Storage::Unknown;
      case Representation::Scalar: return Storage::Scalar;
      case Representation::Reference: return Storage::Reference;
    }
  }
  if (slot.kind == VmValueType::Cap)
    return Storage::Capability;
  return isRefValueType(slot.kind) ? Storage::Reference : Storage::Scalar;
}

// The exact type of the field at payload slot `slot` (header included) of a
// class or one of its bases, or zero when its module records none.
uint32_t fieldTypeOf(const LoadedProgram& program, uint32_t type, uint32_t slot) {
  for (std::size_t depth = 0; depth < 64 && type != 0; ++depth) {
    if (type < program.classFields.size() && program.classFields[type].isValid) {
      for (const auto& field : program.classFields[type].fields) {
        if (field.slot == slot)
          return field.typeId;
      }
    }
    if (type < program.runtimeClasses.size() && program.runtimeClasses[type].isValid) {
      for (const auto& field : program.runtimeClasses[type].fields) {
        if (field.offset == slot * sizeof(int32_t))
          return field.typeId;
      }
    }
    const auto base = baseOf(program, type);
    if (base == type)
      break;
    type = base;
  }
  return 0;
}

// The kind of a scalar exact type the verifier's kinds name, or nothing.
std::optional<VmValueType> scalarKindOf(const LoadedProgram& program, uint32_t type) {
  if (type == 0)
    return std::nullopt;
  if (type == program.i32TypeId) return VmValueType::I32;
  if (type == program.boolTypeId) return VmValueType::Bool;
  if (type == program.u8TypeId) return VmValueType::U8;
  if (type == program.f32TypeId) return VmValueType::F32;
  if (type == program.i64TypeId) return VmValueType::I64;
  if (type == program.f64TypeId) return VmValueType::F64;
  return std::nullopt;
}

// VM-VER-013(2)'s kind agreement, for a value moving from `source` into
// `destination`.
bool kindsMove(VmValueType destination, VmValueType source) {
  return destination == source ||
      (isRefValueType(destination) && isRefValueType(source)) ||
      (destination == VmValueType::I32 &&
       (source == VmValueType::U8 || source == VmValueType::I64));
}

class FunctionCheck {
public:
  FunctionCheck(const Program& program, std::size_t moduleIndex, std::size_t functionIndex,
                const std::vector<Slot>& registers, const std::vector<Slot>& locals,
                std::string* outError)
      : program_(program), linked_(program.linked), moduleIndex_(moduleIndex),
        functionIndex_(functionIndex),
        fn_(program.images[moduleIndex].functions[functionIndex]),
        registers_(registers), locals_(locals), outError_(outError) {}

  bool run() {
    uint32_t pc = 0;
    while (pc < fn_.code.size()) {
      const auto start = pc;
      DecodedInst inst{};
      DecodeError error{DecodeError::None};
      if (!decodeInst(fn_.code, pc, inst, error))
        break;  // the verifier refuses code that does not decode
      if (!instruction(inst, start))
        return false;
    }
    return true;
  }

private:
  const Slot* reg(uint16_t index) const {
    return index < registers_.size() ? &registers_[index] : nullptr;
  }

  bool fail(uint32_t pc, const std::string& message) {
    return reportFailure(outError_, fn_, pc, message);
  }

  bool taskSlot(uint16_t index) {
    const auto* slot = reg(index);
    if (!slot || slot->nullable || slot->role != RmodValueSlotRole::Ordinary ||
        slot->kind != VmValueType::Object) return false;
    const auto* type = runtimeTypeDescriptor(linked_, slot->type);
    return type && type->kind == RuntimeTypeKind::Class && type->role == RmodIntrinsicTypeRole::Task;
  }

  bool instruction(const DecodedInst& inst, uint32_t pc) {
    switch (inst.op) {
      case Op::TYPE_TEST: case Op::ARRAY_VIEW: case Op::CAST: case Op::CAST_NONNULL:
        return typeOperation(inst, pc);
      case Op::IS_ABSENT:
        return absentTest(inst, pc);
      // spec: VM-VER-017(6)
      case Op::AWAIT:
        return (taskSlot(inst.a) && inst.imm8 <= 1) || fail(pc, "invalid await");
      case Op::TASK_VIEW:
        return (inst.a != inst.b && taskSlot(inst.a) && taskSlot(inst.b)) || fail(pc, "invalid task view");
      case Op::TASK_ID: {
        const auto* id = reg(inst.a);
        return (id && id->role == RmodValueSlotRole::Ordinary && id->type == linked_.i32TypeId &&
                taskSlot(inst.b)) || fail(pc, "invalid task identity");
      }
      // VM-VER-015(10), VM-FIBER-006(4): linked operands retain the exact settlement identity.
      case Op::FIBER_PENDING: case Op::FIBER_FULFILL: case Op::FIBER_REJECT:
      case Op::FIBER_FORWARD_FAULT: case Op::FIBER_CLAIM: {
        const bool claim = inst.op == Op::FIBER_CLAIM || inst.op == Op::FIBER_FORWARD_FAULT;
        const auto* id = reg(claim ? inst.b : inst.a);
        const auto* cap = reg(claim ? inst.c : inst.b);
        const auto* result = reg(inst.a);
        return (id && id->role == RmodValueSlotRole::Ordinary && (id->type == linked_.i32TypeId || taskSlot(claim ? inst.b : inst.a)) &&
                cap && cap->role == RmodValueSlotRole::Ordinary && cap->kind == VmValueType::Cap &&
                linked_.settlementTypeId != 0 && cap->type == linked_.settlementTypeId &&
                !cap->nullable && (!claim || (result && result->role == RmodValueSlotRole::Ordinary &&
                result->type == linked_.boolTypeId))) || fail(pc, "invalid deferred task operands");
      }
      case Op::TASK_START: case Op::FIBER_REACT: {
        const bool start = inst.op == Op::TASK_START;
        if (start || taskSlot(inst.a)) {
          if (!taskSlot(inst.a) || (!start && (!taskSlot(inst.b) || inst.a == inst.b)))
            return fail(pc, "invalid task or reaction source");
        } else {
          for (const auto index : {inst.a, inst.b}) {
            const auto* slot = reg(index);
            if (!slot || slot->role != RmodValueSlotRole::Ordinary || slot->type != linked_.i32TypeId)
              return fail(pc, "reaction requires ordinary i32 fiber ids");
          }
        }
        const auto* worker = reg(start ? inst.b : inst.c);
        if (!worker || worker->nullable || worker->role != RmodValueSlotRole::Ordinary)
          return fail(pc, "reaction requires a non-null worker closure");
        const auto shape = program_.functionShapes.find(worker->type);
        return (shape != program_.functionShapes.end() && shape->second.parameters.empty() &&
                program_.isVoid(shape->second.result.type)) ||
            fail(pc, "reaction worker must have signature () => void");
      }
      case Op::PROVIDERS:
      case Op::PROVIDER_CREATE: {
        const auto* array = reg(inst.op == Op::PROVIDERS ? inst.a : inst.b);
        const auto* type = array ? runtimeTypeDescriptor(linked_, array->type) : nullptr;
        if (!type || type->kind != RuntimeTypeKind::Array ||
            type->elementTypeId != linked_.stringTypeId || array->role != RmodValueSlotRole::Ordinary)
          return fail(pc, "provider operation requires an ordinary string array");
        if (inst.op == Op::PROVIDERS)
          return true;
        const auto* index = reg(inst.c);
        if (!index || index->type != linked_.i32TypeId || index->role != RmodValueSlotRole::Ordinary)
          return fail(pc, "provider_create requires an ordinary i32 index");
        const auto* result = reg(inst.a);
        return (result && result->type == linked_.objectTypeId &&
                result->role == RmodValueSlotRole::Ordinary) ||
            fail(pc, "provider_create requires an ordinary object destination");
      }
      // spec: VM-VER-014(9)
      case Op::GUARD: case Op::BR_TABLE: case Op::I32_TEST:
      case Op::TRY_ELEM: case Op::ELEM_AT: case Op::SET_OR_APPEND:
      case Op::TRY_UNIT: case Op::UNIT_CODE: {
        auto exact = [&](uint16_t index, uint32_t type, bool nullable = false) {
          const auto* slot = reg(index);
          return slot && type && slot->type == type && slot->nullable == nullable &&
              slot->role == RmodValueSlotRole::Ordinary;
        };
        if (inst.op == Op::I32_TEST)
          return (exact(inst.a, linked_.boolTypeId) && exact(inst.b, linked_.i32TypeId)) ||
              fail(pc, "i32_test requires bool destination and i32 source");
        if (inst.op == Op::GUARD || inst.op == Op::BR_TABLE)
          return exact(inst.a, inst.op == Op::GUARD ? linked_.boolTypeId : linked_.i32TypeId) ||
              fail(pc, "invalid control register type");
        const auto set = inst.op == Op::SET_OR_APPEND;
        const auto key = set ? inst.b : inst.c;
        if (!exact(key, linked_.f64TypeId) && (inst.op == Op::UNIT_CODE || !exact(key, linked_.i32TypeId)))
          return fail(pc, "invalid indexed key type");
        if (inst.op == Op::TRY_UNIT || inst.op == Op::UNIT_CODE)
          return (exact(inst.b, linked_.stringTypeId) &&
                  exact(inst.a, inst.op == Op::TRY_UNIT ? linked_.stringTypeId : linked_.f64TypeId)) ||
              fail(pc, "invalid string or unit destination");
        const auto* array = reg(set ? inst.a : inst.b);
        const auto* type = array ? runtimeTypeDescriptor(linked_, array->type) : nullptr;
        return (type && type->kind == RuntimeTypeKind::Array && !array->nullable &&
                array->role == RmodValueSlotRole::Ordinary &&
                exact(set ? inst.c : inst.a, type->elementTypeId, type->elementNullable)) ||
            fail(pc, "indexed access requires an exact array and element");
      }
      case Op::ARR_GET_I32: case Op::ARR_GET_F64:
      case Op::ARR_SET_I32: case Op::ARR_SET_F64: case Op::ARR_LEN_F64: {
        const bool set = inst.op == Op::ARR_SET_I32 || inst.op == Op::ARR_SET_F64;
        const auto* array = reg(set ? inst.a : inst.b);
        const auto* type = array ? runtimeTypeDescriptor(linked_, array->type) : nullptr;
        if (!type || type->kind != RuntimeTypeKind::Array || !type->elementTypeId)
          return fail(pc, "array opcode requires an array descriptor");
        if (inst.op == Op::ARR_LEN_F64)
          return true;
        const auto* value = reg(set ? inst.c : inst.a);
        if (!value)
          return fail(pc, "array opcode has no element register");
        // Byte reads zero-extend to i32 and writes keep its low byte.
        if (type->elementTypeId == linked_.u8TypeId && value->kind == VmValueType::I32 &&
            value->role == RmodValueSlotRole::Ordinary)
          return true;
        Slot element{VmValueType::Handle, RmodValueSlotRole::GenericAbi, type->elementTypeId, false};
        return moveAgrees(program_, element, *value) ||
               fail(pc, "array element and register types disagree");
      }
      case Op::MOV:
      case Op::LD_LOCAL:
      case Op::ST_LOCAL:
        return move(inst, pc);

      case Op::I32_CONST: case Op::BOOL_CONST:
      case Op::I32_ADD: 
      case Op::I32_AND: case Op::I32_OR: case Op::I32_XOR:
      case Op::I32_SHL: case Op::I32_SHR: case Op::I32_EQ: case Op::I32_NE:
      case Op::STR_EQ: case Op::I32_LT: 
      case Op::BOOL_AND: case Op::BOOL_OR: 
      case Op::BOOL_NOT:
        return scalarIntoCell(inst, pc);

      case Op::STRING_CONST:
      case Op::NEW_OBJ:
        return referenceInto(inst, pc);

      case Op::LD_FIELD:
      case Op::ST_FIELD:
        return field(inst, pc);

      case Op::RET:
        return ret(inst, pc);

      case Op::CALL_WINDOW:
      case Op::CALL_IMPORT_WINDOW:
        return callWindow(inst, pc);
      case Op::CALL:
      case Op::CALL_IMPORT:
        return callResult(inst, pc);

      case Op::CALL_ADAPTED: case Op::CALL_CLOSURE_WINDOW:
        return closureCall(inst, pc);
      case Op::CALL_IFACE_WINDOW:
      case Op::CALL_VIRT_WINDOW:
        return methodWindow(inst, pc);

      default:
        return true;
    }
  }

  // spec: VM-VER-007(5): a scalar's bits are no handle, so 0 and 4 there are numbers.
  bool absentTest(const DecodedInst& inst, uint32_t pc) {
    const auto* source = reg(inst.b);
    const auto* result = reg(inst.a);
    if (!source || source->role == RmodValueSlotRole::Transport ||
        representation(linked_, *source) != Representation::Reference)
      return fail(pc, "is_absent requires a typed reference source");
    return (result && result->type == linked_.boolTypeId && result->kind == VmValueType::Bool &&
            result->role == RmodValueSlotRole::Ordinary) || fail(pc, "is_absent requires a boolean destination");
  }

  // spec: VM-VER-007(3), VM-VER-007(4)
  bool typeOperation(const DecodedInst& inst, uint32_t pc) {
    const auto* source = reg(inst.b);
    const auto* result = reg(inst.a);
    if (!source || !source->type || source->role == RmodValueSlotRole::Transport ||
        representation(linked_, *source) != Representation::Reference)
      return fail(pc, "type operation requires a typed reference source");
    if (!result || !inst.uimm || runtimeTypeKind(linked_, inst.uimm) == RuntimeTypeKind::Unknown)
      return fail(pc, "type operation requires a resolved exact type");
    if (inst.op == Op::TYPE_TEST)
      return (result->type == linked_.boolTypeId && result->kind == VmValueType::Bool &&
              result->role == RmodValueSlotRole::Ordinary) || fail(pc, "type test requires a boolean destination");
    // spec: VM-VER-014(10). Only a stamped read can have
    // a non-array target. Check its resolved cast below as usual.
    if (inst.op == Op::ARRAY_VIEW && result->role != RmodValueSlotRole::GenericAbi &&
        runtimeTypeKind(linked_, inst.uimm) != RuntimeTypeKind::Array)
      return fail(pc, "array view requires an array target");
    if (isShapeType(linked_, inst.uimm))
      return (result->role == RmodValueSlotRole::Ordinary && result->kind == VmValueType::Object &&
              result->type == linked_.objectTypeId) || fail(pc, "shape cast requires an ordinary object destination");
    // A boxed struct stays boxed. Other value targets yield the scalar payload.
    const bool scalar = isScalarType(linked_, inst.uimm);
    const auto* target = runtimeTypeDescriptor(linked_, inst.uimm);
    // A closed GenericAbi slot stores its scalar id and nullability separately.
    // Stamping a nullable scalar witness interns the boxed carrier itself.
    const bool nullableCarrier = result->role == RmodValueSlotRole::GenericAbi && result->nullable &&
        target && target->nullableScalarTypeId != 0 && target->nullableScalarTypeId == result->type;
    if ((result->type != inst.uimm && !nullableCarrier) || program_.isVoid(inst.uimm) || inst.uimm == program_.witnessType ||
        program_.tokenTypes.contains(inst.uimm) ||
        (inst.uimm < linked_.typeIsCapability.size() && linked_.typeIsCapability[inst.uimm]) ||
        result->role == RmodValueSlotRole::Transport || result->kind == VmValueType::Cap ||
        result->kind == VmValueType::TypeId ||
        representation(linked_, *result) != (scalar ? Representation::Scalar : Representation::Reference) ||
        (scalar && result->role == RmodValueSlotRole::Ordinary &&
         result->kind != scalarKindOf(linked_, inst.uimm).value_or(VmValueType::I32)))
      return fail(pc, "cast destination " + describe(linked_, *result) + " disagrees with exact target " +
                       describe(linked_, Cell{inst.uimm, false}));
    return true;
  }

  // spec: VM-VER-014(1)
  bool move(const DecodedInst& inst, uint32_t pc) {
    const Slot* destination = nullptr;
    const Slot* source = nullptr;
    if (inst.op == Op::MOV && inst.a < registers_.size() && inst.b < registers_.size()) {
      destination = &registers_[inst.a];
      source = &registers_[inst.b];
    } else if (inst.op == Op::LD_LOCAL && inst.a < registers_.size() &&
               inst.b < locals_.size()) {
      destination = &registers_[inst.a];
      source = &locals_[inst.b];
    } else if (inst.op == Op::ST_LOCAL && inst.a < locals_.size() &&
               inst.b < registers_.size()) {
      destination = &locals_[inst.a];
      source = &registers_[inst.b];
    }
    if (!destination)
      return true;
    // spec: VM-VER-017(3). A signature never proves which particular
    // environment implementation the closure carries.
    const bool assumesEnvironment = runtimeTypeKind(linked_, source->type) == RuntimeTypeKind::Function &&
        runtimeTypeKind(linked_, destination->type) == RuntimeTypeKind::Class;
    if (!assumesEnvironment && moveAgrees(program_, *destination, *source))
      return true;
    return fail(pc, lower(opName(inst.op)) + " cannot move " + describe(linked_, *source) +
                        " into " + describe(linked_, *destination) + " storage");
  }

  // spec: VM-VER-015(8) — a GenericAbi cell of a
  // reference type takes no scalar bits but the constants 0 and 4,
  // the absent references.
  bool scalarIntoCell(const DecodedInst& inst, uint32_t pc) {
    const auto* destination = reg(inst.a);
    if (destination == nullptr || destination->role != RmodValueSlotRole::GenericAbi)
      return true;
    if (representation(linked_, *destination) != Representation::Reference)
      return true;
    if (inst.op == Op::I32_CONST) {
      if (isAbsentHandle(inst.imm))
        return true;
      return fail(pc, "i32_const writes only 0 (undefined) or 4 (null) into " +
                          describe(linked_, *destination) + " storage");
    }
    return fail(pc, lower(opName(inst.op)) + " cannot write " + describe(linked_, *destination) +
                        " storage");
  }

  bool referenceInto(const DecodedInst& inst, uint32_t pc) {
    const auto* destination = reg(inst.a);
    if (destination == nullptr || destination->role == RmodValueSlotRole::Transport)
      return true;
    // spec: VM-VER-015(8) — nor a reference into a
    // GenericAbi cell of a scalar type.
    if (destination->role == RmodValueSlotRole::GenericAbi &&
        representation(linked_, *destination) == Representation::Scalar) {
      return fail(pc, lower(opName(inst.op)) + " cannot write " +
                          describe(linked_, *destination) + " storage");
    }
    if (inst.op != Op::NEW_OBJ)
      return true;
    // spec: VM-VER-016(4) — a new object's class agrees
    // with its register's exact type, as a move would (VM-VER-014(3)).
    if (referencesOverlap(program_, destination->type, inst.uimm))
      return true;
    Slot made{};
    made.kind = VmValueType::Object;
    made.type = inst.uimm;
    return fail(pc, "new_obj cannot write " + describe(linked_, made) + " into " +
                        describe(linked_, *destination) + " storage");
  }

  // spec: VM-VER-016(1) to (3)
  bool field(const DecodedInst& inst, uint32_t pc) {
    const bool load = inst.op == Op::LD_FIELD;
    const auto* base = reg(load ? inst.b : inst.a);
    const auto* value = reg(load ? inst.a : inst.c);
    const uint16_t fieldIndex = load ? inst.c : inst.b;
    if (base == nullptr || value == nullptr || base->role == RmodValueSlotRole::Transport)
      return true;
    // Only a class base names its fields; an erased, interface or union base
    // resolves against the object's own class at run time (VM-VAL-007).
    if (runtimeTypeKind(linked_, base->type) != RuntimeTypeKind::Class)
      return true;
    if (base->type >= linked_.classLayouts.size() || !linked_.classLayouts[base->type].isValid)
      return true;
    const auto& layout = linked_.classLayouts[base->type];
    const auto op = lower(opName(inst.op));
    Slot classSlot{};
    classSlot.kind = VmValueType::Object;
    classSlot.type = base->type;
    if (fieldIndex >= layout.fieldCount) {
      return fail(pc, op + " names field slot " + std::to_string(fieldIndex) + ", which " +
                          describe(linked_, classSlot) + " does not have");
    }
    auto fieldStorage =
        layout.fieldIsRef.size() > fieldIndex && layout.fieldIsRef[fieldIndex] != 0
        ? Storage::Reference
        : layout.isCapabilityField(fieldIndex) ? Storage::Capability : Storage::Scalar;
    const auto valueStorage = storageOf(linked_, *value);
    if (valueStorage == Storage::Unknown)
      return true;
    const auto fieldType = fieldTypeOf(linked_, base->type,
                                       static_cast<uint32_t>(layout.payloadSlot(fieldIndex)));
    // A type-parameter field keeps its exact type's representation in a
    // reference-flagged cell, as a GenericAbi cell does: scalar bits when the
    // class is instantiated at a scalar (VM-VER-012(5)).
    if (fieldStorage == Storage::Reference && fieldType != 0 &&
        cellRepresentation(linked_, fieldType, false) == Representation::Scalar)
      fieldStorage = Storage::Scalar;
    Slot fieldSlot{};
    fieldSlot.kind = fieldStorage == Storage::Reference ? VmValueType::Handle
        : fieldStorage == Storage::Capability          ? VmValueType::Cap
                                                       : VmValueType::I32;
    fieldSlot.type = fieldType;
    auto mismatch = [&](const std::string& what) {
      const auto subject = describe(linked_, classSlot) + "'s field slot " +
          std::to_string(fieldIndex) + " (" + what + ")";
      return fail(pc, load ? op + " cannot move " + subject + " into " +
                                 describe(linked_, *value) + " storage"
                           : op + " cannot move " + describe(linked_, *value) + " into " +
                                 subject);
    };
    if (valueStorage != fieldStorage)
      return mismatch(storageName(fieldStorage));
    if (fieldType == 0)
      return true;
    if (fieldStorage == Storage::Reference) {
      if (!referencesOverlap(program_, value->type, fieldType))
        return mismatch(describe(linked_, fieldSlot));
      return true;
    }
    if (fieldStorage != Storage::Scalar)
      return true;
    if (value->role == RmodValueSlotRole::GenericAbi) {
      if (value->type != 0 && value->type != fieldType)
        return mismatch(describe(linked_, fieldSlot));
      return true;
    }
    const auto fieldKind = scalarKindOf(linked_, fieldType);
    if (fieldKind && !(load ? kindsMove(value->kind, *fieldKind)
                            : kindsMove(*fieldKind, value->kind)))
      return mismatch(describe(linked_, fieldSlot));
    return true;
  }

  // spec: VM-VER-017(1) — a function returns its
  // declared type.
  bool ret(const DecodedInst& inst, uint32_t pc) {
    const auto* value = reg(inst.a);
    if (value == nullptr || value->role == RmodValueSlotRole::Transport)
      return true;
    const auto declared = returnOf(program_, moduleIndex_, functionIndex_);
    if (declared.type == 0 || program_.isVoid(declared.type))
      return true;
    if (moveAgrees(program_, cellSlot(declared), *value))
      return true;
    return fail(pc, "ret cannot return " + describe(linked_, *value) +
                        " from a function declared to return " + describe(linked_, declared));
  }

  bool windowSlotFits(const Slot& slot, Cell declared) const {
    if (slot.role == RmodValueSlotRole::Transport || !declared.type || !slot.type)
      return false;
    if (slot.kind == VmValueType::Cap || slot.kind == VmValueType::TypeId)
      return slot.type == declared.type;
    return moveAgrees(program_, slot, cellSlot(declared));
  }

  // The argument registers must fit both the linked contract and the receiving frame.
  // Read the provider's descriptors in place: walking a call costs only its arity.
  bool callWindow(const DecodedInst& inst, uint32_t pc) {
    std::size_t provider = moduleIndex_;
    std::size_t function = inst.a;
    if (inst.op == Op::CALL_IMPORT_WINDOW) {
      const auto& imports = linked_.modules[moduleIndex_].resolvedFuncImports;
      if (inst.a >= imports.size())
        return fail(pc, "call window has no linked target");
      provider = imports[inst.a].moduleIndex;
      function = imports[inst.a].funcIndex;
    }
    if (provider >= program_.images.size() || provider >= linked_.modules.size())
      return fail(pc, "call window has no linked provider");
    const auto& image = program_.images[provider];
    if (function >= image.functions.size() || function >= image.rmodFunctions.size())
      return fail(pc, "call window requires an ordinary callable target");
    const auto& callee = image.functions[function];
    const auto& record = image.rmodFunctions[function];
    const auto& mapping = linked_.modules[provider].rmodTypeRuntimeIds;
    auto resolve = [&](const RmodClosedTypeUse& use) {
      return Cell{use.typeIndex < mapping.size() ? mapping[use.typeIndex] : 0,
                  use.nullability == RmodNullability::Nullable};
    };
    const bool receiver = record.identity.declarationKind == RmodSymbolDeclarationKind::InstanceMethod ||
                          record.identity.declarationKind == RmodSymbolDeclarationKind::Constructor;
    if (callee.argCount != record.signature.parameters.size() + receiver ||
        static_cast<std::size_t>(inst.b) + callee.argCount > registers_.size() ||
        callee.argCount > record.frame.locals.size() || callee.argCount > callee.localTypes.size())
      return fail(pc, "call window does not fit the caller and callee frames");
    chargeLoaderWork(callee.argCount);
    for (std::size_t index = 0; index < callee.argCount; ++index) {
      const auto& argument = registers_[inst.b + index];
      const auto& local = record.frame.locals[index];
      const auto type = resolve(local.semanticType);
      const Slot formal{callee.localTypes[index], local.role, type.type, type.nullable};
      if (argument.role == RmodValueSlotRole::Transport || formal.role == RmodValueSlotRole::Transport ||
          !formal.type || !argument.type)
        return fail(pc, "call window argument requires typed storage");
      if ((argument.role == RmodValueSlotRole::Ordinary && formal.role == RmodValueSlotRole::Ordinary &&
                  argument.kind != formal.kind && !(isRefValueType(argument.kind) && isRefValueType(formal.kind))) ||
                 !moveAgrees(program_, formal, argument))
        return fail(pc, "call window argument " + std::to_string(index) + " (" + describe(linked_, argument) +
                          ") disagrees with " + callee.name + "'s local storage (" + describe(linked_, formal) + ")");

      if (receiver && index == 0) {
        const auto owner = record.identity.ownerTypeIndex;
        if (owner >= mapping.size() || !windowSlotFits(argument, {mapping[owner], false}))
          return fail(pc, "call window receiver disagrees with its method's declaring type");
      } else {
        const auto& parameter = record.signature.parameters[index - receiver];
        if (parameter.passing != RmodPassStyle::Value || !windowSlotFits(argument, resolve(parameter.type)))
          return fail(pc, "call window argument " + std::to_string(index) + " (" + describe(linked_, argument) +
                          ") disagrees with " + callee.name + "'s parameter (" + describe(linked_, resolve(parameter.type)) + ")");
      }
    }
    const auto declared = resolve(record.signature.returnType);
    if (program_.isVoid(declared.type))
      return inst.c == kNoCallResult || fail(pc, "void call window requires the no-result sentinel");
    const auto* result = reg(inst.c);
    if (!result || !windowSlotFits(*result, declared))
      return fail(pc, "call window destination " + (result ? describe(linked_, *result) : "0xffff") +
                          " disagrees with " + callee.name + "'s result (" + describe(linked_, declared) + ")");
    return true;
  }

  // spec: VM-VER-017(2) — a call's result written
  // straight into a typed r0 is its callee's declared type.
  bool callResult(const DecodedInst& inst, uint32_t pc) {
    const auto* result = reg(0);
    if (result == nullptr || result->role == RmodValueSlotRole::Transport)
      return true;
    Cell declared{};
    if (inst.op == Op::CALL) {
      declared = returnOf(program_, moduleIndex_, inst.a);
    } else if (moduleIndex_ < linked_.modules.size() &&
               inst.a < linked_.modules[moduleIndex_].resolvedFuncImports.size()) {
      const auto target = linked_.modules[moduleIndex_].resolvedFuncImports[inst.a];
      declared = returnOf(program_, target.moduleIndex, target.funcIndex);
    }
    if (declared.type == 0 || program_.isVoid(declared.type))
      return true;
    if (moveAgrees(program_, *result, cellSlot(declared)))
      return true;
    return fail(pc, lower(opName(inst.op)) + " cannot write its callee's " +
                        describe(linked_, declared) + " into " + describe(linked_, *result) +
                        " storage");
  }

  template <typename ParameterAt>
  bool indirectWindow(const DecodedInst& inst, uint32_t pc, Cell dispatch, std::size_t arity,
                      ParameterAt parameterAt, Cell result) {
    if (static_cast<std::size_t>(inst.a) + 1 + arity > registers_.size())
      return fail(pc, "indirect call window exceeds the caller frame");
    const auto& receiver = registers_[inst.a];
    if (!isRefValueType(receiver.kind) || !windowSlotFits(receiver, dispatch))
      return fail(pc, "indirect call receiver disagrees with its dispatch type");
    chargeLoaderWork(arity);
    for (std::size_t i = 0; i < arity; ++i) {
      const auto parameter = parameterAt(i);
      const auto& argument = registers_[inst.a + 1 + i];
      if (parameter.passing != RmodPassStyle::Value || !windowSlotFits(argument, parameter))
        return fail(pc, "indirect call argument " + std::to_string(i) + " (" + describe(linked_, argument) +
                            ") disagrees with its parameter (" + describe(linked_, parameter) + ")");
    }
    if (program_.isVoid(result.type))
      return inst.b == kNoCallResult || fail(pc, "void indirect call requires the no-result sentinel");
    const auto* destination = reg(inst.b);
    if (!destination || !windowSlotFits(*destination, result))
      return fail(pc, "indirect call destination disagrees with its site's result (" + describe(linked_, result) + ")");
    return true;
  }

  bool methodWindow(const DecodedInst& inst, uint32_t pc) {
    const auto& checks = fn_.interfaceCallChecks;
    const auto site = std::lower_bound(checks.begin(), checks.end(), pc,
        [](const auto& check, uint32_t target) { return check.pc < target; });
    if (site == checks.end() || site->pc != pc || site->virtualWindow != (inst.op == Op::CALL_VIRT_WINDOW))
      return fail(pc, "indirect call window has no method signature");
    const auto arity = site->parameterTypeIds.size();
    if (arity != site->parameterPassings.size() || arity != site->parameterNullabilities.size())
      return fail(pc, "indirect call window has incomplete parameter descriptors");
    auto parameterAt = [&](std::size_t index) {
      return Cell{site->parameterTypeIds[index],
                  static_cast<RmodNullability>(site->parameterNullabilities[index]) == RmodNullability::Nullable,
                  static_cast<RmodPassStyle>(site->parameterPassings[index])};
    };
    return indirectWindow(inst, pc, {site->interfaceTypeId, false}, arity, parameterAt,
        {site->returnTypeId, static_cast<RmodNullability>(site->returnNullability) == RmodNullability::Nullable});
  }

  // spec: VM-VER-019 — a closure call is held to its
  // site signature: the signature is its function type's, and a typed
  // closure or result register agrees with it.
  bool closureCall(const DecodedInst& inst, uint32_t pc) {
    const auto* site = findClosureSite(fn_, pc);
    if (site == nullptr)
      return fail(pc, "call_closure names no site signature");  // VM-VER-008(2) refused it
    const Cell function{site->functionTypeId, false};
    if (runtimeTypeKind(linked_, site->functionTypeId) != RuntimeTypeKind::Function)
      return fail(pc, "call_closure names " + describe(linked_, function) +
                          ", which is not a function type, as its site signature");
    const auto shape = program_.functionShapes.find(site->functionTypeId);
    if (shape == program_.functionShapes.end())
      return fail(pc, "closure window has no resolved function shape");
    const auto same = [&](const Cell& cell, const VmFunction::SlotType& slot) {
      return cell.type == program_.component(slot.typeId) && cell.nullable == slot.nullable;
    };
    bool matches = shape->second.parameters.size() == site->parameters.size() &&
        same(shape->second.result, site->result);
    for (std::size_t index = 0; matches && index < site->parameters.size(); ++index)
      matches = same(shape->second.parameters[index], site->parameters[index]) &&
          index < site->parameterPassings.size() &&
          shape->second.parameters[index].passing == static_cast<RmodPassStyle>(site->parameterPassings[index]);
    if (!matches)
      return fail(pc, "call_closure's site signature is not its function type " +
                          describe(linked_, function));
    if (site->parameters.size() != site->parameterPassings.size())
      return fail(pc, "closure window has incomplete parameter descriptors");
    auto parameterAt = [&](std::size_t index) {
      return Cell{program_.component(site->parameters[index].typeId), site->parameters[index].nullable,
                  static_cast<RmodPassStyle>(site->parameterPassings[index])};
    };
    return indirectWindow(inst, pc, function, site->parameters.size(), parameterAt,
        {program_.component(site->result.typeId), site->result.nullable});
  }

  const Program& program_;
  const LoadedProgram& linked_;
  std::size_t moduleIndex_;
  std::size_t functionIndex_;
  const VmFunction& fn_;
  const std::vector<Slot>& registers_;
  const std::vector<Slot>& locals_;
  std::string* outError_;
};

SlotStorage runTimeStorage(Storage storage) {
  switch (storage) {
    case Storage::Unknown: return SlotStorage::Unknown;
    case Storage::Scalar: return SlotStorage::Scalar;
    case Storage::Reference: return SlotStorage::Reference;
    case Storage::Capability: return SlotStorage::Capability;
  }
  return SlotStorage::Unknown;
}

// The exact type a stamped class records for the field at payload slot
// `slot` (header included), along its base chain, or zero. Stamped records
// resolve a field's nullability (a nullable scalar is its box's carrier), as
// a closed layout's field type index does not.
uint32_t stampedFieldTypeOf(const LoadedProgram& program, uint32_t type, uint32_t slot) {
  for (std::size_t depth = 0; depth < 64 && type != 0; ++depth) {
    if (type < program.runtimeClasses.size() && program.runtimeClasses[type].isValid) {
      for (const auto& field : program.runtimeClasses[type].fields) {
        if (field.offset == slot * sizeof(int32_t))
          return field.typeId;
      }
    }
    const auto base = baseOf(program, type);
    if (base == type)
      break;
    type = base;
  }
  return 0;
}

}  // namespace

// spec: VM-VER-014(1), VM-VER-016(1),
// VM-VER-017(1)
bool checkRegisterMoves(const std::vector<ModuleImage>& images,
                        const LoadedProgram& program,
                        std::string* outError) {
  const Program linked(images, program);
  std::vector<Slot> registers;
  std::vector<Slot> locals;
  for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    const auto& image = images[moduleIndex];
    for (std::size_t functionIndex = 0; functionIndex < image.functions.size();
         ++functionIndex) {
      if (!slotsOf(image, program, moduleIndex, functionIndex, registers, locals))
        continue;
      if (!FunctionCheck(linked, moduleIndex, functionIndex, registers, locals, outError).run())
        return false;
    }
  }
  return true;
}

// spec: VM-VAL-009, VM-EXEC-017
void prepareRunTimeSlotChecks(std::vector<ModuleImage>& images, LoadedProgram& program) {
  struct FrameStorage {
    std::vector<uint8_t> registers;
    std::vector<uint8_t> locals;
    std::vector<uint32_t> elements;
  };
  std::vector<std::vector<FrameStorage>> storages(images.size());
  std::vector<std::vector<uint8_t>> fieldStorages(program.classLayouts.size());
  std::vector<uint64_t> agreements;
  std::map<uint64_t, LoadedProgram::ClosurePlan> plans;
  {
    const Program linked(images, program);
    std::vector<Slot> registers;
    std::vector<Slot> locals;
    for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
      const auto& image = images[moduleIndex];
      storages[moduleIndex].resize(image.functions.size());
      for (std::size_t functionIndex = 0; functionIndex < image.functions.size();
           ++functionIndex) {
        const auto& fn = image.functions[functionIndex];
        if (fn.regTypes.size() != fn.regCount)
          continue;
        if (!slotsOf(image, program, moduleIndex, functionIndex, registers, locals)) {
          // No exact types: each slot by its declared kind and role alone.
          registers.assign(fn.regCount, Slot{});
          for (std::size_t index = 0; index < fn.regCount; ++index) {
            registers[index].kind = fn.regTypes[index];
            if (index < fn.regRoles.size())
              registers[index].role = fn.regRoles[index];
          }
          locals.assign(fn.localCount, Slot{});
          const bool localKinds = fn.localTypes.size() == fn.localCount;
          for (std::size_t index = 0; index < fn.localCount; ++index) {
            if (localKinds)
              locals[index].kind = fn.localTypes[index];
            if (index < fn.localRoles.size() || !localKinds)
              locals[index].role = localKinds ? fn.localRoles[index] : RmodValueSlotRole::Transport;
          }
        }
        auto& [regStorage, localStorage, elements] = storages[moduleIndex][functionIndex];
        // spec: VM-LAYOUT-011(5). Use the closed descriptor after stamping.
        for (const auto& slot : registers) {
          regStorage.push_back(static_cast<uint8_t>(runTimeStorage(storageOf(program, slot))));
          const auto* type = runtimeTypeDescriptor(program, slot.type);
          if (type && type->kind == RuntimeTypeKind::Array) {
            if (elements.empty()) elements.resize(fn.regCount);
            elements[regStorage.size() - 1] = type->elementTypeId;
          }
        }
        for (const auto& slot : locals)
          localStorage.push_back(static_cast<uint8_t>(runTimeStorage(storageOf(program, slot))));
      }
    }

    // Each payload slot of each class: a capability, a reference, or a
    // scalar; a reference-flagged slot holds a scalar's bits where its
    // stamped field's exact type is a scalar (VM-VER-016(2)).
    for (std::size_t type = 0; type < program.classLayouts.size(); ++type) {
      const auto& layout = program.classLayouts[type];
      if (!layout.isValid)
        continue;
      auto& slots = fieldStorages[type];
      slots.resize(layout.fieldCount, static_cast<uint8_t>(SlotStorage::Scalar));
      for (uint16_t field = 0; field < layout.fieldCount; ++field) {
        if (layout.isCapabilityField(field)) {
          slots[field] = static_cast<uint8_t>(SlotStorage::Capability);
        } else if (field < layout.fieldIsRef.size() && layout.fieldIsRef[field] != 0) {
          const auto exact = stampedFieldTypeOf(program, static_cast<uint32_t>(type),
                                                static_cast<uint32_t>(layout.payloadSlot(field)));
          slots[field] = static_cast<uint8_t>(
              exact != 0 && cellRepresentation(program, exact, false) == Representation::Scalar
                  ? SlotStorage::Scalar
                  : SlotStorage::Reference);
        }
      }
    }

    // Every function type, a site's, a type test's or a promotion's, against
    // every closure's exposed function type: the pairs where the closure is
    // callable through it.
    // A pair whose shapes are unknown is not one: only the same type is.
    std::vector<uint32_t> functionTypes;
    for (std::size_t type = 0; type < program.runtimeTypeKinds.size(); ++type) {
      if (program.runtimeTypeKinds[type] == RuntimeTypeKind::Function)
        functionTypes.push_back(static_cast<uint32_t>(type));
    }
    std::vector<uint32_t> exposedTypes;
    for (const auto exposed : program.closureExposedTypeIds) {
      if (exposed != 0)
        exposedTypes.push_back(exposed);
    }
    std::sort(exposedTypes.begin(), exposedTypes.end());
    exposedTypes.erase(std::unique(exposedTypes.begin(), exposedTypes.end()), exposedTypes.end());
    for (const auto function : functionTypes) {
      // Every pair is tried, so the pairs draw on the load's work allowance:
      // a module of many function types and many closures is refused before
      // their product is costly (VM-LOAD-019(3)).
      chargeLoaderWork(exposedTypes.size());
      for (const auto exposed : exposedTypes) {
        if (function == exposed || callableThrough(linked, exposed, function, 0) != Callable::Yes)
          continue;
        const auto key = (static_cast<uint64_t>(function) << 32) | exposed;
        agreements.push_back(key);
        const auto& site = linked.functionShapes.at(function);
        const auto& closure = linked.functionShapes.at(exposed);
        chargeLoaderWork(closure.parameters.size());
        LoadedProgram::ClosurePlan plan;
        const auto supplied = std::min(closure.parameters.size(), site.parameters.size());
        plan.omitted = static_cast<uint16_t>(closure.parameters.size() - supplied);
        for (size_t i = 0; i < supplied; ++i) {
          const auto conversion = conversionAtCall(program, site.parameters[i], closure.parameters[i]);
          if (conversion.type)
            plan.inputs.push_back({static_cast<uint16_t>(i + 1), conversion});
        }
        plan.result = conversionAtCall(program, closure.result, site.result);
        if (plan.omitted || !plan.inputs.empty() || plan.result.type)
          plans.emplace(key, std::move(plan));
      }
    }
    std::sort(agreements.begin(), agreements.end());
  }

  for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    auto& functions = images[moduleIndex].functions;
    for (std::size_t functionIndex = 0; functionIndex < functions.size(); ++functionIndex) {
      auto& fn = functions[functionIndex];
      auto& [regStorage, localStorage, elements] = storages[moduleIndex][functionIndex];
      fn.arrayElements = std::move(elements);
      fn.regValueStorage = std::move(regStorage);
      fn.localValueStorage = std::move(localStorage);
      // The loader's copy of each site signature has been checked; execution
      // reads only the function type.
      for (auto& site : fn.closureSites) {
        site.parameters.clear();
        site.parameters.shrink_to_fit();
        site.parameterPassings.clear();
        site.parameterPassings.shrink_to_fit();
      }
    }
  }
  for (std::size_t type = 0; type < fieldStorages.size(); ++type)
    program.classLayouts[type].fieldStorage = std::move(fieldStorages[type]);
  program.closureCallAgreements = std::move(agreements);
  program.closurePlans = std::move(plans);
}

}  // namespace caldril::vm
