#include <doctest.h>

#include "runtime/vm/interface_call_sites.h"
#include "runtime/vm/module_format.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/module_loader.h"
#include "runtime/vm/vm_decode.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_opcodes.h"
#include "common/source/string_interner.h"
#include "support/bytecode_builder.h"

#include <algorithm>
#include <functional>
#include <fstream>
#include <iterator>
#include <limits>
#include <string_view>

using namespace caldril;
using namespace caldril::vm;

namespace {

constexpr size_t kVersionOffset = 4;
constexpr size_t kFlagsOffset = 6;
constexpr size_t kSectionCountOffset = 8;
constexpr size_t kDirectoryOffsetField = 12;
constexpr size_t kDirectoryOffset = 16;
constexpr size_t kDirectoryEntrySize = 12;

void writeU16At(std::vector<uint8_t>& buffer, size_t offset, uint16_t value) {
  buffer[offset] = static_cast<uint8_t>(value & 0xFF);
  buffer[offset + 1] = static_cast<uint8_t>((value >> 8) & 0xFF);
}

void writeU32At(std::vector<uint8_t>& buffer, size_t offset, uint32_t value) {
  buffer[offset] = static_cast<uint8_t>(value & 0xFF);
  buffer[offset + 1] = static_cast<uint8_t>((value >> 8) & 0xFF);
  buffer[offset + 2] = static_cast<uint8_t>((value >> 16) & 0xFF);
  buffer[offset + 3] = static_cast<uint8_t>((value >> 24) & 0xFF);
}

uint32_t readU32At(const std::vector<uint8_t>& buffer, size_t offset) {
  return static_cast<uint32_t>(buffer[offset]) |
      (static_cast<uint32_t>(buffer[offset + 1]) << 8) |
      (static_cast<uint32_t>(buffer[offset + 2]) << 16) |
      (static_cast<uint32_t>(buffer[offset + 3]) << 24);
}

void appendU8(std::vector<uint8_t>& buffer, uint8_t value) {
  buffer.push_back(value);
}

void appendU16(std::vector<uint8_t>& buffer, uint16_t value) {
  buffer.push_back(static_cast<uint8_t>(value & 0xFF));
  buffer.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
}

void appendU32(std::vector<uint8_t>& buffer, uint32_t value) {
  buffer.push_back(static_cast<uint8_t>(value & 0xFF));
  buffer.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
  buffer.push_back(static_cast<uint8_t>((value >> 16) & 0xFF));
  buffer.push_back(static_cast<uint8_t>((value >> 24) & 0xFF));
}

void appendU64(std::vector<uint8_t>& buffer, uint64_t value) {
  for (uint32_t shift = 0; shift < 64; shift += 8)
    buffer.push_back(static_cast<uint8_t>((value >> shift) & 0xFF));
}

void appendVarU(std::vector<uint8_t>& buffer, uint64_t value) {
  do {
    auto next = static_cast<uint8_t>(value & 0x7F);
    value >>= 7;
    if (value != 0)
      next |= 0x80;
    buffer.push_back(next);
  } while (value != 0);
}

void appendString(std::vector<uint8_t>& buffer, std::string_view value) {
  appendVarU(buffer, value.size());
  buffer.insert(buffer.end(), value.begin(), value.end());
}

void appendRichHeader(std::vector<uint8_t>& buffer, uint16_t version = 1) {
  appendU16(buffer, version);
  appendU16(buffer, 0);
}

void appendNamespaceSymbol(std::vector<uint8_t>& buffer,
                           uint32_t nameSid,
                           uint8_t declarationKind,
                           uint32_t genericArity) {
  appendU8(buffer, 0);
  appendU32(buffer, 0);
  appendVarU(buffer, 1);
  appendU32(buffer, 1);
  appendU32(buffer, nameSid);
  appendU8(buffer, declarationKind);
  appendU32(buffer, genericArity);
}

void appendFunctionSymbol(std::vector<uint8_t>& buffer,
                           uint32_t nameSid,
                           uint8_t declarationKind,
                           uint32_t genericArity) {
  appendU8(buffer, 0);
  appendVarU(buffer, 0);
  appendVarU(buffer, 1);
  appendVarU(buffer, 1);
  appendVarU(buffer, nameSid);
  appendU8(buffer, declarationKind);
  appendVarU(buffer, genericArity);
}

void appendClosedTypeReference(std::vector<uint8_t>& buffer, uint32_t typeIndex) {
  appendU8(buffer, 0);
  appendU32(buffer, typeIndex);
  appendU8(buffer, 1);
}

void appendGenericTypeReference(std::vector<uint8_t>& buffer, uint8_t owner) {
  appendU8(buffer, 1);
  appendU8(buffer, owner);
  appendU32(buffer, 0);
  appendU8(buffer, 1);
}

void appendBodyClosedType(std::vector<uint8_t>& buffer, uint32_t typeIndex) {
  appendU8(buffer, 0);
  appendVarU(buffer, typeIndex);
  appendU8(buffer, 1);
}

void appendBodyGenericType(std::vector<uint8_t>& buffer, uint8_t owner) {
  appendU8(buffer, 1);
  appendU8(buffer, owner);
  appendVarU(buffer, 0);
  appendU8(buffer, 1);
}

struct TestSection {
  SectionKind kind;
  std::vector<uint8_t> payload;
};

std::vector<uint8_t>& sectionPayload(std::vector<TestSection>& sections, SectionKind kind) {
  const auto it = std::find_if(sections.begin(), sections.end(),
                               [kind](const auto& section) { return section.kind == kind; });
  REQUIRE(it != sections.end());
  return it->payload;
}

std::vector<uint8_t> buildRmodFile(std::vector<TestSection> sections) {
  std::sort(sections.begin(), sections.end(), [](const auto& a, const auto& b) { return a.kind < b.kind; });
  std::vector<uint8_t> buffer;
  appendU32(buffer, kModuleMagic);
  appendU16(buffer, kModuleFormatVersion);
  appendU16(buffer, kModuleFlags);
  appendU32(buffer, static_cast<uint32_t>(sections.size()));
  appendU32(buffer, static_cast<uint32_t>(kDirectoryOffset));

  uint32_t payloadOffset = static_cast<uint32_t>(
      kDirectoryOffset + sections.size() * kDirectoryEntrySize);
  for (const auto& section : sections) {
    appendU32(buffer, static_cast<uint32_t>(section.kind));
    appendU32(buffer, payloadOffset);
    appendU32(buffer, static_cast<uint32_t>(section.payload.size()));
    payloadOffset += static_cast<uint32_t>(section.payload.size());
  }
  for (const auto& section : sections)
    buffer.insert(buffer.end(), section.payload.begin(), section.payload.end());
  return buffer;
}

std::vector<uint8_t> makeRmodIdentityFile() {
  std::vector<uint8_t> strings;
  appendVarU(strings, 5);
  appendString(strings, "rmod.main");
  appendString(strings, "caldril.prelude");
  appendString(strings, "rmod.dependency");
  appendString(strings, "Collections");
  appendString(strings, "Box");

  std::vector<uint8_t> references;
  appendU16(references, 1);
  appendVarU(references, 2);
  appendU32(references, 0);
  appendU32(references, 1);
  appendU32(references, 1);
  appendU32(references, 2);

  std::vector<uint8_t> types;
  appendU16(types, 1);
  appendVarU(types, 5);
  appendU8(types, 0); // built-in Int32
  appendU8(types, 2);
  appendU8(types, 1); // nominal dependency.Collections.Box<T>
  appendU32(types, 2);
  appendVarU(types, 1);
  appendU32(types, 3);
  appendU32(types, 4);
  appendU32(types, 1);
  appendU8(types, 2); // constructed Box<i32>
  appendU32(types, 1);
  appendVarU(types, 1);
  appendU32(types, 0);
  appendU8(types, 1);
  appendU8(types, 3); // nullable array of Box<i32>
  appendU32(types, 2);
  appendU8(types, 2);
  appendU8(types, 4); // (ref mut nullable array) -> i32
  appendU32(types, 0);
  appendU8(types, 1);
  appendVarU(types, 1);
  appendU32(types, 3);
  appendU8(types, 2);
  appendU8(types, 2);
  appendU8(types, 1);

  std::vector<uint8_t> runtime;
  appendU16(runtime, 1);
  appendU32(runtime, 0);
  appendU8(runtime, 1);
  appendU32(runtime, 0);

  return buildRmodFile({
      {SectionKind::STRINGS, std::move(strings)},
      {SectionKind::MODULE_REFERENCES, std::move(references)},
      {SectionKind::TYPES, std::move(types)},
      {SectionKind::RUNTIME, std::move(runtime)},
      {SectionKind::FUNCTIONS, {3, 0, 0, 0, 0}},
  });
}

size_t findPayloadOffset(const std::vector<uint8_t>& buffer, SectionKind kind) {
  const auto sectionCount = readU32At(buffer, kSectionCountOffset);
  for (uint32_t index = 0; index < sectionCount; ++index) {
    const auto entry = kDirectoryOffset + index * kDirectoryEntrySize;
    if (readU32At(buffer, entry) == static_cast<uint32_t>(kind))
      return readU32At(buffer, entry + 4);
  }
  return std::numeric_limits<size_t>::max();
}

size_t findPayloadSize(const std::vector<uint8_t>& buffer, SectionKind kind) {
  const auto sectionCount = readU32At(buffer, kSectionCountOffset);
  for (uint32_t index = 0; index < sectionCount; ++index) {
    const auto entry = kDirectoryOffset + index * kDirectoryEntrySize;
    if (readU32At(buffer, entry) == static_cast<uint32_t>(kind))
      return readU32At(buffer, entry + 8);
  }
  return std::numeric_limits<size_t>::max();
}

std::vector<uint8_t> makeRmodFunctionFile(
    RmodValueSlotRole registerRole = RmodValueSlotRole::Ordinary,
    std::string_view moduleIdentity = "rmod.exec",
    uint32_t localMemory = 0, uint32_t returnMemory = 0,
    RmodCompilerValueKind registerKind = RmodCompilerValueKind::I32) {
  const bool hasRoleRegister = registerRole != RmodValueSlotRole::Ordinary;
  std::vector<uint8_t> strings;
  appendVarU(strings, 4);
  appendString(strings, moduleIdentity);
  appendString(strings, "Api");
  appendString(strings, "main");
  appendString(strings, "main.caldril");

  std::vector<uint8_t> references;
  appendU16(references, 1);
  appendVarU(references, 0);

  std::vector<uint8_t> types;
  appendU16(types, 1);
  appendVarU(types, hasRoleRegister ? 2 : 1);
  appendU8(types, 0); // BuiltIn
  appendU8(types, 2); // Int32
  if (hasRoleRegister) {
    appendU8(types, static_cast<uint8_t>(RmodTypeKind::BuiltIn));
    appendU8(types, static_cast<uint8_t>(RmodBuiltInType::Handle));
  }

  std::vector<uint8_t> runtime;
  appendU16(runtime, 1);
  appendU32(runtime, 0); // rmod.exec
  appendU8(runtime, 1);
  appendU32(runtime, 0); // Int32 type index

  std::vector<uint8_t> code;
  appendU8(code, static_cast<uint8_t>(Op::I32_CONST));
  appendU16(code, 0);
  appendU32(code, 42);
  appendU8(code, static_cast<uint8_t>(Op::RET));
  appendU16(code, 0);

  std::vector<uint8_t> functions;
  appendU16(functions, 3); // schema version
  appendU16(functions, 0); // section flags
  appendVarU(functions, 1);

  appendU8(functions, 0); // namespace owner
  appendVarU(functions, 0); // rmod.exec
  appendVarU(functions, 1);
  appendVarU(functions, 1); // Api
  appendVarU(functions, 2); // main
  appendU8(functions, 0); // free function
  appendVarU(functions, 0); // declared generic arity

  appendVarU(functions, 0); // signature parameters
  appendVarU(functions, 0); // return Int32
  appendU8(functions, 1); // non-nullable

  appendVarU(functions, hasRoleRegister ? 2 : 1); // register count
  appendVarU(functions, 1); // local count
  appendVarU(functions, 0); // argument count
  appendVarU(functions, localMemory);
  appendVarU(functions, returnMemory);
  appendVarU(functions, hasRoleRegister ? 2 : 1); // register descriptors
  appendVarU(functions, 0); // define descriptor
  appendU8(functions, static_cast<uint8_t>(registerKind));
  appendVarU(functions, 0); // semantic Int32
  appendU8(functions, 1); // non-nullable
  appendU8(functions, 0); // ordinary role
  if (hasRoleRegister) {
    appendVarU(functions, 0); // define descriptor
    appendU8(functions, static_cast<uint8_t>(RmodCompilerValueKind::Handle));
    appendVarU(functions, 1); // semantic Handle
    appendU8(functions, static_cast<uint8_t>(RmodNullability::NonNullable));
    appendU8(functions, static_cast<uint8_t>(registerRole));
  }
  appendVarU(functions, 1); // local descriptors
  appendVarU(functions, 0); // define descriptor
  appendU8(functions, 0); // CompilerValueKind.I32
  appendVarU(functions, 0); // semantic Int32
  appendU8(functions, 1); // non-nullable
  appendU8(functions, 0); // ordinary role
  appendVarU(functions, 0); // local storage
  appendVarU(functions, 0); // local memory reference offsets

  appendVarU(functions, code.size());
  appendVarU(functions, 1); // try regions
  appendVarU(functions, 0); // start at I32_CONST
  appendVarU(functions, 7); // end before RET
  appendVarU(functions, 0); // handler range start
  appendVarU(functions, 1); // handler range count
  appendVarU(functions, 1); // handlers
  appendU8(functions, 1); // finally
  appendVarU(functions, 7); // RET boundary
  appendU8(functions, 0); // no catch type
  appendVarU(functions, 1); // debug spans
  appendVarU(functions, 0); // pc start
  appendVarU(functions, 10); // pc end
  appendVarU(functions, 3); // main.caldril
  appendVarU(functions, 5); // source start
  appendVarU(functions, 4); // source length
  appendVarU(functions, 0); // patches
  appendVarU(functions, 0); // relocations
  appendVarU(functions, 0); // indirect-call evidence

  return buildRmodFile({
      {SectionKind::STRINGS, std::move(strings)},
      {SectionKind::MODULE_REFERENCES, std::move(references)},
      {SectionKind::TYPES, std::move(types)},
      {SectionKind::RUNTIME, std::move(runtime)},
      {SectionKind::FUNCTIONS, std::move(functions)},
      {SectionKind::CODE, std::move(code)},
  });
}

void appendRmodValueSlot(std::vector<uint8_t>& functions,
                              RmodCompilerValueKind kind,
                              uint32_t typeIndex,
                              RmodValueSlotRole role = RmodValueSlotRole::Ordinary) {
  appendVarU(functions, 0); // define descriptor
  appendU8(functions, static_cast<uint8_t>(kind));
  appendVarU(functions, typeIndex);
  appendU8(functions, static_cast<uint8_t>(RmodNullability::NonNullable));
  appendU8(functions, static_cast<uint8_t>(role));
}

std::vector<uint8_t> makeRmodClosureExecutionFile() {
  constexpr uint32_t i32Type = 0;
  constexpr uint32_t runtimeTypeIdType = 1;
  constexpr uint32_t environmentType = 2;
  constexpr uint32_t functionType = 3;

  std::vector<uint8_t> strings;
  appendVarU(strings, 5);
  appendString(strings, "rmod.closure");
  appendString(strings, "Generated");
  appendString(strings, "main");
  appendString(strings, "Environment");
  appendString(strings, "<>lambda00000001");

  std::vector<uint8_t> references;
  appendU16(references, 1);
  appendVarU(references, 0);

  std::vector<uint8_t> types;
  appendU16(types, 1);
  appendVarU(types, 5);
  appendU8(types, static_cast<uint8_t>(RmodTypeKind::BuiltIn));
  appendU8(types, static_cast<uint8_t>(RmodBuiltInType::Int32));
  appendU8(types, static_cast<uint8_t>(RmodTypeKind::BuiltIn));
  appendU8(types, static_cast<uint8_t>(RmodBuiltInType::RuntimeTypeId));
  appendU8(types, static_cast<uint8_t>(RmodTypeKind::Nominal));
  appendU32(types, 0);
  appendVarU(types, 1);
  appendU32(types, 1);
  appendU32(types, 3);
  appendU32(types, 0);
  appendU8(types, static_cast<uint8_t>(RmodTypeKind::Function));
  appendU32(types, i32Type);
  appendU8(types, static_cast<uint8_t>(RmodNullability::NonNullable));
  appendVarU(types, 1);
  appendU32(types, i32Type);
  appendU8(types, static_cast<uint8_t>(RmodNullability::NonNullable));
  appendU8(types, static_cast<uint8_t>(RmodPassStyle::Value));
  appendU8(types, static_cast<uint8_t>(RmodMutability::Immutable));
  appendU8(types, static_cast<uint8_t>(RmodTypeKind::BuiltIn));
  appendU8(types, static_cast<uint8_t>(RmodBuiltInType::Handle));

  std::vector<uint8_t> runtime;
  appendU16(runtime, 1);
  appendU32(runtime, 0);
  appendU8(runtime, 1);
  appendU32(runtime, i32Type);

  // The closure call names its site signature (VM-LOAD-015(1)).
  BytecodeBuilder mainCode;
  mainCode.emitI32Const(5, 40);
  const auto typePatchOffset = static_cast<uint32_t>(mainCode.code().size());
  mainCode.emitNewObj(4);
  mainCode.emitStField(4, 0, 5);
  mainCode.emitMov(1, 4);
  mainCode.emitI32Const(2, 2);
  const auto closureCallPc = static_cast<uint32_t>(mainCode.code().size());
  mainCode.emitCallClosureWindow();
  mainCode.emitRet(0);

  BytecodeBuilder closureCode;
  closureCode.emitLdLocal(1, 1);
  closureCode.emitLdLocal(2, 0);
  closureCode.emitLdField(3, 2, 0);
  closureCode.emitI32Add(4, 1, 3);
  closureCode.emitRet(4);

  std::vector<uint8_t> functions;
  appendU16(functions, 3);
  appendU16(functions, 0);
  appendVarU(functions, 2);

  appendFunctionSymbol(functions, 2, 0, 0);
  appendVarU(functions, 0);
  appendVarU(functions, i32Type);
  appendU8(functions, static_cast<uint8_t>(RmodNullability::NonNullable));
  appendVarU(functions, 6);
  appendVarU(functions, 0);
  appendVarU(functions, 0);
  appendVarU(functions, 0);
  appendVarU(functions, 0);
  appendVarU(functions, 6);
  appendRmodValueSlot(functions, RmodCompilerValueKind::I32, i32Type);
  appendRmodValueSlot(functions, RmodCompilerValueKind::Handle, environmentType);
  appendVarU(functions, 1); // reuse I32
  appendRmodValueSlot(
      functions, RmodCompilerValueKind::TypeWitness, runtimeTypeIdType);
  appendRmodValueSlot(
      functions, RmodCompilerValueKind::Reference, environmentType);
  appendVarU(functions, 1); // reuse I32
  appendVarU(functions, 0);
  appendVarU(functions, 0);
  appendVarU(functions, 0);
  appendVarU(functions, mainCode.code().size());
  appendVarU(functions, 0);
  appendVarU(functions, 0);
  appendVarU(functions, 0);
  appendVarU(functions, 1);
  appendU8(functions, static_cast<uint8_t>(RmodBodyPatchKind::ConstTid));
  appendVarU(functions, typePatchOffset);
  appendU8(functions, 1);
  appendBodyClosedType(functions, environmentType);
  appendU8(functions, static_cast<uint8_t>(RmodRuntimeTypeIdPurpose::ExactType));
  appendVarU(functions, 0); // relocations
  appendVarU(functions, 1); // indirect-call evidence: the closure call's site
  appendVarU(functions, closureCallPc);
  appendU8(functions, static_cast<uint8_t>(RmodIndirectCallDispatchKind::Closure));
  appendBodyClosedType(functions, functionType);
  appendVarU(functions, 0); // slot
  appendVarU(functions, 1);
  appendBodyClosedType(functions, i32Type);
  appendU8(functions, static_cast<uint8_t>(RmodPassStyle::Value));
  appendU8(functions, static_cast<uint8_t>(RmodMutability::Immutable));
  appendBodyClosedType(functions, i32Type);

  appendFunctionSymbol(functions, 4, 0, 0);
  appendVarU(functions, 2);
  appendVarU(functions, environmentType);
  appendU8(functions, static_cast<uint8_t>(RmodNullability::NonNullable));
  appendU8(functions, static_cast<uint8_t>(RmodPassStyle::Value));
  appendU8(functions, static_cast<uint8_t>(RmodMutability::Immutable));
  appendVarU(functions, i32Type);
  appendU8(functions, static_cast<uint8_t>(RmodNullability::NonNullable));
  appendU8(functions, static_cast<uint8_t>(RmodPassStyle::Value));
  appendU8(functions, static_cast<uint8_t>(RmodMutability::Immutable));
  appendVarU(functions, i32Type);
  appendU8(functions, static_cast<uint8_t>(RmodNullability::NonNullable));
  appendVarU(functions, 5);
  appendVarU(functions, 2);
  appendVarU(functions, 2);
  appendVarU(functions, 0);
  appendVarU(functions, 0);
  appendVarU(functions, 5);
  appendRmodValueSlot(functions, RmodCompilerValueKind::I32, i32Type);
  appendVarU(functions, 1); // reuse I32
  appendRmodValueSlot(
      functions, RmodCompilerValueKind::Reference, environmentType);
  appendVarU(functions, 1); // reuse I32
  appendVarU(functions, 1); // reuse I32
  appendVarU(functions, 2);
  appendRmodValueSlot(
      functions, RmodCompilerValueKind::Reference, environmentType);
  appendRmodValueSlot(functions, RmodCompilerValueKind::I32, i32Type);
  appendVarU(functions, 0);
  appendVarU(functions, 0);
  appendVarU(functions, closureCode.code().size());
  appendVarU(functions, 0); // try regions
  appendVarU(functions, 0); // handlers
  appendVarU(functions, 0); // debug spans
  appendVarU(functions, 0); // patches
  appendVarU(functions, 0); // relocations
  appendVarU(functions, 0); // indirect-call evidence

  std::vector<uint8_t> code = mainCode.code();
  code.insert(code.end(), closureCode.code().begin(), closureCode.code().end());

  std::vector<uint8_t> closures;
  appendRichHeader(closures);
  appendVarU(closures, 1);
  appendU32(closures, environmentType);
  appendU32(closures, 1);

  std::vector<uint8_t> classes;
  appendRichHeader(classes);
  appendVarU(classes, 1);
  appendU32(classes, environmentType);
  appendU8(classes, static_cast<uint8_t>(RmodModuleLayoutKind::HeapObject));
  appendU32(classes, 4);
  appendU32(classes, 8);
  appendU32(classes, 4);
  appendVarU(classes, 1);
  appendU32(classes, 4);
  appendU32(classes, 4);
  appendU32(classes, 4);
  appendU8(classes, 0);
  appendU32(classes, 0xFFFFFFFFu); // no field type
  appendVarU(classes, 0);

  return buildRmodFile({
      {SectionKind::STRINGS, std::move(strings)},
      {SectionKind::MODULE_REFERENCES, std::move(references)},
      {SectionKind::TYPES, std::move(types)},
      {SectionKind::RUNTIME, std::move(runtime)},
      {SectionKind::FUNCTIONS, std::move(functions)},
      {SectionKind::CODE, std::move(code)},
      {SectionKind::CLOSURES, std::move(closures)},
      {SectionKind::CLASSES, std::move(classes)},
  });
}

std::vector<uint8_t> makeRmodReceiverArityFile(
    bool callableTemplate,
    bool constructor,
    uint32_t argumentCount,
    uint32_t registerCount = 1) {
  std::vector<uint8_t> strings;
  appendVarU(strings, 3);
  appendString(strings, "rmod.receiver");
  appendString(strings, "Owner");
  appendString(strings, constructor ? "constructor" : "run");

  std::vector<uint8_t> references;
  appendU16(references, 1);
  appendVarU(references, 0);

  std::vector<uint8_t> types;
  appendU16(types, 1);
  appendVarU(types, 2);
  appendU8(types, 0); // built-in Int32
  appendU8(types, 2);
  appendU8(types, 1); // current-module Owner<T>
  appendU32(types, 0);
  appendVarU(types, 0);
  appendU32(types, 1);
  appendU32(types, callableTemplate ? 1 : 0);

  std::vector<uint8_t> runtime;
  appendU16(runtime, 1);
  appendU32(runtime, 0);
  appendU8(runtime, 1);
  appendU32(runtime, 0);

  std::vector<uint8_t> code;
  appendU8(code, static_cast<uint8_t>(Op::I32_CONST));
  appendU16(code, 0);
  appendU32(code, 7);
  appendU8(code, static_cast<uint8_t>(Op::RET));
  appendU16(code, 0);

  std::vector<uint8_t> functions;
  appendU16(functions, 3);
  appendU16(functions, 0);
  appendVarU(functions, callableTemplate ? 0 : 1);

  std::vector<TestSection> sections = {
      {SectionKind::STRINGS, std::move(strings)},
      {SectionKind::MODULE_REFERENCES, std::move(references)},
      {SectionKind::TYPES, std::move(types)},
      {SectionKind::RUNTIME, std::move(runtime)},
  };

  if (!callableTemplate) {
    appendU8(functions, 1); // type owner
    appendVarU(functions, 1);
    appendVarU(functions, 2);
    appendU8(functions, constructor ? 3 : 2); // FUNCTIONS constructor/instance
    appendVarU(functions, 0);
    appendVarU(functions, 0); // named parameters
    appendVarU(functions, 0);
    appendU8(functions, 1);
    appendVarU(functions, registerCount); // registers
    appendVarU(functions, 1); // locals
    appendVarU(functions, argumentCount);
    appendVarU(functions, 0);
    appendVarU(functions, 0);
    appendVarU(functions, 1); // register descriptors
    appendVarU(functions, 0); // define descriptor
    appendU8(functions, 0);
    appendVarU(functions, 0);
    appendU8(functions, 1);
    appendU8(functions, 0);
    appendVarU(functions, 1); // receiver local descriptor
    appendVarU(functions, 0); // define descriptor
    appendU8(functions, 2);
    appendVarU(functions, 1);
    appendU8(functions, 1);
    appendU8(functions, 0);
    appendVarU(functions, 0); // local storage
    appendVarU(functions, 0); // local references
    appendVarU(functions, code.size());
    appendVarU(functions, 0); // try regions
    appendVarU(functions, 0); // handlers
    appendVarU(functions, 0); // debug spans
    appendVarU(functions, 0); // patches
    appendVarU(functions, 0); // relocations
    appendVarU(functions, 0); // indirect-call evidence
    sections.push_back({SectionKind::FUNCTIONS, std::move(functions)});
    sections.push_back({SectionKind::CODE, std::move(code)});
    return buildRmodFile(sections);
  }

  sections.push_back({SectionKind::FUNCTIONS, std::move(functions)});
  std::vector<uint8_t> templates;
  appendRichHeader(templates, 2);
  appendVarU(templates, 1); // callable templates
  appendU8(templates, 1); // type owner
  appendU32(templates, 1);
  appendU32(templates, 2);
  appendU8(templates, constructor ? 5 : 2); // contract constructor/instance
  appendU32(templates, 0);
  appendVarU(templates, 1); // rmod Type.0 parameter
  appendU8(templates, 0);
  appendU32(templates, 0);
  appendVarU(templates, 0); // named parameters
  appendClosedTypeReference(templates, 0);
  appendVarU(templates, registerCount); // registers
  appendVarU(templates, 1); // locals
  appendVarU(templates, argumentCount);
  appendVarU(templates, 0);
  appendVarU(templates, 0);
  appendVarU(templates, 1); // register descriptors
  appendU8(templates, 0);
  appendBodyClosedType(templates, 0);
  appendU8(templates, 0);
  appendVarU(templates, 1); // receiver local descriptor
  appendU8(templates, 2);
  appendU8(templates, 2); // constructed Owner<T>
  appendVarU(templates, 1);
  appendVarU(templates, 1);
  appendBodyGenericType(templates, 0);
  appendU8(templates, 1);
  appendU8(templates, 0);
  appendVarU(templates, 0); // local storage
  appendVarU(templates, 0); // local references
  appendVarU(templates, code.size());
  appendVarU(templates, 0); // try regions
  appendVarU(templates, 0); // handlers
  appendVarU(templates, 0); // debug spans
  appendVarU(templates, 0); // patches
  appendVarU(templates, 0); // relocations
  appendVarU(templates, 0); // indirect-call evidence
  templates.insert(templates.end(), code.begin(), code.end());
  appendVarU(templates, 0); // type templates
  sections.push_back({SectionKind::TEMPLATES, std::move(templates)});
  return buildRmodFile(sections);
}

// `classVtable`, when given, is the class template's vtable (its count and
// entries), and TEMPLATES ends with it: for payloads cut inside a vtable.
std::vector<uint8_t> makeRmodRichFile(uint8_t firstTypeTemplateKind = 0,
                                      uint8_t closureRecipeKind = 1,
                                      const std::vector<uint8_t>* classVtable = nullptr) {
  auto functionFile = makeRmodFunctionFile();
  std::vector<TestSection> sections;
  const auto sectionCount = readU32At(functionFile, kSectionCountOffset);
  for (uint32_t index = 0; index < sectionCount; ++index) {
    const auto entry = kDirectoryOffset + index * kDirectoryEntrySize;
    const auto kind = static_cast<SectionKind>(readU32At(functionFile, entry));
    const auto offset = readU32At(functionFile, entry + 4);
    const auto size = readU32At(functionFile, entry + 8);
    sections.push_back({
        kind,
        std::vector<uint8_t>(
            functionFile.begin() + static_cast<ptrdiff_t>(offset),
            functionFile.begin() + static_cast<ptrdiff_t>(offset + size))});
  }

  auto& strings = sectionPayload(sections, SectionKind::STRINGS);
  strings.clear();
  appendVarU(strings, 7);
  appendString(strings, "rmod.exec"); // 0
  appendString(strings, "Api"); // 1
  appendString(strings, "main"); // 2
  appendString(strings, "main.caldril"); // 3
  appendString(strings, "Box"); // 4
  appendString(strings, "Readable"); // 5
  appendString(strings, "convert"); // 6

  auto& types = sectionPayload(sections, SectionKind::TYPES);
  types.clear();
  appendU16(types, 1);
  appendVarU(types, 4);
  appendU8(types, 0); // Int32
  appendU8(types, 2);
  appendU8(types, 0); // Object
  appendU8(types, 4);
  appendU8(types, 1); // Api.Box<T>
  appendU32(types, 0);
  appendVarU(types, 1);
  appendU32(types, 1);
  appendU32(types, 4);
  appendU32(types, 1);
  appendU8(types, 1); // Api.Readable<T>
  appendU32(types, 0);
  appendVarU(types, 1);
  appendU32(types, 1);
  appendU32(types, 5);
  appendU32(types, 1);

  auto& functions = sectionPayload(sections, SectionKind::FUNCTIONS);
  functions.resize(functions.size() - 3);
  functions[41] = 0; // catch instead of finally
  functions[43] = 1; // catch-code presence
  functions.insert(functions.begin() + 44, {15, 0}); // DivByZero
  appendVarU(functions, 0); // patches
  appendVarU(functions, 0); // relocations
  appendVarU(functions, 0); // indirect-call evidence

  std::vector<uint8_t> instantiations;
  appendRichHeader(instantiations);
  appendVarU(instantiations, 1);
  appendU8(instantiations, 0); // callable target
  appendNamespaceSymbol(instantiations, 6, 0, 1);
  appendVarU(instantiations, 1);
  appendClosedTypeReference(instantiations, 0);
  appendVarU(instantiations, 1);
  appendU32(instantiations, 0);

  std::vector<uint8_t> templates;
  appendRichHeader(templates, 2);
  appendVarU(templates, 1); // callable templates
  appendNamespaceSymbol(templates, 6, 0, 1);
  appendVarU(templates, 1); // generic parameters
  appendU8(templates, 1); // function owner
  appendU32(templates, 0);
  appendVarU(templates, 0); // signature parameters
  appendClosedTypeReference(templates, 0); // return i32
  appendVarU(templates, 1); // registers
  appendVarU(templates, 0); // locals
  appendVarU(templates, 0); // arguments
  appendVarU(templates, 0); // local memory
  appendVarU(templates, 0); // return memory
  appendVarU(templates, 1); // register slots
  appendU8(templates, 0); // i32 storage
  appendBodyClosedType(templates, 0);
  appendU8(templates, 0); // ordinary role
  appendVarU(templates, 0); // local slots
  appendVarU(templates, 0); // local storage
  appendVarU(templates, 0); // local references
  appendVarU(templates, sectionPayload(sections, SectionKind::CODE).size()); // inline code size
  appendVarU(templates, 1); // try regions
  appendVarU(templates, 0);
  appendVarU(templates, 7);
  appendVarU(templates, 0);
  appendVarU(templates, 1);
  appendVarU(templates, 1); // handlers
  appendU8(templates, 0); // catch
  appendVarU(templates, 7);
  appendU8(templates, 1);
  appendU16(templates, 15); // DivByZero
  appendVarU(templates, 0); // debug spans
  appendVarU(templates, 1); // patches
  appendU8(templates, 0); // ConstTid
  appendVarU(templates, 0);
  appendU8(templates, 0);
  appendBodyGenericType(templates, 1);
  appendU8(templates, 1); // outer witness
  appendVarU(templates, 0); // relocations
  appendVarU(templates, 0); // indirect-call evidence
  templates.insert(
      templates.end(), sectionPayload(sections, SectionKind::CODE).begin(), sectionPayload(sections, SectionKind::CODE).end());

  appendVarU(templates, 2); // type templates
  appendU8(templates, firstTypeTemplateKind); // class (2: a class of capture cells)
  appendU32(templates, 2);
  appendVarU(templates, 1);
  appendU8(templates, 0); // type generic
  appendU32(templates, 0);
  appendU8(templates, 0); // no base
  appendVarU(templates, 1); // interfaces
  appendU8(templates, 2); // constructed
  appendU32(templates, 3);
  appendVarU(templates, 1);
  appendGenericTypeReference(templates, 0);
  appendU8(templates, 1); // constructed non-nullable
  appendU32(templates, 4); // layout header
  appendU32(templates, 4); // minimum alignment
  appendVarU(templates, 1); // fields
  appendU32(templates, 0);
  appendU32(templates, 4);
  appendGenericTypeReference(templates, 0);
  appendU8(templates, 2); // reference storage
  appendU8(templates, 1); // mutable
  appendVarU(templates, 0); // methods
  if (classVtable) {
    templates.insert(templates.end(), classVtable->begin(), classVtable->end());
  } else {
    appendVarU(templates, 0); // vtable
    appendVarU(templates, 0); // interface dispatch
    appendU8(templates, 1); // closure body
    appendU8(templates, closureRecipeKind); // template recipe (2, Inherited, has no payload)
    if (closureRecipeKind != 2)
      appendU32(templates, 0);
    appendU8(templates, 1); // interface template
    appendU32(templates, 3);
    appendVarU(templates, 1);
    appendU8(templates, 0);
    appendU32(templates, 0);
    appendVarU(templates, 0); // bases
    appendVarU(templates, 0); // members
  }

  std::vector<uint8_t> closures;
  appendRichHeader(closures);
  appendVarU(closures, 1);
  appendU32(closures, 2);
  appendU32(closures, 0);

  std::vector<uint8_t> classes;
  appendRichHeader(classes);
  appendVarU(classes, 1);
  appendU32(classes, 2);
  appendU8(classes, 1); // heap object
  appendU32(classes, 4);
  appendU32(classes, 8);
  appendU32(classes, 4);
  appendVarU(classes, 1);
  appendU32(classes, 4);
  appendU32(classes, 4);
  appendU32(classes, 4);
  appendU8(classes, 0);
  appendU32(classes, 0xFFFFFFFFu); // no field type
  appendVarU(classes, 0);

  std::vector<uint8_t> vtables;
  appendRichHeader(vtables);
  appendVarU(vtables, 1);
  appendU32(vtables, 2);
  appendU8(vtables, 0);
  appendVarU(vtables, 1);
  appendVarU(vtables, 0); // method signature parameters
  appendU32(vtables, 0); // method return Int32
  appendU8(vtables, 1); // non-nullable
  appendU32(vtables, 0);

  std::vector<uint8_t> itables;
  appendRichHeader(itables);
  appendVarU(itables, 1);
  appendU32(itables, 2);
  appendVarU(itables, 1);
  appendU32(itables, 3);
  appendVarU(itables, 1);
  appendVarU(itables, 0); // method signature parameters
  appendU32(itables, 0); // method return Int32
  appendU8(itables, 1); // non-nullable
  appendU32(itables, 0);

  std::vector<uint8_t> exports;
  appendRichHeader(exports, 2);
  appendVarU(exports, 1); // types
  appendNamespaceSymbol(exports, 4, 3, 1);
  appendU32(exports, 2);
  appendU8(exports, 1); // type-template body
  appendU32(exports, 0);
  appendU8(exports, 0); // class descriptor
  appendU8(exports, 0); // ordinary intrinsic type role
  appendU8(exports, 0); // no base
  appendVarU(exports, 0); // interfaces
  appendVarU(exports, 0); // fields
  appendVarU(exports, 0); // methods
  appendU8(exports, 0); // no alias target
  appendU64(exports, 1);
  appendU64(exports, 2);
  appendU64(exports, 3);
  appendU64(exports, 4);
  appendVarU(exports, 1); // callables
  appendNamespaceSymbol(exports, 6, 0, 1);
  appendVarU(exports, 1);
  appendU8(exports, 1);
  appendU32(exports, 0);
  appendVarU(exports, 0);
  appendClosedTypeReference(exports, 0);
  appendU8(exports, 1); // callable-template body
  appendU32(exports, 0);
  appendVarU(exports, 0); // tokens

  sections.insert(sections.end() - 1, {
      {SectionKind::INSTANTIATIONS, std::move(instantiations)},
      {SectionKind::TEMPLATES, std::move(templates)},
      {SectionKind::CLOSURES, std::move(closures)},
      {SectionKind::CLASSES, std::move(classes)},
      {SectionKind::VTABLES, std::move(vtables)},
      {SectionKind::ITABLES, std::move(itables)},
      {SectionKind::EXPORTS, std::move(exports)},
  });
  return buildRmodFile(sections);
}

std::vector<uint8_t> makeRmodCallPatchFile(
    bool includePatch,
    uint32_t patchOffset = 0) {
  const auto richFile = makeRmodRichFile();
  std::vector<TestSection> sections;
  const auto sectionCount = readU32At(richFile, kSectionCountOffset);
  for (uint32_t index = 0; index < sectionCount; ++index) {
    const auto entry = kDirectoryOffset + index * kDirectoryEntrySize;
    const auto kind = static_cast<SectionKind>(readU32At(richFile, entry));
    const auto offset = readU32At(richFile, entry + 4);
    const auto size = readU32At(richFile, entry + 8);
    sections.push_back({
        kind,
        std::vector<uint8_t>(
            richFile.begin() + static_cast<ptrdiff_t>(offset),
            richFile.begin() + static_cast<ptrdiff_t>(offset + size))});
  }

  auto functions = std::find_if(
      sections.begin(),
      sections.end(),
      [](const TestSection& section) {
        return section.kind == SectionKind::FUNCTIONS;
      });
  auto code = std::find_if(
      sections.begin(),
      sections.end(),
      [](const TestSection& section) {
        return section.kind == SectionKind::CODE;
      });
  REQUIRE(functions != sections.end());
  REQUIRE(code != sections.end());
  REQUIRE(functions->payload.size() >= 2);
  REQUIRE(code->payload.size() == 10);

  code->payload[0] = static_cast<uint8_t>(Op::CALL);
  code->payload[1] = 0xFF;
  code->payload[2] = 0xFF;
  code->payload[3] = static_cast<uint8_t>(Op::END_FINALLY);
  code->payload[4] = static_cast<uint8_t>(Op::END_FINALLY);
  code->payload[5] = static_cast<uint8_t>(Op::END_FINALLY);
  code->payload[6] = static_cast<uint8_t>(Op::END_FINALLY);

  // makeRmodRichFile appends empty patch, relocation, and evidence vectors.
  functions->payload.resize(functions->payload.size() - 3);
  appendVarU(functions->payload, includePatch ? 1 : 0);
  if (includePatch) {
    appendU8(
        functions->payload,
        static_cast<uint8_t>(RmodBodyPatchKind::CallTemplate));
    appendVarU(functions->payload, patchOffset);
    appendVarU(functions->payload, 0);
  }
  appendVarU(functions->payload, 0);
  appendVarU(functions->payload, 0);
  return buildRmodFile(sections);
}

std::vector<uint8_t> makeRmodContractFile(uint8_t role = 4, bool describesToken = false) {
  auto functionFile = makeRmodFunctionFile();
  std::vector<TestSection> sections;
  const auto sectionCount = readU32At(functionFile, kSectionCountOffset);
  for (uint32_t index = 0; index < sectionCount; ++index) {
    const auto entry = kDirectoryOffset + index * kDirectoryEntrySize;
    const auto kind = static_cast<SectionKind>(readU32At(functionFile, entry));
    const auto offset = readU32At(functionFile, entry + 4);
    const auto size = readU32At(functionFile, entry + 8);
    sections.push_back({
        kind,
        std::vector<uint8_t>(
            functionFile.begin() + static_cast<ptrdiff_t>(offset),
            functionFile.begin() + static_cast<ptrdiff_t>(offset + size))});
  }

  auto& strings = sectionPayload(sections, SectionKind::STRINGS);
  strings.clear();
  appendVarU(strings, 9);
  appendString(strings, "rmod.exec"); // 0
  appendString(strings, "Api"); // 1
  appendString(strings, "main"); // 2
  appendString(strings, "main.caldril"); // 3
  appendString(strings, "rmod.dependency"); // 4
  appendString(strings, "Widget"); // 5
  appendString(strings, "clock"); // 6
  appendString(strings, "value"); // 7
  appendString(strings, "map"); // 8

  auto& types = sectionPayload(sections, SectionKind::TYPES);
  types.clear();
  appendU16(types, 1);
  appendVarU(types, 5);
  appendU8(types, 0); // built-in Int32
  appendU8(types, 2);
  appendU8(types, 0); // built-in Object
  appendU8(types, 4);
  appendU8(types, 1); // current Api.Widget<T>
  appendU32(types, 0);
  appendVarU(types, 1);
  appendU32(types, 1);
  appendU32(types, 5);
  appendU32(types, 1);
  appendU8(types, 1); // dependency Api.Widget<T>
  appendU32(types, 4);
  appendVarU(types, 1);
  appendU32(types, 1);
  appendU32(types, 5);
  appendU32(types, 1);

  appendU8(types, 1); // private interface
  appendU32(types, 0);
  appendVarU(types, 0);
  appendU32(types, 6);
  appendU32(types, 0);

  auto appendNamespaceIdentity = [](std::vector<uint8_t>& payload,
                                    uint32_t moduleSid,
                                    uint32_t nameSid,
                                    uint8_t declarationKind,
                                    uint32_t arity) {
    appendU8(payload, 0);
    appendU32(payload, moduleSid);
    appendVarU(payload, 1);
    appendU32(payload, 1);
    appendU32(payload, nameSid);
    appendU8(payload, declarationKind);
    appendU32(payload, arity);
  };
  auto appendClosedReference = [](std::vector<uint8_t>& payload,
                                  uint32_t typeIndex,
                                  uint8_t nullability) {
    appendU8(payload, 0);
    appendU32(payload, typeIndex);
    appendU8(payload, nullability);
  };

  std::vector<uint8_t> imports;
  appendU16(imports, 2);
  appendU16(imports, 0);
  appendVarU(imports, 3);
  appendU8(imports, 0); // callable
  appendNamespaceIdentity(imports, 4, 8, 0, 1);
  appendVarU(imports, 1);
  appendU8(imports, 1); // function generic owner
  appendU32(imports, 0);
  appendVarU(imports, 1); // signature parameter count
  appendU8(imports, 3); // array reference
  appendU8(imports, 1); // generic parameter element
  appendU8(imports, 1);
  appendU32(imports, 0);
  appendU8(imports, 1);
  appendU8(imports, 2); // nullable array
  appendU8(imports, 0); // value
  appendU8(imports, 0); // immutable
  appendU8(imports, 1); // generic return
  appendU8(imports, 1);
  appendU32(imports, 0);
  appendU8(imports, 1);
  appendU8(imports, 1); // type
  appendNamespaceIdentity(imports, 4, 5, 3, 1);
  appendU32(imports, 3);
  appendU64(imports, 1);
  appendU64(imports, 2);
  appendU64(imports, 3);
  appendU64(imports, 4);
  appendU8(imports, 2); // token
  appendNamespaceIdentity(imports, 4, 6, 4, 0);
  appendU32(imports, 4);
  appendU8(imports, 1);
  appendU8(imports, 1); // Provision

  std::vector<uint8_t> tokens;
  appendU16(tokens, describesToken ? 3 : 2);
  appendU16(tokens, 0);
  appendVarU(tokens, 1);
  appendNamespaceIdentity(tokens, 0, 6, 4, 0);
  appendU32(tokens, 4);
  appendU8(tokens, 1);
  if (describesToken) {
    appendU8(tokens, 0);   // a service token
    appendU8(tokens, 1);   // with a description
    appendU32(tokens, 6);
  } else {
    appendU8(tokens, 1);
  }

  std::vector<uint8_t> exports;
  appendU16(exports, 2);
  appendU16(exports, 0);
  appendVarU(exports, 1); // type count
  appendNamespaceIdentity(exports, 0, 5, 3, 1);
  appendU32(exports, 2); // nominal type
  appendU8(exports, 0); // closed body
  appendU32(exports, 2);
  appendU8(exports, 0); // class
  appendU8(exports, role); // by default the Task intrinsic type role
  appendU8(exports, 1); // base present
  appendClosedReference(exports, 1, 1); // Object
  appendVarU(exports, 0); // interfaces
  appendVarU(exports, 1); // fields
  appendU32(exports, 7); // value
  appendU8(exports, 1); // generic parameter reference
  appendU8(exports, 0); // type owner
  appendU32(exports, 0);
  appendU8(exports, 1);
  appendU8(exports, 2); // Reference storage
  appendU8(exports, 1); // mutable
  appendVarU(exports, 0); // methods
  appendU8(exports, 0); // no alias target
  appendU64(exports, 11);
  appendU64(exports, 12);
  appendU64(exports, 13);
  appendU64(exports, 14);
  appendVarU(exports, 1); // callable count
  appendNamespaceIdentity(exports, 0, 2, 0, 0);
  appendVarU(exports, 0); // generic parameters
  appendVarU(exports, 0); // signature parameters
  appendClosedReference(exports, 0, 1);
  appendU8(exports, 0); // function body
  appendU32(exports, 0);
  appendVarU(exports, 1); // token count
  appendNamespaceIdentity(exports, 0, 6, 4, 0);
  appendU32(exports, 0);
  appendU32(exports, 4);
  appendU8(exports, 1);

  sections.push_back({SectionKind::IMPORTS, std::move(imports)});
  sections.push_back({SectionKind::TOKENS, std::move(tokens)});
  sections.push_back({SectionKind::EXPORTS, std::move(exports)});
  return buildRmodFile(sections);
}

std::vector<uint8_t> makeMinimalModuleFile() {
  return makeRmodIdentityFile();
}

void checkMalformedEnvelope(const std::vector<uint8_t>& buffer, const std::string& expectedError) {
  ModuleImage loaded;
  std::string error;
  CHECK_FALSE(readModuleFile(buffer, loaded, &error));
  CHECK(error.find(expectedError) != std::string::npos);
}

} // namespace

