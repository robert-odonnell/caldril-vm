#include <doctest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "tools/host/debug_names.h"

namespace caldril::host {

namespace {

// A module path with a sidecar beside it, the way a compiled program looks.
class TemporaryModule final {
public:
  explicit TemporaryModule(const std::string& sidecarText, bool writeSidecar = true) {
    static std::atomic<uint64_t> nextId{0};
    const auto id = nextId.fetch_add(1, std::memory_order_relaxed);
    directory = std::filesystem::temp_directory_path() /
                ("caldril-debug-names-" + std::to_string(id));
    std::filesystem::create_directories(directory);
    modulePath = directory / "program.rmod";
    std::ofstream module(modulePath, std::ios::binary);
    module << "not a real module";
    if (writeSidecar) {
      std::ofstream sidecar(directory / "program.rdbg", std::ios::binary);
      sidecar << sidecarText;
    }
  }

  ~TemporaryModule() {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
  }

  std::string path() const { return modulePath.string(); }

private:
  std::filesystem::path directory;
  std::filesystem::path modulePath;
};

// The digest of the module the sidecar was written for.
const std::string kDigest(64, 'a');

std::string sidecar(const std::string& records) {
  return "rdbg 3\nmodule Program\nbytes " + kDigest + "\n" + records;
}

}  // namespace

// spec: CMP-DRIVER-005(6)
TEST_CASE("A sidecar names a function's locals, their places and where they hold a value") {
  const TemporaryModule module(sidecar(
      "fn 0 add\n"
      "  arg 0 a\n"
      "  let 2 sum 16-40 52-60\n"
      "fn 1 main\n"
      "  mut 0.3.0 total\n"));

  DebugNames names;
  REQUIRE(names.load(0, module.path(), kDigest) == DebugNamesStatus::Loaded);
  CHECK(names.hasModule(0));
  const auto* add = &names.function(0, 0)->locals;
  REQUIRE(add != nullptr);
  REQUIRE(add->size() == 2);
  CHECK((*add)[0].name == "a");
  CHECK((*add)[0].kind == LocalKind::Parameter);
  CHECK((*add)[0].holdsAt(0));
  const auto& sum = (*add)[1];
  CHECK(sum.slot == 2);
  CHECK(sum.kind == LocalKind::Let);
  CHECK_FALSE(sum.holdsAt(12));
  CHECK(sum.holdsAt(16));
  CHECK_FALSE(sum.holdsAt(40));
  CHECK(sum.holdsAt(52));
  CHECK_FALSE(sum.holdsAt(60));

  const auto* main = &names.function(0, 1)->locals;
  REQUIRE(main != nullptr);
  CHECK((*main)[0].kind == LocalKind::Mutable);
  CHECK((*main)[0].fields == std::vector<uint32_t>{3, 0});
  // Another module's functions are not this one's.
  CHECK(names.function(1, 0) == nullptr);
  CHECK(names.function(0, 2) == nullptr);
}

// spec: CMP-DRIVER-005(7)
TEST_CASE("A sidecar names a generic body's locals by its name and source") {
  const TemporaryModule module(sidecar(
      "generic 187 pick\n"
      "  arg 0 items\n"
      "generic 92 pick\n"
      "  arg 0 other\n"));
  DebugNames names;
  REQUIRE(names.load(0, module.path(), kDigest) == DebugNamesStatus::Loaded);
  REQUIRE(names.genericFunction(0, "pick", 187) != nullptr);
  CHECK(names.genericFunction(0, "pick", 187)->locals[0].name == "items");
  CHECK(names.genericFunction(0, "pick", 92)->locals[0].name == "other");
  CHECK(names.genericFunction(0, "pick", 1) == nullptr);
  CHECK(names.genericFunction(0, "other", 92) == nullptr);
}

// spec: CMP-DRIVER-005(11)
TEST_CASE("A sidecar names a file's module variables and what says they hold a value") {
  const TemporaryModule module(sidecar(
      "file 1 5 src/my file.ts\n"
      "  mut 0 1 count\n"
      "  let 2 3.4 Counter.total\n"
      "fn 0 main\n"
      "  let 0 value\n"));
  DebugNames names;
  REQUIRE(names.load(0, module.path(), kDigest) == DebugNamesStatus::Loaded);
  const auto* file = names.moduleFile(0, "src/my file.ts");
  REQUIRE(file != nullptr);
  CHECK(file->field == 1);
  CHECK(file->stage == 5);
  REQUIRE(file->variables.size() == 2);
  CHECK(file->variables[0].name == "count");
  CHECK(file->variables[0].kind == LocalKind::Mutable);
  CHECK(file->variables[0].ordinal == 1);
  CHECK_FALSE(file->variables[0].assigned.has_value());
  CHECK(file->variables[1].name == "Counter.total");
  CHECK(file->variables[1].field == 2);
  CHECK(file->variables[1].ordinal == 3);
  CHECK(file->variables[1].assigned == 4u);
  CHECK(names.moduleFile(0, "other.ts") == nullptr);
  CHECK(names.moduleFile(1, "src/my file.ts") == nullptr);
  REQUIRE(names.function(0, 0) != nullptr);

  for (const auto* damaged : {"file 1 x.ts\n", "file 1 5 \n", "file 1 5 x.ts\n  mut 0 count\n",
                              "file 1 5 x.ts\n  mut 0 1. count\n"}) {
    const TemporaryModule bad(sidecar(damaged));
    DebugNames none;
    CHECK(none.load(0, bad.path(), kDigest) == DebugNamesStatus::Unreadable);
  }
}

// spec: CMP-DRIVER-005(9)
TEST_CASE("A program with no sidecar loses only its names") {
  const TemporaryModule module("", /*writeSidecar=*/false);
  DebugNames names;
  CHECK(names.load(0, module.path(), kDigest) == DebugNamesStatus::Missing);
  CHECK(names.empty());
  CHECK_FALSE(names.hasModule(0));
  CHECK(names.function(0, 0) == nullptr);
}

// spec: CMP-DRIVER-005(9)
TEST_CASE("A sidecar of another build of the module is not used") {
  const TemporaryModule module(sidecar("fn 0 main\n  let 0 value\n"));
  DebugNames names;
  CHECK(names.load(0, module.path(), std::string(64, 'b')) == DebugNamesStatus::Mismatched);
  CHECK(names.load(0, module.path(), "") == DebugNamesStatus::Mismatched);
  CHECK(names.empty());
}

// spec: CMP-DRIVER-005(10)
TEST_CASE("A sidecar of another version is refused rather than guessed at") {
  for (const auto* version : {"rdbg 1", "rdbg 2", "rdbg 4", "text"}) {
    const TemporaryModule module(std::string(version) + "\nmodule Program\nfn 0 main\n  let 0 value\n");
    DebugNames names;
    CHECK(names.load(0, module.path(), kDigest) == DebugNamesStatus::Unreadable);
    CHECK(names.empty());
  }
}

// spec: CMP-DRIVER-005(3), CMP-DRIVER-005(4), CMP-DRIVER-005(5), VM-DIAG-013(6)
TEST_CASE("A sidecar names a type's fields by ordinal") {
  const TemporaryModule module(sidecar(
      "type Program.Person\n"
      "  field 0 name\n"
      "  field 1 full age\n"
      "type Std.Std.List`1\n"
      "  field 0 items\n"
      "  field 1 count\n"
      "fn 0 main\n"
      "  let 0 who\n"));

  DebugNames names;
  REQUIRE(names.load(0, module.path(), kDigest) == DebugNamesStatus::Loaded);

  REQUIRE(names.field("Program.Person", 0) != nullptr);
  CHECK(*names.field("Program.Person", 0) == "name");
  // A TypeScript member may be named by any string.
  CHECK(*names.field("Program.Person", 1) == "full age");
  CHECK(names.field("Program.Person", 2) == nullptr);
  CHECK(names.field("Program.Missing", 0) == nullptr);

  // A stamped generic is named for the definition its fields were declared on.
  REQUIRE(names.field("Std.Std.List`1<i32>", 1) != nullptr);
  CHECK(*names.field("Std.Std.List`1<i32>", 1) == "count");
  CHECK(names.field("Std.Std.List`1<i32", 0) == nullptr);

  // The records do not disturb the locals beside them.
  REQUIRE(names.function(0, 0) != nullptr);
  CHECK(names.function(0, 0)->locals[0].name == "who");
}

// spec: CMP-DRIVER-005(12)
TEST_CASE("A sidecar says how the source writes types, members and functions") {
  const TemporaryModule module(sidecar(
      "type Program.Shape\n"
      "  field 0 size\n"
      "    present 2 4\n"
      "    type number | undefined\n"
      "  field 1 kind\n"
      "fn 3 load\n"
      "  span 10-90\n"
      "  adapter\n"
      "fn 4 <>closure4\n"
      "  name (anonymous)\n"
      "  span 20-30\n"
      "  arg 0 id\n"
      "    type string | number\n"
      "  let 1 other\n"));
  DebugNames names;
  REQUIRE(names.load(0, module.path(), kDigest) == DebugNamesStatus::Loaded);

  const auto* fields = names.fields("Program.Shape");
  REQUIRE(fields != nullptr);
  CHECK(fields->at(0).type == "number | undefined");
  REQUIRE(fields->at(0).presence);
  CHECK(fields->at(0).presence->first == 2);
  CHECK(fields->at(0).presence->second == 4);
  CHECK(!fields->at(1).presence);
  CHECK(fields->at(1).type.empty());

  const auto* load = names.function(0, 3);
  REQUIRE(load != nullptr);
  CHECK(load->isAdapter);
  CHECK(load->name.empty());
  REQUIRE(load->span);
  CHECK(load->span->first == 10);
  CHECK(load->span->second == 90);
  const auto* closure = names.function(0, 4);
  REQUIRE(closure != nullptr);
  CHECK(!closure->isAdapter);
  CHECK(closure->name == "(anonymous)");
  REQUIRE(closure->locals.size() == 2);
  CHECK(closure->locals[0].type == "string | number");
  CHECK(closure->locals[1].type.empty());
}

// spec: CMP-DRIVER-005(9), CMP-DRIVER-005(12)
TEST_CASE("A damaged sidecar is refused whole") {
  for (const auto* damaged : {"fn 0 main\n  let\n", "fn 0 main\n  let one second\n",
                              "fn 0 main\n  wat 2 third\n", "fn one\n", "type A\n  let 0 orphan\n",
                              "fn 0 main\n  let 0 value 8-4\n", "fn 0 main\n  let 0 value 8\n",
                              "fn 0 main\n  let 0.x value\n", "fn 0 main\n  field 0 value\n",
                              "type\n", "?\n", "fn 0 main\n    type number\n",
                              "fn 0 main\n  let 0 a\n    type\n", "fn 0 main\n  span 9-3\n",
                              "fn 0 main\n  span 9\n", "fn 0 main\n  name\n",
                              "fn 0 main\n  adapter yes\n", "type A\n  adapter\n",
                              "type A\n  field 0 a\n    present 1\n",
                              "type A\n  field 0 a\n    present 1 0\n",
                              "fn 0 main\n  let 0 a\n    present 1 1\n"}) {
    CAPTURE(damaged);
    const TemporaryModule module(sidecar(std::string("fn 7 good\n  let 0 kept\n") + damaged));
    DebugNames names;
    CHECK(names.load(0, module.path(), kDigest) == DebugNamesStatus::Unreadable);
    CHECK(names.empty());
  }
}

}  // namespace caldril::host
