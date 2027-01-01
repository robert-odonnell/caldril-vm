cmake_minimum_required(VERSION 3.25)

project(caldril-vm VERSION 0.1.0 LANGUAGES C CXX)

# Another project may build the runtime as part of its own tree
# (add_subdirectory(<caldril-system>/vm caldril-vm EXCLUDE_FROM_ALL)) to link
# caldril_host and rill_stdhost, or rill_browser_host for a WebAssembly module.
# The tests are this project's, not the consumer's: registered from an
# excluded directory they would be executables the consumer's ctest runs and
# never built, so only a top-level build defines them.
if(PROJECT_IS_TOP_LEVEL)
  include(CTest)
  set(rill_vm_tests ${BUILD_TESTING})
else()
  set(rill_vm_tests OFF)
endif()

set(RILL_VM_RECORD_LIMIT "0" CACHE STRING "Experimental interpreter record byte cap per program (0 disables)")
if(RILL_VM_RECORD_LIMIT)
  if(NOT RILL_VM_RECORD_LIMIT MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "RILL_VM_RECORD_LIMIT must be a decimal byte count")
  endif()
  add_compile_definitions(RILL_VM_RECORD_LIMIT=${RILL_VM_RECORD_LIMIT})
endif()

option(RILL_VM_PROFILE_DISPATCH "Print per-thread dispatch counts and nanoseconds to stderr" OFF)
if(RILL_VM_PROFILE_DISPATCH)
  add_compile_definitions(RILL_VM_PROFILE_DISPATCH)
endif()

option(RILL_VM_WARNINGS_AS_ERRORS "Treat VM warnings as build errors" ON)
option(RILL_VM_BENCHMARK_NO_C0
  "Disable C0 accounting and execution limits for trusted native benchmarks only" OFF)
if(RILL_VM_BENCHMARK_NO_C0 AND EMSCRIPTEN)
  message(FATAL_ERROR "RILL_VM_BENCHMARK_NO_C0 is for native benchmarks only.")
endif()

# The sanitizer build (engineering/vm-loader-hardening.html; preset
# linux-gcc-asan): every target, the tests included, with AddressSanitizer and
# UndefinedBehaviorSanitizer, and no recovery, so the first report fails the
# test that made it. float-cast-overflow is not in GCC's `undefined` group; a
# float converted out of an integer's range is undefined behaviour and would
# differ between hosts, so it is named. libstdc++'s own assertions are on too
# (_GLIBCXX_ASSERTIONS): an index past a container's size but inside its
# capacity is not an AddressSanitizer report, and the runtime has no assert()
# of its own, so this is the build where such an index aborts (the nightly
# fuzz campaign, threat-model.md W3). The instrumentation changes no
# floating-point option below.
option(RILL_VM_SANITIZE
  "Build with AddressSanitizer and UndefinedBehaviorSanitizer (GCC or Clang)" OFF)
if(RILL_VM_SANITIZE)
  if(MSVC OR EMSCRIPTEN)
    message(FATAL_ERROR "RILL_VM_SANITIZE needs GCC or Clang on a native target.")
  endif()
  add_compile_options(
    -fsanitize=address,undefined,float-cast-overflow
    -fno-sanitize-recover=all
    -fno-omit-frame-pointer
    -D_GLIBCXX_ASSERTIONS)
  add_link_options(-fsanitize=address,undefined,float-cast-overflow)
endif()

# The tools find libcaldril_host.so beside themselves, as Windows finds
# caldril_host.dll, so a packaged bin directory can move (eng/build-linux.sh).
# The runtime's static libraries are linked into that shared object, so on
# ELF platforms they are position-independent code.
if(NOT EMSCRIPTEN AND NOT WIN32)
  set(CMAKE_POSITION_INDEPENDENT_CODE ON)
  # The build tree keeps every artifact of a configuration in one directory,
  # so the build tree's RPATH is the installed one: exactly $ORIGIN.
  set(CMAKE_BUILD_WITH_INSTALL_RPATH ON)
  set(CMAKE_INSTALL_RPATH "$ORIGIN")
endif()

# A browser page is one thread. WebAssembly can have more, but only behind
# SharedArrayBuffer and the cross-origin isolation headers that a page must be
# served with, so the browser build takes the single-threaded runtime instead
# and gives up isolates (ISO-EXEC-001) and overlapped file I/O for it.
option(RILL_VM_SINGLE_THREADED
  "Build a runtime that never starts a thread: no isolates, inline file I/O"
  ${EMSCRIPTEN})

if(EMSCRIPTEN)
  # The runtime both throws and catches: a failed isolate spawn and a host
  # exception inside a fiber are caught and turned into traps. Emscripten
  # compiles catch blocks away unless exceptions are asked for, which would
  # turn each of those into an abort, so they are on for every target here.
  include(cmake/CaldrilBrowserModule.cmake)
  add_compile_options(${_rill_browser_compile_options})
  add_link_options(-fwasm-exceptions)
endif()

