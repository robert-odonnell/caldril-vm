# The Linux package build lays out the Caldril host SDK in bin/sdk:
#
#   include/caldril/          Host ABI, standard service and browser host headers
#   lib/libcaldril_host.so    Linux Host ABI shared library
#   lib/librill_stdhost.a  Linux standard world services
#   lib/wasm/              Emscripten archives and browser host object
#   lib/cmake/CaldrilHost/    CMake package, versioned by the Host ABI
#   caldril-sdk.json          Build provenance and file list
#
# A host builds against the SDK without the VM's sources:
#
#   find_package(CaldrilHost CONFIG REQUIRED)
#   # Configure with -DCaldrilHost_DIR=<sdk>/lib/cmake/CaldrilHost.
#
# On Linux, link Caldril::rill_stdhost or Caldril::caldril_host. The shared library is
# found beside the executable ($ORIGIN) or on the loader path.
# With Emscripten, call rill_vm_browser_module(my_host output-name factoryName)
# on your executable. Optional arguments export additional C verbs to JS.
# The Emscripten SDK is produced by package.build on Linux only.
#
# The targets carry the compiler options hosts need to match the VM, including
# the floating-point rules (-ffp-contract=off -fno-fast-math).

if(EMSCRIPTEN)
  get_filename_component(_rill_sdk_root "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
  set(_rill_wasm_dir "${_rill_sdk_root}/lib/wasm")
  if(NOT EXISTS "${_rill_wasm_dir}/rill_browser_host.o")
    set(CaldrilHost_FOUND FALSE)
    set(CaldrilHost_NOT_FOUND_MESSAGE
      "the Emscripten SDK is missing from ${_rill_sdk_root}; run package.build on Linux")
    return()
  endif()

  include("${CMAKE_CURRENT_LIST_DIR}/CaldrilBrowserModule.cmake")
  if(NOT TARGET Caldril::rill_browser_host)
    foreach(library IN ITEMS rill_ieee754 rill_vm rill_vm_tool_support caldril_host rill_stdhost)
      add_library(Caldril::${library} STATIC IMPORTED)
      set_target_properties(Caldril::${library} PROPERTIES
        IMPORTED_LOCATION "${_rill_wasm_dir}/lib${library}.a"
        IMPORTED_LINK_INTERFACE_LANGUAGES CXX)
    endforeach()
    target_link_libraries(Caldril::rill_vm INTERFACE Caldril::rill_ieee754)
    target_link_libraries(Caldril::rill_vm_tool_support INTERFACE Caldril::rill_vm)
    target_link_libraries(Caldril::caldril_host INTERFACE Caldril::rill_vm_tool_support)
    target_link_libraries(Caldril::rill_stdhost INTERFACE Caldril::caldril_host)

    add_library(Caldril::rill_browser_host OBJECT IMPORTED)
    set_target_properties(Caldril::rill_browser_host PROPERTIES
      IMPORTED_OBJECTS "${_rill_wasm_dir}/rill_browser_host.o"
      INTERFACE_INCLUDE_DIRECTORIES "${_rill_sdk_root}/include"
      INTERFACE_COMPILE_FEATURES cxx_std_20
      INTERFACE_COMPILE_OPTIONS "${_rill_browser_compile_options}"
      INTERFACE_LINK_LIBRARIES Caldril::rill_stdhost)
  endif()

  set(CaldrilHost_INCLUDE_DIR "${_rill_sdk_root}/include")
  unset(_rill_browser_compile_options)
  unset(_rill_wasm_dir)
  unset(_rill_sdk_root)
  return()
endif()

include_guard(GLOBAL)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(CaldrilHost_FOUND FALSE)
  set(CaldrilHost_NOT_FOUND_MESSAGE "the Caldril host SDK in ${CMAKE_CURRENT_LIST_DIR} supports Linux and Emscripten; both SDK variants are packaged on Linux")
  return()
endif()

include(CMakeFindDependencyMacro)
find_dependency(Threads)

get_filename_component(_rill_sdk_root "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)

if(NOT TARGET Caldril::caldril_host)
  add_library(Caldril::caldril_host SHARED IMPORTED)
  set_target_properties(Caldril::caldril_host PROPERTIES
    IMPORTED_LOCATION "${_rill_sdk_root}/lib/libcaldril_host.so"
    IMPORTED_SONAME "libcaldril_host.so"
    INTERFACE_INCLUDE_DIRECTORIES "${_rill_sdk_root}/include"
    INTERFACE_COMPILE_FEATURES "cxx_std_20"
    INTERFACE_COMPILE_OPTIONS "-ffp-contract=off;-fno-fast-math")

  add_library(Caldril::rill_stdhost STATIC IMPORTED)
  set_target_properties(Caldril::rill_stdhost PROPERTIES
    IMPORTED_LOCATION "${_rill_sdk_root}/lib/librill_stdhost.a"
    IMPORTED_LINK_INTERFACE_LANGUAGES "CXX"
    INTERFACE_LINK_LIBRARIES "Caldril::caldril_host;Threads::Threads")
endif()

set(CaldrilHost_INCLUDE_DIR "${_rill_sdk_root}/include")
unset(_rill_sdk_root)
