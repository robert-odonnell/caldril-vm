#include <algorithm>
// ERROR_CODES and code operands on the wire (// CONTRACT-RMOD 6.10, VM-TRAP-009(4), VM-LOAD-004(6)). The same bytes reach
// the WebAssembly VM through the new TypeScript compiler's modules, which the
// suite's WASM parity run replays (Caldril.TypeScript.Frontend.Tests).

#include <doctest.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/base/trap_code.h"
#include "runtime/vm/module_format.h"
#include "runtime/vm/module_image.h"
#include "runtime/vm/vm_exec.h"
#include "runtime/vm/vm_opcodes.h"

using namespace caldril::vm;

namespace {

void u8(std::vector<uint8_t>& b, uint8_t v) { b.push_back(v); }
void u16(std::vector<uint8_t>& b, uint16_t v) {
  b.push_back(static_cast<uint8_t>(v & 0xFF));
  b.push_back(static_cast<uint8_t>(v >> 8));
}
void u32(std::vector<uint8_t>& b, uint32_t v) {
  for (int shift = 0; shift < 32; shift += 8)
    b.push_back(static_cast<uint8_t>((v >> shift) & 0xFF));
}
void varu(std::vector<uint8_t>& b, uint64_t v) {
  do {
    auto next = static_cast<uint8_t>(v & 0x7F);
    v >>= 7;
    if (v != 0)
      next |= 0x80;
    b.push_back(next);
  } while (v != 0);
}
void text(std::vector<uint8_t>& b, std::string_view value) {
  varu(b, value.size());
  b.insert(b.end(), value.begin(), value.end());
}

// STRINGS: 0 err.wire, 1 Api, 2 main, 3 Error, 4 Problem, 5 other.lib, 6 Failure
enum : uint32_t { sModule, sApi, sMain, sError, sProblem, sOther, sFailure };
enum : uint32_t { tI32, tProblem };

// The identity of an error code `nameSid` owned by `moduleSid`, in Api.
void identity(std::vector<uint8_t>& b, uint32_t moduleSid, uint32_t nameSid, uint8_t kind = 6) {
  u8(b, 0);  // namespace owner
  u32(b, moduleSid);
  varu(b, 1);
  u32(b, sApi);
  u32(b, nameSid);
  u8(b, kind);
  u32(b, 0);  // generic arity
}

void closedUse(std::vector<uint8_t>& b, uint32_t typeIndex, uint8_t nullability = 1) {
  u32(b, typeIndex);
  u8(b, nullability);
}

struct Wire {
  // THROW's operand, or none for a body without a THROW.
  std::optional<uint16_t> throwOperand;
  // The catch handler's code operand.
  uint16_t catchOperand = static_cast<uint16_t>(TrapCode::AssertFail);
  // The ERROR_CODES payload, or none for no section.
  std::optional<std::vector<uint8_t>> errorCodes;
  // The IMPORTS payload, or none for no section.
  std::optional<std::vector<uint8_t>> imports;
};

// The default ERROR_CODES: 0 Error (exported, payload Problem), 1 Failure.
// A module that loads leaves out the payload: it lays out no class.
std::vector<uint8_t> defaultCodes(bool payload = true) {
  std::vector<uint8_t> b;
  u16(b, 1);
  varu(b, 2);
  u8(b, 0);
  identity(b, sModule, sError);
  u8(b, kRmodErrorCodeExported | (payload ? kRmodErrorCodeHasPayload : 0));
  if (payload)
    closedUse(b, tProblem);
  u8(b, 0);
  identity(b, sModule, sFailure);
  u8(b, 0);
  return b;
}

std::vector<uint8_t> build(const Wire& wire) {
  std::vector<uint8_t> strings;
  varu(strings, 7);
  for (const auto* value : {"err.wire", "Api", "main", "Error", "Problem", "other.lib", "Failure"})
    text(strings, value);

  std::vector<uint8_t> references;
  u16(references, 1);
  varu(references, 0);

  std::vector<uint8_t> types;
  u16(types, 1);
  varu(types, 2);
  u8(types, 0);  // built-in
  u8(types, 2);  // Int32
  u8(types, 1);  // nominal err.wire.Api.Problem
  u32(types, sModule);
  varu(types, 1);
  u32(types, sApi);
  u32(types, sProblem);
  u32(types, 0);

  std::vector<uint8_t> runtime;
  u16(runtime, 1);
  u32(runtime, sModule);
  u8(runtime, 1);
  u32(runtime, tI32);

  std::vector<uint8_t> code;
  if (wire.throwOperand) {
    u8(code, static_cast<uint8_t>(Op::THROW));
    u16(code, *wire.throwOperand);
  }
  u8(code, static_cast<uint8_t>(Op::I32_CONST));
  u16(code, 0);
  u32(code, 42);
  const auto ret = static_cast<uint32_t>(code.size());
  u8(code, static_cast<uint8_t>(Op::RET));
  u16(code, 0);

  std::vector<uint8_t> functions;
  u16(functions, 3);
  u16(functions, 0);
  varu(functions, 1);
  u8(functions, 0);
  varu(functions, sModule);
  varu(functions, 1);
  varu(functions, sApi);
  varu(functions, sMain);
  u8(functions, 0);  // free function
  varu(functions, 0);
  varu(functions, 0);  // parameters
  varu(functions, tI32);
  u8(functions, 1);
  varu(functions, 1);  // registers
  varu(functions, 0);  // locals
  varu(functions, 0);  // arguments
  varu(functions, 0);
  varu(functions, 0);
  varu(functions, 1);
  varu(functions, 0);  // define descriptor
  u8(functions, 0);  // I32
  varu(functions, tI32);
  u8(functions, 1);
  u8(functions, 0);
  varu(functions, 0);  // local descriptors
  varu(functions, 0);  // local storage
  varu(functions, 0);  // local memory references
  varu(functions, code.size());
  varu(functions, 1);  // try regions: [0, ret) caught at RET
  varu(functions, 0);
  varu(functions, ret);
  varu(functions, 0);
  varu(functions, 1);
  varu(functions, 1);  // handlers
  u8(functions, 0);  // catch
  varu(functions, ret);
  u8(functions, 1);
  u16(functions, wire.catchOperand);
  varu(functions, 0);  // debug spans
  varu(functions, 0);  // patches
  varu(functions, 0);  // relocations
  varu(functions, 0);  // indirect calls

  struct Section {
    SectionKind kind;
    std::vector<uint8_t> payload;
  };
  std::vector<Section> sections = {
      {SectionKind::STRINGS, strings}, {SectionKind::MODULE_REFERENCES, references},
      {SectionKind::TYPES, types},     {SectionKind::RUNTIME, runtime},
      {SectionKind::FUNCTIONS, functions}, {SectionKind::CODE, code}};
  if (wire.imports)
    sections.push_back({SectionKind::IMPORTS, *wire.imports});
  if (wire.errorCodes)
    sections.push_back({SectionKind::ERROR_CODES, *wire.errorCodes});

  std::vector<uint8_t> file;
  u32(file, kModuleMagic);
  u16(file, kModuleFormatVersion);
  u16(file, kModuleFlags);
  u32(file, static_cast<uint32_t>(sections.size()));
  u32(file, 16);
  std::sort(sections.begin(), sections.end(), [](const auto& a, const auto& b) { return a.kind < b.kind; });
  auto offset = static_cast<uint32_t>(16 + sections.size() * 12);
  for (const auto& section : sections) {
    u32(file, static_cast<uint32_t>(section.kind));
    u32(file, offset);
    u32(file, static_cast<uint32_t>(section.payload.size()));
    offset += static_cast<uint32_t>(section.payload.size());
  }
  for (const auto& section : sections)
    file.insert(file.end(), section.payload.begin(), section.payload.end());
  return file;
}

// An IMPORTS payload holding one ErrorCode import of other.lib's Error.
std::vector<uint8_t> errorCodeImport(bool withPayload) {
  std::vector<uint8_t> b;
  u16(b, 1);
  u16(b, 0);
  varu(b, 1);
  u8(b, static_cast<uint8_t>(RmodImportKind::ErrorCode));
  identity(b, sOther, sError);
  u8(b, withPayload ? kRmodErrorCodeHasPayload : 0);
  if (withPayload)
    closedUse(b, tProblem);
  return b;
}

std::string read(const Wire& wire, ModuleImage* out = nullptr) {
  ModuleImage image;
  std::string error;
  if (!readModuleFile(build(wire), image, &error))
    return error.empty() ? "refused" : error;
  if (out)
    *out = std::move(image);
  return {};
}

} // namespace

