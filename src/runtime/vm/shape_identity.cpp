// Program-wide shape identities. See the header.

#include "runtime/vm/shape_identity.h"

#include <algorithm>
#include <iterator>
#include <set>

namespace caldril::vm {

ShapeCarrier shapeCarrier(const ModuleImage& image, const RmodClosedTypeUse& use) {
  if (use.typeIndex >= image.rmodTypes.size())
    return ShapeCarrier::Object;
  const auto& type = image.rmodTypes[use.typeIndex];
  // A string choice's runtime form is `string` (RMOD-IDENTITY-003(4)).
  if (type.kind == RmodTypeKind::StringChoice)
    return use.nullability == RmodNullability::Nullable ? ShapeCarrier::Object : ShapeCarrier::String;
  if (type.kind != RmodTypeKind::BuiltIn)
    return ShapeCarrier::Object;
  if (type.builtInKind == RmodBuiltInType::Void)
    return ShapeCarrier::Void;
  if (use.nullability == RmodNullability::Nullable)
    return ShapeCarrier::Object;
  switch (type.builtInKind) {
    case RmodBuiltInType::Boolean: return ShapeCarrier::Bool;
    case RmodBuiltInType::Int32: return ShapeCarrier::I32;
    case RmodBuiltInType::UInt8: return ShapeCarrier::U8;
    case RmodBuiltInType::Float32: return ShapeCarrier::F32;
    case RmodBuiltInType::Int64: return ShapeCarrier::I64;
    case RmodBuiltInType::Float64: return ShapeCarrier::F64;
    case RmodBuiltInType::String: return ShapeCarrier::String;
    default: return ShapeCarrier::Object;
  }
}

RmodBuiltInType shapeCarrierBuiltIn(ShapeCarrier carrier) {
  switch (carrier) {
    case ShapeCarrier::Bool: return RmodBuiltInType::Boolean;
    case ShapeCarrier::I32: return RmodBuiltInType::Int32;
    case ShapeCarrier::U8: return RmodBuiltInType::UInt8;
    case ShapeCarrier::F32: return RmodBuiltInType::Float32;
    case ShapeCarrier::I64: return RmodBuiltInType::Int64;
    case ShapeCarrier::F64: return RmodBuiltInType::Float64;
    case ShapeCarrier::String: return RmodBuiltInType::String;
    case ShapeCarrier::Void: return RmodBuiltInType::Void;
    case ShapeCarrier::Object: return RmodBuiltInType::Object;
  }
  return RmodBuiltInType::Object;
}

const char* shapeCarrierText(ShapeCarrier carrier) {
  switch (carrier) {
    case ShapeCarrier::Bool: return "bool";
    case ShapeCarrier::I32: return "i32";
    case ShapeCarrier::U8: return "u8";
    case ShapeCarrier::F32: return "f32";
    case ShapeCarrier::I64: return "i64";
    case ShapeCarrier::F64: return "f64";
    case ShapeCarrier::String: return "string";
    case ShapeCarrier::Void: return "void";
    case ShapeCarrier::Object: return "object?";
  }
  return "object?";
}

const std::string& wellKnownSymbolName(uint32_t id) {
  static const std::string names[] = {"", "iterator", "asyncIterator", "dispose", "asyncDispose"};
  return id < std::size(names) ? names[id] : names[0];
}

const std::string& shapeKeyText(const ModuleImage& image, const RmodTypeRecord::ShapeMember& member) {
  static const std::string empty;
  if (member.keyKind == MemberKeyKind::WellKnownSymbol)
    return wellKnownSymbolName(member.nameSid);
  return member.nameSid < image.stringPool.size() ? image.stringPool[member.nameSid] : empty;
}

namespace {

bool isMethod(const RmodTypeRecord::ShapeMember& member) {
  return member.kind == RmodShapeMemberKind::Method;
}

bool isOptional(const RmodTypeRecord::ShapeMember& member) {
  return (member.flags & kRmodShapeOptional) != 0;
}

// An optional property's carrier is always `object?`: absence is null.
ShapeCarrier memberCarrier(const ModuleImage& image, const RmodTypeRecord::ShapeMember& member) {
  return !isMethod(member) && isOptional(member) ? ShapeCarrier::Object
                                                 : shapeCarrier(image, member.type);
}

}  // namespace

std::vector<ShapeSlot> shapeSlots(const ModuleImage& image, const RmodTypeRecord& shape) {
  std::vector<ShapeSlot> slots;
  for (const auto& member : shape.shapeMembers) {
    const auto carrier = memberCarrier(image, member);
    if (!isMethod(member)) {
      slots.push_back(ShapeSlot{{}, carrier});
      slots.push_back(ShapeSlot{{carrier}, ShapeCarrier::Void});
      continue;
    }
    if (isOptional(member))
      slots.push_back(ShapeSlot{{}, ShapeCarrier::Bool});
    ShapeSlot call;
    for (const auto& parameter : member.parameters)
      call.parameters.push_back(shapeCarrier(image, parameter));
    call.result = carrier;
    slots.push_back(std::move(call));
  }
  return slots;
}

std::string shapeRuntimeForm(const ModuleImage& image, const RmodTypeRecord& shape) {
  std::string form = "{";
  for (std::size_t index = 0; index < shape.shapeMembers.size(); ++index) {
    const auto& member = shape.shapeMembers[index];
    const auto& name = shapeKeyText(image, member);
    if (index != 0)
      form += ";";
    // VM-LOAD-016(1). A string key starts with a decimal length.
    if (member.keyKind == MemberKeyKind::SymbolDeclaration)
      form += "S";
    else if (member.keyKind == MemberKeyKind::WellKnownSymbol)
      form += "W";
    form += std::to_string(name.size());
    form += ":";
    form += name;
    if (!isMethod(member)) {
      form += "=";
      form += shapeCarrierText(memberCarrier(image, member));
      continue;
    }
    if (isOptional(member))
      form += "?";
    form += "(";
    for (std::size_t p = 0; p < member.parameters.size(); ++p) {
      if (p != 0)
        form += ",";
      form += shapeCarrierText(shapeCarrier(image, member.parameters[p]));
    }
    form += ")";
    form += shapeCarrierText(memberCarrier(image, member));
  }
  form += "}";
  return form;
}

std::string shapeDisplayName(const ModuleImage& image, const RmodTypeRecord& shape) {
  std::string name = "{";
  for (std::size_t index = 0; index < shape.shapeMembers.size() && name.size() <= 256; ++index) {
    const auto& member = shape.shapeMembers[index];
    if (index != 0)
      name += "; ";
    name += shapeKeyText(image, member);
    if (!isMethod(member)) {
      name += ": ";
      name += shapeCarrierText(memberCarrier(image, member));
      continue;
    }
    if (isOptional(member))
      name += "?";
    name += "(";
    for (std::size_t p = 0; p < member.parameters.size(); ++p) {
      if (p != 0)
        name += ", ";
      name += shapeCarrierText(shapeCarrier(image, member.parameters[p]));
    }
    name += "): ";
    name += shapeCarrierText(memberCarrier(image, member));
  }
  name += "}";
  if (name.size() > 256)
    name.resize(256);
  return name;
}

namespace {

bool isShapeIndex(const ModuleImage& image, uint32_t typeIndex) {
  return typeIndex < image.rmodTypes.size() &&
      image.rmodTypes[typeIndex].kind == RmodTypeKind::Shape;
}

bool isShapeReference(const ModuleImage& image, const RmodTypeReference& reference) {
  return reference.kind == RmodTypeReferenceKind::Closed &&
      isShapeIndex(image, reference.closedType.typeIndex);
}

bool signatureNamesShape(const ModuleImage& image, const RmodFunctionSignature& signature) {
  if (isShapeIndex(image, signature.returnType.typeIndex))
    return true;
  for (const auto& parameter : signature.parameters) {
    if (isShapeIndex(image, parameter.type.typeIndex))
      return true;
  }
  return false;
}

bool contractSignatureNamesShape(const ModuleImage& image, const RmodContractSignature& signature) {
  if (isShapeReference(image, signature.returnType))
    return true;
  for (const auto& parameter : signature.parameters) {
    if (isShapeReference(image, parameter.type))
      return true;
  }
  return false;
}

}  // namespace

// spec: VM-LOAD-016(3)
bool validateShapePositions(const ModuleImage& image, std::string* outError) {
  if (image.rmodExportedTypes.empty() && std::none_of(image.rmodTypes.begin(), image.rmodTypes.end(), [](const RmodTypeRecord& type) {
        return type.kind == RmodTypeKind::Shape;
      }))
    return true;
  auto refuse = [&] {
    if (outError)
      *outError = "vm.load: a shape is not a storage type";
    return false;
  };
  // VM-LOAD-016(1). An imported declaration goes through the token contract's
  // kind check at link time. A service or provision cannot explain a symbol key.
  std::set<std::string> declarations;
  const auto add = [&](const RmodSymbolIdentity& id) {
    std::string key;
    const auto atom = [&](uint32_t sid) {
      if (sid >= image.stringPool.size())
        return false;
      const auto& value = image.stringPool[sid];
      key += std::to_string(value.size()) + ":" + value;
      return true;
    };
    if (id.ownerKind != RmodFunctionOwnerKind::Namespace || id.declaredGenericArity != 0 ||
        !atom(id.ownerModuleSid))
      return false;
    for (auto sid : id.namespacePath)
      if (!atom(sid)) return false;
    return atom(id.nameSid) && declarations.insert(key).second;
  };
  const auto invalidKey = [&] {
    if (outError) *outError = "vm.load: invalid symbol member key declaration";
    return false;
  };
  for (const auto& token : image.rmodTokens)
    if (token.kind == RmodTokenKind::SymbolDeclaration && !add(token.identity)) return invalidKey();
  for (const auto& import : image.rmodImports)
    if (import.kind == RmodImportKind::Token && import.expectedTokenKind == RmodTokenKind::SymbolDeclaration &&
        !add(import.target)) return invalidKey();
  const auto explained = [&](std::optional<uint32_t> key) {
    return !key || (*key < image.stringPool.size() && declarations.contains(image.stringPool[*key]));
  };
  for (const auto& type : image.rmodExportedTypes) {
    std::set<std::string> keys;
    std::set<uint32_t> wellKnownKeys;
    const auto valid = [&](std::optional<uint32_t> sid, std::optional<uint32_t> wellKnown) {
      if (wellKnown)
        return !sid && !wellKnownSymbolName(*wellKnown).empty() && wellKnownKeys.insert(*wellKnown).second;
      return explained(sid) && (!sid || keys.insert(image.stringPool[*sid]).second);
    };
    for (const auto& field : type.fields)
      if (!valid(field.symbolKeySid, field.wellKnownKey)) return invalidKey();
    for (const auto& method : type.methods)
      if (!valid(method.symbolKeySid, method.wellKnownKey)) return invalidKey();
  }
  for (const auto& type : image.rmodTypes)
    for (const auto& member : type.shapeMembers)
      if (member.keyKind > MemberKeyKind::WellKnownSymbol ||
          (member.keyKind == MemberKeyKind::WellKnownSymbol && wellKnownSymbolName(member.nameSid).empty()) ||
          (member.keyKind == MemberKeyKind::SymbolDeclaration &&
           (member.nameSid >= image.stringPool.size() || !declarations.contains(image.stringPool[member.nameSid]))))
        return invalidKey();
  for (const auto& function : image.rmodFunctions) {
    if (signatureNamesShape(image, function.signature))
      return refuse();
    for (const auto& slot : function.frame.registers)
      if (isShapeIndex(image, slot.semanticType.typeIndex))
        return refuse();
    for (const auto& slot : function.frame.locals)
      if (isShapeIndex(image, slot.semanticType.typeIndex))
        return refuse();
  }
  for (const auto& templ : image.rmodTemplates) {
    if (contractSignatureNamesShape(image, templ.signature))
      return refuse();
    for (const auto& slot : templ.body.frame.registers)
      if (isShapeReference(image, slot.semanticType))
        return refuse();
    for (const auto& slot : templ.body.frame.locals)
      if (isShapeReference(image, slot.semanticType))
        return refuse();
  }
  for (const auto& layout : image.rmodTypeLayouts) {
    if (isShapeIndex(image, layout.typeIndex))
      return refuse();
    for (const auto& field : layout.fields)
      if (field.typeIndex != kRmodNoFieldType && isShapeIndex(image, field.typeIndex))
        return refuse();
  }
  for (const auto& dispatch : image.rmodDispatchTables) {
    if (isShapeIndex(image, dispatch.classTypeIndex) ||
        (dispatch.baseTypeIndex && isShapeIndex(image, *dispatch.baseTypeIndex)))
      return refuse();
    for (const auto& signature : dispatch.vtableSignatures)
      if (signatureNamesShape(image, signature))
        return refuse();
    for (const auto& interfaceDispatch : dispatch.interfaces)
      for (const auto& signature : interfaceDispatch.signatures)
        if (signatureNamesShape(image, signature))
          return refuse();
  }
  for (const auto& templ : image.rmodTypeTemplates) {
    if (isShapeIndex(image, templ.identityTypeIndex) ||
        (templ.baseType && isShapeReference(image, *templ.baseType)))
      return refuse();
    for (const auto& base : templ.baseInterfaces)
      if (isShapeReference(image, base))
        return refuse();
    for (const auto& field : templ.layout.fields)
      if (isShapeReference(image, field.type))
        return refuse();
    for (const auto& entry : templ.vtable)
      if (contractSignatureNamesShape(image, entry.signature))
        return refuse();
    for (const auto& entry : templ.interfaceDispatch)
      for (const auto& signature : entry.signatures)
        if (contractSignatureNamesShape(image, signature))
          return refuse();
    for (const auto& method : templ.methods)
      if (contractSignatureNamesShape(image, method.signature))
        return refuse();
    for (const auto& member : templ.members)
      if (contractSignatureNamesShape(image, member.signature))
        return refuse();
  }
  for (const auto& request : image.rmodInstantiations)
    for (const auto& argument : request.typeArguments)
      if (isShapeReference(image, argument))
        return refuse();
  for (const auto& closure : image.rmodClosures)
    if (isShapeIndex(image, closure.environmentTypeIndex))
      return refuse();
  for (const auto& import : image.rmodImports) {
    if (import.kind == RmodImportKind::Type && isShapeIndex(image, import.expectedTypeIndex))
      return refuse();
    if (import.kind == RmodImportKind::Native && isShapeReference(image, import.native.interfaceType))
      return refuse();
  }
  for (const auto& [typeIndex, bases] : image.rmodNativeInterfaceBases) {
    if (isShapeIndex(image, typeIndex))
      return refuse();
    for (const auto base : bases)
      if (isShapeIndex(image, base))
        return refuse();
  }
  for (const auto& native : image.rmodNativeTypes)
    if (isShapeIndex(image, native.typeIndex))
      return refuse();
  for (const auto& exported : image.rmodExportedTypes) {
    if (isShapeIndex(image, exported.nominalTypeIndex))
      return refuse();
    if (exported.kind == RmodExportedTypeKind::Interface)
      for (const auto& base : exported.interfaces)
        if (isShapeReference(image, base))
          return refuse();
  }
  for (const auto& witness : image.interfaceConformances)
    if (isShapeIndex(image, witness.interfaceType) || isShapeIndex(image, witness.classType))
      return refuse();
  return true;
}

}  // namespace caldril::vm
