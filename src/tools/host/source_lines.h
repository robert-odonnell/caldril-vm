#pragma once

// Source documents, as a debugger reads them.
//
// The machine finds no files: a program's debug spans name a document path and
// a byte range within it (CONTRACT-HOST-ABI). A host that wants to show a line
// reads that document itself, which is what this does — lazily, once per path,
// and tolerating a document that has moved or been edited away.

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace caldril::host {

// One position in a document, counted from one the way an editor counts.
struct SourcePosition {
  uint32_t line = 1;
  uint32_t column = 1;
};

// The documents a debugged program was compiled from.
class SourceDocuments {
public:
  // Search these roots using the stored relative name, then its basename.
  void addSearchPath(std::string directory);

  // Whether the document behind a path could be read at all.
  bool readable(const std::string& path);

  // The position a byte offset falls on, or nothing when the document cannot
  // be read or the offset lies past its end.
  std::optional<SourcePosition> position(const std::string& path, uint32_t offset);

  // The byte offset a line starts at, or nothing when the document has no
  // such line.
  std::optional<uint32_t> lineOffset(const std::string& path, uint32_t line);

  // One line of a document, without its terminator.
  std::optional<std::string> line(const std::string& path, uint32_t lineNumber);

  // How many lines the document holds.
  std::optional<uint32_t> lineCount(const std::string& path);

  // The absolute path used by the editor. Resolve a relative source beside
  // its module first when the module path is available.
  std::optional<std::string> resolvedPath(const std::string& path,
                                          const std::string& modulePath = {});

private:
  struct Document {
    bool loaded = false;   // A read was attempted
    bool present = false;  // ... and it succeeded
    std::string resolvedPath;
    std::string text;
    std::vector<uint32_t> lineStarts;  // Byte offset of each line's first byte
  };

  // The document for a compiled-in path, read on first use.
  Document& document(const std::string& path, const std::string& modulePath = {});

  std::map<std::string, Document> documents;
  std::vector<std::string> searchPaths;
};

}  // namespace caldril::host