// spec: RMOD-ERRORS-001(1), RMOD-ERRORS-001(2)
TEST_CASE("ERROR_CODES definitions and imports survive the wire") {
  Wire wire;
  auto codes = defaultCodes();
  // A third entry: the ErrorCode import.
  codes[2] = 3;
  u8(codes, 1);
  varu(codes, 0);
  wire.errorCodes = codes;
  wire.imports = errorCodeImport(true);
  wire.catchOperand = kFirstProgramCodeOperand + 2;
  ModuleImage image;
  REQUIRE(read(wire, &image).empty());
  REQUIRE(image.rmodErrorCodes.size() == 3);
  const auto& error = image.rmodErrorCodes[0];
  CHECK(error.kind == RmodErrorCodeEntryKind::Definition);
  CHECK(image.stringPool[error.identity.nameSid] == "Error");
  CHECK(error.identity.declarationKind == RmodSymbolDeclarationKind::ErrorCode);
  CHECK(error.exported);
  REQUIRE(error.payloadType.has_value());
  CHECK(error.payloadType->typeIndex == tProblem);
  CHECK_FALSE(image.rmodErrorCodes[1].exported);
  CHECK_FALSE(image.rmodErrorCodes[1].payloadType.has_value());
  CHECK(image.rmodErrorCodes[2].kind == RmodErrorCodeEntryKind::Import);
  CHECK(image.rmodErrorCodes[2].importOrdinal == 0);
  REQUIRE(image.rmodImports.size() == 1);
  CHECK(image.rmodImports[0].kind == RmodImportKind::ErrorCode);
  REQUIRE(image.rmodImports[0].expectedPayloadType.has_value());
  CHECK(image.functions[0].handlers[0].catchCode == kFirstProgramCodeOperand + 2);
}