namespace {

// TYPES: object, Ok, Err, Ok | Err, "fast" | "precise", string. `edit`
// rewrites the union or choice record before the file is built.
std::vector<uint8_t> makeContractIdentityFile(
    uint16_t typesSchema,
    const std::function<void(std::vector<uint8_t>& unionRecord,
                             std::vector<uint8_t>& choiceRecord)>& edit = {}) {
  std::vector<uint8_t> strings;
  appendVarU(strings, 5);
  for (const auto* value : {"contract.main", "Ok", "Err", "fast", "precise"})
    appendString(strings, value);
  std::vector<uint8_t> references;
  appendU16(references, 1);
  appendVarU(references, 0);

  std::vector<uint8_t> unionRecord;
  appendU8(unionRecord, 5);
  appendVarU(unionRecord, 2);
  appendU32(unionRecord, 1);
  appendU8(unionRecord, 0);
  appendU32(unionRecord, 2);
  appendU8(unionRecord, 0);
  std::vector<uint8_t> choiceRecord;
  appendU8(choiceRecord, 6);
  appendVarU(choiceRecord, 2);
  appendU32(choiceRecord, 3);
  appendU32(choiceRecord, 4);
  if (edit)
    edit(unionRecord, choiceRecord);

  std::vector<uint8_t> types;
  appendU16(types, typesSchema);
  appendVarU(types, 6);
  appendU8(types, 0);
  appendU8(types, 4);
  for (const uint32_t name : {1u, 2u}) {
    appendU8(types, 1);
    appendU32(types, 0);
    appendVarU(types, 0);
    appendU32(types, name);
    appendU32(types, 0);
  }
  types.insert(types.end(), unionRecord.begin(), unionRecord.end());
  types.insert(types.end(), choiceRecord.begin(), choiceRecord.end());
  appendU8(types, 0);
  appendU8(types, 3);

  std::vector<uint8_t> runtime;
  appendU16(runtime, 1);
  appendU32(runtime, 0);
  appendU8(runtime, 0);
  return buildRmodFile({
      {SectionKind::STRINGS, std::move(strings)},
      {SectionKind::MODULE_REFERENCES, std::move(references)},
      {SectionKind::TYPES, std::move(types)},
      {SectionKind::RUNTIME, std::move(runtime)},
      {SectionKind::FUNCTIONS, {3, 0, 0, 0, 0}},
  });
}

} // namespace

