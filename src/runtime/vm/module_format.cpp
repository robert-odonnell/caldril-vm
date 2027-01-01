// RMOD v10 reader implementation.
#include <bit>

#include "runtime/vm/module_format.h"
#include <set>
#include <tuple>
#include "runtime/vm/leb128.h"
#include "runtime/vm/shape_identity.h"
#include "runtime/vm/bytecode_reader.h"
#include "runtime/vm/closure_call_sites.h"
#include "runtime/vm/intrinsic_abi.h"
#include "runtime/vm/verifier.h"
#include "runtime/vm/vm_decode.h"
#include "runtime/vm/rmod_type_operands.h"
#include "runtime/vm/load_details.h"
#include "common/base/trap_code.h"
#include "common/source/source_manager.h"

#include <algorithm>
#include <limits>
#include <map>
#include <queue>
#include <set>
#include <tuple>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace caldril::vm {

namespace {

// Helper to set error and return false
bool setError(std::string* error, const std::string& msg) {
  if (error)
    *error = msg;
  return false;
}

constexpr uint64_t kFileHeaderSize = 16;
constexpr uint64_t kSectionDirectoryEntrySize = 12;
constexpr uint16_t kRmodIdentitySchemaVersion = 1;
// TYPES schema 2 admits the contract identities Union and StringChoice;
// schema 1 is the same table without them.
constexpr uint16_t kRmodContractIdentitySchemaVersion = 2;
constexpr uint16_t kRmodFunctionSchemaVersion = 3;
constexpr uint16_t kRmodTemplateSchemaVersion = 2;
constexpr uint16_t kRmodExportsSchemaVersion = 2;
constexpr uint16_t kRmodExportsDefaultsSchemaVersion = 3;
// Schema 3 followed by the shape-obligation table.
constexpr uint16_t kRmodExportsObligationsSchemaVersion = 4;
constexpr uint16_t kRmodReExportSchemaVersion = 5;
constexpr unsigned kMaxReExportProviderDepth = 8;

size_t rmodPhysicalArgumentCount(
    const RmodFunctionIdentity& identity,
    size_t namedParameterCount) {
  return namedParameterCount +
      (identity.declarationKind == RmodSymbolDeclarationKind::InstanceMethod ||
       identity.declarationKind == RmodSymbolDeclarationKind::Constructor
          ? 1
          : 0);
}

bool isRmodCallableDeclaration(RmodSymbolDeclarationKind kind) {
  return kind == RmodSymbolDeclarationKind::FreeFunction ||
      kind == RmodSymbolDeclarationKind::StaticMethod ||
      kind == RmodSymbolDeclarationKind::InstanceMethod ||
      kind == RmodSymbolDeclarationKind::Constructor;
}

// A code operand's shape (VM-TRAP-016(1)): a
// catalogue code 1..30, or 0x8000 + an ERROR_CODES index, whose range is
// checked once ERROR_CODES is read. 0, ProgramCode (31) and 32..0x7FFF are
// never operands.
bool isRmodCodeOperandShape(uint16_t operand) {
  return (operand != 0 && operand <= static_cast<uint16_t>(kLastTrapCode)) ||
      operand >= kFirstProgramCodeOperand;
}

bool isRmodSectionKind(uint32_t kind) {
  switch (static_cast<SectionKind>(kind)) {
    case SectionKind::STRINGS:
    case SectionKind::TYPES:
    case SectionKind::CODE:
    case SectionKind::FUNCTIONS:
    case SectionKind::RUNTIME:
    case SectionKind::EXPORTS:
    case SectionKind::TEMPLATES:
    case SectionKind::INSTANTIATIONS:
    case SectionKind::CLASSES:
    case SectionKind::VTABLES:
    case SectionKind::ITABLES:
    case SectionKind::IMPORTS:
    case SectionKind::TOKENS:
    case SectionKind::CLOSURES:
    case SectionKind::MODULE_REFERENCES:
    case SectionKind::NATIVE_TYPES:
    case SectionKind::ERROR_CODES:
    case SectionKind::GENERIC_DISPATCH:
    case SectionKind::MODULE_INIT:
    case SectionKind::SITES:
    case SectionKind::ORIGINS:
    case SectionKind::PROVISIONS:
    case SectionKind::DECLARATIONS:
    case SectionKind::EXPORT_CONFORMANCE:
    case SectionKind::DEPENDENCY_DIGESTS:
      return true;
    case SectionKind::CONSTS:
    case SectionKind::DEBUG:
    case SectionKind::INTERFACES:
    case SectionKind::GLOBALS:
    case SectionKind::SIGNATURES:
    case SectionKind::MODULE_INTERFACE:
    case SectionKind::CUSTOM_SECTIONS:
    case SectionKind::EXTENSIONS:
    case SectionKind::SOURCE_ENTRIES:
      return false;
  }

  return false;
}

bool isReservedSectionKind(uint32_t kind) {
  switch (static_cast<SectionKind>(kind)) {
    case SectionKind::CONSTS:
    case SectionKind::DEBUG:
    case SectionKind::INTERFACES:
    case SectionKind::GLOBALS:
    case SectionKind::SIGNATURES:
    case SectionKind::MODULE_INTERFACE:
      return true;
    default:
      return false;
  }
}

bool rangesOverlap(uint64_t firstOffset,
                   uint64_t firstSize,
                   uint64_t secondOffset,
                   uint64_t secondSize) {
  if (firstSize == 0 || secondSize == 0)
    return false;

  return firstOffset < secondOffset + secondSize &&
      secondOffset < firstOffset + firstSize;
}

// spec: RMOD-ENVELOPE-001(1)
bool readAndValidateSectionDirectory(
    const std::vector<uint8_t>& data,
    const FileHeader& header,
    std::unordered_map<SectionKind, SectionDirEntry>& sectionMap,
    std::string* error) {
  if (header.sectionCount > kMaxModuleSectionCount)
    return setError(error, "section count exceeds RMOD v10 limit");

  if (header.dirOffset < kFileHeaderSize)
    return setError(error, "section directory overlaps file header");

  const uint64_t directorySize =
      static_cast<uint64_t>(header.sectionCount) * kSectionDirectoryEntrySize;
  const uint64_t directoryEnd = static_cast<uint64_t>(header.dirOffset) + directorySize;
  if (directoryEnd > data.size() || directoryEnd > std::numeric_limits<uint32_t>::max())
    return setError(error, "section directory exceeds file bounds");

  std::vector<SectionDirEntry> directory;
  directory.reserve(header.sectionCount);

  uint32_t pc = header.dirOffset;
  for (uint32_t i = 0; i < header.sectionCount; ++i) {
    uint32_t kindRaw = 0;
    if (!readU32(data, pc, kindRaw))
      return setError(error, "failed to read section kind");
    // RMOD-ENVELOPE-001: a retired kind keeps its number and is never read.
    if (kindRaw == static_cast<uint32_t>(SectionKind::CUSTOM_SECTIONS))
      return setError(error, "RMOD v10 section CUSTOM_SECTIONS (25) is retired");
    if (kindRaw == static_cast<uint32_t>(SectionKind::EXTENSIONS))
      return setError(error, "RMOD v10 section EXTENSIONS (26) is retired");
    if (kindRaw == static_cast<uint32_t>(SectionKind::SOURCE_ENTRIES))
      return setError(error, "RMOD v10 section SOURCE_ENTRIES (27) is retired");
    if (isReservedSectionKind(kindRaw))
      return setError(error, "reserved RMOD v10 section kind must not be used");
    if (!isRmodSectionKind(kindRaw))
      return setError(error, "unknown RMOD v10 section kind");

    SectionDirEntry entry;
    entry.kind = static_cast<SectionKind>(kindRaw);
    if (!readU32(data, pc, entry.offset))
      return setError(error, "failed to read section offset");
    if (!readU32(data, pc, entry.size))
      return setError(error, "failed to read section size");

    if (sectionMap.find(entry.kind) != sectionMap.end())
      return setError(error, "duplicate RMOD v10 section kind");

    const uint64_t payloadEnd =
        static_cast<uint64_t>(entry.offset) + static_cast<uint64_t>(entry.size);
    if (payloadEnd > std::numeric_limits<uint32_t>::max())
      return setError(error, "section payload offset and size overflow");
    if (payloadEnd > data.size())
      return setError(error, "section payload exceeds file bounds");

    if (rangesOverlap(entry.offset, entry.size, 0, kFileHeaderSize))
      return setError(error, "section payload overlaps file header");
    if (rangesOverlap(entry.offset, entry.size, header.dirOffset, directorySize))
      return setError(error, "section payload overlaps section directory");

    for (const auto& previous : directory) {
      if (rangesOverlap(entry.offset, entry.size, previous.offset, previous.size))
        return setError(error, "section payloads overlap");
    }

    directory.push_back(entry);
    sectionMap.emplace(entry.kind, entry);
  }

  if (sectionMap.find(SectionKind::STRINGS) == sectionMap.end())
    return setError(error, "required STRINGS section is missing");
  if (sectionMap.find(SectionKind::MODULE_REFERENCES) == sectionMap.end())
    return setError(error, "required MODULE_REFERENCES section is missing");
  if (sectionMap.find(SectionKind::TYPES) == sectionMap.end())
    return setError(error, "required TYPES section is missing");
  if (sectionMap.find(SectionKind::RUNTIME) == sectionMap.end())
    return setError(error, "required RUNTIME section is missing");
  if (sectionMap.find(SectionKind::FUNCTIONS) == sectionMap.end())
    return setError(error, "required FUNCTIONS section is missing");

  if (header.dirOffset != kFileHeaderSize)
    return setError(error, "section directory must immediately follow the header");
  uint64_t nextOffset = directoryEnd;
  uint32_t previousKind = 0;
  for (const auto& entry : directory) {
    const auto kind = static_cast<uint32_t>(entry.kind);
    if (kind <= previousKind || entry.offset != nextOffset)
      return setError(error, "section directory must have increasing kinds and contiguous payloads");
    previousKind = kind;
    nextOffset += entry.size;
  }
  if (nextOffset != data.size())
    return setError(error, "trailing bytes after section payloads");
  return true;
}

class SectionCursor {
 public:
  SectionCursor(const std::vector<uint8_t>& data, const SectionDirEntry& section)
      : data_(data), pc_(section.offset), end_(static_cast<uint64_t>(section.offset) + section.size) {}

  uint64_t remaining() const { return end_ - pc_; }
  bool atEnd() const { return pc_ == end_; }

  bool readU8(uint8_t& value) {
    if (remaining() < 1)
      return false;
    value = data_[pc_++];
    return true;
  }

  bool readU16(uint16_t& value) {
    if (remaining() < 2)
      return false;
    value = static_cast<uint16_t>(data_[pc_]) |
        static_cast<uint16_t>(static_cast<uint16_t>(data_[pc_ + 1]) << 8);
    pc_ += 2;
    return true;
  }

  // RMOD-ENVELOPE-002. Only FUNCTIONS and callable template bodies use varu32.
  bool compact = false;

  bool readU32(uint32_t& value) {
    if (compact) {
      uint64_t number = 0;
      if (!readVarU(number) || number > std::numeric_limits<uint32_t>::max())
        return false;
      value = static_cast<uint32_t>(number);
      return true;
    }
    if (remaining() < 4)
      return false;
    value = static_cast<uint32_t>(data_[pc_]) |
        (static_cast<uint32_t>(data_[pc_ + 1]) << 8) |
        (static_cast<uint32_t>(data_[pc_ + 2]) << 16) |
        (static_cast<uint32_t>(data_[pc_ + 3]) << 24);
    pc_ += 4;
    return true;
  }

  bool readU64(uint64_t& value) {
    if (remaining() < 8)
      return false;
    value = static_cast<uint64_t>(data_[pc_]) |
        (static_cast<uint64_t>(data_[pc_ + 1]) << 8) |
        (static_cast<uint64_t>(data_[pc_ + 2]) << 16) |
        (static_cast<uint64_t>(data_[pc_ + 3]) << 24) |
        (static_cast<uint64_t>(data_[pc_ + 4]) << 32) |
        (static_cast<uint64_t>(data_[pc_ + 5]) << 40) |
        (static_cast<uint64_t>(data_[pc_ + 6]) << 48) |
        (static_cast<uint64_t>(data_[pc_ + 7]) << 56);
    pc_ += 8;
    return true;
  }

  // spec: RMOD-ENVELOPE-002(2)
  bool readVarU(uint64_t& value) {
    value = 0;
    uint32_t shift = 0;
    uint32_t byteCount = 0;
    uint8_t next = 0;
    do {
      if (!readU8(next))
        return false;
      ++byteCount;
      if (byteCount == 10 && (next & 0x7Eu) != 0)
        return false;
      value |= static_cast<uint64_t>(next & 0x7Fu) << shift;
      if ((next & 0x80u) == 0)
        break;
      if (byteCount == 10)
        return false;
      shift += 7;
    } while (true);

    // Rmod-profile varu values use their shortest representation.
    return byteCount == 1 || (next & 0x7Fu) != 0;
  }

  bool readString(uint64_t length, std::string& value) {
    if (length > remaining() || length > std::numeric_limits<size_t>::max())
      return false;
    const auto size = static_cast<size_t>(length);
    const auto begin = data_.begin() + static_cast<ptrdiff_t>(pc_);
    value.assign(begin, begin + static_cast<ptrdiff_t>(size));
    pc_ += length;
    return true;
  }

  bool readBytes(uint64_t length, std::vector<uint8_t>& value) {
    if (length > remaining() || length > std::numeric_limits<size_t>::max())
      return false;
    const auto size = static_cast<size_t>(length);
    const auto begin = data_.begin() + static_cast<ptrdiff_t>(pc_);
    value.assign(begin, begin + static_cast<ptrdiff_t>(size));
    pc_ += length;
    return true;
  }