// spec: RMOD-ERRORS-001(1), RMOD-ERRORS-001(2), RMOD-ERRORS-001(3), VM-LOAD-004(4)
TEST_CASE("malformed ERROR_CODES sections are refused") {
  auto withCodes = [](std::vector<uint8_t> codes) {
    Wire wire;
    wire.errorCodes = std::move(codes);
    return wire;
  };
  std::vector<uint8_t> duplicate;
  u16(duplicate, 1);
  varu(duplicate, 2);
  for (int i = 0; i < 2; ++i) {
    u8(duplicate, 0);
    identity(duplicate, sModule, sError);
    u8(duplicate, 0);
  }
  std::vector<uint8_t> scalarPayload;
  u16(scalarPayload, 1);
  varu(scalarPayload, 1);
  u8(scalarPayload, 0);
  identity(scalarPayload, sModule, sError);
  u8(scalarPayload, kRmodErrorCodeHasPayload);
  closedUse(scalarPayload, tI32);
  std::vector<uint8_t> nullablePayload;
  u16(nullablePayload, 1);
  varu(nullablePayload, 1);
  u8(nullablePayload, 0);
  identity(nullablePayload, sModule, sError);
  u8(nullablePayload, kRmodErrorCodeHasPayload);
  closedUse(nullablePayload, tProblem, 2);
  std::vector<uint8_t> dangling;
  u16(dangling, 1);
  varu(dangling, 1);
  u8(dangling, 1);
  varu(dangling, 0);
  auto trailing = defaultCodes();
  u8(trailing, 0);
  std::vector<uint8_t> foreign;
  u16(foreign, 1);
  varu(foreign, 1);
  u8(foreign, 0);
  identity(foreign, sOther, sError);
  u8(foreign, 0);
  std::vector<uint8_t> flags;
  u16(flags, 1);
  varu(flags, 1);
  u8(flags, 0);
  identity(flags, sModule, sError);
  u8(flags, 0x04);
  std::vector<uint8_t> wrongKind;
  u16(wrongKind, 1);
  varu(wrongKind, 1);
  u8(wrongKind, 0);
  identity(wrongKind, sModule, sError, 4);
  u8(wrongKind, 0);
  std::vector<uint8_t> empty;
  u16(empty, 1);
  varu(empty, 0);
  auto schema = defaultCodes();
  schema[0] = 2;

  const std::vector<std::pair<std::string, Wire>> cases = {
      {"a duplicate identity", withCodes(duplicate)},
      {"a non-reference payload type", withCodes(scalarPayload)},
      {"a nullable payload type", withCodes(nullablePayload)},
      {"a dangling import entry", withCodes(dangling)},
      {"trailing bytes", withCodes(trailing)},
      {"a definition another module owns", withCodes(foreign)},
      {"unknown flag bits", withCodes(flags)},
      {"an identity of another declaration kind", withCodes(wrongKind)},
      {"an empty section", withCodes(empty)},
      {"another schema", withCodes(schema)},
  };
  for (const auto& [name, wire] : cases) {
    INFO(name);
    CHECK_FALSE(read(wire).empty());
  }

  // An ErrorCode import that no entry names, with or without the section.
  Wire unnamed;
  unnamed.imports = errorCodeImport(false);
  CHECK_FALSE(read(unnamed).empty());
  unnamed.errorCodes = defaultCodes();
  CHECK_FALSE(read(unnamed).empty());
}

