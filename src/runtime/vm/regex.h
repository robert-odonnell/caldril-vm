#pragma once

#include "runtime/vm/memory/allocation_budget.h"
#include "runtime/vm/utf16_text.h"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace caldril::vm::regex {

enum class Error : uint32_t {
  None, Syntax, Flag, Backreference, Property = 5, Limit, Unicode
};

enum class Mode : int32_t { First, All, Split, FirstWhole, AllWhole };

// What a pattern is read by. CodePoints is INTRINSIC-012. Units is INTRINSIC-014: ECMAScript's own syntax, its case folding, and
// positions in UTF-16 units; without the flag u the pattern takes half of a pair as one character.
enum class Reading : uint8_t { CodePoints, Units };

struct Diagnostic {
  Error code = Error::None;
  uint32_t position = 0;
};

struct Program;

struct Compiled {
  Diagnostic error;
  std::shared_ptr<const Program> program;
  uint64_t work = 0;
};

struct Cache {
  Compiled get(std::string_view pattern, std::string_view flags,
               const std::shared_ptr<AllocationBudget>& budget, Reading reading = Reading::CodePoints);
private:
  struct Entry {
    std::string pattern, flags;
    Reading reading = Reading::CodePoints;
    Compiled compiled;
  };
  std::array<Entry, 4> entries_{};
  std::size_t next_ = 0;
};

// The charge is retained until the returned spans are copied to guest storage.
struct Matches {
  std::shared_ptr<MemoryCharge> charge;
  std::vector<int32_t> cells;
};

Compiled compile(std::string_view pattern, std::string_view flags, Reading reading = Reading::CodePoints);
Matches match(const Program&, std::string_view text, int32_t start, Mode mode,
              const std::shared_ptr<AllocationBudget>& budget);

// The same for a program of Reading::Units: the start, the index and every position are in units.
Matches matchUnits(const Program&, const utf16::Text& text, int32_t start, Mode mode,
                   const std::shared_ptr<AllocationBudget>& budget);

} // namespace caldril::vm::regex