 private:
  const std::vector<uint8_t>& data_;
  uint64_t pc_;
  uint64_t end_;
};

// spec: CONTRACT-DISCIPLINE-003(2)
bool readRmodSchemaVersion(SectionCursor& cursor,
                                std::string_view sectionName,
                                std::string* error) {
  uint16_t version = 0;
  if (!cursor.readU16(version))
    return setError(error, std::string(sectionName) + " payload is missing its schema version");
  if (version != kRmodIdentitySchemaVersion)
    return setError(error, std::string(sectionName) + " payload schema version is unsupported");
  return true;
}

bool isValidUtf8(std::string_view value) {
  size_t index = 0;
  while (index < value.size()) {
    const auto first = static_cast<uint8_t>(value[index]);
    if (first <= 0x7Fu) {
      ++index;
      continue;
    }

    uint32_t codePoint = 0;
    size_t continuationCount = 0;
    if (first >= 0xC2u && first <= 0xDFu) {
      codePoint = first & 0x1Fu;
      continuationCount = 1;
    } else if (first >= 0xE0u && first <= 0xEFu) {
      codePoint = first & 0x0Fu;
      continuationCount = 2;
    } else if (first >= 0xF0u && first <= 0xF4u) {
      codePoint = first & 0x07u;
      continuationCount = 3;
    } else {
      return false;
    }

    if (continuationCount > value.size() - index - 1)
      return false;
    for (size_t continuation = 0; continuation < continuationCount; ++continuation) {
      const auto next = static_cast<uint8_t>(value[index + continuation + 1]);
      if ((next & 0xC0u) != 0x80u)
        return false;
      codePoint = (codePoint << 6) | (next & 0x3Fu);
    }

    if ((continuationCount == 2 && codePoint < 0x800u) ||
        (continuationCount == 3 && codePoint < 0x10000u) ||
        (codePoint >= 0xD800u && codePoint <= 0xDFFFu) || codePoint > 0x10FFFFu) {
      return false;
    }
    index += continuationCount + 1;
  }
  return true;
}

// RMOD-SECTIONS-001: STRINGS begins with its count, without a schema prefix.
bool readRmodStrings(const std::vector<uint8_t>& data,
                          const SectionDirEntry& section,
                          ModuleImage& out,
                          std::string* error) {
  SectionCursor cursor(data, section);
  uint64_t count = 0;
  if (!cursor.readVarU(count))
    return setError(error, "failed to read string count");
  if (count > cursor.remaining() || count > std::numeric_limits<size_t>::max())
    return setError(error, "string count cannot fit in STRINGS");

  out.stringPool.resize(static_cast<size_t>(count));
  for (size_t index = 0; index < out.stringPool.size(); ++index) {
    uint64_t length = 0;
    if (!cursor.readVarU(length) || !cursor.readString(length, out.stringPool[index]))
      return setError(error, "string exceeds STRINGS bounds");
    if (!isValidUtf8(out.stringPool[index]))
      return setError(error, "STRINGS entry is not valid UTF-8");
  }
  if (!cursor.atEnd())
    return setError(error, "STRINGS contains trailing payload bytes");
  return true;
}

bool readRmodModuleReferences(const std::vector<uint8_t>& data,
                                   const SectionDirEntry& section,
                                   ModuleImage& out,
                                   std::string* error) {
  SectionCursor cursor(data, section);
  if (!readRmodSchemaVersion(cursor, "MODULE_REFERENCES", error))
    return false;

  uint64_t count = 0;
  if (!cursor.readVarU(count))
    return setError(error, "failed to read module reference count");
  if (count > cursor.remaining() / 8 || count > std::numeric_limits<size_t>::max())
    return setError(error, "module reference count cannot fit in the section");

  out.rmodModuleReferences.resize(static_cast<size_t>(count));
  out.moduleReferenceNameSids.resize(static_cast<size_t>(count));
  for (size_t index = 0; index < out.rmodModuleReferences.size(); ++index) {
    auto& reference = out.rmodModuleReferences[index];
    if (!cursor.readU32(reference.ordinal) || !cursor.readU32(reference.identitySid))
      return setError(error, "failed to read module reference");
    if (reference.ordinal != index)
      return setError(error, "module reference ordinals are not contiguous");
    if (reference.identitySid >= out.stringPool.size() || out.stringPool[reference.identitySid].empty())
      return setError(error, "module reference identity SID is invalid");
    out.moduleReferenceNameSids[index] = reference.identitySid;
  }
  if (!cursor.atEnd())
    return setError(error, "MODULE_REFERENCES contains trailing payload bytes");
  return true;
}

bool readRmodClosedTypeUse(SectionCursor& cursor,
                                RmodClosedTypeUse& out,
                                std::string* error) {
  uint8_t nullability = 0;
  if (!cursor.readU32(out.typeIndex) || !cursor.readU8(nullability))
    return setError(error, "failed to read closed type use");
  if (nullability > static_cast<uint8_t>(RmodNullability::Nullable))
    return setError(error, "type use has invalid nullability");
  out.nullability = static_cast<RmodNullability>(nullability);
  return true;
}

template <typename Callback>
void forEachRmodDependency(const RmodTypeRecord& type, Callback callback) {
  switch (type.kind) {
    case RmodTypeKind::BuiltIn:
    case RmodTypeKind::Nominal:
      return;
    case RmodTypeKind::Constructed:
      callback(type.definitionTypeIndex);
      for (const auto& argument : type.arguments)
        callback(argument.typeIndex);
      return;
    case RmodTypeKind::Array:
      callback(type.element.typeIndex);
      return;
    case RmodTypeKind::Function:
      callback(type.returnType.typeIndex);
      for (const auto& parameter : type.parameters)
        callback(parameter.type.typeIndex);
      return;
    case RmodTypeKind::Union:
      for (const auto& member : type.members)
        callback(member.typeIndex);
      return;
    case RmodTypeKind::StringChoice:
      return;
    case RmodTypeKind::Tuple:
      for (const auto& element : type.elements)
        callback(element.typeIndex);
      return;
    case RmodTypeKind::Shape:
      for (const auto& member : type.shapeMembers) {
        callback(member.type.typeIndex);
        for (const auto& parameter : member.parameters)
          callback(parameter.typeIndex);
      }
      return;
    case RmodTypeKind::ShapeRecursion:
      return;
  }
}

// A shape member type holds a value; `void` is valid only
// as a method's result.
bool rmodShapeUseIsValid(const ModuleImage& out, const RmodClosedTypeUse& use, bool isResult) {
  const auto& type = out.rmodTypes[use.typeIndex];
  if (type.kind != RmodTypeKind::BuiltIn)
    return true;
  switch (type.builtInKind) {
    case RmodBuiltInType::Never:
    case RmodBuiltInType::Handle:
    case RmodBuiltInType::RuntimeTypeId:
      return false;
    case RmodBuiltInType::Void:
      return isResult;
    default:
      return true;
  }
}

// The carrier of a shape member type (RMOD-IDENTITY-005(2)), as shapeCarrier
// has it: a non-nullable built-in scalar or string, or a non-nullable string
// choice, is its own; everything else is nullable object.
bool rmodShapeUseNeedsObjectCarrier(const ModuleImage& out, const RmodClosedTypeUse& use) {
  const auto& type = out.rmodTypes[use.typeIndex];
  if (use.nullability == RmodNullability::Nullable)
    return true;
  if (type.kind == RmodTypeKind::StringChoice)
    return false;
  if (type.kind != RmodTypeKind::BuiltIn)
    return true;
  switch (type.builtInKind) {
    case RmodBuiltInType::Boolean:
    case RmodBuiltInType::Int32:
    case RmodBuiltInType::UInt8:
    case RmodBuiltInType::Float32:
    case RmodBuiltInType::Int64:
    case RmodBuiltInType::Float64:
    case RmodBuiltInType::String:
    case RmodBuiltInType::Void:
      return false;
    default:
      return true;
  }
}

// The built-ins TYPES lists, found once for the table: a shape asks for up to
// three of them, and a scan of the whole table for each shape would make
// validation quadratic in the size of TYPES.
struct RmodListedBuiltIns {
  bool object = false;
  bool voidType = false;
  bool boolean = false;
};

RmodListedBuiltIns rmodListedBuiltIns(const ModuleImage& out) {
  RmodListedBuiltIns listed;
  for (const auto& candidate : out.rmodTypes) {
    if (candidate.kind != RmodTypeKind::BuiltIn)
      continue;
    listed.object = listed.object || candidate.builtInKind == RmodBuiltInType::Object;
    listed.voidType = listed.voidType || candidate.builtInKind == RmodBuiltInType::Void;
    listed.boolean = listed.boolean || candidate.builtInKind == RmodBuiltInType::Boolean;
  }
  return listed;
}

bool validateRmodShape(const ModuleImage& out, const RmodTypeRecord& type,
                       const RmodListedBuiltIns& listed, std::string* error) {
  if (type.shapeMembers.empty())
    return setError(error, "shape has no members");
  uint64_t slots = 0;
  bool needsObject = false;
  bool needsVoid = false;
  bool needsBool = false;
  for (std::size_t index = 0; index < type.shapeMembers.size(); ++index) {
    const auto& member = type.shapeMembers[index];
    if (shapeKeyText(out, member).empty())
      return setError(error, "shape member name is invalid");
    // RMOD-IDENTITY-005(1). Kind 2 orders by numeric id, the other domains by UTF-8.
    if (index != 0) {
      const auto& previous = type.shapeMembers[index - 1];
      if (previous.keyKind > member.keyKind ||
          (previous.keyKind == member.keyKind && (member.keyKind == MemberKeyKind::WellKnownSymbol
              ? previous.nameSid >= member.nameSid : shapeKeyText(out, previous) >= shapeKeyText(out, member))))
        return setError(error, "shape members are not distinct and ordered");
    }
    if ((member.flags & ~(kRmodShapeOptional | kRmodShapeReadonly)) != 0)
      return setError(error, "shape member flags are invalid");
    const bool isMethod = member.kind == RmodShapeMemberKind::Method;
    const bool optional = (member.flags & kRmodShapeOptional) != 0;
    if (isMethod && (member.flags & kRmodShapeReadonly) != 0)
      return setError(error, "shape method cannot be readonly");
    if (!isMethod && !member.parameters.empty())
      return setError(error, "shape property has parameters");
    if (!rmodShapeUseIsValid(out, member.type, isMethod))
      return setError(error, "shape member type holds no value");
    for (const auto& parameter : member.parameters) {
      if (!rmodShapeUseIsValid(out, parameter, false))
        return setError(error, "shape member type holds no value");
      needsObject |= rmodShapeUseNeedsObjectCarrier(out, parameter);
    }
    if (isMethod) {
      needsObject |= rmodShapeUseNeedsObjectCarrier(out, member.type);
      needsBool |= optional;
      slots += optional ? 2 : 1;
    } else {
      needsObject |= optional || rmodShapeUseNeedsObjectCarrier(out, member.type);
      needsVoid = true;
      slots += 2;
    }
  }
  if (slots > std::numeric_limits<uint16_t>::max())
    return setError(error, "shape has more slots than an interface table holds");
  // The derived slot contract names its carriers' runtime types, so the
  // module lists the built-ins it needs: `object` for an object carrier,
  // `void` for a property's setter, `bool` for an optional method's `has`.
  if ((needsObject && !listed.object) || (needsVoid && !listed.voidType) ||
      (needsBool && !listed.boolean))
    return setError(error, "shape needs a carrier that TYPES does not list");
  return true;
}

// spec: RMOD-IDENTITY-002(1), RMOD-IDENTITY-002(2)
bool validateRmodTypes(ModuleImage& out, std::string* error) {
  const auto typeCount = out.rmodTypes.size();
  const auto listedBuiltIns = rmodListedBuiltIns(out);
  std::vector<size_t> incoming(typeCount, 0);
  for (const auto& type : out.rmodTypes) {
    bool valid = true;
    forEachRmodDependency(type, [&](uint32_t dependency) {
      if (dependency >= typeCount) {
        valid = false;
        return;
      }
      if (incoming[dependency] == std::numeric_limits<size_t>::max()) {
        valid = false;
        return;
      }
      ++incoming[dependency];
    });
    if (!valid)
      return setError(error, "TYPES component index is out of range");

    if (type.kind == RmodTypeKind::Nominal) {
      if (type.moduleIdentitySid >= out.stringPool.size() ||
          out.stringPool[type.moduleIdentitySid].empty() ||
          type.nameSid >= out.stringPool.size() || out.stringPool[type.nameSid].empty()) {
        return setError(error, "nominal type identity SID is invalid");
      }
      for (const auto sid : type.namespacePath) {
        if (sid >= out.stringPool.size())
          return setError(error, "nominal namespace SID is out of range");
      }
    }
    if (type.kind == RmodTypeKind::StringChoice) {
      if (type.choiceSids.empty())
        return setError(error, "string choice has no values");
      for (size_t index = 0; index < type.choiceSids.size(); ++index) {
        if (type.choiceSids[index] >= out.stringPool.size())
          return setError(error, "string choice value SID is out of range");
        // Distinct and ascending by ordinal UTF-8 text: one spelling per set.
        if (index != 0 &&
            !(out.stringPool[type.choiceSids[index - 1]] <
              out.stringPool[type.choiceSids[index]])) {
          return setError(error, "string choice values are not distinct and ordered");
        }
      }
    }
    if (type.kind == RmodTypeKind::Tuple) {
      if (type.elements.empty())
        return setError(error, "tuple has no elements");
      for (const auto& element : type.elements) {
        const auto& elementType = out.rmodTypes[element.typeIndex];
        if (elementType.kind == RmodTypeKind::BuiltIn &&
            (elementType.builtInKind == RmodBuiltInType::Void ||
             elementType.builtInKind == RmodBuiltInType::Never)) {
          return setError(error, "tuple element holds no value");
        }
      }
    }
    if (type.kind == RmodTypeKind::Shape && !validateRmodShape(out, type, listedBuiltIns, error))
      return false;
    if (type.kind == RmodTypeKind::Union) {
      if (type.members.size() < 2)
        return setError(error, "union has fewer than two members");
      size_t choices = 0;
      for (const auto& member : type.members) {
        if (member.nullability != RmodNullability::Oblivious)
          return setError(error, "union member carries its own nullability");
        const auto& memberType = out.rmodTypes[member.typeIndex];
        if (memberType.kind == RmodTypeKind::Union)
          return setError(error, "union member is itself a union");
        if (memberType.kind == RmodTypeKind::StringChoice && ++choices > 1)
          return setError(error, "union holds more than one string choice");
        if (memberType.kind == RmodTypeKind::BuiltIn &&
            (memberType.builtInKind == RmodBuiltInType::Void ||
             memberType.builtInKind == RmodBuiltInType::Never ||
             memberType.builtInKind == RmodBuiltInType::Object ||
             memberType.builtInKind == RmodBuiltInType::Handle ||
             memberType.builtInKind == RmodBuiltInType::RuntimeTypeId)) {
          return setError(error, "union member has no checked union representation");
        }
      }
    }
  }

  std::queue<size_t> ready;
  for (size_t index = 0; index < incoming.size(); ++index) {
    if (incoming[index] == 0)
      ready.push(index);
  }
  size_t visited = 0;
  std::vector<size_t> topologicalOrder;
  topologicalOrder.reserve(typeCount);
  while (!ready.empty()) {
    const auto index = ready.front();
    ready.pop();
    ++visited;
    topologicalOrder.push_back(index);
    forEachRmodDependency(out.rmodTypes[index], [&](uint32_t dependency) {
      auto& count = incoming[dependency];
      --count;
      if (count == 0)
        ready.push(dependency);
    });
  }
  if (visited != typeCount)
    return setError(error, "TYPES contains a cyclic identity graph");

  // Assign structural equivalence classes dependency-first. This rejects
  // duplicates even when they use distinct table indices or duplicate string
  // pool entries to spell the same identity.
  std::reverse(topologicalOrder.begin(), topologicalOrder.end());
  std::vector<uint32_t> equivalenceClass(typeCount, 0);
  std::unordered_map<std::string, uint32_t> classes;
  uint32_t nextClass = 0;
  // The same classes for each entry's runtime form, where a union is its
  // carrier `object` and a string choice its carrier `string`.
  std::vector<uint32_t> erasedClass(typeCount, 0);
  std::unordered_map<std::string, uint32_t> erasedClasses;

  const auto appendNumber = [](std::string& key, uint64_t value) {
    key.append(std::to_string(value));
    key.push_back(':');
  };
  const auto appendText = [&](std::string& key, const std::string& value) {
    appendNumber(key, value.size());
    key.append(value);
    key.push_back(':');
  };

  // One structural key per entry, spelled with its components' classes. In
  // the erased spelling a union is keyed as built-in `object` and a string
  // choice as built-in `string`, so an identity and its runtime form share
  // an erased class exactly when they share a runtime type.
  const auto structuralKey = [&](const RmodTypeRecord& type,
                                 const std::vector<uint32_t>& componentClass,
                                 bool erased) {
    auto kind = type.kind;
    auto builtIn = type.builtInKind;
    if (erased && (kind == RmodTypeKind::Union || kind == RmodTypeKind::Shape ||
                   kind == RmodTypeKind::ShapeRecursion)) {
      // A shape erases to `object` as a union does.
      kind = RmodTypeKind::BuiltIn;
      builtIn = RmodBuiltInType::Object;
    } else if (erased && kind == RmodTypeKind::StringChoice) {
      kind = RmodTypeKind::BuiltIn;
      builtIn = RmodBuiltInType::String;
    }
    std::string key;
    key.push_back(static_cast<char>('0' + static_cast<uint8_t>(kind)));
    key.push_back(':');
    switch (kind) {
      case RmodTypeKind::BuiltIn:
        appendNumber(key, static_cast<uint8_t>(builtIn));
        break;
      case RmodTypeKind::Nominal:
        appendText(key, out.stringPool[type.moduleIdentitySid]);
        appendNumber(key, type.namespacePath.size());
        for (const auto sid : type.namespacePath)
          appendText(key, out.stringPool[sid]);
        appendText(key, out.stringPool[type.nameSid]);
        appendNumber(key, type.genericArity);
        break;
      case RmodTypeKind::Constructed:
        appendNumber(key, componentClass[type.definitionTypeIndex]);
        appendNumber(key, type.arguments.size());
        for (const auto& argument : type.arguments) {
          appendNumber(key, componentClass[argument.typeIndex]);
          appendNumber(key, static_cast<uint8_t>(argument.nullability));
        }
        break;
      case RmodTypeKind::Array:
        appendNumber(key, componentClass[type.element.typeIndex]);
        appendNumber(key, static_cast<uint8_t>(type.element.nullability));
        break;
      case RmodTypeKind::Function:
        appendNumber(key, componentClass[type.returnType.typeIndex]);
        appendNumber(key, static_cast<uint8_t>(type.returnType.nullability));
        appendNumber(key, type.parameters.size());
        for (const auto& parameter : type.parameters) {
          appendNumber(key, componentClass[parameter.type.typeIndex]);
          appendNumber(key, static_cast<uint8_t>(parameter.type.nullability));
          appendNumber(key, static_cast<uint8_t>(parameter.passing));
          appendNumber(key, static_cast<uint8_t>(parameter.mutability));
        }
        break;
      case RmodTypeKind::Union:
        appendNumber(key, type.members.size());
        for (const auto& member : type.members) {
          appendNumber(key, componentClass[member.typeIndex]);
          appendNumber(key, static_cast<uint8_t>(member.nullability));
        }
        break;
      case RmodTypeKind::StringChoice:
        appendNumber(key, type.choiceSids.size());
        for (const auto sid : type.choiceSids)
          appendText(key, out.stringPool[sid]);
        break;
      case RmodTypeKind::Tuple:
        appendNumber(key, type.elements.size());
        for (const auto& element : type.elements) {
          appendNumber(key, componentClass[element.typeIndex]);
          appendNumber(key, static_cast<uint8_t>(element.nullability));
        }
        break;
      case RmodTypeKind::ShapeRecursion:
        appendNumber(key, type.recursionDepth);
        break;
      case RmodTypeKind::Shape:
        appendNumber(key, type.shapeMembers.size());
        for (const auto& member : type.shapeMembers) {
          key.push_back(static_cast<char>(member.keyKind));
          appendText(key, shapeKeyText(out, member));
          appendNumber(key, static_cast<uint8_t>(member.kind));
          appendNumber(key, member.flags);
          appendNumber(key, componentClass[member.type.typeIndex]);
          appendNumber(key, static_cast<uint8_t>(member.type.nullability));
          appendNumber(key, member.parameters.size());
          for (const auto& parameter : member.parameters) {
            appendNumber(key, componentClass[parameter.typeIndex]);
            appendNumber(key, static_cast<uint8_t>(parameter.nullability));
          }
        }
        break;
    }
    return key;
  };

  for (const auto index : topologicalOrder) {
    const auto& type = out.rmodTypes[index];
    const auto [entry, inserted] =
        classes.emplace(structuralKey(type, equivalenceClass, false), nextClass);
    if (!inserted)
      return setError(error, "TYPES contains duplicate structural identities");
    equivalenceClass[index] = entry->second;
    ++nextClass;
    const auto erased = erasedClasses.emplace(
        structuralKey(type, erasedClass, true),
        static_cast<uint32_t>(erasedClasses.size()));
    erasedClass[index] = erased.first->second;
  }
  out.rmodErasedTypeClasses = std::move(erasedClass);
  return true;
}

bool readRmodTypes(const std::vector<uint8_t>& data,
                        const SectionDirEntry& section,
                        ModuleImage& out,
                        std::string* error) {
  SectionCursor cursor(data, section);
  uint16_t schema = 0;
  if (!cursor.readU16(schema))
    return setError(error, "TYPES payload is missing its schema version");
  if (schema != kRmodIdentitySchemaVersion &&
      schema != kRmodContractIdentitySchemaVersion) {
    return setError(error, "TYPES payload schema version is unsupported");
  }
  const auto lastKind = schema == kRmodContractIdentitySchemaVersion
      ? RmodTypeKind::ShapeRecursion
      : RmodTypeKind::Function;

  uint64_t count = 0;
  if (!cursor.readVarU(count))
    return setError(error, "failed to read type count");
  if (count > cursor.remaining() / 2 || count > std::numeric_limits<size_t>::max())
    return setError(error, "type count cannot fit in TYPES");
  out.rmodTypes.resize(static_cast<size_t>(count));

  for (auto& type : out.rmodTypes) {
    uint8_t kind = 0;
    if (!cursor.readU8(kind) || kind > static_cast<uint8_t>(lastKind))
      return setError(error, "TYPES entry has invalid kind");
    type.kind = static_cast<RmodTypeKind>(kind);

    switch (type.kind) {
      case RmodTypeKind::BuiltIn: {
        uint8_t builtIn = 0;
        if (!cursor.readU8(builtIn) || builtIn > static_cast<uint8_t>(RmodBuiltInType::BigInt))
          return setError(error, "built-in type kind is invalid");
        type.builtInKind = static_cast<RmodBuiltInType>(builtIn);
        break;
      }
      case RmodTypeKind::Nominal: {
        uint64_t namespaceCount = 0;
        if (!cursor.readU32(type.moduleIdentitySid) || !cursor.readVarU(namespaceCount))
          return setError(error, "failed to read nominal type");
        if (namespaceCount > cursor.remaining() / 4 ||
            namespaceCount > std::numeric_limits<size_t>::max()) {
          return setError(error, "namespace segment count cannot fit in TYPES");
        }
        type.namespacePath.resize(static_cast<size_t>(namespaceCount));
        for (auto& sid : type.namespacePath) {
          if (!cursor.readU32(sid))
            return setError(error, "failed to read namespace SID");
        }
        if (!cursor.readU32(type.nameSid) || !cursor.readU32(type.genericArity))
          return setError(error, "failed to read nominal name or arity");
        break;
      }
      case RmodTypeKind::Constructed: {
        uint64_t argumentCount = 0;
        if (!cursor.readU32(type.definitionTypeIndex) || !cursor.readVarU(argumentCount))
          return setError(error, "failed to read constructed type");
        if (argumentCount > cursor.remaining() / 5 ||
            argumentCount > std::numeric_limits<size_t>::max()) {
          return setError(error, "type argument count cannot fit in TYPES");
        }
        type.arguments.resize(static_cast<size_t>(argumentCount));
        for (auto& argument : type.arguments) {
          if (!readRmodClosedTypeUse(cursor, argument, error))
            return false;
        }
        break;
      }
      case RmodTypeKind::Array:
        if (!readRmodClosedTypeUse(cursor, type.element, error))
          return false;
        break;
      case RmodTypeKind::Function: {
        if (!readRmodClosedTypeUse(cursor, type.returnType, error))
          return false;
        uint64_t parameterCount = 0;
        if (!cursor.readVarU(parameterCount))
          return setError(error, "failed to read function parameter count");
        if (parameterCount > cursor.remaining() / 7 ||
            parameterCount > std::numeric_limits<size_t>::max()) {
          return setError(error, "function parameter count cannot fit in TYPES");
        }
        type.parameters.resize(static_cast<size_t>(parameterCount));
        for (auto& parameter : type.parameters) {
          uint8_t passing = 0;
          uint8_t mutability = 0;
          if (!readRmodClosedTypeUse(cursor, parameter.type, error) ||
              !cursor.readU8(passing) || !cursor.readU8(mutability)) {
            return setError(error, "failed to read function parameter");
          }
          if (passing > static_cast<uint8_t>(RmodPassStyle::RefMut) ||
              mutability > static_cast<uint8_t>(RmodMutability::Mutable)) {
            return setError(error, "function parameter flags are invalid");
          }
          parameter.passing = static_cast<RmodPassStyle>(passing);
          parameter.mutability = static_cast<RmodMutability>(mutability);
        }
        break;
      }
      case RmodTypeKind::Union: {
        uint64_t memberCount = 0;
        if (!cursor.readVarU(memberCount))
          return setError(error, "failed to read union member count");
        if (memberCount > cursor.remaining() / 5 ||
            memberCount > std::numeric_limits<size_t>::max()) {
          return setError(error, "union member count cannot fit in TYPES");
        }
        type.members.resize(static_cast<size_t>(memberCount));
        for (auto& member : type.members) {
          if (!readRmodClosedTypeUse(cursor, member, error))
            return false;
        }
        break;
      }
      case RmodTypeKind::Tuple: {
        uint64_t elementCount = 0;
        if (!cursor.readVarU(elementCount))
          return setError(error, "failed to read tuple element count");
        if (elementCount > cursor.remaining() / 5 ||
            elementCount > std::numeric_limits<size_t>::max()) {
          return setError(error, "tuple element count cannot fit in TYPES");
        }
        type.elements.resize(static_cast<size_t>(elementCount));
        for (auto& element : type.elements) {
          if (!readRmodClosedTypeUse(cursor, element, error))
            return false;
        }
        break;
      }
      case RmodTypeKind::ShapeRecursion: {
        // spec: RMOD-IDENTITY-006(1) — a varu depth.
        uint64_t depth = 0;
        if (!cursor.readVarU(depth) || depth > kRmodShapeRecursionDepthLimit)
          return setError(error, "shape back-reference depth is invalid");
        type.recursionDepth = static_cast<uint32_t>(depth);
        break;
      }
      case RmodTypeKind::Shape: {
        // A shape: a member count, then per member its name SID,
        // kind, flags, and a property's type or a method's parameters and
        // result.
        uint64_t memberCount = 0;
        if (!cursor.readVarU(memberCount))
          return setError(error, "failed to read shape member count");
        if (memberCount > cursor.remaining() / 11 ||
            memberCount > std::numeric_limits<size_t>::max()) {
          return setError(error, "shape member count cannot fit in TYPES");
        }
        type.shapeMembers.resize(static_cast<size_t>(memberCount));
        for (auto& member : type.shapeMembers) {
          uint8_t memberKind = 0;
          if (!cursor.readU32(member.nameSid) || !cursor.readU8(memberKind) ||
              !cursor.readU8(member.flags))
            return setError(error, "failed to read shape member");
          // RMOD-IDENTITY-005(1). Kind 2 carries a closed numeric id.
          member.keyKind = static_cast<MemberKeyKind>(member.nameSid >> 30);
          member.nameSid &= 0x3fffffff;
          if (member.keyKind > MemberKeyKind::WellKnownSymbol ||
              (member.keyKind == MemberKeyKind::WellKnownSymbol && wellKnownSymbolName(member.nameSid).empty()))
            return setError(error, "shape member key kind is invalid");
          if (memberKind > static_cast<uint8_t>(RmodShapeMemberKind::Method))
            return setError(error, "shape member kind is invalid");
          member.kind = static_cast<RmodShapeMemberKind>(memberKind);
          if (member.kind == RmodShapeMemberKind::Method) {
            uint64_t parameterCount = 0;
            if (!cursor.readVarU(parameterCount))
              return setError(error, "failed to read shape method parameter count");
            if (parameterCount > cursor.remaining() / 5 ||
                parameterCount > std::numeric_limits<size_t>::max()) {
              return setError(error, "shape method parameter count cannot fit in TYPES");
            }
            member.parameters.resize(static_cast<size_t>(parameterCount));
            for (auto& parameter : member.parameters) {
              if (!readRmodClosedTypeUse(cursor, parameter, error))
                return false;
            }
          }
          if (!readRmodClosedTypeUse(cursor, member.type, error))
            return false;
        }
        break;
      }
      case RmodTypeKind::StringChoice: {
        uint64_t valueCount = 0;
        if (!cursor.readVarU(valueCount))
          return setError(error, "failed to read string choice value count");
        if (valueCount > cursor.remaining() / 4 ||
            valueCount > std::numeric_limits<size_t>::max()) {
          return setError(error, "string choice value count cannot fit in TYPES");
        }
        type.choiceSids.resize(static_cast<size_t>(valueCount));
        for (auto& sid : type.choiceSids) {
          if (!cursor.readU32(sid))
            return setError(error, "failed to read string choice value SID");
        }
        break;
      }
    }
  }
  if (!cursor.atEnd())
    return setError(error, "TYPES contains trailing payload bytes");
  return validateRmodTypes(out, error);
}

bool readRmodRuntime(const std::vector<uint8_t>& data,
                          const SectionDirEntry& section,
                          ModuleImage& out,
                          std::string* error) {
  SectionCursor cursor(data, section);
  if (!readRmodSchemaVersion(cursor, "RUNTIME", error))
    return false;
  if (!cursor.readU32(out.moduleNameSid))
    return setError(error, "failed to read module identity SID");
  if (out.moduleNameSid >= out.stringPool.size() || out.stringPool[out.moduleNameSid].empty())
    return setError(error, "module identity SID is invalid");

  uint8_t hasInt32 = 0;
  if (!cursor.readU8(hasInt32) || hasInt32 > 1)
    return setError(error, "RUNTIME Int32 presence flag is invalid");
  if (hasInt32 != 0) {
    uint32_t index = 0;
    if (!cursor.readU32(index))
      return setError(error, "failed to read RUNTIME Int32 type index");
    if (index >= out.rmodTypes.size() ||
        out.rmodTypes[index].kind != RmodTypeKind::BuiltIn ||
        out.rmodTypes[index].builtInKind != RmodBuiltInType::Int32) {
      return setError(error, "RUNTIME Int32 index is not structural built-in Int32");
    }
    out.rmodI32TypeIndex = index;
  }
  if (!cursor.atEnd())
    return setError(error, "RUNTIME contains trailing payload bytes");
  return true;
}

bool readRmodCount(SectionCursor& cursor,
                        uint64_t minimumItemSize,
                        uint64_t maximumCount,
                        size_t& count,
                        std::string_view context,
                        std::string* error) {
  uint64_t wireCount = 0;
  if (!cursor.readVarU(wireCount))
    return setError(error, "failed to read " + std::string(context));
  if (wireCount > maximumCount ||
      (minimumItemSize != 0 && wireCount > cursor.remaining() / minimumItemSize) ||
      wireCount > std::numeric_limits<size_t>::max()) {
    return setError(error, std::string(context) + " cannot fit in FUNCTIONS");
  }
  count = static_cast<size_t>(wireCount);
  return true;
}

bool readRmodBodyLinks(SectionCursor& cursor,
                            ModuleImage& image,
                            RmodFunctionBody& body,
                            std::string* error);
bool readRmodIndirectCallEvidence(
    SectionCursor& cursor,
    ModuleImage& image,
    std::vector<RmodIndirectCallEvidence>& evidence,
    std::string_view context,
    std::string* error);

bool readRmodContractHeader(SectionCursor& cursor,
                                 std::string_view sectionName,
                                 std::string* error);
bool readRmodContractCount(SectionCursor& cursor,
                                uint64_t minimumItemSize,
                                size_t& count,
                                std::string_view context,
                                std::string* error);
bool readRmodContractSymbolIdentity(SectionCursor& cursor,
                                         const ModuleImage& image,
                                         RmodSymbolIdentity& identity,
                                         std::string_view context,
                                         std::string* error);
bool readRmodTypeReference(SectionCursor& cursor,
                                const ModuleImage& image,
                                RmodTypeReference& reference,
                                std::string_view context,
                                size_t depth,
                                std::string* error);
bool readRmodGenericParameters(
    SectionCursor& cursor,
    std::vector<RmodGenericParameterDeclaration>& parameters,
    std::string_view context,
    std::string* error);
bool readRmodContractSignature(SectionCursor& cursor,
                                    const ModuleImage& image,
                                    RmodContractSignature& signature,
                                    std::string_view context,
                                    std::string* error);
bool readRmodCallableBinding(SectionCursor& cursor,
                                  ModuleImage& image,
                                  RmodCallableBindingRecipe& recipe,
                                  std::string_view context,
                                  std::string* error,
                                  bool allowInherited = false);

bool validateRmodClosedTypeUse(const ModuleImage& image,
                                    const RmodClosedTypeUse& type,
                                    std::string_view context,
                                    std::string* error) {
  if (type.typeIndex >= image.rmodTypes.size()) {
    return setError(
        error, std::string(context) + " type index is out of range");
  }
  return true;
}

bool readRmodTypeReferenceVector(
    SectionCursor& cursor,
    const ModuleImage& image,
    std::vector<RmodTypeReference>& values,
    std::string_view context,
    std::string* error) {
  size_t count = 0;
  if (!readRmodContractCount(
          cursor, 1, count, std::string(context) + " count", error)) {
    return false;
  }
  values.resize(count);
  for (auto& value : values) {
    if (!readRmodTypeReference(cursor, image, value, context, 0, error))
      return false;
  }
  return true;
}

bool readRmodTemplateValueSlots(
    SectionCursor& cursor,
    const ModuleImage& image,
    uint32_t expectedCount,
    std::vector<RmodTemplateValueSlotDescriptor>& slots,
    std::string_view context,
    std::string* error) {
  size_t count = 0;
  if (!readRmodContractCount(
          cursor, 3, count, std::string(context) + " count", error) ||
      count != expectedCount) {
    return setError(
        error, std::string(context) + " count does not match its frame");
  }
  slots.resize(count);
  for (auto& slot : slots) {
    uint8_t kind = 0;
    uint8_t role = 0;
    if (!cursor.readU8(kind) ||
        kind == 4 || kind > static_cast<uint8_t>(RmodCompilerValueKind::F64)) {
      return setError(error, "template value slot descriptor is invalid");
    }
    if (!readRmodTypeReference(
            cursor, image, slot.semanticType, context, 0, error)) {
      return false;
    }
    if (!cursor.readU8(role) ||
        role > static_cast<uint8_t>(RmodValueSlotRole::Transport)) {
      return setError(error, "template value slot role is invalid");
    }
    slot.kind = static_cast<RmodCompilerValueKind>(kind);
    slot.role = static_cast<RmodValueSlotRole>(role);
  }
  return true;
}

bool readRmodTemplateBodyLinks(SectionCursor& cursor,
                                    ModuleImage& image,
                                    RmodTemplateFunctionBody& body,
                                    std::string* error) {
  RmodFunctionBody links;
  if (!readRmodBodyLinks(cursor, image, links, error))
    return false;
  body.patches = std::move(links.patches);
  body.relocations = std::move(links.relocations);
  return true;
}

bool readRmodTrapHandlers(SectionCursor& cursor,
                               std::vector<RmodExceptionHandler>& handlers,
                               std::string_view context,
                               std::string* error) {
  size_t count = 0;
  if (!readRmodContractCount(
          cursor, 3, count, std::string(context) + " handler count", error)) {
    return false;
  }
  handlers.resize(count);
  for (auto& handler : handlers) {
    uint8_t kind = 0;
    uint8_t hasCatchCode = 0;
    if (!cursor.readU8(kind) ||
        kind > static_cast<uint8_t>(RmodExceptionHandlerKind::Finally) ||
        !cursor.readU32(handler.handlerPc) || !cursor.readU8(hasCatchCode) ||
        hasCatchCode > 1) {
      return setError(error, "template exception handler is invalid");
    }
    handler.kind = static_cast<RmodExceptionHandlerKind>(kind);
    if (hasCatchCode != 0) {
      uint16_t catchCode = 0;
      // A catalogue code or an ERROR_CODES entry (VM-TRAP-016(1)); the entry
      // is checked against ERROR_CODES once that section is read.
      if (!cursor.readU16(catchCode) || !isRmodCodeOperandShape(catchCode)) {
        return setError(error, "template exception trap code is invalid");
      }
      handler.catchCode = catchCode;
    }
    if (handler.kind == RmodExceptionHandlerKind::Catch && !handler.catchCode)
      return setError(error, "template catch handler has no trap code");
    if (handler.kind == RmodExceptionHandlerKind::Finally && handler.catchCode)
      return setError(error, "template finally handler has a trap code");
  }
  return true;
}

// spec: VM-LOAD-019(5)
constexpr uint32_t kMaxFrameSlots = 2048;

// The refusal names the function, since a compiler's output can reach the
// limit and its author has to know which body to split.
bool verifyFrameSlotCount(const ModuleImage& image, uint32_t nameSid, uint32_t registers,
                          uint32_t locals, std::string* error) {
  const auto slots = static_cast<uint64_t>(registers) + locals;
  if (slots <= kMaxFrameSlots)
    return true;
  const auto name = nameSid < image.stringPool.size() && !image.stringPool[nameSid].empty()
      ? image.stringPool[nameSid] : std::string("<unnamed>");
  return setError(error, "function '" + name + "' frame registerCount + localCount is " +
      std::to_string(slots) + "; maximum is " + std::to_string(kMaxFrameSlots));
}

bool readLocalStorage(SectionCursor& cursor, uint32_t locals,
                      std::vector<RmodLocalStorage>& storage, std::string* error) {
  size_t count = 0;
  if (!readRmodContractCount(cursor, 5, count, "memory range count", error) || count > locals)
    return setError(error, "invalid memory range count");
  storage.assign(locals, {});
  uint32_t previous = 0;
  for (size_t i = 0; i < count; ++i) {
    uint32_t index = 0;
    if (!cursor.readU32(index) || index >= locals || (i && index <= previous))
      return setError(error, "invalid or unordered memory local");
    previous = index;
    auto& range = storage[index];
    range.kind = RmodLocalStorageKind::MemoryRange;
    if (!cursor.readU32(range.memoryOffset) || !cursor.readU32(range.memorySize) ||
        !cursor.readU32(range.referenceRangeStart) || !cursor.readU32(range.referenceRangeCount))
      return setError(error, "invalid memory range");
  }
  return true;
}

bool readSpanRange(SectionCursor& cursor, RmodDebugSpan& span) {
  uint32_t length = 0;
  if (!cursor.readU32(span.pcStart) || !cursor.readU32(length) ||
      length > std::numeric_limits<uint32_t>::max() - span.pcStart)
    return false;
  span.pcEnd = span.pcStart + length;
  return true;
}

bool readRmodTemplateFunctionBody(SectionCursor& cursor,
                                       ModuleImage& image,
                                       uint32_t nameSid,
                                       size_t expectedArgumentCount,
                                       RmodTemplateFunctionBody& body,
                                       std::string* error) {
  cursor.compact = true;
  auto& frame = body.frame;
  if (!cursor.readU32(frame.registerCount) || !cursor.readU32(frame.localCount) ||
      !cursor.readU32(frame.argumentCount) ||
      !cursor.readU32(frame.localMemorySize) ||
      !cursor.readU32(frame.returnMemorySize) ||
      frame.argumentCount != expectedArgumentCount ||
      frame.argumentCount > frame.localCount) {
    return setError(error, "template function frame is invalid");
  }
  if (!verifyFrameSlotCount(image, nameSid, frame.registerCount, frame.localCount, error))
    return false;
  if (!readRmodTemplateValueSlots(
          cursor, image, frame.registerCount, frame.registers, "template register", error) ||
      !readRmodTemplateValueSlots(
          cursor, image, frame.localCount, frame.locals, "template local", error)) {
    return false;
  }

  size_t count = 0;
  if (!readLocalStorage(cursor, frame.localCount, frame.localStorage, error))
    return false;
  if (!readRmodContractCount(
          cursor, 1, count, "template local reference count", error)) {
    return false;
  }
  frame.localMemoryReferenceOffsets.resize(count);
  for (auto& offset : frame.localMemoryReferenceOffsets) {
    if (!cursor.readU32(offset))
      return setError(error, "template local reference is truncated");
  }

  uint64_t codeSize = 0;
  if (!cursor.readVarU(codeSize) || codeSize > std::numeric_limits<uint32_t>::max())
    return setError(error, "template code size is invalid");
  if (!readRmodContractCount(
          cursor, 4, count, "template try region count", error)) {
    return false;
  }
  body.tryRegions.resize(count);
  for (auto& region : body.tryRegions) {
    if (!cursor.readU32(region.startPc) || !cursor.readU32(region.endPc) ||
        !cursor.readU32(region.handlerRangeStart) ||
        !cursor.readU32(region.handlerRangeCount)) {
      return setError(error, "template try region is truncated");
    }
  }
  if (!readRmodTrapHandlers(
          cursor, body.handlers, "template", error)) {
    return false;
  }

  if (!readRmodContractCount(
          cursor, 5, count, "template debug span count", error)) {
    return false;
  }
  body.debugSpans.resize(count);
  for (auto& span : body.debugSpans) {
    if (!readSpanRange(cursor, span) ||
        !cursor.readU32(span.documentSid) ||
        span.documentSid >= image.stringPool.size() ||
        !cursor.readU32(span.sourceStart) || !cursor.readU32(span.sourceLength)) {
      return setError(error, "template debug span is invalid");
    }
  }
  if (!readRmodTemplateBodyLinks(cursor, image, body, error))
    return false;
  if (!readRmodIndirectCallEvidence(
          cursor,
          image,
          body.indirectCalls,
          "template",
          error)) {
    return false;
  }
  cursor.compact = false;
  if (!cursor.readBytes(codeSize, body.code)) {
    return setError(error, "template inline code is truncated");
  }
  return true;
}

bool readRmodTemplates(const std::vector<uint8_t>& data,
                            const SectionDirEntry& section,
                            ModuleImage& image,
                            std::string* error) {
  SectionCursor cursor(data, section);
  uint16_t version = 0;
  uint16_t flags = 0;
  if (!cursor.readU16(version) || version != kRmodTemplateSchemaVersion)
    return setError(error, "TEMPLATES schema version is unsupported");
  if (!cursor.readU16(flags) || flags != 0)
    return setError(error, "TEMPLATES section flags are unsupported");

  size_t count = 0;
  if (!readRmodContractCount(
          cursor, 1, count, "TEMPLATES callable count", error)) {
    return false;
  }
  image.rmodTemplates.resize(count);
  for (auto& value : image.rmodTemplates) {
    if (!readRmodContractSymbolIdentity(
            cursor, image, value.identity, "callable template", error) ||
        !readRmodGenericParameters(
            cursor, value.genericParameters, "callable template", error) ||
        !readRmodContractSignature(
            cursor, image, value.signature, "callable template signature", error) ||
        !readRmodTemplateFunctionBody(
            cursor,
            image,
            value.identity.nameSid,
            rmodPhysicalArgumentCount(
                value.identity, value.signature.parameters.size()),
            value.body,
            error)) {
      return false;
    }
  }

  if (!readRmodContractCount(
          cursor, 1, count, "TEMPLATES type-template count", error)) {
    return false;
  }
  image.rmodTypeTemplates.resize(count);
  for (auto& value : image.rmodTypeTemplates) {
    uint8_t kind = 0;
    if (!cursor.readU8(kind))
      return setError(error, "type-template header is invalid");
    // Kind 2 is a Class template of capture cells (VM-RELOC-008(2)).
    if (kind == 2) {
      value.isCell = true;
      kind = static_cast<uint8_t>(RmodTypeTemplateKind::Class);
    }
    if (kind > static_cast<uint8_t>(RmodTypeTemplateKind::Interface) ||
        !cursor.readU32(value.identityTypeIndex) ||
        value.identityTypeIndex >= image.rmodTypes.size() ||
        image.rmodTypes[value.identityTypeIndex].kind != RmodTypeKind::Nominal ||
        !readRmodGenericParameters(
            cursor, value.genericParameters, "type template", error)) {
      return setError(error, "type-template header is invalid");
    }
    value.kind = static_cast<RmodTypeTemplateKind>(kind);
    if (value.kind == RmodTypeTemplateKind::Class) {
      uint8_t present = 0;
      if (!cursor.readU8(present) || present > 1)
        return setError(error, "class template base presence is invalid");
      if (present != 0) {
        RmodTypeReference base;
        if (!readRmodTypeReference(
                cursor, image, base, "class template base", 0, error)) {
          return false;
        }
        value.baseType = std::move(base);
      }
      if (!readRmodTypeReferenceVector(
              cursor, image, value.interfaces, "class template interface", error) ||
          !cursor.readU32(value.layout.headerSize) ||
          !cursor.readU32(value.layout.minimumAlignment)) {
        return setError(error, "class template layout header is invalid");
      }

      size_t fieldCount = 0;
      if (!readRmodContractCount(
              cursor, 7, fieldCount, "class template field count", error)) {
        return false;
      }
      value.layout.fields.resize(fieldCount);
      for (auto& field : value.layout.fields) {
        uint8_t storage = 0;
        uint8_t mutableFlag = 0;
        if (!cursor.readU32(field.ordinal) || !cursor.readU32(field.nameSid) ||
            field.nameSid >= image.stringPool.size() ||
            !readRmodTypeReference(
                cursor, image, field.type, "class template field", 0, error) ||
            !cursor.readU8(storage) ||
            storage == 4 || storage > static_cast<uint8_t>(RmodCompilerValueKind::F64) ||
            !cursor.readU8(mutableFlag) || mutableFlag > 1) {
          return setError(error, "class template field is invalid");
        }
        field.storage = static_cast<RmodCompilerValueKind>(storage);
        field.isMutable = mutableFlag != 0;
      }

      size_t methodCount = 0;
      if (!readRmodContractCount(
              cursor, 1, methodCount, "class template method count", error)) {
        return false;
      }
      value.methods.resize(methodCount);
      for (auto& method : value.methods) {
        uint8_t bodyKind = 0;
        if (!readRmodContractSymbolIdentity(
                cursor, image, method.identity, "class template method", error) ||
            !readRmodGenericParameters(
                cursor, method.genericParameters, "class template method", error) ||
            !readRmodContractSignature(
                cursor, image, method.signature, "class template method signature", error) ||
            !cursor.readU8(bodyKind) || bodyKind != 0 ||
            !readRmodContractSymbolIdentity(
                cursor,
                image,
                method.bodyDefinition,
                "class template method body",
                error)) {
          return setError(error, "class template method is invalid");
        }
      }

      size_t entryCount = 0;
      if (!readRmodContractCount(
              cursor, 5, entryCount, "class template vtable count", error)) {
        return false;
      }
      value.vtable.resize(entryCount);
      for (auto& entry : value.vtable) {
        if (!cursor.readU32(entry.slot))
          return setError(error, "class template vtable slot is truncated");
        if (!readRmodContractSignature(
                 cursor,
                 image,
                 entry.signature,
                 "class template vtable signature",
                 error) ||
            !readRmodCallableBinding(
                cursor, image, entry.implementation, "class template vtable", error,
                /*allowInherited=*/true)) {
          return false;
        }
      }

      if (!readRmodContractCount(
              cursor, 2, entryCount, "class template interface dispatch count", error)) {
        return false;
      }
      value.interfaceDispatch.resize(entryCount);
      for (auto& dispatch : value.interfaceDispatch) {
        if (!readRmodTypeReference(
                cursor,
                image,
                dispatch.interfaceType,
                "class template dispatch interface",
                0,
                error) ||
            !readRmodContractCount(
                cursor, 1, methodCount, "class template dispatch method count", error)) {
          return false;
        }
        dispatch.methodsBySlot.resize(methodCount);
        dispatch.signatures.resize(methodCount);
        for (size_t methodIndex = 0; methodIndex < methodCount; ++methodIndex) {
          if (!readRmodContractSignature(
                   cursor,
                   image,
                   dispatch.signatures[methodIndex],
                   "class template dispatch signature",
                   error) ||
              !readRmodCallableBinding(
                  cursor,
                  image,
                  dispatch.methodsBySlot[methodIndex],
                  "class template dispatch method",
                  error,
                  /*allowInherited=*/true)) {
            return false;
          }
        }
      }

      if (!cursor.readU8(present) || present > 1)
        return setError(error, "class template closure presence is invalid");
      if (present != 0) {
        RmodCallableBindingRecipe recipe;
        if (!readRmodCallableBinding(
                cursor, image, recipe, "class template closure body", error)) {
          return false;
        }
        value.closureBody = std::move(recipe);
      }
    } else {
      if (!readRmodTypeReferenceVector(
              cursor, image, value.baseInterfaces, "interface template base", error)) {
        return false;
      }
      size_t memberCount = 0;
      if (!readRmodContractCount(
              cursor, 1, memberCount, "interface template member count", error)) {
        return false;
      }
      value.members.resize(memberCount);
      for (auto& member : value.members) {
        if (!readRmodContractSymbolIdentity(
                cursor, image, member.identity, "interface template member", error) ||
            !readRmodGenericParameters(
                cursor, member.genericParameters, "interface template member", error) ||
            !readRmodContractSignature(
                cursor,
                image,
                member.signature,
                "interface template member signature",
                error) ||
            !cursor.readU32(member.slot)) {
          return setError(error, "interface template member is invalid");
        }
      }
    }
  }
  if (!cursor.atEnd())
    return setError(error, "TEMPLATES contains trailing payload bytes");
  return true;
}

bool readRmodClosures(const std::vector<uint8_t>& data,
                           const SectionDirEntry& section,
                           ModuleImage& image,
                           std::string* error) {
  SectionCursor cursor(data, section);
  if (!readRmodContractHeader(cursor, "CLOSURES", error))
    return false;
  size_t count = 0;
  if (!readRmodContractCount(
          cursor, 8, count, "CLOSURES closure count", error)) {
    return false;
  }
  image.rmodClosures.resize(count);
  for (auto& closure : image.rmodClosures) {
    if (!cursor.readU32(closure.environmentTypeIndex) ||
        closure.environmentTypeIndex >= image.rmodTypes.size() ||
        !cursor.readU32(closure.functionIndex) ||
        closure.functionIndex >= image.rmodFunctions.size()) {
      return setError(error, "CLOSURES entry is invalid");
    }
  }
  if (!cursor.atEnd())
    return setError(error, "CLOSURES contains trailing payload bytes");
  return true;
}

bool readRmodTypeLayouts(const std::vector<uint8_t>& data,
                              const SectionDirEntry& section,
                              ModuleImage& image,
                              std::string* error) {
  SectionCursor cursor(data, section);
  if (!readRmodContractHeader(cursor, "CLASSES", error))
    return false;
  size_t count = 0;
  if (!readRmodContractCount(
          cursor, 18, count, "CLASSES layout count", error)) {
    return false;
  }
  image.rmodTypeLayouts.resize(count);
  std::optional<uint32_t> previousType;
  for (auto& layout : image.rmodTypeLayouts) {
    uint8_t kind = 0;
    if (!cursor.readU32(layout.typeIndex) ||
        layout.typeIndex >= image.rmodTypes.size() ||
        (previousType && layout.typeIndex <= *previousType) ||
        !cursor.readU8(kind) ||
        !cursor.readU32(layout.headerSize) || !cursor.readU32(layout.size) ||
        !cursor.readU32(layout.alignment)) {
      return setError(error, "CLASSES layout header is invalid");
    }
    // RMOD-SECTIONS-007(7). Display and JSON conversion are independent.
    const auto flags = kind & 240;
    kind &= 15;
    layout.jsonData = (flags & 128) != 0;
    if ((flags && kind != 1) ||
        ((flags & 64) && (!cursor.readU32(layout.displayPrefixSid) ||
                         layout.displayPrefixSid >= image.stringPool.size())) ||
        ((flags & 32) && (!cursor.readU32(layout.orderField) || layout.orderField == UINT32_MAX)))
      return setError(error, "CLASSES invalid output flags");
    if ((flags & 16) && (!cursor.readU8(layout.access) || !layout.access || layout.access > 31 ||
                         ((layout.access & 8) && !(layout.access & 4))))
      return setError(error, "CLASSES invalid layout access");
    previousType = layout.typeIndex;
    switch (kind) {
      case 0:
        layout.kind = RmodModuleLayoutKind::Struct;
        break;
      case 1:
        layout.kind = RmodModuleLayoutKind::HeapObject;
        break;
      case 2:
        layout.kind = RmodModuleLayoutKind::Enum;
        break;
      case 3:
        layout.kind = RmodModuleLayoutKind::HeapObject;
        layout.isRecord = true;
        break;
      case 4:  // a capture cell (VM-RELOC-008(2))
        layout.kind = RmodModuleLayoutKind::HeapObject;
        layout.isCell = true;
        break;
      default:
        return setError(error, "CLASSES layout kind is invalid");
    }

    size_t fieldCount = 0;
    if (!readRmodContractCount(
            cursor, 17, fieldCount, "CLASSES field count", error)) {
      return false;
    }
    std::set<std::string_view> outputNames;
    std::set<std::pair<uint32_t, uint32_t>> presenceBits;
    bool hasOutput = false;
    layout.fields.resize(fieldCount);
    for (auto& field : layout.fields) {
      // Slot kind: 0 value, 1 traced reference, 2 capability binding.
      uint8_t slotKind = 0;
      if (!cursor.readU32(field.offset) || !cursor.readU32(field.size) ||
          !cursor.readU32(field.alignment) || !cursor.readU8(slotKind) ||
          (slotKind & 15) > 2 || !cursor.readU32(field.typeIndex) ||
          (field.typeIndex != kRmodNoFieldType &&
           field.typeIndex >= image.rmodTypes.size())) {
        return setError(error, "CLASSES field layout is invalid");
      }
      // TS-LIBRARY-011, TS-JSON-002. Names attach to storage, never to an independent offset.
      const bool optional = (slotKind & 64) != 0;
      field.lookupOnly = (slotKind & 32) != 0;
      if (field.lookupOnly && (!layout.access || (slotKind & 128)))
        return setError(error, "CLASSES invalid lookup name flags");
      const bool output = (slotKind & 128) != 0;
      hasOutput |= output;
      const bool writable = (slotKind & 16) != 0;
      slotKind &= 15;
      if (field.lookupOnly || output) {
        if (kind != 1 || slotKind == 2 || field.typeIndex == kRmodNoFieldType ||
            field.offset < layout.headerSize || field.offset % 4 || field.alignment != 4 ||
            field.offset > layout.size || field.size > layout.size - field.offset ||
            !cursor.readU32(field.outputNameSid) || field.outputNameSid >= image.stringPool.size() ||
            image.stringPool[field.outputNameSid].empty() ||
            !outputNames.insert(image.stringPool[field.outputNameSid]).second)
          return setError(error, "CLASSES invalid output member");
        const auto& type = image.rmodTypes[field.typeIndex];
        if (slotKind == 1 ? field.size != 4 :
            type.kind != RmodTypeKind::BuiltIn ||
            (!(type.builtInKind == RmodBuiltInType::Float64 && field.size == 8) &&
            !(type.builtInKind == RmodBuiltInType::Boolean && field.size == 4)))
          return setError(error, "CLASSES invalid output storage");
      }
      if (optional && (slotKind != 1 || field.outputNameSid == UINT32_MAX ||
                       !cursor.readU32(field.presenceField) || field.presenceField >= fieldCount ||
                       !cursor.readU32(field.presenceMask) || !std::has_single_bit(field.presenceMask) ||
                       !presenceBits.emplace(field.presenceField, field.presenceMask).second))
        return setError(error, "CLASSES invalid presence metadata");
      // spec: RMOD-SECTIONS-007. Permission never follows from a name.
      if (writable && (!(layout.access & 16) || !optional || !cursor.readU32(field.writePrefix) ||
                       !field.writePrefix || field.writePrefix < outputNames.size() ||
                       image.rmodTypes[field.typeIndex].kind != RmodTypeKind::BuiltIn ||
                       image.rmodTypes[field.typeIndex].builtInKind != RmodBuiltInType::Object))
        return setError(error, "CLASSES invalid optional write");
      field.isReference = slotKind == 1;
      field.isCapability = slotKind == 2;
    }

    const auto auxiliary = [&](uint32_t index, bool order) {
      if (index >= fieldCount) return false;
      const auto& field = layout.fields[index];
      if (field.outputNameSid != UINT32_MAX || field.size != 4 || field.isCapability ||
          field.isReference != order || field.typeIndex >= image.rmodTypes.size()) return false;
      const auto& type = image.rmodTypes[field.typeIndex];
      if (!order) return field.alignment == 4 && type.kind == RmodTypeKind::BuiltIn && type.builtInKind == RmodBuiltInType::Int32;
      if (type.kind != RmodTypeKind::Array || type.element.typeIndex >= image.rmodTypes.size()) return false;
      const auto& element = image.rmodTypes[type.element.typeIndex];
      return element.kind == RmodTypeKind::BuiltIn && element.builtInKind == RmodBuiltInType::String;
    };
    const bool writes = (layout.access & 16) != 0;
    const bool anyWrite = std::any_of(layout.fields.begin(), layout.fields.end(),
        [](const auto& f) { return f.writePrefix != 0; });
    if (writes != anyWrite || (writes && layout.orderField == UINT32_MAX) ||
        std::any_of(layout.fields.begin(), layout.fields.end(),
                    [&](const auto& f) { return f.writePrefix > outputNames.size(); }))
      return setError(error, "CLASSES inconsistent optional writes");
    if (((flags & (writes ? 192 : 224)) && !hasOutput) || (layout.orderField != UINT32_MAX && !auxiliary(layout.orderField, true)))
      return setError(error, "CLASSES invalid output order");
    for (const auto& field : layout.fields)
      if (field.presenceMask && !auxiliary(field.presenceField, false))
        return setError(error, "CLASSES invalid presence word");

    size_t referenceCount = 0;
    if (!readRmodContractCount(
            cursor, 4, referenceCount, "CLASSES reference-offset count", error)) {
      return false;
    }
    layout.referenceOffsets.resize(referenceCount);
    for (auto& offset : layout.referenceOffsets) {
      if (!cursor.readU32(offset))
        return setError(error, "CLASSES reference offset is truncated");
    }
  }
  if (!cursor.atEnd())
    return setError(error, "CLASSES contains trailing payload bytes");
  return true;
}

bool readRmodFunctionSignature(SectionCursor& cursor,
                                    const ModuleImage& image,
                                    RmodFunctionSignature& signature,
                                    std::string* error);

// spec: RMOD-TEMPLATE-005(1)
bool readRmodDispatchTables(const std::vector<uint8_t>& data,
                                 const SectionDirEntry& vtableSection,
                                 const SectionDirEntry& itableSection,
                                 ModuleImage& image,
                                 std::string* error) {
  auto readTarget = [&](SectionCursor& cursor,
                        RmodDispatchTarget& target,
                        std::string_view table) {
    uint32_t encoded = 0;
    if (!cursor.readU32(encoded))
      return setError(error, std::string(table) +
                                 " dispatch target is truncated");
    // spec: VM-GEN-010(9) — the base's implementation of the same slot.
    if (encoded == kRmodInheritedDispatchTarget) {
      target.kind = RmodDispatchTargetKind::Inherited;
      target.index = 0;
      return true;
    }
    if ((encoded & kRmodImportedDispatchTargetTag) == 0) {
      if (encoded >= image.rmodFunctions.size()) {
        return setError(error, std::string(table) +
                                   " function index is out of range");
      }
      target.kind = RmodDispatchTargetKind::Local;
      target.index = encoded;
      return true;
    }

    const auto importIndex = encoded & ~kRmodImportedDispatchTargetTag;
    if (importIndex >= image.rmodImports.size() ||
        image.rmodImports[importIndex].kind != RmodImportKind::Callable ||
        !image.rmodImports[importIndex].genericParameters.empty()) {
      return setError(error, std::string(table) +
                                 " callable import index is invalid");
    }
    target.kind = RmodDispatchTargetKind::Imported;
    target.index = importIndex;
    return true;
  };

  SectionCursor vtables(data, vtableSection);
  if (!readRmodContractHeader(vtables, "VTABLES", error))
    return false;
  size_t count = 0;
  if (!readRmodContractCount(
          vtables, 6, count, "VTABLES class count", error)) {
    return false;
  }
  image.rmodDispatchTables.resize(count);
  std::optional<uint32_t> previousClass;
  for (auto& table : image.rmodDispatchTables) {
    uint8_t hasBase = 0;
    if (!vtables.readU32(table.classTypeIndex) ||
        table.classTypeIndex >= image.rmodTypes.size() ||
        (previousClass && table.classTypeIndex <= *previousClass) ||
        !vtables.readU8(hasBase) || hasBase > 1) {
      return setError(error, "VTABLES class header is invalid");
    }
    previousClass = table.classTypeIndex;
    if (hasBase != 0) {
      uint32_t baseTypeIndex = 0;
      if (!vtables.readU32(baseTypeIndex) ||
          baseTypeIndex >= image.rmodTypes.size()) {
        return setError(error, "VTABLES base type is invalid");
      }
      table.baseTypeIndex = baseTypeIndex;
    }
    size_t methodCount = 0;
    if (!readRmodContractCount(
            vtables, 9, methodCount, "VTABLES method count", error)) {
      return false;
    }
    table.vtableSignatures.resize(methodCount);
    table.vtable.resize(methodCount);
    for (std::size_t methodIndex = 0; methodIndex < methodCount;
         ++methodIndex) {
      if (!readRmodFunctionSignature(
              vtables,
              image,
              table.vtableSignatures[methodIndex],
              error) ||
          !readTarget(vtables, table.vtable[methodIndex], "VTABLES")) {
        return false;
      }
      if (table.vtable[methodIndex].kind == RmodDispatchTargetKind::Inherited &&
          !table.baseTypeIndex) {
        return setError(error, "VTABLES Inherited target has no base");
      }
    }
  }
  if (!vtables.atEnd())
    return setError(error, "VTABLES contains trailing payload bytes");

  SectionCursor itables(data, itableSection);
  if (!readRmodContractHeader(itables, "ITABLES", error))
    return false;
  size_t itableCount = 0;
  if (!readRmodContractCount(
          itables, 5, itableCount, "ITABLES class count", error) ||
      itableCount != image.rmodDispatchTables.size()) {
    return setError(error, "ITABLES class count does not match VTABLES");
  }
  for (auto& table : image.rmodDispatchTables) {
    uint32_t classTypeIndex = 0;
    if (!itables.readU32(classTypeIndex) || classTypeIndex != table.classTypeIndex)
      return setError(error, "ITABLES class order does not match VTABLES");
    size_t interfaceCount = 0;
    if (!readRmodContractCount(
            itables, 5, interfaceCount, "ITABLES interface count", error)) {
      return false;
    }
    table.interfaces.resize(interfaceCount);
    std::unordered_set<uint32_t> interfaceTypes;
    for (auto& dispatch : table.interfaces) {
      if (!itables.readU32(dispatch.interfaceTypeIndex) ||
          dispatch.interfaceTypeIndex >= image.rmodTypes.size() ||
          !interfaceTypes.insert(dispatch.interfaceTypeIndex).second) {
        return setError(error, "ITABLES interface type is invalid");
      }
      size_t methodCount = 0;
      if (!readRmodContractCount(
              itables, 9, methodCount, "ITABLES method count", error)) {
        return false;
      }
      dispatch.signatures.resize(methodCount);
      dispatch.methods.resize(methodCount);
      for (std::size_t methodIndex = 0; methodIndex < methodCount;
           ++methodIndex) {
        if (!readRmodFunctionSignature(
                itables,
                image,
                dispatch.signatures[methodIndex],
                error) ||
            !readTarget(itables, dispatch.methods[methodIndex], "ITABLES")) {
          return false;
        }
        if (dispatch.methods[methodIndex].kind == RmodDispatchTargetKind::Inherited &&
            !table.baseTypeIndex) {
          return setError(error, "ITABLES Inherited target has no base");
        }
      }
    }
  }
  if (!itables.atEnd())
    return setError(error, "VTABLES contains trailing payload bytes");
  return true;
}

bool readRmodInstantiations(const std::vector<uint8_t>& data,
                                 const SectionDirEntry& section,
                                 ModuleImage& image,
                                 std::string* error) {
  SectionCursor cursor(data, section);
  if (!readRmodContractHeader(cursor, "INSTANTIATIONS", error))
    return false;

  size_t count = 0;
  if (!readRmodContractCount(
          cursor, 2, count, "INSTANTIATIONS request count", error)) {
    return false;
  }
  image.rmodInstantiations.resize(count);
  for (auto& request : image.rmodInstantiations) {
    uint8_t kind = 0;
    if (!cursor.readU8(kind) ||
        kind > static_cast<uint8_t>(RmodInstantiationTargetKind::Type)) {
      return setError(error, "INSTANTIATIONS target kind is invalid");
    }
    request.targetKind = static_cast<RmodInstantiationTargetKind>(kind);
    if (request.targetKind == RmodInstantiationTargetKind::Callable) {
      if (!readRmodContractSymbolIdentity(
              cursor, image, request.callableTarget, "instantiation target", error)) {
        return false;
      }
    } else if (!cursor.readU32(request.typeTargetIndex) ||
               request.typeTargetIndex >= image.rmodTypes.size() ||
               image.rmodTypes[request.typeTargetIndex].kind !=
                   RmodTypeKind::Nominal) {
      return setError(error, "INSTANTIATIONS type target is invalid");
    }

    size_t argumentCount = 0;
    if (!readRmodContractCount(
            cursor, 1, argumentCount, "INSTANTIATIONS argument count", error)) {
      return false;
    }
    request.typeArguments.resize(argumentCount);
    for (auto& argument : request.typeArguments) {
      if (!readRmodTypeReference(
              cursor, image, argument, "instantiation argument", 0, error)) {
        return false;
      }
    }
  }

  if (!readRmodContractCount(
          cursor, 4, count, "INSTANTIATIONS root count", error)) {
    return false;
  }
  image.rmodInstantiationRoots.resize(count);
  for (auto& root : image.rmodInstantiationRoots) {
    if (!cursor.readU32(root) || root >= image.rmodInstantiations.size())
      return setError(error, "INSTANTIATIONS root index is out of range");
  }
  if (!cursor.atEnd())
    return setError(error, "INSTANTIATIONS contains trailing payload bytes");
  return true;
}

bool projectRmodValueType(const ModuleImage& image,
                               const RmodValueSlotDescriptor& descriptor,
                               VmValueType& physicalType,
                               std::string_view context,
                               std::string* error) {
  if (!validateRmodClosedTypeUse(image, descriptor.semanticType, context, error))
    return false;

  const auto& semanticType = image.rmodTypes[descriptor.semanticType.typeIndex];
  // VM-FIBER-006(4): only a non-null capability can carry settlement authority.
  if (semanticType.kind == RmodTypeKind::BuiltIn && semanticType.builtInKind == RmodBuiltInType::Settlement) {
    if (descriptor.kind != RmodCompilerValueKind::Capability ||
        descriptor.semanticType.nullability != RmodNullability::NonNullable)
      return setError(error, "invalid settlement capability descriptor");
    physicalType = VmValueType::Cap;
    return true;
  }
  switch (descriptor.kind) {
    case RmodCompilerValueKind::I32:
      if (semanticType.kind != RmodTypeKind::Nominal &&
          (semanticType.kind != RmodTypeKind::BuiltIn ||
           semanticType.builtInKind != RmodBuiltInType::Int32)) {
        return setError(
            error,
            "I32 slot does not use structural Int32 or a nominal enum type");
      }
      physicalType = VmValueType::I32;
      return true;
    case RmodCompilerValueKind::Bool:
      if (semanticType.kind != RmodTypeKind::BuiltIn ||
          semanticType.builtInKind != RmodBuiltInType::Boolean) {
        return setError(error, "Bool slot does not use structural built-in Boolean");
      }
      physicalType = VmValueType::Bool;
      return true;
    case RmodCompilerValueKind::U8:
      if (semanticType.kind != RmodTypeKind::BuiltIn ||
          semanticType.builtInKind != RmodBuiltInType::UInt8) {
        return setError(error, "U8 slot does not use structural built-in UInt8");
      }
      physicalType = VmValueType::U8;
      return true;
    case RmodCompilerValueKind::F32:
      if (semanticType.kind != RmodTypeKind::BuiltIn ||
          semanticType.builtInKind != RmodBuiltInType::Float32) {
        return setError(error, "F32 slot does not use structural built-in Float32");
      }
      physicalType = VmValueType::F32;
      return true;
    case RmodCompilerValueKind::I64:
      if (semanticType.kind != RmodTypeKind::BuiltIn ||
          semanticType.builtInKind != RmodBuiltInType::Int64) {
        return setError(error, "I64 slot does not use structural built-in Int64");
      }
      physicalType = VmValueType::I64;
      return true;
    case RmodCompilerValueKind::F64:
      if (semanticType.kind != RmodTypeKind::BuiltIn ||
          semanticType.builtInKind != RmodBuiltInType::Float64) {
        return setError(error, "F64 slot does not use structural built-in Float64");
      }
      physicalType = VmValueType::F64;
      return true;
    case RmodCompilerValueKind::Reference:
      switch (semanticType.kind) {
        case RmodTypeKind::Array:
          physicalType = VmValueType::Array;
          return true;
        case RmodTypeKind::Nominal:
        case RmodTypeKind::Constructed:
          physicalType = VmValueType::Object;
          return true;
        case RmodTypeKind::BuiltIn:
          if (semanticType.builtInKind == RmodBuiltInType::String) {
            physicalType = VmValueType::String;
            return true;
          }
          if (semanticType.builtInKind == RmodBuiltInType::Object ||
              semanticType.builtInKind == RmodBuiltInType::BigInt) {
            physicalType = VmValueType::Object;
            return true;
          }
          break;
        case RmodTypeKind::Union:
          physicalType = VmValueType::Object;
          return true;
        case RmodTypeKind::StringChoice:
          physicalType = VmValueType::String;
          return true;
        case RmodTypeKind::Tuple:
          physicalType = VmValueType::Object;
          return true;
        case RmodTypeKind::Shape:
        case RmodTypeKind::ShapeRecursion:
          // The loader refuses a shape as a slot's type (VM-LOAD-016(3)).
          physicalType = VmValueType::Object;
          return true;
        case RmodTypeKind::Function:
          break;
      }
      return setError(error, "Reference slot has a non-reference semantic type");
    case RmodCompilerValueKind::Handle:
      physicalType = VmValueType::Handle;
      return true;
    case RmodCompilerValueKind::Capability:
      if (semanticType.kind != RmodTypeKind::Nominal &&
          semanticType.kind != RmodTypeKind::Constructed) {
        return setError(error, "Capability slot has a non-nominal semantic type");
      }
      physicalType = VmValueType::Cap;
      return true;
    case RmodCompilerValueKind::TypeWitness:
      if (semanticType.kind != RmodTypeKind::BuiltIn ||
          semanticType.builtInKind != RmodBuiltInType::RuntimeTypeId) {
        return setError(
            error,
            "typeWitness slot does not use structural built-in RuntimeTypeId");
      }
      physicalType = VmValueType::TypeId;
      return true;
    case RmodCompilerValueKind::Address:
      return setError(error, std::string(context) + " slot is of " + kRetiredFrame);
  }
  return setError(error, "value slot kind is invalid");
}

bool readRmodValueSlots(SectionCursor& cursor,
                             const ModuleImage& image,
                             uint32_t expectedCount,
                             std::vector<RmodValueSlotDescriptor>& slots,
                             std::string_view tableName,
                             std::string* error) {
  size_t count = 0;
  if (!readRmodCount(
          cursor,
          1,
          std::numeric_limits<uint32_t>::max(),
          count,
          std::string(tableName) + " descriptor count",
          error)) {
    return false;
  }
  if (count != expectedCount) {
    return setError(
        error,
        std::string(tableName) +
            " descriptor count does not match its declared count");
  }

  slots.resize(count);
  std::vector<size_t> entries;
  std::set<std::tuple<uint8_t, uint32_t, RmodNullability, uint8_t>> seen;
  for (size_t index = 0; index < count; ++index) {
    uint32_t entry = 0;
    if (!cursor.readU32(entry) || entry > entries.size())
      return setError(error, "invalid slot descriptor index");
    if (entry) {
      slots[index] = slots[entries[entry - 1]];
      continue;
    }
    uint8_t kind = 0;
    uint8_t role = 0;
    auto& slot = slots[index];
    if (!cursor.readU8(kind) ||
        kind == 4 || kind > static_cast<uint8_t>(RmodCompilerValueKind::F64)) {
      return setError(error, "FUNCTIONS value slot descriptor is invalid");
    }
    if (!readRmodClosedTypeUse(cursor, slot.semanticType, error))
      return false;
    if (!cursor.readU8(role) ||
        role > static_cast<uint8_t>(RmodValueSlotRole::Transport)) {
      return setError(error, "FUNCTIONS value slot role is invalid");
    }
    slot.kind = static_cast<RmodCompilerValueKind>(kind);
    slot.role = static_cast<RmodValueSlotRole>(role);
    if (!seen.emplace(kind, slot.semanticType.typeIndex, slot.semanticType.nullability, role).second)
      return setError(error, "duplicate slot descriptor definition");
    entries.push_back(index);
    if (!validateRmodClosedTypeUse(image, slot.semanticType, tableName, error))
      return false;
  }
  return true;
}

bool readRmodFunctionIdentity(SectionCursor& cursor,
                                   const ModuleImage& image,
                                   RmodFunctionIdentity& identity,
                                   std::string* error) {
  uint8_t ownerKind = 0;
  if (!cursor.readU8(ownerKind) ||
      ownerKind > static_cast<uint8_t>(RmodFunctionOwnerKind::Type)) {
    return setError(error, "function owner kind is invalid");
  }
  identity.ownerKind = static_cast<RmodFunctionOwnerKind>(ownerKind);

  if (identity.ownerKind == RmodFunctionOwnerKind::Namespace) {
    size_t namespaceCount = 0;
    if (!cursor.readU32(identity.ownerModuleSid))
      return setError(error, "function namespace owner is truncated");
    if (!readRmodCount(
            cursor,
            1,
            std::numeric_limits<uint32_t>::max(),
            namespaceCount,
            "function namespace count",
            error)) {
      return false;
    }
    if (identity.ownerModuleSid >= image.stringPool.size() ||
        image.stringPool[identity.ownerModuleSid] != image.stringPool[image.moduleNameSid]) {
      return setError(error, "function namespace owner is not the current module");
    }
    identity.namespacePath.resize(namespaceCount);
    for (auto& sid : identity.namespacePath) {
      if (!cursor.readU32(sid) || sid >= image.stringPool.size()) {
        return setError(error, "function namespace SID is invalid");
      }
    }
  } else {
    if (!cursor.readU32(identity.ownerTypeIndex) ||
        identity.ownerTypeIndex >= image.rmodTypes.size()) {
      return setError(error, "function owner type index is out of range");
    }
    const auto& ownerType = image.rmodTypes[identity.ownerTypeIndex];
    if (ownerType.kind != RmodTypeKind::Nominal ||
        image.stringPool[ownerType.moduleIdentitySid] != image.stringPool[image.moduleNameSid]) {
      return setError(error, "function type owner is not a current-module nominal type");
    }
    if (ownerType.genericArity != 0)
      return setError(error, "ordinary function is owned by a generic type");
  }

  uint8_t declarationKind = 0;
  if (!cursor.readU32(identity.nameSid) || identity.nameSid >= image.stringPool.size() ||
      image.stringPool[identity.nameSid].empty() || !cursor.readU8(declarationKind) ||
      !cursor.readU32(identity.declaredGenericArity)) {
    return setError(error, "function identity is invalid");
  }
  switch (declarationKind) {
    case 0:
    case 1:
    case 2:
      identity.declarationKind =
          static_cast<RmodSymbolDeclarationKind>(declarationKind);
      break;
    case 3:
      identity.declarationKind = RmodSymbolDeclarationKind::Constructor;
      break;
    default:
      return setError(error, "function identity is invalid");
  }
  if (identity.declaredGenericArity != 0)
    return setError(error, "ordinary function has non-zero generic arity");
  if (identity.ownerKind == RmodFunctionOwnerKind::Namespace &&
      identity.declarationKind != RmodSymbolDeclarationKind::FreeFunction) {
    return setError(error, "namespace-owned function is not a free function");
  }
  if (identity.ownerKind == RmodFunctionOwnerKind::Type &&
      identity.declarationKind == RmodSymbolDeclarationKind::FreeFunction) {
    return setError(error, "type-owned function is not a method");
  }
  return true;
}

bool readRmodFunctionSignature(SectionCursor& cursor,
                                    const ModuleImage& image,
                                    RmodFunctionSignature& signature,
                                    std::string* error) {
  size_t parameterCount = 0;
  if (!readRmodCount(
          cursor,
          4,
          std::numeric_limits<uint32_t>::max(),
          parameterCount,
          "function parameter count",
          error)) {
    return false;
  }
  signature.parameters.resize(parameterCount);
  for (auto& parameter : signature.parameters) {
    uint8_t passing = 0;
    uint8_t mutability = 0;
    if (!readRmodClosedTypeUse(cursor, parameter.type, error) ||
        !cursor.readU8(passing) ||
        passing > static_cast<uint8_t>(RmodPassStyle::RefMut) ||
        !cursor.readU8(mutability) ||
        mutability > static_cast<uint8_t>(RmodMutability::Mutable)) {
      return setError(error, "function parameter is invalid");
    }
    if (!validateRmodClosedTypeUse(image, parameter.type, "function parameter", error))
      return false;
    parameter.passing = static_cast<RmodPassStyle>(passing);
    parameter.mutability = static_cast<RmodMutability>(mutability);
  }
  if (!readRmodClosedTypeUse(cursor, signature.returnType, error) ||
      !validateRmodClosedTypeUse(
          image, signature.returnType, "function return", error)) {
    return false;
  }
  return true;
}

bool readRmodFunctionFrame(SectionCursor& cursor,
                                const ModuleImage& image,
                                const RmodFunctionIdentity& identity,
                                const RmodFunctionSignature& signature,
                                RmodFunctionFrame& frame,
                                std::string* error) {
  if (!cursor.readU32(frame.registerCount) || !cursor.readU32(frame.localCount) ||
      !cursor.readU32(frame.argumentCount) || !cursor.readU32(frame.localMemorySize) ||
      !cursor.readU32(frame.returnMemorySize)) {
    return setError(error, "failed to read function frame");
  }
  if (frame.registerCount > std::numeric_limits<uint16_t>::max() ||
      frame.localCount > std::numeric_limits<uint16_t>::max() ||
      frame.argumentCount > std::numeric_limits<uint16_t>::max()) {
    return setError(error, "function frame exceeds the VM u16 ABI");
  }
  if (!verifyFrameSlotCount(image, identity.nameSid, frame.registerCount, frame.localCount, error))
    return false;
  if (frame.argumentCount > frame.localCount ||
      frame.argumentCount != rmodPhysicalArgumentCount(
          identity, signature.parameters.size())) {
    return setError(error, "function argument count does not match its signature");
  }
  if (!readRmodValueSlots(
          cursor, image, frame.registerCount, frame.registers, "register", error) ||
      !readRmodValueSlots(
          cursor, image, frame.localCount, frame.locals, "local", error)) {
    return false;
  }

  if (!readLocalStorage(cursor, frame.localCount, frame.localStorage, error))
    return false;
  size_t referenceCount = 0;
  if (!readRmodCount(
          cursor,
          1,
          std::numeric_limits<uint32_t>::max(),
          referenceCount,
          "local memory reference-offset count",
          error)) {
    return false;
  }
  frame.localMemoryReferenceOffsets.resize(referenceCount);
  for (auto& offset : frame.localMemoryReferenceOffsets) {
    if (!cursor.readU32(offset))
      return setError(error, "failed to read local memory reference offset");
  }
  return true;
}

bool readRmodFunctionBody(SectionCursor& cursor,
                               RmodFunctionBody& body,
                               std::string* error) {
  uint64_t codeSize = 0;
  if (!cursor.readVarU(codeSize) || codeSize > std::numeric_limits<uint32_t>::max())
    return setError(error, "function code size is invalid");
  body.codeSize = static_cast<uint32_t>(codeSize);

  size_t tryCount = 0;
  if (!readRmodCount(
          cursor,
          4,
          std::numeric_limits<uint32_t>::max(),
          tryCount,
          "try region count",
          error)) {
    return false;
  }
  body.tryRegions.resize(tryCount);
  for (auto& region : body.tryRegions) {
    if (!cursor.readU32(region.startPc) || !cursor.readU32(region.endPc) ||
        !cursor.readU32(region.handlerRangeStart) ||
        !cursor.readU32(region.handlerRangeCount)) {
      return setError(error, "failed to read try region");
    }
  }

  size_t handlerCount = 0;
  if (!readRmodCount(
          cursor,
          3,
          std::numeric_limits<uint32_t>::max(),
          handlerCount,
          "exception handler count",
          error)) {
    return false;
  }
  body.handlers.resize(handlerCount);
  for (auto& handler : body.handlers) {
    uint8_t kind = 0;
    uint8_t hasCatchType = 0;
    if (!cursor.readU8(kind) ||
        kind > static_cast<uint8_t>(RmodExceptionHandlerKind::Finally) ||
        !cursor.readU32(handler.handlerPc) || !cursor.readU8(hasCatchType) ||
        hasCatchType > 1) {
      return setError(error, "exception handler is invalid");
    }
    handler.kind = static_cast<RmodExceptionHandlerKind>(kind);
    if (hasCatchType != 0) {
      uint16_t catchCode = 0;
      if (!cursor.readU16(catchCode) || !isRmodCodeOperandShape(catchCode)) {
        return setError(error, "exception handler trap code is invalid");
      }
      handler.catchCode = catchCode;
    }
    if (handler.kind == RmodExceptionHandlerKind::Catch && !handler.catchCode)
      return setError(error, "catch handler has no trap code");
    if (handler.kind == RmodExceptionHandlerKind::Finally && handler.catchCode)
      return setError(error, "finally handler has a trap code");
  }

  size_t debugCount = 0;
  if (!readRmodCount(
          cursor,
          5,
          std::numeric_limits<uint32_t>::max(),
          debugCount,
          "debug span count",
          error)) {
    return false;
  }
  body.debugSpans.resize(debugCount);
  for (auto& span : body.debugSpans) {
    if (!readSpanRange(cursor, span) ||
        !cursor.readU32(span.documentSid) || !cursor.readU32(span.sourceStart) ||
        !cursor.readU32(span.sourceLength)) {
      return setError(error, "failed to read debug span");
    }
  }
  return true;
}

bool isInstructionBoundary(const std::vector<uint32_t>& boundaries,
                           uint32_t offset,
                           uint32_t codeSize,
                           bool allowEnd) {
  if (allowEnd && offset == codeSize)
    return true;
  return std::binary_search(boundaries.begin(), boundaries.end(), offset);
}

bool validateRmodFunctionBody(const ModuleImage& image,
                                   const RmodFunctionRecord& record,
                                   const VmFunction& function,
                                   std::string* error) {
  if (function.code.empty())
    return setError(error, "ordinary function has no bytecode");

  std::vector<uint32_t> boundaries;
  std::vector<DecodedInst> instructions;
  uint32_t pc = 0;
  while (pc < function.code.size()) {
    DecodedInst instruction{};
    DecodeError decodeError = DecodeError::None;
    if (!decodeInst(function.code, pc, instruction, decodeError) || !isFileOp(instruction.op)) {
      return setError(
          error,
          decodeError != DecodeError::Truncated
              ? "function uses " + invalidOpText(instruction.opByte)
              : "function contains a truncated opcode");
    }
    boundaries.push_back(instruction.startPc);
    instructions.push_back(instruction);
  }

  if (!validateRmodTypeOperands(instructions, record.body.patches, image.stringPool.size(), error))
    return false;

  for (const auto& instruction : instructions) {
    if (instruction.op == Op::BOOL_CONST && instruction.imm8 > 1)
      return setError(error, "function has a non-boolean BOOL_CONST immediate");
    if (instruction.op == Op::BR || instruction.op == Op::BR_TRUE ||
        instruction.op == Op::BR_FALSE ||
        instruction.op == Op::TRY_ELEM || instruction.op == Op::TRY_UNIT || instruction.op == Op::ENTER_FINALLY ||
        instruction.op == Op::RETHROW_HANDLER) {
      const auto target = static_cast<int64_t>(instruction.nextPc) + instruction.imm;
      if (target < 0 || target > std::numeric_limits<uint32_t>::max() ||
          !isInstructionBoundary(
              boundaries,
              static_cast<uint32_t>(target),
              static_cast<uint32_t>(function.code.size()),
              false)) {
        return setError(error, "function branch target is not an instruction boundary");
      }
    }
  }

  std::unordered_set<uint32_t> templateCallOffsets;
  for (const auto& patch : record.body.patches) {
    if (patch.kind != RmodBodyPatchKind::CallTemplate)
      continue;
    if (!templateCallOffsets.insert(patch.instructionOffset).second) {
      return setError(
          error, "function has a duplicate CallTemplate patch site");
    }
    const auto instruction = std::find_if(
        instructions.begin(),
        instructions.end(),
        [&](const DecodedInst& candidate) {
          return candidate.startPc == patch.instructionOffset;
        });
    if (instruction == instructions.end() || instruction->op != Op::CALL ||
        instruction->a != std::numeric_limits<uint16_t>::max()) {
      return setError(
          error,
          "CallTemplate patch does not target a CALL sentinel");
    }
  }
  for (const auto& instruction : instructions) {
    if (instruction.op == Op::CALL &&
        instruction.a == std::numeric_limits<uint16_t>::max() &&
        !templateCallOffsets.contains(instruction.startPc)) {
      return setError(
          error, "function has an unpatched CALL sentinel");
    }
  }
  // spec: VM-GEN-011(3) — a VirtualTemplate patch targets a CALL_VIRT with
  // flags 1, and every such call has exactly one.
  std::unordered_set<uint32_t> virtualCallOffsets;
  for (const auto& patch : record.body.patches) {
    if (patch.kind != RmodBodyPatchKind::VirtualTemplate)
      continue;
    // The instructions are in program-counter order, so each patch is found
    // by bisection: a scan per patch would be quadratic in the body's size.
    const auto instruction = std::lower_bound(
        instructions.begin(), instructions.end(), patch.instructionOffset,
        [](const DecodedInst& candidate, uint32_t offset) { return candidate.startPc < offset; });
    if (!virtualCallOffsets.insert(patch.instructionOffset).second || instruction == instructions.end() ||
        instruction->startPc != patch.instructionOffset ||
        instruction->op != Op::CALL_VIRT_WINDOW || instruction->c != 1) {
      return setError(error, "VirtualTemplate patch does not target a generic CALL_VIRT");
    }
  }
  for (const auto& instruction : instructions) {
    if (instruction.op == Op::CALL_VIRT_WINDOW && instruction.c == 1 &&
        !virtualCallOffsets.contains(instruction.startPc)) {
      return setError(error, "function has a generic CALL_VIRT without its VirtualTemplate patch");
    }
  }


  for (const auto& handler : record.body.handlers) {
    if (!isInstructionBoundary(
            boundaries,
            handler.handlerPc,
            static_cast<uint32_t>(function.code.size()),
            false)) {
      return setError(error, "handler offset is not an instruction boundary");
    }
    if (handler.kind == RmodExceptionHandlerKind::Catch && !handler.catchCode)
      return setError(error, "catch handler has no trap code");
    if (handler.kind == RmodExceptionHandlerKind::Finally && handler.catchCode)
      return setError(error, "finally handler has a trap code");
  }

  for (const auto& region : record.body.tryRegions) {
    if (!isInstructionBoundary(
            boundaries,
            region.startPc,
            static_cast<uint32_t>(function.code.size()),
            false) ||
        !isInstructionBoundary(
            boundaries,
            region.endPc,
            static_cast<uint32_t>(function.code.size()),
            true) ||
        region.startPc >= region.endPc || region.handlerRangeStart >
            std::numeric_limits<uint16_t>::max() ||
        region.handlerRangeCount > std::numeric_limits<uint16_t>::max() ||
        static_cast<uint64_t>(region.handlerRangeStart) + region.handlerRangeCount >
            record.body.handlers.size()) {
      return setError(error, "try region is invalid");
    }
  }

  for (const auto& span : record.body.debugSpans) {
    if (!isInstructionBoundary(
            boundaries,
            span.pcStart,
            static_cast<uint32_t>(function.code.size()),
            false) ||
        !isInstructionBoundary(
            boundaries,
            span.pcEnd,
            static_cast<uint32_t>(function.code.size()),
            true) ||
        span.pcStart >= span.pcEnd || span.documentSid >= image.stringPool.size() ||
        static_cast<uint64_t>(span.sourceStart) + span.sourceLength >
            std::numeric_limits<uint32_t>::max()) {
      return setError(error, "debug span is invalid");
    }
  }
  return true;
}

bool projectRmodFunction(ModuleImage& image,
                              size_t functionIndex,
                              uint64_t codeOffset,
                              const std::vector<uint8_t>& data,
                              const SectionDirEntry& codeSection,
                              std::string* error) {
  const auto& record = image.rmodFunctions[functionIndex];
  auto& function = image.functions[functionIndex];
  function.name = image.stringPool[record.identity.nameSid];
  if (const auto* library = image.sourceOrigin(record.identity))
    function.originModuleSid = library->nameSid;
  if (record.identity.ownerKind == RmodFunctionOwnerKind::Namespace) {
    function.namespacePath.reserve(record.identity.namespacePath.size());
    for (const auto sid : record.identity.namespacePath)
      function.namespacePath.emplace_back(sid);
  }

  function.regCount = static_cast<uint16_t>(record.frame.registerCount);
  function.localCount = static_cast<uint16_t>(record.frame.localCount);
  function.argCount = static_cast<uint16_t>(record.frame.argumentCount);
  if (usesFrameMemory(record.frame.localMemorySize, record.frame.returnMemorySize, record.frame.localStorage))
    return setError(error, "function '" + function.name + "' has " + kRetiredFrame);
  // spec: VM-VER-019 — the sites that name their
  // signature, for the verifier; the loader resolves them.
  recordClosureSitePcs(record.body.indirectCalls, function.closureSites);
  function.regTypes.resize(record.frame.registers.size());
  function.regRoles.resize(record.frame.registers.size());
  for (size_t index = 0; index < record.frame.registers.size(); ++index) {
    if (!projectRmodValueType(
            image,
            record.frame.registers[index],
            function.regTypes[index],
            "register",
            error)) {
      return false;
    }
    function.regRoles[index] = record.frame.registers[index].role;
  }
  function.localTypes.resize(record.frame.locals.size());
  function.localRoles.resize(record.frame.locals.size());
  for (size_t index = 0; index < record.frame.locals.size(); ++index) {
    if (!projectRmodValueType(
            image,
            record.frame.locals[index],
            function.localTypes[index],
            "local",
            error)) {
      return false;
    }
    function.localRoles[index] = record.frame.locals[index].role;
  }

  const auto begin = static_cast<uint64_t>(codeSection.offset) + codeOffset;
  const auto end = begin + record.body.codeSize;
  function.code.assign(
      data.begin() + static_cast<ptrdiff_t>(begin),
      data.begin() + static_cast<ptrdiff_t>(end));

  function.tryRegions.resize(record.body.tryRegions.size());
  for (size_t index = 0; index < record.body.tryRegions.size(); ++index) {
    const auto& source = record.body.tryRegions[index];
    auto& target = function.tryRegions[index];
    target.startPc = source.startPc;
    target.endPc = source.endPc;
    target.handlerStart = static_cast<uint16_t>(source.handlerRangeStart);
    target.handlerCount = static_cast<uint16_t>(source.handlerRangeCount);
  }
  function.handlers.resize(record.body.handlers.size());
  for (size_t index = 0; index < record.body.handlers.size(); ++index) {
    const auto& source = record.body.handlers[index];
    auto& target = function.handlers[index];
    target.kind = source.kind == RmodExceptionHandlerKind::Catch
        ? VmFunction::HandlerKind::Catch
        : VmFunction::HandlerKind::Finally;
    target.handlerPc = source.handlerPc;
    target.catchCode = source.catchCode.value_or(0);
  }
  function.debug.spans.resize(record.body.debugSpans.size());
  for (size_t index = 0; index < record.body.debugSpans.size(); ++index) {
    const auto& source = record.body.debugSpans[index];
    auto& target = function.debug.spans[index];
    target.pcStart = source.pcStart;
    target.pcEnd = source.pcEnd;
    target.span.source = SourceCodeId(source.documentSid + 1);
    target.span.start = source.sourceStart;
    target.span.end = source.sourceStart + source.sourceLength;
  }
  return validateRmodFunctionBody(image, record, function, error);
}

bool readRmodFunctions(
    const std::vector<uint8_t>& data,
    const SectionDirEntry& functionsSection,
    const std::optional<SectionDirEntry>& codeSection,
    ModuleImage& image,
    std::string* error, LoadDetails* details) {
  SectionCursor cursor(data, functionsSection);
  cursor.compact = true;
  uint16_t version = 0;
  uint16_t flags = 0;
  if (!cursor.readU16(version) || version != kRmodFunctionSchemaVersion)
    return setError(error, "FUNCTIONS schema version is unsupported");
  if (!cursor.readU16(flags) || flags != 0)
    return setError(error, "FUNCTIONS section flags are unsupported");

  size_t functionCount = 0;
  if (!readRmodCount(
          cursor, 1, 65536, functionCount, "function count", error)) {
    return false;
  }
  image.rmodFunctions.resize(functionCount);
  image.functions.resize(functionCount);
  uint64_t totalCodeSize = 0;
  for (auto& record : image.rmodFunctions) {
    if (!readRmodFunctionIdentity(cursor, image, record.identity, error) ||
        !readRmodFunctionSignature(cursor, image, record.signature, error) ||
        !readRmodFunctionFrame(
            cursor, image, record.identity, record.signature, record.frame, error) ||
        !readRmodFunctionBody(cursor, record.body, error)) {
      return false;
    }
    if (!readRmodBodyLinks(cursor, image, record.body, error))
      return false;
    if (!readRmodIndirectCallEvidence(
            cursor,
            image,
            record.body.indirectCalls,
            "function",
            error)) {
      return false;
    }
    totalCodeSize += record.body.codeSize;
    if (totalCodeSize > std::numeric_limits<uint32_t>::max())
      return setError(error, "function code sizes overflow the CODE section");
  }
  if (!cursor.atEnd())
    return setError(error, "FUNCTIONS contains trailing payload bytes");

  if (totalCodeSize == 0) {
    if (codeSection)
      return setError(error, "module with no function code must omit CODE");
    if (functionCount != 0)
      return setError(error, "ordinary function has no bytecode");
    return true;
  }
  if (!codeSection)
    return setError(error, "FUNCTIONS declares code but CODE is missing");
  if (codeSection->size != totalCodeSize)
    return setError(error, "CODE size does not match FUNCTIONS declarations");

  uint64_t codeOffset = 0;
  for (size_t index = 0; index < functionCount; ++index) {
    if (!projectRmodFunction(
            image, index, codeOffset, data, *codeSection, error)) {
      return false;
    }
    codeOffset += image.rmodFunctions[index].body.codeSize;
  }
  for (size_t index = 0; index < image.functions.size(); ++index) {
    const auto& record = image.rmodFunctions[index];
    const bool hasTemplateCall = std::any_of(
        record.body.patches.begin(),
        record.body.patches.end(),
        [](const RmodBodyPatchSite& patch) {
          // A generic virtual call names a site the loader resolves (VM-GEN-011).
          return patch.kind == RmodBodyPatchKind::CallTemplate ||
              patch.kind == RmodBodyPatchKind::VirtualTemplate;
        });
    bool hasCallableImport = false;
    uint32_t pc = 0;
    while (pc < image.functions[index].code.size()) {
      DecodedInst instruction{};
      DecodeError decodeError{DecodeError::None};
      if (!decodeInst(image.functions[index].code, pc, instruction, decodeError)) {
        return setError(error, "function import scan failed to decode bytecode");
      }
      // An indirect call names a type the loader resolves, so it is verified at
      // load, as imports are.
      if (instruction.op == Op::CALL_IMPORT_WINDOW ||
          instruction.op == Op::CALL_NATIVE ||
          isIndirectWindow(instruction.op)) {
        hasCallableImport = true;
        break;
      }
    }
    const bool hasTokenRelocation = std::any_of(
        record.body.relocations.begin(), record.body.relocations.end(),
        [](const RmodBodyRelocationSite& relocation) {
          return relocation.kind == RmodBodyRelocationKind::TokenIndex;
        });
    if (hasTemplateCall || hasCallableImport || hasTokenRelocation)
      continue;
    const auto& function = image.functions[index];
    std::string verificationError;
    if (!verifyFunction(image, function, &verificationError, details)) {
      if (details)
        details->stage = "verify";
      return setError(
          error,
          "function failed VM verification: " + verificationError);
    }
  }
  return true;
}

constexpr size_t kMaximumRmodContractTypeDepth = 512;

// spec: CONTRACT-DISCIPLINE-003(2)
bool readRmodContractHeader(SectionCursor& cursor,
                                 std::string_view sectionName,
                                 std::string* error) {
  uint16_t version = 0;
  uint16_t flags = 0;
  if (!cursor.readU16(version) || version != 1) {
    return setError(
        error, std::string(sectionName) + " schema version is unsupported");
  }
  if (!cursor.readU16(flags) || flags != 0) {
    return setError(
        error, std::string(sectionName) + " section flags are unsupported");
  }
  return true;
}

bool readRmodExportsHeader(SectionCursor& cursor,
                          uint16_t& version,
                          std::string* error) {
  uint16_t flags = 0;
  if (!cursor.readU16(version) || (version != kRmodExportsSchemaVersion && version != kRmodExportsDefaultsSchemaVersion &&
                                   version != kRmodExportsObligationsSchemaVersion && version != kRmodReExportSchemaVersion)) {
    return setError(error,
                    "EXPORTS schema version is unsupported");
  }
  if (!cursor.readU16(flags) || flags != 0) {
    return setError(error,
                    "EXPORTS section flags are unsupported");
  }
  return true;
}

bool readRmodContractCount(SectionCursor& cursor,
                                uint64_t minimumItemSize,
                                size_t& count,
                                std::string_view context,
                                std::string* error) {
  uint64_t wireCount = 0;
  if (!cursor.readVarU(wireCount))
    return setError(error, "failed to read " + std::string(context));
  if (wireCount > std::numeric_limits<size_t>::max() ||
      (minimumItemSize != 0 && wireCount > cursor.remaining() / minimumItemSize)) {
    return setError(error, std::string(context) + " cannot fit in its section");
  }
  count = static_cast<size_t>(wireCount);
  return true;
}

bool rmodSidValuesEqual(const ModuleImage& image, uint32_t left, uint32_t right) {
  return left < image.stringPool.size() && right < image.stringPool.size() &&
      image.stringPool[left] == image.stringPool[right];
}

bool rmodNamespaceValuesEqual(const ModuleImage& image,
                                   const std::vector<uint32_t>& left,
                                   const std::vector<uint32_t>& right) {
  if (left.size() != right.size())
    return false;
  for (size_t index = 0; index < left.size(); ++index) {
    if (!rmodSidValuesEqual(image, left[index], right[index]))
      return false;
  }
  return true;
}

bool isCurrentRmodOwner(const ModuleImage& image,
                             const RmodSymbolIdentity& identity) {
  if (identity.ownerKind == RmodFunctionOwnerKind::Namespace)
    return rmodSidValuesEqual(image, identity.ownerModuleSid, image.moduleNameSid);
  if (identity.ownerTypeIndex >= image.rmodTypes.size())
    return false;
  const auto& owner = image.rmodTypes[identity.ownerTypeIndex];
  return owner.kind == RmodTypeKind::Nominal &&
      rmodSidValuesEqual(image, owner.moduleIdentitySid, image.moduleNameSid);
}

// spec: RMOD-IDENTITY-002(2)
bool readRmodContractSymbolIdentity(SectionCursor& cursor,
                                         const ModuleImage& image,
                                         RmodSymbolIdentity& identity,
                                         std::string_view context,
                                         std::string* error) {
  uint8_t ownerKind = 0;
  if (!cursor.readU8(ownerKind) ||
      ownerKind > static_cast<uint8_t>(RmodFunctionOwnerKind::Type)) {
    return setError(error, std::string(context) + " owner kind is invalid");
  }
  identity.ownerKind = static_cast<RmodFunctionOwnerKind>(ownerKind);
  if (identity.ownerKind == RmodFunctionOwnerKind::Namespace) {
    size_t segmentCount = 0;
    if (!cursor.readU32(identity.ownerModuleSid))
      return setError(error, "symbol owner module SID is truncated");
    if (identity.ownerModuleSid >= image.stringPool.size() ||
        image.stringPool[identity.ownerModuleSid].empty()) {
      return setError(error, "symbol owner module SID is invalid");
    }
    if (!readRmodContractCount(
            cursor, cursor.compact ? 1 : 4, segmentCount, std::string(context) + " namespace count", error)) {
      return false;
    }
    identity.namespacePath.resize(segmentCount);
    for (auto& sid : identity.namespacePath) {
      if (!cursor.readU32(sid) || sid >= image.stringPool.size() ||
          image.stringPool[sid].empty()) {
        return setError(
            error, std::string(context) + " namespace SID is invalid");
      }
    }
  } else {
    if (!cursor.readU32(identity.ownerTypeIndex) ||
        identity.ownerTypeIndex >= image.rmodTypes.size() ||
        image.rmodTypes[identity.ownerTypeIndex].kind != RmodTypeKind::Nominal) {
      return setError(
          error, std::string(context) + " owner type is invalid");
    }
  }

  uint8_t declarationKind = 0;
  if (!cursor.readU32(identity.nameSid) || identity.nameSid >= image.stringPool.size() ||
      image.stringPool[identity.nameSid].empty() || !cursor.readU8(declarationKind) ||
      declarationKind > static_cast<uint8_t>(RmodSymbolDeclarationKind::Constructor) ||
      !cursor.readU32(identity.declaredGenericArity)) {
    return setError(error, std::string(context) + " identity is invalid");
  }
  identity.declarationKind =
      static_cast<RmodSymbolDeclarationKind>(declarationKind);
  if (identity.ownerKind == RmodFunctionOwnerKind::Namespace &&
      (identity.declarationKind == RmodSymbolDeclarationKind::StaticMethod ||
       identity.declarationKind == RmodSymbolDeclarationKind::InstanceMethod ||
       identity.declarationKind == RmodSymbolDeclarationKind::Constructor)) {
    return setError(error, "namespace-owned symbol cannot be a method");
  }
  if (identity.ownerKind == RmodFunctionOwnerKind::Type &&
      identity.declarationKind == RmodSymbolDeclarationKind::FreeFunction) {
    return setError(error, "type-owned symbol cannot be a free function");
  }
  return true;
}

bool readRmodGenericParameters(
    SectionCursor& cursor,
    std::vector<RmodGenericParameterDeclaration>& parameters,
    std::string_view context,
    std::string* error) {
  size_t count = 0;
  if (!readRmodContractCount(
          cursor, 5, count, std::string(context) + " generic parameter count", error)) {
    return false;
  }
  parameters.resize(count);
  uint32_t nextType = 0;
  uint32_t nextFunction = 0;
  bool sawFunctionParameter = false;
  for (auto& parameter : parameters) {
    uint8_t owner = 0;
    if (!cursor.readU8(owner) ||
        owner > static_cast<uint8_t>(RmodGenericParameterOwnerKind::Function) ||
        !cursor.readU32(parameter.ordinal)) {
      return setError(
          error, std::string(context) + " generic parameter is invalid");
    }
    parameter.ownerKind = static_cast<RmodGenericParameterOwnerKind>(owner);
    if (parameter.ownerKind == RmodGenericParameterOwnerKind::Function) {
      sawFunctionParameter = true;
    } else if (sawFunctionParameter) {
      return setError(
          error, std::string(context) +
              " generic parameter owner order is not");
    }
    auto& expected = parameter.ownerKind == RmodGenericParameterOwnerKind::Type
        ? nextType
        : nextFunction;
    if (parameter.ordinal != expected) {
      return setError(
          error, std::string(context) + " generic parameter ordinal is not");
    }
    ++expected;
  }
  return true;
}

bool readRmodContractClosedTypeUse(SectionCursor& cursor,
                                        const ModuleImage& image,
                                        RmodClosedTypeUse& type,
                                        std::string_view context,
                                        std::string* error) {
  if (!readRmodClosedTypeUse(cursor, type, error) ||
      !validateRmodClosedTypeUse(image, type, context, error)) {
    return false;
  }
  return true;
}

bool readRmodTypeReference(SectionCursor& cursor,
                                const ModuleImage& image,
                                RmodTypeReference& reference,
                                std::string_view context,
                                size_t depth,
                                std::string* error) {
  if (depth > kMaximumRmodContractTypeDepth) {
    return setError(
        error, std::string(context) + " type reference is nested too deeply");
  }
  uint8_t kind = 0;
  if (!cursor.readU8(kind) ||
      kind > static_cast<uint8_t>(RmodTypeReferenceKind::Function)) {
    return setError(
        error, std::string(context) + " type-reference kind is invalid");
  }
  reference.kind = static_cast<RmodTypeReferenceKind>(kind);
  uint8_t value = 0;
  switch (reference.kind) {
    case RmodTypeReferenceKind::Closed:
      return readRmodContractClosedTypeUse(
          cursor, image, reference.closedType, context, error);
    case RmodTypeReferenceKind::GenericParameter:
      if (!cursor.readU8(value) ||
          value > static_cast<uint8_t>(RmodGenericParameterOwnerKind::Function) ||
          !cursor.readU32(reference.genericOrdinal)) {
        return setError(error, "generic type reference is invalid");
      }
      reference.genericOwner = static_cast<RmodGenericParameterOwnerKind>(value);
      if (!cursor.readU8(value) || value > static_cast<uint8_t>(RmodNullability::Nullable))
        return setError(error, "generic type nullability is invalid");
      reference.nullability = static_cast<RmodNullability>(value);
      return true;
    case RmodTypeReferenceKind::Constructed: {
      if (!cursor.readU32(reference.definitionTypeIndex) ||
          reference.definitionTypeIndex >= image.rmodTypes.size() ||
          image.rmodTypes[reference.definitionTypeIndex].kind != RmodTypeKind::Nominal) {
        return setError(error, "constructed type definition is not nominal");
      }
      size_t argumentCount = 0;
      if (!readRmodContractCount(
              cursor, 1, argumentCount, std::string(context) + " argument count", error)) {
        return false;
      }
      if (argumentCount != image.rmodTypes[reference.definitionTypeIndex].genericArity)
        return setError(error, "constructed type argument count does not match arity");
      reference.components.resize(argumentCount);
      for (auto& argument : reference.components) {
        if (!readRmodTypeReference(
                cursor, image, argument, context, depth + 1, error)) {
          return false;
        }
      }
      if (!cursor.readU8(value) || value > static_cast<uint8_t>(RmodNullability::Nullable))
        return setError(error, "constructed type nullability is invalid");
      reference.nullability = static_cast<RmodNullability>(value);
      return true;
    }
    case RmodTypeReferenceKind::Array:
      reference.components.resize(1);
      if (!readRmodTypeReference(
              cursor, image, reference.components[0], context, depth + 1, error) ||
          !cursor.readU8(value) || value > static_cast<uint8_t>(RmodNullability::Nullable)) {
        return setError(error, "array type reference is invalid");
      }
      reference.nullability = static_cast<RmodNullability>(value);
      return true;
    case RmodTypeReferenceKind::Function: {
      reference.components.resize(1);
      if (!readRmodTypeReference(
              cursor, image, reference.components[0], context, depth + 1, error)) {
        return false;
      }
      size_t parameterCount = 0;
      if (!readRmodContractCount(
              cursor, 3, parameterCount, std::string(context) + " parameter count", error)) {
        return false;
      }
      reference.components.resize(parameterCount + 1);
      reference.parameterPassings.resize(parameterCount);
      reference.parameterMutabilities.resize(parameterCount);
      for (size_t index = 0; index < parameterCount; ++index) {
        uint8_t passing = 0;
        uint8_t mutability = 0;
        if (!readRmodTypeReference(
                cursor, image, reference.components[index + 1], context, depth + 1, error) ||
            !cursor.readU8(passing) ||
            passing > static_cast<uint8_t>(RmodPassStyle::RefMut) ||
            !cursor.readU8(mutability) ||
            mutability > static_cast<uint8_t>(RmodMutability::Mutable)) {
          return setError(error, "function type parameter is invalid");
        }
        reference.parameterPassings[index] = static_cast<RmodPassStyle>(passing);
        reference.parameterMutabilities[index] = static_cast<RmodMutability>(mutability);
      }
      if (!cursor.readU8(value) || value > static_cast<uint8_t>(RmodNullability::Nullable))
        return setError(error, "function type nullability is invalid");
      reference.nullability = static_cast<RmodNullability>(value);
      return true;
    }
  }
  return setError(error, "type reference kind is invalid");
}

bool readRmodContractSignature(SectionCursor& cursor,
                                    const ModuleImage& image,
                                    RmodContractSignature& signature,
                                    std::string_view context,
                                    std::string* error) {
  size_t count = 0;
  if (!readRmodContractCount(
          cursor, 3, count, std::string(context) + " parameter count", error)) {
    return false;
  }
  signature.parameters.resize(count);
  for (auto& parameter : signature.parameters) {
    uint8_t passing = 0;
    uint8_t mutability = 0;
    if (!readRmodTypeReference(cursor, image, parameter.type, context, 0, error) ||
        !cursor.readU8(passing) || passing > static_cast<uint8_t>(RmodPassStyle::RefMut) ||
        !cursor.readU8(mutability) ||
        mutability > static_cast<uint8_t>(RmodMutability::Mutable)) {
      return setError(error, "contract signature parameter is invalid");
    }
    parameter.passing = static_cast<RmodPassStyle>(passing);
    parameter.mutability = static_cast<RmodMutability>(mutability);
  }
  return readRmodTypeReference(
      cursor, image, signature.returnType, context, 0, error);
}

bool readRmodOperandLocation(SectionCursor& cursor,
                                  RmodOperandLocation& location,
                                  std::string_view context,
                                  std::string* error) {
  if (!cursor.readU32(location.instructionOffset) ||
      !cursor.readU8(location.operandOrdinal)) {
    return setError(
        error, std::string(context) + " operand location is truncated");
  }
  return true;
}

// spec: RMOD-TEMPLATE-004(1)
bool readRmodCallableBinding(SectionCursor& cursor,
                                  ModuleImage& image,
                                  RmodCallableBindingRecipe& recipe,
                                  std::string_view context,
                                  std::string* error,
                                  bool allowInherited) {
  uint8_t kind = 0;
  if (!cursor.readU8(kind) ||
      kind > static_cast<uint8_t>(RmodCallableBindingKind::Inherited)) {
    return setError(
        error, std::string(context) + " callable recipe kind is invalid");
  }
  recipe.kind = static_cast<RmodCallableBindingKind>(kind);
  // Kind 2 binds a class template's base slot: only a vtable or an
  // interface-dispatch entry may name it, and it has no payload.
  if (recipe.kind == RmodCallableBindingKind::Inherited) {
    if (!allowInherited) {
      return setError(
          error,
          std::string(context) +
              " callable recipe kind Inherited is valid only in a class "
              "template's dispatch");
    }
    return true;
  }
  if (recipe.kind == RmodCallableBindingKind::Closed) {
    return readRmodContractSymbolIdentity(
        cursor, image, recipe.function, context, error);
  }
  if (!cursor.readU32(recipe.instantiationIndex) ||
      recipe.instantiationIndex >= image.rmodInstantiations.size()) {
    return setError(
        error, std::string(context) + " instantiation index is out of range");
  }
  return true;
}

bool readRmodBodyLinks(SectionCursor& cursor,
                            ModuleImage& image,
                            RmodFunctionBody& body,
                            std::string* error) {
  size_t count = 0;
  if (!readRmodContractCount(cursor, 1, count, "body patch count", error))
    return false;
  body.patches.resize(count);
  for (size_t index = 0; index < count; ++index) {
    auto& patch = body.patches[index];
    uint8_t kind = 0;
    if (!cursor.readU8(kind) ||
        kind > static_cast<uint8_t>(RmodBodyPatchKind::VirtualTemplate)) {
      return setError(error, "body patch kind is invalid");
    }
    patch.kind = static_cast<RmodBodyPatchKind>(kind);
    if (patch.kind == RmodBodyPatchKind::ConstTid) {
      uint8_t purpose = 0;
      if (!readRmodOperandLocation(cursor, patch.destination, "body patch", error) ||
          !readRmodTypeReference(
              cursor, image, patch.type, "body patch type", 0, error) ||
          !cursor.readU8(purpose) ||
          purpose > static_cast<uint8_t>(RmodRuntimeTypeIdPurpose::OuterWitness)) {
        return setError(error, "ConstTid body patch is invalid");
      }
      patch.typeIdPurpose = static_cast<RmodRuntimeTypeIdPurpose>(purpose);
    } else if (!cursor.readU32(patch.instructionOffset) ||
               !cursor.readU32(patch.instantiationIndex) ||
               patch.instantiationIndex >= image.rmodInstantiations.size()) {
      return setError(error, "CallTemplate body patch is invalid");
    }
  }

  if (!readRmodContractCount(cursor, 1, count, "body relocation count", error))
    return false;
  body.relocations.resize(count);
  for (size_t index = 0; index < count; ++index) {
    auto& relocation = body.relocations[index];
    uint8_t kind = 0;
    if (!cursor.readU8(kind) ||
        kind > static_cast<uint8_t>(RmodBodyRelocationKind::CallableIndex) ||
        !readRmodOperandLocation(
            cursor, relocation.destination, "body relocation", error)) {
      return setError(error, "body relocation is invalid");
    }
    relocation.kind = static_cast<RmodBodyRelocationKind>(kind);
    if (relocation.kind == RmodBodyRelocationKind::TokenIndex) {
      if (!readRmodContractSymbolIdentity(
              cursor, image, relocation.token, "body token relocation", error)) {
        return false;
      }
    } else if (!readRmodCallableBinding(
                   cursor,
                   image,
                   relocation.callable,
                   "body callable relocation",
                   error)) {
      return false;
    }
  }
  return true;
}

bool readRmodIndirectCallEvidence(
    SectionCursor& cursor,
    ModuleImage& image,
    std::vector<RmodIndirectCallEvidence>& evidence,
    std::string_view context,
    std::string* error) {
  size_t count = 0;
  if (!readRmodContractCount(
          cursor,
          6,
          count,
          std::string(context) + " indirect-call evidence count",
          error)) {
    return false;
  }
  evidence.resize(count);
  for (auto& item : evidence) {
    uint8_t kind = 0;
    if (!cursor.readU32(item.instructionOffset) ||
        !cursor.readU8(kind) ||
        kind > static_cast<uint8_t>(
            RmodIndirectCallDispatchKind::Closure) ||
        !readRmodTypeReference(
            cursor,
            image,
            item.dispatchType,
            std::string(context) + " indirect-call dispatch type",
            0,
            error) ||
        !cursor.readU32(item.slot) ||
        !readRmodContractSignature(
            cursor,
            image,
            item.signature,
            std::string(context) + " indirect-call signature",
            error)) {
      return setError(error, "indirect-call evidence is invalid");
    }
    item.kind = static_cast<RmodIndirectCallDispatchKind>(kind);
  }
  return true;
}

bool readRmodFingerprint(SectionCursor& cursor,
                              RmodTypeContractFingerprint& fingerprint,
                              std::string_view context,
                              std::string* error) {
  if (!cursor.readU64(fingerprint.a) || !cursor.readU64(fingerprint.b) ||
      !cursor.readU64(fingerprint.c) || !cursor.readU64(fingerprint.d)) {
    return setError(error, std::string(context) + " fingerprint is truncated");
  }
  return true;
}

bool containsRmodGenericParameter(
    const std::vector<RmodGenericParameterDeclaration>& parameters,
    RmodGenericParameterOwnerKind owner,
    uint32_t ordinal,
    uint32_t implicitTypeArity) {
  if (owner == RmodGenericParameterOwnerKind::Type && ordinal < implicitTypeArity)
    return true;
  return std::any_of(
      parameters.begin(), parameters.end(), [&](const auto& parameter) {
        return parameter.ownerKind == owner && parameter.ordinal == ordinal;
      });
}

bool validateRmodTypeReference(
    const RmodTypeReference& reference,
    const std::vector<RmodGenericParameterDeclaration>& parameters,
    uint32_t implicitTypeArity,
    std::string_view context,
    size_t depth,
    std::string* error) {
  if (depth > kMaximumRmodContractTypeDepth)
    return setError(error, std::string(context) + " is nested too deeply");
  switch (reference.kind) {
    case RmodTypeReferenceKind::Closed:
      return true;
    case RmodTypeReferenceKind::GenericParameter:
      if (!containsRmodGenericParameter(
              parameters,
              reference.genericOwner,
              reference.genericOrdinal,
              implicitTypeArity)) {
        return setError(
            error, std::string(context) +
                " refers to an undeclared generic parameter");
      }
      return true;
    case RmodTypeReferenceKind::Constructed:
      for (const auto& argument : reference.components) {
        if (!validateRmodTypeReference(
                argument, parameters, implicitTypeArity, context, depth + 1, error)) {
          return false;
        }
      }
      return true;
    case RmodTypeReferenceKind::Array:
      return reference.components.size() == 1 &&
          validateRmodTypeReference(
              reference.components[0],
              parameters,
              implicitTypeArity,
              context,
              depth + 1,
              error);
    case RmodTypeReferenceKind::Function:
      if (reference.components.empty() ||
          reference.parameterPassings.size() + 1 != reference.components.size() ||
          reference.parameterMutabilities.size() + 1 != reference.components.size()) {
        return setError(error, "function type reference shape is invalid");
      }
      for (const auto& component : reference.components) {
        if (!validateRmodTypeReference(
                component, parameters, implicitTypeArity, context, depth + 1, error)) {
          return false;
        }
      }
      return true;
  }
  return setError(error, "type reference kind is invalid");
}

bool validateRmodContractSignature(
    const RmodContractSignature& signature,
    const std::vector<RmodGenericParameterDeclaration>& parameters,
    uint32_t implicitTypeArity,
    std::string_view context,
    std::string* error) {
  for (const auto& parameter : signature.parameters) {
    if (!validateRmodTypeReference(
            parameter.type, parameters, implicitTypeArity, context, 0, error)) {
      return false;
    }
  }
  return validateRmodTypeReference(
      signature.returnType, parameters, implicitTypeArity, context, 0, error);
}

uint64_t rmodCallableTotalArity(const ModuleImage& image,
                                     const RmodSymbolIdentity& identity) {
  uint64_t result = identity.declaredGenericArity;
  if (identity.ownerKind == RmodFunctionOwnerKind::Type &&
      identity.ownerTypeIndex < image.rmodTypes.size()) {
    result += image.rmodTypes[identity.ownerTypeIndex].genericArity;
  }
  return result;
}

// spec: VM-GEN-011(1) — GENERIC_DISPATCH, schema 1: a varu
// class count, then per class, in ascending TYPES order, a u32 class type
// index, a varu slot count and per slot a u8 kind, 0 with a u32 TEMPLATES
// index or 2 with no payload. The loader checks what each names.
bool readGenericDispatch(const std::vector<uint8_t>& data, const SectionDirEntry& section,
                         ModuleImage& image, std::string* error) {
  SectionCursor cursor(data, section);
  if (!readRmodContractHeader(cursor, "GENERIC_DISPATCH", error))
    return false;
  size_t count = 0;
  if (!readRmodContractCount(cursor, 5, count, "GENERIC_DISPATCH class count", error))
    return false;
  if (count == 0)
    return setError(error, "GENERIC_DISPATCH is empty");
  image.rmodGenericDispatch.resize(count);
  std::optional<uint32_t> previous;
  for (auto& dispatch : image.rmodGenericDispatch) {
    if (!cursor.readU32(dispatch.classTypeIndex) || dispatch.classTypeIndex >= image.rmodTypes.size() ||
        (previous && dispatch.classTypeIndex <= *previous)) {
      return setError(error, "GENERIC_DISPATCH class is invalid");
    }
    previous = dispatch.classTypeIndex;
    size_t slotCount = 0;
    if (!readRmodContractCount(cursor, 1, slotCount, "GENERIC_DISPATCH slot count", error))
      return false;
    if (slotCount == 0)
      return setError(error, "GENERIC_DISPATCH class has no slots");
    dispatch.slots.resize(slotCount);
    for (auto& slot : dispatch.slots) {
      uint8_t kind = 0;
      if (!cursor.readU8(kind))
        return setError(error, "GENERIC_DISPATCH slot is truncated");
      if (kind == static_cast<uint8_t>(RmodGenericSlotKind::Template)) {
        slot.kind = RmodGenericSlotKind::Template;
        if (!cursor.readU32(slot.templateIndex) || slot.templateIndex >= image.rmodTemplates.size())
          return setError(error, "GENERIC_DISPATCH template is out of range");
      } else if (kind == static_cast<uint8_t>(RmodGenericSlotKind::Inherited)) {
        slot.kind = RmodGenericSlotKind::Inherited;
      } else {
        return setError(error, "GENERIC_DISPATCH slot kind is invalid");
      }
    }
  }
  if (!cursor.atEnd())
    return setError(error, "GENERIC_DISPATCH contains trailing payload bytes");
  return true;
}

// spec: RMOD-SECTIONS-008 — MODULE_INIT, schema 1:
// a u32 FUNCTIONS index (the
// initializer), a u32 TYPES index (the state class), a u8 effect (0 inert, 1
// effectful), a u32 STRINGS index (the reason, empty exactly when inert), a
// varu dependency count and that many u32 MODULE_REFERENCES ordinals,
// strictly ascending and none the module's own. The loader checks what the
// indices name (VM-LOAD-018).
bool readModuleInit(const std::vector<uint8_t>& data, const SectionDirEntry& section,
                    ModuleImage& image, std::string* error) {
  SectionCursor cursor(data, section);
  if (!readRmodContractHeader(cursor, "MODULE_INIT", error))
    return false;
  RmodModuleInitialization init{};
  if (!cursor.readU32(init.initializer))
    return setError(error, "MODULE_INIT initializer is truncated");
  if (!cursor.readU32(init.stateTypeIndex) || init.stateTypeIndex >= image.rmodTypes.size())
    return setError(error, "MODULE_INIT state type is out of range");
  uint8_t effect = 0;
  if (!cursor.readU8(effect) || effect > static_cast<uint8_t>(RmodModuleEffect::Effectful))
    return setError(error, "MODULE_INIT effect is invalid");
  init.effect = static_cast<RmodModuleEffect>(effect);
  if (!cursor.readU32(init.reasonSid) || init.reasonSid >= image.stringPool.size())
    return setError(error, "MODULE_INIT reason is out of range");
  if (image.stringPool[init.reasonSid].empty() != (init.effect == RmodModuleEffect::Inert))
    return setError(error, "MODULE_INIT gives a reason exactly when the module is effectful");
  size_t count = 0;
  if (!readRmodContractCount(cursor, 4, count, "MODULE_INIT dependency count", error))
    return false;
  init.dependencies.resize(count);
  std::optional<uint32_t> previous;
  for (auto& ordinal : init.dependencies) {
    if (!cursor.readU32(ordinal) || ordinal >= image.rmodModuleReferences.size() ||
        (previous && ordinal <= *previous)) {
      return setError(error, "MODULE_INIT dependency ordinals are invalid");
    }
    previous = ordinal;
    const auto sid = image.rmodModuleReferences[ordinal].identitySid;
    if (sid >= image.stringPool.size() || image.moduleNameSid >= image.stringPool.size() ||
        image.stringPool[sid] == image.stringPool[image.moduleNameSid]) {
      return setError(error, "MODULE_INIT names its own module as a dependency");
    }
  }
  if (!cursor.atEnd())
    return setError(error, "MODULE_INIT contains trailing payload bytes");
  image.moduleInitialization = std::move(init);
  return true;
}

// spec: RMOD-ORIGINS-001
// A file is the complete first namespace segment, including its library name.
// Keep the mapping by string value even when an input repeats a STRINGS entry.
bool readOrigins(const std::vector<uint8_t>& data, const SectionDirEntry& section,
                 ModuleImage& image, std::string* error) {
  SectionCursor cursor(data, section);
  constexpr uint32_t limit = 65536;
  uint32_t schema = 0, count = 0;
  if (!cursor.readU32(schema) || schema != 1 || !cursor.readU32(count) || !count ||
      count > limit || cursor.remaining() < count * 48)
    return setError(error, "ORIGINS header or library count is invalid");
  const auto validName = [](std::string_view value) {
    return value.find('\0') == std::string_view::npos &&
        value.find_first_not_of(" \t\n\r\v\f") != std::string_view::npos;
  };
  std::set<std::string_view> names;
  for (const auto& reference : image.rmodModuleReferences)
    if (image.stringPool[reference.identitySid] != image.stringPool[image.moduleNameSid])
      names.insert(image.stringPool[reference.identitySid]);
  std::map<std::string_view, uint32_t> scopes;
  image.origins.resize(count);
  for (uint32_t row = 0; row < count; ++row) {
    auto& origin = image.origins[row];
    uint32_t effect = 0;
    if (!cursor.readU32(origin.nameSid) || origin.nameSid >= image.stringPool.size() ||
        !cursor.readU32(effect) || effect > static_cast<uint32_t>(RmodModuleEffect::Effectful))
      return setError(error, "ORIGINS library identity or effect is invalid");
    const std::string_view name = image.stringPool[origin.nameSid];
    if (!validName(name) || !names.insert(name).second)
      return setError(error, "ORIGINS contains an empty or duplicate library");
    origin.effect = static_cast<RmodModuleEffect>(effect);
    for (auto& byte : origin.digest)
      if (!cursor.readU8(byte))
        return setError(error, "ORIGINS digest is truncated");
    uint32_t files = 0;
    if (!cursor.readU32(files) || files == 0 || files > limit - scopes.size() ||
        cursor.remaining() < files * 4)
      return setError(error, "ORIGINS file count is invalid");
    for (uint32_t i = 0; i < files; ++i) {
      uint32_t sid = 0;
      if (!cursor.readU32(sid) || sid >= image.stringPool.size())
        return setError(error, "ORIGINS file scope is out of range");
      const std::string_view scope = image.stringPool[sid];
      if (scope.size() <= name.size() + 1 || scope[name.size()] != '/' || !scope.starts_with(name) ||
          !validName(scope.substr(name.size() + 1)) || !scopes.emplace(scope, row).second)
        return setError(error, "ORIGINS file scope is invalid or duplicated");
    }
  }
  if (!cursor.atEnd())
    return setError(error, "ORIGINS contains trailing payload bytes");
  for (size_t sid = 0; sid < image.stringPool.size(); ++sid) {
    const auto scope = scopes.find(image.stringPool[sid]);
    if (scope != scopes.end())
      image.originByScope.emplace(static_cast<uint32_t>(sid), scope->second);
  }
  return true;
}

// spec: RMOD-SECTIONS-012(1)
bool readSites(const std::vector<uint8_t>& data, const SectionDirEntry& section,
               ModuleImage& image, std::string* error) {
  SectionCursor cursor(data, section);
  uint32_t header = 0, count = 0;
  if (!cursor.readU32(header) || (header != 1 && header != 2) || !cursor.readU32(count) ||
      count == 0 || count > 65536 || cursor.remaining() < count * 10)
    return setError(error, "SITES header or row count is invalid");
  image.sites.resize(count);
  for (auto& site : image.sites) {
    uint32_t size = 0;
    uint16_t code = 0;
    if (!cursor.readU32(size) || (size != 26 && !(header == 2 && size == 6)))
      return setError(error, "SITES row length is invalid");
    site.unpositioned = size == 6;
    if ((!site.unpositioned &&
         (!cursor.readU32(site.file) || !cursor.readU32(site.line) || !cursor.readU32(site.column) ||
          !cursor.readU32(site.endLine) || !cursor.readU32(site.endColumn))) || !cursor.readU32(site.reason) ||
        !cursor.readU16(code) || code > UINT8_MAX)
      return setError(error, "SITES row is malformed");
    site.code = static_cast<TrapCode>(code);
    if (!site.valid(image.stringPool))
      return setError(error, "SITES file, range, reason or check code is invalid");
  }
  if (header == 2 && std::none_of(image.sites.begin(), image.sites.end(), [](const auto& row) { return row.unpositioned; }))
    return setError(error, "SITES schema 2 requires a short row");
  return cursor.atEnd() || setError(error, "SITES has trailing bytes");
}

// spec: RMOD-SECTIONS-009 — DECLARATIONS, schema 1:
// a u8 language (1, TypeScript), a varu
// scope count of at least 1, then per scope a u32 STRINGS index naming the
// scope and a u32 STRINGS index holding its declarations text. Names are
// non-empty and strictly ascending by their UTF-8 bytes. The section is for the
// importing compiler: the VM checks its structure, and nothing it loads or runs
// depends on what the text says.
bool readDeclarations(const std::vector<uint8_t>& data, const SectionDirEntry& section,
                      ModuleImage& image, std::string* error) {
  SectionCursor cursor(data, section);
  if (!readRmodContractHeader(cursor, "DECLARATIONS", error))
    return false;
  uint8_t language = 0;
  // spec: RMOD-SECTIONS-009(4)
  if (!cursor.readU8(language) || language != 1)
    return setError(error, "DECLARATIONS language is unknown");
  size_t count = 0;
  if (!readRmodContractCount(cursor, 8, count, "DECLARATIONS scope count", error))
    return false;
  if (count == 0)
    return setError(error, "DECLARATIONS has no scope");
  std::optional<uint32_t> previous;
  for (size_t index = 0; index < count; ++index) {
    uint32_t name = 0;
    uint32_t text = 0;
    if (!cursor.readU32(name) || !cursor.readU32(text) || name >= image.stringPool.size() ||
        text >= image.stringPool.size()) {
      return setError(error, "DECLARATIONS scope names a string out of range");
    }
    if (image.stringPool[name].empty())
      return setError(error, "DECLARATIONS scope name is empty");
    if (previous && !(image.stringPool[*previous] < image.stringPool[name]))
      return setError(error, "DECLARATIONS scope names are not strictly ascending");
    previous = name;
  }
  if (!cursor.atEnd())
    return setError(error, "DECLARATIONS contains trailing payload bytes");
  image.declarationScopes = count;
  return true;
}

bool readInterfaceConformances(const std::vector<uint8_t>& data, const SectionDirEntry& section,
                               ModuleImage& image, std::string* error, LoadDetails* details) {
  const auto invalid = [&] { return codedLoadError(error, details, "interface-conformance-invalid", "interface-conformance-invalid: references, nominal relation, constructor or members"); };
  SectionCursor cursor(data, section); uint16_t schema = 0; uint32_t count = 0;
  if (!cursor.readU16(schema) || schema != 2 || !cursor.readU32(count) || count == 0 || count > 65536 || static_cast<uint64_t>(count) * 20 > cursor.remaining()) return invalid();
  for (uint32_t r = 0; r < count; ++r) {
    RmodInterfaceConformance row; uint32_t members = 0;
    if (!cursor.readU32(row.exportedType) || !cursor.readU32(row.classType) || !cursor.readU32(row.interfaceType) ||
        !cursor.readU32(row.constructor) || !cursor.readU32(members) || members > 65536 || static_cast<uint64_t>(members) * 5 > cursor.remaining() ||
        row.exportedType >= image.rmodExportedTypes.size() || row.classType >= image.rmodTypes.size() || row.interfaceType >= image.rmodTypes.size() || row.constructor >= image.rmodFunctions.size()) return invalid();
    if (!image.interfaceConformances.empty()) {
      const auto& previous = image.interfaceConformances.back();
      if (row.exportedType < previous.exportedType || (row.exportedType == previous.exportedType &&
          (row.interfaceType < previous.interfaceType || (row.interfaceType == previous.interfaceType && row.constructor <= previous.constructor)))) return invalid();
    }
    for (uint32_t m = 0; m < members; ++m) {
      uint8_t kind = 0; RmodDispatchTarget target;
      if (!cursor.readU8(kind) || kind > 1 || !cursor.readU32(target.index)) return invalid();
      target.kind = static_cast<RmodDispatchTargetKind>(kind);
      if ((kind == 0 && target.index >= image.rmodFunctions.size()) || (kind == 1 && target.index >= image.rmodImports.size())) return invalid();
      row.members.push_back(target);
    }
    if (std::any_of(image.rmodTypeLayouts.begin(), image.rmodTypeLayouts.end(), [&](const auto& l) { return l.typeIndex == row.interfaceType; }) ||
        std::any_of(image.rmodDispatchTables.begin(), image.rmodDispatchTables.end(), [&](const auto& t) { return t.classTypeIndex == row.interfaceType; }) ||
        std::any_of(image.rmodExportedTypes.begin(), image.rmodExportedTypes.end(), [&](const auto& t) { return !t.bodyIsTemplate && t.bodyIndex == row.interfaceType && t.kind != RmodExportedTypeKind::Interface; })) return invalid();
    const auto& exported = image.rmodExportedTypes[row.exportedType];
    const auto& classType = image.rmodTypes[row.classType]; const auto& interfaceType = image.rmodTypes[row.interfaceType];
    if (exported.provider || exported.bodyIsTemplate || classType.kind != RmodTypeKind::Nominal || classType.genericArity != 0 ||
        interfaceType.kind != RmodTypeKind::Nominal || interfaceType.genericArity != 0) return invalid();
    if (exported.kind == RmodExportedTypeKind::Alias) {
      if (!exported.aliasTarget || exported.aliasTarget->kind != RmodTypeReferenceKind::Closed || exported.aliasTarget->closedType.typeIndex != row.classType) return invalid();
    } else if (exported.kind != RmodExportedTypeKind::Class || exported.bodyIndex != row.classType) return invalid();
    auto layout = std::find_if(image.rmodTypeLayouts.begin(), image.rmodTypeLayouts.end(), [&](const auto& l) { return l.typeIndex == row.classType; });
    auto table = std::find_if(image.rmodDispatchTables.begin(), image.rmodDispatchTables.end(), [&](const auto& t) { return t.classTypeIndex == row.classType; });
    if (layout == image.rmodTypeLayouts.end() || layout->kind != RmodModuleLayoutKind::HeapObject || layout->isRecord || table == image.rmodDispatchTables.end()) return invalid();
    auto dispatch = std::find_if(table->interfaces.begin(), table->interfaces.end(), [&](const auto& i) { return i.interfaceTypeIndex == row.interfaceType; });
    if (dispatch == table->interfaces.end() || dispatch->methods != row.members) return invalid();
    const auto& ctor = image.rmodFunctions[row.constructor];
    if (ctor.identity.ownerKind != RmodFunctionOwnerKind::Type || ctor.identity.ownerTypeIndex != row.classType ||
        ctor.identity.declarationKind != RmodSymbolDeclarationKind::Constructor ||
        ctor.signature.returnType.typeIndex >= image.rmodTypes.size()) return invalid();
    const auto& result = image.rmodTypes[ctor.signature.returnType.typeIndex];
    if (result.kind != RmodTypeKind::BuiltIn || result.builtInKind != RmodBuiltInType::Void) return invalid();
    image.interfaceConformances.push_back(std::move(row));
  }
  return cursor.atEnd() || invalid();
}

// spec: RMOD-PROVISIONS-001
bool readProvisions(const std::vector<uint8_t>& data, const SectionDirEntry& section,
                    ModuleImage& image, std::string* error, LoadDetails* details) {
  const auto invalid = [&](std::string_view reason) {
    return codedLoadError(error, details, "provision-invalid", "provision-invalid: " + std::string(reason));
  };
  SectionCursor cursor(data, section);
  uint16_t schema = 0;
  uint32_t count = 0;
  if (!cursor.readU16(schema) || !cursor.readU32(count))
    return invalid("truncated header");
  if (schema != 1)
    return invalid("unsupported schema");
  if (count == 0 || count > 65536)
    return invalid("invalid row count");
  if (cursor.remaining() < count * 8u)
    return invalid("truncated rows");
  if (cursor.remaining() > count * 8u)
    return invalid("trailing payload bytes");

  std::vector<const RmodImport*> tokenImports;
  for (const auto& import : image.rmodImports) {
    if (import.kind == RmodImportKind::Token)
      tokenImports.push_back(&import);
  }
  std::set<std::pair<uint32_t, uint32_t>> classes;
  image.provisions.reserve(count);
  for (uint32_t index = 0; index < count; ++index) {
    RmodProvision row;
    if (!cursor.readU32(row.tokenReference) || !cursor.readU32(row.witnessRow) ||
        row.witnessRow >= image.interfaceConformances.size())
      return invalid("witness index");
    if (!image.provisions.empty()) {
      const auto& previous = image.provisions.back();
      if (std::tie(previous.tokenReference, previous.witnessRow) >=
          std::tie(row.tokenReference, row.witnessRow))
        return invalid("row order or duplicate");
    }
    RmodTokenKind kind;
    const RmodClosedTypeUse* service;
    if (row.tokenReference < image.rmodTokens.size()) {
      const auto& token = image.rmodTokens[row.tokenReference];
      kind = token.kind;
      service = &token.serviceType;
    } else {
      const auto ordinal = row.tokenReference - image.rmodTokens.size();
      if (ordinal >= tokenImports.size())
        return invalid("token reference index");
      kind = tokenImports[ordinal]->expectedTokenKind;
      service = &tokenImports[ordinal]->expectedServiceType;
    }
    const auto& witness = image.interfaceConformances[row.witnessRow];
    if (kind != RmodTokenKind::Provision || service->typeIndex != witness.interfaceType)
      return invalid("token kind or witness interface");
    const auto& exported = image.rmodExportedTypes[witness.exportedType];
    const auto& classType = image.rmodTypes[witness.classType];
    const auto& constructor = image.rmodFunctions[witness.constructor];
    if (exported.kind != RmodExportedTypeKind::Class ||
        !rmodSidValuesEqual(image, classType.moduleIdentitySid, image.moduleNameSid))
      return invalid("witness must name a local exported class");
    const auto* library = image.sourceOrigin(classType);
    if (library ? library->effect == RmodModuleEffect::Effectful :
        image.moduleInitialization && image.moduleInitialization->effect == RmodModuleEffect::Effectful)
      return invalid("effectful module initialization");
    const auto layout = std::lower_bound(image.rmodTypeLayouts.begin(), image.rmodTypeLayouts.end(),
        witness.classType, [](const auto& candidate, uint32_t type) { return candidate.typeIndex < type; });
    if (layout == image.rmodTypeLayouts.end() || layout->typeIndex != witness.classType || layout->isCell)
      return invalid("witness must name a concrete class");
    if (!constructor.signature.parameters.empty())
      return invalid("witness constructor must be parameterless");
    if (!classes.emplace(row.tokenReference, witness.classType).second)
      return invalid("class is provided more than once to the token");
    image.provisions.push_back(row);
  }
  return true;
}

// NATIVE_TYPES: each witness is a record or class with a heap
// layout, in increasing type order, naming every layout field.
bool readRmodNativeTypes(const std::vector<uint8_t>& data,
                         const SectionDirEntry& section,
                         ModuleImage& image,
                         std::string* error) {
  SectionCursor cursor(data, section);
  if (!readRmodContractHeader(cursor, "NATIVE_TYPES", error))
    return false;
  size_t count = 0;
  if (!readRmodContractCount(cursor, 5, count, "NATIVE_TYPES count", error))
    return false;
  image.rmodNativeTypes.resize(count);
  for (size_t index = 0; index < count; ++index) {
    auto& witness = image.rmodNativeTypes[index];
    if (!cursor.readU32(witness.typeIndex) || witness.typeIndex >= image.rmodTypes.size() ||
        (index > 0 && witness.typeIndex <= image.rmodNativeTypes[index - 1].typeIndex))
      return setError(error, "NATIVE_TYPES type index is invalid or out of order");
    const RmodModuleTypeLayout* layout = nullptr;
    for (const auto& candidate : image.rmodTypeLayouts) {
      if (candidate.typeIndex == witness.typeIndex) {
        layout = &candidate;
        break;
      }
    }
    if (!layout || layout->kind != RmodModuleLayoutKind::HeapObject)
      return setError(error, "NATIVE_TYPES names a type with no heap layout");
    size_t fieldCount = 0;
    if (!readRmodContractCount(cursor, 5, fieldCount, "NATIVE_TYPES field count", error))
      return false;
    if (fieldCount != layout->fields.size())
      return setError(error, "NATIVE_TYPES field count differs from the type's layout");
    witness.fields.resize(fieldCount);
    for (auto& field : witness.fields) {
      uint32_t sid = 0;
      if (!cursor.readU32(sid) || sid >= image.stringPool.size() || image.stringPool[sid].empty())
        return setError(error, "NATIVE_TYPES field name is invalid");
      field.name = image.stringPool[sid];
      if (!readRmodTypeReference(cursor, image, field.type, "NATIVE_TYPES field type", 0, error))
        return false;
    }
  }
  // Then, when some local native interface extends others, their bases.
  if (!cursor.atEnd()) {
    size_t interfaces = 0;
    if (!readRmodContractCount(cursor, 5, interfaces, "NATIVE_TYPES interface count", error))
      return false;
    image.rmodNativeInterfaceBases.resize(interfaces);
    for (size_t index = 0; index < interfaces; ++index) {
      auto& [type, bases] = image.rmodNativeInterfaceBases[index];
      if (!cursor.readU32(type) || type >= image.rmodTypes.size() ||
          (index > 0 && type <= image.rmodNativeInterfaceBases[index - 1].first))
        return setError(error, "NATIVE_TYPES interface is invalid or out of order");
      size_t baseCount = 0;
      if (!readRmodContractCount(cursor, 4, baseCount, "NATIVE_TYPES base count", error) || baseCount == 0)
        return setError(error, "NATIVE_TYPES interface bases are invalid");
      bases.resize(baseCount);
      for (auto& base : bases) {
        if (!cursor.readU32(base) || base >= image.rmodTypes.size() || base == type)
          return setError(error, "NATIVE_TYPES interface base is invalid");
      }
    }
  }
  if (!cursor.atEnd())
    return setError(error, "NATIVE_TYPES contains trailing payload bytes");
  return true;
}

bool readRmodErrorCodeIdentity(SectionCursor& cursor, const ModuleImage& image,
                               RmodSymbolIdentity& identity, std::string_view context,
                               std::string* error);
bool readRmodErrorCodePayloadType(SectionCursor& cursor, const ModuleImage& image,
                                  RmodClosedTypeUse& type, std::string_view context,
                                  std::string* error);

// spec: RMOD-SECTIONS-010(1), RMOD-SECTIONS-010(2)
bool readTokenContractHeader(SectionCursor& cursor, std::string_view section, uint16_t newest,
                             uint16_t& schema, std::string* error) {
  if (!cursor.readU16(schema) || schema < 1 || schema > newest)
    return setError(error, std::string(section) + " schema version is unsupported");
  uint16_t flags = 0;
  if (!cursor.readU16(flags) || flags != 0)
    return setError(error, std::string(section) + " section flags are unsupported");
  return true;
}

bool readTokenKind(SectionCursor& cursor, uint16_t schema, RmodTokenKind& kind) {
  if (schema != 2) return false;
  uint8_t value = 0;
  if (!cursor.readU8(value) || value == 0 || value > static_cast<uint8_t>(RmodTokenKind::SymbolDeclaration))
    return false;
  kind = static_cast<RmodTokenKind>(value);
  return true;
}

bool readRmodImports(const std::vector<uint8_t>& data,
                          const SectionDirEntry& section,
                          ModuleImage& image,
                          std::string* error) {
  SectionCursor cursor(data, section);
  uint16_t schema = 0;
  if (!readTokenContractHeader(cursor, "IMPORTS", 2, schema, error))
    return false;
  size_t count = 0;
  if (!readRmodContractCount(cursor, 1, count, "IMPORTS import count", error))
    return false;
  image.rmodImports.resize(count);
  for (size_t index = 0; index < count; ++index) {
    auto& import = image.rmodImports[index];
    uint8_t kind = 0;
    if (!cursor.readU8(kind) || kind > static_cast<uint8_t>(RmodImportKind::ErrorCode))
      return setError(error, "IMPORTS import kind is invalid");
    import.kind = static_cast<RmodImportKind>(kind);
    if (import.kind == RmodImportKind::ErrorCode) {
      // An error code: the code's identity, then u8 flags (bit 1: a payload
      // type follows), then the expected payload type.
      uint8_t flags = 0;
      if (!readRmodErrorCodeIdentity(cursor, image, import.target, "IMPORTS error code", error))
        return false;
      if (!cursor.readU8(flags) || (flags & ~kRmodErrorCodeHasPayload) != 0)
        return setError(error, "IMPORTS error code flags are invalid");
      if ((flags & kRmodErrorCodeHasPayload) != 0) {
        RmodClosedTypeUse payload{};
        if (!readRmodErrorCodePayloadType(cursor, image, payload, "IMPORTS error code payload", error))
          return false;
        import.expectedPayloadType = payload;
      }
      continue;
    }
    if (import.kind == RmodImportKind::Native) {
      // library, version, interface, interface type, symbol, flags, rights,
      // signature.
      auto readText = [&](std::string& out, bool allowEmpty) {
        uint32_t sid = 0;
        if (!cursor.readU32(sid) || sid >= image.stringPool.size())
          return false;
        out = image.stringPool[sid];
        return allowEmpty || !out.empty();
      };
      auto& native = import.native;
      uint8_t flags = 0;
      if (!readText(native.library, false) || !cursor.readU32(native.version) ||
          !readText(native.interfaceName, false)) {
        return setError(error, "native import is invalid");
      }
      if (!readRmodTypeReference(
              cursor, image, native.interfaceType, "IMPORTS native interface type", 0, error))
        return false;
      if (native.interfaceType.kind != RmodTypeReferenceKind::Closed)
        return setError(error, "native import interface type is not closed");
      if (!readText(native.symbol, true) || !cursor.readU8(flags) || flags > 2)
        return setError(error, "native import is invalid");
      native.isCreate = flags == 1;
      native.isStatic = flags == 2;
      if (native.isCreate != native.symbol.empty())
        return setError(error, "native import symbol does not match its kind");
      size_t rightCount = 0;
      if (!readRmodContractCount(cursor, 4, rightCount, "IMPORTS native rights", error))
        return false;
      native.rights.resize(rightCount);
      for (auto& right : native.rights) {
        if (!readText(right, false))
          return setError(error, "native import right is invalid");
      }
      if (!readRmodContractSignature(
              cursor, image, import.signature, "IMPORTS native signature", error) ||
          !validateRmodContractSignature(
              import.signature, {}, 0, "IMPORTS native signature", error)) {
        return false;
      }
      continue;
    }
    if (!readRmodContractSymbolIdentity(
            cursor, image, import.target, "IMPORTS target", error)) {
      return false;
    }
    switch (import.kind) {
      case RmodImportKind::Callable:
        if (!isRmodCallableDeclaration(import.target.declarationKind)) {
          return setError(error, "callable import target is not callable");
        }
        if (!readRmodGenericParameters(
                cursor, import.genericParameters, "IMPORTS callable", error) ||
            !readRmodContractSignature(
                cursor, image, import.signature, "IMPORTS callable signature", error)) {
          return false;
        }
        if (import.genericParameters.size() !=
                rmodCallableTotalArity(image, import.target) ||
            !validateRmodContractSignature(
                import.signature,
                import.genericParameters,
                0,
                "IMPORTS callable signature",
                error)) {
          return setError(error, "callable import generic contract is invalid");
        }
        break;
      case RmodImportKind::Type:
        if (import.target.declarationKind != RmodSymbolDeclarationKind::Type ||
            !cursor.readU32(import.expectedTypeIndex) ||
            import.expectedTypeIndex >= image.rmodTypes.size() ||
            !readRmodFingerprint(
                cursor, import.expectedFingerprint, "IMPORTS type", error)) {
          return setError(error, "type import is invalid");
        }
        {
          const auto& expected = image.rmodTypes[import.expectedTypeIndex];
          if (expected.kind != RmodTypeKind::Nominal ||
              !rmodSidValuesEqual(image, expected.nameSid, import.target.nameSid) ||
              expected.genericArity != import.target.declaredGenericArity ||
              (import.target.ownerKind == RmodFunctionOwnerKind::Namespace &&
               (!rmodSidValuesEqual(
                    image, expected.moduleIdentitySid, import.target.ownerModuleSid) ||
                !rmodNamespaceValuesEqual(
                    image, expected.namespacePath, import.target.namespacePath))) ||
              (import.target.ownerKind == RmodFunctionOwnerKind::Type &&
               !rmodSidValuesEqual(
                   image,
                   image.rmodTypes[import.target.ownerTypeIndex].moduleIdentitySid,
                   expected.moduleIdentitySid))) {
            return setError(
                error, "type import target does not match expected nominal identity");
          }
        }
        break;
      case RmodImportKind::Token:
        if (import.target.declarationKind != RmodSymbolDeclarationKind::Token ||
            !readRmodContractClosedTypeUse(
                cursor,
                image,
                import.expectedServiceType,
                "IMPORTS token service type", error))
          return setError(error, "token import type is invalid");
        if (!readTokenKind(cursor, schema, import.expectedTokenKind))
          return setError(error, "IMPORTS token kind is invalid");
        break;
      case RmodImportKind::Native:
      case RmodImportKind::ErrorCode:
        break;  // read above
    }
  }
  if (!cursor.atEnd())
    return setError(error, "IMPORTS contains trailing payload bytes");
  if (schema == 2 && std::none_of(image.rmodImports.begin(), image.rmodImports.end(),
      [](const auto& import) { return import.kind == RmodImportKind::Token; }))
    return setError(error, "IMPORTS schema 2 requires a provision token import");
  return true;
}

bool readRmodTokens(const std::vector<uint8_t>& data,
                         const SectionDirEntry& section,
                         ModuleImage& image,
                         std::string* error) {
  SectionCursor cursor(data, section);
  uint16_t schema = 0;
  if (!readTokenContractHeader(cursor, "TOKENS", 2, schema, error))
    return false;
  if (schema != 2)
    return setError(error, "TOKENS requires explicit kinds");
  size_t count = 0;
  if (!readRmodContractCount(cursor, 1, count, "TOKENS definition count", error))
    return false;
  image.rmodTokens.resize(count);
  for (auto& token : image.rmodTokens) {
    if (!readRmodContractSymbolIdentity(
            cursor, image, token.identity, "TOKENS definition", error) ||
        token.identity.declarationKind != RmodSymbolDeclarationKind::Token ||
        !isCurrentRmodOwner(image, token.identity) ||
        !readRmodContractClosedTypeUse(
            cursor, image, token.serviceType, "TOKENS service type", error))
      return setError(error, "TOKENS definition type is invalid");
    if (!readTokenKind(cursor, schema, token.kind))
      return setError(error, "TOKENS token kind is invalid");
  }
  if (!cursor.atEnd())
    return setError(error, "TOKENS contains trailing payload bytes");
  return true;
}

bool readRmodOptionalTypeReference(
    SectionCursor& cursor,
    const ModuleImage& image,
    std::optional<RmodTypeReference>& value,
    std::string_view context,
    std::string* error) {
  uint8_t presence = 0;
  if (!cursor.readU8(presence) || presence > 1)
    return setError(error, std::string(context) + " presence is invalid");
  if (presence == 0) {
    value.reset();
    return true;
  }
  value.emplace();
  return readRmodTypeReference(cursor, image, *value, context, 0, error);
}

bool readRmodOptionalU32(SectionCursor& cursor,
                              std::optional<uint32_t>& value,
                              std::string_view context,
                              std::string* error) {
  uint8_t presence = 0;
  if (!cursor.readU8(presence) || presence > 1)
    return setError(error, std::string(context) + " presence is invalid");
  if (presence == 0) {
    value.reset();
    return true;
  }
  uint32_t decoded = 0;
  if (!cursor.readU32(decoded))
    return setError(error, std::string(context) + " is truncated");
  value = decoded;
  return true;
}

bool rmodClosedTypeUsesEqual(const RmodClosedTypeUse& left,
                                  const RmodClosedTypeUse& right) {
  return left.typeIndex == right.typeIndex && left.nullability == right.nullability;
}

// Whether two uses have one runtime form: a contract may refine an
// executable signature's `object` to a union and `string` to a string
// choice, but may not otherwise differ from it.
bool rmodClosedTypeUsesErasedEqual(const ModuleImage& image,
                                   const RmodClosedTypeUse& left,
                                   const RmodClosedTypeUse& right) {
  return left.nullability == right.nullability &&
      left.typeIndex < image.rmodErasedTypeClasses.size() &&
      right.typeIndex < image.rmodErasedTypeClasses.size() &&
      image.rmodErasedTypeClasses[left.typeIndex] ==
          image.rmodErasedTypeClasses[right.typeIndex];
}

bool rmodTypeReferencesErasedEqual(const ModuleImage& image,
                                   const RmodTypeReference& left,
                                   const RmodTypeReference& right) {
  if (left.kind != right.kind)
    return false;
  switch (left.kind) {
    case RmodTypeReferenceKind::Closed:
      return rmodClosedTypeUsesErasedEqual(
          image, left.closedType, right.closedType);
    case RmodTypeReferenceKind::GenericParameter:
      return left.genericOwner == right.genericOwner &&
          left.genericOrdinal == right.genericOrdinal &&
          left.nullability == right.nullability;
    case RmodTypeReferenceKind::Constructed:
      if (left.definitionTypeIndex != right.definitionTypeIndex ||
          left.nullability != right.nullability) {
        return false;
      }
      break;
    case RmodTypeReferenceKind::Array:
      if (left.nullability != right.nullability)
        return false;
      break;
    case RmodTypeReferenceKind::Function:
      if (left.nullability != right.nullability ||
          left.parameterPassings != right.parameterPassings ||
          left.parameterMutabilities != right.parameterMutabilities) {
        return false;
      }
      break;
  }
  return left.components.size() == right.components.size() &&
      std::equal(
          left.components.begin(),
          left.components.end(),
          right.components.begin(),
          [&](const RmodTypeReference& leftComponent,
              const RmodTypeReference& rightComponent) {
            return rmodTypeReferencesErasedEqual(
                image, leftComponent, rightComponent);
          });
}

bool rmodContractSignaturesErasedEqual(
    const ModuleImage& image,
    const RmodContractSignature& left,
    const RmodContractSignature& right) {
  if (!rmodTypeReferencesErasedEqual(image, left.returnType, right.returnType) ||
      left.parameters.size() != right.parameters.size()) {
    return false;
  }
  for (size_t index = 0; index < left.parameters.size(); ++index) {
    const auto& leftParameter = left.parameters[index];
    const auto& rightParameter = right.parameters[index];
    if (leftParameter.passing != rightParameter.passing ||
        leftParameter.mutability != rightParameter.mutability ||
        !rmodTypeReferencesErasedEqual(
            image, leftParameter.type, rightParameter.type)) {
      return false;
    }
  }
  return true;
}

bool rmodGenericParameterVectorsEqual(
    const std::vector<RmodGenericParameterDeclaration>& left,
    const std::vector<RmodGenericParameterDeclaration>& right) {
  if (left.size() != right.size())
    return false;
  for (size_t index = 0; index < left.size(); ++index) {
    if (left[index].ownerKind != right[index].ownerKind ||
        left[index].ordinal != right[index].ordinal) {
      return false;
    }
  }
  return true;
}

bool rmodSymbolIdentitiesEqual(const ModuleImage& image,
                                    const RmodSymbolIdentity& left,
                                    const RmodSymbolIdentity& right) {
  return left.ownerKind == right.ownerKind &&
      rmodSidValuesEqual(image, left.ownerModuleSid, right.ownerModuleSid) &&
      rmodNamespaceValuesEqual(image, left.namespacePath, right.namespacePath) &&
      left.ownerTypeIndex == right.ownerTypeIndex &&
      rmodSidValuesEqual(image, left.nameSid, right.nameSid) &&
      left.declarationKind == right.declarationKind &&
      left.declaredGenericArity == right.declaredGenericArity;
}

bool rmodContractSignatureMatchesFunction(
    const ModuleImage& image,
    const RmodContractSignature& contract,
    const RmodFunctionSignature& function) {
  if (contract.parameters.size() != function.parameters.size() ||
      contract.returnType.kind != RmodTypeReferenceKind::Closed ||
      !rmodClosedTypeUsesErasedEqual(
          image, contract.returnType.closedType, function.returnType)) {
    return false;
  }
  for (size_t index = 0; index < contract.parameters.size(); ++index) {
    const auto& left = contract.parameters[index];
    const auto& right = function.parameters[index];
    if (left.type.kind != RmodTypeReferenceKind::Closed ||
        !rmodClosedTypeUsesErasedEqual(image, left.type.closedType, right.type) ||
        left.passing != right.passing || left.mutability != right.mutability) {
      return false;
    }
  }
  return true;
}

// spec: VM-LOAD-009(6). What a declaration of a role lacks, or nullptr. It reads the
// declaration's kind and members, never the names of its module or itself. The compiler's
// verifier makes the same check (IntrinsicRoleShapes.cs).
const char* roleShapeProblem(const ModuleImage& image, const RmodExportedType& type) {
  using Role = RmodIntrinsicTypeRole;
  using Reference = RmodTypeReference;
  if (type.intrinsicRole < Role::TypedResult)
    return nullptr;
  const auto present = [](RmodNullability nullability) { return nullability != RmodNullability::Nullable; };
  const auto builtIn = [&](const Reference& use, RmodBuiltInType kind) {
    if (use.kind != RmodTypeReferenceKind::Closed || !present(use.closedType.nullability))
      return false;
    const auto& record = image.rmodTypes[use.closedType.typeIndex];
    return record.kind == RmodTypeKind::BuiltIn && record.builtInKind == kind;
  };
  const auto parameter = [&](const Reference& use, uint32_t ordinal) {
    return use.kind == RmodTypeReferenceKind::GenericParameter && present(use.nullability) &&
           use.genericOwner == RmodGenericParameterOwnerKind::Type && use.genericOrdinal == ordinal;
  };
  // A template of one parameter applied to the type's own first parameter.
  const auto applied = [&](const Reference& use) {
    return use.kind == RmodTypeReferenceKind::Constructed && present(use.nullability) &&
           use.components.size() == 1 && parameter(use.components[0], 0);
  };
  const auto element = [&](const Reference& use) -> std::optional<Reference> {
    if (use.kind == RmodTypeReferenceKind::Array && present(use.nullability) && use.components.size() == 1)
      return use.components[0];
    if (use.kind != RmodTypeReferenceKind::Closed || !present(use.closedType.nullability) ||
        image.rmodTypes[use.closedType.typeIndex].kind != RmodTypeKind::Array)
      return std::nullopt;
    Reference held;
    held.closedType = image.rmodTypes[use.closedType.typeIndex].element;
    return held;
  };
  const auto isRoot = [&](RmodExportedTypeKind kind, uint32_t arity) {
    return type.kind == kind && image.rmodTypes[type.nominalTypeIndex].genericArity == arity &&
           (!type.baseType || builtIn(*type.baseType, RmodBuiltInType::Object)) &&
           (type.interfaces.empty() ||
            (kind == RmodExportedTypeKind::Class && !isByteStorageRole(type.intrinsicRole)));
  };
  const auto field = [&](std::string_view name) -> const Reference* {
    const Reference* found = nullptr;
    for (const auto& candidate : type.fields) {
      if (image.stringPool[candidate.nameSid] != name)
        continue;
      if (found)
        return nullptr;
      found = &candidate.type;
    }
    return found;
  };
  const auto scalarField = [&](std::string_view name, RmodBuiltInType kind) {
    const auto* found = field(name);
    return found && builtIn(*found, kind);
  };
  const auto arrayField = [&](std::string_view name, const auto& matches) {
    const auto* found = field(name);
    const auto held = found ? element(*found) : std::nullopt;
    return held && matches(*held);
  };
  const auto method = [&](std::string_view name, std::size_t parameters) -> const RmodContractSignature* {
    const RmodExportedMethod* found = nullptr;
    for (const auto& candidate : type.methods) {
      if (image.stringPool[candidate.nameSid] != name)
        continue;
      if (found)
        return nullptr;
      found = &candidate;
    }
    if (!found || found->identity.declarationKind != RmodSymbolDeclarationKind::InstanceMethod ||
        found->identity.declaredGenericArity != 0 || found->signature.parameters.size() != parameters ||
        std::any_of(found->signature.parameters.begin(), found->signature.parameters.end(),
                    [](const auto& value) { return value.passing != RmodPassStyle::Value; }))
      return nullptr;
    return &found->signature;
  };
  const auto isPlainConstructor = [](const RmodExportedMethod& candidate) {
    return candidate.identity.declarationKind == RmodSymbolDeclarationKind::Constructor &&
           candidate.signature.parameters.empty();
  };
  const auto i32 = [&](const Reference& use) { return builtIn(use, RmodBuiltInType::Int32); };
  const auto f64 = [&](const Reference& use) { return builtIn(use, RmodBuiltInType::Float64); };
  const auto boolean = [&](const Reference& use) { return builtIn(use, RmodBuiltInType::Boolean); };
  const auto ofParameter = [&](uint32_t ordinal) {
    return [&, ordinal](const Reference& use) { return parameter(use, ordinal); };
  };

  // The two layouts of a map, which native_values::mapFields reads. A map of columns holds its
  // keys and its values in an array each.
  const auto isColumnMap = [&] {
    return arrayField("keyAt", ofParameter(0)) && arrayField("valueAt", ofParameter(1)) &&
           arrayField("hashAt", i32) && arrayField("liveAt", boolean) &&
           scalarField("used", RmodBuiltInType::Int32) && scalarField("count", RmodBuiltInType::Int32) &&
           arrayField("slots", i32);
  };
  // A map of entries, TypeScript's, holds a key and its value in one object E<K, V>, or null where
  // the entry is deleted, and counts in f64.
  const auto isEntry = [&](const Reference& use) {
    return use.kind == RmodTypeReferenceKind::Constructed && use.nullability == RmodNullability::Nullable &&
           use.components.size() == 2 && parameter(use.components[0], 0) && parameter(use.components[1], 1);
  };
  const auto isEntryMap = [&] {
    return arrayField("entries", isEntry) && arrayField("hashes", f64) && arrayField("order", f64) &&
           arrayField("live", boolean) && arrayField("slots", f64) &&
           scalarField("used", RmodBuiltInType::Float64) && scalarField("size", RmodBuiltInType::Float64) &&
           scalarField("next", RmodBuiltInType::Float64);
  };
  // Caldril counts in i32 and TypeScript in f64.
  const auto count = [&](const Reference& use) { return i32(use) || f64(use); };

  switch (type.intrinsicRole) {
    case Role::TypedResult:
      return isRoot(RmodExportedTypeKind::Interface, 1) && type.fields.empty() && type.methods.empty()
          ? nullptr : "an interface with one type parameter and no members";
    case Role::Undefined:
      return isRoot(RmodExportedTypeKind::Record, 0) && type.fields.empty()
          ? nullptr : "a record with no fields, type parameters or base";
    case Role::Map:
      return isRoot(RmodExportedTypeKind::Class, 2) && (isColumnMap() || isEntryMap())
          ? nullptr : "a class of two type parameters with the fields of a map";
    case Role::Dictionary: {
      const auto* set = method("set", 2);
      const auto* entries = method("entries", 0);
      const auto entry = entries ? element(entries->returnType) : std::nullopt;
      return isRoot(RmodExportedTypeKind::Class, 1) &&
              std::any_of(type.methods.begin(), type.methods.end(), isPlainConstructor) &&
              set && builtIn(set->returnType, RmodBuiltInType::Void) &&
              builtIn(set->parameters[0].type, RmodBuiltInType::String) && parameter(set->parameters[1].type, 0) &&
              entry && applied(*entry)
          ? nullptr : "a class of one type parameter with the operations of a dictionary";
    }
    case Role::Providers: {
      const auto* size = method("count", 0);
      const auto* at = method("at", 1);
      return isRoot(RmodExportedTypeKind::Class, 1) && size && count(size->returnType) &&
              at && count(at->parameters[0].type) && applied(at->returnType)
          ? nullptr : "a class of one type parameter with the operations of a provider list";
    }
    default:
      return isRoot(RmodExportedTypeKind::Class, 0) && type.fields.empty() &&
              std::all_of(type.methods.begin(), type.methods.end(), isPlainConstructor)
          ? nullptr : "a class with no members, type parameters, base or interfaces";
  }
}

// spec: RMOD-IDENTITY-001(4), RMOD-IDENTITY-001(5), VM-LOAD-008(4)
bool readRmodExportedType(SectionCursor& cursor,
                               ModuleImage& image,
                               const std::vector<std::shared_ptr<const ModuleImage>>& providers,
                               const std::map<uint32_t, const RmodImport*>& typeImports,
                               RmodExportedType& exported,
                               std::string* error) {
  if (!readRmodContractSymbolIdentity(
          cursor, image, exported.identity, "EXPORTS type", error) ||
      exported.identity.declarationKind != RmodSymbolDeclarationKind::Type ||
      !cursor.readU32(exported.nominalTypeIndex) ||
      exported.nominalTypeIndex >= image.rmodTypes.size()) {
    return setError(error, "exported type identity is invalid");
  }
  const auto& nominal = image.rmodTypes[exported.nominalTypeIndex];
  if (nominal.kind != RmodTypeKind::Nominal ||
      !rmodSidValuesEqual(image, nominal.nameSid, exported.identity.nameSid) ||
      nominal.genericArity != exported.identity.declaredGenericArity ||
      (exported.identity.ownerKind == RmodFunctionOwnerKind::Namespace &&
       !rmodNamespaceValuesEqual(
           image, nominal.namespacePath, exported.identity.namespacePath))) {
    return setError(error, "exported symbol does not match its nominal type identity");
  }

  uint8_t bodyKind = 0;
  if (!cursor.readU8(bodyKind))
    return setError(error, "exported type body is truncated");
  if (bodyKind == uint8_t(RmodTypeExportBody::ReExport)) {
    uint32_t providerIndex = 0;
    if (!cursor.readU32(providerIndex) || providerIndex >= providers.size() ||
        !cursor.readU32(exported.providerExport))
      return setError(error, "re-export provider is missing");
    exported.provider = providers[providerIndex];
    const auto& source = *exported.provider;
    if (exported.providerExport >= source.rmodExportedTypes.size())
      return setError(error, "re-export definition is missing");
    const auto& definition = source.rmodExportedTypes[exported.providerExport];
    const auto& owner = source.rmodTypes[definition.nominalTypeIndex];
    if (definition.provider || exported.identity.ownerKind != RmodFunctionOwnerKind::Namespace ||
        definition.identity.ownerKind != RmodFunctionOwnerKind::Namespace ||
        !rmodSidValuesEqual(image, nominal.moduleIdentitySid, exported.identity.ownerModuleSid) ||
        image.stringPool[nominal.moduleIdentitySid] != source.stringPool[source.moduleNameSid] ||
        image.stringPool[nominal.nameSid] != source.stringPool[owner.nameSid] ||
        nominal.genericArity != owner.genericArity || nominal.namespacePath.size() != owner.namespacePath.size())
      return setError(error, "re-export does not name the provider's defining type");
    for (size_t i = 0; i < owner.namespacePath.size(); ++i)
      if (image.stringPool[nominal.namespacePath[i]] != source.stringPool[owner.namespacePath[i]])
        return setError(error, "re-export namespace disagrees with definition");
    const auto import = typeImports.find(exported.nominalTypeIndex);
    if (import == typeImports.end() || !import->second ||
        !rmodSymbolIdentitiesEqual(image, import->second->target, exported.identity) ||
        !rebuildRmodTypeContractFingerprint(source, definition, exported.fingerprint, error) ||
        exported.fingerprint != definition.fingerprint ||
        exported.fingerprint != import->second->expectedFingerprint)
      return setError(error, "re-export requires its defining type import and rebuilt fingerprint");
    exported.bodyIsTemplate = definition.bodyIsTemplate;
    exported.bodyIndex = exported.nominalTypeIndex;
    exported.kind = definition.kind;
    exported.intrinsicRole = definition.intrinsicRole;
    return true;
  }
  if (!isCurrentRmodOwner(image, exported.identity) ||
      !rmodSidValuesEqual(image, nominal.moduleIdentitySid, image.moduleNameSid))
    return setError(error, "exported type belongs to another module");
  if (bodyKind > uint8_t(RmodTypeExportBody::Template) || !cursor.readU32(exported.bodyIndex))
    return setError(error, "exported type body is truncated");
  exported.bodyIsTemplate = bodyKind == uint8_t(RmodTypeExportBody::Template);
  if ((!exported.bodyIsTemplate && exported.bodyIndex != exported.nominalTypeIndex) ||
      (exported.bodyIsTemplate &&
       (exported.bodyIndex >= image.rmodTypeTemplates.size() ||
        image.rmodTypeTemplates[exported.bodyIndex].identityTypeIndex !=
            exported.nominalTypeIndex))) {
    return setError(error, "exported closed type body is invalid");
  }

  uint8_t kind = 0;
  if (!cursor.readU8(kind) || kind > static_cast<uint8_t>(RmodExportedTypeKind::Alias))
    return setError(error, "exported type descriptor kind is invalid");
  exported.kind = static_cast<RmodExportedTypeKind>(kind);
  uint8_t intrinsicRole = 0;
  if (!cursor.readU8(intrinsicRole) ||
      intrinsicRole > static_cast<uint8_t>(RmodIntrinsicTypeRole::DataView)) {
    return setError(error,
                    "exported intrinsic type role is invalid");
  }
  exported.intrinsicRole =
      static_cast<RmodIntrinsicTypeRole>(intrinsicRole);
  if (!readRmodOptionalTypeReference(
          cursor, image, exported.baseType, "EXPORTS base type", error)) {
    return false;
  }

  size_t count = 0;
  if (!readRmodContractCount(cursor, 1, count, "EXPORTS interface count", error))
    return false;
  exported.interfaces.resize(count);
  for (auto& interfaceType : exported.interfaces) {
    if (!readRmodTypeReference(
            cursor, image, interfaceType, "EXPORTS interface", 0, error)) {
      return false;
    }
  }

  if (!readRmodContractCount(cursor, 1, count, "EXPORTS field count", error))
    return false;
  // RMOD-IDENTITY-005. Keep the declaration key separate from the ABI name.
  const auto readMemberKey = [&](uint32_t& name, std::optional<uint32_t>& symbol, std::optional<uint32_t>& wellKnown) {
    uint32_t tagged = 0;
    if (!cursor.readU32(tagged)) return false;
    name = tagged & 0x3fffffff;
    if ((tagged >> 30) == 2 && !wellKnownSymbolName(name).empty()) {
      wellKnown = name;
      return cursor.readU32(name);
    }
    if (name >= image.stringPool.size() || image.stringPool[name].empty()) return false;
    if ((tagged >> 30) == 0) return true;
    if ((tagged >> 30) != 1) return false;
    symbol = name;
    return cursor.readU32(name);
  };
  exported.fields.resize(count);
  for (auto& field : exported.fields) {
    uint8_t storage = 0;
    uint8_t isMutable = 0;
    if (!readMemberKey(field.nameSid, field.symbolKeySid, field.wellKnownKey) || field.nameSid >= image.stringPool.size() ||
        image.stringPool[field.nameSid].empty() ||
        !readRmodTypeReference(
            cursor, image, field.type, "EXPORTS field type", 0, error) ||
        !cursor.readU8(storage) ||
        storage == 4 || storage > static_cast<uint8_t>(RmodCompilerValueKind::F64) ||
        !cursor.readU8(isMutable) || isMutable > 1) {
      return setError(error, "exported field is invalid");
    }
    field.storage = static_cast<RmodCompilerValueKind>(storage);
    field.isMutable = isMutable != 0;
  }

  if (!readRmodContractCount(cursor, 1, count, "EXPORTS method count", error))
    return false;
  exported.methods.resize(count);
  for (auto& method : exported.methods) {
    if (!readRmodContractSymbolIdentity(
            cursor, image, method.identity, "EXPORTS method", error) ||
        !isCurrentRmodOwner(image, method.identity) ||
        (method.identity.declarationKind != RmodSymbolDeclarationKind::StaticMethod &&
         method.identity.declarationKind != RmodSymbolDeclarationKind::InstanceMethod &&
         method.identity.declarationKind != RmodSymbolDeclarationKind::Constructor) ||
        !readMemberKey(method.nameSid, method.symbolKeySid, method.wellKnownKey) || method.nameSid >= image.stringPool.size() ||
        !rmodSidValuesEqual(image, method.nameSid, method.identity.nameSid) ||
        !readRmodGenericParameters(
            cursor, method.genericParameters, "EXPORTS method", error) ||
        !readRmodContractSignature(
            cursor, image, method.signature, "EXPORTS method signature", error) ||
        !readRmodOptionalU32(
            cursor, method.virtualSlot, "EXPORTS method virtual slot", error) ||
        !readRmodOptionalU32(
            cursor, method.interfaceSlot, "EXPORTS method interface slot", error)) {
      return setError(error, "exported method is invalid");
    }
  }

  if (!readRmodOptionalTypeReference(
          cursor, image, exported.aliasTarget, "EXPORTS alias target", error)) {
    return false;
  }
  if ((exported.kind == RmodExportedTypeKind::Alias) != exported.aliasTarget.has_value())
    return setError(error, "exported alias target does not match descriptor kind");
  const std::vector<RmodGenericParameterDeclaration> noExplicitParameters;
  if ((exported.baseType &&
       !validateRmodTypeReference(
           *exported.baseType,
           noExplicitParameters,
           nominal.genericArity,
           "EXPORTS base type",
           0,
           error)) ||
      (exported.aliasTarget &&
       !validateRmodTypeReference(
           *exported.aliasTarget,
           noExplicitParameters,
           nominal.genericArity,
           "EXPORTS alias target",
           0,
           error))) {
    return false;
  }
  for (const auto& interfaceType : exported.interfaces) {
    if (!validateRmodTypeReference(
            interfaceType,
            noExplicitParameters,
            nominal.genericArity,
            "EXPORTS interface",
            0,
            error)) {
      return false;
    }
  }
  for (const auto& field : exported.fields) {
    if (!validateRmodTypeReference(
            field.type,
            noExplicitParameters,
            nominal.genericArity,
            "EXPORTS field type",
            0,
            error)) {
      return false;
    }
  }
  for (const auto& method : exported.methods) {
    if (method.genericParameters.size() != rmodCallableTotalArity(image, method.identity))
      return setError(error, "exported method generic parameter count does not match its identity");
    if (!validateRmodContractSignature(
            method.signature,
            method.genericParameters,
            0,
            "EXPORTS method signature",
            error)) {
      return false;
    }
  }
  if (const char* needed = roleShapeProblem(image, exported))
    return setError(error, std::string("exported type does not have the shape of its role, which needs ") + needed);
  return readRmodFingerprint(cursor, exported.fingerprint, "EXPORTS type", error);
}

// spec: RMOD-IDENTITY-001(4)
bool readRmodExports(const std::vector<uint8_t>& data,
                          const SectionDirEntry& section,
                          ModuleImage& image,
                          std::string* error, LoadDetails* details) {
  SectionCursor cursor(data, section);
  uint16_t schema = 0;
  if (!readRmodExportsHeader(cursor, schema, error))
    return false;
  size_t count = 0;
  std::vector<std::shared_ptr<const ModuleImage>> providers;
  std::map<uint32_t, const RmodImport*> typeImports;
  if (schema == kRmodReExportSchemaVersion) {
    static thread_local unsigned depth = 0;
    if (depth >= kMaxReExportProviderDepth)
      return setError(error, "EXPORTS provider nesting limit exceeded");
    struct DepthGuard {
      unsigned& depth;
      explicit DepthGuard(unsigned& current) : depth(current) { ++depth; }
      ~DepthGuard() { --depth; }
    } guard(depth);
    if (!readRmodContractCount(cursor, 1, count, "EXPORTS provider count", error) || count == 0)
      return setError(error, "EXPORTS requires provider evidence");
    std::map<std::string_view, uint32_t> references;
    for (const auto& ref : image.rmodModuleReferences) {
      auto [it, unique] = references.emplace(image.stringPool[ref.identitySid], ref.ordinal);
      if (!unique) it->second = UINT32_MAX;
    }
    std::optional<uint32_t> previous;
    for (size_t i = 0; i < count; ++i) {
      uint64_t length = 0;
      std::vector<uint8_t> bytes;
      if (!cursor.readVarU(length) || !cursor.readBytes(length, bytes))
        return setError(error, "truncated re-export provider");
      auto provider = std::make_shared<ModuleImage>();
      if (!readModuleFile(bytes, *provider, error, details) || !verifyLocalModuleMetadata(*provider, error)) return false;
      const auto& name = provider->stringPool[provider->moduleNameSid];
      const auto ref = references.find(name);
      if (name == image.stringPool[image.moduleNameSid] || ref == references.end() ||
          !image.dependencyDigests.contains(ref->second) ||
          image.dependencyDigests.at(ref->second) != provider->contentDigest)
        return setError(error, "re-export requires its defining module and exact dependency digest");
      if (previous && *previous >= ref->second)
        return setError(error, "re-export providers must be distinct and ordered");
      previous = ref->second;
      providers.push_back(std::move(provider));
    }
    for (const auto& import : image.rmodImports) {
      if (import.kind != RmodImportKind::Type) continue;
      const auto [position, inserted] = typeImports.emplace(import.expectedTypeIndex, &import);
      if (!inserted) position->second = nullptr;
    }
  }
  std::set<const ModuleImage*> usedProviders;
  using PublicName = std::tuple<std::vector<std::string_view>, std::string_view, uint32_t>;
  std::map<PublicName, bool> names;
  if (!readRmodContractCount(cursor, 1, count, "EXPORTS type count", error))
    return false;
  image.rmodExportedTypes.resize(count);
  std::set<RmodIntrinsicTypeRole> intrinsicRoles;
  for (auto& exported : image.rmodExportedTypes) {
    if (!readRmodExportedType(cursor, image, providers, typeImports, exported, error))
      return false;
    if (!providers.empty()) {
      const auto& type = image.rmodTypes[exported.nominalTypeIndex];
      std::vector<std::string_view> path;
      for (auto sid : type.namespacePath) path.emplace_back(image.stringPool[sid]);
      const auto [entry, fresh] = names.emplace(PublicName{path, image.stringPool[type.nameSid], type.genericArity}, bool(exported.provider));
      if (!fresh && (entry->second || exported.provider))
        return setError(error, "re-export collides with another public type");
    }
    if (exported.provider) {
      usedProviders.insert(exported.provider.get());
      continue;
    }
    if (exported.intrinsicRole != RmodIntrinsicTypeRole::Ordinary &&
        !intrinsicRoles.insert(exported.intrinsicRole).second) {
      return setError(error,
                      "EXPORTS repeats an intrinsic type role");
    }
  }

  if (usedProviders.size() != providers.size())
    return setError(error, "EXPORTS has unused provider evidence");
  if (!readRmodContractCount(cursor, 1, count, "EXPORTS callable count", error))
    return false;
  image.rmodExportedCallables.resize(count);
  for (auto& exported : image.rmodExportedCallables) {
    if (!readRmodContractSymbolIdentity(
            cursor, image, exported.identity, "EXPORTS callable", error) ||
        !isCurrentRmodOwner(image, exported.identity) ||
        !isRmodCallableDeclaration(exported.identity.declarationKind) ||
        !readRmodGenericParameters(
            cursor, exported.genericParameters, "EXPORTS callable", error) ||
        !readRmodContractSignature(
            cursor, image, exported.signature, "EXPORTS callable signature", error)) {
      return setError(error, "exported callable is invalid");
    }
    uint8_t bodyKind = 0;
    if (!cursor.readU8(bodyKind) || bodyKind > 1 ||
        !cursor.readU32(exported.bodyIndex))
      return setError(error, "exported callable body is truncated");
    exported.bodyIsTemplate = bodyKind == 1;
    if ((!exported.bodyIsTemplate &&
         exported.bodyIndex >= image.rmodFunctions.size()) ||
        (exported.bodyIsTemplate &&
         exported.bodyIndex >= image.rmodTemplates.size())) {
      return setError(error, "exported callable body is invalid");
    }
    const auto identityMatches = exported.bodyIsTemplate
        ? rmodSymbolIdentitiesEqual(
              image,
              exported.identity,
              image.rmodTemplates[exported.bodyIndex].identity)
        : rmodSymbolIdentitiesEqual(
              image,
              exported.identity,
              image.rmodFunctions[exported.bodyIndex].identity);
    const auto signatureMatches = exported.bodyIsTemplate
        ? rmodContractSignaturesErasedEqual(
              image,
              exported.signature,
              image.rmodTemplates[exported.bodyIndex].signature) &&
            rmodGenericParameterVectorsEqual(
                exported.genericParameters,
                image.rmodTemplates[exported.bodyIndex]
                    .genericParameters)
        : rmodContractSignatureMatchesFunction(
              image,
              exported.signature,
              image.rmodFunctions[exported.bodyIndex].signature);
    if (!identityMatches ||
        exported.genericParameters.size() !=
            rmodCallableTotalArity(image, exported.identity) ||
        !validateRmodContractSignature(
            exported.signature,
            exported.genericParameters,
            0,
            "EXPORTS callable signature",
            error) ||
        !signatureMatches) {
      return setError(error, "exported callable does not match its function body");
    }
  }

  if (!readRmodContractCount(cursor, 1, count, "EXPORTS token count", error))
    return false;
  image.rmodExportedTokens.resize(count);
  for (auto& exported : image.rmodExportedTokens) {
    if (!readRmodContractSymbolIdentity(
            cursor, image, exported.identity, "EXPORTS token", error) ||
        exported.identity.declarationKind != RmodSymbolDeclarationKind::Token ||
        !isCurrentRmodOwner(image, exported.identity) ||
        !cursor.readU32(exported.tokenIndex) ||
        exported.tokenIndex >= image.rmodTokens.size() ||
        !readRmodContractClosedTypeUse(
            cursor, image, exported.serviceType, "EXPORTS token service type", error)) {
      return setError(error, "exported token is invalid");
    }
    const auto& definition = image.rmodTokens[exported.tokenIndex];
    if (!rmodSymbolIdentitiesEqual(image, exported.identity, definition.identity) ||
        !rmodClosedTypeUsesEqual(exported.serviceType, definition.serviceType)) {
      return setError(error, "exported token does not match its definition");
    }
  }
  if (schema >= kRmodExportsDefaultsSchemaVersion) {
    if (!readRmodContractCount(cursor, 3, count, "EXPORTS field default count", error))
      return false;
    std::set<std::pair<size_t, size_t>> seen;
    for (size_t index = 0; index < count; ++index) {
      size_t typeIndex = 0;
      size_t fieldIndex = 0;
      if (!readRmodContractCount(cursor, 0, typeIndex, "EXPORTS field default type index", error) ||
          !readRmodContractCount(cursor, 0, fieldIndex, "EXPORTS field default field index", error) ||
          typeIndex >= image.rmodExportedTypes.size() ||
          fieldIndex >= image.rmodExportedTypes[typeIndex].fields.size() ||
          !seen.emplace(typeIndex, fieldIndex).second)
        return setError(error, "EXPORTS field default repeats a field or has an invalid index");
      RmodTypeReference value;
      if (!readRmodTypeReference(cursor, image, value, "EXPORTS field default record", 0, error))
        return false;
      auto& field = image.rmodExportedTypes[typeIndex].fields[fieldIndex];
      if (value.kind != RmodTypeReferenceKind::Closed ||
          value.closedType.nullability != RmodNullability::NonNullable ||
          image.rmodTypes[value.closedType.typeIndex].kind != RmodTypeKind::Nominal ||
          image.rmodTypes[value.closedType.typeIndex].genericArity != 0 ||
          field.storage != RmodCompilerValueKind::Reference)
        return setError(error, "EXPORTS field default requires a closed nonnullable record reference");
      for (const auto& layout : image.rmodTypeLayouts)
        if (layout.typeIndex == value.closedType.typeIndex && (!layout.isRecord || !layout.fields.empty()))
          return setError(error, "EXPORTS field default must construct an empty record");
      field.defaultRecord = std::move(value);
    }
  }
  // spec: RMOD-IDENTITY-005(4) — the shape-obligation table:
  // at least one row; each a source and a target Shape with distinct
  // runtime forms; rows strictly ascending by their runtime-form encodings.
  // Only the structure is checked: an occupant that lacks an obligation
  // traps at its first access.
  if (schema >= kRmodExportsObligationsSchemaVersion) {
    if (!readRmodContractCount(cursor, 8, count, "EXPORTS shape obligation count", error))
      return false;
    if (count == 0 && schema == kRmodExportsObligationsSchemaVersion)
      return setError(error, "EXPORTS schema 4 has no shape obligations");
    // Each shape's runtime form is spelled once, and the distinct forms are
    // ranked in their byte order, so a row is two integers to compare. A form
    // spelled again for every row, and compared byte by byte, would make the
    // table's check quadratic in the module's size.
    std::vector<std::pair<uint32_t, uint32_t>> rows(count);
    std::map<std::string, uint32_t> rankByForm;
    std::unordered_map<uint32_t, std::map<std::string, uint32_t>::const_iterator> formByShape;
    for (auto& [source, target] : rows) {
      if (!cursor.readU32(source) || !cursor.readU32(target))
        return setError(error, "EXPORTS shape obligation is truncated");
      if (source >= image.rmodTypes.size() || target >= image.rmodTypes.size() ||
          image.rmodTypes[source].kind != RmodTypeKind::Shape ||
          image.rmodTypes[target].kind != RmodTypeKind::Shape)
        return setError(error, "EXPORTS shape obligation does not name two shapes");
      for (const auto shape : {source, target}) {
        if (!formByShape.contains(shape)) {
          formByShape.emplace(
              shape, rankByForm.emplace(shapeRuntimeForm(image, image.rmodTypes[shape]), 0).first);
        }
      }
    }
    uint32_t rank = 0;
    for (auto& entry : rankByForm)
      entry.second = rank++;
    std::pair<uint32_t, uint32_t> previous;
    for (size_t index = 0; index < count; ++index) {
      const auto [source, target] = rows[index];
      const std::pair<uint32_t, uint32_t> forms{
          formByShape.find(source)->second->second, formByShape.find(target)->second->second};
      if (forms.first == forms.second)
        return setError(error, "EXPORTS shape obligation joins one runtime form");
      if (index != 0 && !(previous < forms))
        return setError(error, "EXPORTS shape obligations are not distinct and ordered");
      previous = forms;
      image.rmodShapeObligations.emplace_back(source, target);
    }
  }
  if (!cursor.atEnd())
    return setError(error, "EXPORTS contains trailing payload bytes");
  return true;
}

// ---- ERROR_CODES (CONTRACT-RMOD 6.10) ----------------------

// An error code's identity: the contract symbol identity's wire form, owned
// by a namespace, of declaration kind ErrorCode, with no generic arity.
bool readRmodErrorCodeIdentity(SectionCursor& cursor,
                               const ModuleImage& image,
                               RmodSymbolIdentity& identity,
                               std::string_view context,
                               std::string* error) {
  uint8_t ownerKind = 0;
  if (!cursor.readU8(ownerKind) ||
      ownerKind != static_cast<uint8_t>(RmodFunctionOwnerKind::Namespace))
    return setError(error, std::string(context) + " is not owned by a namespace");
  identity.ownerKind = RmodFunctionOwnerKind::Namespace;
  if (!cursor.readU32(identity.ownerModuleSid) ||
      identity.ownerModuleSid >= image.stringPool.size() ||
      image.stringPool[identity.ownerModuleSid].empty())
    return setError(error, std::string(context) + " owner module SID is invalid");
  size_t segmentCount = 0;
  if (!readRmodContractCount(cursor, 4, segmentCount,
                             std::string(context) + " namespace count", error))
    return false;
  identity.namespacePath.resize(segmentCount);
  for (auto& sid : identity.namespacePath) {
    if (!cursor.readU32(sid) || sid >= image.stringPool.size() || image.stringPool[sid].empty())
      return setError(error, std::string(context) + " namespace SID is invalid");
  }
  uint8_t declarationKind = 0;
  if (!cursor.readU32(identity.nameSid) || identity.nameSid >= image.stringPool.size() ||
      image.stringPool[identity.nameSid].empty() || !cursor.readU8(declarationKind) ||
      declarationKind != static_cast<uint8_t>(RmodSymbolDeclarationKind::ErrorCode) ||
      !cursor.readU32(identity.declaredGenericArity) || identity.declaredGenericArity != 0)
    return setError(error, std::string(context) + " identity is invalid");
  identity.declarationKind = RmodSymbolDeclarationKind::ErrorCode;
  return true;
}

// A payload type: a closed, non-nullable nominal TYPES entry. The loader
// requires it to be a class (VM-LOAD-017(4)).
bool readRmodErrorCodePayloadType(SectionCursor& cursor,
                                  const ModuleImage& image,
                                  RmodClosedTypeUse& type,
                                  std::string_view context,
                                  std::string* error) {
  if (!readRmodClosedTypeUse(cursor, type, error))
    return false;
  if (type.typeIndex >= image.rmodTypes.size() ||
      image.rmodTypes[type.typeIndex].kind != RmodTypeKind::Nominal ||
      image.rmodTypes[type.typeIndex].genericArity != 0 ||
      type.nullability == RmodNullability::Nullable)
    return setError(error, std::string(context) + " is not a closed non-nullable reference type");
  return true;
}

bool readRmodErrorCodes(const std::vector<uint8_t>& data,
                        const SectionDirEntry& section,
                        ModuleImage& image,
                        std::string* error) {
  SectionCursor cursor(data, section);
  uint16_t schema = 0;
  if (!cursor.readU16(schema) || schema != 1)
    return setError(error, "ERROR_CODES schema version is unsupported");
  uint64_t count = 0;
  if (!cursor.readVarU(count) || count == 0 || count > kMaxErrorCodeEntries ||
      count > cursor.remaining())
    return setError(error, "ERROR_CODES entry count is invalid");
  image.rmodErrorCodes.resize(static_cast<size_t>(count));
  std::set<std::string> identities;
  for (auto& entry : image.rmodErrorCodes) {
    uint8_t kind = 0;
    if (!cursor.readU8(kind) || kind > static_cast<uint8_t>(RmodErrorCodeEntryKind::Import))
      return setError(error, "ERROR_CODES entry kind is invalid");
    entry.kind = static_cast<RmodErrorCodeEntryKind>(kind);
    if (entry.kind == RmodErrorCodeEntryKind::Import) {
      // The ordinal is checked against IMPORTS once that section is read
      // (validateRmodErrorCodeImports).
      uint64_t ordinal = 0;
      if (!cursor.readVarU(ordinal) || ordinal > std::numeric_limits<uint32_t>::max())
        return setError(error, "ERROR_CODES import ordinal is invalid");
      entry.importOrdinal = static_cast<uint32_t>(ordinal);
      continue;
    }
    uint8_t flags = 0;
    if (!readRmodErrorCodeIdentity(cursor, image, entry.identity, "ERROR_CODES definition", error))
      return false;
    if (!isCurrentRmodOwner(image, entry.identity))
      return setError(error, "ERROR_CODES definition is not owned by this module");
    if (!cursor.readU8(flags) ||
        (flags & ~(kRmodErrorCodeExported | kRmodErrorCodeHasPayload)) != 0)
      return setError(error, "ERROR_CODES definition flags are invalid");
    entry.exported = (flags & kRmodErrorCodeExported) != 0;
    if ((flags & kRmodErrorCodeHasPayload) != 0) {
      RmodClosedTypeUse payload{};
      if (!readRmodErrorCodePayloadType(cursor, image, payload, "ERROR_CODES payload", error))
        return false;
      entry.payloadType = payload;
    }
    // Definitions are unique by identity (VM-LOAD-004(4)).
    std::string key;
    for (const auto sid : entry.identity.namespacePath)
      key += std::to_string(image.stringPool[sid].size()) + ":" + image.stringPool[sid];
    key += "/" + image.stringPool[entry.identity.nameSid];
    if (!identities.insert(key).second)
      return setError(error, "ERROR_CODES defines one identity twice");
  }
  if (!cursor.atEnd())
    return setError(error, "ERROR_CODES contains trailing payload bytes");
  return true;
}

// Each ERROR_CODES import entry names an ErrorCode import, and each ErrorCode
// import is named by exactly one entry.
bool validateRmodErrorCodeImports(const ModuleImage& image, std::string* error) {
  std::vector<uint8_t> named(image.rmodImports.size(), 0);
  for (const auto& entry : image.rmodErrorCodes) {
    if (entry.kind != RmodErrorCodeEntryKind::Import)
      continue;
    if (entry.importOrdinal >= image.rmodImports.size() ||
        image.rmodImports[entry.importOrdinal].kind != RmodImportKind::ErrorCode)
      return setError(error, "ERROR_CODES import names no ErrorCode import");
    if (named[entry.importOrdinal]++ != 0)
      return setError(error, "ERROR_CODES names an ErrorCode import twice");
  }
  for (std::size_t index = 0; index < image.rmodImports.size(); ++index) {
    if (image.rmodImports[index].kind == RmodImportKind::ErrorCode && named[index] == 0)
      return setError(error, "an ErrorCode import is not named by ERROR_CODES");
  }
  return true;
}

// Every code operand of a handler names a catalogue code or an existing
// ERROR_CODES entry (VM-TRAP-016(1)); THROW's operand is the verifier's.
bool validateRmodHandlerCodes(const ModuleImage& image, std::string* error) {
  const auto inRange = [&](const std::vector<RmodExceptionHandler>& handlers) {
    for (const auto& handler : handlers) {
      if (handler.catchCode && *handler.catchCode >= kFirstProgramCodeOperand &&
          static_cast<std::size_t>(*handler.catchCode - kFirstProgramCodeOperand) >=
              image.rmodErrorCodes.size())
        return false;
    }
    return true;
  };
  for (const auto& function : image.rmodFunctions)
    if (!inRange(function.body.handlers))
      return setError(error, "exception handler names an ERROR_CODES entry that does not exist");
  for (const auto& templ : image.rmodTemplates)
    if (!inRange(templ.body.handlers))
      return setError(error, "template exception handler names an ERROR_CODES entry that does not exist");
  return true;
}

} // namespace