// spec: VM-TRAP-016(1)
TEST_CASE("handler code operands name a catalogue code or an existing entry") {
  for (const uint16_t refused : {uint16_t(0), uint16_t(31), uint16_t(32), uint16_t(273), uint16_t(0x7FFF),
                                 uint16_t(kFirstProgramCodeOperand + 2)}) {
    Wire wire;
    wire.errorCodes = defaultCodes();
    wire.catchOperand = refused;
    INFO(refused);
    CHECK_FALSE(read(wire).empty());
  }
  for (const uint16_t accepted : {uint16_t(1), uint16_t(30), kFirstProgramCodeOperand,
                                  uint16_t(kFirstProgramCodeOperand + 1)}) {
    Wire wire;
    wire.errorCodes = defaultCodes();
    wire.catchOperand = accepted;
    INFO(accepted);
    CHECK(read(wire).empty());
  }
  // Without ERROR_CODES, no entry exists.
  Wire none;
  none.catchOperand = kFirstProgramCodeOperand;
  CHECK_FALSE(read(none).empty());
}

// spec: VM-TRAP-016(1), VM-CONF-005(2)
TEST_CASE("THROW operands are verified when the module loads") {
  auto load = [](uint16_t operand) {
    Wire wire;
    wire.errorCodes = defaultCodes(false);
    wire.throwOperand = operand;
    std::vector<ModuleImage> images(1);
    std::string error;
    if (!readModuleFile(build(wire), images[0], &error)) {
      MESSAGE(error);
      return false;
    }
    LoadedProgram program;
    const auto loaded = loadProgram(images, program, &error);
    MESSAGE(error);
    return loaded;
  };
  for (const uint16_t refused : {uint16_t(0), uint16_t(31), uint16_t(0x7FFF), uint16_t(273),
                                 uint16_t(kFirstProgramCodeOperand + 2)}) {
    INFO(refused);
    CHECK_FALSE(load(refused));
  }
  for (const uint16_t accepted : {uint16_t(1), uint16_t(17), uint16_t(30), uint16_t(kFirstProgramCodeOperand + 1)}) {
    INFO(accepted);
    CHECK(load(accepted));
  }
}

// spec: VM-TRAP-014(2), VM-TRAP-008(5)
TEST_CASE("an unhandled program code from the wire reports its display name") {
  Wire wire;
  wire.errorCodes = defaultCodes(false);
  wire.throwOperand = kFirstProgramCodeOperand + 1;
  std::vector<ModuleImage> images(1);
  std::string error;
  REQUIRE_MESSAGE(readModuleFile(build(wire), images[0], &error), error);
  LoadedProgram program;
  REQUIRE_MESSAGE(loadProgram(images, program, &error), error);
  const auto result = exec(program, FuncRef{0, 0});
  CHECK(result.trapped);
  CHECK(result.code == TrapCode::ProgramCode);
  CHECK(result.codeName == "err.wire.Api.Failure");
  CHECK(formatTrap(program, result, nullptr).rfind("trap err.wire.Api.Failure: ", 0) == 0);
}
