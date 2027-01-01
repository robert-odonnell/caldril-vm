// Registers and locals for a frame a test builds by hand. The interpreter takes
// a frame's cells from its fiber's stack; these live as long as the program.
#pragma once

#include <algorithm>
#include <deque>
#include <utility>
#include <vector>

#include "runtime/vm/cell_stack.h"

namespace caldril::vm::test {

inline CellSpan cellsOf(std::vector<VmCell> values) {
  static std::deque<std::vector<VmCell>> kept;
  auto& cells = kept.emplace_back(std::move(values));
  return {cells.data(), cells.size()};
}

// `count` cells: those the frame had, then zeros.
inline void resizeCells(CellSpan& cells, std::size_t count) {
  std::vector<VmCell> values(cells.begin(), cells.end());
  values.resize(count);
  cells = cellsOf(std::move(values));
}

}  // namespace caldril::vm::test