// spec: RMOD-IDENTITY-001(2), RMOD-IDENTITY-003(1), RMOD-IDENTITY-003(2), RMOD-IDENTITY-003(3), VM-LOAD-010(1)
TEST_CASE("Module format - unions and string choices are TYPES schema 2 identities") {
  SUBCASE("schema 2 reads both and erases them to their carriers") {
    ModuleImage loaded;
    std::string error;
    INFO(error);
    REQUIRE(readModuleFile(makeContractIdentityFile(2), loaded, &error));
    REQUIRE(loaded.rmodTypes.size() == 6);
    CHECK(loaded.rmodTypes[3].kind == RmodTypeKind::Union);
    CHECK(loaded.rmodTypes[3].members.size() == 2);
    CHECK(loaded.rmodTypes[4].kind == RmodTypeKind::StringChoice);
    CHECK(loaded.rmodTypes[4].choiceSids == std::vector<uint32_t>{3, 4});
    REQUIRE(loaded.rmodErasedTypeClasses.size() == 6);
    CHECK(loaded.rmodErasedTypeClasses[3] == loaded.rmodErasedTypeClasses[0]);
    CHECK(loaded.rmodErasedTypeClasses[4] == loaded.rmodErasedTypeClasses[5]);
    CHECK(loaded.rmodErasedTypeClasses[1] != loaded.rmodErasedTypeClasses[2]);
  }

  SUBCASE("schema 1 has no union or choice kind") {
    checkMalformedEnvelope(makeContractIdentityFile(1), "TYPES entry has invalid kind");
  }

  SUBCASE("a union member carries no nullability of its own") {
    checkMalformedEnvelope(
        makeContractIdentityFile(2, [](auto& unionRecord, auto&) { unionRecord[6] = 2; }),
        "union member carries its own nullability");
  }

  SUBCASE("a union has at least two members") {
    checkMalformedEnvelope(
        makeContractIdentityFile(2, [](auto& unionRecord, auto&) {
          unionRecord.resize(7);
          unionRecord[1] = 1;
        }),
        "union has fewer than two members");
  }

  SUBCASE("a union member has a checked union representation") {
    checkMalformedEnvelope(
        makeContractIdentityFile(2, [](auto& unionRecord, auto&) { unionRecord[2] = 0; }),
        "no checked union representation");
  }

  SUBCASE("the loader requires union members in canonical order") {
    const auto link = [](const std::vector<uint8_t>& file, std::string& error) {
      std::vector<ModuleImage> images(1);
      REQUIRE(readModuleFile(file, images[0], &error));
      LoadedProgram program;
      return loadProgram(images, program, &error);
    };
    std::string error;
    INFO(error);
    CHECK(link(makeContractIdentityFile(2), error));
    // `2:Ok` precedes `3:Err` in fingerprint encoding order.
    CHECK_FALSE(link(
        makeContractIdentityFile(2, [](auto& unionRecord, auto&) {
          std::swap_ranges(unionRecord.begin() + 2, unionRecord.begin() + 7, unionRecord.begin() + 7);
        }),
        error));
    CHECK(error.find("union members are not in canonical order") != std::string::npos);
  }

  SUBCASE("string choice values are distinct and ordered") {
    checkMalformedEnvelope(
        makeContractIdentityFile(2, [](auto&, auto& choiceRecord) {
          std::swap_ranges(choiceRecord.begin() + 2, choiceRecord.begin() + 6, choiceRecord.begin() + 6);
        }),
        "string choice values are not distinct and ordered");
  }
}

