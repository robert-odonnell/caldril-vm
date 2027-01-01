#include <doctest.h>

#include <algorithm>
#include <vector>

#include "runtime/vm/cell_stack.h"

using namespace caldril::vm;

// spec: VM-EXEC-003(1)
TEST_CASE("a frame's cells keep their place and their values while deeper frames come and go") {
  CellStack stack;
  struct Frame { CellStack::Lease lease; VmCell* cells; std::size_t size; };
  std::vector<Frame> frames;
  const auto push = [&](std::size_t size) {
    auto lease = stack.take(size);
    auto* cells = lease.cells();
    std::fill_n(cells, size, static_cast<VmCell>(frames.size() + 1));
    frames.push_back({std::move(lease), cells, size});
  };
  const auto intact = [&] {
    for (std::size_t i = 0; i < frames.size(); ++i)
      if (std::count(frames[i].cells, frames[i].cells + frames[i].size, static_cast<VmCell>(i + 1)) !=
          static_cast<std::ptrdiff_t>(frames[i].size))
        return false;
    return true;
  };
  for (int round = 0; round < 3; ++round) {
    for (std::size_t i = 0; i < 400; ++i)
      push(i % 97 == 0 ? 6000 : i % 13);
    CHECK(intact());
    while (frames.size() > 150u * static_cast<std::size_t>(round))
      frames.pop_back();
    CHECK(intact());
  }
}

TEST_CASE("a cell stack reuses the cells of a frame that has gone, and gives deep storage back") {
  CellStack stack;
  VmCell* first = nullptr;
  {
    auto lease = stack.take(20);
    first = lease.cells();
  }
  CHECK(stack.take(20).cells() == first);

  auto base = stack.take(8);
  const auto shallow = stack.capacity();
  {
    std::vector<CellStack::Lease> deep;
    for (int i = 0; i < 1000; ++i)
      deep.push_back(stack.take(64));
    CHECK(stack.capacity() >= 64000);
    while (!deep.empty())
      deep.pop_back();
  }
  // At most one empty chunk stays, and only a small one.
  CHECK(stack.capacity() <= shallow + 512);
  { auto huge = stack.take(1000000); }
  CHECK(stack.capacity() <= shallow + 512);
  base = {};
  stack.clear();
  CHECK(stack.capacity() == 0);
}

TEST_CASE("frames that go together may give their cells back in any order") {
  CellStack stack;
  std::vector<CellStack::Lease> leases;
  for (int i = 0; i < 100; ++i)
    leases.push_back(stack.take(50));
  auto* second = leases[1].cells();
  // An unwind erases a run of frames from its lower end.
  for (std::size_t i = 1; i < leases.size(); ++i)
    leases[i] = {};
  auto next = stack.take(50);
  CHECK(next.cells() == second);
  auto* kept = leases[0].cells();
  std::fill_n(next.cells(), 50, 7);
  std::fill_n(kept, 50, 9);
  CHECK(std::count(next.cells(), next.cells() + 50, 7) == 50);
}
