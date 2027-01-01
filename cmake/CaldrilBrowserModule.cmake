# Shared by the in-tree browser build and the installed CaldrilHost SDK.
set(_rill_browser_compile_options -fwasm-exceptions -ffp-contract=off -fno-fast-math)

# Turn an executable into an ES module whose default export is the named factory.
# The target supplies main and any native services. Optional remaining arguments
# name extra C ABI verbs to export. Keep link options on the executable so
# callers can append their own Emscripten settings after these defaults.
function(rill_vm_browser_module target output_name export_name)
  target_link_libraries(${target} PRIVATE Caldril::rill_browser_host)
  set_target_properties(${target} PROPERTIES OUTPUT_NAME "${output_name}")
  set(exports "'_main','_malloc','_free','_rill_abi_version','_rill_has_feature','_rill_module_count','_rill_module_required_grant_count','_rill_module_required_grant'")
  foreach(verb IN LISTS ARGN)
    string(APPEND exports ",'_${verb}'")
  endforeach()
  target_link_options(${target} PRIVATE
    "-fwasm-exceptions"
    "-sMODULARIZE=1"
    "-sEXPORT_ES6=1"
    "-sEXPORT_NAME=${export_name}"
    # The page decides when the machine advances, so nothing runs on load and
    # the module stays alive between drives.
    "-sINVOKE_RUN=0"
    "-sEXIT_RUNTIME=0"
    "-sFORCE_FILESYSTEM=1"
    "-sALLOW_MEMORY_GROWTH=1"
    "-sWASM_BIGINT=1"
    "-sEXPORTED_FUNCTIONS=[${exports}]"
    "-sEXPORTED_RUNTIME_METHODS=['FS','ccall','cwrap','UTF8ToString','HEAPU8']"
    # The interpreter's frames are its own, but the loader and the verifier
    # both recurse over a module's types, and 64KB is not enough for either.
    "-sSTACK_SIZE=4MB")
endfunction()