namespace {

// TYPES: string, f64, [string, f64?]; CLASSES: the tuple's layout, which
// `edit` may rewrite. A nullable f64 is a boxed reference, so both fields are
// one traced slot.
std::vector<uint8_t> makeTupleFile(
    std::string_view module,
    const std::function<void(std::vector<uint8_t>& tupleRecord,
                             std::vector<uint32_t>& fieldTypes)>& edit = {}) {
  std::vector<uint8_t> strings;
  appendVarU(strings, 1);
  appendString(strings, module);
  std::vector<uint8_t> references;
  appendU16(references, 1);
  appendVarU(references, 0);

  std::vector<uint8_t> tupleRecord;
  appendU8(tupleRecord, 7);
  appendVarU(tupleRecord, 2);
  appendU32(tupleRecord, 0);
  appendU8(tupleRecord, 1);
  appendU32(tupleRecord, 1);
  appendU8(tupleRecord, 2);
  std::vector<uint32_t> fieldTypes{0, 1};
  if (edit)
    edit(tupleRecord, fieldTypes);

  std::vector<uint8_t> types;
  appendU16(types, 2);
  appendVarU(types, 3);
  appendU8(types, 0);
  appendU8(types, 3);
  appendU8(types, 0);
  appendU8(types, 11);
  types.insert(types.end(), tupleRecord.begin(), tupleRecord.end());

  std::vector<uint8_t> runtime;
  appendU16(runtime, 1);
  appendU32(runtime, 0);
  appendU8(runtime, 0);

  std::vector<uint8_t> classes;
  appendRichHeader(classes);
  appendVarU(classes, 1);
  appendU32(classes, 2);
  appendU8(classes, static_cast<uint8_t>(RmodModuleLayoutKind::HeapObject));
  appendU32(classes, 4);
  appendU32(classes, 4 + 4 * static_cast<uint32_t>(fieldTypes.size()));
  appendU32(classes, 4);
  appendVarU(classes, fieldTypes.size());
  for (std::size_t index = 0; index < fieldTypes.size(); ++index) {
    appendU32(classes, 4 + 4 * static_cast<uint32_t>(index));
    appendU32(classes, 4);
    appendU32(classes, 4);
    appendU8(classes, 1);
    appendU32(classes, fieldTypes[index]);
  }
  appendVarU(classes, fieldTypes.size());
  for (std::size_t index = 0; index < fieldTypes.size(); ++index)
    appendU32(classes, 4 + 4 * static_cast<uint32_t>(index));

  return buildRmodFile({
      {SectionKind::STRINGS, std::move(strings)},
      {SectionKind::MODULE_REFERENCES, std::move(references)},
      {SectionKind::TYPES, std::move(types)},
      {SectionKind::RUNTIME, std::move(runtime)},
      {SectionKind::FUNCTIONS, {3, 0, 0, 0, 0}},
      {SectionKind::CLASSES, std::move(classes)},
  });
}

bool linkModules(const std::vector<std::vector<uint8_t>>& files,
                 LoadedProgram& program,
                 std::string& error) {
  std::vector<ModuleImage> images(files.size());
  for (std::size_t index = 0; index < files.size(); ++index) {
    if (!readModuleFile(files[index], images[index], &error))
      return false;
  }
  return loadProgram(images, program, &error);
}

} // namespace

// spec: RMOD-IDENTITY-004(1), VM-LOAD-011(1), VM-LOAD-011(2)
TEST_CASE("Module format - a tuple is one runtime type laid out by its elements") {
  SUBCASE("every module's tuple is the same class") {
    LoadedProgram program;
    std::string error;
    INFO(error);
    REQUIRE(linkModules({makeTupleFile("tuple.a"), makeTupleFile("tuple.b")}, program, error));
    const auto first = program.modules[0].rmodTypeRuntimeIds[2];
    CHECK(first == program.modules[1].rmodTypeRuntimeIds[2]);
    CHECK(program.runtimeTypeKinds[first] == RuntimeTypeKind::Class);
    CHECK(program.runtimeTypes[first].displayName == "[string, f64?]");
  }

  SUBCASE("a tuple has at least one element") {
    checkMalformedEnvelope(
        makeTupleFile("tuple.a", [](auto& tupleRecord, auto& fieldTypes) {
          tupleRecord.resize(2);
          tupleRecord[1] = 0;
          fieldTypes.clear();
        }),
        "tuple has no elements");
  }

  SUBCASE("a layout field of another type does not match") {
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(linkModules(
        {makeTupleFile("tuple.a", [](auto&, auto& fieldTypes) { fieldTypes[1] = 0; })},
        program,
        error));
    CHECK(error.find("tuple layout does not match its elements") != std::string::npos);
  }

  SUBCASE("a layout with a missing field does not match") {
    LoadedProgram program;
    std::string error;
    CHECK_FALSE(linkModules(
        {makeTupleFile("tuple.a", [](auto&, auto& fieldTypes) { fieldTypes.pop_back(); })},
        program,
        error));
    CHECK(error.find("tuple layout does not match its elements") != std::string::npos);
  }
}

// spec: CONTRACT-DISCIPLINE-003(1), CONTRACT-DISCIPLINE-003(2)
TEST_CASE("Module format - unknown versions fail before malformed payload records") {
  for (const auto version : {uint16_t{0}, uint16_t{6}, uint16_t{7}, uint16_t{8}, uint16_t{9}, uint16_t{11}, uint16_t{65535}}) {
    auto buffer = makeMinimalModuleFile();
    writeU16At(buffer, kVersionOffset, version);
    const auto strings = findPayloadOffset(buffer, SectionKind::STRINGS);
    REQUIRE(strings != std::numeric_limits<size_t>::max());
    buffer.resize(strings); // The envelope version must win over damaged records.
    checkMalformedEnvelope(buffer, "unsupported module version");
  }
}

// spec: VM-LOAD-002(1), RMOD-IDENTITY-001(2)
TEST_CASE("Module format - accepts v10 envelope") {
  const auto buffer = makeRmodIdentityFile();

  ModuleImage loaded;
  std::string error;
  REQUIRE(readModuleFile(buffer, loaded, &error));
  CHECK(loaded.stringPool[loaded.moduleNameSid] == "rmod.main");
  REQUIRE(loaded.rmodModuleReferences.size() == 2);
  CHECK(loaded.rmodModuleReferences[0].ordinal == 0);
  CHECK(loaded.rmodModuleReferences[0].identitySid == 1);
  CHECK(loaded.rmodModuleReferences[1].ordinal == 1);
  CHECK(loaded.rmodModuleReferences[1].identitySid == 2);
  CHECK(loaded.moduleReferenceNameSids == std::vector<uint32_t>{1, 2});

  REQUIRE(loaded.rmodTypes.size() == 5);
  CHECK(loaded.rmodTypes[0].kind == RmodTypeKind::BuiltIn);
  CHECK(loaded.rmodTypes[0].builtInKind == RmodBuiltInType::Int32);
  CHECK(loaded.rmodTypes[1].kind == RmodTypeKind::Nominal);
  CHECK(loaded.rmodTypes[1].moduleIdentitySid == 2);
  CHECK(loaded.rmodTypes[1].namespacePath == std::vector<uint32_t>{3});
  CHECK(loaded.rmodTypes[1].nameSid == 4);
  CHECK(loaded.rmodTypes[1].genericArity == 1);
  CHECK(loaded.rmodTypes[2].kind == RmodTypeKind::Constructed);
  CHECK(loaded.rmodTypes[2].definitionTypeIndex == 1);
  REQUIRE(loaded.rmodTypes[2].arguments.size() == 1);
  CHECK(loaded.rmodTypes[2].arguments[0].typeIndex == 0);
  CHECK(loaded.rmodTypes[3].kind == RmodTypeKind::Array);
  CHECK(loaded.rmodTypes[3].element.typeIndex == 2);
  CHECK(loaded.rmodTypes[3].element.nullability == RmodNullability::Nullable);
  CHECK(loaded.rmodTypes[4].kind == RmodTypeKind::Function);
  CHECK(loaded.rmodTypes[4].returnType.typeIndex == 0);
  REQUIRE(loaded.rmodTypes[4].parameters.size() == 1);
  CHECK(loaded.rmodTypes[4].parameters[0].type.typeIndex == 3);
  CHECK(loaded.rmodTypes[4].parameters[0].passing == RmodPassStyle::RefMut);
  CHECK(loaded.rmodTypes[4].parameters[0].mutability == RmodMutability::Mutable);
  REQUIRE(loaded.rmodI32TypeIndex.has_value());
  CHECK(*loaded.rmodI32TypeIndex == 0);
  CHECK(loaded.i32TypeId == 0);
}

// spec: VM-LOAD-001(1)
TEST_CASE("Module format - ordinary function retains wire facts and executes") {
  const auto buffer = makeRmodFunctionFile();

  ModuleImage loaded;
  std::string error;
  REQUIRE(readModuleFile(buffer, loaded, &error));
  REQUIRE(loaded.rmodFunctions.size() == 1);
  const auto& rmod = loaded.rmodFunctions[0];
  CHECK(rmod.identity.ownerKind == RmodFunctionOwnerKind::Namespace);
  CHECK(rmod.identity.ownerModuleSid == 0);
  CHECK(rmod.identity.namespacePath == std::vector<uint32_t>{1});
  CHECK(rmod.identity.nameSid == 2);
  CHECK(rmod.identity.declarationKind ==
        RmodSymbolDeclarationKind::FreeFunction);
  CHECK(rmod.identity.declaredGenericArity == 0);
  CHECK(rmod.signature.parameters.empty());
  CHECK(rmod.signature.returnType.typeIndex == 0);
  CHECK(rmod.signature.returnType.nullability == RmodNullability::NonNullable);
  CHECK(rmod.frame.registerCount == 1);
  CHECK(rmod.frame.localCount == 1);
  REQUIRE(rmod.frame.registers.size() == 1);
  CHECK(rmod.frame.registers[0].kind == RmodCompilerValueKind::I32);
  CHECK(rmod.frame.registers[0].semanticType.typeIndex == 0);
  CHECK(rmod.frame.registers[0].role == RmodValueSlotRole::Ordinary);
  REQUIRE(rmod.frame.locals.size() == 1);
  CHECK(rmod.frame.locals[0].kind == RmodCompilerValueKind::I32);
  REQUIRE(rmod.frame.localStorage.size() == 1);
  CHECK(rmod.frame.localStorage[0].kind == RmodLocalStorageKind::Slot);
  CHECK(rmod.body.codeSize == 10);
  REQUIRE(rmod.body.tryRegions.size() == 1);
  CHECK(rmod.body.tryRegions[0].startPc == 0);
  CHECK(rmod.body.tryRegions[0].endPc == 7);
  REQUIRE(rmod.body.handlers.size() == 1);
  CHECK(rmod.body.handlers[0].kind == RmodExceptionHandlerKind::Finally);
  CHECK_FALSE(rmod.body.handlers[0].catchCode.has_value());
  REQUIRE(rmod.body.debugSpans.size() == 1);
  CHECK(rmod.body.debugSpans[0].documentSid == 3);
  CHECK(rmod.body.debugSpans[0].sourceStart == 5);
  CHECK(rmod.body.debugSpans[0].sourceLength == 4);

  REQUIRE(loaded.functions.size() == 1);
  CHECK(loaded.functions[0].name == "main");
  CHECK(loaded.functions[0].namespacePath.size() == 1);
  CHECK(loaded.functions[0].namespacePath[0].raw() == 1);
  CHECK(loaded.functions[0].regTypes == std::vector<VmValueType>{VmValueType::I32});
  CHECK(loaded.functions[0].localTypes == std::vector<VmValueType>{VmValueType::I32});
  CHECK(loaded.functions[0].tryRegions.size() == 1);
  CHECK(loaded.functions[0].handlers.size() == 1);
  CHECK(loaded.functions[0].debug.spans.size() == 1);

  ModuleLoadResult loadResult;
  REQUIRE_MESSAGE(loadSingleModule(buffer, loadResult), loadResult.error);
  const auto execution = exec(loadResult.program, FuncRef{0, 0});
  CHECK_FALSE(execution.trapped);
  CHECK(execution.value == 42);
}

// spec: VM-VER-004(1), VM-VER-004(2), VM-VAL-001(5), VM-VAL-004(2), VM-EXEC-008(3), OPCODE-003(1)
TEST_CASE("a function whose frame holds a struct or an address is refused at load") {
  const auto ordinary = RmodValueSlotRole::Ordinary;
  for (const auto& file : {makeRmodFunctionFile(ordinary, "rmod.exec", 8),
                           makeRmodFunctionFile(ordinary, "rmod.exec", 0, 8),
                           makeRmodFunctionFile(ordinary, "rmod.exec", 0, 0, RmodCompilerValueKind::Address)}) {
    ModuleLoadResult result;
    CHECK_FALSE(loadSingleModule(file, result));
    INFO(result.error);
    CHECK(result.error.find("a struct or an address in its frame, which modules no longer use: "
                            "build the module again with a current compiler") != std::string::npos);
  }
}

// spec: VM-LOAD-001(3)
TEST_CASE("module load result retains the images referenced by its successful program") {
  ModuleLoadResult result;
  {
    const auto temporaryBytes = makeRmodFunctionFile();
    REQUIRE_MESSAGE(loadSingleModule(temporaryBytes, result), result.error);
  }
  REQUIRE(result.success);
  REQUIRE(result.images.size() == 1);
  REQUIRE(result.program.modules.size() == 1);
  CHECK(result.program.modules[0].image == &result.images[0]);
  const auto execution = exec(result.program, FuncRef{0, 0});
  CHECK_FALSE(execution.trapped);
  CHECK(execution.value == 42);
}

// spec: VM-LOAD-003(1)
TEST_CASE("runtime section identity must reference one nonempty string") {
  for (int invalid = 0; invalid < 3; ++invalid) {
    auto file = makeRmodFunctionFile(RmodValueSlotRole::Ordinary, invalid == 1 ? "" : "rmod.exec");
    if (invalid == 2) writeU32At(file, findPayloadOffset(file, SectionKind::RUNTIME) + 4, 999);
    ModuleLoadResult result;
    CHECK(loadSingleModule(file, result) == (invalid == 0));
    if (invalid != 0) CHECK(result.error.find("module identity SID is invalid") != std::string::npos);
  }
}

TEST_CASE("Module format - Transport role survives wire decoding") {
  const auto buffer = makeRmodFunctionFile(RmodValueSlotRole::Transport);

  ModuleImage loaded;
  std::string error;
  INFO(error);
  REQUIRE(readModuleFile(buffer, loaded, &error));
  REQUIRE(loaded.rmodFunctions.size() == 1);
  REQUIRE(loaded.rmodFunctions[0].frame.registers.size() == 2);
  CHECK(loaded.rmodFunctions[0].frame.registers[1].role ==
        RmodValueSlotRole::Transport);
  REQUIRE(loaded.functions.size() == 1);
  REQUIRE(loaded.functions[0].regRoles.size() == 2);
  CHECK(loaded.functions[0].regRoles[1] == RmodValueSlotRole::Transport);
}

TEST_CASE("Module format - closure sections retain records until loading") {
  const auto buffer = makeRmodClosureExecutionFile();

  ModuleImage loaded;
  std::string error;
  REQUIRE_MESSAGE(readModuleFile(buffer, loaded, &error), error);
  REQUIRE(loaded.rmodClosures.size() == 1);
  CHECK(loaded.rmodClosures[0].environmentTypeIndex == 2);
  CHECK(loaded.rmodClosures[0].functionIndex == 1);
  REQUIRE(loaded.rmodTypeLayouts.size() == 1);
  CHECK(loaded.rmodTypeLayouts[0].typeIndex == 2);
  CHECK(loaded.closures.empty());
  CHECK(loaded.classLayouts.empty());

  ModuleLoadResult loadResult;
  REQUIRE_MESSAGE(loadSingleModule(buffer, loadResult), loadResult.error);
  const auto execution = exec(loadResult.program, FuncRef{0, 0});
  INFO(execution.trapMsg);
  CHECK_FALSE(execution.trapped);
  CHECK(execution.value == 42);

  auto enumTagged = buffer;
  const auto classes = findPayloadOffset(enumTagged, SectionKind::CLASSES);
  REQUIRE(classes != std::numeric_limits<size_t>::max());
  const auto layoutKind = classes + 4u + 1u + sizeof(uint32_t);
  REQUIRE(layoutKind < enumTagged.size());
  enumTagged[layoutKind] = 2;
  ModuleImage decodedEnum;
  error.clear();
  INFO(error);
  REQUIRE(readModuleFile(enumTagged, decodedEnum, &error));
  REQUIRE(decodedEnum.rmodTypeLayouts.size() == 1);
  CHECK(decodedEnum.rmodTypeLayouts[0].kind ==
        RmodModuleLayoutKind::Enum);

  // spec: VM-RELOC-008(2)
  auto cellTagged = buffer;
  cellTagged[layoutKind] = 4;
  ModuleImage decodedCell;
  error.clear();
  REQUIRE(readModuleFile(cellTagged, decodedCell, &error));
  REQUIRE(decodedCell.rmodTypeLayouts.size() == 1);
  CHECK(decodedCell.rmodTypeLayouts[0].kind == RmodModuleLayoutKind::HeapObject);
  CHECK(decodedCell.rmodTypeLayouts[0].isCell);

  auto unknownTagged = buffer;
  unknownTagged[layoutKind] = 5;
  ModuleImage rejected;
  error.clear();
  CHECK_FALSE(readModuleFile(unknownTagged, rejected, &error));
  CHECK(error == "CLASSES layout kind is invalid");
}

