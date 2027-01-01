// Linux allocation-failure probe for the W3 exception audit.
// spec: CONTRACT-HOST-012(1), CONTRACT-HOST-012(2)
#include "caldril/caldril_host.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <exception>
#include <fstream>
#include <iterator>
#include <new>
#include <string>
#include <typeinfo>
#include <vector>

namespace {
unsigned failOnAllocation;
unsigned allocationsAfterExhaustion;
bool preparing;
bool exhausted;
} // namespace

extern "C" [[noreturn]] void __cxa_throw(void* object, void* type, void (*destroy)(void*)) {
  using Throw = void (*)(void*, void*, void (*)(void*));
  static const auto original = reinterpret_cast<Throw>(dlsym(RTLD_NEXT, "__cxa_throw"));
  if (preparing && std::strstr(static_cast<const std::type_info*>(type)->name(),
                              "PreparationWorkExhausted"))
    exhausted = true;
  original(object, type, destroy);
  std::abort();
}

void* operator new(std::size_t bytes) {
  if (exhausted && ++allocationsAfterExhaustion == failOnAllocation) {
    std::fprintf(stderr, "Failing allocation %u of %zu bytes after work exhaustion\n",
                 allocationsAfterExhaustion, bytes);
    throw std::bad_alloc{};
  }
  if (void* memory = std::malloc(bytes == 0 ? 1 : bytes))
    return memory;
  throw std::bad_alloc{};
}

void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }

int main(int argc, char** argv) {
  if (argc != 3) {
    std::fputs("Usage: preparation_failure_probe <allocation ordinal, 0 to count> <linked module>\n",
               stderr);
    return 2;
  }
  failOnAllocation = static_cast<unsigned>(std::strtoul(argv[1], nullptr, 10));
  std::set_terminate([] {
    std::fputs("Termination during preparation cleanup\n", stderr);
    std::_Exit(3);
  });

  // Collect on every allocation so the initializer exceeds the probe's work limit.
  rill_machine_options options{sizeof(options), 1};
  rill_program* program = nullptr;
  assert(rill_program_create(&options, &program) == RILL_OK);
  {
    std::ifstream input(argv[2], std::ios::binary);
    assert(input);
    const std::vector<uint8_t> bytes(std::istreambuf_iterator<char>(input), {});
    assert(rill_program_load_module(program, bytes.data(), bytes.size()) == RILL_OK);
  }

  preparing = true;
  const auto status = rill_program_prepare(program, "preparation_work.ts.result");
  preparing = false;
  const bool hitWorkLimit = exhausted;
  exhausted = false;

  rill_program_init_mode mode = RILL_PROGRAM_INIT_NONE;
  uint64_t units = 0;
  const auto modeStatus = rill_program_initialization(program, &mode, &units);
  char diagnostic[256]{};
  std::size_t length = 0;
  const auto diagnosticStatus = rill_program_diagnostic(program, diagnostic, sizeof(diagnostic), &length);
  std::printf("prepare=%d mode=%d units=%llu post-exhaustion allocations=%u diagnostic=%s\n",
              status, mode, static_cast<unsigned long long>(units), allocationsAfterExhaustion, diagnostic);
  rill_program_release(program);
  return hitWorkLimit && status == RILL_OK && modeStatus == RILL_OK &&
      mode == RILL_PROGRAM_INIT_FRESH && units == 0 && diagnosticStatus == RILL_OK &&
      std::strstr(diagnostic, "preparation work allowance of 1048576 units") ? 0 : 1;
}
