#include <doctest.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>

#include "tools/host/source_lines.h"

namespace caldril::host {

namespace {

// A document on disk, since the debugger reads sources through the file
// system the way it will for a real program.
class TemporaryDocument final {
public:
  explicit TemporaryDocument(std::string text, std::string name = "document.caldril") {
    static std::atomic<uint64_t> nextId{0};
    const auto id = nextId.fetch_add(1, std::memory_order_relaxed);
    directory = std::filesystem::temp_directory_path() /
                ("caldril-source-lines-" + std::to_string(id));
    std::filesystem::create_directories(directory);
    filePath = directory / name;
    std::ofstream output(filePath, std::ios::binary);
    output << text;
  }

  ~TemporaryDocument() {
    std::error_code error;
    std::filesystem::remove_all(directory, error);
  }

  std::string path() const { return filePath.string(); }
  std::string folder() const { return directory.string(); }

private:
  std::filesystem::path directory;
  std::filesystem::path filePath;
};

}  // namespace

// spec: VM-DIAG-009(4)
TEST_CASE("A byte offset resolves to the line and column an editor shows") {
  const TemporaryDocument document("fn main() -> i32 {\n  return 0;\n}\n");
  SourceDocuments documents;
  REQUIRE(documents.readable(document.path()));

  const auto first = documents.position(document.path(), 0);
  REQUIRE(first.has_value());
  CHECK(first->line == 1);
  CHECK(first->column == 1);

  // The `return` of the second line, which starts at byte 19.
  const auto second = documents.position(document.path(), 21);
  REQUIRE(second.has_value());
  CHECK(second->line == 2);
  CHECK(second->column == 3);

  const auto third = documents.position(document.path(), 31);
  REQUIRE(third.has_value());
  CHECK(third->line == 3);

  CHECK_FALSE(documents.position(document.path(), 9999).has_value());
}

TEST_CASE("Windows line endings count as one break") {
  const TemporaryDocument document("one\r\ntwo\r\nthree\r\n");
  SourceDocuments documents;
  CHECK(documents.lineCount(document.path()) == 3);

  const auto second = documents.position(document.path(), 5);
  REQUIRE(second.has_value());
  CHECK(second->line == 2);
  CHECK(second->column == 1);

  const auto text = documents.line(document.path(), 2);
  REQUIRE(text.has_value());
  CHECK(*text == "two");
}

TEST_CASE("A document without a trailing break still ends on its last line") {
  const TemporaryDocument document("first\nsecond");
  SourceDocuments documents;
  CHECK(documents.lineCount(document.path()) == 2);
  CHECK(documents.line(document.path(), 2) == "second");
  CHECK(documents.lineOffset(document.path(), 2) == 6);
  CHECK_FALSE(documents.line(document.path(), 3).has_value());
  CHECK_FALSE(documents.line(document.path(), 0).has_value());
}

TEST_CASE("A moved document is found through a search path") {
  const TemporaryDocument document("let value = 1;\n", "moved.caldril");
  SourceDocuments documents;
  // The path a program was compiled from, which no longer holds the file.
  const std::string compiled = "D:/nowhere/moved.caldril";
  CHECK_FALSE(documents.readable(compiled));

  SourceDocuments relocated;
  relocated.addSearchPath(document.folder());
  REQUIRE(relocated.readable(compiled));
  CHECK(relocated.line(compiled, 1) == "let value = 1;");
  const auto resolved = relocated.resolvedPath(compiled);
  REQUIRE(resolved.has_value());
  CHECK(*resolved != compiled);
}

TEST_CASE("A document that cannot be read reports nothing rather than guessing") {
  SourceDocuments documents;
  const std::string missing = "D:/nowhere/at/all.caldril";
  CHECK_FALSE(documents.readable(missing));
  CHECK_FALSE(documents.position(missing, 0).has_value());
  CHECK_FALSE(documents.line(missing, 1).has_value());
  CHECK_FALSE(documents.lineCount(missing).has_value());
  CHECK_FALSE(documents.lineOffset(missing, 1).has_value());
  CHECK_FALSE(documents.resolvedPath(missing).has_value());
}

}  // namespace caldril::host
