#include <algorithm>
// The DECLARATIONS section on the wire (// RMOD-SECTIONS-009): a TypeScript library's declarations, which the VM
// reads only to check their structure. The same section reaches the WebAssembly VM in every
// library module the new TypeScript compiler's project tests keep for the WASM parity run
// (Caldril.TypeScript.Frontend.Tests, ProjectExportTests).

#include <doctest.h>

#include <cstdint>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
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

// STRINGS: 0 err.wire, 1 Api, 2 main, 3 Error, 4 Problem, 5 other.lib, 6 Failure, then the
// declarations' strings: 7 a.ts, 8 its text, 9 b.ts, 10 the empty string, 11 the native scope,
// 12 its text.
enum : uint32_t { sModule, sApi, sMain, sError, sProblem, sOther, sFailure, sA, sAText, sB, sEmpty, sNatives, sNativeText };
enum : uint32_t { tI32, tProblem };


struct Wire {
  // THROW's operand, or none for a body without a THROW.
  std::optional<uint16_t> throwOperand;
  // The catch handler's code operand.
  uint16_t catchOperand = static_cast<uint16_t>(TrapCode::AssertFail);
  // The ERROR_CODES payload, or none for no section.
  std::optional<std::vector<uint8_t>> errorCodes;
  // The IMPORTS payload, or none for no section.
  std::optional<std::vector<uint8_t>> imports;
  // The DECLARATIONS payload, or none for no section.
  std::optional<std::vector<uint8_t>> declarations;
};

std::vector<uint8_t> build(const Wire& wire) {
  std::vector<uint8_t> strings;
  varu(strings, 13);
  for (const auto* value : {"err.wire", "Api", "main", "Error", "Problem", "other.lib", "Failure", "a.ts",
                            "export declare function f(): number;\n", "b.ts", "", "<caldril:natives>",
                            R"([[0,"host",1,[]]])"})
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
  if (wire.declarations)
    sections.push_back({SectionKind::DECLARATIONS, *wire.declarations});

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

// A DECLARATIONS payload: schema, flags, language, then the scopes as (name, text) string
// indices.
std::vector<uint8_t> declarations(std::initializer_list<std::pair<uint32_t, uint32_t>> scopes,
                                  uint8_t language = 1, uint16_t schema = 1) {
  std::vector<uint8_t> b;
  u16(b, schema);
  u16(b, 0);
  u8(b, language);
  varu(b, scopes.size());
  for (const auto& [name, text] : scopes) {
    u32(b, name);
    u32(b, text);
  }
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

// spec: RMOD-SECTIONS-009(1)
TEST_CASE("DECLARATIONS is read, and runs nothing") {
  Wire wire;
  wire.declarations = declarations({{sA, sAText}, {sB, sEmpty}});
  ModuleImage image;
  REQUIRE(read(wire, &image).empty());
  CHECK(image.declarationScopes == 2);

  Wire without;
  ModuleImage plain;
  REQUIRE(read(without, &plain).empty());
  CHECK(plain.declarationScopes == 0);
}

// spec: RMOD-SECTIONS-009(3), RMOD-SECTIONS-009(4)
TEST_CASE("The VM refuses declarations in a retired language") {
  Wire wire;
  // The row names export zero, which this module does not have. Only a
  // compiler importing this module interprets the native declarations.
  wire.declarations = declarations({{sNatives, sNativeText}}, 2);
  ModuleImage image;
  CHECK(read(wire, &image) == "DECLARATIONS language is unknown");
  CHECK(image.declarationScopes == 0);
}

// spec: RMOD-SECTIONS-009(2)
TEST_CASE("malformed DECLARATIONS sections are refused") {
  auto refused = [](std::vector<uint8_t> payload) {
    Wire wire;
    wire.declarations = std::move(payload);
    return read(wire);
  };
  // spec: RMOD-SECTIONS-009(4)
  CHECK(refused(declarations({{sA, sAText}}, 2)) == "DECLARATIONS language is unknown");
  CHECK(refused(declarations({{sA, sAText}}, 3)) == "DECLARATIONS language is unknown");
  CHECK(refused(declarations({{sA, sAText}}, 1, 2)) == "DECLARATIONS schema version is unsupported");
  CHECK(refused(declarations({})) == "DECLARATIONS has no scope");
  CHECK(refused(declarations({{sEmpty, sAText}})) == "DECLARATIONS scope name is empty");
  CHECK(refused(declarations({{sB, sAText}, {sA, sEmpty}})) == "DECLARATIONS scope names are not strictly ascending");
  CHECK(refused(declarations({{sA, sAText}, {sA, sEmpty}})) == "DECLARATIONS scope names are not strictly ascending");
  CHECK(refused(declarations({{sA, 99}})) == "DECLARATIONS scope names a string out of range");
  auto trailing = declarations({{sA, sAText}});
  trailing.push_back(0);
  CHECK(refused(trailing) == "DECLARATIONS contains trailing payload bytes");
}