# Floating point is IEEE 754 binary64 and binary32 with nothing fused and
# nothing reassociated, in every target here (INTRINSIC-CORE-008).
# A program must compute the same bits in the native VM and the browser VM, and
# the bundled f64 math gives identical results only while each
# operation rounds exactly once, as written. Contraction is the risk: a*b+c
# compiled to one fused multiply-add rounds once instead of twice.
#  - Visual C++: /fp:precise is the default, but it is named here so the
#    choice is visible. Since Visual Studio 2022 it does not contract unless
#    /fp:contract is also given; a configuration that inherits /fp:contract or
#    /fp:fast is refused below. x64 code uses SSE2 scalar arithmetic, so there
#    is no excess x87 precision either.
#  - Clang (Emscripten included) and GCC: -ffp-contract=off, because Clang's
#    default contracts within an expression and GCC's contracts across them
#    wherever the target has an FMA; -fno-fast-math names the IEEE default.
if(MSVC)
  set(rill_vm_flag_variables CMAKE_C_FLAGS CMAKE_CXX_FLAGS)
  foreach(configuration IN LISTS CMAKE_CONFIGURATION_TYPES CMAKE_BUILD_TYPE)
    string(TOUPPER "${configuration}" configuration)
    list(APPEND rill_vm_flag_variables CMAKE_C_FLAGS_${configuration} CMAKE_CXX_FLAGS_${configuration})
  endforeach()
  foreach(flags IN LISTS rill_vm_flag_variables)
    if("${${flags}}" MATCHES "[-/]fp:(fast|contract)")
      message(FATAL_ERROR "${flags} sets ${CMAKE_MATCH_0}; the VM requires /fp:precise.")
    endif()
  endforeach()
  add_compile_options(/fp:precise)
elseif(NOT EMSCRIPTEN)
  add_compile_options(-ffp-contract=off -fno-fast-math)
endif()

