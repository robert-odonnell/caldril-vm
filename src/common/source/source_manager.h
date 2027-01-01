#pragma once
#include <string>
#include <string_view>
#include <vector>
#include "common/base/arena.h"
#include "common/source/string_interner.h"

namespace caldril {

struct SourceCodeIdTag{};
using SourceCodeId = Id<SourceCodeIdTag>;

enum class SourceKind : uint8_t { File, Blob };

struct SourceCode {
  SourceKind kind{};
  StringId pathOrName{};

  // Lazy file loading model (shapes)
  mutable bool loaded = false;
  mutable std::string text;
  mutable std::vector<uint32_t> lineStarts;
};

struct SourceSpan {
  SourceCodeId source{};
  uint32_t start = 0;
  uint32_t end = 0;
};

struct SourceManager {
  ArenaT<SourceCode, SourceCodeId> sources;
  StringInterner* strings = nullptr;

  SourceCodeId addFile(StringId pathSid);
  SourceCodeId addBlob(StringId nameSid, std::string text);

  std::string_view view(SourceSpan sp) const;
  std::string_view view(SourceCodeId id) const;

  void invalidate(SourceCodeId id);
};

} // namespace caldril
