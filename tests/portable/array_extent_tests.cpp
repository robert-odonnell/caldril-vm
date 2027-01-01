#include <doctest.h>
#include "runtime/vm/memory/array_storage.h"
using namespace caldril::vm;
// spec: VM-LAYOUT-001(1)
TEST_CASE("array extents reject wasm32 overflow identically on every host") {
  CHECK_THROWS_AS(ArrayStorage(8, 536870913), TrapException);
  CHECK_THROWS_AS(ArrayStorage(0, 1), TrapException);
  CHECK_THROWS_AS(ArrayStorage(3, 1), TrapException);
  CHECK(ArrayStorage::checkedBytes(8, 268435455) == 2147483640);
  ArrayStorage small(8, 2);
  CHECK_THROWS_AS(small.resized(536870913), TrapException);
  CHECK(small.size() == 2);
}