# Bundled fdlibm gives the VM identical f64 results on every host.
add_library(rill_ieee754 STATIC third_party/ieee754/ieee754.cc)
target_compile_features(rill_ieee754 PUBLIC cxx_std_20)
target_include_directories(rill_ieee754 PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party")

function(rill_vm_apply_threading target)
  if(RILL_VM_SINGLE_THREADED)
    target_compile_definitions(${target} PUBLIC RILL_VM_SINGLE_THREADED)
  endif()
endfunction()

function(rill_vm_enable_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE
      /W4
      /permissive-
      /FS
      /Zc:__cplusplus
      /utf-8
      # A Debug object file of the module reader or its tests holds more sections than the default allows.
      /bigobj
      # Vendored headers reached through a SYSTEM include directory must not be able to fail a
      # /WX build - their diagnostics are the upstream author's to fix, not ours. Without this,
      # /W4 applies to them too and any new toolset's warnings become our build errors.
      /external:W0
      $<$<BOOL:${RILL_VM_WARNINGS_AS_ERRORS}>:/WX>
    )
  else()
    target_compile_options(${target} PRIVATE
      -Wall
      -Wextra
      -Wpedantic
      $<$<BOOL:${RILL_VM_WARNINGS_AS_ERRORS}>:-Werror>
    )
  endif()
endfunction()

add_library(rill_vm STATIC
  src/common/source/source_manager.cpp
  src/common/source/string_interner.cpp
  src/runtime/vm/isolate/authority_table.cpp
  src/runtime/vm/services/world_service.cpp
  src/runtime/vm/isolate/budget.cpp
  src/runtime/vm/isolate/spawn_manifest.cpp
  src/runtime/vm/isolate/entry_validation.cpp
  src/runtime/vm/isolate/execution_context.cpp
  src/runtime/vm/isolate/error_propagation.cpp
  src/runtime/vm/isolate/bootstrap_transfer.cpp
  src/runtime/vm/isolate/isolate.cpp
  src/runtime/vm/isolate/port_ops.cpp
  src/runtime/vm/isolate/registry.cpp
  src/runtime/vm/memory/gc_heap.cpp
  src/runtime/vm/memory/memory_manager.cpp
  src/runtime/vm/error_codes.cpp
  src/runtime/vm/intrinsic_grants.cpp
  src/runtime/vm/bigint.cpp
  src/runtime/vm/intrinsics/bigint_intrinsics.cpp
  src/runtime/vm/intrinsics/byte_view_intrinsics.cpp
  src/runtime/vm/intrinsics/json_intrinsics.cpp
  src/runtime/vm/intrinsics/regex_intrinsics.cpp
  src/runtime/vm/regex.cpp
  src/runtime/vm/module_initialization.cpp
  src/runtime/vm/fiber_faults.cpp
  src/runtime/vm/interface_call_sites.cpp
  src/runtime/vm/closure_call_sites.cpp
  src/runtime/vm/register_moves.cpp
  src/runtime/vm/module_format.cpp
  src/runtime/vm/module_image.cpp
  src/runtime/vm/module_loader.cpp
  src/runtime/vm/natives/natives.cpp
  src/runtime/vm/runtime.cpp
  src/runtime/vm/scheduler_signal.cpp
  src/runtime/vm/shape_identity.cpp
  src/runtime/vm/shutdown.cpp
  src/runtime/vm/verifier.cpp
  src/runtime/vm/verifier_producers.cpp
  src/runtime/vm/vm_disasm.cpp
  src/runtime/vm/vm_exec.cpp
  src/runtime/vm/machine_image.cpp
  src/runtime/vm/image_fibers.cpp
  src/runtime/vm/image_heap.cpp
  src/runtime/vm/vm_exec_helpers.cpp
  src/runtime/vm/vm_fibers.cpp
  src/runtime/vm/vm_interpreter.cpp
  src/runtime/vm/vm_traps.cpp
  src/runtime/vm/vm_unwind.cpp
)

if(RILL_VM_BENCHMARK_NO_C0)
  target_compile_definitions(rill_vm PUBLIC RILL_VM_BENCHMARK_NO_C0)
endif()

target_compile_features(rill_vm PUBLIC cxx_std_20)

# A machine image can resume only on the build that wrote it. Hash source
# contents, including uncommitted edits, without embedding a build folder.
file(GLOB_RECURSE image_inputs CONFIGURE_DEPENDS RELATIVE "${CMAKE_CURRENT_SOURCE_DIR}"
  "src/runtime/*.cpp" "src/runtime/*.h" "src/runtime/*.inc" "src/common/*.h"
  "src/common/*.cpp" "src/host_abi/*.cpp" "src/host_abi/*.h" "include/caldril/*.h"
  "third_party/ieee754/*.cc" "third_party/ieee754/*.h")
set(image_manifest "${CMAKE_SYSTEM_NAME}/${CMAKE_SYSTEM_PROCESSOR}/${CMAKE_CXX_COMPILER_ID}/${CMAKE_CXX_COMPILER_VERSION}/${CMAKE_CXX_FLAGS}")
list(APPEND image_inputs "CMakeLists.txt")
string(APPEND image_manifest "/${CMAKE_CXX_FLAGS_RELEASE}/${CMAKE_CXX_FLAGS_DEBUG}/${CMAKE_CXX_FLAGS_RELWITHDEBINFO}/${CMAKE_CXX_FLAGS_MINSIZEREL}/${RILL_VM_BENCHMARK_NO_C0}/${RILL_VM_PROFILE_DISPATCH}/${RILL_VM_RECORD_LIMIT}")
foreach(source IN LISTS image_inputs)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/${source}")
  # A clean Git checkout can change line endings without changing the build.
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/${source}" source_text)
  string(REPLACE "\r\n" "\n" source_text "${source_text}")
  string(SHA256 source_digest "${source_text}")
  string(APPEND image_manifest "/${source}=${source_digest}")
endforeach()
unset(source_text)
string(SHA256 image_build "${image_manifest}")
set_property(SOURCE src/runtime/vm/machine_image.cpp APPEND PROPERTY COMPILE_DEFINITIONS
  "CALDRIL_IMAGE_BUILD=\"${image_build}-$<CONFIG>\"")
target_link_libraries(rill_vm PUBLIC rill_ieee754)
target_include_directories(rill_vm PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/include")
rill_vm_enable_warnings(rill_vm)
rill_vm_apply_threading(rill_vm)

if(MSVC)
  target_compile_definitions(rill_vm PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_library(rill_vm_tool_support STATIC src/tools/tool_support.cpp src/tools/module_search.cpp)
target_link_libraries(rill_vm_tool_support PUBLIC rill_vm)
target_compile_features(rill_vm_tool_support PUBLIC cxx_std_20)
rill_vm_enable_warnings(rill_vm_tool_support)

# The Host ABI (CONTRACT-HOST-ABI): a shared library exporting the C verbs of
# include/caldril/caldril_host.h. Hosts include only that header.
#
# WebAssembly has no dynamic linking to offer here: a page loads one module, so
# the ABI is linked into it and the library kind says so rather than letting
# CMake convert it and warn.
if(EMSCRIPTEN)
  add_library(caldril_host STATIC src/host_abi/caldril_host.cpp src/host_abi/caldril_native.cpp)
else()
  add_library(caldril_host SHARED src/host_abi/caldril_host.cpp src/host_abi/caldril_native.cpp)
endif()
target_link_libraries(caldril_host PRIVATE rill_vm_tool_support)
target_compile_definitions(caldril_host PRIVATE RILL_HOST_BUILD)
target_include_directories(caldril_host PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_compile_features(caldril_host PRIVATE cxx_std_20)
rill_vm_enable_warnings(caldril_host)
if(NOT EMSCRIPTEN AND NOT WIN32)
  # A DLL exports only what RILL_HOST_API marks; an ELF shared object exports
  # everything unless told otherwise, including the whole of the statically
  # linked runtime, whose symbols a host linking its own copy would then
  # interpose. Hide all of it, as Windows does, and refuse undefined symbols
  # at link time rather than at load time.
  set_target_properties(caldril_host PROPERTIES
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_options(caldril_host PRIVATE "LINKER:--exclude-libs,ALL" "LINKER:--no-undefined")
  endif()
endif()

# The standard world services: console, file system, clock
# and process arguments, for any host in any runtime to link rather than write
# again. It sees the machine only through the Host ABI, so it deliberately
# does not link rill_vm - a third party gets exactly what this build gets.
set(rill_stdhost_sources
  src/stdhost/allow.cpp
  src/stdhost/args.cpp
  src/stdhost/console.cpp
  src/stdhost/file_io_service.cpp
  src/stdhost/fs.cpp
  src/stdhost/host_call.cpp
  src/stdhost/host_services.cpp
  src/stdhost/caldril_stdhost.cpp
  src/stdhost/terminal.cpp
  src/stdhost/time.cpp
)
add_library(rill_stdhost STATIC ${rill_stdhost_sources})
target_link_libraries(rill_stdhost PUBLIC caldril_host)
target_include_directories(rill_stdhost PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(rill_stdhost PUBLIC cxx_std_20)
rill_vm_enable_warnings(rill_stdhost)
rill_vm_apply_threading(rill_stdhost)
if(MSVC)
  target_compile_definitions(rill_stdhost PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

# The command-line hosts' driver and debugger, built on the Host ABI and on
# the standard services above.
add_library(rill_cli_host STATIC
  src/tools/module_search.cpp
  src/tools/host/cli_host.cpp
  src/tools/host/dap.cpp
  src/tools/host/debug_names.cpp
  src/tools/host/debug_session.cpp
  src/tools/host/debug_typescript.cpp
  src/tools/host/typescript_values.cpp
  src/tools/host/debugger.cpp
  src/tools/host/json.cpp
  src/tools/host/protocol_pipe.cpp
  src/tools/host/source_lines.cpp
)
target_link_libraries(rill_cli_host PUBLIC rill_stdhost PRIVATE ${CMAKE_DL_LIBS})
target_include_directories(rill_cli_host PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_features(rill_cli_host PUBLIC cxx_std_20)
rill_vm_enable_warnings(rill_cli_host)
if(MSVC)
  target_compile_definitions(rill_cli_host PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(caldril-observe src/tools/observe/main.cpp src/tools/host/json.cpp)
target_link_libraries(caldril-observe PRIVATE rill_vm_tool_support)
target_compile_features(caldril-observe PRIVATE cxx_std_20)
rill_vm_enable_warnings(caldril-observe)
if(MSVC)
  target_sources(caldril-observe PRIVATE src/tools/host/utf8.manifest)
endif()
install(TARGETS caldril-observe RUNTIME DESTINATION bin)

add_executable(caldril-disassemble src/tools/caldril-disassemble/main.cpp)
target_link_libraries(caldril-disassemble PRIVATE rill_vm_tool_support)
target_compile_features(caldril-disassemble PRIVATE cxx_std_20)
rill_vm_enable_warnings(caldril-disassemble)

foreach(tool IN ITEMS caldril-run caldril-trace caldril-debug)
  add_executable(${tool} "src/tools/${tool}/main.cpp")
  if(MSVC)
    # The VM expects UTF-8 for both program arguments and module paths.
    target_sources(${tool} PRIVATE src/tools/host/utf8.manifest)
  endif()
  target_link_libraries(${tool} PRIVATE rill_cli_host)
  target_compile_features(${tool} PRIVATE cxx_std_20)
  rill_vm_enable_warnings(${tool})
endforeach()

# The CMake package of the host SDK carries the Host ABI version.
function(rill_vm_write_sdk_version)
  file(STRINGS include/caldril/caldril_host.h rill_abi_major REGEX "^#define RILL_ABI_VERSION_MAJOR ")
  file(STRINGS include/caldril/caldril_host.h rill_abi_minor REGEX "^#define RILL_ABI_VERSION_MINOR ")
  string(REGEX REPLACE "^.* ([0-9]+)u$" "\\1" rill_abi_major "${rill_abi_major}")
  string(REGEX REPLACE "^.* ([0-9]+)u$" "\\1" rill_abi_minor "${rill_abi_minor}")
  include(CMakePackageConfigHelpers)
  # The package config selects the correct binary architecture for the consumer.
  write_basic_package_version_file("${CMAKE_CURRENT_BINARY_DIR}/CaldrilHostConfigVersion.cmake"
    VERSION "${rill_abi_major}.${rill_abi_minor}" COMPATIBILITY SameMajorVersion ARCH_INDEPENDENT)
endfunction()

# The browser runtime (HOST-WASM-STEP): a host that drives the machine rather
# than being handed a thread, linked as an ES module a page imports. It sees
# the runtime only through the Host ABI and the standard services, so it links
# rill_stdhost rather than the command-line host.
#
# The host is an object library so that another module can link it with host
# services of its own written in C or C++ (caldril/caldril_browser_host.h). Its
# exports are EMSCRIPTEN_KEEPALIVE functions nothing else
# references, which a static library's member would lose at the link; an
# object library's objects always reach it.
if(EMSCRIPTEN)
  add_library(rill_browser_host OBJECT src/tools/browser/browser_host.cpp)
  add_library(Caldril::rill_browser_host ALIAS rill_browser_host)
  target_link_libraries(rill_browser_host PUBLIC rill_stdhost)
  target_include_directories(rill_browser_host PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src/tools/browser/include")
  target_compile_features(rill_browser_host PUBLIC cxx_std_20)
  target_compile_options(rill_browser_host INTERFACE ${_rill_browser_compile_options})
  rill_vm_enable_warnings(rill_browser_host)

  if(PROJECT_IS_TOP_LEVEL)
    # Install the object directly so its JS-facing exports always reach the linker.
    install(FILES "$<TARGET_OBJECTS:rill_browser_host>" DESTINATION lib/wasm
      RENAME rill_browser_host.o COMPONENT CaldrilBrowserSDK)
    install(TARGETS rill_stdhost caldril_host rill_vm_tool_support rill_vm rill_ieee754
      ARCHIVE DESTINATION lib/wasm COMPONENT CaldrilBrowserSDK)
    install(FILES src/tools/browser/include/caldril/caldril_browser_host.h
      DESTINATION include/caldril COMPONENT CaldrilBrowserSDK)

    rill_vm_write_sdk_version()
    install(FILES sdk/CaldrilHostConfig.cmake cmake/CaldrilBrowserModule.cmake
      "${CMAKE_CURRENT_BINARY_DIR}/CaldrilHostConfigVersion.cmake"
      DESTINATION lib/cmake/CaldrilHost COMPONENT CaldrilBrowserSDK)
  endif()

  add_executable(rill_vm_browser src/tools/browser/browser_main.cpp)
  rill_vm_browser_module(rill_vm_browser caldril-vm createRillVm
    rill_module_name rill_function_count rill_function_name rill_function_module_name
    rill_program_create rill_program_load_module rill_program_prepare
    rill_program_initialization rill_program_release rill_machine_create_from_program
    rill_program_providers rill_machine_providers
    rill_machine_create rill_machine_load_module rill_machine_select_entry rill_machine_destroy
    rill_stdhost_register_console rill_grant_root
    rill_machine_begin rill_machine_begin_with_step_limit rill_machine_step rill_machine_exit rill_machine_accounting
    rill_machine_set_trap_stream)
  rill_vm_enable_warnings(rill_vm_browser)
endif()

# The tests whose answers must not depend on the platform: the f64 math and
# number formatting against the recorded f64 math. They run in the
# native build under CTest, and in the WebAssembly build under Node, where
# eng/build-wasm.ps1 -Test builds and runs them; there the fixture is embedded
# in the module's file system.
if(rill_vm_tests OR (EMSCRIPTEN AND PROJECT_IS_TOP_LEVEL))
  if(NOT EMSCRIPTEN)
    add_executable(rill_generate_math_fixture tests/portable/generate_math_fixture.cpp)
    target_link_libraries(rill_generate_math_fixture PRIVATE rill_ieee754)
    target_include_directories(rill_generate_math_fixture PRIVATE src)
    rill_vm_enable_warnings(rill_generate_math_fixture)
  endif()
  set(rill_vm_f64_math_fixture "${CMAKE_CURRENT_SOURCE_DIR}/tests/portable/fixtures/f64-math.bin")
  add_executable(rill_vm_portable_tests
    src/host_abi/caldril_native.cpp
    tests/native/test_main.cpp
    tests/portable/unsigned_numeric_tests.cpp
    tests/portable/f64_math_tests.cpp
    tests/portable/hardening_tests.cpp
    tests/portable/absent_reference_tests.cpp
    tests/portable/array_extent_tests.cpp
    tests/portable/authority_tests.cpp
    tests/portable/loader_budget_tests.cpp
    tests/portable/resource_budget_tests.cpp
    tests/portable/native_receiver_tests.cpp
    tests/portable/code_point_tests.cpp
    tests/portable/utf16_text_tests.cpp
    tests/portable/string_parse_tests.cpp
    tests/portable/json_intrinsic_tests.cpp
    tests/portable/regex_tests.cpp
    tests/portable/bigint_tests.cpp
    tests/portable/byte_view_tests.cpp
    tests/portable/open_intrinsics_tests.cpp
    tests/portable/trap_raise_tests.cpp
    tests/portable/error_code_tests.cpp
    tests/portable/array_object_tests.cpp
    tests/portable/layout_access_tests.cpp
    tests/portable/heap_publication_tests.cpp
    tests/portable/check_ops_tests.cpp
    tests/portable/safety_revisit_tests.cpp
    tests/portable/generic_base_tests.cpp
    tests/portable/generics_completeness_tests.cpp
    tests/portable/interface_call_tests.cpp
    tests/portable/shape_identity_tests.cpp
    tests/portable/register_move_tests.cpp
    tests/portable/type_flow_tests.cpp
    tests/portable/stricter_checks_tests.cpp
    tests/portable/function_variance_tests.cpp
    tests/portable/task_fault_tests.cpp
    tests/portable/fiber_start_tests.cpp
    tests/portable/ready_queue_tests.cpp
    tests/portable/host_turn_tests.cpp
    tests/portable/async_scaling_tests.cpp
    tests/portable/reaction_forward_tests.cpp
    tests/portable/child_heap_quota_tests.cpp
    tests/portable/module_initialization_tests.cpp
    tests/portable/random_tests.cpp
    tests/portable/isolate_provenance_tests.cpp
    tests/support/bytecode_builder.cpp
  )
  if(RILL_VM_RECORD_LIMIT)
    target_sources(rill_vm_portable_tests PRIVATE tests/portable/interpreter_record_tests.cpp)
  endif()
  target_link_libraries(rill_vm_portable_tests PRIVATE rill_vm rill_ieee754)
  target_include_directories(rill_vm_portable_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/tests")
  target_include_directories(rill_vm_portable_tests SYSTEM PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/doctest"
  )
  target_compile_features(rill_vm_portable_tests PRIVATE cxx_std_20)
  # The tests compile caldril_native.cpp themselves, so its functions are not imports from caldril_host.dll.
  target_compile_definitions(rill_vm_portable_tests PRIVATE RILL_HOST_BUILD DOCTEST_CONFIG_USE_STD_HEADERS)
  rill_vm_enable_warnings(rill_vm_portable_tests)
  if(EMSCRIPTEN)
    # Node reads a .js file as the repository's package.json says, which is an
    # ES module; the test is a plain script, so it gets a directory of its own.
    set(rill_vm_portable_test_directory "${CMAKE_CURRENT_BINARY_DIR}/portable-tests")
    file(WRITE "${rill_vm_portable_test_directory}/package.json" "{ \"type\": \"commonjs\" }\n")
    set_target_properties(rill_vm_portable_tests PROPERTIES
      EXCLUDE_FROM_ALL TRUE
      RUNTIME_OUTPUT_DIRECTORY "${rill_vm_portable_test_directory}")
    target_compile_definitions(rill_vm_portable_tests PRIVATE
      RILL_F64_MATH_FIXTURE="/fixtures/f64-math.bin")
    # Regenerating the fixture must also refresh the embedded copy.
    set_property(TARGET rill_vm_portable_tests APPEND PROPERTY LINK_DEPENDS "${rill_vm_f64_math_fixture}")
    target_link_options(rill_vm_portable_tests PRIVATE
      "--embed-file=${rill_vm_f64_math_fixture}@/fixtures/f64-math.bin"
      "-sENVIRONMENT=node"
      "-sEXIT_RUNTIME=1"
      "-sALLOW_MEMORY_GROWTH=1"
      # The browser module's stack (rill_vm_browser_module): the loader
      # recurses over a module's types, as deep as its instantiation budget.
      "-sSTACK_SIZE=4MB")
  else()
    target_compile_definitions(rill_vm_portable_tests PRIVATE
      RILL_F64_MATH_FIXTURE="${rill_vm_f64_math_fixture}")
  endif()
  if(rill_vm_tests AND NOT EMSCRIPTEN)
    add_test(NAME portable-math COMMAND rill_vm_portable_tests)
  endif()
endif()

# Host ABI fault containment. It replaces the global allocation functions to
# inject allocation failure, so it is its own native executable.
if(rill_vm_tests AND NOT EMSCRIPTEN)
  add_executable(rill_vm_abi_fault_tests
    src/host_abi/caldril_host.cpp
    src/host_abi/caldril_native.cpp
    tests/native/test_main.cpp
    ${rill_stdhost_sources}
    tests/natives/abi_fault_tests.cpp
    tests/natives/host_absent_tests.cpp
    tests/support/bytecode_builder.cpp
  )
  # MSVC's debug iterator proxies allocate even in noexcept container
  # constructors. Keep those allocations out of the fault injector only.
  # All translation units in that executable must use the same STL ABI.
  if(MSVC)
    add_library(rill_fault_ieee754 STATIC EXCLUDE_FROM_ALL third_party/ieee754/ieee754.cc)
    target_compile_features(rill_fault_ieee754 PUBLIC cxx_std_20)
    target_include_directories(rill_fault_ieee754 PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/third_party")
    target_compile_definitions(rill_fault_ieee754 PRIVATE _ITERATOR_DEBUG_LEVEL=0)
    target_sources(rill_vm_abi_fault_tests PRIVATE
      "$<$<CONFIG:Debug>:$<TARGET_PROPERTY:rill_vm,SOURCES>>"
      "$<$<CONFIG:Debug>:$<TARGET_PROPERTY:rill_vm_tool_support,SOURCES>>")
    target_compile_definitions(rill_vm_abi_fault_tests PRIVATE
      "$<$<CONFIG:Debug>:_ITERATOR_DEBUG_LEVEL=0>"
      "$<$<CONFIG:Debug>:$<TARGET_PROPERTY:rill_vm,INTERFACE_COMPILE_DEFINITIONS>>")
    target_link_libraries(rill_vm_abi_fault_tests PRIVATE
      "$<$<CONFIG:Debug>:rill_fault_ieee754>" "$<$<NOT:$<CONFIG:Debug>>:rill_vm_tool_support>")
  else()
    target_link_libraries(rill_vm_abi_fault_tests PRIVATE rill_vm_tool_support)
  endif()
  target_compile_definitions(rill_vm_abi_fault_tests PRIVATE
    RILL_HOST_BUILD
    RILL_NATIVE_STRING_ARRAY_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/natives/native_string_array.rmod"
    RILL_NATIVE_STRING_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/natives/native_string_result.rmod")
  target_include_directories(rill_vm_abi_fault_tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/tests")
  target_include_directories(rill_vm_abi_fault_tests SYSTEM PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/doctest"
  )
  target_compile_features(rill_vm_abi_fault_tests PRIVATE cxx_std_20)
  rill_vm_enable_warnings(rill_vm_abi_fault_tests)
  rill_vm_apply_threading(rill_vm_abi_fault_tests)
  if(MSVC)
    target_compile_definitions(rill_vm_abi_fault_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    # Debug frames for the nested generic tests exceed the default 1 MiB stack.
    target_link_options(rill_vm_portable_tests PRIVATE /STACK:16777216)
  endif()
  add_test(NAME host-abi-faults COMMAND rill_vm_abi_fault_tests)

  # PackageViewTests drives the fixture with a caller compiled from TypeScript.
  add_executable(rill_package_native_probe
    tests/host/package_native_probe.cpp)
  target_link_libraries(rill_package_native_probe PRIVATE caldril_host)
  target_compile_features(rill_package_native_probe PRIVATE cxx_std_20)
endif()

# A module that carries a service of its own beside the browser host
# (rill_browser_add_native_service), as a consumer's would; the browser tests
# drive it under Node (components/caldril-vm/tests/browser/native-service-wasm.test.mjs).
if(EMSCRIPTEN AND PROJECT_IS_TOP_LEVEL)
  add_executable(rill_vm_native_service_test tests/browser/native_service_module.cpp)
  rill_vm_browser_module(rill_vm_native_service_test caldril-native-service-test
    createRillNativeServiceTest)
  rill_vm_enable_warnings(rill_vm_native_service_test)
  set_target_properties(rill_vm_native_service_test PROPERTIES EXCLUDE_FROM_ALL TRUE)
endif()

if(rill_vm_tests)
  add_executable(rill_vm_native_tests
    tests/native/test_main.cpp
    tests/native/cell_stack_tests.cpp
    tests/native/isolate_tests.cpp
    tests/native/module_format_tests.cpp
    tests/native/error_code_format_tests.cpp
    tests/native/declarations_format_tests.cpp
    tests/native/error_code_isolate_tests.cpp
    tests/native/machine_drive_tests.cpp
    tests/native/metering_tests.cpp
    tests/native/module_loader_tests.cpp
    tests/native/parse_float_tests.cpp
    tests/native/scheduler_tests.cpp
    tests/native/task_fault_scheduler_tests.cpp
    tests/native/entry_name_tests.cpp
    tests/native/vm_disasm_tests.cpp
    tests/native/vm_debug_tests.cpp
    tests/native/vm_exec_tests.cpp
    tests/native/vm_gc_tests.cpp
    tests/native/vm_verifier_tests.cpp
    tests/native/scheduler_index_tests.cpp
    tests/support/bytecode_builder.cpp
  )
  target_compile_definitions(rill_vm_native_tests PRIVATE
    RILL_SEVENTEEN_SECTION_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/native/fixtures/seventeen.rmod"
    RILL_UNITS_CONTRACT_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/native/fixtures/units-contract.rmod"
    RILL_FUZZ_SEEDS_DIRECTORY="${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/seeds")
  target_link_libraries(rill_vm_native_tests PRIVATE rill_vm rill_vm_tool_support)
  target_include_directories(rill_vm_native_tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
  )
  # doctest is vendored third-party source. MSVC 14.51 reports C5285 against its std::tuple
  # specialization, which /WX turned into a build failure of the whole test target; SYSTEM keeps
  # our own test sources at full /W4 /WX while silencing what we do not own.
  target_include_directories(rill_vm_native_tests SYSTEM PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/doctest"
  )
  target_compile_features(rill_vm_native_tests PRIVATE cxx_std_20)
  rill_vm_enable_warnings(rill_vm_native_tests)
  add_test(NAME native-runtime COMMAND rill_vm_native_tests)

  add_executable(rill_vm_smoke tests/runtime_smoke.cpp)
  target_link_libraries(rill_vm_smoke PRIVATE rill_vm)
  target_compile_features(rill_vm_smoke PRIVATE cxx_std_20)
  rill_vm_enable_warnings(rill_vm_smoke)
  add_test(NAME runtime-smoke COMMAND rill_vm_smoke)

  add_executable(rill_host_tests
    tests/native/test_main.cpp
    tests/host/allow_tests.cpp
    tests/host/console_tests.cpp
    tests/host/debug_names_tests.cpp
    tests/host/host_services_tests.cpp
    tests/host/module_file_tests.cpp
    tests/host/json_tests.cpp
    tests/host/source_lines_tests.cpp
  )
  target_compile_definitions(rill_host_tests PRIVATE
    RILL_MODULE_FILE_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/seeds")
  target_link_libraries(rill_host_tests PRIVATE rill_cli_host)
  target_include_directories(rill_host_tests SYSTEM PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/doctest"
  )
  target_compile_features(rill_host_tests PRIVATE cxx_std_20)
  rill_vm_enable_warnings(rill_host_tests)
  add_test(NAME host-services COMMAND rill_host_tests)

  if(WIN32)
    add_executable(rill_windows_console_test tests/host/windows_console_test.cpp)
    target_link_libraries(rill_windows_console_test PRIVATE rill_stdhost)
    rill_vm_enable_warnings(rill_windows_console_test)
    add_test(NAME host-windows-console COMMAND rill_windows_console_test)
  endif()

  # Host natives through the Host ABI.
  add_executable(rill_native_tests
    tests/native/test_main.cpp
    tests/natives/native_interface_tests.cpp
  )
  target_link_libraries(rill_native_tests PRIVATE caldril_host)
  target_include_directories(rill_native_tests SYSTEM PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/third_party/doctest"
  )
  # The fixture's SHA-256, taken here rather than by the test, so the digest
  # query (rill_module_digest_get) is checked against an independent hash.
  file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/tests/natives/natives.rmod" rill_natives_fixture_sha256)
  file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/tests/natives/Prelude.rmod" rill_natives_prelude_sha256)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/natives/natives.rmod"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests/natives/Prelude.rmod")
  target_compile_definitions(rill_native_tests PRIVATE
    RILL_NATIVES_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/natives/natives.rmod"
    RILL_CONTEXT_TOTAL_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/natives/metering_context_total.rmod"
    RILL_STEP_SHARES_FIXTURE="${CMAKE_CURRENT_SOURCE_DIR}/tests/natives/metering_share_boundaries.rmod"
    RILL_NATIVES_FIXTURE_SHA256="${rill_natives_fixture_sha256}"
    RILL_NATIVES_PRELUDE_SHA256="${rill_natives_prelude_sha256}")
  target_compile_features(rill_native_tests PRIVATE cxx_std_20)
  rill_vm_enable_warnings(rill_native_tests)
  add_test(NAME host-natives COMMAND rill_native_tests)

  # A C client of the Host ABI. Without arguments it checks the verbs that need
  # no program; HostAbiConformanceTests drives its program scenarios.
  # The stdhost scenario links rill_stdhost, which is C++; the client's own
  # sources stay C, and only the link step needs the C++ driver.
  add_executable(rill_host_conformance tests/abi/caldril_host_conformance.c)
  target_link_libraries(rill_host_conformance PRIVATE caldril_host rill_stdhost)
  set_target_properties(rill_host_conformance PROPERTIES LINKER_LANGUAGE CXX)
  if(MSVC)
    target_compile_definitions(rill_host_conformance PRIVATE _CRT_SECURE_NO_WARNINGS)
    target_compile_options(rill_host_conformance PRIVATE /W4 /utf-8
      $<$<BOOL:${RILL_VM_WARNINGS_AS_ERRORS}>:/WX>)
  else()
    # Its assertions name source files; without the checkout's path every worktree builds the same tool.
    target_compile_options(rill_host_conformance PRIVATE "-ffile-prefix-map=${CMAKE_CURRENT_SOURCE_DIR}/=" -Wall -Wextra -Wpedantic
      $<$<BOOL:${RILL_VM_WARNINGS_AS_ERRORS}>:-Werror>)
  endif()
  add_test(NAME host-abi-conformance COMMAND rill_host_conformance)

  # The module loader's mutation fuzzer (engineering/vm-loader-hardening.html):
  # seeded, deterministic, through the Host ABI. CTest runs a short pass over
  # the checked-in seeds (every byte of the smallest one swept, then the
  # generator's first mutants); `rl run vm.fuzz` runs longer ones, over more
  # seeds and under the sanitizer preset. Every case goes through the Host ABI;
  # the runtime's reader (rill_vm) is linked only so that the interpreter
  # mutator can read a seed's frame tables before it mutates its code.
  set(RILL_VM_FUZZ_SEED 1 CACHE STRING "The loader fuzzer's seed in the CTest run")
  set(RILL_VM_FUZZ_ITERATIONS 2000 CACHE STRING "Mutants the loader fuzzer generates in the CTest run")
  set(RILL_VM_FUZZ_SWEEP 1500 CACHE STRING "Seeds of at most this many bytes are swept byte by byte in the CTest run")
  add_executable(rill_vm_loader_fuzz tests/fuzz/loader_fuzz.cpp)
  target_link_libraries(rill_vm_loader_fuzz PRIVATE caldril_host rill_vm)
  target_include_directories(rill_vm_loader_fuzz PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
  target_compile_features(rill_vm_loader_fuzz PRIVATE cxx_std_20)
  rill_vm_enable_warnings(rill_vm_loader_fuzz)
  if(MSVC)
    # It writes a failing mutant with the C file functions from a signal handler.
    target_compile_definitions(rill_vm_loader_fuzz PRIVATE _CRT_SECURE_NO_WARNINGS)
  endif()
  add_test(NAME loader-fuzz
    COMMAND rill_vm_loader_fuzz
      --seeds "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/seeds"
      --seed ${RILL_VM_FUZZ_SEED}
      --iterations ${RILL_VM_FUZZ_ITERATIONS}
      --sweep ${RILL_VM_FUZZ_SWEEP}
      --output "${CMAKE_CURRENT_BINARY_DIR}/loader-fuzz")
  # The interpreter-directed mutator's short pass (threat-model.md, W3): code
  # mutants of the seeds and their programs that verify and run under a budget.
  # Beyond the judgement above, the pass fails when fewer than one case in ten
  # executes a changed instruction, so that the mutator cannot quietly stop
  # reaching the interpreter. `rl run vm.fuzz-campaign` runs it for longer.
  set(RILL_VM_INTERP_FUZZ_ITERATIONS 150 CACHE STRING "Mutants the interpreter-directed mutator runs in the CTest run")
  add_test(NAME interp-fuzz
    COMMAND rill_vm_loader_fuzz
      --mutator interp
      --seeds "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/seeds"
      --seeds "${CMAKE_CURRENT_SOURCE_DIR}/tests/fuzz/seeds/programs"
      --seed ${RILL_VM_FUZZ_SEED}
      --iterations ${RILL_VM_INTERP_FUZZ_ITERATIONS}
      --budget 20000
      --output "${CMAKE_CURRENT_BINARY_DIR}/interp-fuzz")
  add_test(NAME caldril-run-usage COMMAND caldril-run)
  set_tests_properties(caldril-run-usage PROPERTIES WILL_FAIL TRUE)
endif()

# The shared library sits beside the tools on every platform: a DLL is a
# RUNTIME artifact, a .so a LIBRARY one, and the tools' RPATH is $ORIGIN.
install(TARGETS caldril-disassemble caldril-run caldril-trace caldril-debug caldril_host
  RUNTIME DESTINATION bin LIBRARY DESTINATION bin)

# The host SDK for Visual C++: package.build installs this component into bin/sdk on Windows.
if(MSVC AND PROJECT_IS_TOP_LEVEL)
  rill_vm_write_sdk_version()
  install(TARGETS caldril_host rill_stdhost
    RUNTIME DESTINATION bin COMPONENT CaldrilHostSDK
    ARCHIVE DESTINATION lib COMPONENT CaldrilHostSDK)
  install(DIRECTORY include/caldril DESTINATION include COMPONENT CaldrilHostSDK FILES_MATCHING PATTERN "*.h")
  install(FILES sdk/CaldrilHostConfig.cmake "${CMAKE_CURRENT_BINARY_DIR}/CaldrilHostConfigVersion.cmake"
    DESTINATION lib/cmake/CaldrilHost COMPONENT CaldrilHostSDK)
endif()