TEST_CASE("Module format - receiver-bearing functions and templates use physical arity") {
  for (const bool callableTemplate : {false, true}) {
    for (const bool constructor : {false, true}) {
      const auto buffer = makeRmodReceiverArityFile(
          callableTemplate, constructor, 1);
      ModuleImage loaded;
      std::string error;
      REQUIRE_MESSAGE(readModuleFile(buffer, loaded, &error), error);

      if (callableTemplate) {
        REQUIRE(loaded.rmodTemplates.size() == 1);
        const auto& value = loaded.rmodTemplates[0];
        CHECK(value.identity.declarationKind ==
            (constructor
                ? RmodSymbolDeclarationKind::Constructor
                : RmodSymbolDeclarationKind::InstanceMethod));
        CHECK(value.signature.parameters.empty());
        CHECK(value.body.frame.argumentCount == 1);
      } else {
        REQUIRE(loaded.rmodFunctions.size() == 1);
        const auto& value = loaded.rmodFunctions[0];
        CHECK(value.identity.declarationKind ==
            (constructor
                ? RmodSymbolDeclarationKind::Constructor
                : RmodSymbolDeclarationKind::InstanceMethod));
        CHECK(value.signature.parameters.empty());
        CHECK(value.frame.argumentCount == 1);
      }
    }
  }
}

// spec: VM-LOAD-019(5)
TEST_CASE("Module format - function and callable template frame slot sums are bounded") {
  for (const bool callableTemplate : {false, true}) {
    const auto buffer = makeRmodReceiverArityFile(callableTemplate, false, 1, 2048);
    ModuleImage loaded;
    std::string error;
    CHECK_FALSE(readModuleFile(buffer, loaded, &error));
    CHECK(error == "function 'run' frame registerCount + localCount is 2049; maximum is 2048");
  }
}

TEST_CASE("Module format - receiver-bearing bodies cannot omit their receiver") {
  {
    const auto buffer = makeRmodReceiverArityFile(false, true, 0);
    ModuleImage loaded;
    std::string error;
    CHECK_FALSE(readModuleFile(buffer, loaded, &error));
    CHECK(error.find("argument count does not match its signature") != std::string::npos);
  }
  {
    const auto buffer = makeRmodReceiverArityFile(true, false, 0);
    ModuleImage loaded;
    std::string error;
    CHECK_FALSE(readModuleFile(buffer, loaded, &error));
    CHECK(error.find("template function frame is invalid") != std::string::npos);
  }
}

// spec: RMOD-SECTIONS-010(1)
TEST_CASE("Module format - only explicit declaration kinds are accepted") {
  checkMalformedEnvelope(makeRmodContractFile(4, true), "TOKENS schema version");
  const auto buffer = makeRmodContractFile();
  const auto tokens = findPayloadOffset(buffer, SectionKind::TOKENS);
  const auto end = tokens + findPayloadSize(buffer, SectionKind::TOKENS);
  const auto refused = [&](size_t offset, uint8_t value, const std::string& message) {
    auto changed = buffer;
    changed[offset] = value;
    checkMalformedEnvelope(changed, message);
  };
  refused(tokens, 4, "TOKENS schema version is unsupported");
  refused(tokens, 3, "TOKENS schema version");
  refused(tokens, 1, "TOKENS requires explicit kinds");
  refused(end - 1, 0, "TOKENS token kind");
  refused(end - 1, 3, "TOKENS token kind");
  refused(end - 1, 0xFF, "TOKENS token kind");
}

TEST_CASE("Module format - contracts retain imports tokens and exports exactly") {
  const auto buffer = makeRmodContractFile();

  ModuleImage loaded;
  std::string error;
  REQUIRE_MESSAGE(readModuleFile(buffer, loaded, &error), error);
  REQUIRE(loaded.rmodImports.size() == 3);
  CHECK(loaded.rmodImports[0].kind == RmodImportKind::Callable);
  CHECK(loaded.rmodImports[0].target.nameSid == 8);
  REQUIRE(loaded.rmodImports[0].genericParameters.size() == 1);
  CHECK(loaded.rmodImports[0].genericParameters[0].ownerKind ==
      RmodGenericParameterOwnerKind::Function);
  REQUIRE(loaded.rmodImports[0].signature.parameters.size() == 1);
  CHECK(loaded.rmodImports[0].signature.parameters[0].type.kind ==
      RmodTypeReferenceKind::Array);
  CHECK(loaded.rmodImports[1].kind == RmodImportKind::Type);
  CHECK(loaded.rmodImports[1].expectedTypeIndex == 3);
  CHECK(loaded.rmodImports[1].expectedFingerprint.d == 4);
  CHECK(loaded.rmodImports[2].kind == RmodImportKind::Token);
  CHECK(loaded.rmodImports[2].expectedServiceType.typeIndex == 4);

  REQUIRE(loaded.rmodTokens.size() == 1);
  CHECK(loaded.rmodTokens[0].identity.nameSid == 6);
  CHECK(loaded.rmodTokens[0].serviceType.typeIndex == 4);
  REQUIRE(loaded.rmodExportedTypes.size() == 1);
  const auto& type = loaded.rmodExportedTypes[0];
  CHECK(type.nominalTypeIndex == 2);
  CHECK(type.bodyIndex == 2);
  CHECK(type.kind == RmodExportedTypeKind::Class);
  CHECK(type.intrinsicRole == RmodIntrinsicTypeRole::Task);
  REQUIRE(type.baseType.has_value());
  CHECK(type.baseType->closedType.typeIndex == 1);
  REQUIRE(type.fields.size() == 1);
  CHECK(type.fields[0].nameSid == 7);
  CHECK(type.fields[0].type.kind == RmodTypeReferenceKind::GenericParameter);
  CHECK(type.fields[0].isMutable);
  CHECK(type.fingerprint.a == 11);
  CHECK(type.fingerprint.d == 14);
  REQUIRE(loaded.rmodExportedCallables.size() == 1);
  CHECK(loaded.rmodExportedCallables[0].bodyIndex == 0);
  REQUIRE(loaded.rmodExportedTokens.size() == 1);
  CHECK(loaded.rmodExportedTokens[0].tokenIndex == 0);
  CHECK(loaded.rmodExportedTokens[0].serviceType.typeIndex == 4);
}

// spec: VM-LOAD-009(6)
TEST_CASE("Module format - a declaration without its role's shape is refused") {
  // The file's type is a class template with one field, the shape of no later role.
  for (uint8_t role = 7; role <= 25; ++role) {
    CAPTURE(static_cast<int>(role));
    ModuleImage loaded;
    std::string error;
    CHECK_FALSE(readModuleFile(makeRmodContractFile(role), loaded, &error));
    CHECK_MESSAGE(error.find(role == 25 ? "exported intrinsic type role is invalid"
                                        : "does not have the shape of its role") != std::string::npos, error);
  }
}

// spec: RMOD-TEMPLATE-001(1), RMOD-SECTIONS-001(1)
TEST_CASE("Module format - rmod rich sections retain templates and runtime metadata") {
  auto buffer = makeRmodRichFile();

  ModuleImage loaded;
  std::string error;
  REQUIRE_MESSAGE(readModuleFile(buffer, loaded, &error), error);
  REQUIRE(loaded.rmodFunctions.size() == 1);
  CHECK(loaded.rmodFunctions[0].body.patches.empty());
  CHECK(loaded.rmodFunctions[0].body.relocations.empty());
  REQUIRE(loaded.rmodFunctions[0].body.handlers[0].catchCode.has_value());
  CHECK(*loaded.rmodFunctions[0].body.handlers[0].catchCode == 15);
  CHECK(loaded.functions[0].handlers[0].catchCode == 15);
  REQUIRE(loaded.rmodInstantiations.size() == 1);
  CHECK(loaded.rmodInstantiations[0].targetKind ==
      RmodInstantiationTargetKind::Callable);
  CHECK(loaded.rmodInstantiations[0].callableTarget.nameSid == 6);
  REQUIRE(loaded.rmodInstantiations[0].typeArguments.size() == 1);
  CHECK(loaded.rmodInstantiationRoots == std::vector<uint32_t>{0});

  REQUIRE(loaded.rmodTemplates.size() == 1);
  const auto& callable = loaded.rmodTemplates[0];
  CHECK(callable.identity.nameSid == 6);
  CHECK(callable.body.code.size() == 10);
  REQUIRE(callable.body.handlers.size() == 1);
  REQUIRE(callable.body.handlers[0].catchCode.has_value());
  CHECK(*callable.body.handlers[0].catchCode == 15);
  REQUIRE(callable.body.patches.size() == 1);
  CHECK(callable.body.patches[0].kind == RmodBodyPatchKind::ConstTid);
  CHECK(callable.body.patches[0].type.kind ==
      RmodTypeReferenceKind::GenericParameter);
  CHECK(callable.body.patches[0].typeIdPurpose ==
      RmodRuntimeTypeIdPurpose::OuterWitness);

  REQUIRE(loaded.rmodTypeTemplates.size() == 2);
  CHECK(loaded.rmodTypeTemplates[0].kind == RmodTypeTemplateKind::Class);
  CHECK(loaded.rmodTypeTemplates[0].identityTypeIndex == 2);
  REQUIRE(loaded.rmodTypeTemplates[0].layout.fields.size() == 1);
  REQUIRE(loaded.rmodTypeTemplates[0].closureBody.has_value());
  CHECK(loaded.rmodTypeTemplates[0].closureBody->kind ==
      RmodCallableBindingKind::Template);
  CHECK(loaded.rmodTypeTemplates[1].kind ==
      RmodTypeTemplateKind::Interface);
  REQUIRE(loaded.rmodClosures.size() == 1);
  CHECK(loaded.rmodClosures[0].environmentTypeIndex == 2);
  CHECK(loaded.rmodClosures[0].functionIndex == 0);
  CHECK(loaded.closures.empty());
  REQUIRE(loaded.rmodTypeLayouts.size() == 1);
  CHECK(loaded.rmodTypeLayouts[0].kind == RmodModuleLayoutKind::HeapObject);
  CHECK(loaded.classLayouts.empty());
  REQUIRE(loaded.rmodDispatchTables.size() == 1);
  REQUIRE(loaded.rmodDispatchTables[0].vtableSignatures.size() == 1);
  CHECK(loaded.rmodDispatchTables[0]
            .vtableSignatures[0]
            .parameters.empty());
  CHECK(loaded.rmodDispatchTables[0]
            .vtableSignatures[0]
            .returnType.typeIndex == 0);
  REQUIRE(loaded.rmodDispatchTables[0].vtable.size() == 1);
  CHECK(loaded.rmodDispatchTables[0].vtable[0].kind ==
      RmodDispatchTargetKind::Local);
  CHECK(loaded.rmodDispatchTables[0].vtable[0].index == 0);
  REQUIRE(loaded.rmodDispatchTables[0].interfaces.size() == 1);
  CHECK(loaded.rmodDispatchTables[0].interfaces[0].interfaceTypeIndex == 3);
  REQUIRE(loaded.rmodDispatchTables[0].interfaces[0].signatures.size() == 1);
  CHECK(loaded.rmodDispatchTables[0]
            .interfaces[0]
            .signatures[0]
            .parameters.empty());
  CHECK(loaded.rmodDispatchTables[0]
            .interfaces[0]
            .signatures[0]
            .returnType.typeIndex == 0);
  CHECK(loaded.classVtables.empty());
  CHECK(loaded.classItables.empty());
  REQUIRE(loaded.rmodExportedTypes.size() == 1);
  CHECK(loaded.rmodExportedTypes[0].bodyIsTemplate);
  CHECK(loaded.rmodExportedTypes[0].bodyIndex == 0);
  REQUIRE(loaded.rmodExportedCallables.size() == 1);
  CHECK(loaded.rmodExportedCallables[0].bodyIsTemplate);
  CHECK(loaded.rmodExportedCallables[0].bodyIndex == 0);

  auto malformed = makeRmodRichFile();
  const auto templates = findPayloadOffset(malformed, SectionKind::TEMPLATES);
  writeU16At(malformed, templates, 1);
  checkMalformedEnvelope(malformed, "TEMPLATES schema version is unsupported");

  malformed = makeRmodRichFile();
  const auto currentTemplates = findPayloadOffset(malformed, SectionKind::TEMPLATES);
  writeU16At(malformed, currentTemplates, 3);
  checkMalformedEnvelope(malformed, "TEMPLATES schema version is unsupported");

  malformed = makeRmodRichFile();
  const auto instantiations = findPayloadOffset(malformed, SectionKind::INSTANTIATIONS);
  const auto instantiationSize = findPayloadSize(malformed, SectionKind::INSTANTIATIONS);
  writeU32At(malformed, instantiations + instantiationSize - 4, 1);
  checkMalformedEnvelope(malformed, "root index is out of range");
}

// spec: VM-GEN-006(3), RMOD-TEMPLATE-001(1)
// spec: VM-RELOC-008(2), CMP-SHARE-004(3)
TEST_CASE("Module format - a capture cell template carries its marker") {
  auto cellTemplate = makeRmodRichFile(2);
  std::string error;
  ModuleImage loaded;
  error.clear();
  REQUIRE_MESSAGE(readModuleFile(cellTemplate, loaded, &error), error);
  REQUIRE(loaded.rmodTypeTemplates.size() == 2);
  CHECK(loaded.rmodTypeTemplates[0].kind == RmodTypeTemplateKind::Class);
  CHECK(loaded.rmodTypeTemplates[0].isCell);
  CHECK_FALSE(loaded.rmodTypeTemplates[1].isCell);
}

// Recipe kind 2, Inherited, binds a class template's base slot: the reader admits it only in
// a vtable or interface-dispatch entry.
// spec: RMOD-TEMPLATE-004(1)
TEST_CASE("Module format - an Inherited recipe is refused outside a class template's dispatch") {
  auto file = makeRmodRichFile(0, 2);
  ModuleImage rejected;
  std::string error;
  CHECK_FALSE(readModuleFile(file, rejected, &error));
  CHECK(error == "class template closure body callable recipe kind Inherited is valid only in a "
                 "class template's dispatch");

  file = makeRmodRichFile(0, 3);
  error.clear();
  CHECK_FALSE(readModuleFile(file, rejected, &error));
  CHECK(error == "class template closure body callable recipe kind is invalid");
}

TEST_CASE("Module format - template call sentinels defer exact sites") {
  SUBCASE("matching CallTemplate patch is retained for the loader") {
    const auto buffer = makeRmodCallPatchFile(true);
    ModuleImage loaded;
    std::string error;
    INFO(error);
    REQUIRE(readModuleFile(buffer, loaded, &error));
    REQUIRE(loaded.rmodFunctions.size() == 1);
    REQUIRE(loaded.rmodFunctions[0].body.patches.size() == 1);
    CHECK(loaded.rmodFunctions[0].body.patches[0].kind ==
          RmodBodyPatchKind::CallTemplate);
    uint32_t pc = 0;
    DecodedInst instruction{};
    DecodeError decodeError{};
    REQUIRE(decodeInst(loaded.functions[0].code, pc, instruction, decodeError));
    CHECK(instruction.op == Op::CALL);
    CHECK(instruction.a == std::numeric_limits<uint16_t>::max());
  }

  SUBCASE("sentinel without a patch is rejected") {
    const auto buffer = makeRmodCallPatchFile(false);
    checkMalformedEnvelope(buffer, "unpatched CALL sentinel");
  }

  SUBCASE("patch must point at its sentinel") {
    const auto buffer = makeRmodCallPatchFile(true, 7);
    checkMalformedEnvelope(buffer, "does not target a CALL sentinel");
  }
}

// spec: RMOD-SECTIONS-001(1)
TEST_CASE("Module format - contract sections reject malformed closed schemas") {
  auto buffer = makeRmodContractFile();
  auto imports = findPayloadOffset(buffer, SectionKind::IMPORTS);
  writeU16At(buffer, imports, 3);
  checkMalformedEnvelope(buffer, "IMPORTS schema version is unsupported");

  buffer = makeRmodContractFile();
  auto exports = findPayloadOffset(buffer, SectionKind::EXPORTS);
  writeU16At(buffer, exports, 1);
  checkMalformedEnvelope(buffer, "EXPORTS schema version is unsupported");

  buffer = makeRmodContractFile();
  auto tokens = findPayloadOffset(buffer, SectionKind::TOKENS);
  writeU16At(buffer, tokens + 2, 1);
  checkMalformedEnvelope(buffer, "TOKENS section flags are unsupported");

  buffer = makeRmodContractFile();
  imports = findPayloadOffset(buffer, SectionKind::IMPORTS);
  buffer[imports + 5] = 0xFF;
  checkMalformedEnvelope(buffer, "IMPORTS import kind is invalid");

  buffer = makeRmodContractFile();
  exports = findPayloadOffset(buffer, SectionKind::EXPORTS);
  auto exportsSize = findPayloadSize(buffer, SectionKind::EXPORTS);
  writeU32At(buffer, exports + exportsSize - 9, 1);
  checkMalformedEnvelope(buffer, "exported token is invalid");

  buffer = makeRmodContractFile();
  exports = findPayloadOffset(buffer, SectionKind::EXPORTS);
  constexpr size_t kFirstExportedTypeRoleOffset = 34;
  buffer[exports + kFirstExportedTypeRoleOffset] = 0xFF;
  checkMalformedEnvelope(buffer, "intrinsic type role is invalid");
}

