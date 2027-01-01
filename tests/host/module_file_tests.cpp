#include <doctest.h>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include "caldril/caldril_host.h"

namespace {
std::vector<uint8_t> moduleFile(const std::string& name) {
  std::ifstream source(std::string(RILL_MODULE_FILE_FIXTURES) + "/" + name, std::ios::binary);
  REQUIRE(source.is_open());
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(source), {});
}

uint32_t read32(const std::vector<uint8_t>& bytes, size_t at) {
  return uint32_t(bytes.at(at)) | (uint32_t(bytes.at(at + 1)) << 8) |
      (uint32_t(bytes.at(at + 2)) << 16) | (uint32_t(bytes.at(at + 3)) << 24);
}

void write32(std::vector<uint8_t>& bytes, size_t at, uint32_t value) {
  for (unsigned i = 0; i < 4; ++i)
    bytes.at(at + i) = static_cast<uint8_t>(value >> (8 * i));
}

std::vector<uint8_t> withoutDependencyPins(const std::vector<uint8_t>& image) {
  const auto count = read32(image, 8);
  const auto directory = read32(image, 12);
  std::vector<uint8_t> result(image.begin(), image.begin() + directory);
  write32(result, 8, count - 1);
  result.resize(directory + (count - 1) * 12);
  size_t row = directory;
  for (uint32_t i = 0; i < count; ++i) {
    const auto at = directory + i * 12;
    const auto tag = read32(image, at);
    const auto start = read32(image, at + 4);
    const auto length = read32(image, at + 8);
    if (tag == 23)
      continue;
    write32(result, row, tag);
    write32(result, row + 4, static_cast<uint32_t>(result.size()));
    write32(result, row + 8, length);
    result.insert(result.end(), image.begin() + start, image.begin() + start + length);
    row += 12;
  }
  return result;
}

template <typename Handle>
void checkFileRefusals(Handle* host, auto load, auto select, auto diagnostic, auto details) {
  const auto checkDetails = [&](std::string_view code, std::string_view stage) {
    size_t length = 0;
    char untouched = 'x';
    REQUIRE(details(host, &untouched, 1, &length) == RILL_E_BUFFER_TOO_SMALL);
    CHECK(untouched == 'x');
    REQUIRE(length <= RILL_LOAD_DETAILS_MAX_BYTES);
    std::string json(length, '\0');
    REQUIRE(details(host, json.data(), length + 1, &length) == RILL_OK);
    CHECK(json.size() == length);
    CHECK(json.starts_with("{\"code\":\"" + std::string(code) + "\",\"stage\":\"" + std::string(stage) + "\""));
    return json;
  };
  size_t emptyLength = 1;
  char empty = 'x';
  REQUIRE(details(host, &empty, 1, &emptyLength) == RILL_OK);
  CHECK(emptyLength == 0);
  CHECK(empty == '\0');
  const auto checkDiagnostic = [&](const std::string& expected) {
    size_t length = 0;
    REQUIRE(diagnostic(host, nullptr, 0, &length) == RILL_E_BUFFER_TOO_SMALL);
    std::string message(length, '\0');
    REQUIRE(diagnostic(host, message.data(), length + 1, &length) == RILL_OK);
    CHECK(message.find(expected) != std::string::npos);
  };
  const auto entry = moduleFile("library.rmod");
  std::string origin = "inputs/entry.bundle";
  REQUIRE(load(host, entry.data(), entry.size(), origin.c_str()) == RILL_OK);
  origin.assign("reused host buffer");
  CHECK(load(host, nullptr, 0, "inputs/broken.bundle") == RILL_E_MODULE);
  checkDiagnostic("invalid module: file too small for header [file 'inputs/broken.bundle']");
  const auto decode = checkDetails("module-invalid", "decode");
  CHECK(decode.find("\"origin\":\"inputs/broken.bundle\"") != std::string::npos);
  CHECK(decode.find("\"module\"") == std::string::npos);
  auto unknown = entry;
  unknown[4] = 99;
  REQUIRE(load(host, unknown.data(), unknown.size(), "inputs/unsupported.bundle") == RILL_E_MODULE);
  const auto version = checkDetails("unsupported-format-version", "decode");
  CHECK(version.find("\"expected\":\"10\",\"actual\":\"99\"") != std::string::npos);
  auto badRegister = moduleFile("tiny.rmod");
  const auto codeRow = read32(badRegister, 12) + 2 * 12;
  REQUIRE(read32(badRegister, codeRow) == 4);
  const auto firstReturn = read32(badRegister, codeRow + 4) + 165;
  REQUIRE(badRegister.at(firstReturn) == 0x30);
  badRegister.at(firstReturn + 1) = 0xff;
  REQUIRE(load(host, badRegister.data(), badRegister.size(), "inputs/verify.bundle") == RILL_E_MODULE);
  CHECK(checkDetails("module-invalid", "verify").find("function failed VM verification") != std::string::npos);
  // A label is written as trap text is, so a chosen file name cannot add or forge a line.
  CHECK(load(host, nullptr, 0, "evil\nvm.load: ok\x1b[0m") == RILL_E_MODULE);
  checkDiagnostic("[file 'evil\\x0Avm.load: ok\\x1B[0m']");
  CHECK(checkDetails("module-invalid", "decode").find("\"origin\":\"evil\\u000avm.load: ok\\u001b[0m\"") !=
        std::string::npos);
  CHECK(load(host, entry.data(), entry.size(), "other/entry.bundle") == RILL_E_MODULE);
  checkDiagnostic("[file 'inputs/entry.bundle'] [file 'other/entry.bundle']");
  CHECK(load(host, entry.data(), entry.size(), "inputs/entry.bundle") == RILL_E_MODULE);
  checkDiagnostic("[file 'inputs/entry.bundle'] [file 'inputs/entry.bundle']");

  SUBCASE("unresolved import") {
    REQUIRE(select(host, nullptr) == RILL_E_MODULE);
    checkDiagnostic("Module linking failed: vm.load: imported module missing: Std [file 'inputs/entry.bundle']");
    const auto missing = checkDetails("module-missing", "link");
    CHECK(missing.find("\"module\":\"library\"") != std::string::npos);
    CHECK(missing.find("\"dependency\":\"Std\"") != std::string::npos);
    const auto std = moduleFile("lib/Std.rmod");
    const auto prelude = moduleFile("lib/Prelude.rmod");
    if constexpr (std::is_same_v<Handle, rill_program>) {
      CHECK(load(host, std.data(), std.size(), "deps/std.bundle") == RILL_E_STATE);
    } else {
      // A refusal leaves a machine's modules as they were read, and it can link them again.
      REQUIRE(load(host, std.data(), std.size(), "deps/std.bundle") == RILL_OK);
      REQUIRE(load(host, prelude.data(), prelude.size(), "deps/prelude.bundle") == RILL_OK);
      CHECK(select(host, "absent") == RILL_E_NOT_FOUND);
      CHECK(select(host, "absent") == RILL_E_NOT_FOUND);
    }
  }
  SUBCASE("digest mismatch") {
    auto provider = moduleFile("lib/Std.rmod");
    // Change a string literal without changing the module's identity, flags or section sizes.
    const std::string literal = "localhost/";
    const auto text = std::search(provider.begin(), provider.end(), literal.begin(), literal.end());
    REQUIRE(text != provider.end());
    *text = 'L';
    REQUIRE(load(host, provider.data(), provider.size(), "deps/rebuilt.bundle") == RILL_OK);
    REQUIRE(select(host, nullptr) == RILL_E_MODULE);
    checkDiagnostic("ImportDigestMismatch: importing module library imported module Std expected ");
    checkDiagnostic("[importer file 'inputs/entry.bundle'] [imported file 'deps/rebuilt.bundle']");
    const auto mismatch = checkDetails("digest-mismatch", "link");
    CHECK(mismatch.find("\"actual\"") != std::string::npos);
    CHECK(mismatch.find("\"expected\"") != std::string::npos);
    CHECK(mismatch.find("\"dependencyOrigin\":\"deps/rebuilt.bundle\"") != std::string::npos);
  }
  SUBCASE("missing entry") {
    const auto std = moduleFile("lib/Std.rmod");
    const auto prelude = moduleFile("lib/Prelude.rmod");
    REQUIRE(load(host, std.data(), std.size(), "deps/std.bundle") == RILL_OK);
    REQUIRE(load(host, prelude.data(), prelude.size(), "deps/prelude.bundle") == RILL_OK);
    REQUIRE(select(host, "absent") == RILL_E_NOT_FOUND);
    CHECK(checkDetails("entry-missing", "link").find("\"entry\":\"absent\"") != std::string::npos);
  }
}
}

