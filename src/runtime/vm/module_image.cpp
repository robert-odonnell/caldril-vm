// Module Image Loading and Linking
//
// This file implements the loading and linking of ModuleImage structures.
// A ModuleImage represents a compiled module with all its functions, types,
// imports, and exports ready for VM execution. The loader resolves inter-module
// references by matching imports to exports across modules.

#include "runtime/vm/work_meter.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/template_checks.h"
#include "runtime/vm/error_codes.h"
#include "runtime/vm/module_initialization.h"
#include "runtime/vm/closure_call_sites.h"
#include "runtime/vm/interface_call_sites.h"
#include "runtime/vm/register_moves.h"
#include "runtime/vm/shape_identity.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/vm_decode.h"
#include "runtime/vm/vm_traps.h"
#include "runtime/vm/rmod_type_operands.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/load_details.h"

#include <algorithm>
#include <array>
#include <bit>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace caldril::vm {

// CONTRACT-HOST-004(8): labels are copied as supplied and escaped for text.
std::string moduleOriginSuffix(std::string_view origin, std::string_view label) {
  return origin.empty() ? std::string{} :
      " [" + std::string(label) + " '" + fixedTrapText(origin, kTrapMessageLimit) + "']";
}

namespace {

// A built-in held in a register as itself; a nullable one is held in its box.
bool isRmodScalar(RmodBuiltInType type) {
  return type == RmodBuiltInType::Boolean || type == RmodBuiltInType::Int32 ||
      type == RmodBuiltInType::UInt8 || type == RmodBuiltInType::Float32 ||
      type == RmodBuiltInType::Int64 || type == RmodBuiltInType::Float64;
}

// Helper function to set an error message and return false
bool setError(std::string* outError, std::string message) {
  if (outError)
    *outError = std::move(message);
  return false;
}

// Look up a string in the module's string pool by index.
// Returns true if the index is valid and outputs the string view.
bool stringViewFor(const ModuleImage& image, uint32_t sid, std::string_view& out) {
  if (sid >= image.stringPool.size())
    return false;
  out = image.stringPool[sid];
  return true;
}

// Merge class layouts from a source vector into a destination vector.
// Only copies layouts that are valid and not already present in the destination.
// This is used to aggregate type layouts from all modules into the program.
bool mergeLayouts(std::vector<VmModule::VmClassLayout>& dest,
                  const std::vector<VmModule::VmClassLayout>& src,
                  std::size_t moduleIndex,
                  std::string* outError) {
  if (dest.size() < src.size())
    dest.resize(src.size());
  for (std::size_t i = 0; i < src.size(); ++i) {
    if (!src[i].isValid)
      continue;
    if (!dest[i].isValid) {
      dest[i] = src[i];
      continue;
    }
    const auto& dst = dest[i];
    const auto& cur = src[i];
    if (dst.headerSlots != cur.headerSlots ||
        dst.fieldCount != cur.fieldCount ||
        dst.fieldIsRef != cur.fieldIsRef ||
        dst.isCell != cur.isCell) {
      return setError(outError, "vm.load: class layout mismatch for type t#" +
                                   std::to_string(i) + " (module " +
                                   std::to_string(moduleIndex) + ")");
    }
  }

  return true;
}
// Merge type reference flags from a source vector into a destination vector.
// Marks types as reference types if they are reference types in any module.
// A type is a reference type if it contains GC-managed objects like strings or arrays.
void mergeTypeRefs(std::vector<uint8_t>& dest, const std::vector<uint8_t>& src) {
  if (dest.size() < src.size())
    dest.resize(src.size(), 0);
  for (std::size_t i = 0; i < src.size(); ++i) {
    if (src[i])
      dest[i] = 1;
  }
}

bool vtableMatches(const ClassVtables& dest, const ModuleClassVtable& src,
                   std::size_t moduleIndex, std::size_t typeIndex,
                   std::string* outError) {
  if (dest.baseTypeId != src.baseTypeId) {
    return setError(outError, "vm.load: vtable base type mismatch for type t#" +
                                 std::to_string(typeIndex) + " (module " +
                                 std::to_string(moduleIndex) + ")");
  }
  if (dest.vtable.size() != src.methods.size()) {
    return setError(outError, "vm.load: vtable size mismatch for type t#" +
                                 std::to_string(typeIndex) + " (module " +
                                 std::to_string(moduleIndex) + ")");
  }
  for (std::size_t i = 0; i < src.methods.size(); ++i) {
    if (dest.vtable[i].funcIndex != src.methods[i]) {
      return setError(outError, "vm.load: vtable entry mismatch for type t#" +
                                   std::to_string(typeIndex) + " (module " +
                                   std::to_string(moduleIndex) + ")");
    }
  }
  return true;
}

bool validateItableRanges(const ModuleClassItable& itable,
                          std::size_t moduleIndex,
                          std::size_t typeIndex,
                          std::string* outError) {
  for (const auto& entry : itable.entries) {
    const auto start = static_cast<std::size_t>(entry.methodStart);
    const auto count = static_cast<std::size_t>(entry.methodCount);
    if (start > itable.methods.size() || count > itable.methods.size() - start) {
      return setError(outError, "vm.load: itable range out of bounds for type t#" +
                                   std::to_string(typeIndex) + " (module " +
                                   std::to_string(moduleIndex) + ")");
    }
  }
  return true;
}

bool itableMatches(const ClassVtables& dest, const ModuleClassItable& src,
                   std::size_t moduleIndex, std::size_t typeIndex,
                   std::string* outError) {
  if (dest.itableOffsets.size() != src.entries.size()) {
    return setError(outError, "vm.load: itable entry count mismatch for type t#" +
                                 std::to_string(typeIndex) + " (module " +
                                 std::to_string(moduleIndex) + ")");
  }
  std::size_t totalMethods = 0;
  for (const auto& entry : src.entries)
    totalMethods += static_cast<std::size_t>(entry.methodCount);
  if (dest.itableMethods.size() != totalMethods) {
    return setError(outError, "vm.load: itable method count mismatch for type t#" +
                                 std::to_string(typeIndex) + " (module " +
                                 std::to_string(moduleIndex) + ")");
  }
  std::size_t cursor = 0;
  for (std::size_t i = 0; i < src.entries.size(); ++i) {
    const auto& entry = src.entries[i];
    const auto& destEntry = dest.itableOffsets[i];
    const auto count = static_cast<std::size_t>(entry.methodCount);
    if (destEntry.ifaceTypeId != entry.ifaceTypeId ||
        destEntry.methodCount != entry.methodCount ||
        destEntry.itableIndex != static_cast<uint32_t>(cursor)) {
      return setError(outError, "vm.load: itable entry mismatch for type t#" +
                                   std::to_string(typeIndex) + " (module " +
                                   std::to_string(moduleIndex) + ")");
    }
    for (std::size_t m = 0; m < count; ++m) {
      const auto idx = static_cast<std::size_t>(entry.methodStart) + m;
      if (dest.itableMethods[cursor + m].funcIndex != src.methods[idx]) {
        return setError(outError, "vm.load: itable method mismatch for type t#" +
                                     std::to_string(typeIndex) + " (module " +
                                     std::to_string(moduleIndex) + ")");
      }
    }
    cursor += count;
  }
  return true;
}

bool writeU16(std::vector<uint8_t>& code, uint32_t offset, uint16_t value) {
  // Compared without adding to the offset, which would wrap at its top.
  if (code.size() < 2 || offset > code.size() - 2)
    return false;
  code[offset] = static_cast<uint8_t>(value & 0xFF);
  code[offset + 1] = static_cast<uint8_t>((value >> 8) & 0xFF);
  return true;
}

bool writeU32(std::vector<uint8_t>& code, uint32_t offset, uint32_t value) {
  // Compared without adding to the offset, which would wrap at its top.
  if (code.size() < 4 || offset > code.size() - 4)
    return false;
  code[offset] = static_cast<uint8_t>(value & 0xFF);
  code[offset + 1] = static_cast<uint8_t>((value >> 8) & 0xFF);
  code[offset + 2] = static_cast<uint8_t>((value >> 16) & 0xFF);
  code[offset + 3] = static_cast<uint8_t>((value >> 24) & 0xFF);
  return true;
}

uint32_t readU32(const std::vector<uint8_t>& code, uint32_t offset) {
  return static_cast<uint32_t>(code[offset]) |
      (static_cast<uint32_t>(code[offset + 1]) << 8) |
      (static_cast<uint32_t>(code[offset + 2]) << 16) |
      (static_cast<uint32_t>(code[offset + 3]) << 24);
}

// spec: VM-GEN-001(1), VM-GEN-001(2), VM-GEN-007(1) — a closed argument includes the use's
// nullability. Nullable and non-null references can share a runtime type ID.
struct ResolvedTypeArgument {
  uint32_t typeId;
  RmodNullability nullability;

  bool operator==(const ResolvedTypeArgument&) const = default;
};
using ResolvedTypeArguments = std::vector<ResolvedTypeArgument>;

struct InstantiationKey {
  uint32_t templateId = 0;
  ResolvedTypeArguments typeArgs;

  bool operator==(const InstantiationKey& other) const {
    return templateId == other.templateId && typeArgs == other.typeArgs;
  }
};

struct InstantiationKeyHash {
  std::size_t operator()(const InstantiationKey& key) const noexcept {
    std::size_t h = std::hash<uint32_t>{}(key.templateId);
    for (const auto arg : key.typeArgs) {
      h ^= std::hash<uint32_t>{}(arg.typeId) + 0x9e3779b9 + (h << 6) + (h >> 2);
      h ^= static_cast<uint8_t>(arg.nullability) + (h << 6) + (h >> 2);
    }
    return h;
  }
};

class RequestChainScope {
public:
  RequestChainScope(std::vector<std::string>& requestChain, std::string frame)
      : requestChain(requestChain) {
    requestChain.push_back(std::move(frame));
  }

  RequestChainScope(const RequestChainScope&) = delete;
  RequestChainScope& operator=(const RequestChainScope&) = delete;

  ~RequestChainScope() {
    requestChain.pop_back();
  }

private:
  std::vector<std::string>& requestChain;
};

void reserveKnownRuntimeTypeSlots(const std::vector<ModuleImage>& images,
                                  LoadedProgram& program) {
  auto typeCount = std::max(
      {program.classLayouts.size(), program.typeIsRef.size(),
       program.classVtables.size(), program.runtimeTypeKinds.size(),
       program.runtimeTypes.size(), program.runtimeInterfaces.size(),
       program.classFields.size(),
       program.runtimeClasses.size(),
       program.valueLayouts.size(),
       program.closureFuncs.size(), program.closureExposedTypeIds.size(),
       static_cast<std::size_t>(1)});
  auto includeType = [&](uint32_t typeId) {
    if (typeId != 0) {
      typeCount = std::max(
          typeCount, static_cast<std::size_t>(typeId) + 1u);
    }
  };
  includeType(program.i32TypeId);
  includeType(program.objectTypeId);
  includeType(program.stringTypeId);
  includeType(program.handleTypeId);

  for (const auto& image : images) {
    includeType(image.i32TypeId);
    typeCount = std::max(
        {typeCount, image.classLayouts.size(), image.typeIsRef.size(),
         image.classVtables.size(), image.classItables.size()});
    for (const auto typeId : image.funcSigArgTypes)
      includeType(typeId);
    for (const auto& signature : image.funcSigs)
      includeType(signature.returnTypeId);
    for (const auto& import : image.imports)
      includeType(import.typeId);
    for (const auto& token : image.tokens)
      includeType(token.serviceTypeId);
    for (const auto& closure : image.closures)
      includeType(closure.typeId);
    for (const auto& interfaceType : image.interfaces)
      includeType(interfaceType.typeId);
  }

  program.classLayouts.resize(typeCount);
  program.typeIsRef.resize(typeCount, 0);
}

bool rmodIdentityEqual(const RmodSymbolIdentity& left,
                            const RmodSymbolIdentity& right) {
  return left.ownerKind == right.ownerKind &&
      left.ownerModuleSid == right.ownerModuleSid &&
      left.namespacePath == right.namespacePath &&
      left.ownerTypeIndex == right.ownerTypeIndex &&
      left.nameSid == right.nameSid &&
      left.declarationKind == right.declarationKind &&
      left.declaredGenericArity == right.declaredGenericArity;
}

bool rmodTypeReferenceEqual(const RmodTypeReference& left,
                                 const RmodTypeReference& right) {
  if (left.kind != right.kind)
    return false;
  switch (left.kind) {
    case RmodTypeReferenceKind::Closed:
      return left.closedType.typeIndex == right.closedType.typeIndex &&
          left.closedType.nullability == right.closedType.nullability;
    case RmodTypeReferenceKind::GenericParameter:
      return left.genericOwner == right.genericOwner &&
          left.genericOrdinal == right.genericOrdinal &&
          left.nullability == right.nullability;
    case RmodTypeReferenceKind::Constructed:
      if (left.definitionTypeIndex != right.definitionTypeIndex ||
          left.nullability != right.nullability)
        return false;
      break;
    case RmodTypeReferenceKind::Array:
      if (left.nullability != right.nullability)
        return false;
      break;
    case RmodTypeReferenceKind::Function:
      if (left.nullability != right.nullability ||
          left.parameterPassings != right.parameterPassings ||
          left.parameterMutabilities != right.parameterMutabilities)
        return false;
      break;
  }
  return left.components.size() == right.components.size() &&
      std::equal(
          left.components.begin(),
          left.components.end(),
          right.components.begin(),
          rmodTypeReferenceEqual);
}

bool rmodContractSignatureEqual(const RmodContractSignature& left,
                                     const RmodContractSignature& right) {
  if (!rmodTypeReferenceEqual(left.returnType, right.returnType) ||
      left.parameters.size() != right.parameters.size()) {
    return false;
  }
  for (std::size_t index = 0; index < left.parameters.size(); ++index) {
    const auto& leftParameter = left.parameters[index];
    const auto& rightParameter = right.parameters[index];
    if (leftParameter.passing != rightParameter.passing ||
        leftParameter.mutability != rightParameter.mutability ||
        !rmodTypeReferenceEqual(
            leftParameter.type, rightParameter.type)) {
      return false;
    }
  }
  return true;
}

bool rmodGenericParametersEqual(
    const std::vector<RmodGenericParameterDeclaration>& left,
    const std::vector<RmodGenericParameterDeclaration>& right,
    std::size_t* difference = nullptr) {
  if (left.size() != right.size()) {
    if (difference)
      *difference = std::min(left.size(), right.size());
    return false;
  }
  for (std::size_t index = 0; index < left.size(); ++index) {
    if (left[index].ownerKind != right[index].ownerKind ||
        left[index].ordinal != right[index].ordinal) {
      if (difference)
        *difference = index;
      return false;
    }
  }
  return true;
}

uint32_t fingerprintRotateRight(uint32_t value, uint32_t count) {
  return (value >> count) | (value << (32u - count));
}

std::array<uint8_t, 32> sha256(std::string_view value) {
  static constexpr std::array<uint32_t, 64> constants{
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
      0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
      0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
      0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
      0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
      0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
      0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
      0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
      0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
      0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
      0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
      0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
      0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
      0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
      0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
  std::array<uint32_t, 8> state{
      0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
  std::vector<uint8_t> bytes(value.begin(), value.end());
  const auto bitLength = static_cast<uint64_t>(bytes.size()) * 8u;
  bytes.push_back(0x80u);
  while (bytes.size() % 64u != 56u)
    bytes.push_back(0u);
  for (int shift = 56; shift >= 0; shift -= 8) {
    bytes.push_back(static_cast<uint8_t>(bitLength >> shift));
  }

  for (std::size_t block = 0; block < bytes.size(); block += 64u) {
    std::array<uint32_t, 64> words{};
    for (std::size_t index = 0; index < 16u; ++index) {
      const auto offset = block + index * 4u;
      words[index] =
          (static_cast<uint32_t>(bytes[offset]) << 24u) |
          (static_cast<uint32_t>(bytes[offset + 1u]) << 16u) |
          (static_cast<uint32_t>(bytes[offset + 2u]) << 8u) |
          static_cast<uint32_t>(bytes[offset + 3u]);
    }
    for (std::size_t index = 16u; index < words.size(); ++index) {
      const auto s0 = fingerprintRotateRight(words[index - 15u], 7u) ^
          fingerprintRotateRight(words[index - 15u], 18u) ^
          (words[index - 15u] >> 3u);
      const auto s1 = fingerprintRotateRight(words[index - 2u], 17u) ^
          fingerprintRotateRight(words[index - 2u], 19u) ^
          (words[index - 2u] >> 10u);
      words[index] =
          words[index - 16u] + s0 + words[index - 7u] + s1;
    }

    auto a = state[0];
    auto b = state[1];
    auto c = state[2];
    auto d = state[3];
    auto e = state[4];
    auto f = state[5];
    auto g = state[6];
    auto h = state[7];
    for (std::size_t index = 0; index < words.size(); ++index) {
      const auto sigma1 = fingerprintRotateRight(e, 6u) ^
          fingerprintRotateRight(e, 11u) ^
          fingerprintRotateRight(e, 25u);
      const auto choose = (e & f) ^ ((~e) & g);
      const auto temp1 = h + sigma1 + choose + constants[index] + words[index];
      const auto sigma0 = fingerprintRotateRight(a, 2u) ^
          fingerprintRotateRight(a, 13u) ^
          fingerprintRotateRight(a, 22u);
      const auto majority = (a & b) ^ (a & c) ^ (b & c);
      const auto temp2 = sigma0 + majority;
      h = g;
      g = f;
      f = e;
      e = d + temp1;
      d = c;
      c = b;
      b = a;
      a = temp1 + temp2;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
  }

  std::array<uint8_t, 32> digest{};
  for (std::size_t index = 0; index < state.size(); ++index) {
    digest[index * 4u] = static_cast<uint8_t>(state[index] >> 24u);
    digest[index * 4u + 1u] = static_cast<uint8_t>(state[index] >> 16u);
    digest[index * 4u + 2u] = static_cast<uint8_t>(state[index] >> 8u);
    digest[index * 4u + 3u] = static_cast<uint8_t>(state[index]);
  }
  return digest;
}

// One load owns exact, interned key atoms and a deterministic work allowance.
// No child identity is expanded into its parents.
struct LoaderWorkLimit {};
struct LoaderWork {
  uint64_t remaining = 16u * 1024u * 1024u;
  std::map<std::string, uint32_t, std::less<>> atoms;
  std::vector<std::string> atomValues;
  void charge(uint64_t amount) {
    if (amount > remaining) throw LoaderWorkLimit{};
    remaining -= amount;
  }
};
thread_local LoaderWork* loaderWork = nullptr;
struct LoaderWorkScope {
  LoaderWork work;
  LoaderWork* previous = loaderWork;
  LoaderWorkScope() { loaderWork = &work; }
  ~LoaderWorkScope() { loaderWork = previous; }
};

bool appendFingerprintTypeIdentity(const ModuleImage& image,
                                   uint32_t typeIndex,
                                   std::string& value,
                                   std::size_t depth,
                                   std::string* outError);

void appendFingerprintAtom(std::string& value, std::string_view atom);

bool appendFingerprintClosedTypeUse(const ModuleImage& image,
                                    const RmodClosedTypeUse& use,
                                    std::string& value,
                                    std::size_t depth,
                                    std::string* outError) {
  if (use.nullability > RmodNullability::Nullable)
    return setError(outError, "vm.load: type use nullability is invalid");
  if (!appendFingerprintTypeIdentity(image, use.typeIndex, value, depth, outError))
    return false;
  value.push_back('?');
  value += std::to_string(static_cast<uint8_t>(use.nullability));
  return true;
}

bool appendFingerprintTypeIdentity(const ModuleImage& image,
                                   uint32_t typeIndex,
                                   std::string& value,
                                   std::size_t depth,
                                   std::string* outError) {
  if (loaderWork) loaderWork->charge(1);
  if (value.size() > 1024u * 1024u)
    return setError(outError, "vm.load: loader work budget exhausted");
  if (depth > 512u || typeIndex >= image.rmodTypes.size()) {
    return setError(
        outError, "vm.load: exported type fingerprint identity is invalid");
  }
  const auto& type = image.rmodTypes[typeIndex];
  switch (type.kind) {
    case RmodTypeKind::BuiltIn:
      if (type.builtInKind > RmodBuiltInType::BigInt)
        break;
      value.push_back('B');
      value += std::to_string(static_cast<uint8_t>(type.builtInKind));
      return true;
    case RmodTypeKind::Nominal:
      if (type.moduleIdentitySid >= image.stringPool.size() ||
          type.nameSid >= image.stringPool.size()) {
        break;
      }
      value.push_back('N');
      appendFingerprintAtom(value, image.stringPool[type.moduleIdentitySid]);
      value.push_back(':');
      for (std::size_t index = 0; index < type.namespacePath.size(); ++index) {
        const auto sid = type.namespacePath[index];
        if (sid >= image.stringPool.size())
          return setError(
              outError,
              "vm.load: exported type fingerprint namespace is invalid");
        if (index != 0u)
          value.push_back('.');
        appendFingerprintAtom(value, image.stringPool[sid]);
      }
      value.push_back(':');
      appendFingerprintAtom(value, image.stringPool[type.nameSid]);
      value.push_back('`');
      value += std::to_string(type.genericArity);
      return true;
    case RmodTypeKind::Array:
      value += "AI[";
      if (!appendFingerprintClosedTypeUse(
              image, type.element, value, depth + 1u, outError)) {
        return false;
      }
      value.push_back(']');
      return true;
    case RmodTypeKind::Constructed:
      value += "CI[";
      if (!appendFingerprintTypeIdentity(
              image, type.definitionTypeIndex, value, depth + 1u, outError)) {
        return false;
      }
      for (const auto& argument : type.arguments) {
        value.push_back(',');
        if (!appendFingerprintClosedTypeUse(
                image, argument, value, depth + 1u, outError)) {
          return false;
        }
      }
      value.push_back(']');
      return true;
    case RmodTypeKind::Function:
      value += "FI(";
      for (const auto& parameter : type.parameters) {
        value.push_back(',');
        value += std::to_string(static_cast<uint8_t>(parameter.passing));
        value.push_back(':');
        value += std::to_string(static_cast<uint8_t>(parameter.mutability));
        value.push_back(':');
        if (!appendFingerprintClosedTypeUse(
                image, parameter.type, value, depth + 1u, outError)) {
          return false;
        }
      }
      value += ")->";
      return appendFingerprintClosedTypeUse(
          image, type.returnType, value, depth + 1u, outError);
    case RmodTypeKind::Union:
      value += "UI[";
      for (std::size_t index = 0; index < type.members.size(); ++index) {
        if (index != 0u)
          value.push_back(',');
        if (!appendFingerprintClosedTypeUse(
                image, type.members[index], value, depth + 1u, outError)) {
          return false;
        }
      }
      value.push_back(']');
      return true;
    case RmodTypeKind::Tuple:
      value += "TI[";
      for (std::size_t index = 0; index < type.elements.size(); ++index) {
        if (index != 0u)
          value.push_back(',');
        if (!appendFingerprintClosedTypeUse(
                image, type.elements[index], value, depth + 1u, outError)) {
          return false;
        }
      }
      value.push_back(']');
      return true;
    case RmodTypeKind::StringChoice:
      value += "QI[";
      for (std::size_t index = 0; index < type.choiceSids.size(); ++index) {
        if (type.choiceSids[index] >= image.stringPool.size())
          break;
        if (index != 0u)
          value.push_back(',');
        appendFingerprintAtom(value, image.stringPool[type.choiceSids[index]]);
      }
      value.push_back(']');
      return true;
    case RmodTypeKind::Shape:
      // A shape: `HI[`, the members comma-separated, then `]`;
      // each is `atom(name):kind:flags:` and its use, or a method's
      // `(params)->result`. TypeContractFingerprintBuilder spells it alike.
      value += "HI[";
      for (std::size_t index = 0; index < type.shapeMembers.size(); ++index) {
        const auto& member = type.shapeMembers[index];
        if (shapeKeyText(image, member).empty())
          return setError(outError, "vm.load: exported type fingerprint identity is invalid");
        if (index != 0u)
          value.push_back(',');
        if (member.keyKind == MemberKeyKind::SymbolDeclaration)
          value.push_back('S');
        else if (member.keyKind == MemberKeyKind::WellKnownSymbol)
          value.push_back('W');
        appendFingerprintAtom(value, shapeKeyText(image, member));
        value.push_back(':');
        value += std::to_string(static_cast<uint8_t>(member.kind));
        value.push_back(':');
        value += std::to_string(member.flags);
        value.push_back(':');
        if (member.kind == RmodShapeMemberKind::Method) {
          value.push_back('(');
          for (std::size_t p = 0; p < member.parameters.size(); ++p) {
            if (p != 0u)
              value.push_back(',');
            if (!appendFingerprintClosedTypeUse(
                    image, member.parameters[p], value, depth + 1u, outError))
              return false;
          }
          value += ")->";
        }
        if (!appendFingerprintClosedTypeUse(image, member.type, value, depth + 1u, outError))
          return false;
      }
      value.push_back(']');
      return true;
    case RmodTypeKind::ShapeRecursion:
      // spec: RMOD-IDENTITY-006(2) — `HR(depth)`.
      value += "HR(";
      value += std::to_string(type.recursionDepth);
      value.push_back(')');
      return true;
  }
  return setError(
      outError, "vm.load: exported type fingerprint identity is invalid");
}

bool appendFingerprintTypeReference(const ModuleImage& image,
                                    const RmodTypeReference& reference,
                                    std::string& value,
                                    std::size_t depth,
                                    std::string* outError) {
  if (loaderWork) loaderWork->charge(1);
  if (value.size() > 1024u * 1024u)
    return setError(outError, "vm.load: loader work budget exhausted");

  if (depth > 512u || reference.nullability > RmodNullability::Nullable) {
    return setError(
        outError, "vm.load: exported type fingerprint reference is invalid");
  }
  switch (reference.kind) {
    case RmodTypeReferenceKind::Closed:
      return appendFingerprintClosedTypeUse(
          image, reference.closedType, value, depth + 1u, outError);
    case RmodTypeReferenceKind::GenericParameter:
      if (reference.genericOwner >
          RmodGenericParameterOwnerKind::Function) {
        break;
      }
      value.push_back('G');
      value += std::to_string(static_cast<uint8_t>(reference.genericOwner));
      value.push_back(':');
      value += std::to_string(reference.genericOrdinal);
      value.push_back('?');
      value += std::to_string(static_cast<uint8_t>(reference.nullability));
      return true;
    case RmodTypeReferenceKind::Array:
      if (reference.components.size() != 1u)
        break;
      value += "A[";
      if (!appendFingerprintTypeReference(
              image, reference.components[0], value, depth + 1u, outError)) {
        return false;
      }
      value += "]?";
      value += std::to_string(static_cast<uint8_t>(reference.nullability));
      return true;
    case RmodTypeReferenceKind::Constructed:
      value += "C[";
      if (!appendFingerprintTypeIdentity(
              image,
              reference.definitionTypeIndex,
              value,
              depth + 1u,
              outError)) {
        return false;
      }
      for (const auto& argument : reference.components) {
        value.push_back(',');
        if (!appendFingerprintTypeReference(
                image, argument, value, depth + 1u, outError)) {
          return false;
        }
      }
      value += "]?";
      value += std::to_string(static_cast<uint8_t>(reference.nullability));
      return true;
    case RmodTypeReferenceKind::Function:
      if (reference.components.empty() ||
          reference.parameterPassings.size() + 1u !=
              reference.components.size() ||
          reference.parameterMutabilities.size() !=
              reference.parameterPassings.size()) {
        break;
      }
      value += "F(";
      for (std::size_t index = 0;
           index < reference.parameterPassings.size();
           ++index) {
        value.push_back(',');
        value += std::to_string(
            static_cast<uint8_t>(reference.parameterPassings[index]));
        value.push_back(':');
        value += std::to_string(
            static_cast<uint8_t>(reference.parameterMutabilities[index]));
        value.push_back(':');
        if (!appendFingerprintTypeReference(
                image,
                reference.components[index + 1u],
                value,
                depth + 1u,
                outError)) {
          return false;
        }
      }
      value += ")->";
      if (!appendFingerprintTypeReference(
              image, reference.components[0], value, depth + 1u, outError)) {
        return false;
      }
      value.push_back('?');
      value += std::to_string(static_cast<uint8_t>(reference.nullability));
      return true;
  }
  return setError(
      outError, "vm.load: exported type fingerprint reference is invalid");
}

uint64_t fingerprintWord(const std::array<uint8_t, 32>& digest,
                         std::size_t offset) {
  uint64_t value = 0;
  for (std::size_t index = 0; index < 8u; ++index) {
    value |= static_cast<uint64_t>(digest[offset + index]) << (index * 8u);
  }
  return value;
}

void appendFingerprintAtom(std::string& value, std::string_view atom) {
  if (loaderWork) loaderWork->charge(atom.size() + 1);
  value += std::to_string(atom.size());
  value.push_back(':');
  value.append(atom);
}

bool appendFingerprintSymbolIdentity(
    const ModuleImage& image,
    const RmodSymbolIdentity& symbol,
    std::string& value,
    std::size_t depth,
    std::string* outError) {
  if (depth > 512u || symbol.nameSid >= image.stringPool.size()) {
    return setError(
        outError, "vm.load: exported type fingerprint symbol is invalid");
  }
  value.push_back('S');
  switch (symbol.ownerKind) {
    case RmodFunctionOwnerKind::Namespace:
      if (symbol.ownerModuleSid >= image.stringPool.size())
        break;
      value.push_back('0');
      appendFingerprintAtom(value, image.stringPool[symbol.ownerModuleSid]);
      value.push_back(':');
      value += std::to_string(symbol.namespacePath.size());
      for (const auto sid : symbol.namespacePath) {
        if (sid >= image.stringPool.size())
          return setError(
              outError,
              "vm.load: exported type fingerprint symbol namespace is invalid");
        value.push_back(':');
        appendFingerprintAtom(value, image.stringPool[sid]);
      }
      break;
    case RmodFunctionOwnerKind::Type:
      value.push_back('1');
      if (!appendFingerprintTypeIdentity(
              image, symbol.ownerTypeIndex, value, depth + 1u, outError)) {
        return false;
      }
      break;
    default:
      return setError(
          outError, "vm.load: exported type fingerprint symbol is invalid");
  }
  value.push_back(':');
  appendFingerprintAtom(value, image.stringPool[symbol.nameSid]);
  value.push_back(':');
  value += std::to_string(static_cast<uint8_t>(symbol.declarationKind));
  value.push_back(':');
  value += std::to_string(symbol.declaredGenericArity);
  return true;
}

bool appendFingerprintGenericParameters(
    const std::vector<RmodGenericParameterDeclaration>& parameters,
    std::string& value,
    std::string* outError) {
  value += ":G";
  value += std::to_string(parameters.size());
  for (const auto& parameter : parameters) {
    if (parameter.ownerKind > RmodGenericParameterOwnerKind::Function) {
      return setError(
          outError,
          "vm.load: exported type fingerprint generic parameter is invalid");
    }
    value.push_back(':');
    value += std::to_string(static_cast<uint8_t>(parameter.ownerKind));
    value.push_back('#');
    value += std::to_string(parameter.ordinal);
  }
  return true;
}

bool appendFingerprintReferences(
    const ModuleImage& image,
    const std::vector<RmodTypeReference>& references,
    std::string& value,
    std::size_t depth,
    std::string* outError) {
  value.push_back(':');
  value += std::to_string(references.size());
  for (const auto& reference : references) {
    value.push_back(':');
    if (!appendFingerprintTypeReference(
            image, reference, value, depth + 1u, outError)) {
      return false;
    }
  }
  return true;
}

bool appendFingerprintSignature(
    const ModuleImage& image,
    const RmodContractSignature& signature,
    std::string& value,
    std::size_t depth,
    std::string* outError) {
  value += ":Q";
  value += std::to_string(signature.parameters.size());
  for (const auto& parameter : signature.parameters) {
    value.push_back(':');
    value += std::to_string(static_cast<uint8_t>(parameter.passing));
    value.push_back(':');
    value += std::to_string(static_cast<uint8_t>(parameter.mutability));
    value.push_back(':');
    if (!appendFingerprintTypeReference(
            image, parameter.type, value, depth + 1u, outError)) {
      return false;
    }
  }
  value.push_back(':');
  return appendFingerprintTypeReference(
      image, signature.returnType, value, depth + 1u, outError);
}

bool appendFingerprintClosedSignature(
    const ModuleImage& image,
    const RmodFunctionSignature& signature,
    std::string& value,
    std::size_t depth,
    std::string* outError) {
  value += ":Q";
  value += std::to_string(signature.parameters.size());
  for (const auto& parameter : signature.parameters) {
    if (parameter.passing > RmodPassStyle::RefMut ||
        parameter.mutability > RmodMutability::Mutable) {
      return setError(
          outError,
          "vm.load: exported type fingerprint dispatch signature is invalid");
    }
    value.push_back(':');
    value += std::to_string(static_cast<uint8_t>(parameter.passing));
    value.push_back(':');
    value += std::to_string(static_cast<uint8_t>(parameter.mutability));
    value.push_back(':');
    if (!appendFingerprintClosedTypeUse(
            image, parameter.type, value, depth + 1u, outError)) {
      return false;
    }
  }
  value.push_back(':');
  return appendFingerprintClosedTypeUse(
      image, signature.returnType, value, depth + 1u, outError);
}

bool appendFingerprintInstantiation(
    const ModuleImage& image,
    const RmodInstantiationRequest& request,
    std::string& value,
    std::size_t depth,
    std::string* outError) {
  value.push_back('R');
  switch (request.targetKind) {
    case RmodInstantiationTargetKind::Callable:
      value.push_back('0');
      if (!appendFingerprintSymbolIdentity(
              image, request.callableTarget, value, depth + 1u, outError)) {
        return false;
      }
      break;
    case RmodInstantiationTargetKind::Type:
      value.push_back('1');
      if (!appendFingerprintTypeIdentity(
              image, request.typeTargetIndex, value, depth + 1u, outError)) {
        return false;
      }
      break;
    default:
      return setError(
          outError,
          "vm.load: exported type fingerprint instantiation is invalid");
  }
  return appendFingerprintReferences(
      image, request.typeArguments, value, depth + 1u, outError);
}

bool appendFingerprintCallableRecipe(
    const ModuleImage& image,
    const RmodCallableBindingRecipe& recipe,
    std::string& value,
    std::size_t depth,
    std::string* outError) {
  switch (recipe.kind) {
    case RmodCallableBindingKind::Closed:
      value.push_back('0');
      return appendFingerprintSymbolIdentity(
          image, recipe.function, value, depth + 1u, outError);
    case RmodCallableBindingKind::Template:
      if (recipe.instantiationIndex >= image.rmodInstantiations.size()) {
        return setError(
            outError,
            "vm.load: exported type fingerprint callable recipe is invalid");
      }
      value.push_back('1');
      return appendFingerprintInstantiation(
          image,
          image.rmodInstantiations[recipe.instantiationIndex],
          value,
          depth + 1u,
          outError);
    case RmodCallableBindingKind::Inherited:
      // As TypeContractFingerprintBuilder.AppendCallableRecipe spells it.
      value.push_back('I');
      return true;
  }
  return setError(
      outError,
      "vm.load: exported type fingerprint callable recipe is invalid");
}

// spec: RMOD-TEMPLATE-005(2)
bool appendFingerprintDispatchTarget(
    const ModuleImage& image,
    const RmodDispatchTarget& target,
    std::string& value,
    std::size_t depth,
    std::string* outError) {
  value.push_back(':');
  switch (target.kind) {
    case RmodDispatchTargetKind::Local:
      if (target.index >= image.rmodFunctions.size())
        break;
      value.push_back('0');
      return appendFingerprintSymbolIdentity(
          image,
          image.rmodFunctions[target.index].identity,
          value,
          depth + 1u,
          outError);
    case RmodDispatchTargetKind::Imported:
      if (target.index >= image.rmodImports.size() ||
          image.rmodImports[target.index].kind != RmodImportKind::Callable) {
        break;
      }
      value.push_back('1');
      return appendFingerprintSymbolIdentity(
          image,
          image.rmodImports[target.index].target,
          value,
          depth + 1u,
          outError);
    case RmodDispatchTargetKind::Inherited:
      // spec: VM-GEN-010(9) — the atom `I`, as for an Inherited recipe.
      value.push_back('I');
      return true;
  }
  return setError(
      outError,
      "vm.load: exported type fingerprint dispatch target is invalid");
}

bool appendFingerprintClosedEvidence(
    const ModuleImage& image,
    const RmodExportedType& exported,
    std::string& value,
    std::string* outError) {
  value += "|C:";
  if (!appendFingerprintTypeIdentity(
          image, exported.bodyIndex, value, 0u, outError)) {
    return false;
  }

  const RmodModuleTypeLayout* layout = nullptr;
  for (const auto& candidate : image.rmodTypeLayouts) {
    if (candidate.typeIndex != exported.bodyIndex)
      continue;
    if (layout != nullptr) {
      return setError(
          outError,
          "vm.load: exported type fingerprint layout is duplicated");
    }
    layout = &candidate;
  }
  if (layout == nullptr) {
    value += "|L0";
  } else {
    value += "|L1:";
    value += std::to_string(static_cast<uint8_t>(layout->kind));
    value.push_back(':');
    value += std::to_string(layout->headerSize);
    value.push_back(':');
    value += std::to_string(layout->size);
    value.push_back(':');
    value += std::to_string(layout->alignment);
    value.push_back(':');
    value += std::to_string(layout->fields.size());
    for (const auto& field : layout->fields) {
      value.push_back(':');
      value += std::to_string(field.offset);
      value.push_back(':');
      value += std::to_string(field.size);
      value.push_back(':');
      value += std::to_string(field.alignment);
      value.push_back(':');
      value.push_back(field.isCapability ? '2' : field.isReference ? '1' : '0');
    }
    value.push_back(':');
    value += std::to_string(layout->referenceOffsets.size());
    for (const auto offset : layout->referenceOffsets) {
      value.push_back(':');
      value += std::to_string(offset);
    }
  }

  const RmodModuleClassDispatch* dispatch = nullptr;
  for (const auto& candidate : image.rmodDispatchTables) {
    if (candidate.classTypeIndex != exported.bodyIndex)
      continue;
    if (dispatch != nullptr) {
      return setError(
          outError,
          "vm.load: exported type fingerprint dispatch is duplicated");
    }
    dispatch = &candidate;
  }
  if (dispatch == nullptr) {
    value += "|D0";
    return true;
  }
  value += "|D1:";
  if (dispatch->baseTypeIndex) {
    if (!appendFingerprintTypeIdentity(
            image, *dispatch->baseTypeIndex, value, 0u, outError)) {
      return false;
    }
  } else {
    value.push_back('-');
  }
  value.push_back(':');
  value += std::to_string(dispatch->vtableSignatures.size());
  for (const auto& signature : dispatch->vtableSignatures) {
    if (!appendFingerprintClosedSignature(
            image, signature, value, 0u, outError)) {
      return false;
    }
  }
  value.push_back(':');
  value += std::to_string(dispatch->vtable.size());
  for (const auto& target : dispatch->vtable) {
    if (!appendFingerprintDispatchTarget(image, target, value, 0u, outError))
      return false;
  }
  value.push_back(':');
  value += std::to_string(dispatch->interfaces.size());
  for (const auto& implementation : dispatch->interfaces) {
    value.push_back(':');
    if (!appendFingerprintTypeIdentity(
            image, implementation.interfaceTypeIndex, value, 0u, outError)) {
      return false;
    }
    value.push_back(':');
    value += std::to_string(implementation.signatures.size());
    for (const auto& signature : implementation.signatures) {
      if (!appendFingerprintClosedSignature(
              image, signature, value, 0u, outError)) {
        return false;
      }
    }
    value.push_back(':');
    value += std::to_string(implementation.methods.size());
    for (const auto& target : implementation.methods) {
      if (!appendFingerprintDispatchTarget(image, target, value, 0u, outError))
        return false;
    }
  }
  return true;
}

bool appendFingerprintTemplateEvidence(
    const ModuleImage& image,
    const RmodExportedType& exported,
    std::string& value,
    std::string* outError) {
  if (exported.bodyIndex >= image.rmodTypeTemplates.size()) {
    return setError(
        outError,
        "vm.load: exported type fingerprint type-template is invalid");
  }
  const auto& definition = image.rmodTypeTemplates[exported.bodyIndex];
  value += "|T:";
  value.push_back(definition.kind == RmodTypeTemplateKind::Class ? '0' : '1');
  value.push_back(':');
  if (!appendFingerprintTypeIdentity(
          image, definition.identityTypeIndex, value, 0u, outError) ||
      !appendFingerprintGenericParameters(
          definition.genericParameters, value, outError)) {
    return false;
  }
  if (definition.kind == RmodTypeTemplateKind::Class) {
    value.push_back(':');
    if (definition.baseType) {
      if (!appendFingerprintTypeReference(
              image, *definition.baseType, value, 0u, outError)) {
        return false;
      }
    } else {
      value.push_back('-');
    }
    if (!appendFingerprintReferences(
            image, definition.interfaces, value, 0u, outError)) {
      return false;
    }
    value.push_back(':');
    value += std::to_string(definition.layout.headerSize);
    value.push_back(':');
    value += std::to_string(definition.layout.minimumAlignment);
    value.push_back(':');
    value += std::to_string(definition.layout.fields.size());
    for (const auto& field : definition.layout.fields) {
      if (field.nameSid >= image.stringPool.size()) {
        return setError(
            outError,
            "vm.load: exported type fingerprint template field is invalid");
      }
      value.push_back(':');
      value += std::to_string(field.ordinal);
      value.push_back(':');
      appendFingerprintAtom(value, image.stringPool[field.nameSid]);
      value.push_back(':');
      if (!appendFingerprintTypeReference(
              image, field.type, value, 0u, outError)) {
        return false;
      }
      value.push_back(':');
      value += std::to_string(static_cast<uint8_t>(field.storage));
      value.push_back(':');
      value.push_back(field.isMutable ? '1' : '0');
    }
    value.push_back(':');
    value += std::to_string(definition.methods.size());
    for (const auto& method : definition.methods) {
      value.push_back(':');
      if (!appendFingerprintSymbolIdentity(
              image, method.identity, value, 0u, outError) ||
          !appendFingerprintGenericParameters(
              method.genericParameters, value, outError) ||
          !appendFingerprintSignature(
              image, method.signature, value, 0u, outError)) {
        return false;
      }
      value.push_back(':');
      if (!appendFingerprintSymbolIdentity(
              image, method.bodyDefinition, value, 0u, outError)) {
        return false;
      }
    }
    value.push_back(':');
    value += std::to_string(definition.vtable.size());
    for (const auto& entry : definition.vtable) {
      value.push_back(':');
      value += std::to_string(entry.slot);
      value.push_back(':');
      if (!appendFingerprintCallableRecipe(
              image, entry.implementation, value, 0u, outError)) {
        return false;
      }
    }
    value.push_back(':');
    value += std::to_string(definition.interfaceDispatch.size());
    for (const auto& dispatch : definition.interfaceDispatch) {
      value.push_back(':');
      if (!appendFingerprintTypeReference(
              image, dispatch.interfaceType, value, 0u, outError)) {
        return false;
      }
      value.push_back(':');
      value += std::to_string(dispatch.methodsBySlot.size());
      for (const auto& recipe : dispatch.methodsBySlot) {
        value.push_back(':');
        if (!appendFingerprintCallableRecipe(
                image, recipe, value, 0u, outError)) {
          return false;
        }
      }
    }
    value.push_back(':');
    if (!definition.closureBody) {
      value.push_back('0');
    } else {
      value += "1:";
      if (!appendFingerprintCallableRecipe(
              image, *definition.closureBody, value, 0u, outError)) {
        return false;
      }
    }
    return true;
  }
  if (definition.kind != RmodTypeTemplateKind::Interface) {
    return setError(
        outError,
        "vm.load: exported type fingerprint type-template is invalid");
  }
  if (!appendFingerprintReferences(
          image, definition.baseInterfaces, value, 0u, outError)) {
    return false;
  }
  value.push_back(':');
  value += std::to_string(definition.members.size());
  for (const auto& member : definition.members) {
    value.push_back(':');
    if (!appendFingerprintSymbolIdentity(
            image, member.identity, value, 0u, outError) ||
        !appendFingerprintGenericParameters(
            member.genericParameters, value, outError) ||
        !appendFingerprintSignature(
            image, member.signature, value, 0u, outError)) {
      return false;
    }
    value.push_back(':');
    value += std::to_string(member.slot);
  }
  return true;
}

// spec: VM-LOAD-008(2)
bool rebuildRmodTypeFingerprint(
    const ModuleImage& image,
    const RmodExportedType& exported,
    RmodTypeContractFingerprint& fingerprint,
    std::string* outError) {
  std::string value;
  if (!appendFingerprintTypeIdentity(
          image, exported.nominalTypeIndex, value, 0u, outError)) {
    return false;
  }
  value.push_back('|');
  value += std::to_string(static_cast<uint8_t>(exported.kind));
  value.push_back('|');
  value += std::to_string(static_cast<uint8_t>(exported.intrinsicRole));
  value.push_back('|');
  value.push_back(exported.bodyIsTemplate ? '1' : '0');
  value.push_back('|');
  if (exported.baseType) {
    if (!appendFingerprintTypeReference(
            image, *exported.baseType, value, 0u, outError)) {
      return false;
    }
  } else {
    value.push_back('-');
  }
  for (const auto& interfaceType : exported.interfaces) {
    value.push_back('|');
    if (!appendFingerprintTypeReference(
            image, interfaceType, value, 0u, outError)) {
      return false;
    }
  }
  for (const auto& field : exported.fields) {
    if (field.nameSid >= image.stringPool.size()) {
      return setError(
          outError, "vm.load: exported type fingerprint field is invalid");
    }
    value.push_back('|');
    if (field.wellKnownKey) {
      value.push_back('W');
      appendFingerprintAtom(value, wellKnownSymbolName(*field.wellKnownKey));
    }
    if (field.symbolKeySid) {
      if (*field.symbolKeySid >= image.stringPool.size()) return setError(outError, "vm.load: invalid exported member key");
      value.push_back('S');
      appendFingerprintAtom(value, image.stringPool[*field.symbolKeySid]);
    }
    appendFingerprintAtom(value, image.stringPool[field.nameSid]);
    value.push_back(':');
    value += std::to_string(static_cast<uint8_t>(field.storage));
    value.push_back(':');
    value.push_back(field.isMutable ? '1' : '0');
    value.push_back(':');
    if (!appendFingerprintTypeReference(
            image, field.type, value, 0u, outError)) {
      return false;
    }
    if (field.defaultRecord) {
      value += ":D1:";
      if (!appendFingerprintTypeReference(image, *field.defaultRecord, value, 0u, outError))
        return false;
    }
  }
  for (const auto& method : exported.methods) {
    if (method.nameSid >= image.stringPool.size()) {
      return setError(
          outError, "vm.load: exported type fingerprint method is invalid");
    }
    value.push_back('|');
    if (method.wellKnownKey) {
      value.push_back('W');
      appendFingerprintAtom(value, wellKnownSymbolName(*method.wellKnownKey));
    }
    if (method.symbolKeySid) {
      if (*method.symbolKeySid >= image.stringPool.size()) return setError(outError, "vm.load: invalid exported member key");
      value.push_back('S');
      appendFingerprintAtom(value, image.stringPool[*method.symbolKeySid]);
    }
    appendFingerprintAtom(value, image.stringPool[method.nameSid]);
    value.push_back(':');
    value += std::to_string(
        static_cast<uint8_t>(method.identity.declarationKind));
    value.push_back(':');
    value += std::to_string(method.identity.declaredGenericArity);
    value.push_back(':');
    value += method.virtualSlot
        ? std::to_string(*method.virtualSlot)
        : std::string("-");
    value.push_back(':');
    value += method.interfaceSlot
        ? std::to_string(*method.interfaceSlot)
        : std::string("-");
    for (const auto& parameter : method.genericParameters) {
      value.push_back(':');
      value += std::to_string(static_cast<uint8_t>(parameter.ownerKind));
      value.push_back('#');
      value += std::to_string(parameter.ordinal);
    }
    for (const auto& parameter : method.signature.parameters) {
      value.push_back(':');
      value += std::to_string(static_cast<uint8_t>(parameter.passing));
      value.push_back(':');
      value += std::to_string(static_cast<uint8_t>(parameter.mutability));
      value.push_back(':');
      if (!appendFingerprintTypeReference(
              image, parameter.type, value, 0u, outError)) {
        return false;
      }
    }
    value += "->";
    if (!appendFingerprintTypeReference(
            image, method.signature.returnType, value, 0u, outError)) {
      return false;
    }
  }
  value.push_back('|');
  if (exported.aliasTarget) {
    if (!appendFingerprintTypeReference(
            image, *exported.aliasTarget, value, 0u, outError)) {
      return false;
    }
  } else {
    value.push_back('-');
  }

  value += "|E1";
  if (exported.bodyIsTemplate) {
    if (!appendFingerprintTemplateEvidence(image, exported, value, outError))
      return false;
  } else if (!appendFingerprintClosedEvidence(image, exported, value, outError)) {
    return false;
  }

  const auto digest = sha256(value);
  fingerprint = RmodTypeContractFingerprint{
      fingerprintWord(digest, 0u),
      fingerprintWord(digest, 8u),
      fingerprintWord(digest, 16u),
      fingerprintWord(digest, 24u)};
  return true;
}

std::optional<uint32_t> findRmodFunction(
    const ModuleImage& image,
    const RmodSymbolIdentity& identity) {
  for (std::size_t index = 0; index < image.rmodFunctions.size(); ++index) {
    if (rmodIdentityEqual(image.rmodFunctions[index].identity, identity))
      return static_cast<uint32_t>(index);
  }
  return std::nullopt;
}

struct RmodRuntimeTypeFacts {
  // The runtime form's key: a union is keyed as `object` and a string choice
  // as `string`, so runtime ids, layouts and instantiations never see them.
  std::string key;
  // The full identity, compared wherever contracts meet.
  std::string contractKey;
  std::string displayName;
  bool isContractIdentity = false;
  // A shape: a runtime interface of its own, but `object`
  // wherever it is a component of another identity.
  bool isShape = false;
};

// A component's runtime key and name: a shape component is `object`.
const std::string& componentKey(const RmodRuntimeTypeFacts& facts) {
  static const std::string object = "B" + std::to_string(static_cast<uint8_t>(RmodBuiltInType::Object));
  return facts.isShape ? object : facts.key;
}

void appendKeyAtom(std::string& key, std::string_view value) {
  // All runtime key construction is inside loadProgram's scope.
  loaderWork->charge(value.size() + 1);
  auto [atom, inserted] = loaderWork->atoms.try_emplace(std::string(value),
      static_cast<uint32_t>(loaderWork->atoms.size()));
  if (inserted) loaderWork->atomValues.emplace_back(value);
  key += std::to_string(atom->second);
  key.push_back(':');
}

// Public class identities retain the original length-delimited encoding.
// Only expand at the public boundary; the loader's internal DAG stays interned.
std::string expandPublicTypeKey(std::string_view key, uint32_t depth = 0) {
  constexpr std::size_t maximum = 1024u * 1024u;
  if (key.empty() || depth > 512) throw LoaderWorkLimit{};
  if (key.front() == 'B') return std::string(key);
  std::string out;
  std::size_t at = 1;
  auto append = [&](std::string_view text) {
    if (text.size() > maximum - out.size()) throw LoaderWorkLimit{};
    loaderWork->charge(text.size());
    out.append(text);
  };
  append(key.substr(0, 1));
  auto number = [&](char delimiter) {
    uint64_t value = 0;
    const auto start = at;
    while (at < key.size() && key[at] >= '0' && key[at] <= '9') {
      value = value * 10 + static_cast<unsigned>(key[at++] - '0');
      if (value > UINT32_MAX) throw LoaderWorkLimit{};
    }
    if (at == start || at >= key.size() || key[at++] != delimiter)
      throw LoaderWorkLimit{};
    return static_cast<uint32_t>(value);
  };
  auto chars = [&](std::size_t count) {
    if (count > key.size() - at) throw LoaderWorkLimit{};
    append(key.substr(at, count));
    at += count;
  };
  auto atom = [&](bool nested) {
    const auto id = number(':');
    if (id >= loaderWork->atomValues.size()) throw LoaderWorkLimit{};
    const auto& value = loaderWork->atomValues[id];
    const auto expanded = nested ? expandPublicTypeKey(value, depth + 1) : value;
    append(std::to_string(expanded.size()));
    append(":");
    append(expanded);
  };
  auto count = [&]() {
    const auto n = number(';');
    append(std::to_string(n));
    append(";");
    return n;
  };
  switch (key.front()) {
    case 'N': {
      atom(false);
      const auto n = count();
      for (uint32_t i = 0; i < n; ++i) atom(false);
      atom(false);
      chars(key.size() - at); // nominal generic arity
      break;
    }
    case 'C': {
      atom(true);
      const auto n = count();
      for (uint32_t i = 0; i < n; ++i) { chars(1); atom(true); }
      break;
    }
    case 'A': chars(1); atom(true); break;
    case 'F': {
      chars(1); atom(true);
      const auto n = count();
      for (uint32_t i = 0; i < n; ++i) { chars(3); atom(true); }
      break;
    }
    case 'T': {
      const auto n = count();
      for (uint32_t i = 0; i < n; ++i) { chars(1); atom(true); }
      break;
    }
    default: throw LoaderWorkLimit{};
  }
  if (at != key.size()) throw LoaderWorkLimit{};
  return out;
}

std::string publicClassIdentity(const std::string& key) {
  // Non-nominal carriers cannot be returned by instance_type_identity.
  return !key.empty() && (key.front() == 'N' || key.front() == 'C')
      ? expandPublicTypeKey(key) : std::string{};
}

std::string_view rmodBuiltInName(RmodBuiltInType kind) {
  switch (kind) {
    case RmodBuiltInType::Void: return "void";
    case RmodBuiltInType::Boolean: return "bool";
    case RmodBuiltInType::Int32: return "i32";
    case RmodBuiltInType::String: return "string";
    case RmodBuiltInType::Object: return "object";
    case RmodBuiltInType::Handle: return "handle";
    case RmodBuiltInType::RuntimeTypeId: return "RuntimeTypeId";
    case RmodBuiltInType::Never: return "never";
    case RmodBuiltInType::UInt8: return "u8";
    case RmodBuiltInType::Float32: return "f32";
    case RmodBuiltInType::Int64: return "i64";
    case RmodBuiltInType::Float64: return "f64";
    case RmodBuiltInType::Settlement: return "settlement";
    case RmodBuiltInType::BigInt: return "bigint";
  }
  return "<invalid-built-in>";
}

std::string rmodUseDisplay(
    const RmodClosedTypeUse& use,
    const std::vector<RmodRuntimeTypeFacts>& facts) {
  auto result = facts[use.typeIndex].isShape
      ? std::string(rmodBuiltInName(RmodBuiltInType::Object))
      : facts[use.typeIndex].displayName.substr(0, 256);
  if (use.nullability == RmodNullability::Nullable)
    result.push_back('?');
  return result;
}

bool buildRmodRuntimeTypeFacts(
    const ModuleImage& image,
    std::vector<RmodRuntimeTypeFacts>& out,
    std::string* outError) {
  out.resize(image.rmodTypes.size());
  std::vector<uint8_t> states(image.rmodTypes.size(), 0);

  std::size_t activeDepth = 0;
  std::function<bool(std::size_t)> visit = [&](std::size_t index) {
    if (index >= image.rmodTypes.size())
      return setError(outError, "vm.load: type dependency is out of range");
    if (states[index] == 2)
      return true;
    if (states[index] == 1)
      return setError(outError, "vm.load: type dependency cycle");
    if (++activeDepth > 512)
      return setError(outError, "vm.load: loader type depth budget exhausted");
    states[index] = 1;
    loaderWork->charge(1);

    const auto& type = image.rmodTypes[index];
    auto visitUse = [&](const RmodClosedTypeUse& use) {
      return visit(use.typeIndex);
    };
    switch (type.kind) {
      case RmodTypeKind::BuiltIn:
      case RmodTypeKind::Nominal:
        break;
      case RmodTypeKind::Constructed:
        if (!visit(type.definitionTypeIndex))
          return false;
        for (const auto& argument : type.arguments) {
          if (!visitUse(argument))
            return false;
        }
        break;
      case RmodTypeKind::Array:
        if (!visitUse(type.element))
          return false;
        break;
      case RmodTypeKind::Function:
        if (!visitUse(type.returnType))
          return false;
        for (const auto& parameter : type.parameters) {
          if (!visitUse(parameter.type))
            return false;
        }
        break;
      case RmodTypeKind::Union:
        for (const auto& member : type.members) {
          if (!visitUse(member))
            return false;
        }
        break;
      case RmodTypeKind::StringChoice:
        break;
      case RmodTypeKind::Tuple:
        for (const auto& element : type.elements) {
          if (!visitUse(element))
            return false;
        }
        break;
      case RmodTypeKind::Shape:
        for (const auto& member : type.shapeMembers) {
          if (!visitUse(member.type))
            return false;
          for (const auto& parameter : member.parameters) {
            if (!visitUse(parameter))
              return false;
          }
        }
        break;
      case RmodTypeKind::ShapeRecursion:
        break;
    }

    auto& facts = out[index];
    switch (type.kind) {
      case RmodTypeKind::BuiltIn: {
        facts.key = "B" + std::to_string(static_cast<uint8_t>(type.builtInKind));
        facts.displayName = std::string(rmodBuiltInName(type.builtInKind));
        break;
      }
      case RmodTypeKind::Nominal: {
        if (type.moduleIdentitySid >= image.stringPool.size() ||
            type.nameSid >= image.stringPool.size()) {
          return setError(outError, "vm.load: nominal name is out of range");
        }
        facts.key = "N";
        appendKeyAtom(facts.key, image.stringPool[type.moduleIdentitySid]);
        facts.key += std::to_string(type.namespacePath.size());
        facts.key.push_back(';');
        // Provenance controls only presentation. The canonical key still
        // names the containing image and the complete linked namespace.
        const auto* library = image.sourceOrigin(type);
        facts.displayName = image.stringPool[library ? library->nameSid : type.moduleIdentitySid];
        auto prefix = library ? facts.displayName.size() + 1 : 0;
        for (const auto sid : type.namespacePath) {
          if (sid >= image.stringPool.size())
            return setError(outError, "vm.load: namespace name is out of range");
          appendKeyAtom(facts.key, image.stringPool[sid]);
          facts.displayName.push_back('.');
          facts.displayName.append(image.stringPool[sid], prefix);
          prefix = 0;
        }
        appendKeyAtom(facts.key, image.stringPool[type.nameSid]);
        facts.key += std::to_string(type.genericArity);
        facts.displayName.push_back('.');
        facts.displayName += image.stringPool[type.nameSid];
        if (type.genericArity != 0) {
          facts.displayName.push_back('`');
          facts.displayName += std::to_string(type.genericArity);
        }
        break;
      }
      case RmodTypeKind::Constructed: {
        facts.key = "C";
        appendKeyAtom(facts.key, out[type.definitionTypeIndex].key);
        facts.key += std::to_string(type.arguments.size());
        facts.key.push_back(';');
        facts.displayName = out[type.definitionTypeIndex].displayName;
        facts.displayName.push_back('<');
        for (std::size_t i = 0; i < type.arguments.size(); ++i) {
          const auto& argument = type.arguments[i];
          facts.key += std::to_string(static_cast<uint8_t>(argument.nullability));
          appendKeyAtom(facts.key, componentKey(out[argument.typeIndex]));
          if (i != 0)
            facts.displayName += ", ";
          facts.displayName += rmodUseDisplay(argument, out);
          if (facts.displayName.size() > 256) facts.displayName.resize(256);
        }
        facts.displayName.push_back('>');
        break;
      }
      case RmodTypeKind::Array: {
        facts.key = "A" +
            std::to_string(static_cast<uint8_t>(type.element.nullability));
        appendKeyAtom(facts.key, componentKey(out[type.element.typeIndex]));
        facts.displayName = "array<" + rmodUseDisplay(type.element, out) + ">";
        break;
      }
      case RmodTypeKind::Function: {
        facts.key = "F" +
            std::to_string(static_cast<uint8_t>(type.returnType.nullability));
        appendKeyAtom(facts.key, componentKey(out[type.returnType.typeIndex]));
        facts.key += std::to_string(type.parameters.size());
        facts.key.push_back(';');
        facts.displayName = "fn(";
        for (std::size_t i = 0; i < type.parameters.size(); ++i) {
          const auto& parameter = type.parameters[i];
          facts.key += std::to_string(static_cast<uint8_t>(parameter.passing));
          facts.key += std::to_string(static_cast<uint8_t>(parameter.mutability));
          facts.key += std::to_string(static_cast<uint8_t>(parameter.type.nullability));
          appendKeyAtom(facts.key, componentKey(out[parameter.type.typeIndex]));
          if (i != 0)
            facts.displayName += ", ";
          if (parameter.passing == RmodPassStyle::Ref)
            facts.displayName += "ref ";
          else if (parameter.passing == RmodPassStyle::RefMut)
            facts.displayName += "ref mut ";
          facts.displayName += rmodUseDisplay(parameter.type, out);
          if (facts.displayName.size() > 256) facts.displayName.resize(256);
        }
        facts.displayName += ") -> ";
        facts.displayName += rmodUseDisplay(type.returnType, out);
        break;
      }
      case RmodTypeKind::Union: {
        // Members are in ascending order of their fingerprint encodings, so
        // one union has one spelling in every module.
        std::string previous;
        for (std::size_t i = 0; i < type.members.size(); ++i) {
          std::string encoding;
          if (!appendFingerprintClosedTypeUse(
                  image, type.members[i], encoding, 0u, outError)) {
            return false;
          }
          if (i != 0 && !(previous < encoding))
            return setError(outError, "vm.load: union members are not in canonical order");
          previous = std::move(encoding);
        }
        facts.key = "B" + std::to_string(static_cast<uint8_t>(RmodBuiltInType::Object));
        facts.displayName = std::string(rmodBuiltInName(RmodBuiltInType::Object));
        facts.isContractIdentity = true;
        break;
      }
      case RmodTypeKind::StringChoice:
        facts.key = "B" + std::to_string(static_cast<uint8_t>(RmodBuiltInType::String));
        facts.displayName = std::string(rmodBuiltInName(RmodBuiltInType::String));
        facts.isContractIdentity = true;
        break;
      case RmodTypeKind::Tuple: {
        facts.key = "T" + std::to_string(type.elements.size());
        facts.key.push_back(';');
        facts.displayName = "[";
        for (std::size_t i = 0; i < type.elements.size(); ++i) {
          const auto& element = type.elements[i];
          facts.key += std::to_string(static_cast<uint8_t>(element.nullability));
          appendKeyAtom(facts.key, componentKey(out[element.typeIndex]));
          if (i != 0)
            facts.displayName += ", ";
          facts.displayName += rmodUseDisplay(element, out);
          if (facts.displayName.size() > 256) facts.displayName.resize(256);
        }
        facts.displayName.push_back(']');
        break;
      }
      case RmodTypeKind::Shape:
        // spec: VM-LOAD-016(1) — one runtime interface per coarsened form,
        // named by it, whatever module spells the shape.
        facts.key = "H" + shapeRuntimeForm(image, type);
        facts.displayName = shapeDisplayName(image, type);
        facts.isShape = true;
        facts.isContractIdentity = true;
        break;
      case RmodTypeKind::ShapeRecursion:
        // spec: RMOD-IDENTITY-006(2) — at run time `object`, as a shape in
        // another identity is.
        facts.key = "B" + std::to_string(static_cast<uint8_t>(RmodBuiltInType::Object));
        facts.displayName = "object";
        facts.isContractIdentity = true;
        break;
    }

    auto contractAtom = [&](std::string& key, const RmodClosedTypeUse& use) {
      key += std::to_string(static_cast<uint8_t>(use.nullability));
      appendKeyAtom(key, out[use.typeIndex].contractKey);
      facts.isContractIdentity |= out[use.typeIndex].isContractIdentity;
    };
    switch (type.kind) {
      case RmodTypeKind::BuiltIn:
      case RmodTypeKind::Nominal:
        facts.contractKey = facts.key;
        break;
      case RmodTypeKind::Constructed:
        facts.contractKey = "C";
        appendKeyAtom(facts.contractKey, out[type.definitionTypeIndex].contractKey);
        facts.contractKey += std::to_string(type.arguments.size());
        facts.contractKey.push_back(';');
        for (const auto& argument : type.arguments)
          contractAtom(facts.contractKey, argument);
        break;
      case RmodTypeKind::Array:
        facts.contractKey = "A";
        contractAtom(facts.contractKey, type.element);
        break;
      case RmodTypeKind::Function:
        facts.contractKey = "F";
        contractAtom(facts.contractKey, type.returnType);
        facts.contractKey += std::to_string(type.parameters.size());
        facts.contractKey.push_back(';');
        for (const auto& parameter : type.parameters) {
          facts.contractKey += std::to_string(static_cast<uint8_t>(parameter.passing));
          facts.contractKey += std::to_string(static_cast<uint8_t>(parameter.mutability));
          contractAtom(facts.contractKey, parameter.type);
        }
        break;
      case RmodTypeKind::Union:
        facts.contractKey = "U" + std::to_string(type.members.size());
        facts.contractKey.push_back(';');
        for (const auto& member : type.members)
          contractAtom(facts.contractKey, member);
        break;
      case RmodTypeKind::Tuple:
        facts.contractKey = "T" + std::to_string(type.elements.size());
        facts.contractKey.push_back(';');
        for (const auto& element : type.elements)
          contractAtom(facts.contractKey, element);
        break;
      case RmodTypeKind::StringChoice:
        facts.contractKey = "S" + std::to_string(type.choiceSids.size());
        facts.contractKey.push_back(';');
        for (const auto sid : type.choiceSids) {
          if (sid >= image.stringPool.size())
            return setError(outError, "vm.load: string choice value is out of range");
          appendKeyAtom(facts.contractKey, image.stringPool[sid]);
        }
        break;
      case RmodTypeKind::ShapeRecursion:
        facts.contractKey = "HR" + std::to_string(type.recursionDepth);
        facts.contractKey.push_back(';');
        break;
      case RmodTypeKind::Shape:
        // The exact identity: names, kinds, flags and member types.
        facts.contractKey = "HI" + std::to_string(type.shapeMembers.size());
        facts.contractKey.push_back(';');
        for (const auto& member : type.shapeMembers) {
          if (shapeKeyText(image, member).empty())
            return setError(outError, "vm.load: shape member name is out of range");
          if (member.keyKind == MemberKeyKind::SymbolDeclaration)
            facts.contractKey.push_back('S');
          else if (member.keyKind == MemberKeyKind::WellKnownSymbol)
            facts.contractKey.push_back('W');
          appendKeyAtom(facts.contractKey, shapeKeyText(image, member));
          facts.contractKey += std::to_string(static_cast<uint8_t>(member.kind));
          facts.contractKey += std::to_string(member.flags);
          contractAtom(facts.contractKey, member.type);
          facts.contractKey += std::to_string(member.parameters.size());
          facts.contractKey.push_back(';');
          for (const auto& parameter : member.parameters)
            contractAtom(facts.contractKey, parameter);
        }
        break;
    }
    if (facts.displayName.size() > 256) facts.displayName.resize(256);
    loaderWork->charge(facts.key.size() + facts.contractKey.size() + facts.displayName.size());
    --activeDepth;
    states[index] = 2;
    return true;
  };

  for (std::size_t index = 0; index < image.rmodTypes.size(); ++index) {
    if (!visit(index))
      return false;
  }
  return true;
}

bool isCallSentinel(const std::vector<uint8_t>& code, uint32_t offset) {
  return offset + 2 < code.size() &&
      code[offset] == static_cast<uint8_t>(Op::CALL) &&
      code[offset + 1] == 0xFF && code[offset + 2] == 0xFF;
}

bool isRmodInstructionBoundary(
    const std::vector<uint32_t>& boundaries,
    uint32_t offset,
    uint32_t codeSize,
    bool allowEnd) {
  return (allowEnd && offset == codeSize) ||
      std::binary_search(boundaries.begin(), boundaries.end(), offset);
}

bool validateRmodTemplateFunctionBody(
    const ModuleImage& image,
    const RmodTemplateBody& source,
    std::string* outError) {
  const auto& body = source.body;
  if (body.code.empty()) {
    return setError(
        outError, "vm.load: template function has no bytecode");
  }

  std::vector<uint32_t> boundaries;
  std::vector<DecodedInst> instructions;
  uint32_t pc = 0;
  while (pc < body.code.size()) {
    DecodedInst instruction{};
    DecodeError decodeError = DecodeError::None;
    if (!decodeInst(body.code, pc, instruction, decodeError) || !isFileOp(instruction.op)) {
      return setError(
          outError,
          decodeError != DecodeError::Truncated
              ? "vm.load: template uses " + invalidOpText(instruction.opByte)
              : "vm.load: template contains a truncated opcode");
    }
    boundaries.push_back(instruction.startPc);
    instructions.push_back(instruction);
  }

  const auto codeSize = static_cast<uint32_t>(body.code.size());
  auto instructionAt = [&](uint32_t offset) {
    return std::find_if(
        instructions.begin(),
        instructions.end(),
        [offset](const DecodedInst& instruction) {
          return instruction.startPc == offset;
        });
  };

  for (const auto& instruction : instructions) {
    if (instruction.op == Op::BOOL_CONST && instruction.imm8 > 1) {
      return setError(
          outError,
          "vm.load: template has a non-boolean BOOL_CONST immediate");
    }
    if (instruction.op == Op::BR || instruction.op == Op::BR_TRUE ||
        instruction.op == Op::BR_FALSE ||
        instruction.op == Op::TRY_ELEM || instruction.op == Op::TRY_UNIT ||
        instruction.op == Op::ENTER_FINALLY ||
        instruction.op == Op::RETHROW_HANDLER) {
      const auto target =
          static_cast<int64_t>(instruction.nextPc) + instruction.imm;
      if (target < 0 || target > std::numeric_limits<uint32_t>::max() ||
          !isRmodInstructionBoundary(
              boundaries,
              static_cast<uint32_t>(target),
              codeSize,
              false)) {
        return setError(
            outError,
            "vm.load: template branch target is not an instruction "
            "boundary");
      }
    }
  }

  if (!validTemplateChecks(image, body, instructions))
    return setError(outError, "vm.load: invalid checked operands or miss edge in template");

  std::unordered_set<uint32_t> templateCallOffsets;
  std::unordered_set<uint32_t> virtualCallOffsets;
  for (const auto& patch : body.patches) {
    const auto offset = patch.kind == RmodBodyPatchKind::ConstTid
        ? patch.destination.instructionOffset
        : patch.instructionOffset;
    const auto instruction = instructionAt(offset);
    if (instruction == instructions.end()) {
      return setError(
          outError,
          "vm.load: template patch does not target an instruction "
          "boundary");
    }
    // spec: VM-GEN-011(3) — at a CALL_VIRT with flags 1, one per call.
    if (patch.kind == RmodBodyPatchKind::VirtualTemplate) {
      if (!virtualCallOffsets.insert(offset).second || instruction->op != Op::CALL_VIRT_WINDOW || instruction->c != 1) {
        return setError(outError, "vm.load: template VirtualTemplate patch does not target a generic CALL_VIRT");
      }
      continue;
    }
    if (patch.kind != RmodBodyPatchKind::CallTemplate)
      continue;
    if (!templateCallOffsets.insert(offset).second) {
      return setError(
          outError,
          "vm.load: template has a duplicate CallTemplate patch "
          "site");
    }
    if (instruction->op != Op::CALL ||
        instruction->a != std::numeric_limits<uint16_t>::max()) {
      return setError(
          outError,
          "vm.load: template CallTemplate patch does not target a "
          "CALL sentinel");
    }
  }
  for (const auto& instruction : instructions) {
    if (instruction.op == Op::CALL &&
        instruction.a == std::numeric_limits<uint16_t>::max() &&
        !templateCallOffsets.contains(instruction.startPc)) {
      return setError(
          outError,
          "vm.load: template has an unpatched CALL sentinel");
    }
    if (instruction.op == Op::CALL_VIRT_WINDOW && instruction.c == 1 &&
        !virtualCallOffsets.contains(instruction.startPc)) {
      return setError(outError, "vm.load: template has a generic CALL_VIRT without its VirtualTemplate patch");
    }
  }

  for (const auto& relocation : body.relocations) {
    if (instructionAt(relocation.destination.instructionOffset) ==
        instructions.end()) {
      return setError(
          outError,
          "vm.load: template relocation does not target an "
          "instruction boundary");
    }
  }


  for (const auto& handler : body.handlers) {
    if (!isRmodInstructionBoundary(
            boundaries, handler.handlerPc, codeSize, false)) {
      return setError(
          outError,
          "vm.load: template handler offset is not an instruction "
          "boundary");
    }
    if (handler.kind == RmodExceptionHandlerKind::Catch &&
        !handler.catchCode) {
      return setError(
          outError, "vm.load: template catch handler has no trap code");
    }
    if (handler.kind == RmodExceptionHandlerKind::Finally &&
        handler.catchCode) {
      return setError(
          outError,
          "vm.load: template finally handler has a trap code");
    }
  }

  for (const auto& region : body.tryRegions) {
    if (!isRmodInstructionBoundary(
            boundaries, region.startPc, codeSize, false) ||
        !isRmodInstructionBoundary(
            boundaries, region.endPc, codeSize, true) ||
        region.startPc >= region.endPc ||
        region.handlerRangeStart > std::numeric_limits<uint16_t>::max() ||
        region.handlerRangeCount > std::numeric_limits<uint16_t>::max() ||
        static_cast<uint64_t>(region.handlerRangeStart) +
                region.handlerRangeCount >
            body.handlers.size()) {
      return setError(
          outError, "vm.load: template try region is invalid");
    }
  }

  for (const auto& span : body.debugSpans) {
    if (!isRmodInstructionBoundary(
            boundaries, span.pcStart, codeSize, false) ||
        !isRmodInstructionBoundary(
            boundaries, span.pcEnd, codeSize, true) ||
        span.pcStart >= span.pcEnd || span.documentSid >= image.stringPool.size() ||
        static_cast<uint64_t>(span.sourceStart) + span.sourceLength >
            std::numeric_limits<uint32_t>::max()) {
      return setError(
          outError, "vm.load: template debug span is invalid");
    }
  }
  return true;
}

std::string rmodFunctionTypeKey(
    const RmodFunctionSignature& signature,
    const std::vector<RmodRuntimeTypeFacts>& facts,
    std::size_t firstParameter) {
  if (signature.returnType.typeIndex >= facts.size() ||
      firstParameter > signature.parameters.size()) {
    return {};
  }
  std::string key = "F" + std::to_string(
      static_cast<uint8_t>(signature.returnType.nullability));
  appendKeyAtom(key, facts[signature.returnType.typeIndex].key);
  key += std::to_string(signature.parameters.size() - firstParameter);
  key.push_back(';');
  for (std::size_t index = firstParameter;
       index < signature.parameters.size();
       ++index) {
    const auto& parameter = signature.parameters[index];
    if (parameter.type.typeIndex >= facts.size())
      return {};
    key += std::to_string(static_cast<uint8_t>(parameter.passing));
    key += std::to_string(static_cast<uint8_t>(parameter.mutability));
    key += std::to_string(static_cast<uint8_t>(parameter.type.nullability));
    appendKeyAtom(key, facts[parameter.type.typeIndex].key);
  }
  return key;
}

bool projectRmodTemplateSlot(
    const ModuleImage& image,
    const RmodTemplateValueSlotDescriptor& descriptor,
    VmValueType& physicalType,
    std::string* outError) {
  switch (descriptor.kind) {
    case RmodCompilerValueKind::I32:
      physicalType = VmValueType::I32;
      return true;
    case RmodCompilerValueKind::Bool:
      physicalType = VmValueType::Bool;
      return true;
    case RmodCompilerValueKind::U8:
      physicalType = VmValueType::U8;
      return true;
    case RmodCompilerValueKind::F32:
      physicalType = VmValueType::F32;
      return true;
    case RmodCompilerValueKind::I64:
      physicalType = VmValueType::I64;
      return true;
    case RmodCompilerValueKind::F64:
      physicalType = VmValueType::F64;
      return true;
    case RmodCompilerValueKind::Reference:
      physicalType = VmValueType::Object;
      if (descriptor.semanticType.kind == RmodTypeReferenceKind::Closed) {
        const auto typeIndex = descriptor.semanticType.closedType.typeIndex;
        if (typeIndex >= image.rmodTypes.size()) {
          return setError(
              outError,
              "vm.load: template reference slot type is out of range");
        }
        const auto& semanticType = image.rmodTypes[typeIndex];
        if (semanticType.kind == RmodTypeKind::Array)
          physicalType = VmValueType::Array;
        else if (semanticType.kind == RmodTypeKind::BuiltIn &&
                 semanticType.builtInKind == RmodBuiltInType::String)
          physicalType = VmValueType::String;
      }
      return true;
    case RmodCompilerValueKind::Handle:
      physicalType = VmValueType::Handle;
      return true;
    case RmodCompilerValueKind::Capability:
      physicalType = VmValueType::Cap;
      return true;
    case RmodCompilerValueKind::TypeWitness:
      physicalType = VmValueType::TypeId;
      return true;
    case RmodCompilerValueKind::Address:
      return setError(outError, std::string("vm.load: a template has ") + kRetiredFrame);
  }
  return setError(outError, "vm.load: template slot kind is invalid");
}

bool projectRmodTemplateFunction(
    const ModuleImage& image,
    const RmodTemplateBody& source,
    VmFunction& function,
    std::string* outError) {
  const auto& frame = source.body.frame;
  if (source.identity.nameSid >= image.stringPool.size() ||
      frame.registerCount > std::numeric_limits<uint16_t>::max() ||
      frame.localCount > std::numeric_limits<uint16_t>::max() ||
      frame.argumentCount > std::numeric_limits<uint16_t>::max() ||
      frame.argumentCount > frame.localCount ||
      frame.registers.size() != frame.registerCount ||
      frame.locals.size() != frame.localCount ||
      frame.localStorage.size() != frame.localCount ||
      source.body.code.empty()) {
    return setError(outError, "vm.load: template frame is invalid");
  }
  if (!validateRmodTemplateFunctionBody(image, source, outError))
    return false;

  function = VmFunction{};
  function.name = image.stringPool[source.identity.nameSid];
  if (const auto* library = image.sourceOrigin(source.identity))
    function.originModuleSid = library->nameSid;
  if (source.identity.ownerKind == RmodFunctionOwnerKind::Namespace) {
    function.namespacePath.reserve(source.identity.namespacePath.size());
    for (const auto sid : source.identity.namespacePath)
      function.namespacePath.emplace_back(sid);
  }
  function.regCount = static_cast<uint16_t>(frame.registerCount);
  function.localCount = static_cast<uint16_t>(frame.localCount);
  function.argCount = static_cast<uint16_t>(frame.argumentCount);
  // spec: OPCODE-007(2) — nothing makes or reads these since their instructions went.
  if (usesFrameMemory(frame.localMemorySize, frame.returnMemorySize, frame.localStorage))
    return setError(outError, std::string("vm.load: a template has ") + kRetiredFrame);

  function.regTypes.resize(frame.registers.size());
  function.regRoles.resize(frame.registers.size());
  for (std::size_t index = 0; index < frame.registers.size(); ++index) {
    if (!projectRmodTemplateSlot(
            image, frame.registers[index], function.regTypes[index], outError)) {
      return false;
    }
    function.regRoles[index] = frame.registers[index].role;
  }
  function.localTypes.resize(frame.locals.size());
  function.localRoles.resize(frame.locals.size());
  for (std::size_t index = 0; index < frame.locals.size(); ++index) {
    if (!projectRmodTemplateSlot(
            image, frame.locals[index], function.localTypes[index], outError)) {
      return false;
    }
    function.localRoles[index] = frame.locals[index].role;
  }

  function.code = source.body.code;
  function.tryRegions.resize(source.body.tryRegions.size());
  for (std::size_t index = 0; index < source.body.tryRegions.size(); ++index) {
    const auto& region = source.body.tryRegions[index];
    if (region.handlerRangeStart > std::numeric_limits<uint16_t>::max() ||
        region.handlerRangeCount > std::numeric_limits<uint16_t>::max()) {
      return setError(
          outError, "vm.load: template try region is too large");
    }
    auto& projected = function.tryRegions[index];
    projected.startPc = region.startPc;
    projected.endPc = region.endPc;
    projected.handlerStart = static_cast<uint16_t>(region.handlerRangeStart);
    projected.handlerCount = static_cast<uint16_t>(region.handlerRangeCount);
  }
  function.handlers.resize(source.body.handlers.size());
  for (std::size_t index = 0; index < source.body.handlers.size(); ++index) {
    const auto& handler = source.body.handlers[index];
    auto& projected = function.handlers[index];
    projected.kind = handler.kind == RmodExceptionHandlerKind::Catch
        ? VmFunction::HandlerKind::Catch
        : VmFunction::HandlerKind::Finally;
    projected.handlerPc = handler.handlerPc;
    projected.catchCode = handler.catchCode.value_or(0);
  }
  function.debug.spans.resize(source.body.debugSpans.size());
  for (std::size_t index = 0; index < source.body.debugSpans.size(); ++index) {
    const auto& span = source.body.debugSpans[index];
    if (span.documentSid >= image.stringPool.size())
      return setError(outError, "vm.load: template debug SID is invalid");
    auto& projected = function.debug.spans[index];
    projected.pcStart = span.pcStart;
    projected.pcEnd = span.pcEnd;
    projected.span.source = SourceCodeId(span.documentSid + 1);
    projected.span.start = span.sourceStart;
    projected.span.end = span.sourceStart + span.sourceLength;
  }
  return true;
}

bool isReferenceRuntimeKind(RuntimeTypeKind kind) {
  switch (kind) {
    case RuntimeTypeKind::Reference:
    case RuntimeTypeKind::Object:
    case RuntimeTypeKind::String:
    case RuntimeTypeKind::BigInt:
    case RuntimeTypeKind::Handle:
    case RuntimeTypeKind::Array:
    case RuntimeTypeKind::Function:
    case RuntimeTypeKind::Class:
    case RuntimeTypeKind::Interface:
      return true;
    case RuntimeTypeKind::Unknown:
    case RuntimeTypeKind::Value:
      return false;
  }
  return false;
}

RuntimeTypeKind rmodBuiltInRuntimeKind(RmodBuiltInType kind) {
  switch (kind) {
    case RmodBuiltInType::String: return RuntimeTypeKind::String;
    case RmodBuiltInType::BigInt: return RuntimeTypeKind::BigInt;
    case RmodBuiltInType::Object: return RuntimeTypeKind::Object;
    case RmodBuiltInType::Handle: return RuntimeTypeKind::Handle;
    case RmodBuiltInType::Void:
    case RmodBuiltInType::Boolean:
    case RmodBuiltInType::Int32:
    case RmodBuiltInType::RuntimeTypeId:
    case RmodBuiltInType::Never:
    case RmodBuiltInType::UInt8:
    case RmodBuiltInType::Float32:
    case RmodBuiltInType::Int64:
    case RmodBuiltInType::Float64:
    case RmodBuiltInType::Settlement:
      return RuntimeTypeKind::Value;
  }
  return RuntimeTypeKind::Unknown;
}

RuntimeTypeKind exportedRuntimeKind(RmodExportedTypeKind kind) {
  switch (kind) {
    case RmodExportedTypeKind::Class:
    case RmodExportedTypeKind::Record:
      return RuntimeTypeKind::Class;
    case RmodExportedTypeKind::Interface:
      return RuntimeTypeKind::Interface;
    case RmodExportedTypeKind::Struct:
    case RmodExportedTypeKind::Enum:
      return RuntimeTypeKind::Value;
    case RmodExportedTypeKind::Alias:
      return RuntimeTypeKind::Unknown;
  }
  return RuntimeTypeKind::Unknown;
}

// spec: VM-LAYOUT-005(1)
bool mergeRmodValueLayout(
    LoadedProgram& program,
    uint32_t runtimeTypeId,
    const RmodModuleTypeLayout& source,
    std::string* outError) {
  if (source.kind != RmodModuleLayoutKind::Struct)
    return true;
  constexpr uint32_t kSlotSize = sizeof(int32_t);
  if (source.headerSize != 0 || source.size == 0 ||
      source.size % kSlotSize != 0 ||
      source.size / kSlotSize > std::numeric_limits<uint16_t>::max() ||
      source.alignment == 0 ||
      (source.alignment & (source.alignment - 1u)) != 0) {
    return setError(outError, "vm.load: value layout is invalid");
  }
  RuntimeValueLayout projected{};
  projected.isValid = true;
  projected.size = source.size;
  projected.alignment = source.alignment;
  projected.referenceOffsets = source.referenceOffsets;
  if (!std::is_sorted(
          projected.referenceOffsets.begin(),
          projected.referenceOffsets.end()) ||
      std::adjacent_find(
          projected.referenceOffsets.begin(),
          projected.referenceOffsets.end()) != projected.referenceOffsets.end()) {
    return setError(outError,
                    "vm.load: value reference offsets are not ordered and unique");
  }
  for (const auto offset : projected.referenceOffsets) {
    if (offset % kSlotSize != 0 ||
        offset > projected.size - kSlotSize) {
      return setError(outError,
                      "vm.load: value reference offset is invalid");
    }
  }
  if (runtimeTypeId >= program.valueLayouts.size())
    program.valueLayouts.resize(static_cast<std::size_t>(runtimeTypeId) + 1);
  auto& existing = program.valueLayouts[runtimeTypeId];
  if (existing.isValid &&
      (existing.size != projected.size ||
       existing.alignment != projected.alignment ||
       existing.referenceOffsets != projected.referenceOffsets)) {
    return setError(outError,
                    "vm.load: value layout mismatch for runtime type t#" +
                        std::to_string(runtimeTypeId));
  }
  existing = std::move(projected);
  return true;
}

bool mergeRmodHeapLayout(
    LoadedProgram& program,
    uint32_t runtimeTypeId,
    const RmodModuleTypeLayout& source,
    std::size_t moduleIndex,
    std::string* outError) {
  if (source.kind != RmodModuleLayoutKind::HeapObject)
    return true;
  constexpr uint32_t kSlotSize = sizeof(int32_t);
  if (source.headerSize % kSlotSize != 0 || source.size % kSlotSize != 0 ||
      source.size < source.headerSize || source.alignment == 0 ||
      (source.alignment & (source.alignment - 1u)) != 0) {
    return setError(outError,
                    "vm.load: heap layout is invalid (module " +
                        std::to_string(moduleIndex) + ")");
  }
  const auto headerSlots = source.headerSize / kSlotSize;
  const auto fieldSlots = (source.size - source.headerSize) / kSlotSize;
  if (headerSlots > std::numeric_limits<uint16_t>::max() ||
      fieldSlots > std::numeric_limits<uint16_t>::max()) {
    return setError(outError, "vm.load: heap layout exceeds VM slot limits");
  }

  VmModule::VmClassLayout projected{};
  projected.isValid = true;
  projected.headerSlots = static_cast<uint16_t>(headerSlots);
  projected.fieldCount = static_cast<uint16_t>(fieldSlots);
  projected.fieldIsRef.assign(fieldSlots, 0);
  if (!std::is_sorted(
          source.referenceOffsets.begin(), source.referenceOffsets.end()) ||
      std::adjacent_find(
          source.referenceOffsets.begin(), source.referenceOffsets.end()) !=
          source.referenceOffsets.end()) {
    return setError(outError,
                    "vm.load: heap reference offsets are not ordered and unique");
  }
  for (const auto offset : source.referenceOffsets) {
    if (offset < source.headerSize || offset % kSlotSize != 0) {
      return setError(outError,
                      "vm.load: heap reference offset is not a payload slot");
    }
    const auto slot = (offset - source.headerSize) / kSlotSize;
    if (slot >= fieldSlots)
      return setError(outError, "vm.load: heap reference offset is out of range");
    projected.fieldIsRef[slot] = 1;
  }
  projected.fieldIsCapability.assign(fieldSlots, 0);
  for (const auto& field : source.fields) {
    if (!field.isCapability)
      continue;
    if (field.offset < source.headerSize || field.offset % kSlotSize != 0 ||
        field.size != kSlotSize) {
      return setError(outError,
                      "vm.load: heap capability field is not one payload slot");
    }
    const auto slot = (field.offset - source.headerSize) / kSlotSize;
    if (slot >= fieldSlots || projected.fieldIsRef[slot] != 0)
      return setError(outError, "vm.load: heap capability field is invalid");
    projected.fieldIsCapability[slot] = 1;
  }
  projected.isCell = source.isCell;

  if (runtimeTypeId >= program.classLayouts.size())
    program.classLayouts.resize(static_cast<std::size_t>(runtimeTypeId) + 1);
  auto& existing = program.classLayouts[runtimeTypeId];
  if (existing.isValid &&
      (existing.headerSlots != projected.headerSlots ||
       existing.fieldCount != projected.fieldCount ||
       existing.fieldIsRef != projected.fieldIsRef ||
       existing.fieldIsCapability != projected.fieldIsCapability ||
       existing.isCell != projected.isCell)) {
    return setError(outError,
                    "vm.load: heap layout mismatch for runtime type t#" +
                        std::to_string(runtimeTypeId));
  }
  existing = std::move(projected);
  return true;
}

// Whether a class's header and payload slots begin with its base's: the same
// header slot count, and the base's reference and capability flags first.
bool layoutBeginsWith(const VmModule::VmClassLayout& layout,
                      const VmModule::VmClassLayout& base) {
  return layout.headerSlots == base.headerSlots &&
      layout.fieldIsRef.size() >= base.fieldIsRef.size() &&
      std::equal(base.fieldIsRef.begin(), base.fieldIsRef.end(), layout.fieldIsRef.begin()) &&
      layout.fieldIsCapability.size() >= base.fieldIsCapability.size() &&
      std::equal(base.fieldIsCapability.begin(), base.fieldIsCapability.end(),
                 layout.fieldIsCapability.begin());
}

// spec: VM-LAYOUT-004(5) — a closed class over a
// closed, non-generic base, local or imported, begins with that base's layout:
// its header, its reference and capability slots, and each of its fields at
// the same slot, width and recorded type. Code compiled against the base
// reads the derived object through the base's layout, and a module's own
// verifier cannot see an imported base's. A field type that only one of the
// two records is a difference, since field access is checked against it. A
// constructed base is held to VM-GEN-010(9) once it is stamped.
bool checkClosedClassLayouts(const std::vector<ModuleImage>& images,
                             const LoadedProgram& program,
                             std::string* outError) {
  for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    const auto& image = images[moduleIndex];
    const auto& mapping = program.modules[moduleIndex].rmodTypeRuntimeIds;
    for (const auto& dispatch : image.rmodDispatchTables) {
      if (!dispatch.baseTypeIndex)
        continue;
      if (dispatch.classTypeIndex >= mapping.size() || *dispatch.baseTypeIndex >= mapping.size() ||
          dispatch.classTypeIndex >= image.rmodTypes.size() || *dispatch.baseTypeIndex >= image.rmodTypes.size())
        return setError(outError, "vm.load: class dispatch type is out of range");
      if (image.rmodTypes[*dispatch.baseTypeIndex].kind == RmodTypeKind::Constructed)
        continue;
      const auto classTypeId = mapping[dispatch.classTypeIndex];
      const auto baseTypeId = mapping[*dispatch.baseTypeIndex];
      // A base without a layout, such as Object, has no fields to keep.
      if (baseTypeId >= program.classLayouts.size() || !program.classLayouts[baseTypeId].isValid)
        continue;
      bool prefix = classTypeId < program.classLayouts.size() && program.classLayouts[classTypeId].isValid &&
          layoutBeginsWith(program.classLayouts[classTypeId], program.classLayouts[baseTypeId]);
      if (prefix && baseTypeId < program.classFields.size() && program.classFields[baseTypeId].isValid) {
        const auto& baseFields = program.classFields[baseTypeId].fields;
        prefix = classTypeId < program.classFields.size() && program.classFields[classTypeId].isValid &&
            program.classFields[classTypeId].fields.size() >= baseFields.size() &&
            std::equal(baseFields.begin(), baseFields.end(), program.classFields[classTypeId].fields.begin());
      }
      if (!prefix) {
        auto name = [&](uint32_t sid) {
          return sid < image.stringPool.size() ? image.stringPool[sid] : std::string("?");
        };
        return setError(outError, "vm.load: class '" + name(image.rmodTypes[dispatch.classTypeIndex].nameSid) +
                                      "' of module '" + name(image.moduleNameSid) +
                                      "' does not begin with the layout of its base class '" +
                                      name(image.rmodTypes[*dispatch.baseTypeIndex].nameSid) + "'");
      }
    }
  }
  return true;
}

// The names a module's type template gives one layout's fields, in
// declaration order, or an empty list when the module names none. Only a
// debugger reads these: a layout carries offsets and sizes,
// and the template beside it carries what the source called each field.
std::vector<std::string> layoutFieldNames(const ModuleImage& image,
                                          uint32_t typeIndex) {
  if (typeIndex >= image.rmodTypes.size())
    return {};
  // A constructed type is laid out per instantiation; its field names come
  // from the definition it was stamped from.
  const auto& type = image.rmodTypes[typeIndex];
  const auto definition = type.kind == RmodTypeKind::Constructed
      ? type.definitionTypeIndex
      : typeIndex;
  for (const auto& templ : image.rmodTypeTemplates) {
    if (templ.identityTypeIndex != definition)
      continue;
    std::vector<std::string> names(templ.layout.fields.size());
    for (std::size_t index = 0; index < templ.layout.fields.size(); ++index) {
      const auto sid = templ.layout.fields[index].nameSid;
      if (sid < image.stringPool.size())
        names[index] = image.stringPool[sid];
    }
    return names;
  }
  return {};
}

// spec: VM-LOAD-005(1), VM-LOAD-005(2), VM-LOAD-011(2)
bool buildRmodTypeUniverse(
    const std::vector<ModuleImage>& images,
    LoadedProgram& program,
    std::vector<std::vector<RmodRuntimeTypeFacts>>& factsByModule,
    std::string* outError) {
  factsByModule.resize(images.size());
  std::map<std::string, std::pair<std::size_t, std::size_t>> representatives;
  for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    const auto& image = images[moduleIndex];
    if (!buildRmodRuntimeTypeFacts(
            image, factsByModule[moduleIndex], outError)) {
      return false;
    }
    for (std::size_t typeIndex = 0;
         typeIndex < factsByModule[moduleIndex].size();
         ++typeIndex) {
      const auto& typeFacts = factsByModule[moduleIndex][typeIndex];
      const auto [existing, inserted] = representatives.try_emplace(
          typeFacts.key, std::pair{moduleIndex, typeIndex});
      if (!inserted && !typeFacts.isContractIdentity &&
          factsByModule[existing->second.first][existing->second.second]
              .isContractIdentity) {
        existing->second = std::pair{moduleIndex, typeIndex};
      }
    }
  }
  if (representatives.empty())
    return true;

  std::size_t nextRuntimeType = std::max(
      {program.classLayouts.size(), program.typeIsRef.size(),
       program.classVtables.size(), program.runtimeTypes.size(),
       static_cast<std::size_t>(1)});
  std::map<std::string, uint32_t> runtimeIdByKey;
  for (const auto& [key, representative] : representatives) {
    if (nextRuntimeType > std::numeric_limits<uint32_t>::max())
      return setError(outError, "vm.load: runtime type universe is too large");
    runtimeIdByKey.emplace(key, static_cast<uint32_t>(nextRuntimeType++));
  }

  program.runtimeTypes.resize(nextRuntimeType);
  program.runtimeInterfaces.resize(nextRuntimeType);
  program.runtimeClasses.resize(nextRuntimeType);
  program.runtimeTypeKinds.resize(nextRuntimeType, RuntimeTypeKind::Unknown);
  program.typeIsRef.resize(nextRuntimeType, 0);
  program.typeIsCapability.resize(nextRuntimeType, 0);
  program.typeIsShape.resize(nextRuntimeType, 0);
  program.valueLayouts.resize(nextRuntimeType);
  program.classLayouts.resize(nextRuntimeType);
  program.classVtables.resize(nextRuntimeType);
  program.closureFuncs.resize(
      nextRuntimeType,
      FuncRef{std::numeric_limits<uint16_t>::max(), 0});
  program.closureExposedTypeIds.resize(nextRuntimeType, 0);

  for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    const auto& facts = factsByModule[moduleIndex];
    if (facts.empty())
      continue;
    auto& mapping = program.modules[moduleIndex].rmodTypeRuntimeIds;
    mapping.resize(facts.size());
    for (std::size_t typeIndex = 0; typeIndex < facts.size(); ++typeIndex)
      mapping[typeIndex] = runtimeIdByKey.at(facts[typeIndex].key);
  }

  std::map<std::string, RuntimeTypeKind> nominalKinds;
  std::set<std::string> capabilityKeys;
  // Tokens and runtime type witnesses have no `object` carrier, so no shape
  // member may be one.
  std::set<std::string> uncarriedKeys;
  for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    const auto& image = images[moduleIndex];
    const auto& facts = factsByModule[moduleIndex];
    std::set<RmodIntrinsicTypeRole> intrinsicRoles;
    for (const auto& exported : image.rmodExportedTypes) {
      if (exported.provider) continue;
      if (exported.nominalTypeIndex >= facts.size())
        return setError(outError, "vm.load: exported type has no runtime identity");
      if (exported.intrinsicRole > RmodIntrinsicTypeRole::DataView) {
        return setError(outError,
                        "vm.load: exported type has an invalid intrinsic role");
      }
      if (exported.intrinsicRole != RmodIntrinsicTypeRole::Ordinary &&
          !intrinsicRoles.insert(exported.intrinsicRole).second) {
        return setError(outError,
                        "vm.load: module repeats an intrinsic type role");
      }
      const auto& key = facts[exported.nominalTypeIndex].key;
      // A capability is an opaque scalar slot, so its runtime kind is Value even
      // though the prelude declares it as an interface.
      const auto kind = exported.intrinsicRole == RmodIntrinsicTypeRole::Capability
          ? RuntimeTypeKind::Value
          : exportedRuntimeKind(exported.kind);
      if (exported.intrinsicRole == RmodIntrinsicTypeRole::Capability)
        capabilityKeys.insert(key);
      if (exported.intrinsicRole == RmodIntrinsicTypeRole::Capability ||
          exported.intrinsicRole == RmodIntrinsicTypeRole::Token ||
          exported.intrinsicRole == RmodIntrinsicTypeRole::RuntimeTypeWitness)
        uncarriedKeys.insert(key);
      const auto [it, inserted] = nominalKinds.emplace(key, kind);
      if (!inserted && it->second != kind) {
        return setError(outError,
                        "vm.load: nominal type has conflicting runtime kinds");
      }
      const auto roleTypeId = runtimeIdByKey.at(key);
      program.runtimeTypes[roleTypeId].role = exported.intrinsicRole;
      // INTRINSIC-013(1): an opaque byte payload belongs to the one class of its role.
      if (isByteStorageRole(exported.intrinsicRole)) {
        auto& view = program.byteViewTypeIds[static_cast<std::size_t>(exported.intrinsicRole) -
                                             static_cast<std::size_t>(RmodIntrinsicTypeRole::ArrayBuffer)];
        if (exported.kind != RmodExportedTypeKind::Class || exported.bodyIsTemplate)
          return setError(outError, "vm.load: a byte-storage role needs a closed class");
        if (view != 0 && view != roleTypeId)
          return setError(outError, "vm.load: multiple types of one byte-storage role");
        view = roleTypeId;
      }
    }
  }

  std::function<RuntimeTypeKind(std::size_t, std::size_t)> classify =
      [&](std::size_t moduleIndex, std::size_t typeIndex) -> RuntimeTypeKind {
    const auto& image = images[moduleIndex];
    const auto& type = image.rmodTypes[typeIndex];
    switch (type.kind) {
      case RmodTypeKind::BuiltIn:
        return rmodBuiltInRuntimeKind(type.builtInKind);
      case RmodTypeKind::Nominal: {
        const auto found = nominalKinds.find(factsByModule[moduleIndex][typeIndex].key);
        return found == nominalKinds.end() ? RuntimeTypeKind::Reference : found->second;
      }
      case RmodTypeKind::Constructed:
        return classify(moduleIndex, type.definitionTypeIndex);
      case RmodTypeKind::Array:
        return RuntimeTypeKind::Array;
      case RmodTypeKind::Function:
        return RuntimeTypeKind::Function;
      case RmodTypeKind::Union:
        return rmodBuiltInRuntimeKind(RmodBuiltInType::Object);
      case RmodTypeKind::StringChoice:
        return rmodBuiltInRuntimeKind(RmodBuiltInType::String);
      case RmodTypeKind::Tuple:
        // Its heap layout makes it a class once one is merged.
        return RuntimeTypeKind::Reference;
      case RmodTypeKind::Shape:
        return RuntimeTypeKind::Interface;
      case RmodTypeKind::ShapeRecursion:
        return rmodBuiltInRuntimeKind(RmodBuiltInType::Object);
    }
    return RuntimeTypeKind::Unknown;
  };

  for (const auto& [key, representative] : representatives) {
    const auto [moduleIndex, typeIndex] = representative;
    const auto runtimeTypeId = runtimeIdByKey.at(key);
    const auto& image = images[moduleIndex];
    const auto& type = image.rmodTypes[typeIndex];
    auto& descriptor = program.runtimeTypes[runtimeTypeId];
    descriptor.kind = classify(moduleIndex, typeIndex);
    descriptor.displayName = factsByModule[moduleIndex][typeIndex].displayName;
    descriptor.canonicalIdentity = publicClassIdentity(key);
    if (type.kind == RmodTypeKind::Array) {
      descriptor.elementNullable = type.element.nullability == RmodNullability::Nullable;
      descriptor.elementTypeId =
          program.modules[moduleIndex].rmodTypeRuntimeIds[type.element.typeIndex];
    }
    if (descriptor.kind == RuntimeTypeKind::Interface && type.kind == RmodTypeKind::Constructed &&
        type.arguments.size() == 1 &&
        program.runtimeTypes[program.modules[moduleIndex].rmodTypeRuntimeIds[type.definitionTypeIndex]].role ==
            RmodIntrinsicTypeRole::TypedResult) {
      descriptor.resultPayloadTypeId =
          program.modules[moduleIndex].rmodTypeRuntimeIds[type.arguments.front().typeIndex];
    }
    program.runtimeTypeKinds[runtimeTypeId] = descriptor.kind;
    program.typeIsRef[runtimeTypeId] = isReferenceRuntimeKind(descriptor.kind) ? 1 : 0;
    {
      std::size_t definition = typeIndex;
      while (images[moduleIndex].rmodTypes[definition].kind == RmodTypeKind::Constructed)
        definition = images[moduleIndex].rmodTypes[definition].definitionTypeIndex;
      program.typeIsCapability[runtimeTypeId] =
          capabilityKeys.contains(factsByModule[moduleIndex][definition].key) ? 1 : 0;
    }

    // spec: VM-LOAD-016(2) — a shape's slot contract comes from its
    // identity, set before any itable merges, so every class that lists it
    // is held to the identity and none is a first contributor (D2).
    if (type.kind == RmodTypeKind::Shape) {
      if (program.typeIsShape.size() <= runtimeTypeId)
        program.typeIsShape.resize(static_cast<std::size_t>(runtimeTypeId) + 1, 0);
      program.typeIsShape[runtimeTypeId] = 1;
      auto carrierId = [&](ShapeCarrier carrier) -> std::optional<uint32_t> {
        const auto found = runtimeIdByKey.find(
            "B" + std::to_string(static_cast<uint8_t>(shapeCarrierBuiltIn(carrier))));
        if (found == runtimeIdByKey.end())
          return std::nullopt;
        return found->second;
      };
      auto nullability = [](ShapeCarrier carrier) {
        return carrier == ShapeCarrier::Object ? RmodNullability::Nullable
                                               : RmodNullability::NonNullable;
      };
      RuntimeInterfaceType contract;
      contract.isValid = true;
      const auto slots = shapeSlots(image, type);
      for (std::size_t slot = 0; slot < slots.size(); ++slot) {
        RuntimeInterfaceMember member;
        member.slot = static_cast<uint32_t>(slot);
        for (const auto parameter : slots[slot].parameters) {
          const auto id = carrierId(parameter);
          if (!id)
            return setError(outError, "vm.load: a shape's carrier has no runtime type");
          member.parameterTypeIds.push_back(*id);
          member.parameterNullabilities.push_back(nullability(parameter));
          member.parameterPassings.push_back(RmodPassStyle::Value);
          member.parameterMutabilities.push_back(RmodMutability::Immutable);
        }
        const auto result = carrierId(slots[slot].result);
        if (!result)
          return setError(outError, "vm.load: a shape's carrier has no runtime type");
        member.returnTypeId = *result;
        member.returnNullability = nullability(slots[slot].result);
        contract.members.push_back(std::move(member));
      }
      program.runtimeInterfaces[runtimeTypeId] = std::move(contract);
      program.typeIsRef[runtimeTypeId] = 1;
    }

    if (type.kind == RmodTypeKind::BuiltIn) {
      auto assignBuiltIn = [&](uint32_t& destination) {
        if (destination != 0 && destination != runtimeTypeId)
          return false;
        destination = runtimeTypeId;
        return true;
      };
      bool valid = true;
      switch (type.builtInKind) {
        case RmodBuiltInType::Int32:
          valid = assignBuiltIn(program.i32TypeId);
          break;
        case RmodBuiltInType::Boolean:
          valid = assignBuiltIn(program.boolTypeId);
          break;
        case RmodBuiltInType::UInt8:
          valid = assignBuiltIn(program.u8TypeId);
          break;
        case RmodBuiltInType::Float32:
          valid = assignBuiltIn(program.f32TypeId);
          break;
        case RmodBuiltInType::Int64:
          valid = assignBuiltIn(program.i64TypeId);
          break;
        case RmodBuiltInType::Settlement:
          valid = assignBuiltIn(program.settlementTypeId);
          program.typeIsCapability[runtimeTypeId] = 1;
          break;
        case RmodBuiltInType::Float64:
          valid = assignBuiltIn(program.f64TypeId);
          break;
        case RmodBuiltInType::Object:
          valid = assignBuiltIn(program.objectTypeId);
          break;
        case RmodBuiltInType::String:
          valid = assignBuiltIn(program.stringTypeId);
          break;
        case RmodBuiltInType::BigInt:
          valid = assignBuiltIn(program.bigIntTypeId);
          break;
        case RmodBuiltInType::Handle:
          valid = assignBuiltIn(program.handleTypeId);
          break;
        default:
          break;
      }
      if (!valid)
        return setError(outError, "vm.load: built-in has conflicting runtime slots");
    }
  }

  // spec: VM-LOAD-016(1) — a shape member's runtime form is never a token,
  // a capability or a runtime type witness.
  for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    const auto& image = images[moduleIndex];
    const auto& facts = factsByModule[moduleIndex];
    auto uncarried = [&](const RmodClosedTypeUse& use) {
      std::size_t definition = use.typeIndex;
      while (definition < image.rmodTypes.size() &&
             image.rmodTypes[definition].kind == RmodTypeKind::Constructed)
        definition = image.rmodTypes[definition].definitionTypeIndex;
      return definition < facts.size() && uncarriedKeys.contains(facts[definition].key);
    };
    for (const auto& type : image.rmodTypes) {
      if (type.kind != RmodTypeKind::Shape)
        continue;
      for (const auto& member : type.shapeMembers) {
        bool refused = uncarried(member.type);
        for (const auto& parameter : member.parameters)
          refused = refused || uncarried(parameter);
        if (refused)
          return setError(outError, "vm.load: a shape member has no object carrier");
      }
    }
  }

  for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    const auto& image = images[moduleIndex];
    const auto& mapping = program.modules[moduleIndex].rmodTypeRuntimeIds;
    for (const auto& exported : image.rmodExportedTypes) {
      if (exported.provider || exported.kind != RmodExportedTypeKind::Enum)
        continue;
      const auto layout = std::find_if(
          image.rmodTypeLayouts.begin(),
          image.rmodTypeLayouts.end(),
          [&](const RmodModuleTypeLayout& candidate) {
            return candidate.typeIndex == exported.nominalTypeIndex;
          });
      if (layout == image.rmodTypeLayouts.end() ||
          layout->kind != RmodModuleLayoutKind::Enum) {
        return setError(
            outError,
            "vm.load: exported enum has no matching enum layout");
      }
    }
    std::set<uint32_t> layoutTypeIndices;
    for (const auto& layout : image.rmodTypeLayouts) {
      if (layout.typeIndex >= mapping.size())
        return setError(outError, "vm.load: layout type is out of range");
      if (!layoutTypeIndices.insert(layout.typeIndex).second)
        return setError(outError, "vm.load: layout type is duplicated");
      // A tuple's layout is fixed by its elements: every module that uses
      // the tuple carries one, and each must hold exactly one field of each
      // element's runtime type, in order.
      if (const auto& identity = image.rmodTypes[layout.typeIndex];
          identity.kind == RmodTypeKind::Tuple) {
        bool matches = layout.kind == RmodModuleLayoutKind::HeapObject &&
            !layout.isRecord && layout.fields.size() == identity.elements.size();
        for (std::size_t i = 0; matches && i < layout.fields.size(); ++i) {
          const auto fieldType = layout.fields[i].typeIndex;
          const auto& element = identity.elements[i];
          const auto& elementType = image.rmodTypes[element.typeIndex];
          if (fieldType == kRmodNoFieldType || fieldType >= image.rmodErasedTypeClasses.size()) {
            matches = false;
            break;
          }
          // A nullable scalar is stored in its box. Its field names the scalar, or the `handle` a
          // class's field of the same type names.
          const bool isBoxed = element.nullability == RmodNullability::Nullable &&
              elementType.kind == RmodTypeKind::BuiltIn && isRmodScalar(elementType.builtInKind) &&
              layout.fields[i].isReference &&
              image.rmodTypes[fieldType].kind == RmodTypeKind::BuiltIn &&
              image.rmodTypes[fieldType].builtInKind == RmodBuiltInType::Handle;
          matches = isBoxed || image.rmodErasedTypeClasses[fieldType] ==
              image.rmodErasedTypeClasses[element.typeIndex];
        }
        if (!matches)
          return setError(outError, "vm.load: tuple layout does not match its elements");
      }
      const auto runtimeTypeId = mapping[layout.typeIndex];
      // Every laid-out type records where its fields sit, which is what a
      // debugger reads a stopped value through. A struct or record also
      // records each field's exact type just below; a heap object's fields
      // carry only their width and whether they hold a reference.
      if (!layout.fields.empty() || layout.access) {
        ClassFieldTable table{};
        // spec: VM-LOAD-019, RMOD-SECTIONS-007(7). In-process images
        // can arrive without going through the file decoder.
        table.access = layout.access;
        if (table.access && (layout.kind != RmodModuleLayoutKind::HeapObject || layout.isCell || layout.isRecord ||
                             table.access > 31 || ((table.access & 8) && !(table.access & 4))))
          return setError(outError, "vm.load: invalid layout access");
        const bool writes = (table.access & 16) != 0;
        if (writes) {
          if (layout.orderField >= layout.fields.size())
            return setError(outError, "vm.load: missing write order");
          const auto& order = layout.fields[layout.orderField];
          if (order.outputNameSid != UINT32_MAX || order.isCapability || !order.isReference ||
              order.size != 4 || order.alignment != 4 || order.typeIndex >= image.rmodTypes.size())
            return setError(outError, "vm.load: invalid write order slot");
          const auto& type = image.rmodTypes[order.typeIndex];
          if (type.kind != RmodTypeKind::Array || type.element.typeIndex >= image.rmodTypes.size() ||
              image.rmodTypes[type.element.typeIndex].kind != RmodTypeKind::BuiltIn ||
              image.rmodTypes[type.element.typeIndex].builtInKind != RmodBuiltInType::String)
            return setError(outError, "vm.load: write order needs string array");
          table.writeModule = static_cast<uint32_t>(moduleIndex);
        }
        uint32_t longestPrefix = 0;
        std::set<std::pair<uint32_t, uint32_t>> usedBits;
        table.isValid = true;
        for (const auto& field : layout.fields) {
          if (field.offset % sizeof(int32_t) != 0)
            return setError(outError, "vm.load: field offset is not slot-aligned");
          ClassFieldSlot slot{};
          slot.slot = static_cast<uint32_t>(field.offset / sizeof(int32_t));
          slot.byteSize = field.size;
          slot.isReference = field.isReference;
          if (field.typeIndex != kRmodNoFieldType && field.typeIndex < mapping.size())
            slot.typeId = mapping[field.typeIndex];
          if (field.lookupOnly && (!table.access || field.outputNameSid == UINT32_MAX))
            return setError(outError, "vm.load: invalid lookup member");
          if (field.presenceMask || field.presenceField != UINT32_MAX) {
            if (field.presenceField >= layout.fields.size() || !std::has_single_bit(field.presenceMask) ||
                field.outputNameSid == UINT32_MAX || !field.isReference ||
                !usedBits.emplace(field.presenceField, field.presenceMask).second)
              return setError(outError, "vm.load: invalid presence field");
            const auto& word = layout.fields[field.presenceField];
            if (word.isReference || word.isCapability || word.outputNameSid != UINT32_MAX ||
                word.size != 4 || word.alignment != 4 || word.typeIndex >= image.rmodTypes.size() ||
                image.rmodTypes[word.typeIndex].kind != RmodTypeKind::BuiltIn ||
                image.rmodTypes[word.typeIndex].builtInKind != RmodBuiltInType::Int32)
              return setError(outError, "vm.load: invalid presence word");
            slot.presenceSlot = layout.fields[field.presenceField].offset / 4;
            slot.presenceMask = field.presenceMask;
          }
          if (field.outputNameSid != UINT32_MAX) {
            if (field.outputNameSid >= image.stringPool.size() || image.stringPool[field.outputNameSid].empty() ||
                field.isCapability || field.alignment != 4 || !slot.typeId ||
                (!slot.isReference && !(slot.typeId == program.f64TypeId && slot.byteSize == 8) &&
                 !(slot.typeId == program.boolTypeId && slot.byteSize == 4)))
              return setError(outError, "vm.load: invalid output member type");
            auto& names = field.lookupOnly ? table.lookupMembers : table.outputMembers;
            names.emplace_back(image.stringPool[field.outputNameSid], static_cast<uint32_t>(table.fields.size()));
          }
          if (writes && field.outputNameSid != UINT32_MAX) {
            table.orderNames.push_back(field.outputNameSid);
            slot.nameRank = static_cast<uint32_t>(table.orderNames.size());
          }
          if (field.writePrefix) {
            if (!writes || !slot.presenceMask || field.writePrefix < slot.nameRank ||
                image.rmodTypes[field.typeIndex].kind != RmodTypeKind::BuiltIn ||
                image.rmodTypes[field.typeIndex].builtInKind != RmodBuiltInType::Object)
              return setError(outError, "vm.load: invalid optional write");
            slot.writePrefix = field.writePrefix;
            longestPrefix = std::max(longestPrefix, field.writePrefix);
          }
          table.fields.push_back(std::move(slot));
        }
        if (writes != (longestPrefix != 0) || longestPrefix > table.orderNames.size())
          return setError(outError, "vm.load: inconsistent write permissions");
        if (table.access || !table.outputMembers.empty()) {
          // Only a defining module can make fields observable. Validate the
          // complete slot partition against the independent GC map.
          const auto& owner = image.rmodTypes[layout.typeIndex];
          if (owner.kind != RmodTypeKind::Nominal || owner.genericArity ||
              owner.moduleIdentitySid >= image.stringPool.size() ||
              image.moduleNameSid >= image.stringPool.size() ||
              image.stringPool[owner.moduleIdentitySid] != image.stringPool[image.moduleNameSid])
            return setError(outError, "vm.load: output members require a local class");
          auto offset = layout.headerSize;
          size_t ref = 0;
          for (const auto& field : layout.fields) {
            if (field.offset != offset || offset > layout.size || field.size > layout.size - offset ||
                (field.size != 4 && field.size != 8) ||
                (field.isReference && (field.size != 4 || ref >= layout.referenceOffsets.size() ||
                                        layout.referenceOffsets[ref++] != offset)))
              return setError(outError, "vm.load: inconsistent output layout");
            offset += field.size;
          }
          if (offset != layout.size || ref != layout.referenceOffsets.size())
            return setError(outError, "vm.load: inconsistent output reference map");
          table.jsonData = layout.jsonData;
          if (layout.displayPrefixSid != UINT32_MAX)
            table.displayPrefix = image.stringPool.at(layout.displayPrefixSid);
          if (layout.orderField != UINT32_MAX)
            table.orderSlot = layout.fields.at(layout.orderField).offset / 4;
          std::sort(table.outputMembers.begin(), table.outputMembers.end());
          if (!table.lookupMembers.empty()) {
            auto& names = table.lookupMembers;
            names.insert(names.end(), table.outputMembers.begin(), table.outputMembers.end());
            std::sort(names.begin(), names.end());
          }
          const auto& all = table.lookupMembers.empty() ? table.outputMembers : table.lookupMembers;
          for (size_t i = 1; i < all.size(); ++i)
            if (all[i - 1].first == all[i].first)
              return setError(outError, "vm.load: duplicate output member");
          auto& order = table.declarationOrder;
          for (uint32_t i = 0; i < table.outputMembers.size(); ++i) order.push_back(i);
          std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
            return table.outputMembers[a].second < table.outputMembers[b].second;
          });
        }
        if (runtimeTypeId >= program.classFields.size())
          program.classFields.resize(static_cast<std::size_t>(runtimeTypeId) + 1);
        auto& existing = program.classFields[runtimeTypeId];
        // Modules that lay out one class agree on its fields, their recorded
        // types included, whatever the load order: otherwise an importer could
        // restate its base's fields and pass checkClosedClassLayouts.
        if (layout.kind == RmodModuleLayoutKind::HeapObject && existing.isValid &&
            existing != table) {
          return setError(outError,
                          "vm.load: heap layout fields mismatch for runtime type t#" +
                              std::to_string(runtimeTypeId));
        }
        existing = std::move(table);
      }
      if (layout.kind == RmodModuleLayoutKind::Struct || layout.isRecord) {
        StructuralShape shape{};
        shape.isValid = true;
        shape.isRecord = layout.isRecord;
        const auto fieldNames = layoutFieldNames(image, layout.typeIndex);
        for (const auto& field : layout.fields) {
          if (field.typeIndex == kRmodNoFieldType ||
              field.typeIndex >= mapping.size() ||
              field.offset % sizeof(int32_t) != 0) {
            return setError(outError,
                            "vm.load: structural field has no exact type");
          }
          const auto ordinal = shape.fields.size();
          shape.fields.push_back(StructuralField{
              static_cast<uint32_t>(field.offset / sizeof(int32_t)),
              mapping[field.typeIndex],
              ordinal < fieldNames.size() ? fieldNames[ordinal] : std::string{}});
        }
        if (runtimeTypeId >= program.structuralShapes.size())
          program.structuralShapes.resize(static_cast<std::size_t>(runtimeTypeId) + 1);
        program.structuralShapes[runtimeTypeId] = std::move(shape);
      }
      if (layout.kind == RmodModuleLayoutKind::Struct) {
        auto& descriptor = program.runtimeTypes[runtimeTypeId];
        if (descriptor.kind != RuntimeTypeKind::Unknown &&
            descriptor.kind != RuntimeTypeKind::Reference &&
            descriptor.kind != RuntimeTypeKind::Value) {
          return setError(outError,
                          "vm.load: struct layout belongs to a reference type");
        }
        descriptor.kind = RuntimeTypeKind::Value;
        program.runtimeTypeKinds[runtimeTypeId] = RuntimeTypeKind::Value;
        program.typeIsRef[runtimeTypeId] = 0;
      } else if (layout.kind == RmodModuleLayoutKind::HeapObject) {
        auto& descriptor = program.runtimeTypes[runtimeTypeId];
        if (descriptor.kind != RuntimeTypeKind::Unknown &&
            descriptor.kind != RuntimeTypeKind::Reference &&
            descriptor.kind != RuntimeTypeKind::Class) {
          return setError(outError,
                          "vm.load: heap layout belongs to a non-class type");
        }
        descriptor.kind = RuntimeTypeKind::Class;
        program.runtimeTypeKinds[runtimeTypeId] = RuntimeTypeKind::Class;
        program.typeIsRef[runtimeTypeId] = 1;
      } else if (layout.kind == RmodModuleLayoutKind::Enum) {
        const auto& identity = image.rmodTypes[layout.typeIndex];
        const bool ownedNominal =
            identity.kind == RmodTypeKind::Nominal &&
            identity.genericArity == 0 &&
            identity.moduleIdentitySid < image.stringPool.size() &&
            image.moduleNameSid < image.stringPool.size() &&
            image.stringPool[identity.moduleIdentitySid] ==
                image.stringPool[image.moduleNameSid];
        const bool exactI32Shape =
            layout.headerSize == 0 && layout.size == sizeof(int32_t) &&
            layout.alignment == sizeof(int32_t) && layout.fields.empty() &&
            layout.referenceOffsets.empty();
        const auto conflictingExport = std::find_if(
            image.rmodExportedTypes.begin(),
            image.rmodExportedTypes.end(),
            [&](const RmodExportedType& exported) {
              return exported.nominalTypeIndex == layout.typeIndex &&
                  exported.kind != RmodExportedTypeKind::Enum;
            });
        auto& descriptor = program.runtimeTypes[runtimeTypeId];
        if (!ownedNominal || !exactI32Shape ||
            conflictingExport != image.rmodExportedTypes.end() ||
            (descriptor.kind != RuntimeTypeKind::Unknown &&
             descriptor.kind != RuntimeTypeKind::Reference &&
             descriptor.kind != RuntimeTypeKind::Value)) {
          return setError(
              outError,
              "vm.load: enum layout is invalid");
        }
        descriptor.kind = RuntimeTypeKind::Value;
        program.runtimeTypeKinds[runtimeTypeId] = RuntimeTypeKind::Value;
        program.typeIsRef[runtimeTypeId] = 0;
      } else {
        return setError(outError, "vm.load: layout kind is invalid");
      }
      if (!mergeRmodValueLayout(
              program, runtimeTypeId, layout, outError) ||
          !mergeRmodHeapLayout(
              program, runtimeTypeId, layout, moduleIndex, outError)) {
        return false;
      }
    }
  }
  // An enum or struct layout later in the link can settle a nominal
  // type's storage. Check references after every module has contributed.
  for (const auto& table : program.classFields) {
    const auto& names = table.lookupMembers.empty() ? table.outputMembers : table.lookupMembers;
    for (const auto& member : names) {
      const auto& slot = table.fields[member.second];
      if (slot.isReference && (slot.typeId >= program.typeIsRef.size() || !program.typeIsRef[slot.typeId] ||
                              (slot.typeId < program.typeIsCapability.size() && program.typeIsCapability[slot.typeId])))
        return setError(outError, "vm.load: invalid output member type");
    }
  }
  return true;
}

// In-process image producers bypass the file reader. Check type patches at
// admission, including functions without RMOD metadata and unrequested templates.
bool validateModuleTypeOperands(const ModuleImage& image, std::string* outError) {
  auto validate = [&](const std::vector<uint8_t>& code, std::span<const RmodBodyPatchSite> patches,
                      bool linkedNumbers) {
    // A body without a type patch or a possible typed opcode has no sites
    // to check. Its own decoder/verifier diagnoses unrelated bytecode errors.
    if (std::none_of(patches.begin(), patches.end(), [](const auto& patch) {
          return patch.kind == RmodBodyPatchKind::ConstTid;
        }) && std::none_of(code.begin(), code.end(), [&](uint8_t byte) {
          const auto op = static_cast<Op>(byte);
          return isTypedCast(op) || (op == Op::NEW_OBJ && !linkedNumbers);
        }))
      return true;
    std::vector<DecodedInst> instructions;
    uint32_t pc = 0;
    while (pc < code.size()) {
      DecodedInst inst{};
      DecodeError error{};
      if (!decodeInst(code, pc, inst, error))
        return setError(outError, "vm.load: invalid instruction while resolving type operands");
      if (hasTypeOperand(inst.op))
        instructions.push_back(inst);
    }
    return validateRmodTypeOperands(instructions, patches, image.stringPool.size(), outError, linkedNumbers);
  };
  for (std::size_t i = 0; i < image.functions.size(); ++i) {
    std::span<const RmodBodyPatchSite> patches;
    if (i < image.rmodFunctions.size())
      patches = image.rmodFunctions[i].body.patches;
    if (!validate(image.functions[i].code, patches, i >= image.rmodFunctions.size()))
      return false;
  }
  for (const auto& templ : image.rmodTemplates) {
    if (!validate(templ.body.code, templ.body.patches, false))
      return false;
  }
  return true;
}

bool applyRmodTypePatches(ModuleImage& image,
                               const LoadedModule& loaded,
                               std::size_t moduleIndex,
                               const std::function<std::optional<uint32_t>(const RmodTypeReference&)>& resolveType,
                               std::string* outError) {
  if (image.rmodFunctions.size() > image.functions.size()) {
    return setError(outError,
                    "vm.load: function projection is incomplete");
  }

  for (std::size_t functionIndex = 0;
       functionIndex < image.rmodFunctions.size();
       ++functionIndex) {
    const auto& body = image.rmodFunctions[functionIndex].body;
    for (const auto& patch : body.patches) {
      if (patch.kind != RmodBodyPatchKind::ConstTid)
        continue;
      const auto& destination = patch.destination;
      const auto op = static_cast<Op>(image.functions[functionIndex].code[destination.instructionOffset]);
      const auto operandOffset = destination.instructionOffset + typeOperandOffset(op);
      if (patch.type.kind != RmodTypeReferenceKind::Closed ||
          patch.type.closedType.typeIndex >=
              loaded.rmodTypeRuntimeIds.size()) {
        return setError(outError,
                        "vm.load: ordinary rmod ConstTid patch is not closed");
      }
      const auto runtimeTypeId = resolveType(patch.type);
      if (!runtimeTypeId)
        return false;
      // Resolving a constructed type can append instantiated methods and move
      // the function vector. Reacquire its code after that work.
      if (!writeU32(
              image.functions[functionIndex].code, operandOffset, *runtimeTypeId)) {
        return setError(outError,
                        "vm.load: ConstTid patch write is out of range");
      }
    }
  }
  (void)moduleIndex;
  return true;
}

enum class RmodMetadataMergePhase : uint8_t {
  GenericClassBases,
  Complete,
};

bool mergeRmodDispatchAndClosures(
    const std::vector<ModuleImage> &images,
    const std::vector<std::vector<RmodRuntimeTypeFacts>> &factsByModule,
    LoadedProgram &program, RmodMetadataMergePhase phase,
    std::string *outError) {
  const auto unsetModule = std::numeric_limits<uint16_t>::max();
  std::set<uint32_t> requiredDispatchTypes;
  std::set<uint32_t> contributedDispatchTypes;
  if (phase == RmodMetadataMergePhase::GenericClassBases) {
    for (std::size_t moduleIndex = 0; moduleIndex < images.size();
         ++moduleIndex) {
      const auto &image = images[moduleIndex];
      const auto &mapping =
          program.modules[moduleIndex].rmodTypeRuntimeIds;
      for (const auto &templ : image.rmodTypeTemplates) {
        if (templ.kind != RmodTypeTemplateKind::Class || !templ.baseType ||
            templ.baseType->kind != RmodTypeReferenceKind::Closed ||
            templ.baseType->closedType.typeIndex >=
                image.rmodTypes.size() ||
            templ.baseType->closedType.typeIndex >= mapping.size()) {
          continue;
        }
        const auto &base =
            image.rmodTypes[templ.baseType->closedType.typeIndex];
        if (base.kind == RmodTypeKind::Nominal && base.genericArity == 0) {
          requiredDispatchTypes.insert(
              mapping[templ.baseType->closedType.typeIndex]);
        }
      }
    }

    bool addedBase = true;
    while (addedBase) {
      addedBase = false;
      for (std::size_t moduleIndex = 0; moduleIndex < images.size();
           ++moduleIndex) {
        const auto &image = images[moduleIndex];
        const auto &mapping =
            program.modules[moduleIndex].rmodTypeRuntimeIds;
        for (const auto &dispatch : image.rmodDispatchTables) {
          if (dispatch.classTypeIndex >= mapping.size() ||
              !requiredDispatchTypes.contains(
                  mapping[dispatch.classTypeIndex]) ||
              !dispatch.baseTypeIndex ||
              *dispatch.baseTypeIndex >= mapping.size()) {
            continue;
          }
          addedBase =
              requiredDispatchTypes.insert(mapping[*dispatch.baseTypeIndex])
                  .second ||
              addedBase;
        }
      }
    }
  }
  const auto shouldMergeDispatch = [&](uint32_t typeId) {
    return phase == RmodMetadataMergePhase::Complete ||
           requiredDispatchTypes.contains(typeId);
  };
  auto assignDispatchKind = [&](uint32_t typeId, RuntimeTypeKind expected,
                                std::string_view description) {
    if (typeId >= program.runtimeTypes.size() ||
        typeId >= program.runtimeTypeKinds.size()) {
      return setError(outError, "vm.load: " +
                                    std::string(description) +
                                    " runtime slot is out of range");
    }
    const auto current = runtimeTypeKind(program, typeId);
    if (current != RuntimeTypeKind::Unknown &&
        current != RuntimeTypeKind::Reference && current != expected) {
      return setError(outError, "vm.load: " +
                                    std::string(description) +
                                    " has a conflicting runtime kind");
    }
    program.runtimeTypeKinds[typeId] = expected;
    program.runtimeTypes[typeId].kind = expected;
    program.typeIsRef[typeId] = 1;
    return true;
  };

  // spec: VM-GEN-010(9) — a table with an Inherited target binds its base's
  // projected slots, so it is merged once its base's dispatch is complete:
  // every other table first, then those in passes, each base before the
  // classes that inherit from it.
  auto inheritsDispatch = [](const RmodModuleClassDispatch &dispatch) {
    const auto inherited = [](const RmodDispatchTarget &target) {
      return target.kind == RmodDispatchTargetKind::Inherited;
    };
    return std::any_of(dispatch.vtable.begin(), dispatch.vtable.end(), inherited) ||
           std::any_of(dispatch.interfaces.begin(), dispatch.interfaces.end(),
                       [&](const RmodModuleInterfaceDispatch &interfaceDispatch) {
                         return std::any_of(interfaceDispatch.methods.begin(),
                                            interfaceDispatch.methods.end(), inherited);
                       });
  };
  std::set<uint32_t> pendingInheritedTypes;
  for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    const auto &mapping = program.modules[moduleIndex].rmodTypeRuntimeIds;
    for (const auto &dispatch : images[moduleIndex].rmodDispatchTables) {
      if (dispatch.classTypeIndex < mapping.size() && inheritsDispatch(dispatch) &&
          shouldMergeDispatch(mapping[dispatch.classTypeIndex]))
        pendingInheritedTypes.insert(mapping[dispatch.classTypeIndex]);
    }
  }
  if (phase == RmodMetadataMergePhase::GenericClassBases && !pendingInheritedTypes.empty()) {
    return setError(outError,
                    "vm.load: a class template's closed base cannot inherit "
                    "dispatch from a constructed class");
  }
  bool mergedInherited = false;
  std::optional<std::unordered_map<std::string_view, uint32_t>> runtimeTypeByKey;

  auto mergeModuleDispatch = [&](std::size_t moduleIndex, bool inheritedPass) -> bool {
    const auto &image = images[moduleIndex];
    const auto &loadedModule = program.modules[moduleIndex];
    const auto &mapping = loadedModule.rmodTypeRuntimeIds;
    if (mapping.empty())
      return true;

    auto resolveDispatchTarget =
        [&](const RmodDispatchTarget &target,
            std::string_view table) -> std::optional<FuncRef> {
      if (target.kind == RmodDispatchTargetKind::Local) {
        if (target.index >= image.functions.size() ||
            target.index > std::numeric_limits<uint16_t>::max() ||
            moduleIndex > std::numeric_limits<uint16_t>::max()) {
          setError(outError, "vm.load: " + std::string(table) +
                                 " function is out of range");
          return std::nullopt;
        }
        return FuncRef{static_cast<uint16_t>(moduleIndex),
                       static_cast<uint16_t>(target.index)};
      }
      if (target.kind != RmodDispatchTargetKind::Imported ||
          target.index >= image.rmodImports.size() ||
          target.index >= image.imports.size() ||
          target.index >= loadedModule.resolvedFuncImports.size() ||
          image.rmodImports[target.index].kind !=
              RmodImportKind::Callable ||
          !image.rmodImports[target.index].genericParameters.empty() ||
          image.imports[target.index].kind != ModuleSymbolKind::Func) {
        setError(outError, "vm.load: " + std::string(table) +
                               " callable import is invalid");
        return std::nullopt;
      }
      const auto resolved = loadedModule.resolvedFuncImports[target.index];
      if (resolved.moduleIndex >= images.size() ||
          resolved.funcIndex >= images[resolved.moduleIndex].functions.size()) {
        setError(outError, "vm.load: " + std::string(table) +
                               " callable import target is out of range");
        return std::nullopt;
      }
      return resolved;
    };

    auto projectDispatchSignature =
        [&](const RmodFunctionSignature &signature,
            const std::vector<uint32_t> &types, uint32_t slot,
            std::string_view table)
        -> std::optional<RuntimeDispatchSignature> {
      RuntimeDispatchSignature projected;
      projected.slot = slot;
      projected.parameterTypeIds.reserve(signature.parameters.size());
      projected.parameterNullabilities.reserve(signature.parameters.size());
      projected.parameterPassings.reserve(signature.parameters.size());
      projected.parameterMutabilities.reserve(signature.parameters.size());
      for (const auto &parameter : signature.parameters) {
        if (parameter.type.typeIndex >= types.size()) {
          setError(outError, "vm.load: closed " +
                                 std::string(table) +
                                 " signature type is out of range");
          return std::nullopt;
        }
        projected.parameterTypeIds.push_back(types[parameter.type.typeIndex]);
        projected.parameterNullabilities.push_back(
            parameter.type.nullability);
        projected.parameterPassings.push_back(parameter.passing);
        projected.parameterMutabilities.push_back(parameter.mutability);
      }
      if (signature.returnType.typeIndex >= types.size()) {
        setError(outError, "vm.load: closed " +
                               std::string(table) +
                               " signature type is out of range");
        return std::nullopt;
      }
      projected.returnTypeId = types[signature.returnType.typeIndex];
      projected.returnNullability = signature.returnType.nullability;
      return projected;
    };

    auto dispatchSignaturesMatch =
        [&](const RmodFunctionSignature &expected,
            const std::vector<uint32_t> &expectedTypes,
            const RmodFunctionSignature &actual,
            const std::vector<uint32_t> &actualTypes) {
      if (actual.parameters.size() != expected.parameters.size())
        return false;
      for (std::size_t index = 0; index < actual.parameters.size(); ++index) {
        const auto &actualParameter = actual.parameters[index];
        const auto &expectedParameter = expected.parameters[index];
        if (actualParameter.type.typeIndex >= actualTypes.size() ||
            expectedParameter.type.typeIndex >= expectedTypes.size() ||
            actualTypes[actualParameter.type.typeIndex] !=
                expectedTypes[expectedParameter.type.typeIndex] ||
            actualParameter.type.nullability !=
                expectedParameter.type.nullability ||
            actualParameter.passing != expectedParameter.passing ||
            actualParameter.mutability != expectedParameter.mutability) {
          return false;
        }
      }
      return actual.returnType.typeIndex < actualTypes.size() &&
             expected.returnType.typeIndex < expectedTypes.size() &&
             actualTypes[actual.returnType.typeIndex] ==
                 expectedTypes[expected.returnType.typeIndex] &&
             actual.returnType.nullability == expected.returnType.nullability;
    };

    for (const auto &dispatch : image.rmodDispatchTables) {
      if (dispatch.classTypeIndex >= mapping.size())
        return setError(
            outError, "vm.load: class dispatch type is out of range");
      const auto classTypeId = mapping[dispatch.classTypeIndex];
      if (classTypeId >= program.classVtables.size()) {
        return setError(
            outError, "vm.load: class dispatch slot is out of range");
      }
      if (!shouldMergeDispatch(classTypeId))
        continue;
      // Each inheriting pass reads every table again, and a chain of classes
      // listed leaf first takes one pass per class: the passes draw on the
      // load's work allowance, so the chain is refused before it is costly.
      if (inheritedPass && loaderWork)
        loaderWork->charge(1 + dispatch.vtable.size() + dispatch.interfaces.size());
      if (inheritsDispatch(dispatch) != inheritedPass)
        continue;
      if (inheritedPass) {
        // Merged once, after its base: a base still pending waits for a later pass.
        if (!pendingInheritedTypes.contains(classTypeId) ||
            (dispatch.baseTypeIndex && *dispatch.baseTypeIndex < mapping.size() &&
             pendingInheritedTypes.contains(mapping[*dispatch.baseTypeIndex])))
          continue;
        pendingInheritedTypes.erase(classTypeId);
        mergedInherited = true;
      }
      if (!assignDispatchKind(classTypeId, RuntimeTypeKind::Class,
                              "class dispatch target"))
        return false;
      auto projected = ClassVtables{};
      if (dispatch.baseTypeIndex) {
        if (*dispatch.baseTypeIndex >= mapping.size() ||
            *dispatch.baseTypeIndex >= image.rmodTypes.size())
          return setError(outError,
                          "vm.load: base type is out of range");
        // spec: VM-GEN-010(9) — a closed class may derive from a closed
        // constructed class, once it is stamped; it names the stamped base's
        // slots by Inherited targets. A generic definition
        // itself is never a base.
        const auto& baseIdentity = image.rmodTypes[*dispatch.baseTypeIndex];
        if (baseIdentity.kind == RmodTypeKind::Nominal &&
            baseIdentity.genericArity != 0) {
          return setError(outError,
                          "vm.load: a closed class cannot derive from a "
                          "generic definition");
        }
        if (baseIdentity.kind == RmodTypeKind::Constructed) {
          const auto constructedBase = mapping[*dispatch.baseTypeIndex];
          if (phase != RmodMetadataMergePhase::Complete ||
              constructedBase >= program.runtimeClasses.size() ||
              !program.runtimeClasses[constructedBase].isValid) {
            return setError(outError,
                            "vm.load: a closed class's constructed base is "
                            "not instantiated");
          }
        }
        projected.baseTypeId = mapping[*dispatch.baseTypeIndex];
        if (!assignDispatchKind(projected.baseTypeId, RuntimeTypeKind::Class,
                                "dispatch base type"))
          return false;
      }
      if (dispatch.vtableSignatures.size() != dispatch.vtable.size()) {
        return setError(outError,
                        "vm.load: closed vtable shape mismatch");
      }
      projected.vtableSignatures.reserve(dispatch.vtable.size());
      projected.vtable.reserve(dispatch.vtable.size());
      for (std::size_t slot = 0; slot < dispatch.vtable.size(); ++slot) {
        const auto &target = dispatch.vtable[slot];
        if (target.kind == RmodDispatchTargetKind::Inherited) {
          // spec: VM-GEN-010(9) — the base's implementation of the slot, at
          // the base slot's signature (checked against the base below).
          if (projected.baseTypeId == 0 ||
              projected.baseTypeId >= program.classVtables.size() ||
              slot >= program.classVtables[projected.baseTypeId].vtable.size()) {
            return setError(outError,
                            "vm.load: closed Inherited vtable target has no "
                            "base slot");
          }
          const auto projectedSignature = projectDispatchSignature(
              dispatch.vtableSignatures[slot], mapping,
              static_cast<uint32_t>(slot), "vtable");
          if (!projectedSignature)
            return false;
          projected.vtableSignatures.push_back(*projectedSignature);
          projected.vtable.push_back(
              program.classVtables[projected.baseTypeId].vtable[slot]);
          continue;
        }
        const auto resolved = resolveDispatchTarget(target, "vtable");
        if (!resolved)
          return false;
        if (resolved->moduleIndex >= images.size() ||
            resolved->funcIndex >=
                images[resolved->moduleIndex].rmodFunctions.size()) {
          return setError(
              outError,
              "vm.load: closed vtable signature mismatch");
        }
        const auto &expected = dispatch.vtableSignatures[slot];
        const auto &actual = images[resolved->moduleIndex]
            .rmodFunctions[resolved->funcIndex]
            .signature;
        const auto &targetTypes = program.modules[resolved->moduleIndex]
            .rmodTypeRuntimeIds;
        if (!dispatchSignaturesMatch(expected, mapping, actual, targetTypes)) {
          return setError(
              outError,
              "vm.load: closed vtable signature mismatch");
        }
        const auto projectedSignature = projectDispatchSignature(
            expected, mapping, static_cast<uint32_t>(slot), "vtable");
        if (!projectedSignature)
          return false;
        projected.vtableSignatures.push_back(*projectedSignature);
        projected.vtable.push_back(*resolved);
      }
      std::set<uint32_t> interfaceTypeIds;
      for (const auto &interfaceDispatch : dispatch.interfaces) {
        if (interfaceDispatch.interfaceTypeIndex >= mapping.size()) {
          return setError(
              outError,
              "vm.load: interface dispatch type is out of range");
        }
        ItableEntry entry{};
        entry.ifaceTypeId = mapping[interfaceDispatch.interfaceTypeIndex];
        if (!assignDispatchKind(entry.ifaceTypeId, RuntimeTypeKind::Interface,
                                "interface dispatch target"))
          return false;
        if (!interfaceTypeIds.insert(entry.ifaceTypeId).second) {
          return setError(
              outError,
              "vm.load: interface dispatch target is duplicated");
        }
        if (interfaceDispatch.signatures.size() !=
                interfaceDispatch.methods.size() ||
            entry.ifaceTypeId >= program.runtimeInterfaces.size()) {
          return setError(
              outError,
              "vm.load: closed interface dispatch shape mismatch");
        }
        RuntimeInterfaceType encodedInterface;
        encodedInterface.isValid = true;
        encodedInterface.members.reserve(interfaceDispatch.signatures.size());
        for (std::size_t slot = 0;
             slot < interfaceDispatch.signatures.size();
             ++slot) {
          const auto &signature = interfaceDispatch.signatures[slot];
          RuntimeInterfaceMember member;
          member.slot = static_cast<uint32_t>(slot);
          member.parameterTypeIds.reserve(signature.parameters.size());
          member.parameterNullabilities.reserve(signature.parameters.size());
          member.parameterPassings.reserve(signature.parameters.size());
          member.parameterMutabilities.reserve(signature.parameters.size());
          for (const auto &parameter : signature.parameters) {
            if (parameter.type.typeIndex >= mapping.size()) {
              return setError(
                  outError,
                  "vm.load: closed interface dispatch signature "
                  "type is out of range");
            }
            member.parameterTypeIds.push_back(
                mapping[parameter.type.typeIndex]);
            member.parameterNullabilities.push_back(
                parameter.type.nullability);
            member.parameterPassings.push_back(parameter.passing);
            member.parameterMutabilities.push_back(parameter.mutability);
          }
          if (signature.returnType.typeIndex >= mapping.size()) {
            return setError(
                outError,
                "vm.load: closed interface dispatch signature "
                "type is out of range");
          }
          member.returnTypeId = mapping[signature.returnType.typeIndex];
          member.returnNullability = signature.returnType.nullability;
          encodedInterface.members.push_back(std::move(member));
        }
        auto &runtimeInterface = program.runtimeInterfaces[entry.ifaceTypeId];
        if (runtimeInterface.isValid) {
          if (runtimeInterface.members.size() !=
              encodedInterface.members.size()) {
            return setError(
                outError,
                "vm.load: closed interface dispatch contract "
                "conflict");
          }
          for (std::size_t slot = 0;
               slot < runtimeInterface.members.size();
               ++slot) {
            const auto &left = runtimeInterface.members[slot];
            const auto &right = encodedInterface.members[slot];
            if (left.slot != right.slot ||
                left.parameterTypeIds != right.parameterTypeIds ||
                left.parameterNullabilities !=
                    right.parameterNullabilities ||
                left.parameterPassings != right.parameterPassings ||
                left.parameterMutabilities != right.parameterMutabilities ||
                left.returnTypeId != right.returnTypeId ||
                left.returnNullability != right.returnNullability) {
              return setError(
                  outError,
                  "vm.load: closed interface dispatch contract "
                  "conflict");
            }
          }
        } else {
          runtimeInterface = encodedInterface;
        }
        entry.itableIndex =
            static_cast<uint32_t>(projected.itableMethods.size());
        if (interfaceDispatch.methods.size() >
            std::numeric_limits<uint16_t>::max()) {
          return setError(outError,
                          "vm.load: interface table is too large");
        }
        entry.methodCount =
            static_cast<uint16_t>(interfaceDispatch.methods.size());
        projected.itableOffsets.push_back(entry);
        for (std::size_t slot = 0;
             slot < interfaceDispatch.methods.size();
             ++slot) {
          const auto &target = interfaceDispatch.methods[slot];
          if (target.kind == RmodDispatchTargetKind::Inherited) {
            // spec: VM-GEN-010(9) — the base's itable entry for this
            // interface, at the same slot.
            const ClassVtables *base =
                projected.baseTypeId != 0 &&
                        projected.baseTypeId < program.classVtables.size()
                    ? &program.classVtables[projected.baseTypeId]
                    : nullptr;
            const auto inherited = base == nullptr
                ? std::vector<ItableEntry>::const_iterator{}
                : std::find_if(base->itableOffsets.begin(), base->itableOffsets.end(),
                               [&](const ItableEntry &candidate) {
                                 return candidate.ifaceTypeId == entry.ifaceTypeId;
                               });
            if (base == nullptr || inherited == base->itableOffsets.end() ||
                slot >= inherited->methodCount ||
                inherited->itableIndex + slot >= base->itableMethods.size()) {
              return setError(outError,
                              "vm.load: closed Inherited interface target "
                              "has no base slot");
            }
            projected.itableMethods.push_back(
                base->itableMethods[inherited->itableIndex + slot]);
            continue;
          }
          const auto resolved = resolveDispatchTarget(target, "itable");
          if (!resolved)
            return false;
          if (resolved->moduleIndex >= images.size() ||
              resolved->funcIndex >=
                  images[resolved->moduleIndex].rmodFunctions.size()) {
            return setError(
                outError,
                "vm.load: closed interface dispatch signature "
                "mismatch");
          }
          const auto &expected = interfaceDispatch.signatures[slot];
          const auto &signature = images[resolved->moduleIndex]
              .rmodFunctions[resolved->funcIndex]
              .signature;
          const auto &targetTypes = program.modules[resolved->moduleIndex]
              .rmodTypeRuntimeIds;
          if (!dispatchSignaturesMatch(
                  expected, mapping, signature, targetTypes)) {
            return setError(
                outError,
                "vm.load: closed interface dispatch signature "
                "mismatch");
          }
          projected.itableMethods.push_back(*resolved);
        }
      }

      auto &existing = program.classVtables[classTypeId];
      if ((!contributedDispatchTypes.insert(classTypeId).second ||
           !existing.vtableSignatures.empty() || !existing.vtable.empty() ||
           !existing.itableOffsets.empty() ||
           !existing.itableMethods.empty() || existing.baseTypeId != 0) &&
          (existing.baseTypeId != projected.baseTypeId ||
           existing.vtableSignatures != projected.vtableSignatures ||
           existing.vtable != projected.vtable ||
           existing.itableOffsets != projected.itableOffsets ||
           existing.itableMethods != projected.itableMethods)) {
        return setError(outError,
                        "vm.load: class dispatch tables conflict");
      }
      existing = std::move(projected);
    }

    if (phase == RmodMetadataMergePhase::Complete && !inheritedPass) {
      for (const auto &closure : image.rmodClosures) {
        if (closure.environmentTypeIndex >= mapping.size() ||
            closure.functionIndex >= image.functions.size() ||
            closure.functionIndex > std::numeric_limits<uint16_t>::max() ||
            closure.functionIndex >= image.rmodFunctions.size()) {
          return setError(outError,
                          "vm.load: closure is out of range");
        }
        const auto environmentTypeId = mapping[closure.environmentTypeIndex];
        const FuncRef body{static_cast<uint16_t>(moduleIndex),
                           static_cast<uint16_t>(closure.functionIndex)};
        const auto &signature =
            image.rmodFunctions[closure.functionIndex].signature;
        if (signature.parameters.empty()) {
          return setError(outError, "vm.load: closure signature has "
                                    "no environment parameter");
        }
        const auto &environmentParameter = signature.parameters.front();
        if (environmentParameter.type.typeIndex >=
                factsByModule[moduleIndex].size() ||
            factsByModule[moduleIndex][environmentParameter.type.typeIndex]
                    .key !=
                factsByModule[moduleIndex][closure.environmentTypeIndex].key) {
          return setError(
              outError,
              "vm.load: closure environment parameter does not match "
              "its environment type");
        }
        const auto functionKey =
            rmodFunctionTypeKey(signature, factsByModule[moduleIndex], 1);
        if (functionKey.empty())
          return setError(outError,
                          "vm.load: closure signature is invalid");
        // The type that key names, in any module: the first in module and
        // table order, as a search of every table would find it. The keys
        // are indexed once, since a search for each closure would cost the
        // closures times the types.
        if (!runtimeTypeByKey) {
          runtimeTypeByKey.emplace();
          for (std::size_t candidateModule = 0; candidateModule < factsByModule.size(); ++candidateModule) {
            const auto &candidateFacts = factsByModule[candidateModule];
            const auto &candidateIds = program.modules[candidateModule].rmodTypeRuntimeIds;
            for (std::size_t candidateType = 0;
                 candidateType < candidateFacts.size() && candidateType < candidateIds.size(); ++candidateType) {
              if (candidateIds[candidateType] != 0)
                runtimeTypeByKey->emplace(candidateFacts[candidateType].key, candidateIds[candidateType]);
            }
          }
        }
        const auto exposed = runtimeTypeByKey->find(functionKey);
        const uint32_t exposedTypeId = exposed == runtimeTypeByKey->end() ? 0 : exposed->second;
        if (exposedTypeId == 0) {
          return setError(
              outError,
              "vm.load: closure function type is not interned");
        }

        if (environmentTypeId < program.closureFuncs.size()) {
          const auto &existing = program.closureFuncs[environmentTypeId];
          if (existing.moduleIndex != unsetModule &&
              (existing.moduleIndex != body.moduleIndex ||
               existing.funcIndex != body.funcIndex)) {
            return setError(outError,
                            "vm.load: duplicate closure type");
          }
        }
        if (environmentTypeId < program.closureExposedTypeIds.size() &&
            program.closureExposedTypeIds[environmentTypeId] != 0 &&
            program.closureExposedTypeIds[environmentTypeId] != exposedTypeId) {
          return setError(
              outError,
              "vm.load: closure has conflicting function types");
        }

        if (environmentTypeId >= program.closureFuncs.size()) {
          program.closureFuncs.resize(
              static_cast<std::size_t>(environmentTypeId) + 1,
              FuncRef{unsetModule, 0});
        }
        if (environmentTypeId >= program.closureExposedTypeIds.size()) {
          program.closureExposedTypeIds.resize(
              static_cast<std::size_t>(environmentTypeId) + 1, 0);
        }
        program.closureFuncs[environmentTypeId] = body;
        program.closureExposedTypeIds[environmentTypeId] = exposedTypeId;
      }
    }
    return true;
  };

  for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    if (!mergeModuleDispatch(moduleIndex, false))
      return false;
  }
  while (!pendingInheritedTypes.empty()) {
    mergedInherited = false;
    for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
      if (!mergeModuleDispatch(moduleIndex, true))
        return false;
    }
    if (!mergedInherited) {
      return setError(outError,
                      "vm.load: closed Inherited dispatch has no complete base");
    }
  }

  // Imported closed dispatch entries are inherited implementations, never
  // arbitrary cross-module call targets. Validate them after every closed
  // table has been projected so module input order cannot affect the result.
  for (std::size_t moduleIndex = 0; moduleIndex < images.size();
       ++moduleIndex) {
    const auto &image = images[moduleIndex];
    const auto &mapping = program.modules[moduleIndex].rmodTypeRuntimeIds;
    auto ownerIsInHierarchy = [&](const RmodDispatchTarget &target,
                                  uint32_t baseTypeId) {
      if (target.kind != RmodDispatchTargetKind::Imported ||
          target.index >= image.rmodImports.size()) {
        return false;
      }
      const auto &imported = image.rmodImports[target.index];
      if (imported.kind != RmodImportKind::Callable ||
          imported.target.ownerKind != RmodFunctionOwnerKind::Type ||
          imported.target.declarationKind !=
              RmodSymbolDeclarationKind::InstanceMethod ||
          imported.target.ownerTypeIndex >= mapping.size()) {
        return false;
      }
      const auto ownerTypeId = mapping[imported.target.ownerTypeIndex];
      std::set<uint32_t> visited;
      for (auto current = baseTypeId;
           current != 0 && current < program.classVtables.size() &&
           visited.insert(current).second;
           current = program.classVtables[current].baseTypeId) {
        if (current == ownerTypeId)
          return true;
      }
      return false;
    };

    for (const auto &source : image.rmodDispatchTables) {
      if (source.classTypeIndex >= mapping.size())
        return setError(
            outError,
            "vm.load: dispatch validation type is out of range");
      const auto classTypeId = mapping[source.classTypeIndex];
      if (classTypeId >= program.classVtables.size())
        return setError(
            outError,
            "vm.load: dispatch validation slot is out of range");
      if (!shouldMergeDispatch(classTypeId))
        continue;
      const auto &projected = program.classVtables[classTypeId];
      if (projected.baseTypeId != 0) {
        if (projected.baseTypeId >= program.classVtables.size()) {
          return setError(
              outError,
              "vm.load: inherited vtable signature base is out of "
              "range");
        }
        const auto &base = program.classVtables[projected.baseTypeId];
        const auto inheritedSlots =
            std::min(base.vtable.size(), projected.vtable.size());
        if (base.vtableSignatures.size() < inheritedSlots ||
            projected.vtableSignatures.size() < inheritedSlots) {
          return setError(
              outError,
              "vm.load: inherited vtable signature metadata is "
              "incomplete");
        }
        for (std::size_t slot = 0; slot < inheritedSlots; ++slot) {
          if (base.vtableSignatures[slot] !=
              projected.vtableSignatures[slot]) {
            return setError(
                outError,
                "vm.load: inherited vtable signature does not "
                "match its base slot");
          }
        }
      }
      // spec: VM-GEN-010(9) — over a constructed base, the class lists
      // every interface its base lists, as a class template over one does
      // (VM-GEN-010(7)): an interface lookup reads only the exact class's
      // table.
      if (projected.baseTypeId != 0 &&
          projected.baseTypeId < program.runtimeTypes.size() &&
          program.runtimeTypes[projected.baseTypeId].classTemplateTypeId != 0 &&
          projected.baseTypeId < program.classVtables.size()) {
        for (const auto &inherited :
             program.classVtables[projected.baseTypeId].itableOffsets) {
          if (std::none_of(projected.itableOffsets.begin(), projected.itableOffsets.end(),
                           [&](const ItableEntry &entry) {
                             return entry.ifaceTypeId == inherited.ifaceTypeId;
                           })) {
            return setError(outError,
                            "vm.load: Class does not repeat its base's interface");
          }
        }
      }
      for (std::size_t slot = 0; slot < source.vtable.size(); ++slot) {
        const auto &target = source.vtable[slot];
        if (target.kind != RmodDispatchTargetKind::Imported)
          continue;
        if (!ownerIsInHierarchy(target, projected.baseTypeId) ||
            projected.baseTypeId >= program.classVtables.size() ||
            slot >= projected.vtable.size() ||
            slot >= program.classVtables[projected.baseTypeId].vtable.size() ||
            projected.vtable[slot] !=
                program.classVtables[projected.baseTypeId].vtable[slot]) {
          return setError(outError, "vm.load: imported vtable target "
                                    "does not match its base slot");
        }
      }

      if (source.interfaces.size() != projected.itableOffsets.size()) {
        return setError(
            outError,
            "vm.load: imported itable validation shape mismatch");
      }
      for (std::size_t interfaceIndex = 0;
           interfaceIndex < source.interfaces.size(); ++interfaceIndex) {
        const auto &sourceInterface = source.interfaces[interfaceIndex];
        const auto &projectedInterface =
            projected.itableOffsets[interfaceIndex];
        for (std::size_t slot = 0; slot < sourceInterface.methods.size();
             ++slot) {
          const auto &target = sourceInterface.methods[slot];
          if (target.kind != RmodDispatchTargetKind::Imported)
            continue;
          if (!ownerIsInHierarchy(target, projected.baseTypeId) ||
              projectedInterface.itableIndex > projected.itableMethods.size() ||
              slot >= projected.itableMethods.size() -
                          projectedInterface.itableIndex) {
            return setError(outError, "vm.load: imported itable "
                                      "target is outside its base hierarchy");
          }
          const auto implementation =
              projected.itableMethods[projectedInterface.itableIndex + slot];
          if (projected.baseTypeId >= program.classVtables.size())
            continue;
          const auto &base = program.classVtables[projected.baseTypeId];
          for (const auto &inherited : base.itableOffsets) {
            if (inherited.ifaceTypeId != projectedInterface.ifaceTypeId)
              continue;
            if (slot >= inherited.methodCount ||
                inherited.itableIndex > base.itableMethods.size() ||
                slot >= base.itableMethods.size() - inherited.itableIndex ||
                base.itableMethods[inherited.itableIndex + slot] !=
                    implementation) {
              return setError(outError, "vm.load: imported itable "
                                        "target does not match its base slot");
            }
            break;
          }
        }
      }
    }
  }
  return true;
}

using TokenSiteTable = std::shared_ptr<const VmFunction::TokenSites>;
using SymbolKey = std::function<std::optional<std::string>(std::size_t, const RmodSymbolIdentity&)>;

bool bindTokenSites(std::size_t module, const ModuleImage& image,
                    const std::vector<RmodBodyRelocationSite>& relocations,
                    const std::vector<uint8_t>& code, const SymbolKey& symbolKey,
                    const std::unordered_map<std::string, uint32_t>& imports,
                    const LoadedProgram& program, TokenSiteTable& table, std::string* outError) {
  VmFunction::TokenSites sites;
  for (const auto& relocation : relocations) {
    if (relocation.kind != RmodBodyRelocationKind::TokenIndex)
      continue;
    const auto key = symbolKey(module, relocation.token);
    const auto imported = key ? imports.find(*key) : imports.end();
    if (imported == imports.end())
      return setError(outError, "vm.load: token relocation has no matching token import");
    if (relocation.destination.operandOrdinal != 1 ||
        !sites.emplace(relocation.destination.instructionOffset, imported->second).second)
      return setError(outError, "vm.load: invalid or duplicate token relocation site");
  }
  // Walk instruction boundaries once, even in templates the program never stamps.
  // A raw index addresses only this module's own definitions.
  auto site = sites.begin();
  uint32_t pc = 0;
  while (pc < code.size()) {
    DecodedInst inst{};
    DecodeError error{};
    if (!decodeInst(code, pc, inst, error))
      return setError(outError, error == DecodeError::InvalidOp ? "vm.load: a function uses " + invalidOpText(inst.opByte) : "vm.load: truncated instruction in token operand scan");
    chargeLoaderWork(pc - inst.startPc);
    if (site != sites.end() && site->first < inst.startPc)
      return setError(outError, "vm.load: token relocation is not at an instruction boundary");
    // This scan also covers templates that are never instantiated.
    if (inst.op == Op::CALL_INTRINSIC && isRetiredIntrinsicId(inst.a))
      return setError(outError, "vm.load: retired intrinsic " + std::string(intrinsicName(inst.a)) +
                      " (" + std::to_string(inst.a) + "); recompile the module");
    if (inst.op == Op::CALL_INTRINSIC && inst.a == static_cast<uint16_t>(IntrinsicId::ProviderCreate))
      return setError(outError, "vm.load: provider_create intrinsic must use PROVIDER_CREATE");
    if (site != sites.end() && site->first == inst.startPc) {
      if (inst.op != Op::PROVIDERS || inst.uimm != 0)
        return setError(outError, "vm.load: token relocation requires a PROVIDERS placeholder");
      // spec: RMOD-SECTIONS-011(2), VM-VER-021(1)
      const auto kind = program.tokens[site->second].kind;
      if (kind != RmodTokenKind::Provision)
        return setError(outError, "vm.load: PROVIDERS requires a provision token");
      ++site;
    } else if (inst.op == Op::PROVIDERS) {
      if (inst.uimm >= image.rmodTokens.size())
        return setError(outError, "vm.load: PROVIDERS token index is out of range");
      if (image.rmodTokens[inst.uimm].kind != RmodTokenKind::Provision)
        return setError(outError, "vm.load: PROVIDERS requires a provision token");
    }
  }
  if (site != sites.end())
    return setError(outError, "vm.load: token relocation is not at an instruction boundary");
  table = sites.empty() ? nullptr : std::make_shared<const VmFunction::TokenSites>(std::move(sites));
  return true;
}

bool linkRmodTokens(std::vector<ModuleImage>& images,
                    const std::vector<std::vector<RmodRuntimeTypeFacts>>& rmodTypeFacts,
                    const SymbolKey& symbolKey, std::vector<std::vector<TokenSiteTable>>& templateTokenSites,
                    LoadedProgram& program,
                    std::string* outError, bool* hasFileContext, LoadDetails* details) {
  // spec: VM-LOAD-009(4), VM-LOAD-012 — an imported token is the same
  // global token as its defining module's constant. Match the full service
  // contract: unions and other types can share an erased runtime identity.
  using TokenExport = std::pair<std::size_t, const RmodExportedToken*>;
  std::unordered_map<std::string, TokenExport> tokenExports;
  for (std::size_t m = 0; m < images.size(); ++m) {
    for (const auto& entry : images[m].rmodExportedTokens) {
      auto key = symbolKey(m, entry.identity);
      if (!key || entry.tokenIndex >= images[m].rmodTokens.size() ||
          entry.tokenIndex >= images[m].tokens.size() ||
          !tokenExports.emplace(*key, TokenExport{m, &entry}).second)
        return setError(outError, "vm.load: invalid or duplicate token export");
    }
  }

  program.providers.clear();
  for (std::size_t m = 0; m < images.size(); ++m) {
    auto& image = images[m];
    std::unordered_map<std::string, uint32_t> imports;
    std::vector<uint32_t> tokenReferences;
    if (!image.provisions.empty()) {
      for (const auto& token : image.tokens)
        tokenReferences.push_back(token.globalIndex);
    }
    const auto importerError = [&](std::string_view reason) {
      if (details) {
        details->module = image.stringPool.at(image.moduleNameSid);
        details->origin = image.origin;
      }
      if (hasFileContext)
        *hasFileContext = true;
      return setError(outError, "vm.load: " + std::string(reason) + " in importing module '" +
          image.stringPool.at(image.moduleNameSid) + "'" + moduleOriginSuffix(image.origin));
    };
    for (const auto& import : image.rmodImports) {
      if (import.kind != RmodImportKind::Token)
        continue;
      const auto key = symbolKey(m, import.target);
      const auto found = key ? tokenExports.find(*key) : tokenExports.end();
      if (found == tokenExports.end() || found->second.first == m)
        return importerError("token import has no exported provider");
      const auto [provider, exported] = found->second;
      const auto& providerImage = images[provider];
      const auto actualKind = providerImage.rmodTokens[exported->tokenIndex].kind;
      if (import.expectedTokenKind != actualKind) {
        setLoadDetails(details, "dependency-contract-mismatch",
            {{"dependency", providerImage.stringPool[providerImage.moduleNameSid]},
             {"name", image.stringPool[import.target.nameSid]},
             {"expected", std::to_string(static_cast<unsigned>(import.expectedTokenKind))},
             {"actual", std::to_string(static_cast<unsigned>(actualKind))}});
        return importerError("token import kind mismatch");
      }
      const auto& expected = import.expectedServiceType;
      const auto& actual = exported->serviceType;
      if (expected.typeIndex >= rmodTypeFacts[m].size() ||
          actual.typeIndex >= rmodTypeFacts[provider].size() ||
          expected.nullability != actual.nullability ||
          rmodTypeFacts[m][expected.typeIndex].contractKey !=
              rmodTypeFacts[provider][actual.typeIndex].contractKey) {
        const auto service = [](const auto& facts, const auto& type) {
          return type.typeIndex < facts.size() ? facts[type.typeIndex].contractKey + ":" +
              std::to_string(static_cast<unsigned>(type.nullability)) : "invalid";
        };
        setLoadDetails(details, "dependency-contract-mismatch",
            {{"dependency", providerImage.stringPool[providerImage.moduleNameSid]},
             {"name", image.stringPool[import.target.nameSid]},
             {"expected", service(rmodTypeFacts[m], expected)},
             {"actual", service(rmodTypeFacts[provider], actual)}});
        return importerError("token import service type mismatch");
      }
      const auto globalId = images[provider].tokens[exported->tokenIndex].globalIndex;
      if (!imports.emplace(*key, globalId).second)
        return importerError("duplicate token import");
      if (!image.provisions.empty())
        tokenReferences.push_back(globalId);
    }

    // spec: VM-LOAD-020(1)
    chargeLoaderWork(image.provisions.size());
    for (const auto& row : image.provisions) {
      if (row.tokenReference >= tokenReferences.size() || row.witnessRow >= image.interfaceConformances.size()) {
        setLoadDetails(details, "provision-invalid");
        return importerError("provision-invalid: references out of range");
      }
      const auto& witness = image.interfaceConformances[row.witnessRow];
      const auto& exported = image.rmodExportedTypes[witness.exportedType];
      const auto* library = image.sourceOrigin(exported.identity);
      program.providers[tokenReferences[row.tokenReference]].push_back(
          {m, row.witnessRow, library ? library->nameSid : image.moduleNameSid,
           library ? library->digest : image.contentDigest, image.scopedName(exported.identity)});
    }

    if (image.rmodFunctions.size() > image.functions.size())
      return setError(outError, "vm.load: function projection is incomplete");
    for (std::size_t f = 0; f < image.rmodFunctions.size(); ++f) {
      auto& function = image.functions[f];
      if (!bindTokenSites(m, image, image.rmodFunctions[f].body.relocations, function.code,
                          symbolKey, imports, program, function.importedTokenSites, outError))
        return false;
    }
    auto& templates = templateTokenSites[m];
    templates.resize(image.rmodTemplates.size());
    for (std::size_t t = 0; t < templates.size(); ++t) {
      const auto& body = image.rmodTemplates[t].body;
      if (!bindTokenSites(m, image, body.relocations, body.code, symbolKey, imports, program, templates[t], outError))
        return false;
    }
  }
  // spec: VM-LOAD-020(2), VM-LOAD-020(3)
  const auto providerKey = [&](const LinkedProvider& provider) {
    const auto& image = images[provider.module];
    return std::tuple(std::string_view(image.stringPool[provider.moduleNameSid]), provider.digest,
                      std::string_view(provider.typeName));
  };
  for (auto& [token, providers] : program.providers) {
    (void)token;
    chargeLoaderWork(providerSortWork(providers.size()));
    std::sort(providers.begin(), providers.end(), [&](const auto& left, const auto& right) {
      // Equal keys are refused below. Order their file labels by input index.
      return std::pair{providerKey(left), left.module} < std::pair{providerKey(right), right.module};
    });
    for (size_t index = 1; index < providers.size(); ++index) {
      const auto& previous = providers[index - 1];
      const auto& current = providers[index];
      if (providerKey(previous) == providerKey(current)) {
        if (hasFileContext)
          *hasFileContext = true;
        const auto& first = images[previous.module];
        const auto& second = images[current.module];
        return setError(outError, "vm.load: duplicate provider key in '" +
            first.stringPool[previous.moduleNameSid] + "'" + moduleOriginSuffix(first.origin) +
            moduleOriginSuffix(second.origin));
      }
    }
  }
  return true;
}

bool applyRmodCallableRelocations(
    ModuleImage &image, std::size_t moduleIndex,
    const std::function<std::optional<std::pair<std::size_t, uint16_t>>(
        uint32_t)> &instantiateRequest,
    std::string *outError) {
  if (image.rmodFunctions.size() > image.functions.size()) {
    return setError(outError,
                    "vm.load: function projection is incomplete");
  }

  for (std::size_t functionIndex = 0;
       functionIndex < image.rmodFunctions.size(); ++functionIndex) {
    const auto &body = image.rmodFunctions[functionIndex].body;
    std::unordered_set<uint64_t> destinations;
    for (const auto &relocation : body.relocations) {
      if (relocation.kind != RmodBodyRelocationKind::CallableIndex)
        continue;

      const auto& destination = relocation.destination;
      const auto destinationKey =
          (static_cast<uint64_t>(destination.instructionOffset) << 8u) |
          destination.operandOrdinal;
      if (!destinations.insert(destinationKey).second) {
        return setError(outError,
                        "vm.load: duplicate callable relocation site");
      }
      const auto& code = image.functions[functionIndex].code;
      if (destination.operandOrdinal != 1 ||
          destination.instructionOffset >= code.size() ||
          code[destination.instructionOffset] !=
              static_cast<uint8_t>(Op::I32_CONST)) {
        return setError(outError,
                        "vm.load: callable relocation does not target an "
                        "I32_CONST value operand");
      }

      uint32_t runtimeFunction = 0;
      if (relocation.callable.kind == RmodCallableBindingKind::Inherited) {
        return setError(outError,
                        "vm.load: callable relocation cannot bind an "
                        "Inherited recipe");
      }
      if (relocation.callable.kind == RmodCallableBindingKind::Closed) {
        const auto target = findRmodFunction(image, relocation.callable.function);
        if (!target) {
          return setError(
              outError,
              "vm.load: callable relocation target is not a local ordinary function");
        }
        runtimeFunction = *target;
      } else {
        const auto target =
            instantiateRequest(relocation.callable.instantiationIndex);
        if (!target || target->first != moduleIndex)
          return target.has_value()
              ? setError(
                    outError,
                    "vm.load: callable relocation template is not local")
              : false;
        runtimeFunction = target->second;
      }

      const auto immediateOffset = destination.instructionOffset + 3u;
      auto& patchedCode = image.functions[functionIndex].code;
      if (!writeU32(patchedCode, immediateOffset, runtimeFunction)) {
        return setError(outError,
                        "vm.load: callable relocation write is out of range");
      }
    }

    std::string verificationError;
    if (!verifyFunction(
            image, image.functions[functionIndex], &verificationError)) {
      return setError(
          outError,
          "vm.load: relocated function failed verification in module " +
              std::to_string(moduleIndex) + ": " + verificationError);
    }
  }
  return true;
}

bool buildRuntimeTypeMetadata(const std::vector<ModuleImage>& images,
                              LoadedProgram& program,
                              std::string* outError) {
  std::size_t typeCount = std::max(program.typeIsRef.size(),
                                   program.classLayouts.size());
  typeCount = std::max(typeCount, program.classVtables.size());
  typeCount = std::max(typeCount, program.runtimeTypes.size());
  typeCount = std::max(typeCount, program.runtimeInterfaces.size());
  typeCount = std::max(typeCount, program.runtimeClasses.size());
  if (program.i32TypeId != 0)
    typeCount = std::max(typeCount,
                         static_cast<std::size_t>(program.i32TypeId) + 1u);
  for (const auto& image : images) {
    for (const auto& interfaceType : image.interfaces) {
      if (interfaceType.typeId != 0) {
        typeCount = std::max(typeCount,
                             static_cast<std::size_t>(interfaceType.typeId) + 1u);
      }
    }
  }

  program.runtimeTypeKinds.resize(typeCount, RuntimeTypeKind::Unknown);
  program.runtimeTypes.resize(typeCount);
  program.runtimeInterfaces.resize(typeCount);
  program.runtimeClasses.resize(typeCount);
  program.typeIsRef.resize(typeCount, 0);
  for (const auto& image : images) {
    for (std::size_t typeId = 1; typeId < image.typeIsRef.size(); ++typeId) {
      const auto kind = image.typeIsRef[typeId]
          ? RuntimeTypeKind::Reference
          : RuntimeTypeKind::Value;
      if (program.runtimeTypeKinds[typeId] == RuntimeTypeKind::Unknown)
        program.runtimeTypeKinds[typeId] = kind;
    }
  }
  if (program.i32TypeId != 0 &&
      program.runtimeTypeKinds[program.i32TypeId] == RuntimeTypeKind::Unknown) {
    program.runtimeTypeKinds[program.i32TypeId] = RuntimeTypeKind::Value;
  }

  for (std::size_t typeId = 1; typeId < program.classLayouts.size(); ++typeId) {
    if (!program.classLayouts[typeId].isValid)
      continue;
    const auto existing = program.runtimeTypeKinds[typeId];
    if (existing != RuntimeTypeKind::Unknown &&
        existing != RuntimeTypeKind::Reference &&
        existing != RuntimeTypeKind::Class) {
      return setError(outError,
                      "vm.load: runtime heap layout belongs to a non-class type");
    }
    program.runtimeTypeKinds[typeId] = RuntimeTypeKind::Class;
    if (typeId < program.runtimeTypes.size() &&
        (program.runtimeTypes[typeId].kind == RuntimeTypeKind::Unknown ||
         program.runtimeTypes[typeId].kind == RuntimeTypeKind::Reference)) {
      program.runtimeTypes[typeId].kind = RuntimeTypeKind::Class;
    }
  }

  for (const auto& image : images) {
    for (const auto& interfaceType : image.interfaces) {
      const auto typeId = interfaceType.typeId;
      if (typeId == 0)
        return setError(outError, "vm.load: interface type id zero is invalid");
      if (program.runtimeTypeKinds[typeId] == RuntimeTypeKind::Class) {
        return setError(outError,
                        "vm.load: runtime type id is both class and interface");
      }
      program.runtimeTypeKinds[typeId] = RuntimeTypeKind::Interface;
    }
  }

  for (std::size_t typeId = 1; typeId < typeCount; ++typeId) {
    auto& descriptor = program.runtimeTypes[typeId];
    if (descriptor.kind == RuntimeTypeKind::Unknown)
      descriptor.kind = program.runtimeTypeKinds[typeId];
    else
      program.runtimeTypeKinds[typeId] = descriptor.kind;
    if (descriptor.displayName.empty())
      descriptor.displayName = "t#" + std::to_string(typeId);
    program.typeIsRef[typeId] = isReferenceRuntimeKind(descriptor.kind) ? 1 : 0;
  }
  return true;
}

} // namespace

std::array<uint8_t, 32> moduleSha256(std::string_view bytes) {
  return sha256(bytes);
}

void chargeLoaderWork(uint64_t units) {
  if (loaderWork)
    loaderWork->charge(units);
}

bool rebuildRmodSignatureFingerprint(const ModuleImage& image, const RmodFunctionSignature& signature,
    RmodTypeContractFingerprint& fingerprint, std::string* outError) {
  std::string value;
  if (!appendFingerprintClosedSignature(image, signature, value, 0, outError)) return false;
  const auto digest = sha256(value);
  fingerprint = {fingerprintWord(digest, 0), fingerprintWord(digest, 8), fingerprintWord(digest, 16), fingerprintWord(digest, 24)};
  return true;
}

bool rebuildRmodTypeContractFingerprint(
    const ModuleImage& image,
    const RmodExportedType& exported,
    RmodTypeContractFingerprint& fingerprint,
    std::string* outError) {
  if (exported.provider) {
    if (exported.providerExport >= exported.provider->rmodExportedTypes.size())
      return setError(outError, "re-export definition is missing");
    fingerprint = exported.provider->rmodExportedTypes[exported.providerExport].fingerprint;
    return true;
  }
  return rebuildRmodTypeFingerprint(image, exported, fingerprint, outError);
}

RuntimeTypeKind runtimeTypeKind(const LoadedProgram& program,
                                uint32_t typeId) noexcept {
  if (typeId == 0 || typeId >= program.runtimeTypeKinds.size())
    return RuntimeTypeKind::Unknown;
  return program.runtimeTypeKinds[typeId];
}

const RuntimeTypeDescriptor* runtimeTypeDescriptor(
    const LoadedProgram& program, uint32_t typeId) noexcept {
  if (typeId == 0 || typeId >= program.runtimeTypes.size() ||
      program.runtimeTypes[typeId].kind == RuntimeTypeKind::Unknown) {
    return nullptr;
  }
  return &program.runtimeTypes[typeId];
}

bool classAssignableTo(const LoadedProgram& program, uint32_t actualTypeId, uint32_t targetTypeId) {
  auto typeId = actualTypeId;
  metering::ScanTally scan;
  for (std::size_t depth = 0; depth <= program.classVtables.size(); ++depth) {
    PreparationWork::debit(1);
    scan.examine();
    if (typeId == targetTypeId)
      return true;
    if (typeId >= program.classVtables.size())
      return false;
    const auto baseTypeId = program.classVtables[typeId].baseTypeId;
    if (baseTypeId == 0 || baseTypeId == typeId)
      return false;
    typeId = baseTypeId;
  }
  return false;
}

bool tryFindInterfaceDispatch(const LoadedProgram& program,
                              uint32_t actualTypeId,
                              uint32_t interfaceTypeId,
                              std::size_t& interfaceIndex) {
  if (runtimeTypeKind(program, actualTypeId) != RuntimeTypeKind::Class ||
      runtimeTypeKind(program, interfaceTypeId) != RuntimeTypeKind::Interface ||
      actualTypeId >= program.classVtables.size()) {
    return false;
  }

  // spec: VM-LAYOUT-008(2). Probe the linked witness table in a
  // fixed order, including for a failed test. No class search or box.
  const auto& rows = program.classVtables[actualTypeId].itableOffsets;
  metering::ScanTally scan;
  std::size_t start = 0, end = rows.size();
  while (start < end) {
    const auto mid = start + (end - start) / 2;
    scan.examine();
    PreparationWork::debit(1);
    const auto current = rows[mid].ifaceTypeId;
    if (current == interfaceTypeId) {
      interfaceIndex = mid;
      return true;
    }
    if (current < interfaceTypeId)
      start = mid + 1;
    else
      end = mid;
  }
  return false;
}

// Load a program consisting of multiple module images and resolve all inter-module references.
// This is the main entry point for preparing compiled modules for VM execution.
//
// The loading process:
// 1. Build a module name index for quick lookup
// 2. Initialize each module's state (globals, imports)
// 3. Resolve imports by matching them to exports in other modules
// 4. Build the closure function table for dynamic calls
// 5. Merge class layouts and type reference flags across modules
// 6. Add built-in types like the array iterator
//
// Returns true on success, false on error with error message set.
const FuncRef* findGenericVirtualTarget(const GenericVirtualSite& site, uint32_t classTypeId) noexcept {
  const auto found = std::lower_bound(
      site.targets.begin(), site.targets.end(), classTypeId,
      [](const std::pair<uint32_t, FuncRef>& entry, uint32_t id) { return entry.first < id; });
  return found != site.targets.end() && found->first == classTypeId ? &found->second : nullptr;
}

bool isClassTemplateDefinition(const LoadedProgram& program, uint32_t typeId) noexcept {
  return typeId != 0 && typeId < program.runtimeTypes.size() &&
      program.runtimeTypes[typeId].isClassTemplateDefinition;
}

bool instantiatesClassTemplate(const LoadedProgram& program,
                               uint32_t classTypeId,
                               uint32_t definitionTypeId) {
  if (!isClassTemplateDefinition(program, definitionTypeId))
    return false;
  auto typeId = classTypeId;
  metering::ScanTally scan;
  for (std::size_t depth = 0; depth <= program.classVtables.size(); ++depth) {
    PreparationWork::debit(1);
    scan.examine();
    if (typeId == 0 || typeId >= program.runtimeTypes.size())
      return false;
    if (program.runtimeTypes[typeId].classTemplateTypeId == definitionTypeId)
      return true;
    if (typeId >= program.classVtables.size())
      return false;
    const auto baseTypeId = program.classVtables[typeId].baseTypeId;
    if (baseTypeId == typeId)
      return false;
    typeId = baseTypeId;
  }
  return false;
}

bool verifyLocalModuleMetadata(const ModuleImage& image, std::string* error) try {
  LoaderWorkScope loaderScope;
  // Use the executable loader's ordinary layout and dispatch checks. No
  // dependency is invented and no imported callable can serve as evidence.
  for (const auto& table : image.rmodDispatchTables) {
    for (const auto& target : table.vtable)
      if (target.kind != RmodDispatchTargetKind::Local)
        return setError(error, "vm.load: metadata requires dependency verification");
    for (const auto& iface : table.interfaces)
      for (const auto& target : iface.methods)
        if (target.kind != RmodDispatchTargetKind::Local)
          return setError(error, "vm.load: metadata requires dependency verification");
  }
  for (const auto& witness : image.interfaceConformances) {
    const auto contract = std::find_if(image.rmodExportedTypes.begin(), image.rmodExportedTypes.end(),
        [&](const auto& type) { return type.nominalTypeIndex == witness.interfaceType &&
            type.kind == RmodExportedTypeKind::Interface; });
    if (contract == image.rmodExportedTypes.end())
      return setError(error, "vm.load: conformance metadata requires dependency verification");
  }
  std::vector<ModuleImage> images{image};
  LoadedProgram program;
  program.modules.resize(1);
  std::vector<std::vector<RmodRuntimeTypeFacts>> facts;
  if (!buildRmodTypeUniverse(images, program, facts, error) ||
      !mergeRmodDispatchAndClosures(images, facts, program, RmodMetadataMergePhase::Complete, error))
    return false;
  return true;
} catch (const LoaderWorkLimit&) {
  return setError(error, "vm.load: loader work budget exhausted");
}

// spec: RMOD-TEMPLATE-007 — the exported method slot and signature are fingerprinted.
static bool checkExportedGenericSlots(const ModuleImage& image, const RmodExportedType& exported,
                                      const std::set<uint32_t>& closedRoots, std::string* error) {
  const auto row = std::lower_bound(image.rmodGenericDispatch.begin(), image.rmodGenericDispatch.end(),
      exported.nominalTypeIndex, [](const auto& entry, uint32_t type) { return entry.classTypeIndex < type; });
  const bool hasRow = row != image.rmodGenericDispatch.end() && row->classTypeIndex == exported.nominalTypeIndex;
  // A legacy descriptor can describe a method without implementing generic dispatch.
  // The virtual-site resolver requires a binding when a call actually names that slot.
  if (!hasRow) return true;
  const auto count = row->slots.size();
  std::set<uint32_t> declared;
  for (const auto& method : exported.methods) {
    if (method.identity.declarationKind != RmodSymbolDeclarationKind::InstanceMethod ||
        method.identity.declaredGenericArity == 0 || !method.virtualSlot)
      continue;
    const auto slot = *method.virtualSlot;
    if (slot >= count || !declared.insert(slot).second ||
        row->slots[slot].kind != RmodGenericSlotKind::Template ||
        row->slots[slot].templateIndex >= image.rmodTemplates.size())
      return setError(error, "vm.load: exported generic slot differs from its method template");
    const auto& target = image.rmodTemplates[row->slots[slot].templateIndex];
    if (target.identity.ownerKind != RmodFunctionOwnerKind::Type ||
        target.identity.ownerTypeIndex != exported.nominalTypeIndex ||
        !rmodIdentityEqual(target.identity, method.identity) ||
        !rmodContractSignatureEqual(target.signature, method.signature) ||
        !rmodGenericParametersEqual(target.genericParameters, method.genericParameters))
      return setError(error, "vm.load: exported generic slot differs from its method template");
  }
  if (declared.size() != count)
    return setError(error, "vm.load: exported generic slots do not describe every slot");
  if (exported.baseType || exported.kind != RmodExportedTypeKind::Class || exported.bodyIsTemplate ||
      exported.identity.declaredGenericArity != 0 || !closedRoots.contains(exported.nominalTypeIndex))
    return setError(error, "vm.load: exported generic slots require a closed root class");
  return true;
}

bool loadProgram(std::vector<ModuleImage>& images, LoadedProgram& out,
                 std::string* outError) {
  return loadProgram(images, out, outError, InstantiationLimits{});
}

// spec: VM-CONF-003(1), VM-CONF-003(2), VM-CONF-003(3), VM-LOAD-007
bool loadProgram(std::vector<ModuleImage>& images, LoadedProgram& out,
                 std::string* outError,
                 const InstantiationLimits& instantiationLimits,
                 bool* hasFileContext, LoadDetails* details) try {
  if (hasFileContext)
    *hasFileContext = false;
  const auto fileError = [&](std::string message) {
    if (hasFileContext)
      *hasFileContext = true;
    return setError(outError, std::move(message));
  };
  const auto identify = [&](const ModuleImage& image) {
    if (details) {
      if (image.moduleNameSid < image.stringPool.size())
        details->module = image.stringPool[image.moduleNameSid];
      details->origin = image.origin;
    }
  };
  const auto contractError = [&](const ModuleImage& importer, const ModuleImage& provider,
                                 const RmodImport& import, std::string expected, std::string actual,
                                 std::string message) {
    identify(importer);
    return codedLoadError(outError, details, "dependency-contract-mismatch", std::move(message),
        {{"dependency", provider.stringPool[provider.moduleNameSid]},
         {"name", importer.stringPool[import.target.nameSid]},
         {"expected", std::move(expected)}, {"actual", std::move(actual)}});
  };
  LoaderWorkScope loaderScope;
  out = LoadedProgram{};
  out.modules.resize(images.size());
  // Build module name index for O(1) lookup when resolving imports
  std::unordered_map<std::string, uint16_t> moduleIndexByName;
  moduleIndexByName.reserve(images.size());

  // First pass: collect all module names and detect duplicates
  for (std::size_t i = 0; i < images.size(); ++i) {
    std::string_view name;
    if (!stringViewFor(images[i], images[i].moduleNameSid, name)) {
      return fileError("vm.load: module name missing for image index " +
                       std::to_string(i) + moduleOriginSuffix(images[i].origin));
    }
    const auto [it, inserted] =
        moduleIndexByName.emplace(std::string(name),
                                  static_cast<uint16_t>(i));
    if (!inserted) {
      const auto& first = images[it->second];
      const auto& second = images[i];
      const bool duplicateProvider = !second.provisions.empty() && first.hasContentDigest &&
          second.hasContentDigest && first.contentDigest == second.contentDigest;
      return fileError(std::string(duplicateProvider ? "vm.load: duplicate provider key in " :
                                   "vm.load: duplicate module name: ") + std::string(name) +
                       moduleOriginSuffix(first.origin) + moduleOriginSuffix(second.origin));
    }
  }

  // spec: VM-LOAD-012
  auto hexDigest = [](const std::array<uint8_t, 32>& digest) {
    static constexpr char digits[] = "0123456789abcdef";
    std::string text;
    for (auto byte : digest) {
      text += digits[byte >> 4];
      text += digits[byte & 15];
    }
    return text;
  };
  for (const auto& image : images) {
    std::set<std::string> directImports;
    for (const auto& import : image.rmodImports) {
      if (import.kind == RmodImportKind::Native) continue;
      const auto sid = import.target.ownerKind == RmodFunctionOwnerKind::Namespace
          ? import.target.ownerModuleSid
          : image.rmodTypes.at(import.target.ownerTypeIndex).moduleIdentitySid;
      const auto& name = image.stringPool.at(sid);
      if (name != image.stringPool.at(image.moduleNameSid)) directImports.insert(name);
    }
    for (const auto& reference : image.rmodModuleReferences) {
      const auto& name = image.stringPool.at(reference.identitySid);
      if (name != image.stringPool.at(image.moduleNameSid)) directImports.insert(name);
    }
    for (const auto& name : directImports) {
      const auto& importer = image.stringPool.at(image.moduleNameSid);
      auto reference = std::find_if(image.rmodModuleReferences.begin(), image.rmodModuleReferences.end(),
          [&](const auto& ref) { return image.stringPool.at(ref.identitySid) == name; });
      const auto provider = moduleIndexByName.find(name);
      const auto importerFile = [&] {
        return moduleOriginSuffix(image.origin, "importer file");
      };
      const auto importedFile = [&] {
        return provider == moduleIndexByName.end() ? std::string{} :
            moduleOriginSuffix(images[provider->second].origin, "imported file");
      };
      if (reference == image.rmodModuleReferences.end() ||
          !image.dependencyDigests.contains(reference->ordinal)) {
        identify(image);
        return fileError("vm.load: ImportDigestMissing: importing module " + importer +
            " imported module " + name + importerFile() + importedFile());
      }
      if (provider == moduleIndexByName.end()) {
        identify(image);
        setLoadDetails(details, "module-missing", {{"dependency", name}, {"expected", name}, {"actual", "missing"}});
        return fileError("vm.load: imported module missing: " + name +
            moduleOriginSuffix(image.origin));
      }
      const auto& expected = image.dependencyDigests.at(reference->ordinal);
      const auto& actual = images[provider->second];
      if (!actual.hasContentDigest || expected != actual.contentDigest) {
        identify(image);
        const auto expectedHex = hexDigest(expected);
        const auto actualHex = hexDigest(actual.contentDigest);
        setLoadDetails(details, "digest-mismatch",
            {{"dependency", name}, {"expected", expectedHex}, {"actual", actualHex},
             {"dependencyOrigin", actual.origin}});
        return fileError("vm.load: ImportDigestMismatch: importing module " + importer +
            " imported module " + name + " expected " + expectedHex +
            " actual " + actualHex + importerFile() + importedFile());
      }
    }
    for (const auto& [ordinal, digest] : image.dependencyDigests) {
      (void)digest;
      if (ordinal >= image.rmodModuleReferences.size() ||
          !directImports.contains(image.stringPool.at(image.rmodModuleReferences[ordinal].identitySid)))
        return fileError("vm.load: unexpected dependency digest" + moduleOriginSuffix(image.origin));
    }
  }

  // Second pass: initialize each module and merge type information into program
  for (std::size_t i = 0; i < images.size(); ++i) {
    out.modules[i].image = &images[i];
    out.modules[i].resolvedFuncImports.resize(images[i].imports.size());
    out.modules[i].rmodInstantiationTypeRuntimeIds.assign(
        images[i].rmodInstantiations.size(), 0);
    if (images[i].i32TypeId != 0) {
      if (out.i32TypeId == 0)
        out.i32TypeId = images[i].i32TypeId;
      else if (out.i32TypeId != images[i].i32TypeId)
        return setError(outError, "vm.load: i32 type id mismatch");
    }
    if (!mergeLayouts(out.classLayouts, images[i].classLayouts, i, outError))
      return false;
    mergeTypeRefs(out.typeIsRef, images[i].typeIsRef);
  }

  // spec: VM-LOAD-015(1) — every body's indirect-call evidence names exactly
  // its CALL_VIRT, CALL_IFACE and CALL_CLOSURE instructions.
  for (const auto& image : images) {
    if (!validateModuleTypeOperands(image, outError) || !validateModuleIndirectCallEvidence(image, outError))
      return false;
    // spec: VM-LOAD-016(3) — a shape is never a storage type.
    if (!validateShapePositions(image, outError))
      return false;
  }

  std::vector<std::vector<RmodRuntimeTypeFacts>> rmodTypeFacts;
  if (!buildRmodTypeUniverse(
          images, out, rmodTypeFacts, outError)) {
    return false;
  }

  std::map<RmodBuiltInType, uint32_t> rmodBuiltInRuntimeTypeIds;
  std::set<uint32_t> rmodEnumRuntimeTypeIds;
  for (std::size_t moduleIndex = 0;
       moduleIndex < images.size();
       ++moduleIndex) {
    const auto& image = images[moduleIndex];
    const auto& runtimeTypes =
        out.modules[moduleIndex].rmodTypeRuntimeIds;
    for (std::size_t typeIndex = 0;
         typeIndex < image.rmodTypes.size() &&
             typeIndex < runtimeTypes.size();
         ++typeIndex) {
      const auto& type = image.rmodTypes[typeIndex];
      if (type.kind == RmodTypeKind::BuiltIn) {
        rmodBuiltInRuntimeTypeIds.try_emplace(
            type.builtInKind, runtimeTypes[typeIndex]);
      }
    }
    for (const auto& layout : image.rmodTypeLayouts) {
      if (layout.kind == RmodModuleLayoutKind::Enum &&
          layout.typeIndex < runtimeTypes.size()) {
        rmodEnumRuntimeTypeIds.insert(
            runtimeTypes[layout.typeIndex]);
      }
    }
  }

  auto rmodBuiltInRuntimeType = [&] (RmodBuiltInType kind)
      -> std::optional<uint32_t> {
    const auto found = rmodBuiltInRuntimeTypeIds.find(kind);
    return found == rmodBuiltInRuntimeTypeIds.end()
        ? std::nullopt
        : std::optional<uint32_t>(found->second);
  };

  auto validateProjectedRmodSlot = [&] (
      RmodCompilerValueKind kind,
      RmodValueSlotRole role,
      uint32_t semanticRuntimeType,
      RmodNullability nullability,
      bool allowTransport,
      std::string_view context) {
    // VM-VER-015(10): apply the same identity and carrier rule after stamping a template.
    if (out.settlementTypeId != 0 && semanticRuntimeType == out.settlementTypeId &&
        (kind != RmodCompilerValueKind::Capability || role != RmodValueSlotRole::Ordinary ||
         nullability != RmodNullability::NonNullable))
      return setError(outError, "vm.load: invalid settlement capability descriptor");
    if (kind > RmodCompilerValueKind::F64 ||
        role > RmodValueSlotRole::Transport) {
      return setError(
          outError,
          "vm.load: " + std::string(context) +
              " descriptor is invalid");
    }
    if (role == RmodValueSlotRole::GenericAbi &&
        kind != RmodCompilerValueKind::Handle) {
      return setError(
          outError,
          "vm.load: " + std::string(context) +
              " uses GenericAbi provenance without Handle storage");
    }
    if (role == RmodValueSlotRole::Transport) {
      const auto handle = rmodBuiltInRuntimeType(
          RmodBuiltInType::Handle);
      if (!allowTransport ||
          kind != RmodCompilerValueKind::Handle ||
          !handle || semanticRuntimeType != *handle) {
        return setError(
            outError,
            "vm.load: " + std::string(context) +
                " uses Transport provenance outside a raw Handle register");
      }
    }
    bool compatible = true;
    switch (kind) {
      case RmodCompilerValueKind::I32: {
        const auto i32 = rmodBuiltInRuntimeType(
            RmodBuiltInType::Int32);
        compatible = (i32 && semanticRuntimeType == *i32) ||
            rmodEnumRuntimeTypeIds.contains(semanticRuntimeType);
        break;
      }
      case RmodCompilerValueKind::Bool: {
        const auto boolean = rmodBuiltInRuntimeType(
            RmodBuiltInType::Boolean);
        compatible = boolean && semanticRuntimeType == *boolean;
        break;
      }
      case RmodCompilerValueKind::U8: {
        const auto octet = rmodBuiltInRuntimeType(RmodBuiltInType::UInt8);
        compatible = octet && semanticRuntimeType == *octet;
        break;
      }
      case RmodCompilerValueKind::F32: {
        const auto real = rmodBuiltInRuntimeType(RmodBuiltInType::Float32);
        compatible = real && semanticRuntimeType == *real;
        break;
      }
      case RmodCompilerValueKind::I64: {
        const auto wide = rmodBuiltInRuntimeType(RmodBuiltInType::Int64);
        compatible = wide && semanticRuntimeType == *wide;
        break;
      }
      case RmodCompilerValueKind::F64: {
        const auto real = rmodBuiltInRuntimeType(RmodBuiltInType::Float64);
        compatible = real && semanticRuntimeType == *real;
        break;
      }
      case RmodCompilerValueKind::Reference:
        compatible = isReferenceRuntimeKind(
            runtimeTypeKind(out, semanticRuntimeType));
        break;
      case RmodCompilerValueKind::Handle:
        compatible = isReferenceRuntimeKind(
                runtimeTypeKind(out, semanticRuntimeType)) ||
            role == RmodValueSlotRole::GenericAbi;
        break;
      case RmodCompilerValueKind::TypeWitness: {
        const auto witness = rmodBuiltInRuntimeType(
            RmodBuiltInType::RuntimeTypeId);
        compatible = witness && semanticRuntimeType == *witness;
        break;
      }
      case RmodCompilerValueKind::Capability:
        compatible = semanticRuntimeType < out.typeIsCapability.size() &&
            out.typeIsCapability[semanticRuntimeType] != 0;
        break;
      case RmodCompilerValueKind::Address:
        break;
    }
    if (!compatible) {
      const auto provenance = kind == RmodCompilerValueKind::Handle
          ? " without GenericAbi provenance"
          : "";
      return setError(
          outError,
          "vm.load: " + std::string(context) +
              " has incompatible semantic storage" + provenance);
    }
    return true;
  };

  auto validateClosedRmodSlot = [&] (
      std::size_t moduleIndex,
      const RmodValueSlotDescriptor& slot,
      bool allowTransport,
      std::string_view context) {
    if (moduleIndex >= out.modules.size() ||
        slot.semanticType.typeIndex >=
            out.modules[moduleIndex].rmodTypeRuntimeIds.size()) {
      return setError(
          outError,
          "vm.load: " + std::string(context) +
              " semantic type is out of range");
    }
    const auto runtimeTypeId = out.modules[moduleIndex]
        .rmodTypeRuntimeIds[slot.semanticType.typeIndex];
    return validateProjectedRmodSlot(
        slot.kind, slot.role, runtimeTypeId, slot.semanticType.nullability, allowTransport, context);
  };

  for (std::size_t moduleIndex = 0;
       moduleIndex < images.size();
       ++moduleIndex) {
    const auto& image = images[moduleIndex];
    for (const auto& function : image.rmodFunctions) {
      for (const auto& slot : function.frame.registers) {
        if (!validateClosedRmodSlot(
                moduleIndex, slot, true, "ordinary register slot")) {
          return false;
        }
      }
      for (const auto& slot : function.frame.locals) {
        if (!validateClosedRmodSlot(
                moduleIndex, slot, false, "ordinary local slot")) {
          return false;
        }
      }
    }
  }

  std::map<std::string, RmodIntrinsicTypeRole>
      rmodIntrinsicRoleByTypeKey;
  for (std::size_t moduleIndex = 0;
       moduleIndex < images.size();
       ++moduleIndex) {
    const auto& image = images[moduleIndex];
    for (const auto& exported : image.rmodExportedTypes) {
      if (exported.intrinsicRole == RmodIntrinsicTypeRole::Ordinary)
        continue;
      const auto& key =
          rmodTypeFacts[moduleIndex][exported.nominalTypeIndex].key;
      const auto [entry, inserted] = rmodIntrinsicRoleByTypeKey.emplace(
          key, exported.intrinsicRole);
      if (!inserted && entry->second != exported.intrinsicRole) {
        return setError(
            outError,
            "vm.load: type has conflicting intrinsic roles");
      }
    }
  }

  auto rmodIntrinsicRoleForReference = [&] (
      std::size_t moduleIndex,
      const RmodTypeReference& reference) {
    if (moduleIndex >= images.size())
      return RmodIntrinsicTypeRole::Ordinary;
    std::optional<std::size_t> typeIndex;
    if (reference.kind == RmodTypeReferenceKind::Closed) {
      typeIndex = reference.closedType.typeIndex;
    } else if (reference.kind == RmodTypeReferenceKind::Constructed) {
      typeIndex = reference.definitionTypeIndex;
    }
    if (!typeIndex || *typeIndex >= images[moduleIndex].rmodTypes.size())
      return RmodIntrinsicTypeRole::Ordinary;
    while (images[moduleIndex].rmodTypes[*typeIndex].kind ==
           RmodTypeKind::Constructed) {
      typeIndex =
          images[moduleIndex].rmodTypes[*typeIndex].definitionTypeIndex;
      if (*typeIndex >= images[moduleIndex].rmodTypes.size())
        return RmodIntrinsicTypeRole::Ordinary;
    }
    const auto& key = rmodTypeFacts[moduleIndex][*typeIndex].key;
    const auto role = rmodIntrinsicRoleByTypeKey.find(key);
    return role == rmodIntrinsicRoleByTypeKey.end()
        ? RmodIntrinsicTypeRole::Ordinary
        : role->second;
  };

  auto rmodBuiltInForReference = [&] (
      std::size_t moduleIndex,
      const RmodTypeReference& reference)
      -> std::optional<RmodBuiltInType> {
    if (moduleIndex >= images.size() ||
        reference.kind != RmodTypeReferenceKind::Closed ||
        reference.closedType.typeIndex >=
            images[moduleIndex].rmodTypes.size()) {
      return std::nullopt;
    }
    const auto& type = images[moduleIndex].rmodTypes[
        reference.closedType.typeIndex];
    if (type.kind != RmodTypeKind::BuiltIn)
      return std::nullopt;
    return type.builtInKind;
  };

  // Project rmod token definitions into the VM's runtime token table.
  out.tokens.clear();
  out.tokenDefModules.clear();
  for (std::size_t i = 0; i < images.size(); ++i) {
    auto& image = images[i];
    if (image.rmodTokens.empty()) {
      for (auto& token : image.tokens) {
        token.globalIndex = static_cast<uint32_t>(out.tokens.size());
        out.tokens.push_back(token);
        out.tokenDefModules.push_back(static_cast<uint16_t>(i));
      }
      continue;
    }
    image.tokens.clear();
    image.tokens.reserve(image.rmodTokens.size());
    for (const auto& definition : image.rmodTokens) {
      if (definition.kind != RmodTokenKind::Provision && definition.kind != RmodTokenKind::SymbolDeclaration)
        return setError(outError, "vm.load: invalid token kind");
      if (definition.serviceType.typeIndex >=
          out.modules[i].rmodTypeRuntimeIds.size()) {
        return setError(
            outError, "vm.load: token service type is out of range");
      }
      ModuleTokenSpec token;
      token.nameSid = definition.identity.nameSid;
      token.kind = definition.kind;
      token.serviceTypeId = out.modules[i].rmodTypeRuntimeIds[
          definition.serviceType.typeIndex];
      const auto globalIndex = static_cast<uint32_t>(out.tokens.size());
      token.globalIndex = globalIndex;
      image.tokens.push_back(token);
      out.tokens.push_back(token);
      out.tokenDefModules.push_back(static_cast<uint16_t>(i));
    }
  }

  enum class InstantiationStatus : uint8_t {
    Stamping,
    VerifiedPending,
    Ready,
  };
  struct InstantiationEntry {
    uint16_t functionIndex = 0;
    InstantiationStatus status{InstantiationStatus::Stamping};
  };
  struct InstantiationState {
    std::unordered_map<InstantiationKey, InstantiationEntry,
                       InstantiationKeyHash> cache;
  };
  struct TransactionEntry {
    std::size_t moduleIndex = 0;
    InstantiationKey key;
  };
  struct InstantiationTransaction {
    std::vector<std::size_t> originalFunctionCounts;
    std::vector<std::size_t> originalImportCounts;
    std::vector<std::size_t> originalFunctionSignatureCounts;
    std::vector<std::size_t> originalResolvedFunctionImportCounts;
    std::vector<TransactionEntry> entries;
    std::vector<std::string> requestChain;
    std::size_t newKeyCount = 0;
    std::size_t stampedCodeBytes = 0;
    std::size_t patchWork = 0;
  };
  auto formatTypeArguments = [](const ResolvedTypeArguments& typeArgs) {
    std::string result = "[";
    for (std::size_t index = 0; index < typeArgs.size(); ++index) {
      if (index != 0)
        result += ",";
      result += std::to_string(typeArgs[index].typeId);
      if (typeArgs[index].nullability == RmodNullability::Nullable)
        result += "?";
    }
    result += "]";
    return result;
  };
  auto callableRequestFrame = [&] (std::size_t moduleIndex,
                                   std::string templateName,
                                   const ResolvedTypeArguments& typeArgs) {
    return "callable[module=" + std::to_string(moduleIndex) +
        ",template=" + std::move(templateName) +
        ",args=" + formatTypeArguments(typeArgs) + "]";
  };
  auto typeRequestFrame = [](std::size_t moduleIndex,
                             std::string_view displayName) {
    return "type[module=" + std::to_string(moduleIndex) +
        ",name=" + std::string(displayName) + "]";
  };
  auto reportInstantiationBudget = [&] (
      const InstantiationTransaction& transaction,
      std::string_view budget,
      std::size_t limit) {
    std::string diagnostic =
        "vm.load: instantiation budget exceeded: " + std::string(budget) +
        " (limit " + std::to_string(limit) + "); request chain: ";
    if (transaction.requestChain.empty()) {
      diagnostic += "root";
    } else {
      for (std::size_t index = 0;
           index < transaction.requestChain.size();
           ++index) {
        if (index != 0)
          diagnostic += " -> ";
        diagnostic += transaction.requestChain[index];
      }
    }
    return setError(outError, std::move(diagnostic));
  };

  auto beginRmodCallableTransaction = [&] {
    InstantiationTransaction transaction;
    transaction.originalFunctionCounts.reserve(images.size());
    transaction.originalImportCounts.reserve(images.size());
    transaction.originalFunctionSignatureCounts.reserve(images.size());
    transaction.originalResolvedFunctionImportCounts.reserve(images.size());
    for (std::size_t index = 0; index < images.size(); ++index) {
      transaction.originalFunctionCounts.push_back(
          images[index].functions.size());
      transaction.originalImportCounts.push_back(images[index].imports.size());
      transaction.originalFunctionSignatureCounts.push_back(
          images[index].funcSigs.size());
      transaction.originalResolvedFunctionImportCounts.push_back(
          out.modules[index].resolvedFuncImports.size());
    }
    return transaction;
  };

  auto rollBackRmodCallableRuntimeState = [&] (
      const InstantiationTransaction& transaction) {
    if (transaction.originalFunctionCounts.size() != images.size() ||
        transaction.originalImportCounts.size() != images.size() ||
        transaction.originalFunctionSignatureCounts.size() != images.size() ||
        transaction.originalResolvedFunctionImportCounts.size() !=
            images.size()) {
      return;
    }
    for (std::size_t index = 0; index < images.size(); ++index) {
      images[index].functions.resize(
          transaction.originalFunctionCounts[index]);
      images[index].imports.resize(transaction.originalImportCounts[index]);
      images[index].funcSigs.resize(
          transaction.originalFunctionSignatureCounts[index]);
      out.modules[index].resolvedFuncImports.resize(
          transaction.originalResolvedFunctionImportCounts[index]);
    }
  };

  std::map<std::string, uint32_t> rmodRuntimeIdByKey;
  std::unordered_map<uint32_t, std::string> rmodKeyByRuntimeId;
  for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    const auto& facts = rmodTypeFacts[moduleIndex];
    const auto& mapping = out.modules[moduleIndex].rmodTypeRuntimeIds;
    if (facts.size() != mapping.size())
      continue;
    for (std::size_t typeIndex = 0; typeIndex < facts.size(); ++typeIndex) {
      rmodRuntimeIdByKey.try_emplace(facts[typeIndex].key, mapping[typeIndex]);
      rmodKeyByRuntimeId.try_emplace(mapping[typeIndex], facts[typeIndex].key);
    }
  }

  auto rmodSymbolKey = [&](std::size_t moduleIndex,
                                 const RmodSymbolIdentity& identity)
      -> std::optional<std::string> {
    if (moduleIndex >= images.size())
      return std::nullopt;
    const auto& image = images[moduleIndex];
    std::string key;
    if (identity.ownerKind == RmodFunctionOwnerKind::Namespace) {
      if (identity.ownerModuleSid >= image.stringPool.size())
        return std::nullopt;
      key = "N";
      appendKeyAtom(key, image.stringPool[identity.ownerModuleSid]);
      key += std::to_string(identity.namespacePath.size());
      key.push_back(';');
      for (const auto sid : identity.namespacePath) {
        if (sid >= image.stringPool.size())
          return std::nullopt;
        appendKeyAtom(key, image.stringPool[sid]);
      }
    } else {
      if (identity.ownerTypeIndex >= rmodTypeFacts[moduleIndex].size())
        return std::nullopt;
      key = "T";
      appendKeyAtom(
          key, rmodTypeFacts[moduleIndex][identity.ownerTypeIndex].key);
    }
    if (identity.nameSid >= image.stringPool.size())
      return std::nullopt;
    appendKeyAtom(key, image.stringPool[identity.nameSid]);
    key += std::to_string(static_cast<uint8_t>(identity.declarationKind));
    key.push_back(';');
    key += std::to_string(identity.declaredGenericArity);
    return key;
  };

  std::vector<std::vector<TokenSiteTable>> templateTokenSites(images.size());
  if (!linkRmodTokens(images, rmodTypeFacts, rmodSymbolKey, templateTokenSites, out, outError, hasFileContext, details))
    return false;

  auto rmodNominalIsOwnedByModule = [&](std::size_t moduleIndex,
                                               uint32_t nominalTypeIndex) {
    if (moduleIndex >= images.size() ||
        nominalTypeIndex >= images[moduleIndex].rmodTypes.size()) {
      return false;
    }
    const auto& image = images[moduleIndex];
    const auto& nominal = image.rmodTypes[nominalTypeIndex];
    return nominal.kind == RmodTypeKind::Nominal &&
        nominal.moduleIdentitySid < image.stringPool.size() &&
        image.moduleNameSid < image.stringPool.size() &&
        image.stringPool[nominal.moduleIdentitySid] ==
            image.stringPool[image.moduleNameSid];
  };

  auto rmodTypeIdentityMatchesNominal =
      [&](std::size_t moduleIndex,
          const RmodSymbolIdentity& identity,
          uint32_t nominalTypeIndex) {
    if (moduleIndex >= images.size() ||
        nominalTypeIndex >= images[moduleIndex].rmodTypes.size()) {
      return false;
    }
    const auto& image = images[moduleIndex];
    const auto& nominal = image.rmodTypes[nominalTypeIndex];
    if (identity.declarationKind != RmodSymbolDeclarationKind::Type ||
        nominal.kind != RmodTypeKind::Nominal ||
        identity.nameSid >= image.stringPool.size() ||
        nominal.nameSid >= image.stringPool.size() ||
        image.stringPool[identity.nameSid] != image.stringPool[nominal.nameSid] ||
        identity.declaredGenericArity != nominal.genericArity) {
      return false;
    }
    if (identity.ownerKind == RmodFunctionOwnerKind::Namespace) {
      if (identity.ownerModuleSid >= image.stringPool.size() ||
          nominal.moduleIdentitySid >= image.stringPool.size() ||
          image.stringPool[identity.ownerModuleSid] !=
              image.stringPool[nominal.moduleIdentitySid] ||
          identity.namespacePath.size() != nominal.namespacePath.size()) {
        return false;
      }
      for (std::size_t index = 0;
           index < identity.namespacePath.size();
           ++index) {
        const auto identitySid = identity.namespacePath[index];
        const auto nominalSid = nominal.namespacePath[index];
        if (identitySid >= image.stringPool.size() ||
            nominalSid >= image.stringPool.size() ||
            image.stringPool[identitySid] != image.stringPool[nominalSid]) {
          return false;
        }
      }
      return true;
    }
    if (identity.ownerTypeIndex >= image.rmodTypes.size() ||
        nominal.moduleIdentitySid >= image.stringPool.size()) {
      return false;
    }
    const auto& owner = image.rmodTypes[identity.ownerTypeIndex];
    return owner.kind == RmodTypeKind::Nominal &&
        owner.moduleIdentitySid < image.stringPool.size() &&
        image.stringPool[owner.moduleIdentitySid] ==
            image.stringPool[nominal.moduleIdentitySid];
  };

  auto rmodTypeFingerprintsEqual = [](
      const RmodTypeContractFingerprint& left,
      const RmodTypeContractFingerprint& right) {
    return left.a == right.a && left.b == right.b && left.c == right.c &&
        left.d == right.d;
  };

  std::map<std::string, std::pair<std::size_t, std::size_t>>
      rmodTemplatesByIdentity;
  std::map<std::string, std::pair<std::size_t, std::size_t>>
      rmodFunctionsByIdentity;
  std::map<std::string, std::pair<std::size_t, std::size_t>>
      rmodTypeTemplatesByIdentity;
  std::map<std::string, std::pair<std::size_t, std::size_t>>
      rmodExportedTypesByIdentity;
  std::map<std::string, std::pair<std::size_t, std::size_t>>
      rmodExportedCallablesByIdentity;
  for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    const auto& image = images[moduleIndex];
    for (std::size_t templateIndex = 0;
         templateIndex < image.rmodTemplates.size();
         ++templateIndex) {
      const auto key = rmodSymbolKey(
          moduleIndex, image.rmodTemplates[templateIndex].identity);
      if (!key || !rmodTemplatesByIdentity.emplace(
                       *key, std::pair{moduleIndex, templateIndex}).second) {
        return setError(
            outError, "vm.load: duplicate callable template identity");
      }
    }
    for (std::size_t functionIndex = 0;
         functionIndex < image.rmodFunctions.size();
         ++functionIndex) {
      const auto key = rmodSymbolKey(
          moduleIndex, image.rmodFunctions[functionIndex].identity);
      if (!key || !rmodFunctionsByIdentity.emplace(
                       *key, std::pair{moduleIndex, functionIndex}).second) {
        return setError(
            outError, "vm.load: duplicate ordinary function identity");
      }
    }
    for (const auto& row : image.rmodGenericDispatch) {
      if (!rmodNominalIsOwnedByModule(moduleIndex, row.classTypeIndex))
        return setError(outError, "vm.load: generic dispatch class belongs to another module");
    }
    for (std::size_t exportIndex = 0;
         exportIndex < image.rmodExportedCallables.size();
         ++exportIndex) {
      const auto& exported = image.rmodExportedCallables[exportIndex];
      if (exported.bodyIsTemplate) {
        if (exported.bodyIndex >= image.rmodTemplates.size()) {
          return setError(
              outError,
              "vm.load: exported callable template body is out of "
              "range");
        }
        const auto& body = image.rmodTemplates[exported.bodyIndex];
        if (!rmodIdentityEqual(exported.identity, body.identity) ||
            !rmodGenericParametersEqual(
                exported.genericParameters, body.genericParameters)) {
          return setError(
              outError,
              "vm.load: exported callable contract does not match "
              "its template body");
        }
      }
      const auto key = rmodSymbolKey(moduleIndex, exported.identity);
      if (!key || !rmodExportedCallablesByIdentity.emplace(
                       *key, std::pair{moduleIndex, exportIndex}).second) {
        return setError(
            outError,
            "vm.load: duplicate exported callable identity");
      }
    }
    std::set<uint32_t> closedRoots;
    if (!image.rmodGenericDispatch.empty() && !image.rmodExportedTypes.empty()) {
      for (const auto& table : image.rmodDispatchTables)
        if (!table.baseTypeIndex) closedRoots.insert(table.classTypeIndex);
    }
    for (std::size_t exportIndex = 0;
         exportIndex < image.rmodExportedTypes.size();
         ++exportIndex) {
      const auto& exported = image.rmodExportedTypes[exportIndex];
      // The owning module contributes the sole definition to the linker's maps.
      if (exported.provider) continue;
      if (!checkExportedGenericSlots(image, exported, closedRoots, outError))
        return false;
      if (!rmodNominalIsOwnedByModule(
              moduleIndex, exported.nominalTypeIndex)) {
        return setError(
            outError,
            "vm.load: exported type belongs to another module");
      }
      if (!rmodTypeIdentityMatchesNominal(
              moduleIndex, exported.identity, exported.nominalTypeIndex)) {
        return setError(
            outError,
            "vm.load: exported type identity does not match its "
            "nominal type");
      }
      const auto key = rmodSymbolKey(moduleIndex, exported.identity);
      if (!key || !rmodExportedTypesByIdentity.emplace(
                       *key, std::pair{moduleIndex, exportIndex}).second) {
        return setError(
            outError, "vm.load: duplicate exported type identity");
      }
    }
    for (std::size_t templateIndex = 0;
         templateIndex < image.rmodTypeTemplates.size();
         ++templateIndex) {
      const auto& templ = image.rmodTypeTemplates[templateIndex];
      if (templ.identityTypeIndex >= rmodTypeFacts[moduleIndex].size() ||
          image.rmodTypes[templ.identityTypeIndex].kind !=
              RmodTypeKind::Nominal) {
        return setError(
            outError, "vm.load: type-template identity is not nominal");
      }
      if (!rmodNominalIsOwnedByModule(
              moduleIndex, templ.identityTypeIndex)) {
        return setError(
            outError,
            "vm.load: type-template identity belongs to another module");
      }
      const auto& key =
          rmodTypeFacts[moduleIndex][templ.identityTypeIndex].key;
      if (!rmodTypeTemplatesByIdentity.emplace(
               key, std::pair{moduleIndex, templateIndex}).second) {
        return setError(
            outError,
            "vm.load: duplicate type-template nominal identity");
      }
    }
  }

  // Defaults describe zero-field record construction; linking validates the
  // provider layout but never executes an initializer.
  for (size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    for (const auto& exported : images[moduleIndex].rmodExportedTypes) {
      for (const auto& field : exported.fields) {
        if (!field.defaultRecord) continue;
        const auto targetIndex = field.defaultRecord->closedType.typeIndex;
        if (field.defaultRecord->kind != RmodTypeReferenceKind::Closed ||
            field.defaultRecord->closedType.nullability != RmodNullability::NonNullable ||
            targetIndex >= images[moduleIndex].rmodTypes.size() ||
            images[moduleIndex].rmodTypes[targetIndex].kind != RmodTypeKind::Nominal ||
            images[moduleIndex].rmodTypes[targetIndex].genericArity != 0 ||
            field.storage != RmodCompilerValueKind::Reference)
          return setError(outError, "vm.load: field default is not a closed nonnullable record reference");
        const auto& key = rmodTypeFacts[moduleIndex][targetIndex].key;
        bool found = false;
        for (size_t provider = 0; provider < images.size(); ++provider) {
          for (const auto& layout : images[provider].rmodTypeLayouts) {
            if (!rmodNominalIsOwnedByModule(provider, layout.typeIndex) ||
                rmodTypeFacts[provider][layout.typeIndex].key != key) continue;
            if (!layout.isRecord || !layout.fields.empty())
              return setError(outError, "vm.load: field default target is not an empty record");
            found = true;
          }
        }
        if (!found)
          return setError(outError, "vm.load: field default empty record provider was not found");
      }
    }
  }

  std::vector<std::vector<uint8_t>> rmodImportedNominalCounts(
      images.size());
  for (std::size_t moduleIndex = 0;
       moduleIndex < images.size();
       ++moduleIndex) {
    rmodImportedNominalCounts[moduleIndex].resize(
        images[moduleIndex].rmodTypes.size(), 0);
    const auto& image = images[moduleIndex];
    for (const auto& import : image.rmodImports) {
      if (import.kind != RmodImportKind::Type)
        continue;
      if (!rmodTypeIdentityMatchesNominal(
              moduleIndex, import.target, import.expectedTypeIndex)) {
        return setError(
            outError,
            "vm.load: type import target does not match its expected "
            "nominal type");
      }
      const auto key = rmodSymbolKey(moduleIndex, import.target);
      const auto provider = key
          ? rmodExportedTypesByIdentity.find(*key)
          : rmodExportedTypesByIdentity.end();
      if (provider == rmodExportedTypesByIdentity.end()) {
        return setError(
            outError, "vm.load: type import provider was not found");
      }
      const auto [providerModuleIndex, exportIndex] = provider->second;
      const auto& exported =
          images[providerModuleIndex].rmodExportedTypes[exportIndex];
      if (rmodTypeFacts[moduleIndex][import.expectedTypeIndex].key !=
          rmodTypeFacts[providerModuleIndex][exported.nominalTypeIndex].key) {
        return setError(
            outError,
            "vm.load: type import provider identity does not match "
            "its expected nominal type");
      }
      if (!rmodTypeFingerprintsEqual(
              import.expectedFingerprint, exported.fingerprint)) {
        const auto fingerprint = [](const RmodTypeContractFingerprint& value) {
          std::array<uint8_t, 32> bytes{};
          const uint64_t words[] = {value.a, value.b, value.c, value.d};
          for (size_t i = 0; i < bytes.size(); ++i)
            bytes[i] = static_cast<uint8_t>(words[i / 8] >> (8 * (i % 8)));
          return bytes;
        };
        return contractError(image, images[providerModuleIndex], import,
            hexDigest(fingerprint(import.expectedFingerprint)), hexDigest(fingerprint(exported.fingerprint)),
            "vm.load: type import fingerprint mismatch");
      }
      RmodTypeContractFingerprint rebuiltFingerprint{};
      if (!rebuildRmodTypeContractFingerprint(
              images[providerModuleIndex],
              exported,
              rebuiltFingerprint,
              outError)) {
        return false;
      }
      if (!rmodTypeFingerprintsEqual(
              exported.fingerprint, rebuiltFingerprint)) {
        return setError(
            outError,
            "vm.load: exported type fingerprint does not match its "
            "rebuilt contract");
      }
      auto& count = rmodImportedNominalCounts[moduleIndex]
          [import.expectedTypeIndex];
      if (count == std::numeric_limits<uint8_t>::max() || ++count != 1) {
        return setError(
            outError,
            "vm.load: duplicate type import for a foreign nominal "
            "dependency");
      }
    }
  }

  for (std::size_t moduleIndex = 0;
       moduleIndex < images.size();
       ++moduleIndex) {
    const auto& image = images[moduleIndex];
    for (std::size_t typeIndex = 0;
         typeIndex < image.rmodTypes.size();
         ++typeIndex) {
      const auto& type = image.rmodTypes[typeIndex];
      if (type.kind != RmodTypeKind::Nominal)
        continue;
      if (type.moduleIdentitySid >= image.stringPool.size() ||
          image.moduleNameSid >= image.stringPool.size()) {
        return setError(
            outError, "vm.load: nominal type owner is invalid");
      }
      const bool isForeign =
          image.stringPool[type.moduleIdentitySid] !=
          image.stringPool[image.moduleNameSid];
      if (isForeign &&
          rmodImportedNominalCounts[moduleIndex][typeIndex] != 1) {
        return setError(
            outError,
            "vm.load: foreign nominal dependency has no exact Type "
            "import");
      }
    }
  }

  auto referenceNullability = [](const RmodTypeReference& reference) {
    return reference.kind == RmodTypeReferenceKind::Closed
        ? reference.closedType.nullability
        : reference.nullability;
  };
  // Nullable scalars have a boxed runtime carrier. Keep its exact runtime ID
  // distinct from the scalar while spelling portable composite identities using
  // the original scalar identity plus nullable use annotation.
  auto scalarCarrierKey = [](const std::string& key) -> std::string {
    return key.starts_with("Q") ? key.substr(1) : key;
  };
  auto resolvedNullability = [&](
      const RmodTypeReference& reference,
      const std::vector<RmodGenericParameterDeclaration>& parameters,
      const ResolvedTypeArguments& typeArgs) {
    const auto declared = referenceNullability(reference);
    if (declared == RmodNullability::Nullable ||
        reference.kind != RmodTypeReferenceKind::GenericParameter)
      return declared;
    for (std::size_t index = 0; index < parameters.size(); ++index) {
      if (parameters[index].ownerKind == reference.genericOwner &&
          parameters[index].ordinal == reference.genericOrdinal &&
          index < typeArgs.size()) {
        return typeArgs[index].nullability;
      }
    }
    return declared;
  };
  // A shape inside another identity contributes `object` to its runtime key;
  // only a shape's runtime key starts `H{`.
  auto storageKey = [](const std::string& key) -> std::string {
    return key.size() > 1 && key[0] == 'H' && key[1] == '{'
        ? "B" + std::to_string(static_cast<uint8_t>(RmodBuiltInType::Object))
        : key;
  };
  auto rmodReferenceKey = [&](auto&& self,
                                   std::size_t moduleIndex,
                                   const RmodTypeReference& reference,
                                   const std::vector<RmodGenericParameterDeclaration>&
                                       parameters,
                                   const ResolvedTypeArguments& typeArgs,
                                   std::size_t depth) -> std::optional<std::string> {
    if (moduleIndex >= images.size() || depth > 512)
      return std::nullopt;
    const auto& facts = rmodTypeFacts[moduleIndex];
    switch (reference.kind) {
      case RmodTypeReferenceKind::Closed:
        if (reference.closedType.typeIndex >= facts.size())
          return std::nullopt;
        return facts[reference.closedType.typeIndex].key;
      case RmodTypeReferenceKind::GenericParameter: {
        const auto parameter = std::find_if(
            parameters.begin(),
            parameters.end(),
            [&](const RmodGenericParameterDeclaration& candidate) {
              return candidate.ownerKind == reference.genericOwner &&
                  candidate.ordinal == reference.genericOrdinal;
            });
        if (parameter == parameters.end())
          return std::nullopt;
        const auto position = static_cast<std::size_t>(
            std::distance(parameters.begin(), parameter));
        if (position >= typeArgs.size())
          return std::nullopt;
        const auto key = rmodKeyByRuntimeId.find(typeArgs[position].typeId);
        return key == rmodKeyByRuntimeId.end()
            ? std::nullopt
            : std::optional<std::string>(scalarCarrierKey(key->second));
      }
      case RmodTypeReferenceKind::Constructed: {
        if (reference.definitionTypeIndex >= facts.size())
          return std::nullopt;
        std::string key = "C";
        appendKeyAtom(key, facts[reference.definitionTypeIndex].key);
        key += std::to_string(reference.components.size());
        key.push_back(';');
        for (const auto& argument : reference.components) {
          const auto argumentKey = self(
              self,
              moduleIndex,
              argument,
              parameters,
              typeArgs,
              depth + 1);
          if (!argumentKey)
            return std::nullopt;
          key += std::to_string(
              static_cast<uint8_t>(resolvedNullability(argument, parameters, typeArgs)));
          appendKeyAtom(key, storageKey(*argumentKey));
        }
        return key;
      }
      case RmodTypeReferenceKind::Array: {
        if (reference.components.size() != 1)
          return std::nullopt;
        const auto elementKey = self(
            self,
            moduleIndex,
            reference.components[0],
            parameters,
            typeArgs,
            depth + 1);
        if (!elementKey)
          return std::nullopt;
        std::string key = "A" + std::to_string(static_cast<uint8_t>(
            resolvedNullability(reference.components[0], parameters, typeArgs)));
        appendKeyAtom(key, storageKey(*elementKey));
        return key;
      }
      case RmodTypeReferenceKind::Function: {
        if (reference.components.empty() ||
            reference.parameterPassings.size() + 1 !=
                reference.components.size() ||
            reference.parameterMutabilities.size() !=
                reference.parameterPassings.size()) {
          return std::nullopt;
        }
        const auto returnKey = self(
            self,
            moduleIndex,
            reference.components[0],
            parameters,
            typeArgs,
            depth + 1);
        if (!returnKey)
          return std::nullopt;
        std::string key = "F" + std::to_string(static_cast<uint8_t>(
            resolvedNullability(reference.components[0], parameters, typeArgs)));
        appendKeyAtom(key, storageKey(*returnKey));
        key += std::to_string(reference.parameterPassings.size());
        key.push_back(';');
        for (std::size_t index = 0;
             index < reference.parameterPassings.size();
             ++index) {
          const auto& parameterType = reference.components[index + 1];
          const auto parameterKey = self(
              self,
              moduleIndex,
              parameterType,
              parameters,
              typeArgs,
              depth + 1);
          if (!parameterKey)
            return std::nullopt;
          key += std::to_string(static_cast<uint8_t>(
              reference.parameterPassings[index]));
          key += std::to_string(static_cast<uint8_t>(
              reference.parameterMutabilities[index]));
          key += std::to_string(static_cast<uint8_t>(
              resolvedNullability(parameterType, parameters, typeArgs)));
          appendKeyAtom(key, storageKey(*parameterKey));
        }
        return key;
      }
    }
    return std::nullopt;
  };

  auto rmodContractReferenceKey = [&] (
      auto&& self,
      std::size_t moduleIndex,
      const RmodTypeReference& reference,
      const std::vector<RmodGenericParameterDeclaration>& parameters,
      std::size_t depth,
      bool full) -> std::optional<std::string> {
    if (moduleIndex >= images.size() || depth > 512)
      return std::nullopt;
    const auto& facts = rmodTypeFacts[moduleIndex];
    switch (reference.kind) {
      case RmodTypeReferenceKind::Closed:
        if (reference.closedType.typeIndex >= facts.size())
          return std::nullopt;
        return full
            ? facts[reference.closedType.typeIndex].contractKey
            : facts[reference.closedType.typeIndex].key;
      case RmodTypeReferenceKind::GenericParameter: {
        const auto declared = std::find_if(
            parameters.begin(),
            parameters.end(),
            [&](const RmodGenericParameterDeclaration& parameter) {
              return parameter.ownerKind == reference.genericOwner &&
                  parameter.ordinal == reference.genericOrdinal;
            });
        if (declared == parameters.end())
          return std::nullopt;
        return "G" + std::to_string(
            static_cast<uint8_t>(reference.genericOwner)) + ":" +
            std::to_string(reference.genericOrdinal);
      }
      case RmodTypeReferenceKind::Constructed: {
        if (reference.definitionTypeIndex >= facts.size())
          return std::nullopt;
        std::string key = "C";
        appendKeyAtom(key, facts[reference.definitionTypeIndex].key);
        key += std::to_string(reference.components.size());
        key.push_back(';');
        for (const auto& argument : reference.components) {
          const auto argumentKey = self(
              self,
              moduleIndex,
              argument,
              parameters,
              depth + 1,
              full);
          if (!argumentKey)
            return std::nullopt;
          key += std::to_string(
              static_cast<uint8_t>(referenceNullability(argument)));
          appendKeyAtom(key, full ? *argumentKey : storageKey(*argumentKey));
        }
        return key;
      }
      case RmodTypeReferenceKind::Array: {
        if (reference.components.size() != 1)
          return std::nullopt;
        const auto elementKey = self(
            self,
            moduleIndex,
            reference.components[0],
            parameters,
            depth + 1,
            full);
        if (!elementKey)
          return std::nullopt;
        std::string key = "A" + std::to_string(static_cast<uint8_t>(
            referenceNullability(reference.components[0])));
        appendKeyAtom(key, full ? *elementKey : storageKey(*elementKey));
        return key;
      }
      case RmodTypeReferenceKind::Function: {
        if (reference.components.empty() ||
            reference.parameterPassings.size() + 1 !=
                reference.components.size() ||
            reference.parameterMutabilities.size() !=
                reference.parameterPassings.size()) {
          return std::nullopt;
        }
        const auto returnKey = self(
            self,
            moduleIndex,
            reference.components[0],
            parameters,
            depth + 1,
            full);
        if (!returnKey)
          return std::nullopt;
        std::string key = "F" + std::to_string(static_cast<uint8_t>(
            referenceNullability(reference.components[0])));
        appendKeyAtom(key, full ? *returnKey : storageKey(*returnKey));
        key += std::to_string(reference.parameterPassings.size());
        key.push_back(';');
        for (std::size_t index = 0;
             index < reference.parameterPassings.size();
             ++index) {
          const auto& parameterType = reference.components[index + 1];
          const auto parameterKey = self(
              self,
              moduleIndex,
              parameterType,
              parameters,
              depth + 1,
              full);
          if (!parameterKey)
            return std::nullopt;
          key += std::to_string(static_cast<uint8_t>(
              reference.parameterPassings[index]));
          key += std::to_string(static_cast<uint8_t>(
              reference.parameterMutabilities[index]));
          key += std::to_string(static_cast<uint8_t>(
              referenceNullability(parameterType)));
          appendKeyAtom(key, full ? *parameterKey : storageKey(*parameterKey));
        }
        return key;
      }
    }
    return std::nullopt;
  };

  // `full` keys keep unions and string choices; erased keys compare a
  // contract with the executable signature it refines.
  auto rmodContractSignatureKey = [&] (
      std::size_t moduleIndex,
      const RmodContractSignature& signature,
      const std::vector<RmodGenericParameterDeclaration>& parameters,
      bool full)
      -> std::optional<std::string> {
    const auto returnKey = rmodContractReferenceKey(
        rmodContractReferenceKey,
        moduleIndex,
        signature.returnType,
        parameters,
        0,
        full);
    if (!returnKey)
      return std::nullopt;

    std::string key = "R" + std::to_string(static_cast<uint8_t>(
        referenceNullability(signature.returnType)));
    appendKeyAtom(key, *returnKey);
    key += std::to_string(signature.parameters.size());
    key.push_back(';');
    for (const auto& parameter : signature.parameters) {
      const auto parameterKey = rmodContractReferenceKey(
          rmodContractReferenceKey,
          moduleIndex,
          parameter.type,
          parameters,
          0,
          full);
      if (!parameterKey)
        return std::nullopt;
      key += std::to_string(static_cast<uint8_t>(parameter.passing));
      key += std::to_string(static_cast<uint8_t>(parameter.mutability));
      key += std::to_string(static_cast<uint8_t>(
          referenceNullability(parameter.type)));
      appendKeyAtom(key, *parameterKey);
    }
    return key;
  };

  // VM-LOAD-010(2): a template body implements the export's carrier
  // signature. Validate all exports, including those with no importer.
  for (const auto& [identity, location] : rmodExportedCallablesByIdentity) {
    const auto [moduleIndex, exportIndex] = location;
    const auto& image = images[moduleIndex];
    const auto& exported = image.rmodExportedCallables[exportIndex];
    if (!exported.bodyIsTemplate)
      continue;
    const auto& body = image.rmodTemplates[exported.bodyIndex];
    const auto exportKey = rmodContractSignatureKey(moduleIndex, exported.signature, exported.genericParameters, false);
    const auto bodyKey = rmodContractSignatureKey(moduleIndex, body.signature, body.genericParameters, false);
    if (!exportKey || !bodyKey || *exportKey != *bodyKey)
      return setError(outError, "vm.load: exported callable contract does not match its template body");
  }

  using RmodCallableTemplateTarget =
      std::pair<std::size_t, std::size_t>;
  std::vector<std::map<std::string, RmodCallableTemplateTarget>>
      rmodImportedTemplatesByIdentity(images.size());
  for (std::size_t moduleIndex = 0;
       moduleIndex < images.size();
       ++moduleIndex) {
    const auto& image = images[moduleIndex];
    for (const auto& import : image.rmodImports) {
      if (import.kind != RmodImportKind::Callable ||
          import.genericParameters.empty()) {
        continue;
      }
      const auto targetKey = rmodSymbolKey(moduleIndex, import.target);
      const auto exported = targetKey
          ? rmodExportedCallablesByIdentity.find(*targetKey)
          : rmodExportedCallablesByIdentity.end();
      if (!targetKey ||
          exported == rmodExportedCallablesByIdentity.end()) {
        return setError(
            outError,
            "vm.load: generic callable import provider was not "
            "found");
      }
      const auto [providerModuleIndex, exportIndex] = exported->second;
      const auto& provider = images[providerModuleIndex];
      const auto& contract = provider.rmodExportedCallables[exportIndex];
      if (!contract.bodyIsTemplate ||
          contract.bodyIndex >= provider.rmodTemplates.size()) {
        return setError(
            outError,
            "vm.load: generic callable import does not target an "
            "exported template");
      }
      const auto& body = provider.rmodTemplates[contract.bodyIndex];
      const auto bodyKey =
          rmodSymbolKey(providerModuleIndex, body.identity);
      const auto templateTarget = bodyKey
          ? rmodTemplatesByIdentity.find(*bodyKey)
          : rmodTemplatesByIdentity.end();
      if (!bodyKey || *bodyKey != *targetKey ||
          templateTarget == rmodTemplatesByIdentity.end() ||
          templateTarget->second != RmodCallableTemplateTarget{
              providerModuleIndex, contract.bodyIndex}) {
        return setError(
            outError,
            "vm.load: generic callable export does not match its "
            "template body");
      }
      const auto importSignature = rmodContractSignatureKey(
          moduleIndex, import.signature, import.genericParameters, true);
      const auto exportSignature = rmodContractSignatureKey(
          providerModuleIndex,
          contract.signature,
          contract.genericParameters,
          true);
      std::size_t difference = 0;
      if (!rmodGenericParametersEqual(import.genericParameters, contract.genericParameters, &difference)) {
        const auto describe = [difference](const auto& parameters) {
          if (difference == parameters.size())
            return std::string("missing");
          const auto& parameter = parameters[difference];
          return std::to_string(static_cast<unsigned>(parameter.ownerKind)) + ":" +
              std::to_string(parameter.ordinal);
        };
        return contractError(image, provider, import,
            describe(import.genericParameters), describe(contract.genericParameters),
            "vm.load: generic callable import contract mismatch");
      }
      if (!importSignature || !exportSignature || *importSignature != *exportSignature) {
        return contractError(image, provider, import,
            importSignature.value_or("invalid"), exportSignature.value_or("invalid"),
            "vm.load: generic callable import contract mismatch");
      }
      if (!rmodImportedTemplatesByIdentity[moduleIndex]
               .emplace(
                   *targetKey,
                   RmodCallableTemplateTarget{
                       providerModuleIndex, contract.bodyIndex})
               .second) {
        return setError(
            outError,
            "vm.load: duplicate generic callable import target");
      }
    }
  }

  auto resolveRmodCallableTemplate = [&] (
      std::size_t requesterModuleIndex,
      const RmodSymbolIdentity& identity,
      std::string_view context)
      -> std::optional<RmodCallableTemplateTarget> {
    const auto targetKey =
        rmodSymbolKey(requesterModuleIndex, identity);
    if (!targetKey) {
      setError(
          outError,
          "vm.load: " + std::string(context) + " identity is invalid");
      return std::nullopt;
    }
    const auto localOrForeign = rmodTemplatesByIdentity.find(*targetKey);
    if (localOrForeign != rmodTemplatesByIdentity.end() &&
        localOrForeign->second.first == requesterModuleIndex) {
      return localOrForeign->second;
    }
    const auto imported =
        rmodImportedTemplatesByIdentity[requesterModuleIndex].find(
            *targetKey);
    if (imported ==
        rmodImportedTemplatesByIdentity[requesterModuleIndex].end()) {
      setError(
          outError,
          "vm.load: " + std::string(context) +
              " is not authorized by a generic callable import");
      return std::nullopt;
    }
    return imported->second;
  };

  // The bytecode uses IMPORTS table ordinals directly for
  // CALL_IMPORT. Project only closed ordinary callable imports into the VM's
  // runtime import table, preserving every ordinal so the encoded
  // operand remains stable. Generic callable imports continue through the
  // instantiation path and are deliberately not direct-callable.
  for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    auto& image = images[moduleIndex];
    image.imports.assign(image.rmodImports.size(), ModuleImportSpec{});
    out.modules[moduleIndex].resolvedFuncImports.assign(
        image.rmodImports.size(), FuncRef{});
    for (std::size_t importIndex = 0;
         importIndex < image.rmodImports.size();
         ++importIndex) {
      const auto& import = image.rmodImports[importIndex];
      auto& projected = image.imports[importIndex];
      if (import.kind == RmodImportKind::Type) {
        projected.kind = ModuleSymbolKind::Type;
        continue;
      }
      if (import.kind == RmodImportKind::Token) {
        projected.kind = ModuleSymbolKind::Token;
        continue;
      }
      // A native is reached only through CALL_NATIVE, bound by bindNatives;
      // Global keeps CALL_IMPORT from ever naming it.
      if (import.kind == RmodImportKind::Native) {
        projected.kind = ModuleSymbolKind::Global;
        continue;
      }
      // An error code is linked by linkErrorCodes; nothing calls it.
      if (import.kind == RmodImportKind::ErrorCode) {
        projected.kind = ModuleSymbolKind::Global;
        continue;
      }
      if (!import.genericParameters.empty()) {
        projected.kind = ModuleSymbolKind::Global;
        continue;
      }

      const auto targetKey = rmodSymbolKey(moduleIndex, import.target);
      const auto target = targetKey
          ? rmodExportedCallablesByIdentity.find(*targetKey)
          : rmodExportedCallablesByIdentity.end();
      if (target == rmodExportedCallablesByIdentity.end()) {
        return setError(
            outError,
            "vm.load: ordinary callable import provider was not found");
      }
      const auto [providerModuleIndex, exportIndex] = target->second;
      const auto& exported =
          images[providerModuleIndex].rmodExportedCallables[exportIndex];
      if (exported.bodyIsTemplate || !exported.genericParameters.empty() ||
          exported.bodyIndex >= images[providerModuleIndex].functions.size()) {
        return setError(
            outError,
            "vm.load: ordinary callable import targets a template");
      }
      if (providerModuleIndex > std::numeric_limits<uint16_t>::max() ||
          exported.bodyIndex > std::numeric_limits<uint16_t>::max()) {
        return setError(
            outError,
            "vm.load: ordinary callable import target exceeds the VM "
            "address limit");
      }
      const auto importSignature = rmodContractSignatureKey(
          moduleIndex, import.signature, import.genericParameters, true);
      const auto exportSignature = rmodContractSignatureKey(
          providerModuleIndex,
          exported.signature,
          exported.genericParameters,
          true);
      if (!importSignature || !exportSignature ||
          *importSignature != *exportSignature) {
        return contractError(image, images[providerModuleIndex], import,
            importSignature.value_or("invalid"), exportSignature.value_or("invalid"),
            "vm.load: ordinary callable import signature mismatch");
      }
      const bool hasReceiver =
          import.target.declarationKind ==
              RmodSymbolDeclarationKind::InstanceMethod ||
          import.target.declarationKind ==
              RmodSymbolDeclarationKind::Constructor;
      const auto physicalArgumentCount =
          import.signature.parameters.size() + (hasReceiver ? 1u : 0u);
      if (physicalArgumentCount > std::numeric_limits<uint16_t>::max() ||
          image.funcSigArgTypes.size() >
              std::numeric_limits<uint32_t>::max() -
                  physicalArgumentCount) {
        return setError(
            outError,
            "vm.load: ordinary callable import signature is too large");
      }
      if (images[providerModuleIndex].functions[exported.bodyIndex].argCount !=
          physicalArgumentCount) {
        return contractError(image, images[providerModuleIndex], import, std::to_string(physicalArgumentCount),
            std::to_string(images[providerModuleIndex].functions[exported.bodyIndex].argCount),
            "vm.load: ordinary callable import physical signature mismatch");
      }

      projected.kind = ModuleSymbolKind::Func;
      projected.sigIndex = static_cast<uint32_t>(image.funcSigs.size());
      ModuleFunctionSig signature{};
      signature.argStart = static_cast<uint32_t>(image.funcSigArgTypes.size());
      signature.argCount = static_cast<uint16_t>(
          physicalArgumentCount);
      image.funcSigArgTypes.insert(
          image.funcSigArgTypes.end(), signature.argCount, 0);
      image.funcSigs.push_back(signature);
      out.modules[moduleIndex].resolvedFuncImports[importIndex] = FuncRef{
          static_cast<uint16_t>(providerModuleIndex),
          static_cast<uint16_t>(exported.bodyIndex)};
    }
  }

  // spec: VM-LAYOUT-008(4) — a class type template's generic definition is
  // a type-test witness for any of its instantiations. Its
  // runtime id is the definition's, interned by key, so every module that
  // names the definition names the same one.
  for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    const auto& mapping = out.modules[moduleIndex].rmodTypeRuntimeIds;
    for (const auto& templ : images[moduleIndex].rmodTypeTemplates) {
      if (templ.kind != RmodTypeTemplateKind::Class || templ.identityTypeIndex >= mapping.size())
        continue;
      const auto definition = mapping[templ.identityTypeIndex];
      if (definition != 0 && definition < out.runtimeTypes.size())
        out.runtimeTypes[definition].isClassTemplateDefinition = true;
    }
  }

  // Closed base dispatch must be available before generic class roots are
  // stamped: a generic derived class can inherit a non-generic local or
  // imported base and reuse its vtable/itable implementations.
  if (!mergeRmodDispatchAndClosures(
          images,
          rmodTypeFacts,
          out,
          RmodMetadataMergePhase::GenericClassBases,
          outError)) {
    return false;
  }

  // Virtual generic methods (VM-GEN-011): the template and
  // arguments each stamped class came from, and each generic virtual site's
  // introducing template at the site's arguments (parallel to
  // out.genericVirtualSites), keyed for interning.
  struct RmodStampedClassOrigin {
    std::size_t moduleIndex = 0;
    std::size_t templateIndex = 0;
    ResolvedTypeArguments typeArgs;
  };
  std::map<uint32_t, RmodStampedClassOrigin> rmodStampedClassOrigins;
  struct RmodGenericSiteOrigin {
    std::size_t moduleIndex = 0;
    std::size_t templateIndex = 0;
    ResolvedTypeArguments typeArgs;
  };
  std::vector<RmodGenericSiteOrigin> rmodGenericSiteOrigins;
  std::map<std::string, uint32_t> rmodGenericSiteIds;

  struct RmodTypeInstantiationEntry {
    uint32_t runtimeTypeId = 0;
    InstantiationStatus status{InstantiationStatus::Stamping};
  };
  struct ExistingRmodTypeSnapshot {
    uint32_t runtimeTypeId = 0;
    RuntimeTypeDescriptor descriptor;
    RuntimeTypeKind kind{RuntimeTypeKind::Unknown};
    uint8_t isReference = 0;
    RuntimeInterfaceType interfaceType;
    RuntimeClassTemplateType classType;
    VmModule::VmClassLayout classLayout;
    ClassVtables classDispatch;
    std::optional<FuncRef> closureFunction;
    std::optional<uint32_t> closureExposedTypeId;
  };
  struct RmodTypeInstantiationTransaction {
    std::size_t originalGenericSiteCount = 0;
    std::size_t originalRuntimeTypeCount = 0;
    std::size_t originalRuntimeKindCount = 0;
    std::size_t originalTypeIsRefCount = 0;
    std::size_t originalValueLayoutCount = 0;
    std::size_t originalClassLayoutCount = 0;
    std::size_t originalClassVtableCount = 0;
    std::size_t originalClosureFunctionCount = 0;
    std::size_t originalClosureExposedTypeCount = 0;
    std::size_t originalInterfaceTypeCount = 0;
    std::size_t originalRuntimeClassCount = 0;
    std::vector<std::string> cacheKeys;
    std::vector<std::string> runtimeKeys;
    std::vector<uint32_t> runtimeIds;
    std::vector<ExistingRmodTypeSnapshot> existingTypes;
  };
  std::map<std::string, RmodTypeInstantiationEntry>
      rmodTypeInstantiationCache;
  // Generic class bases (VM-GEN-010(2)). A class
  // instantiation resolving its base waits for that base, by key. When the
  // base is still being stamped but is not waiting, through a chain of bases,
  // for the class itself (a field or signature of the base names the class),
  // the class is deferred and stamped as soon as its base completes. A wait
  // chain that returns to the class is a base cycle.
  std::map<std::string, std::string> rmodClassBaseWaits;
  struct RmodDeferredClassStamp {
    std::size_t moduleIndex = 0;
    std::size_t templateIndex = 0;
    ResolvedTypeArguments typeArgs;
    std::string key;
    std::string displayName;
    std::size_t depth = 0;
  };
  std::map<std::string, std::vector<RmodDeferredClassStamp>>
      rmodDeferredClassStamps;

  auto beginRmodTypeTransaction = [&] {
    RmodTypeInstantiationTransaction transaction;
    transaction.originalGenericSiteCount = out.genericVirtualSites.size();
    transaction.originalRuntimeTypeCount = out.runtimeTypes.size();
    transaction.originalRuntimeKindCount = out.runtimeTypeKinds.size();
    transaction.originalTypeIsRefCount = out.typeIsRef.size();
    transaction.originalValueLayoutCount = out.valueLayouts.size();
    transaction.originalClassLayoutCount = out.classLayouts.size();
    transaction.originalClassVtableCount = out.classVtables.size();
    transaction.originalClosureFunctionCount = out.closureFuncs.size();
    transaction.originalClosureExposedTypeCount =
        out.closureExposedTypeIds.size();
    transaction.originalInterfaceTypeCount = out.runtimeInterfaces.size();
    transaction.originalRuntimeClassCount = out.runtimeClasses.size();
    return transaction;
  };

  auto snapshotExistingRmodType = [&] (
      uint32_t runtimeTypeId,
      RmodTypeInstantiationTransaction& transaction) {
    if (runtimeTypeId >= transaction.originalRuntimeTypeCount ||
        std::any_of(
            transaction.existingTypes.begin(),
            transaction.existingTypes.end(),
            [&](const ExistingRmodTypeSnapshot& snapshot) {
              return snapshot.runtimeTypeId == runtimeTypeId;
            })) {
      return;
    }
    ExistingRmodTypeSnapshot snapshot;
    snapshot.runtimeTypeId = runtimeTypeId;
    snapshot.descriptor = out.runtimeTypes[runtimeTypeId];
    if (runtimeTypeId < out.runtimeTypeKinds.size())
      snapshot.kind = out.runtimeTypeKinds[runtimeTypeId];
    if (runtimeTypeId < out.typeIsRef.size())
      snapshot.isReference = out.typeIsRef[runtimeTypeId];
    if (runtimeTypeId < out.runtimeInterfaces.size())
      snapshot.interfaceType = out.runtimeInterfaces[runtimeTypeId];
    if (runtimeTypeId < out.runtimeClasses.size())
      snapshot.classType = out.runtimeClasses[runtimeTypeId];
    if (runtimeTypeId < out.classLayouts.size())
      snapshot.classLayout = out.classLayouts[runtimeTypeId];
    if (runtimeTypeId < out.classVtables.size())
      snapshot.classDispatch = out.classVtables[runtimeTypeId];
    if (runtimeTypeId < out.closureFuncs.size())
      snapshot.closureFunction = out.closureFuncs[runtimeTypeId];
    if (runtimeTypeId < out.closureExposedTypeIds.size()) {
      snapshot.closureExposedTypeId =
          out.closureExposedTypeIds[runtimeTypeId];
    }
    transaction.existingTypes.push_back(std::move(snapshot));
  };

  auto rollBackRmodTypeTransaction = [&] (
      RmodTypeInstantiationTransaction& transaction) {
    for (const auto& snapshot : transaction.existingTypes) {
      const auto runtimeTypeId = snapshot.runtimeTypeId;
      if (runtimeTypeId < out.runtimeTypes.size())
        out.runtimeTypes[runtimeTypeId] = snapshot.descriptor;
      if (runtimeTypeId < out.runtimeTypeKinds.size())
        out.runtimeTypeKinds[runtimeTypeId] = snapshot.kind;
      if (runtimeTypeId < out.typeIsRef.size())
        out.typeIsRef[runtimeTypeId] = snapshot.isReference;
      if (runtimeTypeId < out.runtimeInterfaces.size())
        out.runtimeInterfaces[runtimeTypeId] = snapshot.interfaceType;
      if (runtimeTypeId < out.runtimeClasses.size())
        out.runtimeClasses[runtimeTypeId] = snapshot.classType;
      if (runtimeTypeId < out.classLayouts.size())
        out.classLayouts[runtimeTypeId] = snapshot.classLayout;
      if (runtimeTypeId < out.classVtables.size())
        out.classVtables[runtimeTypeId] = snapshot.classDispatch;
      if (snapshot.closureFunction && runtimeTypeId < out.closureFuncs.size())
        out.closureFuncs[runtimeTypeId] = *snapshot.closureFunction;
      if (snapshot.closureExposedTypeId &&
          runtimeTypeId < out.closureExposedTypeIds.size()) {
        out.closureExposedTypeIds[runtimeTypeId] =
            *snapshot.closureExposedTypeId;
      }
    }
    for (const auto& key : transaction.cacheKeys) {
      rmodTypeInstantiationCache.erase(key);
      rmodClassBaseWaits.erase(key);
      rmodDeferredClassStamps.erase(key);
    }
    for (const auto& key : transaction.runtimeKeys)
      rmodRuntimeIdByKey.erase(key);
    for (const auto runtimeTypeId : transaction.runtimeIds)
      rmodKeyByRuntimeId.erase(runtimeTypeId);
    // RMOD-TEMPLATE-002: nested generic dispatch sites share their stamp's lifetime.
    out.genericVirtualSites.resize(transaction.originalGenericSiteCount);
    rmodGenericSiteOrigins.resize(transaction.originalGenericSiteCount);
    for (auto it = rmodGenericSiteIds.begin(); it != rmodGenericSiteIds.end();) {
      if (it->second >= transaction.originalGenericSiteCount)
        it = rmodGenericSiteIds.erase(it);
      else
        ++it;
    }
    out.runtimeTypes.resize(transaction.originalRuntimeTypeCount);
    out.runtimeTypeKinds.resize(transaction.originalRuntimeKindCount);
    out.typeIsRef.resize(transaction.originalTypeIsRefCount);
    out.valueLayouts.resize(transaction.originalValueLayoutCount);
    out.classLayouts.resize(transaction.originalClassLayoutCount);
    out.classVtables.resize(transaction.originalClassVtableCount);
    out.closureFuncs.resize(transaction.originalClosureFunctionCount);
    out.closureExposedTypeIds.resize(
        transaction.originalClosureExposedTypeCount);
    out.runtimeInterfaces.resize(transaction.originalInterfaceTypeCount);
    out.runtimeClasses.resize(transaction.originalRuntimeClassCount);
  };

  auto rmodTypeTemplate = [&] (
      std::size_t moduleIndex,
      uint32_t nominalTypeIndex)
      -> std::optional<std::pair<std::size_t, std::size_t>> {
    if (moduleIndex >= images.size() ||
        nominalTypeIndex >= rmodTypeFacts[moduleIndex].size()) {
      setError(outError, "vm.load: type-template target is out of range");
      return std::nullopt;
    }
    const auto& image = images[moduleIndex];
    const auto& target = image.rmodTypes[nominalTypeIndex];
    if (target.kind != RmodTypeKind::Nominal) {
      setError(outError, "vm.load: type-template target is not nominal");
      return std::nullopt;
    }
    const auto& targetKey = rmodTypeFacts[moduleIndex][nominalTypeIndex].key;
    const auto found = rmodTypeTemplatesByIdentity.find(targetKey);
    if (found == rmodTypeTemplatesByIdentity.end())
      return std::nullopt;
    return found->second;
  };

  auto rmodTypeParametersAreValid = [] (
      const std::vector<RmodGenericParameterDeclaration>& parameters,
      uint32_t arity) {
    if (parameters.size() != arity)
      return false;
    for (std::size_t index = 0; index < parameters.size(); ++index) {
      if (parameters[index].ownerKind !=
              RmodGenericParameterOwnerKind::Type ||
          parameters[index].ordinal != index) {
        return false;
      }
    }
    return true;
  };

  auto rmodTypeDisplay = [&] (
      uint32_t runtimeTypeId,
      RmodNullability nullability) {
    auto display = runtimeTypeId < out.runtimeTypes.size() &&
            !out.runtimeTypes[runtimeTypeId].displayName.empty()
        ? out.runtimeTypes[runtimeTypeId].displayName
        : "t#" + std::to_string(runtimeTypeId);
    if (nullability == RmodNullability::Nullable && !display.ends_with("?"))
      display.push_back('?');
    return display;
  };

  auto reserveRmodRuntimeType = [&] (
      const std::string& key,
      std::string displayName,
      RuntimeTypeKind kind,
      RmodTypeInstantiationTransaction& transaction)
      -> std::optional<uint32_t> {
    if (const auto existing = rmodRuntimeIdByKey.find(key);
        existing != rmodRuntimeIdByKey.end()) {
      snapshotExistingRmodType(existing->second, transaction);
      return existing->second;
    }
    const auto next = std::max(
        {out.runtimeTypes.size(), out.runtimeTypeKinds.size(),
         out.typeIsRef.size(), out.valueLayouts.size(), out.classLayouts.size(),
         out.classVtables.size(), out.closureFuncs.size(),
         out.closureExposedTypeIds.size(), out.runtimeInterfaces.size(),
         out.runtimeClasses.size(),
         static_cast<std::size_t>(1)});
    if (next > std::numeric_limits<uint32_t>::max()) {
      setError(outError, "vm.load: runtime type universe is too large");
      return std::nullopt;
    }
    const auto runtimeTypeId = static_cast<uint32_t>(next);
    out.runtimeTypes.resize(next + 1);
    out.runtimeTypeKinds.resize(next + 1, RuntimeTypeKind::Unknown);
    out.typeIsRef.resize(next + 1, 0);
    out.typeIsCapability.resize(next + 1, 0);
    out.valueLayouts.resize(next + 1);
    out.classLayouts.resize(next + 1);
    out.classVtables.resize(next + 1);
    out.closureFuncs.resize(
        next + 1,
        FuncRef{std::numeric_limits<uint16_t>::max(), 0});
    out.closureExposedTypeIds.resize(next + 1, 0);
    out.runtimeInterfaces.resize(next + 1);
    out.runtimeClasses.resize(next + 1);
    out.runtimeTypes[runtimeTypeId].kind = kind;
    out.runtimeTypes[runtimeTypeId].displayName = std::move(displayName);
    out.runtimeTypes[runtimeTypeId].canonicalIdentity = publicClassIdentity(key);
    out.runtimeTypeKinds[runtimeTypeId] = kind;
    out.typeIsRef[runtimeTypeId] = isReferenceRuntimeKind(kind) ? 1 : 0;
    rmodRuntimeIdByKey.emplace(key, runtimeTypeId);
    rmodKeyByRuntimeId.emplace(runtimeTypeId, key);
    transaction.runtimeKeys.push_back(key);
    transaction.runtimeIds.push_back(runtimeTypeId);
    return runtimeTypeId;
  };

  std::vector<InstantiationState> rmodInstantiationStates(images.size());
  // VM-GEN-002(4), VM-CONF-003: discard provisional functions and types together.
  auto rollBackStamp = [&](RmodTypeInstantiationTransaction& types,
                           InstantiationTransaction& callables) {
    for (const auto& created : callables.entries)
      rmodInstantiationStates[created.moduleIndex].cache.erase(created.key);
    rollBackRmodCallableRuntimeState(callables);
    rollBackRmodTypeTransaction(types);
  };

  std::function<std::optional<uint16_t>(
      std::size_t,
      std::size_t,
      const ResolvedTypeArguments&,
      RmodTypeInstantiationTransaction&,
      InstantiationTransaction&,
      std::size_t)> instantiateRmodTemplate;
  std::function<std::optional<uint32_t>(
      std::size_t,
      std::size_t,
      const ResolvedTypeArguments&,
      const std::string&,
      const std::string&,
      RmodTypeInstantiationTransaction&,
      InstantiationTransaction&,
      std::size_t)> instantiateRmodType;
  std::function<std::optional<uint32_t>(
      std::size_t,
      const RmodTypeReference&,
      const std::vector<RmodGenericParameterDeclaration>&,
      const ResolvedTypeArguments&,
      RmodTypeInstantiationTransaction&,
      InstantiationTransaction&,
      std::size_t,
      std::string_view)> resolveRmodRuntimeType;

  resolveRmodRuntimeType = [&] (
      std::size_t moduleIndex,
      const RmodTypeReference& reference,
      const std::vector<RmodGenericParameterDeclaration>& parameters,
      const ResolvedTypeArguments& typeArgs,
      RmodTypeInstantiationTransaction& transaction,
      InstantiationTransaction& callableTransaction,
      std::size_t depth,
      std::string_view context) -> std::optional<uint32_t> {
    if (depth >= instantiationLimits.maximumDepth) {
      reportInstantiationBudget(
          callableTransaction, "depth", instantiationLimits.maximumDepth);
      return std::nullopt;
    }
    const auto key = rmodReferenceKey(
        rmodReferenceKey,
        moduleIndex,
        reference,
        parameters,
        typeArgs,
        0);
    if (!key) {
      setError(outError, "vm.load: " + std::string(context) + " is unresolved");
      return std::nullopt;
    }

    if (reference.kind == RmodTypeReferenceKind::Closed) {
      if (reference.closedType.typeIndex >=
          images[moduleIndex].rmodTypes.size()) {
        setError(outError, "vm.load: " + std::string(context) + " is out of range");
        return std::nullopt;
      }
      const auto& closed =
          images[moduleIndex].rmodTypes[reference.closedType.typeIndex];
      if (closed.kind == RmodTypeKind::Constructed) {
        RmodTypeReference expanded{};
        expanded.kind = RmodTypeReferenceKind::Constructed;
        expanded.definitionTypeIndex = closed.definitionTypeIndex;
        expanded.nullability = reference.closedType.nullability;
        expanded.components.reserve(closed.arguments.size());
        for (const auto& argument : closed.arguments) {
          RmodTypeReference component{};
          component.kind = RmodTypeReferenceKind::Closed;
          component.closedType = argument;
          expanded.components.push_back(std::move(component));
        }
        return resolveRmodRuntimeType(
            moduleIndex,
            expanded,
            parameters,
            typeArgs,
            transaction,
            callableTransaction,
            depth + 1,
            context);
      }
      const auto existing = rmodRuntimeIdByKey.find(*key);
      if (existing == rmodRuntimeIdByKey.end()) {
        setError(outError, "vm.load: " + std::string(context) + " is not interned");
        return std::nullopt;
      }
      if (reference.closedType.nullability == RmodNullability::Nullable &&
          closed.kind == RmodTypeKind::BuiltIn && isRmodScalar(closed.builtInKind)) {
        const auto scalarType = existing->second;
        const auto carrier = reserveRmodRuntimeType("Q" + *key,
            out.runtimeTypes[scalarType].displayName + "?",
            RuntimeTypeKind::Reference, transaction);
        if (carrier)
          out.runtimeTypes[*carrier].nullableScalarTypeId = scalarType;
        return carrier;
      }
      return existing->second;
    }

    if (reference.kind == RmodTypeReferenceKind::GenericParameter) {
      for (std::size_t index = 0; index < parameters.size(); ++index) {
        if (parameters[index].ownerKind == reference.genericOwner &&
            parameters[index].ordinal == reference.genericOrdinal &&
            index < typeArgs.size())
          return typeArgs[index].typeId;
      }
      setError(outError, "vm.load: generic runtime type is unresolved");
      return std::nullopt;
    }

    if (reference.kind == RmodTypeReferenceKind::Array) {
      if (reference.components.size() != 1) {
        setError(outError, "vm.load: array type recipe is malformed");
        return std::nullopt;
      }
      const auto element = resolveRmodRuntimeType(
          moduleIndex,
          reference.components[0],
          parameters,
          typeArgs,
          transaction,
          callableTransaction,
          depth + 1,
          context);
      if (!element)
        return std::nullopt;
      if (const auto existing = rmodRuntimeIdByKey.find(*key);
          existing != rmodRuntimeIdByKey.end()) {
        return existing->second;
      }
      const auto runtimeTypeId = reserveRmodRuntimeType(
          *key,
          "array<" + rmodTypeDisplay(
              *element, resolvedNullability(reference.components[0], parameters, typeArgs)) + ">",
          RuntimeTypeKind::Array,
          transaction);
      if (runtimeTypeId) {
        out.runtimeTypes[*runtimeTypeId].elementTypeId = *element;
        out.runtimeTypes[*runtimeTypeId].elementNullable =
            resolvedNullability(reference.components[0], parameters, typeArgs) == RmodNullability::Nullable;
      }
      return runtimeTypeId;
    }

    if (reference.kind == RmodTypeReferenceKind::Function) {
      if (reference.components.empty() ||
          reference.parameterPassings.size() + 1 != reference.components.size() ||
          reference.parameterMutabilities.size() !=
              reference.parameterPassings.size()) {
        setError(outError, "vm.load: function type recipe is malformed");
        return std::nullopt;
      }
      std::vector<uint32_t> components;
      components.reserve(reference.components.size());
      for (const auto& component : reference.components) {
        const auto resolved = resolveRmodRuntimeType(
            moduleIndex,
            component,
            parameters,
            typeArgs,
            transaction,
            callableTransaction,
            depth + 1,
            context);
        if (!resolved)
          return std::nullopt;
        components.push_back(*resolved);
      }
      if (const auto existing = rmodRuntimeIdByKey.find(*key);
          existing != rmodRuntimeIdByKey.end()) {
        return existing->second;
      }
      std::string display = "fn(";
      for (std::size_t index = 1; index < components.size(); ++index) {
        if (index != 1)
          display += ", ";
        if (reference.parameterPassings[index - 1] == RmodPassStyle::Ref)
          display += "ref ";
        else if (reference.parameterPassings[index - 1] ==
                 RmodPassStyle::RefMut)
          display += "ref mut ";
        display += rmodTypeDisplay(
            components[index],
            resolvedNullability(reference.components[index], parameters, typeArgs));
      }
      display += ") -> ";
      display += rmodTypeDisplay(
          components[0],
          resolvedNullability(reference.components[0], parameters, typeArgs));
      const auto functionTypeId = reserveRmodRuntimeType(
          *key, std::move(display), RuntimeTypeKind::Function, transaction);
      // spec: VM-VER-017(3) — a stamped function type records its shape, so
      // the loader relates it as it relates one a module's TYPES spells.
      if (functionTypeId && runtimeTypeKind(out, *functionTypeId) == RuntimeTypeKind::Function &&
          out.runtimeTypes[*functionTypeId].functionShapeTypeIds.empty()) {
        auto& shape = out.runtimeTypes[*functionTypeId];
        for (const auto passing : reference.parameterPassings)
          shape.functionParameterPassings.push_back(static_cast<uint8_t>(passing));
        for (std::size_t index = 0; index < components.size(); ++index) {
          shape.functionShapeTypeIds.push_back(components[index]);
          shape.functionShapeNullable.push_back(
              resolvedNullability(reference.components[index], parameters, typeArgs) ==
                      RmodNullability::Nullable ? 1 : 0);
        }
      }
      return functionTypeId;
    }

    if (reference.definitionTypeIndex >= images[moduleIndex].rmodTypes.size()) {
      setError(outError, "vm.load: constructed type definition is out of range");
      return std::nullopt;
    }
    const auto& definition =
        images[moduleIndex].rmodTypes[reference.definitionTypeIndex];
    if (definition.kind != RmodTypeKind::Nominal) {
      setError(outError, "vm.load: constructed type definition is not nominal");
      return std::nullopt;
    }
    if (definition.genericArity != reference.components.size()) {
      setError(outError, "vm.load: constructed type arity mismatch");
      return std::nullopt;
    }
    ResolvedTypeArguments arguments;
    arguments.reserve(reference.components.size());
    std::string display =
        rmodTypeFacts[moduleIndex][reference.definitionTypeIndex].displayName;
    display.push_back('<');
    for (std::size_t index = 0; index < reference.components.size(); ++index) {
      const auto& component = reference.components[index];
      const auto resolved = resolveRmodRuntimeType(
          moduleIndex,
          component,
          parameters,
          typeArgs,
          transaction,
          callableTransaction,
          depth + 1,
          context);
      if (!resolved)
        return std::nullopt;
      arguments.push_back({*resolved, resolvedNullability(component, parameters, typeArgs)});
      if (index != 0)
        display += ", ";
      display += rmodTypeDisplay(*resolved, arguments.back().nullability);
    }
    display.push_back('>');

    const auto typeTemplate =
        rmodTypeTemplate(moduleIndex, reference.definitionTypeIndex);
    if (typeTemplate) {
      return instantiateRmodType(
          typeTemplate->first,
          typeTemplate->second,
          arguments,
          *key,
          display,
          transaction,
          callableTransaction,
          depth + 1);
    }
    if (outError && !outError->empty())
      return std::nullopt;
    if (const auto existing = rmodRuntimeIdByKey.find(*key);
        existing != rmodRuntimeIdByKey.end()) {
      return existing->second;
    }
    setError(outError, "vm.load: constructed type template was not found");
    return std::nullopt;
  };

  auto validateRmodTemplateSlot = [&] (
      std::size_t moduleIndex,
      const RmodTemplateValueSlotDescriptor& slot,
      const std::vector<RmodGenericParameterDeclaration>& parameters,
      const ResolvedTypeArguments& typeArgs,
      RmodTypeInstantiationTransaction& typeTransaction,
      InstantiationTransaction& callableTransaction,
      std::size_t depth,
      bool allowTransport,
      std::string_view context,
      uint32_t* resolvedType = nullptr) {
    const auto semanticType = resolveRmodRuntimeType(
        moduleIndex,
        slot.semanticType,
        parameters,
        typeArgs,
        typeTransaction,
        callableTransaction,
        depth + 1,
        context);
    if (!semanticType)
      return false;
    if (resolvedType)
      *resolvedType = *semanticType;
    return validateProjectedRmodSlot(
        slot.kind, slot.role, *semanticType, slot.semanticType.kind == RmodTypeReferenceKind::Closed
            ? slot.semanticType.closedType.nullability : slot.semanticType.nullability, allowTransport, context);
  };

  instantiateRmodType = [&] (
      std::size_t moduleIndex,
      std::size_t templateIndex,
      const ResolvedTypeArguments& typeArgs,
      const std::string& key,
      const std::string& displayName,
      RmodTypeInstantiationTransaction& transaction,
      InstantiationTransaction& callableTransaction,
      std::size_t depth) -> std::optional<uint32_t> {
    if (const auto existing = rmodTypeInstantiationCache.find(key);
        existing != rmodTypeInstantiationCache.end()) {
      return existing->second.runtimeTypeId;
    }
    RequestChainScope requestScope(
        callableTransaction.requestChain,
        typeRequestFrame(moduleIndex, displayName));
    if (depth >= instantiationLimits.maximumDepth) {
      reportInstantiationBudget(
          callableTransaction, "depth", instantiationLimits.maximumDepth);
      return std::nullopt;
    }
    if (callableTransaction.newKeyCount >=
        instantiationLimits.maximumNewKeys) {
      reportInstantiationBudget(
          callableTransaction,
          "new keys",
          instantiationLimits.maximumNewKeys);
      return std::nullopt;
    }
    if (moduleIndex >= images.size() ||
        templateIndex >= images[moduleIndex].rmodTypeTemplates.size()) {
      setError(outError, "vm.load: type-template definition is out of range");
      return std::nullopt;
    }
    const auto& image = images[moduleIndex];
    const auto& templ = image.rmodTypeTemplates[templateIndex];
    if (templ.identityTypeIndex >= image.rmodTypes.size() ||
        image.rmodTypes[templ.identityTypeIndex].kind !=
            RmodTypeKind::Nominal) {
      setError(outError, "vm.load: type-template identity is not nominal");
      return std::nullopt;
    }
    const auto arity = image.rmodTypes[templ.identityTypeIndex].genericArity;
    if (arity != typeArgs.size() ||
        !rmodTypeParametersAreValid(templ.genericParameters, arity)) {
      setError(outError, "vm.load: type-template argument count mismatch");
      return std::nullopt;
    }
    if (templ.kind == RmodTypeTemplateKind::Interface &&
        (templ.baseType || !templ.interfaces.empty() ||
         templ.layout.headerSize != 0 || templ.layout.minimumAlignment != 0 ||
         !templ.layout.fields.empty() || !templ.methods.empty() ||
         !templ.vtable.empty() || !templ.interfaceDispatch.empty() ||
         templ.closureBody)) {
      setError(outError, "vm.load: Interface type template has class metadata");
      return std::nullopt;
    }
    if (templ.kind == RmodTypeTemplateKind::Class &&
        (!templ.baseInterfaces.empty() || !templ.members.empty())) {
      setError(outError, "vm.load: Class type template has interface metadata");
      return std::nullopt;
    }

    const auto templateRole = rmodIntrinsicRoleByTypeKey.find(
        rmodTypeFacts[moduleIndex][templ.identityTypeIndex].key);
    const bool isCapabilityTemplate =
        templateRole != rmodIntrinsicRoleByTypeKey.end() &&
        templateRole->second == RmodIntrinsicTypeRole::Capability;
    // A Cap<S> instance is an opaque scalar binding, not an interface reference.
    const auto runtimeKind = templ.kind == RmodTypeTemplateKind::Class
        ? RuntimeTypeKind::Class
        : isCapabilityTemplate ? RuntimeTypeKind::Value
                               : RuntimeTypeKind::Interface;
    const auto runtimeTypeId = reserveRmodRuntimeType(
        key, displayName, runtimeKind, transaction);
    if (!runtimeTypeId)
      return std::nullopt;
    const auto [entry, inserted] = rmodTypeInstantiationCache.emplace(
        key,
        RmodTypeInstantiationEntry{
            *runtimeTypeId, InstantiationStatus::Stamping});
    if (!inserted) {
      setError(outError, "vm.load: type-template cache collision");
      return std::nullopt;
    }
    transaction.cacheKeys.push_back(key);
    ++callableTransaction.newKeyCount;
    snapshotExistingRmodType(*runtimeTypeId, transaction);
    out.runtimeTypes[*runtimeTypeId].kind = runtimeKind;
    out.runtimeTypes[*runtimeTypeId].displayName = displayName;
    out.runtimeTypes[*runtimeTypeId].canonicalIdentity = publicClassIdentity(key);
    if (runtimeKind == RuntimeTypeKind::Interface &&
        templ.identityTypeIndex < out.modules[moduleIndex].rmodTypeRuntimeIds.size() &&
        out.runtimeTypes[out.modules[moduleIndex].rmodTypeRuntimeIds[templ.identityTypeIndex]].role ==
            RmodIntrinsicTypeRole::TypedResult)
      out.runtimeTypes[*runtimeTypeId].resultPayloadTypeId = typeArgs.front().typeId;
    // spec: VM-LAYOUT-008(4) — the class remembers its template's definition.
    if (templ.kind == RmodTypeTemplateKind::Class &&
        templ.identityTypeIndex < out.modules[moduleIndex].rmodTypeRuntimeIds.size()) {
      out.runtimeTypes[*runtimeTypeId].classTemplateTypeId =
          out.modules[moduleIndex].rmodTypeRuntimeIds[templ.identityTypeIndex];
    }
    out.runtimeTypeKinds[*runtimeTypeId] = runtimeKind;
    out.typeIsRef[*runtimeTypeId] = isCapabilityTemplate ? 0 : 1;
    out.typeIsCapability[*runtimeTypeId] = isCapabilityTemplate ? 1 : 0;

    if (templ.kind == RmodTypeTemplateKind::Class) {
      // Class projection follows below. The provisional cache/kind publication
      // above is intentional: exact self references through handle fields reuse
      // this slot while the concrete layout and dispatch tables are pending.
    } else {

    RuntimeInterfaceType projected;
    projected.isValid = true;
    std::set<uint32_t> baseTypes;
    for (const auto& base : templ.baseInterfaces) {
      const auto baseType = resolveRmodRuntimeType(
          moduleIndex,
          base,
          templ.genericParameters,
          typeArgs,
          transaction,
          callableTransaction,
          depth + 1,
          "interface base type recipe");
      if (!baseType)
        return std::nullopt;
      if (*baseType == *runtimeTypeId ||
          runtimeTypeKind(out, *baseType) != RuntimeTypeKind::Interface ||
          !baseTypes.insert(*baseType).second) {
        setError(outError, "vm.load: interface base type is invalid");
        return std::nullopt;
      }
      projected.baseTypeIds.push_back(*baseType);
    }

    std::set<uint32_t> slots;
    projected.members.reserve(templ.members.size());
    for (const auto& member : templ.members) {
      if (member.identity.ownerKind != RmodFunctionOwnerKind::Type ||
          member.identity.ownerTypeIndex != templ.identityTypeIndex ||
          member.identity.declarationKind !=
              RmodSymbolDeclarationKind::InstanceMethod ||
          member.identity.declaredGenericArity != 0) {
        setError(
            outError,
            "vm.load: interface member owner is invalid");
        return std::nullopt;
      }
      if (member.slot >= templ.members.size() ||
          !slots.insert(member.slot).second ||
          member.genericParameters.size() != templ.genericParameters.size()) {
        setError(outError, "vm.load: interface member slot is invalid");
        return std::nullopt;
      }
      for (std::size_t index = 0;
           index < member.genericParameters.size();
           ++index) {
        if (member.genericParameters[index].ownerKind !=
                templ.genericParameters[index].ownerKind ||
            member.genericParameters[index].ordinal !=
                templ.genericParameters[index].ordinal) {
          setError(outError, "vm.load: interface member scope is invalid");
          return std::nullopt;
        }
      }
      RuntimeInterfaceMember runtimeMember;
      runtimeMember.slot = member.slot;
      runtimeMember.parameterTypeIds.reserve(member.signature.parameters.size());
      runtimeMember.parameterNullabilities.reserve(
          member.signature.parameters.size());
      runtimeMember.parameterPassings.reserve(member.signature.parameters.size());
      runtimeMember.parameterMutabilities.reserve(member.signature.parameters.size());
      for (const auto& parameter : member.signature.parameters) {
        const auto parameterType = resolveRmodRuntimeType(
            moduleIndex,
            parameter.type,
            templ.genericParameters,
            typeArgs,
            transaction,
            callableTransaction,
            depth + 1,
            "interface member parameter recipe");
        if (!parameterType)
          return std::nullopt;
        runtimeMember.parameterTypeIds.push_back(*parameterType);
        runtimeMember.parameterNullabilities.push_back(
            resolvedNullability(parameter.type, templ.genericParameters, typeArgs));
        runtimeMember.parameterPassings.push_back(parameter.passing);
        runtimeMember.parameterMutabilities.push_back(parameter.mutability);
      }
      const auto returnType = resolveRmodRuntimeType(
          moduleIndex,
          member.signature.returnType,
          templ.genericParameters,
          typeArgs,
          transaction,
          callableTransaction,
          depth + 1,
          "interface member return recipe");
      if (!returnType)
        return std::nullopt;
      runtimeMember.returnTypeId = *returnType;
      runtimeMember.returnNullability =
          resolvedNullability(member.signature.returnType, templ.genericParameters, typeArgs);
      projected.members.push_back(std::move(runtimeMember));
    }
    std::sort(
        projected.members.begin(),
        projected.members.end(),
        [](const RuntimeInterfaceMember& left,
           const RuntimeInterfaceMember& right) {
          return left.slot < right.slot;
        });
    out.runtimeInterfaces[*runtimeTypeId] = std::move(projected);
    entry->second.status = InstantiationStatus::VerifiedPending;
    return runtimeTypeId;
    }

    constexpr uint32_t kSlotSize = sizeof(int32_t);
    if (templ.layout.headerSize < kSlotSize ||
        templ.layout.headerSize % kSlotSize != 0 ||
        templ.layout.minimumAlignment == 0 ||
        (templ.layout.minimumAlignment &
         (templ.layout.minimumAlignment - 1u)) != 0 ||
        templ.layout.headerSize / kSlotSize >
            std::numeric_limits<uint16_t>::max()) {
      setError(outError, "vm.load: Class type-template layout is invalid");
      return std::nullopt;
    }

    RuntimeClassTemplateType projectedClass;
    projectedClass.isValid = true;
    projectedClass.alignment = std::max(kSlotSize, templ.layout.minimumAlignment);
    VmModule::VmClassLayout projectedLayout;
    projectedLayout.isValid = true;
    projectedLayout.isCell = templ.isCell;
    projectedLayout.headerSlots = static_cast<uint16_t>(
        templ.layout.headerSize / kSlotSize);

    // VM-GEN-010(1): a class template's base is Object, a
    // closed class, or a class type constructed over a class type template
    // (local, or imported with its template contract), closed or over this
    // template's parameters. A constructed base is stamped first and must be
    // complete before this class copies its layout, fields and dispatch.
    bool constructedBase = false;
    if (templ.baseType) {
      constexpr const char* kInvalidClassBase =
          "vm.load: Class base must be Object, a closed class or a "
          "constructed class type";
      const auto& baseRecipe = *templ.baseType;
      std::optional<uint32_t> baseDefinitionIndex;
      if (baseRecipe.kind == RmodTypeReferenceKind::Constructed) {
        baseDefinitionIndex = baseRecipe.definitionTypeIndex;
      } else if (baseRecipe.kind == RmodTypeReferenceKind::Closed) {
        const auto baseIndex = baseRecipe.closedType.typeIndex;
        if (baseIndex >= image.rmodTypes.size()) {
          setError(outError, "vm.load: Class base type is out of range");
          return std::nullopt;
        }
        const auto& baseIdentity = image.rmodTypes[baseIndex];
        if (baseIdentity.kind == RmodTypeKind::Constructed) {
          baseDefinitionIndex = baseIdentity.definitionTypeIndex;
        } else if (!(baseIdentity.kind == RmodTypeKind::Nominal &&
                     baseIdentity.genericArity == 0) &&
                   !(baseIdentity.kind == RmodTypeKind::BuiltIn &&
                     baseIdentity.builtInKind == RmodBuiltInType::Object)) {
          setError(outError, kInvalidClassBase);
          return std::nullopt;
        }
      } else {
        // A type parameter, an array or a function type is never a base.
        setError(outError, kInvalidClassBase);
        return std::nullopt;
      }
      if (baseDefinitionIndex) {
        constructedBase = true;
        if (*baseDefinitionIndex >= image.rmodTypes.size() ||
            image.rmodTypes[*baseDefinitionIndex].kind !=
                RmodTypeKind::Nominal ||
            image.rmodTypes[*baseDefinitionIndex].genericArity == 0) {
          setError(outError, kInvalidClassBase);
          return std::nullopt;
        }
        const auto baseTemplate =
            rmodTypeTemplate(moduleIndex, *baseDefinitionIndex);
        if (!baseTemplate) {
          if (outError && !outError->empty())
            return std::nullopt;
          setError(
              outError, "vm.load: Class base type template was not found");
          return std::nullopt;
        }
        // Not an interface, a capture cell or a closure environment.
        const auto& baseTemplateDefinition =
            images[baseTemplate->first]
                .rmodTypeTemplates[baseTemplate->second];
        if (baseTemplateDefinition.kind != RmodTypeTemplateKind::Class ||
            baseTemplateDefinition.isCell ||
            baseTemplateDefinition.closureBody) {
          setError(outError, kInvalidClassBase);
          return std::nullopt;
        }
        if (templ.isCell || templ.closureBody) {
          setError(
              outError,
              "vm.load: a capture cell or closure environment cannot "
              "derive from a constructed class");
          return std::nullopt;
        }
        if (const auto baseKey = rmodReferenceKey(
                rmodReferenceKey,
                moduleIndex,
                baseRecipe,
                templ.genericParameters,
                typeArgs,
                0)) {
          rmodClassBaseWaits[key] = *baseKey;
        }
      }
      const auto baseType = resolveRmodRuntimeType(
          moduleIndex,
          *templ.baseType,
          templ.genericParameters,
          typeArgs,
          transaction,
          callableTransaction,
          depth + 1,
          "class base type recipe");
      if (!baseType)
        return std::nullopt;
      if (constructedBase) {
        // D2.1: the base comes first, and complete. A base still being
        // stamped either waits, through its own bases, for this class (a
        // base cycle), or is stamping a field or signature that names this
        // class; then this class is stamped as soon as the base completes.
        const auto baseRuntimeKey = rmodKeyByRuntimeId.find(*baseType);
        const auto baseEntry = baseRuntimeKey == rmodKeyByRuntimeId.end()
            ? rmodTypeInstantiationCache.end()
            : rmodTypeInstantiationCache.find(baseRuntimeKey->second);
        if (baseEntry != rmodTypeInstantiationCache.end() &&
            baseEntry->second.status == InstantiationStatus::Stamping) {
          std::set<std::string> visited;
          bool cycle = false;
          for (auto current = baseRuntimeKey->second;
               visited.insert(current).second;) {
            if (current == key) {
              cycle = true;
              break;
            }
            const auto wait = rmodClassBaseWaits.find(current);
            if (wait == rmodClassBaseWaits.end())
              break;
            current = wait->second;
          }
          if (cycle) {
            setError(outError, "vm.load: Class base cycle");
            return std::nullopt;
          }
          rmodClassBaseWaits[key] = baseRuntimeKey->second;
          rmodDeferredClassStamps[baseRuntimeKey->second].push_back(
              RmodDeferredClassStamp{
                  moduleIndex, templateIndex, typeArgs, key, displayName,
                  depth});
          return runtimeTypeId;
        }
        rmodClassBaseWaits.erase(key);
      }
      if (*baseType == *runtimeTypeId) {
        setError(outError, "vm.load: Class base type is invalid");
        return std::nullopt;
      }
      const auto baseKind = runtimeTypeKind(out, *baseType);
      if (baseKind != RuntimeTypeKind::Object &&
          baseKind != RuntimeTypeKind::Class) {
        setError(outError, "vm.load: Class base type is invalid");
        return std::nullopt;
      }
      projectedClass.baseTypeId = *baseType;
      if (baseKind == RuntimeTypeKind::Class) {
        if (*baseType >= out.classLayouts.size() ||
            !out.classLayouts[*baseType].isValid ||
            out.classLayouts[*baseType].headerSlots !=
                projectedLayout.headerSlots) {
          setError(outError, "vm.load: Class base layout is unavailable");
          return std::nullopt;
        }
        projectedLayout.fieldIsRef = out.classLayouts[*baseType].fieldIsRef;
        projectedLayout.fieldIsCapability =
            out.classLayouts[*baseType].fieldIsCapability;
        projectedLayout.fieldIsCapability.resize(projectedLayout.fieldIsRef.size(), 0);
        if (*baseType < out.runtimeClasses.size() &&
            out.runtimeClasses[*baseType].isValid) {
          projectedClass.referenceOffsets =
              out.runtimeClasses[*baseType].referenceOffsets;
          // D2.3: the runtime field table begins with the base's fields, at
          // their exact instantiated types and offsets, so that every path
          // that finds a field's exact type by offset finds inherited ones
          // (ST_FIELD_WIDE, the write barrier, promotion, relocation and
          // isolate transfer; VM-LAYOUT-004(3)).
          projectedClass.fields = out.runtimeClasses[*baseType].fields;
        } else {
          for (std::size_t slot = 0;
               slot < projectedLayout.fieldIsRef.size();
               ++slot) {
            if (projectedLayout.fieldIsRef[slot]) {
              projectedClass.referenceOffsets.push_back(
                  templ.layout.headerSize +
                  static_cast<uint32_t>(slot) * kSlotSize);
            }
          }
        }
      }
    }

    std::set<uint32_t> interfaceTypes;
    for (const auto& interfaceRecipe : templ.interfaces) {
      const auto interfaceType = resolveRmodRuntimeType(
          moduleIndex,
          interfaceRecipe,
          templ.genericParameters,
          typeArgs,
          transaction,
          callableTransaction,
          depth + 1,
          "class interface recipe");
      if (!interfaceType ||
          runtimeTypeKind(out, *interfaceType) != RuntimeTypeKind::Interface ||
          !interfaceTypes.insert(*interfaceType).second) {
        if (interfaceType)
          setError(outError, "vm.load: Class interface recipe is invalid");
        return std::nullopt;
      }
      projectedClass.interfaceTypeIds.push_back(*interfaceType);
    }
    // D2.7: a class over a constructed base lists every interface its base
    // lists, since an interface lookup reads only the exact class's table
    // (VM-LAYOUT-008(2)).
    if (constructedBase &&
        projectedClass.baseTypeId < out.classVtables.size()) {
      for (const auto& inherited :
           out.classVtables[projectedClass.baseTypeId].itableOffsets) {
        if (!interfaceTypes.contains(inherited.ifaceTypeId)) {
          setError(
              outError,
              "vm.load: Class does not repeat its base's interface");
          return std::nullopt;
        }
      }
    }

    std::vector<const RmodTypeTemplateField*> fields(
        templ.layout.fields.size(), nullptr);
    for (const auto& field : templ.layout.fields) {
      if (field.ordinal >= fields.size() || fields[field.ordinal] != nullptr ||
          field.nameSid >= image.stringPool.size()) {
        setError(outError, "vm.load: Class field ordinal is invalid");
        return std::nullopt;
      }
      fields[field.ordinal] = &field;
    }
    for (const auto* field : fields) {
      if (!field) {
        setError(outError, "vm.load: Class field ordinals are not dense");
        return std::nullopt;
      }
      const auto fieldType = resolveRmodRuntimeType(
          moduleIndex,
          field->type,
          templ.genericParameters,
          typeArgs,
          transaction,
          callableTransaction,
          depth + 1,
          "class field type recipe");
      if (!fieldType)
        return std::nullopt;

      bool isReference = false;
      if (field->type.kind == RmodTypeReferenceKind::GenericParameter) {
        if (field->storage != RmodCompilerValueKind::Handle) {
          setError(
              outError,
              "vm.load: generic Class field must use Handle storage");
          return std::nullopt;
        }
        isReference = true;
      } else {
        const auto intrinsicRole =
            rmodIntrinsicRoleForReference(moduleIndex, field->type);
        const auto builtIn =
            rmodBuiltInForReference(moduleIndex, field->type);
        const auto fieldKind = runtimeTypeKind(out, *fieldType);
        if (intrinsicRole == RmodIntrinsicTypeRole::Token ||
            intrinsicRole ==
                RmodIntrinsicTypeRole::RuntimeTypeWitness ||
            intrinsicRole == RmodIntrinsicTypeRole::Capability) {
          if (intrinsicRole == RmodIntrinsicTypeRole::Token) {
            setError(outError, "vm.load: token declarations have no value storage");
            return std::nullopt;
          }
          const auto expectedStorage = intrinsicRole == RmodIntrinsicTypeRole::Capability
              ? RmodCompilerValueKind::Capability : RmodCompilerValueKind::TypeWitness;
          if (field->storage != expectedStorage) {
            setError(
                outError,
                "vm.load: value Class field has invalid storage");
            return std::nullopt;
          }
        } else if (isReferenceRuntimeKind(fieldKind)) {
          const auto expectedStorage =
              builtIn == RmodBuiltInType::Handle
                  ? RmodCompilerValueKind::Handle
                  : RmodCompilerValueKind::Reference;
          if (field->storage != expectedStorage) {
            setError(
                outError,
                "vm.load: reference Class field has invalid storage");
            return std::nullopt;
          }
          isReference = true;
        } else {
          RmodCompilerValueKind expectedStorage =
              RmodCompilerValueKind::I32;
          if (builtIn == RmodBuiltInType::Boolean)
            expectedStorage = RmodCompilerValueKind::Bool;
          else if (builtIn == RmodBuiltInType::UInt8)
            expectedStorage = RmodCompilerValueKind::U8;
          else if (builtIn == RmodBuiltInType::Float32)
            expectedStorage = RmodCompilerValueKind::F32;
          else if (builtIn == RmodBuiltInType::Int64)
            expectedStorage = RmodCompilerValueKind::I64;
          else if (builtIn == RmodBuiltInType::Float64)
            expectedStorage = RmodCompilerValueKind::F64;
          else if (builtIn == RmodBuiltInType::RuntimeTypeId)
            expectedStorage = RmodCompilerValueKind::TypeWitness;
          else if (builtIn == RmodBuiltInType::Settlement)  // VM-FIBER-006(4)
            expectedStorage = RmodCompilerValueKind::Capability;
          if (field->storage != expectedStorage) {
            setError(
                outError,
                "vm.load: value Class field has invalid storage");
            return std::nullopt;
          }
        }
      }

      const auto payloadSlot = projectedLayout.fieldIsRef.size();
      if (payloadSlot >= std::numeric_limits<uint16_t>::max()) {
        setError(outError, "vm.load: Class layout exceeds VM slot limits");
        return std::nullopt;
      }
      const auto offset64 = static_cast<uint64_t>(templ.layout.headerSize) +
          static_cast<uint64_t>(payloadSlot) * kSlotSize;
      if (offset64 > std::numeric_limits<uint32_t>::max()) {
        setError(outError, "vm.load: Class layout size overflows");
        return std::nullopt;
      }
      RuntimeClassTemplateField runtimeField;
      runtimeField.ordinal = field->ordinal;
      runtimeField.typeId = *fieldType;
      runtimeField.storage = field->storage;
      runtimeField.offset = static_cast<uint32_t>(offset64);
      runtimeField.isMutable = field->isMutable;
      runtimeField.isReference = isReference;
      runtimeField.slot = static_cast<uint32_t>(payloadSlot);
      if (field->nameSid < image.stringPool.size())
        runtimeField.name = image.stringPool[field->nameSid];
      projectedClass.fields.push_back(runtimeField);
      projectedLayout.fieldIsRef.push_back(isReference ? 1 : 0);
      projectedLayout.fieldIsCapability.push_back(
          field->storage == RmodCompilerValueKind::Capability ? 1 : 0);
      if (isReference)
        projectedClass.referenceOffsets.push_back(runtimeField.offset);
      // A 64-bit field and a type-parameter field, which
      // holds a whole cell in every instantiation, span a
      // second, scalar slot.
      if (field->storage == RmodCompilerValueKind::I64 ||
          field->storage == RmodCompilerValueKind::F64 ||
          field->type.kind == RmodTypeReferenceKind::GenericParameter) {
        projectedLayout.fieldIsRef.push_back(0);
        projectedLayout.fieldIsCapability.push_back(0);
      }
    }

    const auto unalignedSize = static_cast<uint64_t>(templ.layout.headerSize) +
        static_cast<uint64_t>(projectedLayout.fieldIsRef.size()) * kSlotSize;
    const auto alignment = static_cast<uint64_t>(projectedClass.alignment);
    const auto size64 = (unalignedSize + alignment - 1u) & ~(alignment - 1u);
    if (size64 > std::numeric_limits<uint32_t>::max() ||
        size64 < templ.layout.headerSize ||
        (size64 - templ.layout.headerSize) / kSlotSize >
            std::numeric_limits<uint16_t>::max()) {
      setError(outError, "vm.load: Class layout size overflows");
      return std::nullopt;
    }
    while (templ.layout.headerSize +
               projectedLayout.fieldIsRef.size() * kSlotSize < size64) {
      projectedLayout.fieldIsRef.push_back(0);
      projectedLayout.fieldIsCapability.push_back(0);
    }
    projectedLayout.fieldCount = static_cast<uint16_t>(
        projectedLayout.fieldIsRef.size());
    projectedClass.size = static_cast<uint32_t>(size64);
    if (!std::is_sorted(
            projectedClass.referenceOffsets.begin(),
            projectedClass.referenceOffsets.end()) ||
        std::adjacent_find(
            projectedClass.referenceOffsets.begin(),
            projectedClass.referenceOffsets.end()) !=
            projectedClass.referenceOffsets.end()) {
      setError(outError, "vm.load: Class GC map is invalid");
      return std::nullopt;
    }

    auto instantiateClassRequest = [&] (
        uint32_t requestIndex) -> std::optional<FuncRef> {
      if (requestIndex >= image.rmodInstantiations.size()) {
        setError(outError, "vm.load: Class callable request is out of range");
        return std::nullopt;
      }
      const auto& request = image.rmodInstantiations[requestIndex];
      if (request.targetKind != RmodInstantiationTargetKind::Callable) {
        setError(outError, "vm.load: Class binding targets a type template");
        return std::nullopt;
      }
      const auto targetKey = rmodSymbolKey(moduleIndex, request.callableTarget);
      const auto target = targetKey
          ? rmodTemplatesByIdentity.find(*targetKey)
          : rmodTemplatesByIdentity.end();
      if (target == rmodTemplatesByIdentity.end() ||
          target->second.first != moduleIndex) {
        setError(outError, "vm.load: Class callable target is not local");
        return std::nullopt;
      }
      ResolvedTypeArguments requestTypeArgs;
      requestTypeArgs.reserve(request.typeArguments.size());
      for (const auto& argument : request.typeArguments) {
        const auto runtimeType = resolveRmodRuntimeType(
            moduleIndex,
            argument,
            templ.genericParameters,
            typeArgs,
            transaction,
            callableTransaction,
            depth + 1,
            "class callable type argument");
        if (!runtimeType)
          return std::nullopt;
        requestTypeArgs.push_back({*runtimeType, resolvedNullability(argument, templ.genericParameters, typeArgs)});
      }
      const auto functionIndex = instantiateRmodTemplate(
          moduleIndex,
          target->second.second,
          requestTypeArgs,
          transaction,
          callableTransaction,
          depth + 1);
      if (!functionIndex)
        return std::nullopt;
      return FuncRef{static_cast<uint16_t>(moduleIndex), *functionIndex};
    };

    auto resolveClosedClassCallable = [&] (
        const RmodSymbolIdentity& identity) -> std::optional<FuncRef> {
      const auto targetKey = rmodSymbolKey(moduleIndex, identity);
      if (!targetKey) {
        setError(outError, "vm.load: Class closed callable identity is invalid");
        return std::nullopt;
      }
      const auto local = rmodFunctionsByIdentity.find(*targetKey);
      if (local != rmodFunctionsByIdentity.end() &&
          local->second.first == moduleIndex) {
        if (local->second.second > std::numeric_limits<uint16_t>::max() ||
            moduleIndex > std::numeric_limits<uint16_t>::max()) {
          setError(outError, "vm.load: Class local callable is out of range");
          return std::nullopt;
        }
        return FuncRef{static_cast<uint16_t>(moduleIndex),
                       static_cast<uint16_t>(local->second.second)};
      }

      std::optional<FuncRef> importedTarget;
      for (std::size_t importIndex = 0;
           importIndex < image.rmodImports.size();
           ++importIndex) {
        const auto& imported = image.rmodImports[importIndex];
        if (imported.kind != RmodImportKind::Callable ||
            !imported.genericParameters.empty()) {
          continue;
        }
        const auto importKey = rmodSymbolKey(moduleIndex, imported.target);
        if (!importKey || *importKey != *targetKey)
          continue;
        if (importIndex >= out.modules[moduleIndex].resolvedFuncImports.size() ||
            importedTarget) {
          setError(
              outError,
              "vm.load: Class closed callable import is ambiguous");
          return std::nullopt;
        }
        importedTarget = out.modules[moduleIndex].resolvedFuncImports[importIndex];
      }
      if (!importedTarget) {
        setError(
            outError,
            "vm.load: Class closed callable is not local or imported");
      }
      return importedTarget;
    };

    auto classBindingOwnerIsInBaseHierarchy = [&] (
        const RmodSymbolIdentity& identity) {
      if (identity.ownerKind != RmodFunctionOwnerKind::Type ||
          identity.ownerTypeIndex >=
              out.modules[moduleIndex].rmodTypeRuntimeIds.size()) {
        return false;
      }
      const auto ownerTypeId = out.modules[moduleIndex]
          .rmodTypeRuntimeIds[identity.ownerTypeIndex];
      std::set<uint32_t> visited;
      for (auto current = projectedClass.baseTypeId;
           current != 0 && current < out.classVtables.size() &&
           visited.insert(current).second;
           current = out.classVtables[current].baseTypeId) {
        if (current == ownerTypeId)
          return true;
      }
      return false;
    };

    auto resolveClassBinding = [&] (
        const RmodCallableBindingRecipe& recipe) -> std::optional<FuncRef> {
      const RmodSymbolIdentity* identity = nullptr;
      if (recipe.kind == RmodCallableBindingKind::Template) {
        if (recipe.instantiationIndex >= image.rmodInstantiations.size()) {
          setError(
              outError,
              "vm.load: Class callable request is out of range");
          return std::nullopt;
        }
        const auto& request =
            image.rmodInstantiations[recipe.instantiationIndex];
        if (request.targetKind !=
            RmodInstantiationTargetKind::Callable) {
          setError(
              outError,
              "vm.load: Class binding targets a type template");
          return std::nullopt;
        }
        identity = &request.callableTarget;
      } else if (recipe.kind == RmodCallableBindingKind::Closed) {
        identity = &recipe.function;
      } else {
        setError(outError, "vm.load: Class binding kind is invalid");
        return std::nullopt;
      }
      const bool ownsCurrentClass =
          identity->ownerKind == RmodFunctionOwnerKind::Type &&
          identity->ownerTypeIndex == templ.identityTypeIndex;
      const bool ownsBaseHierarchy =
          recipe.kind == RmodCallableBindingKind::Closed &&
          classBindingOwnerIsInBaseHierarchy(*identity);
      if ((!ownsCurrentClass && !ownsBaseHierarchy) ||
          identity->declarationKind !=
              RmodSymbolDeclarationKind::InstanceMethod) {
        setError(
            outError,
            "vm.load: Class dispatch callable owner is outside its "
            "class hierarchy");
        return std::nullopt;
      }
      if (recipe.kind == RmodCallableBindingKind::Template)
        return instantiateClassRequest(recipe.instantiationIndex);
      return resolveClosedClassCallable(recipe.function);
    };

    auto validateDeferredMethodType = [&] (
        auto&& self,
        const RmodTypeReference& reference,
        std::size_t functionParameterCount,
        std::string_view context,
        bool& containsFunctionParameter) -> bool {
      const auto nullability = referenceNullability(reference);
      if (nullability > RmodNullability::Nullable) {
        return setError(
            outError,
            "vm.load: " + std::string(context) +
                " has invalid nullability");
      }

      if (reference.kind == RmodTypeReferenceKind::GenericParameter) {
        if (reference.genericOwner ==
            RmodGenericParameterOwnerKind::Function) {
          if (reference.genericOrdinal >= functionParameterCount) {
            return setError(
                outError,
                "vm.load: " + std::string(context) +
                    " refers to an undeclared function generic parameter");
          }
          containsFunctionParameter = true;
          return true;
        }
        if (reference.genericOwner !=
                RmodGenericParameterOwnerKind::Type ||
            reference.genericOrdinal >= templ.genericParameters.size() ||
            templ.genericParameters[reference.genericOrdinal].ownerKind !=
                RmodGenericParameterOwnerKind::Type ||
            templ.genericParameters[reference.genericOrdinal].ordinal !=
                reference.genericOrdinal) {
          return setError(
              outError,
              "vm.load: " + std::string(context) +
                  " refers to an undeclared type generic parameter");
        }
        containsFunctionParameter = false;
        return resolveRmodRuntimeType(
                   moduleIndex,
                   reference,
                   templ.genericParameters,
                   typeArgs,
                   transaction,
                   callableTransaction,
                   depth + 1,
                   context)
            .has_value();
      }

      if (reference.kind == RmodTypeReferenceKind::Closed) {
        containsFunctionParameter = false;
        return resolveRmodRuntimeType(
                   moduleIndex,
                   reference,
                   templ.genericParameters,
                   typeArgs,
                   transaction,
                   callableTransaction,
                   depth + 1,
                   context)
            .has_value();
      }

      if (reference.kind == RmodTypeReferenceKind::Constructed) {
        if (reference.definitionTypeIndex >= image.rmodTypes.size() ||
            image.rmodTypes[reference.definitionTypeIndex].kind !=
                RmodTypeKind::Nominal ||
            image.rmodTypes[reference.definitionTypeIndex].genericArity !=
                reference.components.size()) {
          return setError(
              outError,
              "vm.load: " + std::string(context) +
                  " has an invalid constructed type recipe");
        }
      } else if (reference.kind == RmodTypeReferenceKind::Array) {
        if (reference.components.size() != 1) {
          return setError(
              outError,
              "vm.load: " + std::string(context) +
                  " has an invalid array type recipe");
        }
      } else if (reference.kind == RmodTypeReferenceKind::Function) {
        if (reference.components.empty() ||
            reference.parameterPassings.size() + 1 !=
                reference.components.size() ||
            reference.parameterMutabilities.size() !=
                reference.parameterPassings.size()) {
          return setError(
              outError,
              "vm.load: " + std::string(context) +
                  " has an invalid function type recipe");
        }
      } else {
        return setError(
            outError,
            "vm.load: " + std::string(context) +
                " has an invalid type-reference kind");
      }

      bool anyFunctionParameter = false;
      for (const auto& component : reference.components) {
        bool componentContainsFunctionParameter = false;
        if (!self(
                self,
                component,
                functionParameterCount,
                context,
                componentContainsFunctionParameter)) {
          return false;
        }
        anyFunctionParameter =
            anyFunctionParameter || componentContainsFunctionParameter;
      }
      containsFunctionParameter = anyFunctionParameter;
      if (anyFunctionParameter)
        return true;
      return resolveRmodRuntimeType(
                 moduleIndex,
                 reference,
                 templ.genericParameters,
                 typeArgs,
                 transaction,
                 callableTransaction,
                 depth + 1,
                 context)
          .has_value();
    };

    auto classBindingMatchesInterfaceMember = [&] (
        const RmodCallableBindingRecipe& recipe,
        const RuntimeInterfaceMember& expected) -> bool {
      if (recipe.kind == RmodCallableBindingKind::Closed) {
        const auto target = resolveClosedClassCallable(recipe.function);
        if (!target || target->moduleIndex >= images.size() ||
            target->funcIndex >=
                images[target->moduleIndex].rmodFunctions.size()) {
          return false;
        }
        const auto& signature = images[target->moduleIndex]
            .rmodFunctions[target->funcIndex].signature;
        const auto& targetTypes = out.modules[target->moduleIndex]
            .rmodTypeRuntimeIds;
        if (signature.parameters.size() != expected.parameterTypeIds.size() ||
            signature.parameters.size() !=
                expected.parameterNullabilities.size() ||
            signature.parameters.size() !=
                expected.parameterPassings.size() ||
            signature.parameters.size() !=
                expected.parameterMutabilities.size()) {
          return false;
        }
        for (std::size_t index = 0;
             index < signature.parameters.size();
             ++index) {
          const auto& parameter = signature.parameters[index];
          if (parameter.type.typeIndex >= targetTypes.size() ||
              targetTypes[parameter.type.typeIndex] !=
                  expected.parameterTypeIds[index] ||
              parameter.type.nullability !=
                  expected.parameterNullabilities[index] ||
              parameter.passing != expected.parameterPassings[index] ||
              parameter.mutability != expected.parameterMutabilities[index]) {
            return false;
          }
        }
        return signature.returnType.typeIndex < targetTypes.size() &&
            targetTypes[signature.returnType.typeIndex] ==
                expected.returnTypeId &&
            signature.returnType.nullability ==
                expected.returnNullability;
      }

      if (recipe.kind != RmodCallableBindingKind::Template ||
          recipe.instantiationIndex >= image.rmodInstantiations.size()) {
        return false;
      }
      const auto& request =
          image.rmodInstantiations[recipe.instantiationIndex];
      if (request.targetKind != RmodInstantiationTargetKind::Callable)
        return false;
      const auto targetKey = rmodSymbolKey(
          moduleIndex, request.callableTarget);
      const auto target = targetKey
          ? rmodTemplatesByIdentity.find(*targetKey)
          : rmodTemplatesByIdentity.end();
      if (target == rmodTemplatesByIdentity.end() ||
          target->second.first != moduleIndex) {
        return false;
      }
      const auto& body = image.rmodTemplates[target->second.second];
      if (body.signature.parameters.size() != expected.parameterTypeIds.size() ||
          body.signature.parameters.size() !=
              expected.parameterNullabilities.size() ||
          body.signature.parameters.size() !=
              expected.parameterPassings.size() ||
          body.signature.parameters.size() !=
              expected.parameterMutabilities.size()) {
        return false;
      }
      ResolvedTypeArguments requestTypeArgs;
      requestTypeArgs.reserve(request.typeArguments.size());
      for (const auto& argument : request.typeArguments) {
        const auto runtimeType = resolveRmodRuntimeType(
            moduleIndex,
            argument,
            templ.genericParameters,
            typeArgs,
            transaction,
            callableTransaction,
            depth + 1,
            "class dispatch type argument");
        if (!runtimeType)
          return false;
        requestTypeArgs.push_back({*runtimeType, resolvedNullability(argument, templ.genericParameters, typeArgs)});
      }
      if (requestTypeArgs.size() != body.genericParameters.size())
        return false;
      for (std::size_t index = 0;
           index < body.signature.parameters.size();
           ++index) {
        const auto& parameter = body.signature.parameters[index];
        const auto parameterType = resolveRmodRuntimeType(
            moduleIndex,
            parameter.type,
            body.genericParameters,
            requestTypeArgs,
            transaction,
            callableTransaction,
            depth + 1,
            "class dispatch parameter");
        if (!parameterType || *parameterType != expected.parameterTypeIds[index] ||
            resolvedNullability(parameter.type, body.genericParameters, requestTypeArgs) !=
                expected.parameterNullabilities[index] ||
            parameter.passing != expected.parameterPassings[index] ||
            parameter.mutability != expected.parameterMutabilities[index]) {
          return false;
        }
      }
      const auto returnType = resolveRmodRuntimeType(
          moduleIndex,
          body.signature.returnType,
          body.genericParameters,
          requestTypeArgs,
          transaction,
          callableTransaction,
          depth + 1,
          "class dispatch return");
      return returnType && *returnType == expected.returnTypeId &&
          resolvedNullability(body.signature.returnType, body.genericParameters, requestTypeArgs) ==
              expected.returnNullability;
    };

    projectedClass.methods.reserve(templ.methods.size());
    for (const auto& method : templ.methods) {
      if (method.identity.ownerKind != RmodFunctionOwnerKind::Type ||
          method.identity.ownerTypeIndex != templ.identityTypeIndex ||
          (method.identity.declarationKind !=
               RmodSymbolDeclarationKind::InstanceMethod &&
           method.identity.declarationKind !=
               RmodSymbolDeclarationKind::Constructor)) {
        setError(outError, "vm.load: Class method owner is invalid");
        return std::nullopt;
      }
      const auto typeParameterCount = templ.genericParameters.size();
      const auto functionParameterCount =
          static_cast<std::size_t>(method.identity.declaredGenericArity);
      if (method.genericParameters.size() !=
          typeParameterCount + functionParameterCount) {
        setError(outError, "vm.load: Class method scope is unsupported");
        return std::nullopt;
      }
      for (std::size_t index = 0;
           index < typeParameterCount;
           ++index) {
        if (method.genericParameters[index].ownerKind !=
                templ.genericParameters[index].ownerKind ||
            method.genericParameters[index].ordinal !=
                templ.genericParameters[index].ordinal) {
          setError(outError, "vm.load: Class method scope is unsupported");
          return std::nullopt;
        }
      }
      for (std::size_t index = 0;
           index < functionParameterCount;
           ++index) {
        const auto& parameter =
            method.genericParameters[typeParameterCount + index];
        if (parameter.ownerKind !=
                RmodGenericParameterOwnerKind::Function ||
            parameter.ordinal != index) {
          setError(outError, "vm.load: Class method scope is unsupported");
          return std::nullopt;
        }
      }
      const auto targetKey = rmodSymbolKey(moduleIndex, method.bodyDefinition);
      const auto target = targetKey
          ? rmodTemplatesByIdentity.find(*targetKey)
          : rmodTemplatesByIdentity.end();
      if (target == rmodTemplatesByIdentity.end() ||
          target->second.first != moduleIndex) {
        setError(outError, "vm.load: Class method body is not local");
        return std::nullopt;
      }
      const auto& methodBody =
          image.rmodTemplates[target->second.second];
      if (!rmodIdentityEqual(method.identity, methodBody.identity) ||
          !rmodGenericParametersEqual(
              method.genericParameters, methodBody.genericParameters) ||
          !rmodContractSignatureEqual(
              method.signature, methodBody.signature)) {
        setError(
            outError,
            "vm.load: Class method metadata does not match its body");
        return std::nullopt;
      }
      if (functionParameterCount != 0)
      {
        for (const auto& parameter : method.signature.parameters) {
          bool deferred = false;
          if (!validateDeferredMethodType(
                  validateDeferredMethodType,
                  parameter.type,
                  functionParameterCount,
                  "class method parameter recipe",
                  deferred)) {
            return std::nullopt;
          }
        }
        bool deferredReturn = false;
        if (!validateDeferredMethodType(
                validateDeferredMethodType,
                method.signature.returnType,
                functionParameterCount,
                "class method return recipe",
                deferredReturn)) {
          return std::nullopt;
        }
        continue;
      }
      for (const auto& parameter : method.signature.parameters) {
        if (!resolveRmodRuntimeType(
                moduleIndex,
                parameter.type,
                templ.genericParameters,
                typeArgs,
                transaction,
                callableTransaction,
                depth + 1,
                "class method parameter recipe")) {
          return std::nullopt;
        }
      }
      if (!resolveRmodRuntimeType(
              moduleIndex,
              method.signature.returnType,
              templ.genericParameters,
              typeArgs,
              transaction,
              callableTransaction,
              depth + 1,
              "class method return recipe")) {
        return std::nullopt;
      }
      const auto functionIndex = instantiateRmodTemplate(
          moduleIndex,
          target->second.second,
          typeArgs,
          transaction,
          callableTransaction,
          depth + 1);
      if (!functionIndex)
        return std::nullopt;
      projectedClass.methods.push_back(FuncRef{
          static_cast<uint16_t>(moduleIndex), *functionIndex});
    }

    ClassVtables projectedDispatch;
    projectedDispatch.baseTypeId = projectedClass.baseTypeId;
    // The type-template recipe is the complete closed dispatch projection,
    // including inherited and overridden slots; it is not a delta from base.
    std::vector<uint8_t> vtableSlots;
    for (const auto& vtable : templ.vtable) {
      if (vtable.slot > std::numeric_limits<uint16_t>::max()) {
        setError(outError, "vm.load: Class vtable slot is too large");
        return std::nullopt;
      }
      if (vtable.slot >= projectedDispatch.vtable.size()) {
        projectedDispatch.vtable.resize(vtable.slot + 1);
        projectedDispatch.vtableSignatures.resize(vtable.slot + 1);
        vtableSlots.resize(vtable.slot + 1, 0);
      }
      if (vtableSlots[vtable.slot]) {
        setError(outError,
                 "vm.load: Class vtable slot is duplicated");
        return std::nullopt;
      }
      std::optional<FuncRef> implementation;
      if (vtable.implementation.kind == RmodCallableBindingKind::Inherited) {
        // D2.5: slot k binds the base's vtable[k].
        if (projectedDispatch.baseTypeId == 0 ||
            projectedDispatch.baseTypeId >= out.classVtables.size() ||
            vtable.slot >=
                out.classVtables[projectedDispatch.baseTypeId].vtable.size()) {
          setError(
              outError,
              "vm.load: Class Inherited vtable recipe has no base slot");
          return std::nullopt;
        }
        implementation =
            out.classVtables[projectedDispatch.baseTypeId].vtable[vtable.slot];
      } else {
        implementation = resolveClassBinding(vtable.implementation);
      }
      if (!implementation)
        return std::nullopt;
      if (vtable.implementation.kind == RmodCallableBindingKind::Closed &&
          classBindingOwnerIsInBaseHierarchy(vtable.implementation.function) &&
          (projectedDispatch.baseTypeId >= out.classVtables.size() ||
           vtable.slot >=
               out.classVtables[projectedDispatch.baseTypeId].vtable.size() ||
           out.classVtables[projectedDispatch.baseTypeId].vtable[vtable.slot] !=
               *implementation)) {
        setError(
            outError,
            "vm.load: Class inherited vtable recipe does not match "
            "its base slot");
        return std::nullopt;
      }
      // D2.6: the slot's signature, resolved under this instantiation's
      // arguments as a closed class records it, which its implementation
      // must have exactly.
      RuntimeDispatchSignature slotSignature;
      slotSignature.slot = vtable.slot;
      slotSignature.parameterTypeIds.reserve(vtable.signature.parameters.size());
      for (const auto& parameter : vtable.signature.parameters) {
        const auto parameterType = resolveRmodRuntimeType(
            moduleIndex,
            parameter.type,
            templ.genericParameters,
            typeArgs,
            transaction,
            callableTransaction,
            depth + 1,
            "class vtable parameter recipe");
        if (!parameterType)
          return std::nullopt;
        slotSignature.parameterTypeIds.push_back(*parameterType);
        slotSignature.parameterNullabilities.push_back(resolvedNullability(
            parameter.type, templ.genericParameters, typeArgs));
        slotSignature.parameterPassings.push_back(parameter.passing);
        slotSignature.parameterMutabilities.push_back(parameter.mutability);
      }
      const auto slotReturnType = resolveRmodRuntimeType(
          moduleIndex,
          vtable.signature.returnType,
          templ.genericParameters,
          typeArgs,
          transaction,
          callableTransaction,
          depth + 1,
          "class vtable return recipe");
      if (!slotReturnType)
        return std::nullopt;
      slotSignature.returnTypeId = *slotReturnType;
      slotSignature.returnNullability = resolvedNullability(
          vtable.signature.returnType, templ.genericParameters, typeArgs);
      if (vtable.implementation.kind != RmodCallableBindingKind::Inherited) {
        RuntimeInterfaceMember expected;
        expected.slot = slotSignature.slot;
        expected.parameterTypeIds = slotSignature.parameterTypeIds;
        expected.parameterNullabilities = slotSignature.parameterNullabilities;
        expected.parameterPassings = slotSignature.parameterPassings;
        expected.parameterMutabilities = slotSignature.parameterMutabilities;
        expected.returnTypeId = slotSignature.returnTypeId;
        expected.returnNullability = slotSignature.returnNullability;
        if (!classBindingMatchesInterfaceMember(
                vtable.implementation, expected)) {
          if (!outError || outError->empty()) {
            setError(
                outError,
                "vm.load: Class vtable slot does not match its "
                "implementation");
          }
          return std::nullopt;
        }
      }
      projectedDispatch.vtable[vtable.slot] = *implementation;
      projectedDispatch.vtableSignatures[vtable.slot] =
          std::move(slotSignature);
      vtableSlots[vtable.slot] = 1;
    }
    if (std::find(vtableSlots.begin(), vtableSlots.end(), 0) !=
        vtableSlots.end()) {
      setError(outError, "vm.load: Class vtable slots are not dense");
      return std::nullopt;
    }
    // D2.6 and note 14, item 30: every slot the base declares keeps the
    // base's signature exactly, whether the base is stamped or closed, local
    // or imported. The VM never checks argument types at a call
    // (VM-VER-008(4)), so an override at another signature would be type
    // confusion.
    if (projectedDispatch.baseTypeId != 0 &&
        projectedDispatch.baseTypeId < out.classVtables.size()) {
      const auto& baseDispatch =
          out.classVtables[projectedDispatch.baseTypeId];
      if (baseDispatch.vtableSignatures.size() < baseDispatch.vtable.size()) {
        setError(
            outError,
            "vm.load: inherited vtable signature metadata is incomplete");
        return std::nullopt;
      }
      for (std::size_t slot = 0; slot < baseDispatch.vtable.size(); ++slot) {
        if (slot >= projectedDispatch.vtableSignatures.size() ||
            projectedDispatch.vtableSignatures[slot] !=
                baseDispatch.vtableSignatures[slot]) {
          setError(
              outError,
              "vm.load: Class vtable slot does not match its base slot");
          return std::nullopt;
        }
      }
    }

    std::set<uint32_t> dispatchInterfaces;
    for (const auto &interfaceDispatch : templ.interfaceDispatch) {
      const auto interfaceType = resolveRmodRuntimeType(
          moduleIndex, interfaceDispatch.interfaceType, templ.genericParameters,
          typeArgs, transaction, callableTransaction, depth + 1,
          "class dispatch interface recipe");
      const RuntimeInterfaceType *runtimeInterface = nullptr;
      if (interfaceType && *interfaceType < out.runtimeInterfaces.size() &&
          out.runtimeInterfaces[*interfaceType].isValid) {
        runtimeInterface = &out.runtimeInterfaces[*interfaceType];
      }
      const ItableEntry *inheritedInterface = nullptr;
      if (interfaceType &&
          projectedDispatch.baseTypeId < out.classVtables.size()) {
        const auto &baseDispatch =
            out.classVtables[projectedDispatch.baseTypeId];
        const auto inherited =
            std::find_if(baseDispatch.itableOffsets.begin(),
                         baseDispatch.itableOffsets.end(),
                         [&](const ItableEntry &candidate) {
                           return candidate.ifaceTypeId == *interfaceType;
                         });
        if (inherited != baseDispatch.itableOffsets.end())
          inheritedInterface = &*inherited;
      }
      const auto expectedMethodCount =
          runtimeInterface ? runtimeInterface->members.size()
          : inheritedInterface
              ? static_cast<std::size_t>(inheritedInterface->methodCount)
              : std::numeric_limits<std::size_t>::max();
      if (!interfaceType || !interfaceTypes.contains(*interfaceType) ||
          !dispatchInterfaces.insert(*interfaceType).second ||
          interfaceDispatch.methodsBySlot.size() != expectedMethodCount ||
          interfaceDispatch.methodsBySlot.size() >
              std::numeric_limits<uint16_t>::max()) {
        if (interfaceType)
          setError(outError,
                   "vm.load: Class interface dispatch is invalid");
        return std::nullopt;
      }
      ItableEntry offset;
      offset.ifaceTypeId = *interfaceType;
      offset.itableIndex =
          static_cast<uint32_t>(projectedDispatch.itableMethods.size());
      offset.methodCount =
          static_cast<uint16_t>(interfaceDispatch.methodsBySlot.size());
      projectedDispatch.itableOffsets.push_back(offset);
      for (std::size_t slot = 0; slot < interfaceDispatch.methodsBySlot.size();
           ++slot) {
        const auto &recipe = interfaceDispatch.methodsBySlot[slot];
        if (recipe.kind == RmodCallableBindingKind::Inherited) {
          // D2.5: slot k binds the base's itable entry for this interface,
          // slot k, which the base's own stamping or projection verified.
          const ClassVtables* baseDispatch =
              projectedDispatch.baseTypeId < out.classVtables.size()
                  ? &out.classVtables[projectedDispatch.baseTypeId]
                  : nullptr;
          if (!inheritedInterface || !baseDispatch ||
              slot >= inheritedInterface->methodCount ||
              inheritedInterface->itableIndex >
                  baseDispatch->itableMethods.size() ||
              slot >= baseDispatch->itableMethods.size() -
                          inheritedInterface->itableIndex ||
              (runtimeInterface &&
               runtimeInterface->members[slot].slot != slot)) {
            setError(
                outError,
                "vm.load: Class Inherited interface recipe has no base "
                "slot");
            return std::nullopt;
          }
          projectedDispatch.itableMethods.push_back(
              baseDispatch->itableMethods[inheritedInterface->itableIndex +
                                          slot]);
          continue;
        }
        if (runtimeInterface &&
            (runtimeInterface->members[slot].slot != slot ||
             !classBindingMatchesInterfaceMember(
                 recipe, runtimeInterface->members[slot]))) {
          if (!outError || outError->empty()) {
            setError(outError,
                     "vm.load: Class interface dispatch signature "
                     "mismatch");
          }
          return std::nullopt;
        }
        const auto implementation = resolveClassBinding(recipe);
        if (!implementation)
          return std::nullopt;
        const auto inheritsBaseImplementation =
            recipe.kind == RmodCallableBindingKind::Closed &&
            classBindingOwnerIsInBaseHierarchy(recipe.function);
        if (!runtimeInterface && !inheritsBaseImplementation) {
          setError(
              outError,
              "vm.load: Class interface dispatch lacks signature "
              "metadata for a non-inherited recipe");
          return std::nullopt;
        }
        if (inheritsBaseImplementation && inheritedInterface) {
          const auto &baseDispatch =
              out.classVtables[projectedDispatch.baseTypeId];
          if (slot >= inheritedInterface->methodCount ||
              inheritedInterface->itableIndex >
                  baseDispatch.itableMethods.size() ||
              slot >= baseDispatch.itableMethods.size() -
                          inheritedInterface->itableIndex ||
              baseDispatch.itableMethods[inheritedInterface->itableIndex +
                                         slot] != *implementation) {
            setError(outError,
                     "vm.load: Class inherited interface recipe does "
                     "not match its base slot");
            return std::nullopt;
          }
        }
        projectedDispatch.itableMethods.push_back(*implementation);
      }
    }
    if (dispatchInterfaces != interfaceTypes) {
      setError(outError, "vm.load: Class interface dispatch is incomplete");
      return std::nullopt;
    }

    std::optional<FuncRef> projectedClosureFunction;
    uint32_t projectedClosureExposedTypeId = 0;
    if (templ.closureBody) {
      if (templ.closureBody->kind != RmodCallableBindingKind::Template) {
        setError(
            outError,
            "vm.load: generic closure body must be a callable "
            "template");
        return std::nullopt;
      }
      const auto closureRequestIndex = templ.closureBody->instantiationIndex;
      if (closureRequestIndex >= image.rmodInstantiations.size()) {
        setError(
            outError,
            "vm.load: Class callable request is out of range");
        return std::nullopt;
      }
      const auto& closureRequest =
          image.rmodInstantiations[closureRequestIndex];
      if (closureRequest.targetKind !=
          RmodInstantiationTargetKind::Callable) {
        setError(
            outError,
            "vm.load: Class binding targets a type template");
        return std::nullopt;
      }
      bool exactTypeParameterArguments =
          closureRequest.typeArguments.size() == templ.genericParameters.size();
      for (std::size_t index = 0;
           exactTypeParameterArguments &&
               index < closureRequest.typeArguments.size();
           ++index) {
        const auto& argument = closureRequest.typeArguments[index];
        exactTypeParameterArguments =
            argument.kind == RmodTypeReferenceKind::GenericParameter &&
            argument.genericOwner ==
                RmodGenericParameterOwnerKind::Type &&
            argument.genericOrdinal == index;
      }
      if (!exactTypeParameterArguments) {
        setError(
            outError,
            "vm.load: closure body arguments are not the exact "
            "type-owner parameter vector");
        return std::nullopt;
      }

      const auto& closureIdentity = closureRequest.callableTarget;
      const auto ownsClosureIdentity =
          closureIdentity.ownerModuleSid < image.stringPool.size() &&
          image.moduleNameSid < image.stringPool.size() &&
          image.stringPool[closureIdentity.ownerModuleSid] ==
              image.stringPool[image.moduleNameSid];
      if (closureIdentity.ownerKind !=
              RmodFunctionOwnerKind::Namespace ||
          !ownsClosureIdentity ||
          closureIdentity.declarationKind !=
              RmodSymbolDeclarationKind::FreeFunction ||
          closureIdentity.declaredGenericArity !=
              templ.genericParameters.size()) {
        setError(
            outError,
            "vm.load: closure body must target a namespace "
            "free-function template with matching arity");
        return std::nullopt;
      }
      const auto closureTargetKey =
          rmodSymbolKey(moduleIndex, closureIdentity);
      const auto closureTarget = closureTargetKey
          ? rmodTemplatesByIdentity.find(*closureTargetKey)
          : rmodTemplatesByIdentity.end();
      if (closureTarget == rmodTemplatesByIdentity.end() ||
          closureTarget->second.first != moduleIndex) {
        setError(
            outError,
            "vm.load: Class callable target is not local");
        return std::nullopt;
      }
      const auto& closureTemplate =
          image.rmodTemplates[closureTarget->second.second];
      bool exactFunctionParameters =
          closureTemplate.genericParameters.size() ==
          templ.genericParameters.size();
      for (std::size_t index = 0;
           exactFunctionParameters &&
               index < closureTemplate.genericParameters.size();
           ++index) {
        const auto& parameter = closureTemplate.genericParameters[index];
        exactFunctionParameters =
            parameter.ownerKind ==
                RmodGenericParameterOwnerKind::Function &&
            parameter.ordinal == index;
      }
      if (!exactFunctionParameters) {
        setError(
            outError,
            "vm.load: closure callable template parameters are not "
            "the exact function-owner parameter vector");
        return std::nullopt;
      }

      bool exactEnvironmentParameter =
          !closureTemplate.signature.parameters.empty();
      if (exactEnvironmentParameter) {
        const auto& environmentParameter =
            closureTemplate.signature.parameters.front().type;
        exactEnvironmentParameter =
            environmentParameter.kind ==
                RmodTypeReferenceKind::Constructed &&
            environmentParameter.definitionTypeIndex <
                rmodTypeFacts[moduleIndex].size() &&
            rmodTypeFacts[moduleIndex]
                    [environmentParameter.definitionTypeIndex]
                        .key ==
                rmodTypeFacts[moduleIndex][templ.identityTypeIndex].key &&
            environmentParameter.components.size() ==
                templ.genericParameters.size();
        for (std::size_t index = 0;
             exactEnvironmentParameter &&
                 index < environmentParameter.components.size();
             ++index) {
          const auto& argument = environmentParameter.components[index];
          exactEnvironmentParameter =
              argument.kind ==
                  RmodTypeReferenceKind::GenericParameter &&
              argument.genericOwner ==
                  RmodGenericParameterOwnerKind::Function &&
              argument.genericOrdinal == index;
        }
      }
      if (!exactEnvironmentParameter) {
        setError(
            outError,
            "vm.load: closure callable template signature must "
            "begin with the environment constructed over its function-owner "
            "parameter vector");
        return std::nullopt;
      }

      const auto body = instantiateClassRequest(closureRequestIndex);
      if (!body)
        return std::nullopt;

      ResolvedTypeArguments closureTypeArgs;
      closureTypeArgs.reserve(closureRequest.typeArguments.size());
      for (const auto& argument : closureRequest.typeArguments) {
        const auto runtimeType = resolveRmodRuntimeType(
            moduleIndex,
            argument,
            templ.genericParameters,
            typeArgs,
            transaction,
            callableTransaction,
            depth + 1,
            "closure callable type argument");
        if (!runtimeType)
          return std::nullopt;
        closureTypeArgs.push_back({*runtimeType, resolvedNullability(argument, templ.genericParameters, typeArgs)});
      }

      const auto& signature = closureTemplate.signature;
      std::vector<uint32_t> parameterTypeIds;
      parameterTypeIds.reserve(signature.parameters.size());
      for (const auto& parameter : signature.parameters) {
        const auto parameterType = resolveRmodRuntimeType(
            moduleIndex,
            parameter.type,
            closureTemplate.genericParameters,
            closureTypeArgs,
            transaction,
            callableTransaction,
            depth + 1,
            "closure parameter recipe");
        if (!parameterType)
          return std::nullopt;
        parameterTypeIds.push_back(*parameterType);
      }
      const auto closureEnvironmentTypeId = parameterTypeIds.front();
      const auto returnType = resolveRmodRuntimeType(
          moduleIndex,
          signature.returnType,
          closureTemplate.genericParameters,
          closureTypeArgs,
          transaction,
          callableTransaction,
          depth + 1,
          "closure return recipe");
      if (!returnType)
        return std::nullopt;

      const auto returnKey = rmodKeyByRuntimeId.find(*returnType);
      if (returnKey == rmodKeyByRuntimeId.end()) {
        setError(outError, "vm.load: closure signature is invalid");
        return std::nullopt;
      }
      std::string functionKey = "F" + std::to_string(static_cast<uint8_t>(
          resolvedNullability(signature.returnType, closureTemplate.genericParameters, closureTypeArgs)));
      appendKeyAtom(functionKey, scalarCarrierKey(returnKey->second));
      functionKey += std::to_string(signature.parameters.size() - 1u);
      functionKey.push_back(';');
      std::string functionDisplay = "fn(";
      for (std::size_t index = 1;
           index < signature.parameters.size();
           ++index) {
        const auto parameterKey =
            rmodKeyByRuntimeId.find(parameterTypeIds[index]);
        if (parameterKey == rmodKeyByRuntimeId.end()) {
          setError(outError, "vm.load: closure signature is invalid");
          return std::nullopt;
        }
        const auto& parameter = signature.parameters[index];
        functionKey += std::to_string(
            static_cast<uint8_t>(parameter.passing));
        functionKey += std::to_string(
            static_cast<uint8_t>(parameter.mutability));
        functionKey += std::to_string(static_cast<uint8_t>(
            resolvedNullability(parameter.type, closureTemplate.genericParameters, closureTypeArgs)));
        appendKeyAtom(functionKey, scalarCarrierKey(parameterKey->second));
        if (index != 1)
          functionDisplay += ", ";
        if (parameter.passing == RmodPassStyle::Ref)
          functionDisplay += "ref ";
        else if (parameter.passing == RmodPassStyle::RefMut)
          functionDisplay += "ref mut ";
        functionDisplay += rmodTypeDisplay(
            parameterTypeIds[index],
            resolvedNullability(parameter.type, closureTemplate.genericParameters, closureTypeArgs));
      }
      functionDisplay += ") -> ";
      functionDisplay += rmodTypeDisplay(
          *returnType, resolvedNullability(signature.returnType, closureTemplate.genericParameters, closureTypeArgs));

      const auto exposedType = reserveRmodRuntimeType(
          functionKey,
          std::move(functionDisplay),
          RuntimeTypeKind::Function,
          transaction);
      if (!exposedType)
        return std::nullopt;
      if (runtimeTypeKind(out, *exposedType) != RuntimeTypeKind::Function) {
        setError(
            outError,
            "vm.load: closure function type has an incompatible "
            "runtime kind");
        return std::nullopt;
      }
      // spec: VM-VER-017(3) — the exposed type a stamped closure has records
      // its shape: its result, then each parameter after the environment.
      if (out.runtimeTypes[*exposedType].functionShapeTypeIds.empty()) {
        auto& shape = out.runtimeTypes[*exposedType];
        shape.functionShapeTypeIds.push_back(*returnType);
        shape.functionShapeNullable.push_back(
            resolvedNullability(signature.returnType, closureTemplate.genericParameters, closureTypeArgs) ==
                    RmodNullability::Nullable ? 1 : 0);
        for (std::size_t index = 1; index < signature.parameters.size(); ++index) {
          shape.functionParameterPassings.push_back(static_cast<uint8_t>(signature.parameters[index].passing));
          shape.functionShapeTypeIds.push_back(parameterTypeIds[index]);
          shape.functionShapeNullable.push_back(
              resolvedNullability(signature.parameters[index].type, closureTemplate.genericParameters,
                                  closureTypeArgs) == RmodNullability::Nullable ? 1 : 0);
        }
      }
      if (closureEnvironmentTypeId != *runtimeTypeId) {
        setError(
            outError,
            "vm.load: generic closure environment parameter does "
            "not match its environment type");
        return std::nullopt;
      }
      constexpr auto unsetModule = std::numeric_limits<uint16_t>::max();
      const auto& existingFunction = out.closureFuncs[*runtimeTypeId];
      if (existingFunction.moduleIndex != unsetModule &&
          existingFunction != *body) {
        setError(outError, "vm.load: duplicate rmod closure type");
        return std::nullopt;
      }
      const auto existingExposedType =
          out.closureExposedTypeIds[*runtimeTypeId];
      if (existingExposedType != 0 &&
          existingExposedType != *exposedType) {
        setError(
            outError,
            "vm.load: closure has conflicting function types");
        return std::nullopt;
      }
      projectedClosureFunction = *body;
      projectedClosureExposedTypeId = *exposedType;
    }

    out.runtimeClasses[*runtimeTypeId] = std::move(projectedClass);
    out.classLayouts[*runtimeTypeId] = std::move(projectedLayout);
    out.classVtables[*runtimeTypeId] = std::move(projectedDispatch);
    rmodStampedClassOrigins[*runtimeTypeId] =
        RmodStampedClassOrigin{moduleIndex, templateIndex, typeArgs};  // VM-GEN-011
    if (projectedClosureFunction) {
      out.closureFuncs[*runtimeTypeId] = *projectedClosureFunction;
      out.closureExposedTypeIds[*runtimeTypeId] =
          projectedClosureExposedTypeId;
    }
    entry->second.status = InstantiationStatus::VerifiedPending;
    // Classes deferred until this one, their base, was complete (D2.1).
    // They are stamped in the order they were found, so that runtime ids
    // stay deterministic for a given load set.
    if (const auto deferred = rmodDeferredClassStamps.find(key);
        deferred != rmodDeferredClassStamps.end()) {
      auto pending = std::move(deferred->second);
      rmodDeferredClassStamps.erase(deferred);
      for (const auto& stamp : pending) {
        rmodTypeInstantiationCache.erase(stamp.key);
        if (callableTransaction.newKeyCount > 0)
          --callableTransaction.newKeyCount;
        if (!instantiateRmodType(
                stamp.moduleIndex,
                stamp.templateIndex,
                stamp.typeArgs,
                stamp.key,
                stamp.displayName,
                transaction,
                callableTransaction,
                stamp.depth)) {
          return std::nullopt;
        }
      }
    }
    return runtimeTypeId;
  };

  auto instantiateRmodTypeRoot = [&] (
      std::size_t moduleIndex,
      uint32_t requestIndex) -> std::optional<uint32_t> {
    if (moduleIndex >= images.size() ||
        requestIndex >= images[moduleIndex].rmodInstantiations.size()) {
      setError(outError, "vm.load: type root request is out of range");
      return std::nullopt;
    }
    const auto& image = images[moduleIndex];
    const auto& request = image.rmodInstantiations[requestIndex];
    if (request.targetKind != RmodInstantiationTargetKind::Type) {
      setError(outError, "vm.load: type root targets a callable template");
      return std::nullopt;
    }
    if (request.typeTargetIndex >= image.rmodTypes.size() ||
        image.rmodTypes[request.typeTargetIndex].kind !=
            RmodTypeKind::Nominal) {
      setError(outError, "vm.load: type-template target is not nominal");
      return std::nullopt;
    }
    const auto& nominal = image.rmodTypes[request.typeTargetIndex];
    if (nominal.genericArity != request.typeArguments.size()) {
      setError(outError, "vm.load: type-template argument count mismatch");
      return std::nullopt;
    }
    const auto typeTemplate =
        rmodTypeTemplate(moduleIndex, request.typeTargetIndex);
    if (!typeTemplate) {
      if (outError && !outError->empty())
        return std::nullopt;
      setError(outError, "vm.load: type-template target was not found");
      return std::nullopt;
    }

    static const std::vector<RmodGenericParameterDeclaration> noParameters;
    static const ResolvedTypeArguments noTypeArgs;
    auto transaction = beginRmodTypeTransaction();
    auto callableTransaction = beginRmodCallableTransaction();
    RequestChainScope rootRequestScope(
        callableTransaction.requestChain,
        "type-root[module=" + std::to_string(moduleIndex) +
            ",request=" + std::to_string(requestIndex) + "]");
    auto rollBackTransactions = [&] {
      rollBackStamp(transaction, callableTransaction);
    };
    ResolvedTypeArguments typeArgs;
    std::vector<std::string> argumentKeys;
    typeArgs.reserve(request.typeArguments.size());
    argumentKeys.reserve(request.typeArguments.size());
    std::string display =
        rmodTypeFacts[moduleIndex][request.typeTargetIndex].displayName;
    display.push_back('<');
    for (std::size_t index = 0; index < request.typeArguments.size(); ++index) {
      const auto& argument = request.typeArguments[index];
      const auto argumentKey = rmodReferenceKey(
          rmodReferenceKey,
          moduleIndex,
          argument,
          noParameters,
          noTypeArgs,
          0);
      if (!argumentKey) {
        setError(outError, "vm.load: type root argument is not closed");
        rollBackTransactions();
        return std::nullopt;
      }
      const auto runtimeType = resolveRmodRuntimeType(
          moduleIndex,
          argument,
          noParameters,
          noTypeArgs,
          transaction,
          callableTransaction,
          0,
          "type root argument");
      if (!runtimeType) {
        rollBackTransactions();
        return std::nullopt;
      }
      typeArgs.push_back({*runtimeType, referenceNullability(argument)});
      argumentKeys.push_back(*argumentKey);
      if (index != 0)
        display += ", ";
      display += rmodTypeDisplay(*runtimeType, referenceNullability(argument));
    }
    display.push_back('>');
    std::string key = "C";
    appendKeyAtom(
        key,
        rmodTypeFacts[moduleIndex][request.typeTargetIndex].key);
    key += std::to_string(argumentKeys.size());
    key.push_back(';');
    for (std::size_t index = 0; index < argumentKeys.size(); ++index) {
      key += std::to_string(static_cast<uint8_t>(
          referenceNullability(request.typeArguments[index])));
      appendKeyAtom(key, argumentKeys[index]);
    }

    const auto result = instantiateRmodType(
        typeTemplate->first,
        typeTemplate->second,
        typeArgs,
        key,
        display,
        transaction,
        callableTransaction,
        0);
    if (!result) {
      rollBackTransactions();
      return std::nullopt;
    }
    for (const auto& created : callableTransaction.entries) {
      rmodInstantiationStates[created.moduleIndex]
          .cache.at(created.key)
          .status = InstantiationStatus::Ready;
    }
    for (const auto& cacheKey : transaction.cacheKeys)
      rmodTypeInstantiationCache.at(cacheKey).status =
          InstantiationStatus::Ready;
    return result;
  };

  // Rmod CallTemplate sites are serialized as fixed-width CALL sentinels.
  // A local instantiation can keep that opcode and its module-local function
  // index. A foreign instantiation must use the VM's existing CALL_IMPORT ABI:
  // the operand is a caller-local import slot whose resolved value is the full
  // (module, function) address. Never place a provider's raw local index in a
  // CALL owned by another module.
  auto patchRmodCallTarget = [&] (
      std::size_t callerModuleIndex,
      std::vector<uint8_t>& code,
      uint32_t instructionOffset,
      std::pair<std::size_t, uint16_t> target,
      const InstantiationTransaction* transaction,
      std::string_view context) -> bool {
    if (callerModuleIndex >= images.size() ||
        callerModuleIndex >= out.modules.size() ||
        target.first >= images.size() ||
        target.first > std::numeric_limits<uint16_t>::max() ||
        target.second >= images[target.first].functions.size() ||
        instructionOffset + 2u >= code.size()) {
      return setError(
          outError, "vm.load: " + std::string(context) + " target is invalid");
    }

    if (target.first == callerModuleIndex) {
      if (!writeU16(code, instructionOffset + 1u, target.second)) {
        return setError(
            outError, "vm.load: " + std::string(context) + " patch failed");
      }
      return true;
    }

    if (transaction &&
        (transaction->originalImportCounts.size() != images.size() ||
         transaction->originalFunctionSignatureCounts.size() != images.size() ||
         transaction->originalResolvedFunctionImportCounts.size() !=
             images.size())) {
      return setError(
          outError,
          "vm.load: callable transaction has no import snapshot");
    }

    auto& caller = images[callerModuleIndex];
    auto& loaded = out.modules[callerModuleIndex];
    if (caller.imports.size() != loaded.resolvedFuncImports.size()) {
      return setError(
          outError,
          "vm.load: callable import table is inconsistent");
    }

    const FuncRef resolvedTarget{
        static_cast<uint16_t>(target.first), target.second};
    const auto& callee = images[target.first].functions[target.second];
    std::optional<uint16_t> importIndex;
    for (std::size_t index = 0; index < caller.imports.size(); ++index) {
      const auto& import = caller.imports[index];
      if (import.kind != ModuleSymbolKind::Func ||
          loaded.resolvedFuncImports[index] != resolvedTarget ||
          import.sigIndex >= caller.funcSigs.size() ||
          caller.funcSigs[import.sigIndex].argCount != callee.argCount) {
        continue;
      }
      if (index > std::numeric_limits<uint16_t>::max()) {
        return setError(
            outError,
            "vm.load: callable import index exceeds the VM limit");
      }
      importIndex = static_cast<uint16_t>(index);
      break;
    }

    if (!importIndex) {
      if (caller.imports.size() > std::numeric_limits<uint16_t>::max()) {
        return setError(
            outError,
            "vm.load: callable import table exceeds the VM limit");
      }
      if (caller.funcSigs.size() > std::numeric_limits<uint32_t>::max()) {
        return setError(
            outError,
            "vm.load: callable signature table exceeds the VM limit");
      }
      if (caller.funcSigArgTypes.size() >
          std::numeric_limits<uint32_t>::max()) {
        return setError(
            outError,
            "vm.load: callable signature argument table exceeds "
            "the VM limit");
      }

      const auto signatureIndex =
          static_cast<uint32_t>(caller.funcSigs.size());
      ModuleFunctionSig signature{};
      signature.argStart = static_cast<uint32_t>(caller.funcSigArgTypes.size());
      signature.argCount = callee.argCount;
      caller.funcSigs.push_back(signature);

      // This entry is a loader-owned concrete binding. It never participates in
      // serialized name resolution; CALL_IMPORT and the verifier only require
      // its function kind and signature index, while LoadedModule retains the
      // resolved cross-module FuncRef.
      ModuleImportSpec runtimeImport{};
      runtimeImport.kind = ModuleSymbolKind::Func;
      runtimeImport.sigIndex = signatureIndex;
      caller.imports.push_back(std::move(runtimeImport));
      loaded.resolvedFuncImports.push_back(resolvedTarget);
      importIndex = static_cast<uint16_t>(caller.imports.size() - 1u);
    }

    if (!writeU16(code, instructionOffset + 1u, *importIndex)) {
      return setError(
          outError, "vm.load: " + std::string(context) + " patch failed");
    }
    code[instructionOffset] = static_cast<uint8_t>(Op::CALL_IMPORT);
    return true;
  };

  // spec: VM-GEN-011(3) — a generic virtual call's site: the request names
  // the method template that introduces the slot at the dispatch class's
  // arguments, then the call's own; the dispatch class is the template's
  // owner at the former. Sites are interned program-wide by (class, slot,
  // own arguments), and the instruction's slot operand becomes the site.
  auto registerGenericVirtualSite = [&](std::size_t moduleIndex,
                                        uint32_t requestIndex,
                                        uint32_t slot,
                                        const std::vector<RmodGenericParameterDeclaration>& parameters,
                                        const ResolvedTypeArguments& typeArgs,
                                        RmodTypeInstantiationTransaction& typeTransaction,
                                        InstantiationTransaction& transaction,
                                        std::size_t depth) -> std::optional<uint32_t> {
    const auto& image = images[moduleIndex];
    if (requestIndex >= image.rmodInstantiations.size() ||
        image.rmodInstantiations[requestIndex].targetKind != RmodInstantiationTargetKind::Callable) {
      setError(outError, "vm.load: VirtualTemplate request is not a callable request");
      return std::nullopt;
    }
    const auto& request = image.rmodInstantiations[requestIndex];
    const auto target = resolveRmodCallableTemplate(moduleIndex, request.callableTarget, "VirtualTemplate target");
    if (!target)
      return std::nullopt;
    const auto& targetImage = images[target->first];
    const auto& introducing = targetImage.rmodTemplates[target->second];
    if (introducing.identity.ownerKind != RmodFunctionOwnerKind::Type ||
        introducing.identity.declarationKind != RmodSymbolDeclarationKind::InstanceMethod ||
        introducing.identity.declaredGenericArity == 0 ||
        introducing.identity.ownerTypeIndex >= targetImage.rmodTypes.size() ||
        targetImage.rmodTypes[introducing.identity.ownerTypeIndex].kind != RmodTypeKind::Nominal) {
      setError(outError, "vm.load: VirtualTemplate target is not a method with type parameters of its own");
      return std::nullopt;
    }
    ResolvedTypeArguments arguments;
    arguments.reserve(request.typeArguments.size());
    for (const auto& argument : request.typeArguments) {
      const auto runtimeType = resolveRmodRuntimeType(moduleIndex, argument, parameters, typeArgs,
          typeTransaction, transaction, depth + 1, "VirtualTemplate type argument");
      if (!runtimeType)
        return std::nullopt;
      arguments.push_back({*runtimeType, resolvedNullability(argument, parameters, typeArgs)});
    }
    const auto classArity = targetImage.rmodTypes[introducing.identity.ownerTypeIndex].genericArity;
    if (arguments.size() != classArity + introducing.identity.declaredGenericArity ||
        introducing.genericParameters.size() != arguments.size()) {
      setError(outError, "vm.load: VirtualTemplate request has the wrong number of type arguments");
      return std::nullopt;
    }
    uint32_t dispatchType = 0;
    if (classArity == 0) {
      dispatchType = out.modules[target->first].rmodTypeRuntimeIds[introducing.identity.ownerTypeIndex];
    } else {
      RmodTypeReference owner{};
      owner.kind = RmodTypeReferenceKind::Constructed;
      owner.definitionTypeIndex = introducing.identity.ownerTypeIndex;
      owner.nullability = RmodNullability::NonNullable;
      std::vector<RmodGenericParameterDeclaration> ownerParameters;
      for (uint32_t ordinal = 0; ordinal < classArity; ++ordinal) {
        RmodTypeReference component{};
        component.kind = RmodTypeReferenceKind::GenericParameter;
        component.genericOwner = RmodGenericParameterOwnerKind::Type;
        component.genericOrdinal = ordinal;
        component.nullability = RmodNullability::NonNullable;
        owner.components.push_back(component);
        ownerParameters.push_back(RmodGenericParameterDeclaration{RmodGenericParameterOwnerKind::Type, ordinal});
      }
      const ResolvedTypeArguments classArgs(arguments.begin(), arguments.begin() + classArity);
      const auto resolved = resolveRmodRuntimeType(target->first, owner, ownerParameters, classArgs,
          typeTransaction, transaction, depth + 1, "VirtualTemplate dispatch class");
      if (!resolved)
        return std::nullopt;
      dispatchType = *resolved;
    }
    std::string key = std::to_string(dispatchType) + ":" + std::to_string(slot);
    for (std::size_t index = classArity; index < arguments.size(); ++index)
      key += "," + std::to_string(arguments[index].typeId) +
          (arguments[index].nullability == RmodNullability::Nullable ? "?" : "");
    if (const auto existing = rmodGenericSiteIds.find(key); existing != rmodGenericSiteIds.end())
      return existing->second;
    const auto site = static_cast<uint32_t>(out.genericVirtualSites.size());
    GenericVirtualSite projected;
    projected.dispatchTypeId = dispatchType;
    projected.slot = slot;
    for (auto it = arguments.begin() + classArity; it != arguments.end(); ++it)
      projected.methodTypeArgs.push_back(it->typeId);
    out.genericVirtualSites.push_back(std::move(projected));
    rmodGenericSiteOrigins.push_back(RmodGenericSiteOrigin{target->first, target->second, arguments});
    rmodGenericSiteIds.emplace(std::move(key), site);
    return site;
  };

  // Patches a CALL_VIRT with flags 1 at `offset` to name its site, and
  // records the site for the verifier.
  auto patchGenericVirtualCall = [&](VmFunction& function, uint32_t offset, uint32_t site) {
    constexpr uint32_t kSlotOperand = 1u + 2u + 2u + 2u;  // call_virt argCount, objReg, flags, slot
    if (!writeU32(function.code, offset + kSlotOperand, site))
      return setError(outError, "vm.load: VirtualTemplate patch failed");
    // Appended here and put in program-counter order once the load is done
    // (below): keeping the list ordered at each patch would cost a move of
    // the whole list for every patch that arrives out of order.
    function.genericVirtualCallSites.push_back(VmFunction::GenericVirtualCallSite{offset, site});
    return true;
  };
  // The verifier finds a call's site by its program counter, by bisection.
  auto orderGenericVirtualCalls = [](VmFunction& function) {
    std::sort(function.genericVirtualCallSites.begin(), function.genericVirtualCallSites.end(),
              [](const auto& left, const auto& right) { return left.pc < right.pc; });
  };

  instantiateRmodTemplate = [&](std::size_t moduleIndex,
                                     std::size_t templateIndex,
                                     const ResolvedTypeArguments& typeArgs,
                                     RmodTypeInstantiationTransaction& typeTransaction,
                                     InstantiationTransaction& transaction,
                                     std::size_t depth)
      -> std::optional<uint16_t> {
    if (moduleIndex >= images.size() ||
        templateIndex >= images[moduleIndex].rmodTemplates.size()) {
      setError(outError, "vm.load: template target is out of range");
      return std::nullopt;
    }
    if (templateIndex >= std::numeric_limits<uint32_t>::max()) {
      setError(outError, "vm.load: template index is too large");
      return std::nullopt;
    }
    const InstantiationKey key{
        static_cast<uint32_t>(templateIndex + 1), typeArgs};
    auto& state = rmodInstantiationStates[moduleIndex];
    if (const auto existing = state.cache.find(key);
        existing != state.cache.end()) {
      return existing->second.functionIndex;
    }
    RequestChainScope requestScope(
        transaction.requestChain,
        callableRequestFrame(
            moduleIndex, "#" + std::to_string(templateIndex), typeArgs));
    if (depth >= instantiationLimits.maximumDepth) {
      reportInstantiationBudget(
          transaction, "depth", instantiationLimits.maximumDepth);
      return std::nullopt;
    }
    if (transaction.newKeyCount >= instantiationLimits.maximumNewKeys) {
      reportInstantiationBudget(
          transaction, "new keys", instantiationLimits.maximumNewKeys);
      return std::nullopt;
    }

    auto& image = images[moduleIndex];
    const auto& templ = image.rmodTemplates[templateIndex];
    if (templ.genericParameters.size() != typeArgs.size()) {
      setError(outError, "vm.load: template argument count mismatch");
      return std::nullopt;
    }
    if (image.functions.size() > std::numeric_limits<uint16_t>::max()) {
      setError(outError, "vm.load: too many rmod instantiated functions");
      return std::nullopt;
    }
    if (transaction.stampedCodeBytes >
            instantiationLimits.maximumStampedCodeBytes ||
        templ.body.code.size() >
            instantiationLimits.maximumStampedCodeBytes -
                transaction.stampedCodeBytes) {
      reportInstantiationBudget(
          transaction,
          "stamped code bytes",
          instantiationLimits.maximumStampedCodeBytes);
      return std::nullopt;
    }

    VmFunction projected{};
    if (!projectRmodTemplateFunction(image, templ, projected, outError))
      return std::nullopt;
    projected.importedTokenSites = templateTokenSites[moduleIndex][templateIndex];
    const auto functionIndex = static_cast<uint16_t>(image.functions.size());
    image.functions.push_back(std::move(projected));
    if (!state.cache.emplace(
            key,
            InstantiationEntry{
                functionIndex, InstantiationStatus::Stamping}).second) {
      image.functions.pop_back();
      setError(
          outError,
          "vm.load: template cache collision at module " +
              std::to_string(moduleIndex) + " template " +
              std::to_string(templateIndex));
      return std::nullopt;
    }
    transaction.entries.push_back(TransactionEntry{moduleIndex, key});
    ++transaction.newKeyCount;
    transaction.stampedCodeBytes += templ.body.code.size();

    const auto returnType = resolveRmodRuntimeType(
        moduleIndex, templ.signature.returnType, templ.genericParameters,
        typeArgs, typeTransaction, transaction, depth, "template return type");
    if (!returnType) return std::nullopt;

    // Publish the transaction-local provisional function/cache entry before
    // resolving slot semantics. A slot can mention a constructed closure or
    // class whose stamping reaches this exact callable again; exact recursion
    // must reuse the provisional key instead of racing a second insertion.
    // Each slot's exact type is kept for the load-time move check
    // (VM-VER-014).
    std::vector<VmFunction::SlotType> registerTypes;
    registerTypes.reserve(templ.body.frame.registers.size());
    for (const auto& slot : templ.body.frame.registers) {
      uint32_t resolved = 0;
      if (!validateRmodTemplateSlot(
              moduleIndex,
              slot,
              templ.genericParameters,
              typeArgs,
              typeTransaction,
              transaction,
              depth,
              true,
              "template register slot",
              &resolved)) {
        return std::nullopt;
      }
      registerTypes.push_back(VmFunction::SlotType{
          resolved,
          resolvedNullability(slot.semanticType, templ.genericParameters, typeArgs) ==
              RmodNullability::Nullable});
    }
    std::vector<VmFunction::SlotType> localTypes;
    localTypes.reserve(templ.body.frame.locals.size());
    for (const auto& slot : templ.body.frame.locals) {
      uint32_t resolved = 0;
      if (!validateRmodTemplateSlot(
              moduleIndex,
              slot,
              templ.genericParameters,
              typeArgs,
              typeTransaction,
              transaction,
              depth,
              false,
              "template local slot",
              &resolved)) {
        return std::nullopt;
      }
      localTypes.push_back(VmFunction::SlotType{
          resolved,
          resolvedNullability(slot.semanticType, templ.genericParameters, typeArgs) ==
              RmodNullability::Nullable});
    }
    image.functions[functionIndex].regSlotTypes = std::move(registerTypes);
    image.functions[functionIndex].localSlotTypes = std::move(localTypes);
    image.functions[functionIndex].returnSlotType = VmFunction::SlotType{
        *returnType,
        resolvedNullability(templ.signature.returnType, templ.genericParameters, typeArgs) ==
            RmodNullability::Nullable};

    auto instantiateRequest = [&](uint32_t requestIndex)
        -> std::optional<std::pair<std::size_t, uint16_t>> {
      if (requestIndex >= image.rmodInstantiations.size()) {
        setError(outError, "vm.load: instantiation request is out of range");
        return std::nullopt;
      }
      const auto& request = image.rmodInstantiations[requestIndex];
      if (request.targetKind != RmodInstantiationTargetKind::Callable) {
        setError(outError, "vm.load: callable patch targets a type template");
        return std::nullopt;
      }
      const auto target = resolveRmodCallableTemplate(
          moduleIndex,
          request.callableTarget,
          "callable template target");
      if (!target) {
        return std::nullopt;
      }
      ResolvedTypeArguments requestTypeArgs;
      requestTypeArgs.reserve(request.typeArguments.size());
      for (const auto& argument : request.typeArguments) {
        const auto runtimeType = resolveRmodRuntimeType(
            moduleIndex,
            argument,
            templ.genericParameters,
            typeArgs,
            typeTransaction,
            transaction,
            depth + 1,
            "template type argument");
        if (!runtimeType) {
          return std::nullopt;
        }
        requestTypeArgs.push_back({*runtimeType, resolvedNullability(argument, templ.genericParameters, typeArgs)});
      }
      const auto targetFunction = instantiateRmodTemplate(
          target->first,
          target->second,
          requestTypeArgs,
          typeTransaction,
          transaction,
          depth + 1);
      if (!targetFunction)
        return std::nullopt;
      return std::pair{target->first, *targetFunction};
    };

    std::unordered_set<uint64_t> destinations;
    for (const auto& patch : templ.body.patches) {
      if (transaction.patchWork >= instantiationLimits.maximumPatchWork) {
        reportInstantiationBudget(
            transaction, "patch work", instantiationLimits.maximumPatchWork);
        return std::nullopt;
      }
      ++transaction.patchWork;
      auto& code = image.functions[functionIndex].code;
      if (patch.kind == RmodBodyPatchKind::ConstTid) {
        const auto& destination = patch.destination;
        const auto destinationKey =
            (static_cast<uint64_t>(destination.instructionOffset) << 8u) |
            destination.operandOrdinal;
        if (!destinations.insert(destinationKey).second) {
          setError(outError, "vm.load: duplicate template type operand");
          return std::nullopt;
        }
        // The template body was checked at admission. Its message index, like
        // STRING_CONST's, still addresses this defining module's string pool.
        const auto op = static_cast<Op>(code[destination.instructionOffset]);
        const auto operandOffset = destination.instructionOffset + typeOperandOffset(op);
        const auto runtimeType = resolveRmodRuntimeType(
            moduleIndex,
            patch.type,
            templ.genericParameters,
            typeArgs,
            typeTransaction,
            transaction,
            depth + 1,
            "template ConstTid patch type");
        if (!runtimeType)
          return std::nullopt;
        auto& patchedCode = image.functions[functionIndex].code;
        if (!writeU32(
                patchedCode,
                operandOffset,
                *runtimeType)) {
          setError(outError, "vm.load: template ConstTid patch failed");
          return std::nullopt;
        }
      } else if (patch.kind == RmodBodyPatchKind::VirtualTemplate) {
        // spec: VM-GEN-011(3)
        const auto destinationKey = static_cast<uint64_t>(patch.instructionOffset) << 8u;
        uint32_t slot = 0;
        if (!destinations.insert(destinationKey).second || code.size() < 11u || patch.instructionOffset > code.size() - 11u ||
            static_cast<Op>(code[patch.instructionOffset]) != Op::CALL_VIRT_WINDOW) {
          setError(outError, "vm.load: template VirtualTemplate patch is invalid");
          return std::nullopt;
        }
        slot = readU32(code, patch.instructionOffset + 7u);
        const auto site = registerGenericVirtualSite(moduleIndex, patch.instantiationIndex, slot,
            templ.genericParameters, typeArgs, typeTransaction, transaction, depth);
        if (!site || !patchGenericVirtualCall(image.functions[functionIndex], patch.instructionOffset, *site))
          return std::nullopt;
      } else {
        const auto destinationKey =
            static_cast<uint64_t>(patch.instructionOffset) << 8u;
        if (!destinations.insert(destinationKey).second ||
            !isCallSentinel(code, patch.instructionOffset)) {
          setError(outError, "vm.load: template CALL patch is invalid");
          return std::nullopt;
        }
        const auto target = instantiateRequest(patch.instantiationIndex);
        if (!target)
          return std::nullopt;
        auto& patchedCode = image.functions[functionIndex].code;
        if (!patchRmodCallTarget(
                moduleIndex,
                patchedCode,
                patch.instructionOffset,
                *target,
                &transaction,
                "template CALL")) {
          return std::nullopt;
        }
      }
    }

    for (const auto& relocation : templ.body.relocations) {
      if (relocation.kind == RmodBodyRelocationKind::TokenIndex)
        continue;  // The projected function has its template's resolved sites.

      const auto& destination = relocation.destination;
      const auto destinationKey =
          (static_cast<uint64_t>(destination.instructionOffset) << 8u) |
          destination.operandOrdinal;
      auto& code = image.functions[functionIndex].code;
      if (!destinations.insert(destinationKey).second ||
          destination.operandOrdinal != 1 ||
          destination.instructionOffset >= code.size() ||
          code[destination.instructionOffset] !=
              static_cast<uint8_t>(Op::I32_CONST)) {
        setError(outError, "vm.load: template callable relocation is invalid");
        return std::nullopt;
      }

      std::optional<std::pair<std::size_t, uint16_t>> target;
      if (relocation.callable.kind == RmodCallableBindingKind::Inherited) {
        setError(outError,
                 "vm.load: template callable relocation cannot bind an "
                 "Inherited recipe");
        return std::nullopt;
      }
      if (relocation.callable.kind == RmodCallableBindingKind::Closed) {
        const auto targetKey = rmodSymbolKey(
            moduleIndex, relocation.callable.function);
        const auto found = targetKey
            ? rmodFunctionsByIdentity.find(*targetKey)
            : rmodFunctionsByIdentity.end();
        if (found != rmodFunctionsByIdentity.end() &&
            found->second.second <= std::numeric_limits<uint16_t>::max()) {
          target = std::pair{
              found->second.first,
              static_cast<uint16_t>(found->second.second)};
        }
      } else {
        target = instantiateRequest(relocation.callable.instantiationIndex);
      }
      auto& patchedCode = image.functions[functionIndex].code;
      if (!target || target->first != moduleIndex ||
          !writeU32(
              patchedCode,
              destination.instructionOffset + 3u,
              static_cast<uint32_t>(target->second))) {
        setError(outError, "vm.load: template callable relocation failed");
        return std::nullopt;
      }
    }

    // spec: VM-LOAD-015(2) — a template body's dispatch receiver sites resolve
    // per instantiation, under its type arguments.
    if (!templ.body.indirectCalls.empty()) {
      std::vector<VmFunction::ReceiverSite> sites;
      std::vector<VmFunction::InterfaceCallCheck> checks;
      const auto code = image.functions[functionIndex].code;
      if (!resolveReceiverSites(
              code, templ.body.indirectCalls,
              [&](const RmodTypeReference& reference) {
                return resolveRmodRuntimeType(moduleIndex, reference,
                    templ.genericParameters, typeArgs, typeTransaction,
                    transaction, depth + 1, "template dispatch receiver site type");
              },
              [&](const RmodTypeReference& reference) {
                return resolvedNullability(reference, templ.genericParameters, typeArgs);
              },
              sites, checks))
        return std::nullopt;
      images[moduleIndex].functions[functionIndex].receiverSites = std::move(sites);
      images[moduleIndex].functions[functionIndex].interfaceCallChecks = std::move(checks);
      // spec: VM-VER-019 — and its closure call sites'
      // signatures.
      std::vector<VmFunction::ClosureSite> closureSites;
      if (!resolveClosureCallSites(
              templ.body.indirectCalls,
              [&](const RmodTypeReference& reference) {
                return resolveRmodRuntimeType(moduleIndex, reference,
                    templ.genericParameters, typeArgs, typeTransaction,
                    transaction, depth + 1, "template closure call site type");
              },
              [&](const RmodTypeReference& reference) {
                return resolvedNullability(reference, templ.genericParameters, typeArgs);
              },
              closureSites))
        return std::nullopt;
      images[moduleIndex].functions[functionIndex].closureSites = std::move(closureSites);
    }

    orderGenericVirtualCalls(image.functions[functionIndex]);
    std::string verificationError;
    if (!verifyFunction(image, image.functions[functionIndex], &verificationError)) {
      setError(
          outError,
          "vm.load: instantiated function failed verify: " +
              verificationError);
      return std::nullopt;
    }
    state.cache.at(key).status = InstantiationStatus::VerifiedPending;
    return functionIndex;
  };

  auto instantiateRmodRoot = [&](std::size_t moduleIndex,
                                      uint32_t requestIndex)
      -> std::optional<std::pair<std::size_t, uint16_t>> {
    if (moduleIndex >= images.size() ||
        requestIndex >= images[moduleIndex].rmodInstantiations.size()) {
      setError(outError, "vm.load: root request is out of range");
      return std::nullopt;
    }
    const auto& request = images[moduleIndex].rmodInstantiations[requestIndex];
    if (request.targetKind != RmodInstantiationTargetKind::Callable) {
      setError(outError, "vm.load: callable root targets a type template");
      return std::nullopt;
    }
    const auto target = resolveRmodCallableTemplate(
        moduleIndex,
        request.callableTarget,
        "root template target");
    if (!target) {
      return std::nullopt;
    }

    static const std::vector<RmodGenericParameterDeclaration> noParameters;
    static const ResolvedTypeArguments noTypeArgs;
    auto typeTransaction = beginRmodTypeTransaction();
    auto callableTransaction = beginRmodCallableTransaction();
    RequestChainScope rootRequestScope(
        callableTransaction.requestChain,
        "callable-root[module=" + std::to_string(moduleIndex) +
            ",request=" + std::to_string(requestIndex) + "]");
    // A root that fails unwinds the whole load, so nothing survives to
    // consult what this transaction created: the entries are erased with the
    // runtime state they named.
    auto fail = [&] () -> std::optional<std::pair<std::size_t, uint16_t>> {
      rollBackStamp(typeTransaction, callableTransaction);
      return std::nullopt;
    };
    ResolvedTypeArguments rootTypeArgs;
    rootTypeArgs.reserve(request.typeArguments.size());
    for (const auto& argument : request.typeArguments) {
      const auto runtimeType = resolveRmodRuntimeType(
          moduleIndex,
          argument,
          noParameters,
          noTypeArgs,
          typeTransaction,
          callableTransaction,
          0,
          "root type argument");
      if (!runtimeType)
        return fail();
      rootTypeArgs.push_back({*runtimeType, referenceNullability(argument)});
    }

    const auto result = instantiateRmodTemplate(
        target->first,
        target->second,
        rootTypeArgs,
        typeTransaction,
        callableTransaction,
        0);
    if (result) {
      for (const auto& created : callableTransaction.entries) {
        rmodInstantiationStates[created.moduleIndex]
            .cache.at(created.key)
            .status = InstantiationStatus::Ready;
      }
      for (const auto& cacheKey : typeTransaction.cacheKeys) {
        rmodTypeInstantiationCache.at(cacheKey).status =
            InstantiationStatus::Ready;
      }
      return std::pair{target->first, *result};
    }
    return fail();
  };

  // Rmod type operands are loader-owned runtime slots. Apply them before
  // stamping callable roots so instantiated functions observe the same type
  // universe as ordinary functions.
  for (std::size_t i = 0; i < images.size(); ++i) {
    auto typeTransaction = beginRmodTypeTransaction();
    auto callableTransaction = beginRmodCallableTransaction();
    static const std::vector<RmodGenericParameterDeclaration> noParameters;
    static const ResolvedTypeArguments noTypeArgs;
    if (!applyRmodTypePatches(images[i], out.modules[i], i,
            [&](const RmodTypeReference& reference) {
              return resolveRmodRuntimeType(i, reference, noParameters, noTypeArgs,
                  typeTransaction, callableTransaction, 0, "ordinary ConstTid type");
            }, outError)) {
      rollBackStamp(typeTransaction, callableTransaction);
      return false;
    }
    // spec: VM-LOAD-015(2) — a closed body's dispatch receiver sites resolve
    // through the module's type mapping.
    for (std::size_t f = 0;
         f < images[i].rmodFunctions.size() && f < images[i].functions.size(); ++f) {
      if (images[i].rmodFunctions[f].body.indirectCalls.empty())
        continue;
      std::vector<VmFunction::ReceiverSite> sites;
      std::vector<VmFunction::InterfaceCallCheck> checks;
      const auto code = images[i].functions[f].code;
      if (!resolveReceiverSites(
              code, images[i].rmodFunctions[f].body.indirectCalls,
              [&](const RmodTypeReference& reference) {
                return resolveRmodRuntimeType(i, reference, noParameters, noTypeArgs,
                    typeTransaction, callableTransaction, 0, "dispatch receiver site type");
              },
              [&](const RmodTypeReference& reference) {
                return resolvedNullability(reference, noParameters, noTypeArgs);
              },
              sites, checks)) {
        rollBackStamp(typeTransaction, callableTransaction);
        return false;
      }
      images[i].functions[f].receiverSites = std::move(sites);
      images[i].functions[f].interfaceCallChecks = std::move(checks);
      // spec: VM-VER-019 — and its closure call sites'
      // signatures.
      std::vector<VmFunction::ClosureSite> closureSites;
      if (!resolveClosureCallSites(
              images[i].rmodFunctions[f].body.indirectCalls,
              [&](const RmodTypeReference& reference) {
                return resolveRmodRuntimeType(i, reference, noParameters, noTypeArgs,
                    typeTransaction, callableTransaction, 0, "closure call site type");
              },
              [&](const RmodTypeReference& reference) {
                return resolvedNullability(reference, noParameters, noTypeArgs);
              },
              closureSites)) {
        rollBackStamp(typeTransaction, callableTransaction);
        return false;
      }
      images[i].functions[f].closureSites = std::move(closureSites);
    }
    for (const auto& created : callableTransaction.entries)
      rmodInstantiationStates[created.moduleIndex].cache.at(created.key).status = InstantiationStatus::Ready;
    for (const auto& key : typeTransaction.cacheKeys)
      rmodTypeInstantiationCache.at(key).status = InstantiationStatus::Ready;
  }

  for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
    auto& image = images[moduleIndex];
    for (const auto requestIndex : image.rmodInstantiationRoots) {
      if (requestIndex >= image.rmodInstantiations.size()) {
        return setError(outError, "vm.load: root request is out of range");
      }
      const auto& request = image.rmodInstantiations[requestIndex];
      if (request.targetKind == RmodInstantiationTargetKind::Type) {
        const auto runtimeTypeId =
            instantiateRmodTypeRoot(moduleIndex, requestIndex);
        if (!runtimeTypeId)
          return false;
        out.modules[moduleIndex].rmodInstantiationTypeRuntimeIds[
            requestIndex] = *runtimeTypeId;
      } else if (!instantiateRmodRoot(moduleIndex, requestIndex)) {
        return false;
      }
    }

    if (image.rmodFunctions.size() > image.functions.size()) {
      return setError(
          outError, "vm.load: function projection is incomplete");
    }
    for (std::size_t functionIndex = 0;
         functionIndex < image.rmodFunctions.size();
         ++functionIndex) {
      const auto& body = image.rmodFunctions[functionIndex].body;
      std::unordered_set<uint32_t> callOffsets;
      for (const auto& patch : body.patches) {
        if (patch.kind == RmodBodyPatchKind::VirtualTemplate) {
          // spec: VM-GEN-011(3) — a closed body's generic virtual call.
          static const std::vector<RmodGenericParameterDeclaration> noParameters;
          static const ResolvedTypeArguments noTypeArgs;
          auto& code = image.functions[functionIndex].code;
          uint32_t slot = 0;
          if (!callOffsets.insert(patch.instructionOffset).second || code.size() < 11u || patch.instructionOffset > code.size() - 11u ||
              static_cast<Op>(code[patch.instructionOffset]) != Op::CALL_VIRT_WINDOW) {
            return setError(outError, "vm.load: ordinary VirtualTemplate patch is invalid");
          }
          slot = readU32(code, patch.instructionOffset + 7u);
          auto typeTransaction = beginRmodTypeTransaction();
          auto callableTransaction = beginRmodCallableTransaction();
          const auto site = registerGenericVirtualSite(moduleIndex, patch.instantiationIndex, slot,
              noParameters, noTypeArgs, typeTransaction, callableTransaction, 0);
          if (!site || !patchGenericVirtualCall(image.functions[functionIndex], patch.instructionOffset, *site)) {
            rollBackStamp(typeTransaction, callableTransaction);
            return false;
          }
          for (const auto& created : callableTransaction.entries)
            rmodInstantiationStates[created.moduleIndex].cache.at(created.key).status = InstantiationStatus::Ready;
          for (const auto& key : typeTransaction.cacheKeys)
            rmodTypeInstantiationCache.at(key).status = InstantiationStatus::Ready;
          continue;
        }
        if (patch.kind != RmodBodyPatchKind::CallTemplate)
          continue;
        const auto& code = image.functions[functionIndex].code;
        if (!callOffsets.insert(patch.instructionOffset).second ||
            !isCallSentinel(code, patch.instructionOffset)) {
          return setError(
              outError, "vm.load: ordinary CALL patch is invalid");
        }
        const auto target = instantiateRmodRoot(
            moduleIndex, patch.instantiationIndex);
        if (!target)
          return false;
        auto& patchedCode = image.functions[functionIndex].code;
        if (!patchRmodCallTarget(
                moduleIndex,
                patchedCode,
                patch.instructionOffset,
                *target,
                nullptr,
                "ordinary CALL")) {
          return false;
        }
      }
      orderGenericVirtualCalls(image.functions[functionIndex]);
    }
  }

  if (!checkClosedClassLayouts(images, out, outError))
    return false;

  // spec: VM-GEN-010(9) — a closed class over a closed constructed base
  //. The base is stamped (it is resolved here like any closed
  // type, which stamps it when no root has), the class's layout from CLASSES
  // must begin with the stamped base's, the same header, reference and
  // capability flags, and each inherited field at its offset and exact
  // instantiated type, and the class gets the runtime field table the paths
  // that find a field's exact type by offset read (VM-GEN-010(3)): the base's,
  // then its own. A closed class below such a class gets one the same way,
  // base first.
  {
    struct ClosedOverConstructed {
      std::size_t moduleIndex = 0;
      const RmodModuleClassDispatch* dispatch = nullptr;
    };
    std::vector<ClosedOverConstructed> pending;
    for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
      const auto& image = images[moduleIndex];
      for (const auto& dispatch : image.rmodDispatchTables) {
        if (!dispatch.baseTypeIndex || *dispatch.baseTypeIndex >= image.rmodTypes.size())
          continue;
        if (image.rmodTypes[*dispatch.baseTypeIndex].kind == RmodTypeKind::Constructed) {
          static const std::vector<RmodGenericParameterDeclaration> noParameters;
          static const ResolvedTypeArguments noTypeArgs;
          auto typeTransaction = beginRmodTypeTransaction();
          auto callableTransaction = beginRmodCallableTransaction();
          RmodTypeReference baseReference{};
          baseReference.kind = RmodTypeReferenceKind::Closed;
          baseReference.closedType = RmodClosedTypeUse{*dispatch.baseTypeIndex, RmodNullability::NonNullable};
          const auto stamped = resolveRmodRuntimeType(moduleIndex, baseReference, noParameters, noTypeArgs,
              typeTransaction, callableTransaction, 0, "closed class's constructed base");
          if (!stamped) {
            rollBackStamp(typeTransaction, callableTransaction);
            return false;
          }
          const auto& mapping = out.modules[moduleIndex].rmodTypeRuntimeIds;
          if (*dispatch.baseTypeIndex >= mapping.size() || mapping[*dispatch.baseTypeIndex] != *stamped ||
              *stamped >= out.runtimeClasses.size() || !out.runtimeClasses[*stamped].isValid) {
            rollBackStamp(typeTransaction, callableTransaction);
            return setError(outError, "vm.load: a closed class's constructed base is not a class");
          }
          for (const auto& created : callableTransaction.entries)
            rmodInstantiationStates[created.moduleIndex].cache.at(created.key).status = InstantiationStatus::Ready;
          for (const auto& key : typeTransaction.cacheKeys)
            rmodTypeInstantiationCache.at(key).status = InstantiationStatus::Ready;
        }
        pending.push_back(ClosedOverConstructed{moduleIndex, &dispatch});
      }
    }
    bool progressed = true;
    while (progressed) {
      progressed = false;
      for (auto& item : pending) {
        if (item.dispatch == nullptr)
          continue;
        const auto& image = images[item.moduleIndex];
        const auto& mapping = out.modules[item.moduleIndex].rmodTypeRuntimeIds;
        const auto& dispatch = *item.dispatch;
        if (dispatch.classTypeIndex >= mapping.size() || *dispatch.baseTypeIndex >= mapping.size())
          return setError(outError, "vm.load: class dispatch type is out of range");
        const auto classTypeId = mapping[dispatch.classTypeIndex];
        const auto baseTypeId = mapping[*dispatch.baseTypeIndex];
        if (baseTypeId >= out.runtimeClasses.size() || !out.runtimeClasses[baseTypeId].isValid) {
          // A closed base without a field table (none of its ancestors is
          // constructed) leaves the class as before; one still pending waits.
          continue;
        }
        item.dispatch = nullptr;
        progressed = true;
        const auto layout = std::find_if(image.rmodTypeLayouts.begin(), image.rmodTypeLayouts.end(),
            [&](const RmodModuleTypeLayout& candidate) { return candidate.typeIndex == dispatch.classTypeIndex; });
        if (layout == image.rmodTypeLayouts.end() || layout->kind != RmodModuleLayoutKind::HeapObject ||
            classTypeId >= out.classLayouts.size() || !out.classLayouts[classTypeId].isValid ||
            baseTypeId >= out.classLayouts.size() || !out.classLayouts[baseTypeId].isValid) {
          return setError(outError, "vm.load: a closed class over a constructed base has no layout");
        }
        const auto& baseLayout = out.classLayouts[baseTypeId];
        const auto& classLayout = out.classLayouts[classTypeId];
        const auto& baseClass = out.runtimeClasses[baseTypeId];
        const auto inheritedSlots = baseLayout.fieldIsRef.size();
        bool prefix = layoutBeginsWith(classLayout, baseLayout);
        for (const auto& field : baseClass.fields) {
          if (!prefix)
            break;
          const auto declared = std::find_if(layout->fields.begin(), layout->fields.end(),
              [&](const RmodModuleFieldLayout& candidate) { return candidate.offset == field.offset; });
          prefix = declared != layout->fields.end() && declared->typeIndex != kRmodNoFieldType &&
              declared->typeIndex < mapping.size() && mapping[declared->typeIndex] == field.typeId &&
              declared->isReference == field.isReference;
        }
        if (!prefix) {
          return setError(outError,
                          "vm.load: a closed class's layout does not begin with its constructed base's");
        }
        RuntimeClassTemplateType projected = baseClass;
        projected.baseTypeId = baseTypeId;
        projected.size = layout->size;
        projected.alignment = layout->alignment;
        projected.referenceOffsets = layout->referenceOffsets;
        projected.interfaceTypeIds.clear();
        projected.methods.clear();
        const auto baseEnd = static_cast<uint32_t>(layout->headerSize + inheritedSlots * sizeof(int32_t));
        const auto names = layoutFieldNames(image, dispatch.classTypeIndex);
        for (std::size_t index = 0; index < layout->fields.size(); ++index) {
          const auto& field = layout->fields[index];
          if (field.offset < baseEnd)
            continue;
          RuntimeClassTemplateField own;
          own.ordinal = static_cast<uint32_t>(index);
          own.typeId = field.typeIndex != kRmodNoFieldType && field.typeIndex < mapping.size() ? mapping[field.typeIndex] : 0;
          own.storage = field.isCapability ? RmodCompilerValueKind::Capability
              : field.isReference ? RmodCompilerValueKind::Reference
              : own.typeId == out.f64TypeId ? RmodCompilerValueKind::F64
              : own.typeId == out.i64TypeId ? RmodCompilerValueKind::I64
              : own.typeId == out.boolTypeId ? RmodCompilerValueKind::Bool
              : own.typeId == out.u8TypeId ? RmodCompilerValueKind::U8
              : own.typeId == out.f32TypeId ? RmodCompilerValueKind::F32
              : RmodCompilerValueKind::I32;
          own.offset = field.offset;
          own.isMutable = true;
          own.isReference = field.isReference;
          own.slot = (field.offset - layout->headerSize) / static_cast<uint32_t>(sizeof(int32_t));
          if (index < names.size())
            own.name = names[index];
          projected.fields.push_back(std::move(own));
        }
        if (classTypeId >= out.runtimeClasses.size())
          out.runtimeClasses.resize(static_cast<std::size_t>(classTypeId) + 1);
        out.runtimeClasses[classTypeId] = std::move(projected);
      }
    }
  }

  // Callable-slot operands are ordinary link relocations. Apply them only
  // after template calls have concrete module-local function slots, and only
  // to the runtime-owned bytecode projection. This final pass also performs
  // full VM verification of ordinary rmod functions.
  for (std::size_t i = 0; i < images.size(); ++i) {
    if (!applyRmodCallableRelocations(
            images[i],
            i,
            [&](uint32_t requestIndex) {
              return instantiateRmodRoot(i, requestIndex);
            },
            outError)) {
      return false;
    }
  }

  // Fourth pass: build closure function table for dynamic calls
  // Closures are first-class function values that need runtime resolution
  const auto unsetModule = std::numeric_limits<uint16_t>::max();
  for (std::size_t i = 0; i < images.size(); ++i) {
    const auto& image = images[i];
    for (const auto& closure : image.closures) {
      if (closure.typeId >= out.closureFuncs.size())
        out.closureFuncs.resize(static_cast<std::size_t>(closure.typeId) + 1,
                                FuncRef{unsetModule, 0});
      auto& entry = out.closureFuncs[closure.typeId];
      if (entry.moduleIndex != unsetModule &&
          (entry.moduleIndex != i || entry.funcIndex != closure.funcId)) {
        return setError(outError, "vm.load: duplicate closure type");
      }
      entry.moduleIndex = static_cast<uint16_t>(i);
      entry.funcIndex = closure.funcId;
    }
  }

  // Final step: size the type tables and complete loading
  reserveKnownRuntimeTypeSlots(images, out);

  // Build interface dispatch tables (itables)
  if (out.classVtables.size() < out.classLayouts.size())
    out.classVtables.resize(out.classLayouts.size());
  for (std::size_t i = 0; i < images.size(); ++i) {
    const auto& image = images[i];
    if (image.classVtables.empty())
      continue;
    if (out.classVtables.size() < image.classVtables.size())
      out.classVtables.resize(image.classVtables.size());
    for (std::size_t typeIndex = 0; typeIndex < image.classVtables.size(); ++typeIndex) {
      const auto& vtable = image.classVtables[typeIndex];
      if (!vtable.isValid)
        continue;
      if (typeIndex >= out.classVtables.size()) {
        return setError(outError, "vm.load: vtable type index out of range");
      }
      auto& dest = out.classVtables[typeIndex];
      if (!dest.vtable.empty()) {
        if (!vtableMatches(dest, vtable, i, typeIndex, outError))
          return false;
        continue;
      }
      dest.baseTypeId = vtable.baseTypeId;
      dest.vtable.reserve(vtable.methods.size());
      for (const auto method : vtable.methods)
        dest.vtable.push_back(FuncRef{static_cast<uint16_t>(i), method});
    }
  }
  for (std::size_t i = 0; i < images.size(); ++i) {
    const auto& image = images[i];
    if (image.classItables.empty())
      continue;
    if (out.classVtables.size() < image.classItables.size())
      out.classVtables.resize(image.classItables.size());
    for (std::size_t typeIndex = 0; typeIndex < image.classItables.size(); ++typeIndex) {
      const auto& itable = image.classItables[typeIndex];
      if (!itable.isValid)
        continue;
      if (typeIndex >= out.classVtables.size()) {
        return setError(outError, "vm.load: itable type index out of range");
      }
      if (!validateItableRanges(itable, i, typeIndex, outError))
        return false;
      auto& dest = out.classVtables[typeIndex];
      if (!dest.itableOffsets.empty() || !dest.itableMethods.empty()) {
        if (!itableMatches(dest, itable, i, typeIndex, outError))
          return false;
        continue;
      }
      dest.itableOffsets.reserve(itable.entries.size());
      for (const auto& entry : itable.entries) {
        ItableEntry outEntry{};
        outEntry.ifaceTypeId = entry.ifaceTypeId;
        outEntry.itableIndex = static_cast<uint32_t>(dest.itableMethods.size());
        outEntry.methodCount = entry.methodCount;
        dest.itableOffsets.push_back(outEntry);

        const auto methodStart = static_cast<std::size_t>(entry.methodStart);
        const auto methodCount = static_cast<std::size_t>(entry.methodCount);
        for (std::size_t m = 0; m < methodCount; ++m) {
          const auto idx = methodStart + m;
          dest.itableMethods.push_back(
              FuncRef{static_cast<uint16_t>(i), itable.methods[idx]});
        }
      }
    }
  }

  if (!mergeRmodDispatchAndClosures(
          images,
          rmodTypeFacts,
          out,
          RmodMetadataMergePhase::Complete,
          outError)) {
    return false;
  }

  // spec: VM-GEN-011(4), VM-GEN-011(5) — virtual generic methods
  //. The load set is a closed world: once dispatch is
  // complete, every generic virtual site gets, for every class below its
  // dispatch class, that class's implementation of the slot stamped at the
  // implementing class's arguments and the site's own. Stamping may add sites
  // and classes, so this runs to a fixed point, in site and runtime-id order,
  // within one budget; each implementation's signature at its arguments must
  // be the introducing method's at the site's.
  if (!out.genericVirtualSites.empty()) {
    std::map<uint32_t, std::pair<std::size_t, std::size_t>> closedGenericRows;
    for (std::size_t moduleIndex = 0; moduleIndex < images.size(); ++moduleIndex) {
      const auto& mapping = out.modules[moduleIndex].rmodTypeRuntimeIds;
      for (std::size_t row = 0; row < images[moduleIndex].rmodGenericDispatch.size(); ++row) {
        const auto classTypeIndex = images[moduleIndex].rmodGenericDispatch[row].classTypeIndex;
        if (classTypeIndex < mapping.size() && images[moduleIndex].rmodTypes[classTypeIndex].genericArity == 0)
          closedGenericRows[mapping[classTypeIndex]] = {moduleIndex, row};
      }
    }
    struct Binding {
      std::size_t moduleIndex = 0;
      std::size_t templateIndex = 0;
      ResolvedTypeArguments classArgs;
    };
    auto rowOf = [&](uint32_t classTypeId, ResolvedTypeArguments& classArgs)
        -> std::optional<std::pair<std::size_t, const RmodGenericDispatch*>> {
      if (const auto stamped = rmodStampedClassOrigins.find(classTypeId); stamped != rmodStampedClassOrigins.end()) {
        const auto& image = images[stamped->second.moduleIndex];
        const auto identity = image.rmodTypeTemplates[stamped->second.templateIndex].identityTypeIndex;
        classArgs = stamped->second.typeArgs;
        for (const auto& row : image.rmodGenericDispatch) {
          if (row.classTypeIndex == identity)
            return std::pair{stamped->second.moduleIndex, &row};
        }
        return std::nullopt;
      }
      classArgs.clear();
      if (const auto closed = closedGenericRows.find(classTypeId); closed != closedGenericRows.end())
        return std::pair{closed->second.first, &images[closed->second.first].rmodGenericDispatch[closed->second.second]};
      return std::nullopt;
    };
    // The implementation of generic slot `slot` for a class: its own template, or its base's.
    auto bindingOf = [&](uint32_t classTypeId, uint32_t slot) -> std::optional<Binding> {
      auto current = classTypeId;
      for (std::size_t depth = 0; depth <= out.classVtables.size(); ++depth) {
        ResolvedTypeArguments classArgs;
        const auto row = rowOf(current, classArgs);
        if (!row || slot >= row->second->slots.size()) {
          setError(outError, "vm.load: Class has no binding for its generic slot");
          return std::nullopt;
        }
        const auto& entry = row->second->slots[slot];
        if (entry.kind == RmodGenericSlotKind::Template) {
          const auto& image = images[row->first];
          const auto& templ = image.rmodTemplates[entry.templateIndex];
          if (templ.identity.ownerKind != RmodFunctionOwnerKind::Type ||
              templ.identity.ownerTypeIndex != row->second->classTypeIndex ||
              templ.identity.declarationKind != RmodSymbolDeclarationKind::InstanceMethod ||
              templ.identity.declaredGenericArity == 0) {
            setError(outError, "vm.load: generic slot template is not a method of its class with type parameters of its own");
            return std::nullopt;
          }
          return Binding{row->first, entry.templateIndex, std::move(classArgs)};
        }
        if (current >= out.classVtables.size() || out.classVtables[current].baseTypeId == 0) {
          setError(outError, "vm.load: Class Inherited generic slot has no base slot");
          return std::nullopt;
        }
        current = out.classVtables[current].baseTypeId;
      }
      setError(outError, "vm.load: Class base cycle");
      return std::nullopt;
    };
    auto derivesFrom = [&](uint32_t classTypeId, uint32_t ancestor) {
      auto current = classTypeId;
      for (std::size_t depth = 0; depth <= out.classVtables.size() && current != 0; ++depth) {
        if (current == ancestor)
          return true;
        if (current >= out.classVtables.size())
          return false;
        const auto next = out.classVtables[current].baseTypeId;
        if (next == current)
          return false;
        current = next;
      }
      return false;
    };
    // A template's signature at its arguments, to runtime ids.
    auto signatureAt = [&](std::size_t moduleIndex, std::size_t templateIndex, const ResolvedTypeArguments& args,
                           RmodTypeInstantiationTransaction& typeTransaction,
                           InstantiationTransaction& callableTransaction) -> std::optional<RuntimeDispatchSignature> {
      const auto& templ = images[moduleIndex].rmodTemplates[templateIndex];
      RuntimeDispatchSignature signature;
      for (const auto& parameter : templ.signature.parameters) {
        const auto type = resolveRmodRuntimeType(moduleIndex, parameter.type, templ.genericParameters, args,
            typeTransaction, callableTransaction, 0, "generic slot signature");
        if (!type)
          return std::nullopt;
        signature.parameterTypeIds.push_back(*type);
        signature.parameterNullabilities.push_back(resolvedNullability(parameter.type, templ.genericParameters, args));
        signature.parameterPassings.push_back(parameter.passing);
        signature.parameterMutabilities.push_back(parameter.mutability);
      }
      const auto result = resolveRmodRuntimeType(moduleIndex, templ.signature.returnType, templ.genericParameters, args,
          typeTransaction, callableTransaction, 0, "generic slot signature");
      if (!result)
        return std::nullopt;
      signature.returnTypeId = *result;
      signature.returnNullability = resolvedNullability(templ.signature.returnType, templ.genericParameters, args);
      return signature;
    };
    std::size_t resolved = 0;
    bool changed = true;
    while (changed) {
      changed = false;
      for (std::size_t site = 0; site < out.genericVirtualSites.size(); ++site) {
        for (uint32_t classTypeId = 1; classTypeId < out.classVtables.size(); ++classTypeId) {
          if (runtimeTypeKind(out, classTypeId) != RuntimeTypeKind::Class ||
              !derivesFrom(classTypeId, out.genericVirtualSites[site].dispatchTypeId) ||
              findGenericVirtualTarget(out.genericVirtualSites[site], classTypeId) != nullptr) {
            continue;
          }
          if (++resolved > instantiationLimits.maximumNewKeys) {
            return setError(outError, "vm.load: generic virtual dispatch budget exhausted");
          }
          const auto binding = bindingOf(classTypeId, out.genericVirtualSites[site].slot);
          if (!binding)
            return false;
          if (binding->moduleIndex > std::numeric_limits<uint16_t>::max())
            return setError(outError, "vm.load: generic slot implementation is out of range");
          auto args = binding->classArgs;
          const auto origin = rmodGenericSiteOrigins[site];
          const auto ownArity = out.genericVirtualSites[site].methodTypeArgs.size();
          args.insert(args.end(), origin.typeArgs.end() - ownArity, origin.typeArgs.end());
          const auto& implementation = images[binding->moduleIndex].rmodTemplates[binding->templateIndex];
          if (implementation.genericParameters.size() != args.size()) {
            return setError(outError, "vm.load: generic slot implementation has another arity");
          }
          auto typeTransaction = beginRmodTypeTransaction();
          auto callableTransaction = beginRmodCallableTransaction();
          RequestChainScope scope(callableTransaction.requestChain,
              "generic-virtual-site[" + std::to_string(site) + ",class=" + std::to_string(classTypeId) + "]");
          const auto function = instantiateRmodTemplate(binding->moduleIndex, binding->templateIndex, args,
              typeTransaction, callableTransaction, 0);
          if (!function) {
            rollBackStamp(typeTransaction, callableTransaction);
            return false;
          }
          const auto expected = signatureAt(origin.moduleIndex, origin.templateIndex, origin.typeArgs,
              typeTransaction, callableTransaction);
          const auto actual = signatureAt(binding->moduleIndex, binding->templateIndex, args,
              typeTransaction, callableTransaction);
          if (!expected || !actual || *expected != *actual) {
            rollBackStamp(typeTransaction, callableTransaction);
            if (!expected || !actual)
              return false;
            return setError(outError, "vm.load: generic slot implementation does not match its slot's signature");
          }
          out.genericVirtualSites[site].signature = *expected;
          for (const auto& created : callableTransaction.entries)
            rmodInstantiationStates[created.moduleIndex].cache.at(created.key).status = InstantiationStatus::Ready;
          for (const auto& key : typeTransaction.cacheKeys)
            rmodTypeInstantiationCache.at(key).status = InstantiationStatus::Ready;
          auto& targets = out.genericVirtualSites[site].targets;
          const std::pair<uint32_t, FuncRef> entry{
              classTypeId, FuncRef{static_cast<uint16_t>(binding->moduleIndex), *function}};
          targets.insert(std::lower_bound(targets.begin(), targets.end(), entry,
                             [](const auto& left, const auto& right) { return left.first < right.first; }),
                         entry);
          changed = true;
        }
      }
    }
  }

  // spec: VM-LOAD-015(2), VM-LOAD-015(3) — once dispatch is complete, every
  // interface call site is held to its interface.
  if (!checkInterfaceCallSites(images, out, outError))
    return false;

  if (!buildRuntimeTypeMetadata(images, out, outError))
    return false;

  // spec: RMOD-SECTIONS-010(3)
  for (size_t index = 0; index < out.tokens.size(); ++index) {
    const auto& token = out.tokens[index];
    if (token.kind != RmodTokenKind::Provision)
      continue;
    const auto& image = images[out.tokenDefModules[index]];
    const auto kind = runtimeTypeKind(out, token.serviceTypeId);
    if (kind == RuntimeTypeKind::Interface)
      continue;
    // A private interface with no implementations need not appear in
    // dispatch or exports. It can only identify an empty provider list.
    const auto local = index - image.tokens.front().globalIndex;
    if (local >= image.rmodTokens.size() || image.rmodTokens[local].serviceType.typeIndex >= image.rmodTypes.size())
      return setError(outError, "vm.load: missing provision type evidence");
    const auto& declared = image.rmodTypes[image.rmodTokens[local].serviceType.typeIndex];
    if (kind == RuntimeTypeKind::Reference && !out.providers.contains(static_cast<uint32_t>(index)) &&
        declared.kind == RmodTypeKind::Nominal && declared.moduleIdentitySid < image.stringPool.size() &&
        image.stringPool[declared.moduleIdentitySid] == image.stringPool[image.moduleNameSid])
      continue;
    identify(image);
    setLoadDetails(details, "provision-invalid");
    return fileError("vm.load: provision-invalid: token requires a nominal interface in '" +
        image.stringPool[image.moduleNameSid] + "'" + moduleOriginSuffix(image.origin));
  }

  // spec: VM-VER-014(1), VM-VER-016(1),
  // VM-VER-017(1) — once runtime types and class chains
  // are complete, every register move, field access, return and call result
  // is held to its slots' exact types.
  if (!checkRegisterMoves(images, out, outError))
    return false;
  // spec: VM-VAL-009,
  // VM-EXEC-017 — what the run-time storage and
  // closure checks read.
  // spec: VM-LOAD-016(2). Only reindex after all generic and
  // inherited tables agree. The method ranges themselves never move.
  for (auto& dispatch : out.classVtables) {
    auto& rows = dispatch.itableOffsets;
    if (rows.size() <= 1)
      continue;
    chargeLoaderWork(providerSortWork(rows.size()));
    std::sort(rows.begin(), rows.end(), [](const ItableEntry& a, const ItableEntry& b) {
      return a.ifaceTypeId < b.ifaceTypeId;
    });
    for (std::size_t i = 1; i < rows.size(); ++i)
      if (rows[i - 1].ifaceTypeId == rows[i].ifaceTypeId) {
        return setError(outError, "vm.load: duplicate interface witness");
      }
  }
  prepareRunTimeSlotChecks(images, out);
  for (auto& image : images)
    for (auto& function : image.functions) {
      function.interfaceCallChecks.clear();
      function.interfaceCallChecks.shrink_to_fit();
    }
  for (auto& site : out.genericVirtualSites)
    site.signature = {};

  // spec: VM-LOAD-017 — module-scoped error codes, once every
  // type is linked and every template body stamped.
  if (!linkErrorCodes(images, out, outError))
    return false;

  // spec: VM-LOAD-018 — the program's initialization
  // order, once every type is linked.
  if (!linkModuleInitialization(images, out, outError))
    return false;

  out.ifaceBoxLayout.isValid = true;
  out.ifaceBoxLayout.headerSlots = VmModule::kObjectHeaderSlots;
  out.ifaceBoxLayout.fieldCount = 2;
  out.ifaceBoxLayout.fieldIsRef = {1, 0};

  out.boxLayout.isValid = true;
  out.boxLayout.headerSlots = VmModule::kObjectHeaderSlots;
  out.boxLayout.fieldCount = 3;
  out.boxLayout.fieldIsRef = {0, 0, 0};

  out.resultLayout.isValid = true;
  out.resultLayout.headerSlots = VmModule::kObjectHeaderSlots;
  out.resultLayout.fieldCount = 5;
  out.resultLayout.fieldIsRef = {0, 0, 0, 0, 0};

  return true;
} catch (const LoaderWorkLimit&) {
  return setError(outError, "vm.load: loader work budget exhausted");
}

} // namespace caldril::vm