// spec: RMOD-SECTIONS-001(1), RMOD-SECTIONS-001(3), VM-LOAD-002(3)
TEST_CASE("Module format - rejects malformed function records") {
  constexpr size_t kRegisterCountOffset = 15;
  constexpr size_t kRegisterSemanticTypeOffset = 23;
  constexpr size_t kCodeSizeOffset = 34;

  SUBCASE("unsupported function schema version") {
    auto buffer = makeRmodFunctionFile();
    const auto offset = findPayloadOffset(buffer, SectionKind::FUNCTIONS);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    writeU16At(buffer, offset, 4);
    checkMalformedEnvelope(buffer, "FUNCTIONS schema version is unsupported");
  }

  SUBCASE("legacy function schema versions") {
    for (const auto version : {uint16_t{1}, uint16_t{2}}) {
      auto buffer = makeRmodFunctionFile();
      const auto offset = findPayloadOffset(buffer, SectionKind::FUNCTIONS);
      REQUIRE(offset != std::numeric_limits<size_t>::max());
      writeU16At(buffer, offset, version);
      checkMalformedEnvelope(buffer, "FUNCTIONS schema version is unsupported");
    }
  }

  SUBCASE("non-zero function section flags") {
    auto buffer = makeRmodFunctionFile();
    const auto offset = findPayloadOffset(buffer, SectionKind::FUNCTIONS);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    writeU16At(buffer, offset + 2, 1);
    checkMalformedEnvelope(buffer, "FUNCTIONS section flags are unsupported");
  }

  SUBCASE("frame exceeds the physical VM ABI") {
    auto buffer = makeRmodFunctionFile();
    const auto offset = findPayloadOffset(buffer, SectionKind::FUNCTIONS);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    buffer[offset + kRegisterCountOffset] = 0x80;
    buffer[offset + kRegisterCountOffset + 1] = 0x80;
    buffer[offset + kRegisterCountOffset + 2] = 4;
    buffer[offset + kRegisterCountOffset + 3] = 0;
    buffer[offset + kRegisterCountOffset + 4] = 0;
    checkMalformedEnvelope(buffer, "frame exceeds the VM u16 ABI");
  }

  SUBCASE("slot semantic type index is out of range") {
    auto buffer = makeRmodFunctionFile();
    const auto offset = findPayloadOffset(buffer, SectionKind::FUNCTIONS);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    buffer[offset + kRegisterSemanticTypeOffset] = 99;
    checkMalformedEnvelope(buffer, "type index is out of range");
  }

  SUBCASE("noncanonical register count") {
    auto buffer = makeRmodFunctionFile();
    const auto offset = findPayloadOffset(buffer, SectionKind::FUNCTIONS);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    buffer[offset + kRegisterCountOffset] = 0x81;
    buffer[offset + kRegisterCountOffset + 1] = 0;
    checkMalformedEnvelope(buffer, "failed to read function frame");
  }

  // RMOD-ENVELOPE-002(2), RMOD-SECTIONS-001. A definition may occur only once.
  SUBCASE("duplicate slot definition") {
    auto buffer = makeRmodFunctionFile(RmodValueSlotRole::Transport);
    const auto offset = findPayloadOffset(buffer, SectionKind::FUNCTIONS);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    const auto first = offset + kRegisterSemanticTypeOffset - 2;
    std::copy_n(buffer.begin() + first, 5, buffer.begin() + first + 5);
    checkMalformedEnvelope(buffer, "duplicate slot descriptor definition");
  }

  SUBCASE("overflowing descriptor index") {
    auto buffer = makeRmodFunctionFile();
    const auto offset = findPayloadOffset(buffer, SectionKind::FUNCTIONS);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    const auto first = offset + kRegisterSemanticTypeOffset - 2;
    std::fill_n(buffer.begin() + first, 4, 0x80);
    buffer[first + 4] = 16;
    checkMalformedEnvelope(buffer, "invalid slot descriptor index");
  }

  SUBCASE("declared function code size does not match CODE") {
    auto buffer = makeRmodFunctionFile();
    const auto offset = findPayloadOffset(buffer, SectionKind::FUNCTIONS);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    buffer[offset + kCodeSizeOffset] = 9;
    checkMalformedEnvelope(buffer, "CODE size does not match FUNCTIONS declarations");
  }
}

// spec: VM-VER-003(2)
TEST_CASE("Module format - a function's try region starts and ends on instruction boundaries") {
  // makeRmodFunctionFile's one region covers the 7-byte I32_CONST, [0, 7).
  constexpr size_t kTryStartOffset = 36;
  constexpr size_t kTryEndOffset = 37;
  for (const auto& [at, pc] : {std::pair{kTryStartOffset, 1u}, std::pair{kTryEndOffset, 3u}}) {
    INFO(at, " ", pc);
    auto buffer = makeRmodFunctionFile();
    const auto offset = findPayloadOffset(buffer, SectionKind::FUNCTIONS);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    REQUIRE(buffer[offset + at] == (at == kTryStartOffset ? 0u : 7u));
    buffer[offset + at] = static_cast<uint8_t>(pc);
    checkMalformedEnvelope(buffer, "try region is invalid");
  }
}

// spec: RMOD-IDENTITY-002(1), RMOD-IDENTITY-002(2), RMOD-ENVELOPE-002(2), RMOD-ENVELOPE-002(3)
TEST_CASE("Module format - rejects malformed identity payloads") {
  SUBCASE("unsupported section schema version") {
    auto buffer = makeRmodIdentityFile();
    const auto offset = findPayloadOffset(buffer, SectionKind::MODULE_REFERENCES);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    writeU16At(buffer, offset, 2);
    checkMalformedEnvelope(buffer, "schema version is unsupported");
  }

  SUBCASE("non-contiguous reference ordinal") {
    auto buffer = makeRmodIdentityFile();
    const auto offset = findPayloadOffset(buffer, SectionKind::MODULE_REFERENCES);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    writeU32At(buffer, offset + 3, 7);
    checkMalformedEnvelope(buffer, "ordinals are not contiguous");
  }

  SUBCASE("non-minimal varu") {
    auto buffer = makeRmodIdentityFile();
    const auto offset = findPayloadOffset(buffer, SectionKind::MODULE_REFERENCES);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    // Encode reference count 2 as the overlong sequence 0x82 0x00 by using
    // the first ordinal byte as the redundant terminator.
    buffer[offset + 2] = 0x82;
    checkMalformedEnvelope(buffer, "failed to read module reference count");
  }

  SUBCASE("duplicate structural type identities") {
    std::vector<uint8_t> strings;
    appendVarU(strings, 1);
    appendString(strings, "duplicate.main");
    std::vector<uint8_t> references;
    appendU16(references, 1);
    appendVarU(references, 0);
    std::vector<uint8_t> types;
    appendU16(types, 1);
    appendVarU(types, 2);
    appendU8(types, 0);
    appendU8(types, 2);
    appendU8(types, 0);
    appendU8(types, 2);
    std::vector<uint8_t> runtime;
    appendU16(runtime, 1);
    appendU32(runtime, 0);
    appendU8(runtime, 1);
    appendU32(runtime, 0);
    const auto buffer = buildRmodFile({
        {SectionKind::STRINGS, std::move(strings)},
        {SectionKind::MODULE_REFERENCES, std::move(references)},
        {SectionKind::TYPES, std::move(types)},
        {SectionKind::RUNTIME, std::move(runtime)},
        {SectionKind::FUNCTIONS, {3, 0, 0, 0, 0}},
    });
    checkMalformedEnvelope(buffer, "duplicate structural identities");
  }

  SUBCASE("out-of-range forward type component") {
    auto buffer = makeRmodIdentityFile();
    const auto offset = findPayloadOffset(buffer, SectionKind::TYPES);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    // The constructed record begins after version/count, built-in, and nominal.
    writeU32At(buffer, offset + 24, 99);
    checkMalformedEnvelope(buffer, "component index is out of range");
  }

  SUBCASE("cyclic type identity") {
    auto buffer = makeRmodIdentityFile();
    const auto offset = findPayloadOffset(buffer, SectionKind::TYPES);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    // Make the array's element point to itself (type index 3).
    writeU32At(buffer, offset + 35, 3);
    checkMalformedEnvelope(buffer, "cyclic identity graph");
  }

  SUBCASE("runtime Int32 index names a non-Int32 type") {
    auto buffer = makeRmodIdentityFile();
    const auto offset = findPayloadOffset(buffer, SectionKind::RUNTIME);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    writeU32At(buffer, offset + 7, 1);
    checkMalformedEnvelope(buffer, "not structural built-in Int32");
  }

  SUBCASE("runtime presence leaves trailing bytes") {
    auto buffer = makeRmodIdentityFile();
    const auto offset = findPayloadOffset(buffer, SectionKind::RUNTIME);
    REQUIRE(offset != std::numeric_limits<size_t>::max());
    buffer[offset + 6] = 0;
    checkMalformedEnvelope(buffer, "trailing payload bytes");
  }
}

// spec: VM-LOAD-002(1), VM-CONF-002
TEST_CASE("Module format - rejects every non-v10 envelope") {
  auto oldVersion = makeMinimalModuleFile();
  REQUIRE_FALSE(oldVersion.empty());
  writeU16At(oldVersion, kVersionOffset, kModuleFormatVersion - 1);
  checkMalformedEnvelope(oldVersion, "unsupported module version");

  auto futureVersion = makeMinimalModuleFile();
  REQUIRE_FALSE(futureVersion.empty());
  writeU16At(futureVersion, kVersionOffset, kModuleFormatVersion + 1);
  checkMalformedEnvelope(futureVersion, "unsupported module version");
}

// spec: RMOD-ENVELOPE-001(2), VM-LOAD-002(1), VM-CONF-002
TEST_CASE("Module format - rejects unsupported flags") {
  auto unknownFlag = makeMinimalModuleFile();
  REQUIRE_FALSE(unknownFlag.empty());
  writeU16At(unknownFlag, kFlagsOffset, kFlagLittleEndian | 0x0004);
  checkMalformedEnvelope(unknownFlag, "unsupported module flags");

  auto missingEndian = makeMinimalModuleFile();
  REQUIRE_FALSE(missingEndian.empty());
  writeU16At(missingEndian, kFlagsOffset, kFlagStructuredFormat);
  checkMalformedEnvelope(missingEndian, "unsupported module flags");
}

// spec: VM-RELOC-001(1), VM-RELOC-001(2), RMOD-ENVELOPE-001(2)
TEST_CASE("Module format - the old store flag is refused") {
  auto plain = makeMinimalModuleFile();
  REQUIRE_FALSE(plain.empty());
  ModuleImage plainImage;
  std::string error;
  REQUIRE(readModuleFile(plain, plainImage, &error));

  auto relocating = makeMinimalModuleFile();
  writeU16At(relocating, kFlagsOffset, kModuleFlags | 0x0004);
  checkMalformedEnvelope(relocating, "unsupported module flags");

  auto unknown = makeMinimalModuleFile();
  writeU16At(unknown, kFlagsOffset, kModuleFlags | 0x0004 | 0x0008);
  checkMalformedEnvelope(unknown, "unsupported module flags");
}