// spec: CONTRACT-HOST-004(2), CONTRACT-HOST-004(8), CONTRACT-HOST-003(2)
TEST_CASE("machine load refusals retain diagnostic file labels") {
  rill_machine* raw = nullptr;
  REQUIRE(rill_machine_create(nullptr, &raw) == RILL_OK);
  std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
  checkFileRefusals(machine.get(), rill_machine_load_module_from,
                    rill_machine_select_entry, rill_machine_diagnostic, rill_machine_load_details);
}

// spec: CONTRACT-HOST-004(2), CONTRACT-HOST-004(8), CONTRACT-HOST-011(1)
TEST_CASE("prepared program load refusals retain diagnostic file labels") {
  rill_program* raw = nullptr;
  REQUIRE(rill_program_create(nullptr, &raw) == RILL_OK);
  std::unique_ptr<rill_program, decltype(&rill_program_release)> program(raw, rill_program_release);
  checkFileRefusals(program.get(), rill_program_load_module_from,
                    rill_program_prepare, rill_program_diagnostic, rill_program_load_details);
}


// spec: CONTRACT-HOST-004(2)
TEST_CASE("a refusal without an actionable link code uses module-invalid") {
  rill_machine* raw = nullptr;
  REQUIRE(rill_machine_create(nullptr, &raw) == RILL_OK);
  std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
  const auto entry = withoutDependencyPins(moduleFile("library.rmod"));
  const auto provider = moduleFile("lib/Std.rmod");
  REQUIRE(rill_machine_load_module(machine.get(), entry.data(), entry.size()) == RILL_OK);
  REQUIRE(rill_machine_load_module(machine.get(), provider.data(), provider.size()) == RILL_OK);
  REQUIRE(rill_machine_select_entry(machine.get(), nullptr) == RILL_E_MODULE);
  char json[RILL_LOAD_DETAILS_MAX_BYTES + 1];
  size_t length = 0;
  REQUIRE(rill_machine_load_details(machine.get(), json, sizeof(json), &length) == RILL_OK);
  CHECK(std::string_view(json, length).starts_with("{\"code\":\"module-invalid\",\"stage\":\"link\""));
  CHECK(std::string_view(json, length).find("ImportDigestMissing") != std::string_view::npos);
}
