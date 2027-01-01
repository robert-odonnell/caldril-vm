#include <doctest.h>

#include <array>
#include <barrier>
#include <memory>
#include <string>
#include <thread>

#include "caldril/caldril_stdhost.h"
#include "stdhost/console.h"

namespace caldril::host {

// Closing input is what a front end does when it owns standard input itself —
// the debug adapter reads protocol frames from it. Without this, the console's
// reader thread would race that front end for the same handle and hand the
// program frames of protocol as though they were typed.

// spec: VM-DIAG-012(3)
TEST_CASE("A closed console reports end of input rather than waiting") {
  Console console;
  console.closeInput();

  CHECK(console.canRead());
  CHECK(console.tryReadChar() == -2);
}

// spec: VM-DIAG-012(3)
TEST_CASE("A line read on a closed console is answered, not left outstanding") {
  Console console;
  console.closeInput();

  bool delivered = false;
  std::string line = "untouched";
  console.readLine(
      [&](std::string text) {
        delivered = true;
        line = std::move(text);
      },
      [] { return false; });

  CHECK(delivered);
  CHECK(line.empty());
}

// spec: VM-DIAG-012(3)
TEST_CASE("A line already waiting is answered when input closes") {
  Console console;
  // Own input so stdin EOF cannot answer the waiter on a background thread
  // before closeInput does. The line must stay pending until we close it.
  console.takeInput();
  bool delivered = false;
  console.readLine([&](std::string) { delivered = true; }, [] { return false; });
  CHECK_FALSE(delivered);

  console.closeInput();
  CHECK(delivered);
}

TEST_CASE("Closing a console twice is harmless") {
  Console console;
  console.closeInput();
  console.closeInput();

  CHECK(console.tryReadChar() == -2);
}

// spec: HOST-NATIVE-003(4)
TEST_CASE("Separate machines register and release their own consoles concurrently") {
  constexpr int iterations = 100;
  std::barrier start(2);
  std::array<int, 2> successes{};
  const auto worker = [&](int& completed) {
    for (int iteration = 0; iteration < iterations; ++iteration) {
      start.arrive_and_wait();
      rill_machine* raw = nullptr;
      if (rill_machine_create(nullptr, &raw) != RILL_OK)
        continue;
      int releases = 0;
      {
        const std::unique_ptr<rill_machine, decltype(&rill_machine_destroy)> machine(raw, rill_machine_destroy);
        rill_stdhost_console_options options{};
        options.struct_size = sizeof(options);
        // CONTRACT-HOST-005, SERVICE-IO-001(1): the two callbacks share one release.
        if (iteration % 3 != 0)
          options.write = [](void*, const char*, size_t) {};
        if (iteration % 3 != 1)
          options.write_error = [](void*, const char*, size_t) {};
        else
          options.struct_size = offsetof(rill_stdhost_console_options, write_error);
        options.release = [](void* state) { ++*static_cast<int*>(state); };
        options.userdata = &releases;
        if (rill_stdhost_register_console(raw, &options) != RILL_OK ||
            rill_stdhost_console_take_input(raw) != RILL_OK ||
            rill_stdhost_console_push_input(raw, "a", 1, 1) != RILL_OK)
          continue;
      }
      if (releases == 1)
        ++completed;
    }
  };
  std::thread first(worker, std::ref(successes[0]));
  std::thread second(worker, std::ref(successes[1]));
  first.join();
  second.join();
  CHECK(successes[0] == iterations);
  CHECK(successes[1] == iterations);
}

}  // namespace caldril::host
