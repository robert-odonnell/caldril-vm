// Source Manager
//
// This file implements source file management, including:
// - Lazy loading of source files from disk
// - In-memory source blobs (e.g., REPL input)
// - Line number computation for error reporting
// - Source text views by span

#include "common/source/source_manager.h"

#include <cassert>
#include <fstream>
#include <iterator>

namespace caldril {

namespace {

// Compute line start positions for accurate line/column reporting
// Records the byte offset of the start of each line
void computeLineStarts(SourceCode& code) {
  code.lineStarts.clear();
  code.lineStarts.push_back(0);
  const auto textLen = code.text.size();
  for (std::size_t i = 0; i < textLen; ++i) {
    if (code.text[i] == '\n')
      code.lineStarts.push_back(static_cast<uint32_t>(i + 1));
  }
}

// Lazily load a source file from disk
// Only loads each file once, caching the result
void ensureLoaded(SourceManager* manager, SourceCode& code) {
  assert(manager);
  assert(manager->strings);
  if (code.loaded)
    return;

  assert(code.kind == SourceKind::File);
  const auto path = manager->strings->view(code.pathOrName);
  assert(!path.empty());

  const std::string pathStr{path};
  std::ifstream in(pathStr);
  if (!in) {
    code.text.clear();
    computeLineStarts(code);
    code.loaded = true;
    return;
  }
  code.text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  computeLineStarts(code);
  code.loaded = true;
}

} // namespace

// Register a source file by path (lazily loaded on first access)
SourceCodeId SourceManager::addFile(StringId pathSid) {
  SourceCode code{};
  code.kind = SourceKind::File;
  code.pathOrName = pathSid;
  code.loaded = false;
  return sources.add(std::move(code));
}

// Register an in-memory source blob (e.g., for REPL or eval)
SourceCodeId SourceManager::addBlob(StringId nameSid, std::string text) {
  SourceCode code{};
  code.kind = SourceKind::Blob;
  code.pathOrName = nameSid;
  code.loaded = true;
  code.text = std::move(text);
  computeLineStarts(code);
  return sources.add(std::move(code));
}

// Get the full source text for a source ID (triggers lazy load if needed)
std::string_view SourceManager::view(SourceCodeId id) const {
  auto& code = const_cast<SourceCode&>(sources[id]);
  if (code.kind == SourceKind::File && !code.loaded)
    ensureLoaded(const_cast<SourceManager*>(this), code);
  return code.text;
}

// Get the source text for a specific span
std::string_view SourceManager::view(SourceSpan sp) const {
  const auto text = view(sp.source);
  assert(sp.start <= sp.end);
  assert(sp.end <= text.size());
  return text.substr(sp.start, sp.end - sp.start);
}

// Invalidate a cached source file, forcing reload on next access
// Used for watch mode or when a file changes on disk
void SourceManager::invalidate(SourceCodeId id) {
  if (!id)
    return;
  auto& code = sources[id];
  if (code.kind != SourceKind::File)
    return;
  code.loaded = false;
  code.text.clear();
  code.lineStarts.clear();
}

} // namespace caldril
