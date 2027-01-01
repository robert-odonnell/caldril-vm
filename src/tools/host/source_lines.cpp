#include "tools/host/source_lines.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace caldril::host {

namespace {

// A document's line table: the byte offset every line starts at. Both line
// endings count as one break, and a trailing break does not open a line.
std::vector<uint32_t> indexLines(const std::string& text) {
  std::vector<uint32_t> starts{0};
  for (std::size_t index = 0; index < text.size(); ++index) {
    if (text[index] == '\r' && index + 1 < text.size() && text[index + 1] == '\n')
      ++index;
    else if (text[index] != '\n' && text[index] != '\r')
      continue;
    if (index + 1 < text.size())
      starts.push_back(static_cast<uint32_t>(index + 1));
  }
  return starts;
}

}  // namespace

void SourceDocuments::addSearchPath(std::string directory) {
  searchPaths.push_back(std::move(directory));
}

SourceDocuments::Document& SourceDocuments::document(const std::string& path,
                                                      const std::string& modulePath) {
  const std::filesystem::path stored(path);
  const auto adjacent = std::filesystem::path(modulePath).parent_path() / stored;
  auto& entry = documents[adjacent.string()];
  if (entry.loaded)
    return entry;
  entry.loaded = true;

  // A standalone basename has no project directory in the stored name.
  // Prefer an explicit source root to an incidental match beside the module.
  const bool basename = stored.is_relative() && !stored.has_parent_path();
  std::vector<std::filesystem::path> candidates;
  if (basename) {
    for (const auto& directory : searchPaths)
      candidates.push_back(std::filesystem::path(directory) / stored);
  }
  candidates.push_back(adjacent);
  if (stored != adjacent)
    candidates.push_back(stored);
  if (!basename) {
    for (const auto& directory : searchPaths) {
      if (stored.is_relative())
        candidates.push_back(std::filesystem::path(directory) / stored);
      candidates.push_back(std::filesystem::path(directory) / stored.filename());
    }
  }

  for (const auto& candidate : candidates) {
    std::ifstream input(candidate, std::ios::binary);
    if (!input)
      continue;
    std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
    if (input.bad())
      continue;
    entry.present = true;
    entry.resolvedPath = std::filesystem::absolute(candidate).lexically_normal().string();
    entry.text = std::move(text);
    entry.lineStarts = indexLines(entry.text);
    break;
  }
  return entry;
}

bool SourceDocuments::readable(const std::string& path) { return document(path).present; }

std::optional<SourcePosition> SourceDocuments::position(const std::string& path,
                                                        uint32_t offset) {
  const auto& entry = document(path);
  if (!entry.present || offset > entry.text.size())
    return std::nullopt;
  // The line whose start is the last one at or before the offset.
  const auto above =
      std::upper_bound(entry.lineStarts.begin(), entry.lineStarts.end(), offset);
  const auto index = static_cast<uint32_t>(above - entry.lineStarts.begin());
  SourcePosition position;
  position.line = index;
  position.column = offset - entry.lineStarts[index - 1] + 1;
  return position;
}

std::optional<uint32_t> SourceDocuments::lineOffset(const std::string& path, uint32_t line) {
  const auto& entry = document(path);
  if (!entry.present || line == 0 || line > entry.lineStarts.size())
    return std::nullopt;
  return entry.lineStarts[line - 1];
}

std::optional<std::string> SourceDocuments::line(const std::string& path,
                                                 uint32_t lineNumber) {
  const auto& entry = document(path);
  if (!entry.present || lineNumber == 0 || lineNumber > entry.lineStarts.size())
    return std::nullopt;
  const auto start = entry.lineStarts[lineNumber - 1];
  const auto end = lineNumber < entry.lineStarts.size() ? entry.lineStarts[lineNumber]
                                                        : entry.text.size();
  auto text = entry.text.substr(start, end - start);
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
    text.pop_back();
  return text;
}

std::optional<uint32_t> SourceDocuments::lineCount(const std::string& path) {
  const auto& entry = document(path);
  if (!entry.present)
    return std::nullopt;
  return static_cast<uint32_t>(entry.lineStarts.size());
}

std::optional<std::string> SourceDocuments::resolvedPath(const std::string& path,
                                                         const std::string& modulePath) {
  const auto& entry = document(path, modulePath);
  if (!entry.present)
    return std::nullopt;
  return entry.resolvedPath;
}

}  // namespace caldril::host