// spec: VM-LOAD-002(1), VM-CONF-002
TEST_CASE("Module format - rejects unknown section kind") {
  auto buffer = makeMinimalModuleFile();
  REQUIRE_FALSE(buffer.empty());
  writeU32At(buffer, kDirectoryOffset, 0xFFFF'FFFF);

  checkMalformedEnvelope(buffer, "unknown RMOD v10 section kind");
}

// spec: VM-LOAD-002(1)
TEST_CASE("Module format - rejects every reserved section kind") {
  const SectionKind reserved[] = {
      SectionKind::CONSTS,
      SectionKind::DEBUG,
      SectionKind::INTERFACES,
      SectionKind::GLOBALS,
      SectionKind::SIGNATURES,
      SectionKind::MODULE_INTERFACE,
  };
  for (const auto kind : reserved) {
    auto buffer = makeMinimalModuleFile();
    REQUIRE_FALSE(buffer.empty());
    writeU32At(buffer, kDirectoryOffset, static_cast<uint32_t>(kind));
    checkMalformedEnvelope(buffer, "reserved RMOD v10 section kind");
  }
}

// spec: RMOD-ENVELOPE-001(1), VM-LOAD-002(1)
TEST_CASE("Module format - v10 directory is canonical") {
  auto bytes = makeMinimalModuleFile();
  REQUIRE(bytes[kVersionOffset] == 10);
  bytes.push_back(0);
  checkMalformedEnvelope(bytes, "trailing bytes after section payloads");
  bytes.pop_back();
  writeU32At(bytes, kDirectoryOffset, static_cast<uint32_t>(SectionKind::TYPES));
  writeU32At(bytes, kDirectoryOffset + kDirectoryEntrySize, static_cast<uint32_t>(SectionKind::STRINGS));
  checkMalformedEnvelope(bytes, "section directory must have increasing kinds and contiguous payloads");
}

// spec: VM-LOAD-002(1)
TEST_CASE("Module format - rejects duplicate section kind") {
  auto buffer = makeMinimalModuleFile();
  REQUIRE_FALSE(buffer.empty());
  writeU32At(buffer, kDirectoryOffset + kDirectoryEntrySize,
             static_cast<uint32_t>(SectionKind::STRINGS));

  checkMalformedEnvelope(buffer, "duplicate RMOD v10 section kind");
}

// spec: VM-LOAD-002(1)
TEST_CASE("Module format - rejects overlapping section payloads") {
  auto buffer = makeMinimalModuleFile();
  REQUIRE_FALSE(buffer.empty());
  const uint32_t stringsOffset = readU32At(buffer, kDirectoryOffset + 4);
  writeU32At(buffer, kDirectoryOffset + kDirectoryEntrySize + 4, stringsOffset);

  checkMalformedEnvelope(buffer, "section payloads overlap");
}

// spec: VM-LOAD-002(1)
TEST_CASE("Module format - rejects payload overlapping its envelope") {
  auto headerOverlap = makeMinimalModuleFile();
  REQUIRE_FALSE(headerOverlap.empty());
  writeU32At(headerOverlap, kDirectoryOffset + 4, 0);
  checkMalformedEnvelope(headerOverlap, "section payload overlaps file header");

  auto directoryOverlap = makeMinimalModuleFile();
  REQUIRE_FALSE(directoryOverlap.empty());
  writeU32At(directoryOverlap, kDirectoryOffset + 4,
             static_cast<uint32_t>(kDirectoryOffset));
  checkMalformedEnvelope(directoryOverlap, "section payload overlaps section directory");
}

// spec: VM-LOAD-002(1)
TEST_CASE("Module format - rejects out-of-range and overflowing payloads") {
  auto outOfRange = makeMinimalModuleFile();
  REQUIRE_FALSE(outOfRange.empty());
  writeU32At(outOfRange, kDirectoryOffset + 4,
             static_cast<uint32_t>(outOfRange.size()));
  writeU32At(outOfRange, kDirectoryOffset + 8, 1);
  checkMalformedEnvelope(outOfRange, "section payload exceeds file bounds");

  auto overflowing = makeMinimalModuleFile();
  REQUIRE_FALSE(overflowing.empty());
  writeU32At(overflowing, kDirectoryOffset + 4, 0xFFFF'FFF0);
  writeU32At(overflowing, kDirectoryOffset + 8, 0x20);
  checkMalformedEnvelope(overflowing, "section payload offset and size overflow");
}

// spec: VM-LOAD-002(1), VM-CONF-002, RMOD-GENERATOR-001(4)
TEST_CASE("Module format - rejects invalid directory bounds and section count") {
  auto outOfRange = makeMinimalModuleFile();
  REQUIRE_FALSE(outOfRange.empty());
  writeU32At(outOfRange, kDirectoryOffsetField,
             static_cast<uint32_t>(outOfRange.size() - 1));
  checkMalformedEnvelope(outOfRange, "section directory exceeds file bounds");

  auto excessiveCount = makeMinimalModuleFile();
  REQUIRE_FALSE(excessiveCount.empty());
  writeU32At(excessiveCount, kSectionCountOffset, kMaxModuleSectionCount + 1);
  checkMalformedEnvelope(excessiveCount, "section count exceeds RMOD v10 limit");
}

// spec: VM-LOAD-002(2), VM-CONF-002
TEST_CASE("Module format - requires the core sections") {
  struct MissingSectionCase {
    size_t directoryEntry;
    const char* error;
  };

  const MissingSectionCase cases[] = {
      {0, "required STRINGS section is missing"},
      {4, "required MODULE_REFERENCES section is missing"},
      {1, "required TYPES section is missing"},
      {3, "required RUNTIME section is missing"},
      {2, "required FUNCTIONS section is missing"},
  };

  for (const auto& testCase : cases) {
    auto buffer = makeMinimalModuleFile();
    REQUIRE_FALSE(buffer.empty());
    writeU32At(buffer, kDirectoryOffset + testCase.directoryEntry * kDirectoryEntrySize,
               static_cast<uint32_t>(SectionKind::CODE));

    checkMalformedEnvelope(buffer, testCase.error);
  }
}

namespace {
std::vector<uint8_t> pinFile(std::string_view name, std::string_view dependency = {},
                             const std::array<uint8_t, 32>* digest = nullptr,
                             std::string_view extraString = {}) {
  std::vector<uint8_t> strings;
  appendVarU(strings, 1 + !dependency.empty() + !extraString.empty());
  appendString(strings, name);
  if (!dependency.empty()) appendString(strings, dependency);
  if (!extraString.empty()) appendString(strings, extraString);
  std::vector<uint8_t> refs;
  appendU16(refs, 1);
  appendVarU(refs, dependency.empty() ? 0 : 1);
  if (!dependency.empty()) { appendU32(refs, 0); appendU32(refs, 1); }
  std::vector<TestSection> sections{
      {SectionKind::STRINGS, strings}, {SectionKind::MODULE_REFERENCES, refs},
      {SectionKind::TYPES, {1, 0, 1, 0, 2}},
      {SectionKind::RUNTIME, {1, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0}},
      {SectionKind::FUNCTIONS, {3, 0, 0, 0, 0}}};
  if (digest) {
    std::vector<uint8_t> pins;
    appendU16(pins, 1); appendU32(pins, 1); appendU32(pins, 0);
    pins.insert(pins.end(), digest->begin(), digest->end());
    sections.push_back({SectionKind::DEPENDENCY_DIGESTS, pins});
  }
  return buildRmodFile(sections);
}
std::array<uint8_t, 32> fileDigest(const std::vector<uint8_t>& bytes) {
  ModuleImage image;
  std::string error;
  REQUIRE_MESSAGE(readModuleFile(bytes, image, &error), error);
  return image.contentDigest;
}
}

// spec: VM-LOAD-012(1), VM-LOAD-012(2), VM-LOAD-012(3), RMOD-DEPENDENCY-001(3), RMOD-DEPENDENCY-001(5)
TEST_CASE("Module loader - import content pins cover chains and cycles") {
  const auto leaf = pinFile("Leaf");
  const auto leafHash = fileDigest(leaf);
  const auto middle = pinFile("Middle", "Leaf", &leafHash);
  const auto middleHash = fileDigest(middle);
  const auto app = pinFile("App", "Middle", &middleHash);
  ModuleLoadResult result;
  REQUIRE_MESSAGE(loadModules({app, middle, leaf}, result), result.error);
  REQUIRE_MESSAGE(loadModules({leaf, middle, app}, result), result.error);
  SUBCASE("changed transitive body content") {
    const auto changed = pinFile("Leaf", {}, nullptr, "changed content");
    REQUIRE(fileDigest(changed) != leafHash);
    CHECK_FALSE(loadModules({app, middle, changed}, result));
    CHECK(result.error.find("ImportDigestMismatch: importing module Middle imported module Leaf") != std::string::npos);
    CHECK(result.error.find("expected ") != std::string::npos);
    CHECK(result.error.find(" actual ") != std::string::npos);
  }
  SUBCASE("missing digest") {
    CHECK_FALSE(loadModules({pinFile("Middle", "Leaf"), leaf}, result));
    CHECK(result.error.find("ImportDigestMissing: importing module Middle imported module Leaf") != std::string::npos);
  }
  SUBCASE("a module named Prelude at ordinal zero is pinned like any other") {
    CHECK_FALSE(loadModules({pinFile("App", "Prelude")}, result));
    CHECK(result.error.find("ImportDigestMissing: importing module App imported module Prelude") != std::string::npos);
  }
  SUBCASE("cycle settles without a fixed point") {
    const std::array<uint8_t, 32> zero{};
    const auto aHash = fileDigest(pinFile("A", "B", &zero));
    const auto bHash = fileDigest(pinFile("B", "A", &zero));
    const auto a = pinFile("A", "B", &bHash);
    const auto b = pinFile("B", "A", &aHash);
    CHECK(fileDigest(a) == aHash);
    CHECK(fileDigest(b) == bHash);
    REQUIRE_MESSAGE(loadModules({a, b}, result), result.error);
    REQUIRE_MESSAGE(loadModules({b, a}, result), result.error);
  }
}

// spec: RMOD-DEPENDENCY-001(1), RMOD-DEPENDENCY-001(3)
TEST_CASE("Module format - dependency digest schema and bounds are exact") {
  const std::array<uint8_t, 32> zero{};
  auto bytes = pinFile("App", "Lib", &zero);
  ModuleImage image;
  std::string error;
  REQUIRE(readModuleFile(bytes, image, &error));
  CHECK(image.dependencyDigests.at(0) == zero);
  const auto offset = findPayloadOffset(bytes, SectionKind::DEPENDENCY_DIGESTS);
  SUBCASE("unknown schema") { writeU16At(bytes, offset, 2); }
  SUBCASE("zero count") { writeU32At(bytes, offset + 2, 0); }
  SUBCASE("invalid ordinal") { writeU32At(bytes, offset + 6, 1); }
  SUBCASE("wrong count") { writeU32At(bytes, offset + 2, 2); }
  CHECK_FALSE(readModuleFile(bytes, image, &error));
  CHECK(error.find("DEPENDENCY_DIGESTS") != std::string::npos);
}

// spec: RMOD-CONFORMANCE-001(3), VM-LOAD-014(1)
TEST_CASE("Module format - generic conformance rejects retired schemas and truncation") {
  auto minimal = makeMinimalModuleFile();
  for (const uint16_t schema : {uint16_t(1), uint16_t(2), uint16_t(3)}) {
    std::vector<TestSection> sections;
    const auto count = readU32At(minimal, kSectionCountOffset);
    for (uint32_t i = 0; i < count; ++i) {
      const auto entry = kDirectoryOffset + i * kDirectoryEntrySize;
      const auto begin = readU32At(minimal, entry + 4);
      const auto size = readU32At(minimal, entry + 8);
      sections.push_back({static_cast<SectionKind>(readU32At(minimal, entry)),
          std::vector<uint8_t>(minimal.begin() + begin, minimal.begin() + begin + size)});
    }
    std::vector<uint8_t> witness;
    appendU16(witness, schema); appendU32(witness, 1);
    sections.push_back({SectionKind::EXPORT_CONFORMANCE, witness});
    auto bytes = buildRmodFile(sections);
    ModuleImage image;
    std::string error;
    REQUIRE_FALSE(readModuleFile(bytes, image, &error));
    REQUIRE(error.find("interface-conformance-invalid") != std::string::npos);
  }
}

// spec: RMOD-SECTIONS-001(1), VM-LOAD-015(1)
TEST_CASE("Module format - seventeen section source profile verifies natively") {
  std::ifstream file(RILL_SEVENTEEN_SECTION_FIXTURE, std::ios::binary);
  REQUIRE(file.good());
  const std::vector<uint8_t> bytes{std::istreambuf_iterator<char>(file), {}};
  REQUIRE(readU32At(bytes, kSectionCountOffset) == 17);
  CHECK(kMaxModuleSectionCount == 37);
  ModuleImage image;
  std::string error;
  REQUIRE_MESSAGE(readModuleFile(bytes, image, &error), error);
  REQUIRE_FALSE(image.interfaceConformances.empty());
  CHECK_FALSE(image.rmodTemplates.empty());
  // Every closure call names its site signature (VM-LOAD-015(1)).
  CHECK_MESSAGE(validateModuleIndirectCallEvidence(image, &error), error);
  auto overflow = bytes;
  writeU32At(overflow, kSectionCountOffset, 38);
  CHECK_FALSE(readModuleFile(overflow, image, &error));
  CHECK(error == "section count exceeds RMOD v10 limit");
}

namespace {
std::vector<uint8_t> withSection(SectionKind kind) {
  const auto base = makeRmodFunctionFile();
  std::vector<TestSection> sections;
  for (uint32_t i = 0; i < readU32At(base, kSectionCountOffset); ++i) {
    const auto entry = kDirectoryOffset + i * kDirectoryEntrySize;
    const auto offset = readU32At(base, entry + 4), size = readU32At(base, entry + 8);
    sections.push_back({static_cast<SectionKind>(readU32At(base, entry)),
                       {base.begin() + offset, base.begin() + offset + size}});
  }
  sections.push_back({kind, {0}});
  return buildRmodFile(sections);
}
}

// A retired section kind is refused by name, whatever it holds.
// spec: RMOD-CUSTOM-001(1)
TEST_CASE("Module format - refuses the retired sections 25, 26 and 27 by name") {
  for (const auto& [kind, name] : {std::pair{SectionKind::CUSTOM_SECTIONS, "CUSTOM_SECTIONS (25)"},
                                   std::pair{SectionKind::EXTENSIONS, "EXTENSIONS (26)"},
                                   std::pair{SectionKind::SOURCE_ENTRIES, "SOURCE_ENTRIES (27)"}}) {
    CAPTURE(name);
    const auto bytes = withSection(kind);
    ModuleImage image; std::string error;
    CHECK_FALSE(readModuleFile(bytes, image, &error));
    CHECK_MESSAGE(error.find(std::string("section ") + name + " is retired") != std::string::npos, error);
  }
}

namespace {

// A module whose TYPES hold i32, void, object, the shape {a: i32; b(): void}
// (kind 8) and the shape {a: i32}; `editShape` rewrites the first shape's
// record, `names` lists the strings after the module identity, and
// `exports`, when given, is the EXPORTS payload after its header.
std::vector<uint8_t> makeShapeFile(
    uint16_t typesSchema,
    const std::function<void(std::vector<uint8_t>& shapeRecord)>& editShape = {},
    std::vector<std::string> names = {"a", "b", ""},
    bool withVoid = true,
    const std::vector<uint8_t>* exports = nullptr,
    uint16_t exportsSchema = 4) {
  std::vector<uint8_t> strings;
  appendVarU(strings, names.size() + 1);
  appendString(strings, "shape.main");
  for (const auto& name : names)
    appendString(strings, name);
  std::vector<uint8_t> references;
  appendU16(references, 1);
  appendVarU(references, 0);

  std::vector<uint8_t> shapeRecord;
  appendU8(shapeRecord, 8);
  appendVarU(shapeRecord, 2);
  appendU32(shapeRecord, 1);  // a: property, i32
  appendU8(shapeRecord, 0);
  appendU8(shapeRecord, 0);
  appendU32(shapeRecord, 0);
  appendU8(shapeRecord, 1);
  appendU32(shapeRecord, 2);  // b(): method returning void
  appendU8(shapeRecord, 1);
  appendU8(shapeRecord, 0);
  appendVarU(shapeRecord, 0);
  appendU32(shapeRecord, 1);
  appendU8(shapeRecord, 1);
  if (editShape)
    editShape(shapeRecord);

  std::vector<uint8_t> types;
  appendU16(types, typesSchema);
  appendVarU(types, 5);
  appendU8(types, 0);
  appendU8(types, 2);  // 0: i32
  appendU8(types, 0);
  appendU8(types, withVoid ? 0 : 1);  // 1: void (or bool)
  appendU8(types, 0);
  appendU8(types, 4);  // 2: object
  types.insert(types.end(), shapeRecord.begin(), shapeRecord.end());  // 3
  appendU8(types, 8);  // 4: {a: i32}
  appendVarU(types, 1);
  appendU32(types, 1);
  appendU8(types, 0);
  appendU8(types, 0);
  appendU32(types, 0);
  appendU8(types, 1);

  std::vector<uint8_t> runtime;
  appendU16(runtime, 1);
  appendU32(runtime, 0);
  appendU8(runtime, 0);
  std::vector<TestSection> sections = {
      {SectionKind::STRINGS, std::move(strings)},
      {SectionKind::MODULE_REFERENCES, std::move(references)},
      {SectionKind::TYPES, std::move(types)},
      {SectionKind::RUNTIME, std::move(runtime)},
      {SectionKind::FUNCTIONS, {3, 0, 0, 0, 0}},
  };
  if (exports) {
    std::vector<uint8_t> payload;
    appendU16(payload, exportsSchema);
    appendU16(payload, 0);
    payload.insert(payload.end(), exports->begin(), exports->end());
    sections.push_back({SectionKind::EXPORTS, std::move(payload)});
  }
  return buildRmodFile(sections);
}

std::vector<uint8_t> obligations(const std::vector<std::pair<uint32_t, uint32_t>>& rows) {
  std::vector<uint8_t> payload;
  appendVarU(payload, 0);  // types
  appendVarU(payload, 0);  // callables
  appendVarU(payload, 0);  // tokens
  appendVarU(payload, 0);  // field defaults
  appendVarU(payload, rows.size());
  for (const auto& [source, target] : rows) {
    appendU32(payload, source);
    appendU32(payload, target);
  }
  return payload;
}

} // namespace

// spec: RMOD-IDENTITY-005(1), RMOD-IDENTITY-005(2), RMOD-IDENTITY-001(2), RMOD-IDENTITY-003(4)
TEST_CASE("Module format - a shape is a TYPES schema 2 identity of kind 8") {
  SUBCASE("schema 2 reads it and erases it to object") {
    ModuleImage loaded;
    std::string error;
    REQUIRE(readModuleFile(makeShapeFile(2), loaded, &error));
    INFO(error);
    REQUIRE(loaded.rmodTypes.size() == 5);
    CHECK(loaded.rmodTypes[3].kind == RmodTypeKind::Shape);
    REQUIRE(loaded.rmodTypes[3].shapeMembers.size() == 2);
    CHECK(loaded.rmodTypes[3].shapeMembers[1].kind == RmodShapeMemberKind::Method);
    CHECK(loaded.rmodErasedTypeClasses[3] == loaded.rmodErasedTypeClasses[2]);
    CHECK(loaded.rmodErasedTypeClasses[4] == loaded.rmodErasedTypeClasses[2]);
  }

  // RMOD-IDENTITY-005(1). The payload is the symbol id, independent of the pool.
  for (const uint8_t id : std::initializer_list<uint8_t>{3, 4}) {
    ModuleImage loaded;
    std::string error;
    REQUIRE(readModuleFile(makeShapeFile(2, [id](auto& r) {
      r[13] = id;
      r[16] = 0x80;
    }), loaded, &error));
    const auto& hook = loaded.rmodTypes[3].shapeMembers[1];
    CHECK(hook.keyKind == MemberKeyKind::WellKnownSymbol);
    CHECK(hook.nameSid == id);
  }

  SUBCASE("schema 1 has no shape kind") {
    checkMalformedEnvelope(makeShapeFile(1), "TYPES entry has invalid kind");
  }

  struct Case {
    const char* name;
    std::function<void(std::vector<uint8_t>&)> edit;
    const char* error;
  };
  const Case cases[] = {
      // RMOD-IDENTITY-005(1). The numeric id has no string-pool fallback.
      {"reserved well-known id", [](auto& r) { r[13] = 0; r[16] = 0x80; }, "shape member key kind is invalid"},
      {"unassigned well-known id", [](auto& r) { r[13] = 5; r[16] = 0x80; }, "shape member key kind is invalid"},
      {"duplicate dispose key", [](auto& r) { r[2] = r[13] = 3; r[5] = r[16] = 0x80; }, "shape members are not distinct and ordered"},
      {"unknown key tag", [](auto& r) { r[16] = 0xc0; }, "shape member key kind is invalid"},
      {"repeated iterator key", [](auto& r) { r[2] = r[13] = 1; r[5] = r[16] = 0x80; }, "shape members are not distinct and ordered"},
      {"unsorted names", [](auto& r) { r[2] = 2; r[13] = 1; }, "shape members are not distinct and ordered"},
      {"duplicate names", [](auto& r) { r[13] = 1; }, "shape members are not distinct and ordered"},
      {"an empty shape", [](auto& r) { r.resize(2); r[1] = 0; }, "shape has no members"},
      {"an empty name", [](auto& r) { r[2] = 3; r[13] = 1; r[2] = 3; }, "shape member name is invalid"},
      {"a void property", [](auto& r) { r[8] = 1; }, "shape member type holds no value"},
      {"a readonly method", [](auto& r) { r[18] = 2; }, "shape method cannot be readonly"},
      {"a reserved flag bit", [](auto& r) { r[7] = 4; }, "shape member flags are invalid"},
      {"a truncated record", [](auto& r) { r.resize(r.size() - 3); }, "TYPES"},
  };
  for (const auto& item : cases) {
    INFO(item.name);
    checkMalformedEnvelope(makeShapeFile(2, item.edit), item.error);
  }

  SUBCASE("a carrier the module does not list") {
    checkMalformedEnvelope(makeShapeFile(2, {}, {"a", "b", ""}, false),
                           "shape needs a carrier that TYPES does not list");
  }
}

namespace {

// A module whose TYPES hold void, string, the string choice "x" | "y" and the
// shape {a: <the choice>}, the member's use as `nullability`. It lists no
// `object`.
std::vector<uint8_t> makeChoiceShapeFile(RmodNullability nullability) {
  std::vector<uint8_t> strings;
  appendVarU(strings, 4);
  for (const char* text : {"shape.main", "a", "x", "y"})
    appendString(strings, text);
  std::vector<uint8_t> references;
  appendU16(references, 1);
  appendVarU(references, 0);

  std::vector<uint8_t> types;
  appendU16(types, 2);
  appendVarU(types, 4);
  appendU8(types, 0);
  appendU8(types, 0);  // 0: void
  appendU8(types, 0);
  appendU8(types, 3);  // 1: string
  appendU8(types, 6);  // 2: "x" | "y"
  appendVarU(types, 2);
  appendU32(types, 2);
  appendU32(types, 3);
  appendU8(types, 8);  // 3: {a: <2>}
  appendVarU(types, 1);
  appendU32(types, 1);
  appendU8(types, 0);
  appendU8(types, 0);
  appendU32(types, 2);
  appendU8(types, static_cast<uint8_t>(nullability));

  std::vector<uint8_t> runtime;
  appendU16(runtime, 1);
  appendU32(runtime, 0);
  appendU8(runtime, 0);
  return buildRmodFile({
      {SectionKind::STRINGS, std::move(strings)},
      {SectionKind::MODULE_REFERENCES, std::move(references)},
      {SectionKind::TYPES, std::move(types)},
      {SectionKind::RUNTIME, std::move(runtime)},
      {SectionKind::FUNCTIONS, {3, 0, 0, 0, 0}},
  });
}

} // namespace

// spec: RMOD-IDENTITY-005(1), RMOD-IDENTITY-005(2)
TEST_CASE("Module format - a non-nullable string choice is its own shape carrier") {
  ModuleImage loaded;
  std::string error;
  CHECK_MESSAGE(readModuleFile(makeChoiceShapeFile(RmodNullability::NonNullable), loaded, &error),
                error);
  checkMalformedEnvelope(makeChoiceShapeFile(RmodNullability::Nullable),
                         "shape needs a carrier that TYPES does not list");
}

// spec: RMOD-IDENTITY-005(1)
TEST_CASE("Module format - a shape holds at most 65535 derived slots") {
  for (const uint32_t properties : {32767u, 32768u}) {
    INFO(properties);
    std::vector<std::string> names;
    for (uint32_t index = 0; index < properties; ++index) {
      auto text = std::to_string(index);
      names.push_back(std::string(5 - text.size(), '0') + text);
    }
    names.push_back("a");  // the second shape's member
    names.push_back("b");
    const auto aSid = static_cast<uint32_t>(properties + 1);
    const auto edit = [&](std::vector<uint8_t>& record) {
      record.clear();
      appendU8(record, 8);
      appendVarU(record, properties);
      for (uint32_t index = 0; index < properties; ++index) {
        appendU32(record, index + 1);
        appendU8(record, 0);
        appendU8(record, 0);
        appendU32(record, 0);
        appendU8(record, 1);
      }
    };
    auto file = makeShapeFile(2, edit, names);
    // The second shape names "a" by its SID.
    ModuleImage loaded;
    std::string error;
    const bool ok = readModuleFile(file, loaded, &error);
    if (properties == 32767u) {
      // Its "a" member SID is 1 in the fixed record, which is "00000" here:
      // still a valid one-member shape.
      INFO(error);
      CHECK(ok);
    } else {
      CHECK_FALSE(ok);
      CHECK(error.find("shape has more slots than an interface table holds") != std::string::npos);
    }
    (void)aSid;
  }
}

// spec: RMOD-IDENTITY-005(4)
TEST_CASE("Module format - EXPORTS schema 4 holds a checked shape-obligation table") {
  const auto read = [](const std::vector<uint8_t>& payload, std::string& error, uint16_t schema = 4) {
    ModuleImage loaded;
    const auto ok = readModuleFile(makeShapeFile(2, {}, {"a", "b", ""}, true, &payload, schema), loaded, &error);
    return std::pair{ok, loaded.rmodShapeObligations.size()};
  };
  std::string error;
  // {1:a=i32;1:b()void} precedes {1:a=i32} (';' < '}').
  const auto accepted = read(obligations({{3, 4}, {4, 3}}), error);
  INFO(error);
  CHECK(accepted.first);
  CHECK(accepted.second == 2);

  const std::pair<std::vector<std::pair<uint32_t, uint32_t>>, const char*> refused[] = {
      {{{4, 3}, {3, 4}}, "EXPORTS shape obligations are not distinct and ordered"},
      {{{3, 4}, {3, 4}}, "EXPORTS shape obligations are not distinct and ordered"},
      {{{3, 3}}, "EXPORTS shape obligation joins one runtime form"},
      {{{3, 0}}, "EXPORTS shape obligation does not name two shapes"},
      {{{3, 9}}, "EXPORTS shape obligation does not name two shapes"},
      {{}, "EXPORTS schema 4 has no shape obligations"},
  };
  for (const auto& [rows, message] : refused) {
    INFO(message);
    std::string failure;
    CHECK_FALSE(read(obligations(rows), failure).first);
    CHECK(failure.find(message) != std::string::npos);
  }

  // Schema 3 carries no obligation table: the same bytes are trailing.
  std::string schemaThree;
  CHECK_FALSE(read(obligations({{3, 4}}), schemaThree, 3).first);
}

// ---- hostile input (engineering/vm-loader-hardening.html) ---------------------------------

namespace {

std::vector<uint8_t> readSeed(const char* name) {
  std::ifstream input(std::string(RILL_FUZZ_SEEDS_DIRECTORY) + "/" + name, std::ios::binary);
  return std::vector<uint8_t>((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
}

// Every fixture of this file, as modules worth breaking.
std::vector<std::pair<std::string, std::vector<uint8_t>>> hardeningFixtures() {
  const auto obligationRows = obligations({{3, 4}, {4, 3}});
  return {
      {"identity", makeRmodIdentityFile()},
      {"function", makeRmodFunctionFile()},
      {"closure", makeRmodClosureExecutionFile()},
      {"receiver", makeRmodReceiverArityFile(false, false, 1)},
      {"receiver template", makeRmodReceiverArityFile(true, true, 1)},
      {"rich", makeRmodRichFile()},
      {"call patch", makeRmodCallPatchFile(true)},
      {"contract", makeRmodContractFile()},
      {"contract identity", makeContractIdentityFile(2)},
      {"tuple", makeTupleFile("tuple.main")},
      {"pin", pinFile("pin.main", "pin.dependency")},
      {"shape", makeShapeFile(2, {}, {"a", "b", ""}, true, &obligationRows)},
  };
}

// A refusal that gives a reason: something after the prefixes its callers
// add. (The text may end with a name taken from the module, so its last
// character says nothing.)
bool refusalSaysWhy(std::string_view error) {
  for (const std::string_view prefix : {"Module linking failed: ", "vm.load: "}) {
    if (error.substr(0, prefix.size()) == prefix)
      error.remove_prefix(prefix.size());
  }
  for (const std::string_view prefix : {"Failed to deserialize module 0: ", "Verification failed for module 0, function "}) {
    if (error.substr(0, prefix.size()) == prefix) {
      const auto colon = error.find(": ", prefix.size() - 2);
      error = colon == std::string_view::npos ? std::string_view() : error.substr(colon + 2);
    }
  }
  return !error.empty();
}

// Reads `module`, and when it reads, links and verifies it alone. Returns the
// case's description when a refusal says nothing.
std::string silentRefusal(const std::vector<uint8_t>& module) {
  ModuleImage image;
  std::string error;
  if (!readModuleFile(module, image, &error))
    return refusalSaysWhy(error) ? std::string() : "readModuleFile";
  error.clear();
  ModuleImage standalone;
  if (!loadModuleFromBytes(module, standalone, &error) && !refusalSaysWhy(error))
    return "loadModuleFromBytes";
  ModuleLoadResult result;
  if (!loadSingleModule(module, result) && !refusalSaysWhy(result.error))
    return "loadSingleModule";
  return {};
}

// Calls `judge` with `module` changed one byte at a time, each byte set to
// each of a few values.
template <typename Judge>
std::size_t sweepBytes(const std::vector<uint8_t>& module, const Judge& judge) {
  std::size_t cases = 0;
  for (std::size_t offset = 0; offset < module.size(); ++offset) {
    const uint8_t original = module[offset];
    for (const uint8_t value : {uint8_t{0x00}, uint8_t{0xFF}, static_cast<uint8_t>(original ^ 0x01),
                                static_cast<uint8_t>(original ^ 0x80), static_cast<uint8_t>(original + 1)}) {
      if (value == original)
        continue;
      auto mutant = module;
      mutant[offset] = value;
      ++cases;
      judge(mutant, "byte " + std::to_string(offset) + " set to " + std::to_string(value));
    }
  }
  return cases;
}

// Calls `judge` with each section of `module` that `wanted` admits cut at
// every length: the directory gives the section fewer bytes, and nothing else
// changes.
template <typename Judge>
std::size_t sweepCuts(const std::vector<uint8_t>& module, const std::function<bool(SectionKind)>& wanted,
                      const Judge& judge) {
  std::size_t cases = 0;
  const auto sectionCount = readU32At(module, kSectionCountOffset);
  for (uint32_t section = 0; section < sectionCount; ++section) {
    const auto entry = kDirectoryOffset + section * kDirectoryEntrySize;
    const auto kind = readU32At(module, entry);
    if (!wanted(static_cast<SectionKind>(kind)))
      continue;
    const auto size = readU32At(module, entry + 8);
    for (uint32_t cut = 0; cut < size; ++cut) {
      auto mutant = module;
      writeU32At(mutant, entry + 8, cut);
      ++cases;
      judge(mutant, "section " + std::to_string(kind) + " cut to " + std::to_string(cut) + " bytes");
    }
  }
  return cases;
}

} // namespace

// spec: VM-LOAD-019(1), VM-LOAD-019(2)
TEST_CASE("Module format - a refused module is always told why") {
  // The loader accepts a module or refuses it with a reason. The mutation
  // fuzzer found refusals that set no diagnostic: a truncated function
  // namespace owner, a truncated class-template vtable slot, and an exported
  // method whose generic parameter count differs from its identity's.
  const auto everySection = [](SectionKind) { return true; };
  std::size_t cases = 0;

  // Every fixture of this file, with each byte in turn set to each of a few
  // values and each section cut at every length; a mutant that still reads is
  // linked and verified alone.
  for (const auto& [name, fixture] : hardeningFixtures()) {
    {
      ModuleImage image;
      std::string error;
      INFO(name << ": " << error);
      REQUIRE(readModuleFile(fixture, image, &error));
    }
    const auto judge = [&](const std::vector<uint8_t>& mutant, const std::string& what) {
      const auto silent = silentRefusal(mutant);
      if (!silent.empty())
        FAIL_CHECK(name << ": " << what << ": " << silent << " refused the module without a reason");
    };
    cases += sweepBytes(fixture, judge);
    cases += sweepCuts(fixture, everySection, judge);
  }

  // Compiled modules from the loader fuzzer's seeds, through the reader: the
  // prelude (exported types with their methods) byte by byte, a saved TypeScript
  // library with its original contract sections cut at every length (EXPORTS and its
  // obligation table, GENERIC_DISPATCH, MODULE_INIT, DECLARATIONS), and a Caldril
  // program's TEMPLATES (a class template with dispatch) and ERROR_CODES.
  const auto read = [&](const std::string& name) {
    return [&, name](const std::vector<uint8_t>& mutant, const std::string& what) {
      ModuleImage image;
      std::string error;
      if (!readModuleFile(mutant, image, &error) && !refusalSaysWhy(error))
        FAIL_CHECK(name << ": " << what << ": readModuleFile refused the module without a reason");
    };
  };
  const auto prelude = readSeed("lib/Prelude.rmod");
  REQUIRE(!prelude.empty());
  cases += sweepBytes(prelude, read("seed lib/Prelude.rmod"));
  cases += sweepCuts(prelude, everySection, read("seed lib/Prelude.rmod"));
  std::ifstream contract(RILL_UNITS_CONTRACT_FIXTURE, std::ios::binary);
  const std::vector<uint8_t> units{std::istreambuf_iterator<char>(contract), {}};
  REQUIRE(!units.empty());
  cases += sweepCuts(units, [](SectionKind kind) {
    return kind != SectionKind::STRINGS && kind != SectionKind::FUNCTIONS && kind != SectionKind::CODE;
  }, read("saved units-contract.rmod"));
  // spec: RMOD-ORIGINS-001
  const auto app = readSeed("App.rmod");
  REQUIRE(!app.empty());
  cases += sweepCuts(app, [](SectionKind kind) {
    return kind == SectionKind::ORIGINS;
  }, read("seed App.rmod"));
  const auto objects = readSeed("objects.rmod");
  REQUIRE(!objects.empty());
  cases += sweepCuts(objects, [](SectionKind kind) {
    return kind == SectionKind::TEMPLATES || kind == SectionKind::ERROR_CODES;
  }, read("seed objects.rmod"));
  CHECK(cases > 40000);
}

// spec: VM-LOAD-019(2)
TEST_CASE("Module format - a class template's vtable cut inside an entry's slot is refused with a reason") {
  // Two entries are announced and fit the count's bound, but the payload ends
  // two bytes into the second entry's slot.
  std::vector<uint8_t> vtable;
  appendVarU(vtable, 2);
  appendU32(vtable, 0);                  // slot 0
  appendVarU(vtable, 0);                 // its signature: no parameters
  appendClosedTypeReference(vtable, 0);  // returning i32
  appendU8(vtable, 2);                   // an Inherited recipe, which has no payload
  appendU8(vtable, 1);
  appendU8(vtable, 0);
  ModuleImage image;
  std::string error;
  CHECK_FALSE(readModuleFile(makeRmodRichFile(0, 1, &vtable), image, &error));
  CHECK(error == "class template vtable slot is truncated");
}

namespace {

// A module whose TYPES hold i32, then `shapes` shapes, then void and object:
// shape k is {m00: i32; ...; z<k>: i32} with `members` members, so each has a
// runtime form of its own and the forms share a long prefix. The built-ins a
// shape's slot contract needs are listed last. `exports`, when given, is the
// EXPORTS payload after its header (schema 4).
std::vector<uint8_t> makeManyShapesFile(uint32_t shapes, uint32_t members, const std::vector<uint8_t>* exports = nullptr) {
  const auto digits = [](uint32_t value, int width) {
    auto text = std::to_string(value);
    return std::string(static_cast<std::size_t>(width) - text.size(), '0') + text;
  };
  std::vector<uint8_t> strings;
  appendVarU(strings, 1 + (members - 1) + shapes);
  appendString(strings, "shapes.main");
  for (uint32_t member = 0; member + 1 < members; ++member)
    appendString(strings, "m" + digits(member, 3));          // SIDs 1 .. members-1
  for (uint32_t shape = 0; shape < shapes; ++shape)
    appendString(strings, "z" + digits(shape, 6));           // SIDs members .. members+shapes-1
  std::vector<uint8_t> references;
  appendU16(references, 1);
  appendVarU(references, 0);

  std::vector<uint8_t> types;
  appendU16(types, 2);
  appendVarU(types, shapes + 3);
  appendU8(types, 0);
  appendU8(types, 2);  // 0: i32
  for (uint32_t shape = 0; shape < shapes; ++shape) {
    appendU8(types, 8);
    appendVarU(types, members);
    for (uint32_t member = 0; member < members; ++member) {
      appendU32(types, member + 1 < members ? member + 1 : members + shape);
      appendU8(types, 0);  // a property
      appendU8(types, 0);
      appendU32(types, 0);  // i32
      appendU8(types, 1);   // non-nullable
    }
  }
  appendU8(types, 0);
  appendU8(types, 0);  // void
  appendU8(types, 0);
  appendU8(types, 4);  // object

  std::vector<uint8_t> runtime;
  appendU16(runtime, 1);
  appendU32(runtime, 0);
  appendU8(runtime, 0);
  std::vector<TestSection> sections = {
      {SectionKind::STRINGS, std::move(strings)},
      {SectionKind::MODULE_REFERENCES, std::move(references)},
      {SectionKind::TYPES, std::move(types)},
      {SectionKind::RUNTIME, std::move(runtime)},
      {SectionKind::FUNCTIONS, {3, 0, 0, 0, 0}},
  };
  if (exports) {
    std::vector<uint8_t> payload;
    appendU16(payload, 4);
    appendU16(payload, 0);
    payload.insert(payload.end(), exports->begin(), exports->end());
    sections.push_back({SectionKind::EXPORTS, std::move(payload)});
  }
  return buildRmodFile(sections);
}

} // namespace

// spec: VM-LOAD-019(3), RMOD-IDENTITY-005(2)
TEST_CASE("Module format - a table of many shapes is validated in one pass over TYPES") {
  // Each shape's slot contract needs `void`, listed after every shape. The
  // reader used to scan TYPES for it once per shape: for this table, 40,000
  // scans of 40,003 entries (10.8 s in a Debug build, for a module under one
  // megabyte, and four times that for each doubling). It now finds the listed
  // built-ins once (0.14 s).
  constexpr uint32_t kShapes = 40000;
  ModuleImage image;
  std::string error;
  INFO(error);
  REQUIRE(readModuleFile(makeManyShapesFile(kShapes, 1), image, &error));
  CHECK(image.rmodTypes.size() == kShapes + 3);
  CHECK(image.rmodTypes[kShapes].kind == RmodTypeKind::Shape);
}

// spec: VM-LOAD-019(3), RMOD-IDENTITY-005(4)
TEST_CASE("Module format - a long shape-obligation table spells each shape's runtime form once") {
  // 240 shapes of 64 members, and an obligation row for every ordered pair of
  // them: 57,360 rows over runtime forms of about 800 bytes that differ only
  // in their last member. The reader used to spell both forms again for every
  // row and compare them byte by byte (5.8 s in a Debug build); it now
  // spells 240 forms, ranks them, and compares two integers per row (0.15 s).
  constexpr uint32_t kShapes = 240;
  std::vector<std::pair<uint32_t, uint32_t>> rows;
  for (uint32_t source = 0; source < kShapes; ++source) {
    for (uint32_t target = 0; target < kShapes; ++target) {
      if (source != target)
        rows.emplace_back(1 + source, 1 + target);
    }
  }
  const auto read = [&](const std::vector<std::pair<uint32_t, uint32_t>>& table, std::string& error) {
    const auto payload = obligations(table);
    ModuleImage image;
    const auto ok = readModuleFile(makeManyShapesFile(kShapes, 64, &payload), image, &error);
    return std::pair{ok, image.rmodShapeObligations.size()};
  };
  std::string error;
  const auto accepted = read(rows, error);
  INFO(error);
  REQUIRE(accepted.first);
  CHECK(accepted.second == rows.size());

  // The order is still the runtime forms' byte order, and still checked.
  auto swapped = rows;
  std::swap(swapped[swapped.size() - 2], swapped[swapped.size() - 1]);
  std::string failure;
  CHECK_FALSE(read(swapped, failure).first);
  CHECK(failure == "EXPORTS shape obligations are not distinct and ordered");
  auto repeated = rows;
  repeated[1] = repeated[0];
  CHECK_FALSE(read(repeated, failure).first);
  CHECK(failure == "EXPORTS shape obligations are not distinct and ordered");
}