// spec: RMOD-ENVELOPE-001(1), RMOD-ENVELOPE-001(2)
bool readModuleFile(const std::vector<uint8_t>& data, ModuleImage& out,
                    std::string* error, LoadDetails* details) {
  out = ModuleImage{};
  out.moduleNameSid = UINT32_MAX; // No RMOD identity has been read yet.
  uint32_t pc = 0;

  if (data.size() < kFileHeaderSize)
    return setError(error, "file too small for header");

  FileHeader header;
  if (!readU32(data, pc, header.magic))
    return setError(error, "failed to read magic");
  if (header.magic != kModuleMagic)
    return setError(error, "invalid magic number");
  if (!readU16(data, pc, header.version))
    return setError(error, "failed to read version");
  // VM-CONF-002: diagnose v10 version and flag mismatches separately.
  if (header.version != kModuleFormatVersion)
    return codedLoadError(error, details, "unsupported-format-version", "unsupported module version",
        {{"expected", std::to_string(kModuleFormatVersion)}, {"actual", std::to_string(header.version)}});
  if (!readU16(data, pc, header.flags))
    return setError(error, "failed to read flags");
  if (header.flags != kModuleFlags)
    return setError(error, "unsupported module flags; RMOD v10 requires 0x0003");
  if (!readU32(data, pc, header.sectionCount))
    return setError(error, "failed to read section count");
  if (!readU32(data, pc, header.dirOffset))
    return setError(error, "failed to read directory offset");

  std::unordered_map<SectionKind, SectionDirEntry> sectionMap;
  if (!readAndValidateSectionDirectory(data, header, sectionMap, error))
    return false;

  if (!readRmodStrings(
          data, sectionMap.at(SectionKind::STRINGS), out, error) ||
      !readRmodModuleReferences(
          data, sectionMap.at(SectionKind::MODULE_REFERENCES), out, error) ||
      !readRmodTypes(
          data, sectionMap.at(SectionKind::TYPES), out, error) ||
      !readRmodRuntime(
          data, sectionMap.at(SectionKind::RUNTIME), out, error)) {
    return false;
  }

  auto canonical = data;
  if (auto digests = sectionMap.find(SectionKind::DEPENDENCY_DIGESTS); digests != sectionMap.end()) {
    const auto& section = digests->second;
    SectionCursor cursor(data, section);
    uint32_t count = 0;
    if (!readRmodSchemaVersion(cursor, "DEPENDENCY_DIGESTS", error) ||
        !cursor.readU32(count) || count == 0 || cursor.remaining() != uint64_t(count) * 36)
      return setError(error, "DEPENDENCY_DIGESTS length or schema is invalid");
    uint32_t previous = 0;
    for (uint32_t index = 0; index < count; ++index) {
      uint32_t ordinal = 0;
      std::array<uint8_t, 32> digest{};
      if (!cursor.readU32(ordinal) || ordinal >= out.rmodModuleReferences.size() ||
          (index != 0 && ordinal <= previous))
        return setError(error, "DEPENDENCY_DIGESTS ordinals are invalid");
      previous = ordinal;
      for (auto& byte : digest) {
        if (!cursor.readU8(byte))
          return setError(error, "DEPENDENCY_DIGESTS digest is truncated");
      }
      out.dependencyDigests.emplace(ordinal, digest);
      const auto start = section.offset + 6 + index * 36 + 4;
      std::fill(canonical.begin() + start, canonical.begin() + start + 32, 0);
    }
  }
  out.contentDigest = moduleSha256(std::string_view(
      reinterpret_cast<const char*>(canonical.data()), canonical.size()));
  out.hasContentDigest = true;

  if (auto instantiations = sectionMap.find(SectionKind::INSTANTIATIONS);
      instantiations != sectionMap.end() &&
      !readRmodInstantiations(
          data, instantiations->second, out, error)) {
    return false;
  }

  if (auto tokens = sectionMap.find(SectionKind::TOKENS);
      tokens != sectionMap.end() &&
      !readRmodTokens(data, tokens->second, out, error)) {
    return false;
  }

  // ERROR_CODES precedes the bodies: the verifier checks THROW's operand
  // against it (VM-TRAP-016(1)). Its import entries are checked once IMPORTS
  // is read.
  if (auto errorCodes = sectionMap.find(SectionKind::ERROR_CODES);
      errorCodes != sectionMap.end() &&
      !readRmodErrorCodes(data, errorCodes->second, out, error)) {
    return false;
  }

  if (auto sites = sectionMap.find(SectionKind::SITES); sites != sectionMap.end() &&
      !readSites(data, sites->second, out, error)) return false;
  if (auto origins = sectionMap.find(SectionKind::ORIGINS); origins != sectionMap.end() &&
      !readOrigins(data, origins->second, out, error)) return false;

  // MODULE_INIT precedes the bodies too: the verifier checks the module state
  // intrinsics and calls of the initializer against it
  // (VM-VER-018). Its initializer's range is checked
  // once FUNCTIONS is read.
  if (auto init = sectionMap.find(SectionKind::MODULE_INIT); init != sectionMap.end() &&
      !readModuleInit(data, init->second, out, error)) {
    return false;
  }

  std::optional<SectionDirEntry> codeSection;
  if (auto code = sectionMap.find(SectionKind::CODE); code != sectionMap.end())
    codeSection = code->second;
  if (!readRmodFunctions(
          data,
          sectionMap.at(SectionKind::FUNCTIONS),
          codeSection,
          out,
          error, details)) {
    return false;
  }
  if (out.moduleInitialization && out.moduleInitialization->initializer >= out.rmodFunctions.size())
    return setError(error, "MODULE_INIT initializer is out of range");

  if (auto templates = sectionMap.find(SectionKind::TEMPLATES);
      templates != sectionMap.end() &&
      !readRmodTemplates(data, templates->second, out, error)) {
    return false;
  }
  if (auto closures = sectionMap.find(SectionKind::CLOSURES);
      closures != sectionMap.end() &&
      !readRmodClosures(data, closures->second, out, error)) {
    return false;
  }
  if (auto classes = sectionMap.find(SectionKind::CLASSES);
      classes != sectionMap.end() &&
      !readRmodTypeLayouts(data, classes->second, out, error)) {
    return false;
  }
  if (auto imports = sectionMap.find(SectionKind::IMPORTS);
      imports != sectionMap.end() &&
      !readRmodImports(data, imports->second, out, error)) {
    return false;
  }
  if (auto nativeTypes = sectionMap.find(SectionKind::NATIVE_TYPES);
      nativeTypes != sectionMap.end() &&
      !readRmodNativeTypes(data, nativeTypes->second, out, error)) {
    return false;
  }
  if (!validateRmodErrorCodeImports(out, error) || !validateRmodHandlerCodes(out, error))
    return false;

  const auto vtables = sectionMap.find(SectionKind::VTABLES);
  const auto itables = sectionMap.find(SectionKind::ITABLES);
  if ((vtables == sectionMap.end()) != (itables == sectionMap.end())) {
    return setError(
        error,
        "dispatch metadata requires both VTABLES and ITABLES sections");
  }
  if (vtables != sectionMap.end() &&
      !readRmodDispatchTables(
          data, vtables->second, itables->second, out, error)) {
    return false;
  }

  if (auto exports = sectionMap.find(SectionKind::EXPORTS);
      exports != sectionMap.end() &&
      !readRmodExports(data, exports->second, out, error, details)) {
    return false;
  }

  if (auto witness = sectionMap.find(SectionKind::EXPORT_CONFORMANCE); witness != sectionMap.end() &&
      !readInterfaceConformances(data, witness->second, out, error, details)) return false;

  std::set<uint32_t> nonInterfaces;
  const bool usesProvisionTokens =
      std::any_of(out.rmodTokens.begin(), out.rmodTokens.end(),
                  [](const auto& token) { return token.kind == RmodTokenKind::Provision; }) ||
      std::any_of(out.rmodImports.begin(), out.rmodImports.end(),
                  [](const auto& import) { return import.expectedTokenKind == RmodTokenKind::Provision; });
  if (usesProvisionTokens) {
    for (const auto& layout : out.rmodTypeLayouts)
      nonInterfaces.insert(layout.typeIndex);
    for (const auto& exported : out.rmodExportedTypes)
      if (!exported.bodyIsTemplate && exported.kind != RmodExportedTypeKind::Interface &&
          exported.kind != RmodExportedTypeKind::Alias)
        nonInterfaces.insert(exported.bodyIndex);
  }
  const auto validProvisionType = [&](RmodTokenKind kind, const RmodClosedTypeUse& service) {
    const auto& type = out.rmodTypes[service.typeIndex];
    if (kind == RmodTokenKind::SymbolDeclaration)
      return type.kind == RmodTypeKind::BuiltIn && type.builtInKind == RmodBuiltInType::Void &&
          service.nullability == RmodNullability::Oblivious;
    return type.kind == RmodTypeKind::Nominal && type.genericArity == 0 &&
        service.nullability != RmodNullability::Nullable && !nonInterfaces.contains(service.typeIndex);
  };
  for (const auto& token : out.rmodTokens) {
    if (!validProvisionType(token.kind, token.serviceType))
      return codedLoadError(error, details, "provision-invalid", "provision-invalid: token requires a closed nominal interface");
  }
  for (const auto& import : out.rmodImports) {
    if (import.kind == RmodImportKind::Token &&
        !validProvisionType(import.expectedTokenKind, import.expectedServiceType))
      return codedLoadError(error, details, "provision-invalid", "provision-invalid: token import requires a closed nominal interface");
  }

  if (auto provisions = sectionMap.find(SectionKind::PROVISIONS); provisions != sectionMap.end() &&
      !readProvisions(data, provisions->second, out, error, details)) return false;

  if (auto generic = sectionMap.find(SectionKind::GENERIC_DISPATCH); generic != sectionMap.end() &&
      !readGenericDispatch(data, generic->second, out, error)) return false;


  if (auto declarations = sectionMap.find(SectionKind::DECLARATIONS); declarations != sectionMap.end() &&
      !readDeclarations(data, declarations->second, out, error)) return false;

  return true;
}
} // namespace caldril::vm
