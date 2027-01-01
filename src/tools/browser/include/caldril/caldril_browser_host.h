/* The browser host (HOST-WASM-STEP), as a library a WebAssembly module links.
 *
 * caldril-vm.js is this host and nothing else. A module that also carries host
 * services written in C or C++ links the same host (the rill_browser_host
 * CMake target, built into a module by rill_vm_browser_module) and registers
 * those services here before a page opens a program. They reach the machine
 * through the Host ABI exactly as they would in a native host: the vtable and
 * contract of caldril/caldril_host.h, with nothing browser-specific in between.
 *
 * The page drives the module through the rill_browser_* verbs below, which
 * every such module exports to JavaScript; caldril-runtime.js calls them. */

#ifndef RILL_BROWSER_HOST_H
#define RILL_BROWSER_HOST_H

#include <stddef.h>
#include <stdint.h>

#include "caldril/caldril_native.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Register a host service implemented in this module, for every program the
 * page opens until rill_browser_close.
 *
 * Called before rill_browser_open, like rill_browser_declare_service. The
 * contract, its operations and the vtable are copied; userdata is kept.
 * Each rill_browser_open registers the service with the new machine through
 * rill_service_register_contract and, when granted_rights is not zero, grants
 * the root isolate those rights through rill_grant_root. Registration alone
 * grants nothing.
 *
 * on_request, on_cancel and on_discarded reach the service unchanged; a
 * service may complete a request inside on_request. The registration outlives
 * each machine: tearing a machine down does not call vtable->release, which
 * rill_browser_close calls once, after the last machine is gone.
 *
 * Refused (returns 1, with the reason in rill_browser_diagnostic) when a
 * machine is open, when kind is 0, when kind is already declared by the page
 * or registered here, when the vtable or contract is missing or incomplete,
 * or when granted_rights has a right outside contract->rights_domain.
 * Returns 0 on success. */
int rill_browser_add_native_service(uint8_t kind, const rill_service_contract* contract,
                                    const rill_service_vtable* vtable, void* userdata,
                                    uint32_t granted_rights);

/* Register a host native library implemented in this module,
 * for every program the page opens until rill_browser_close, and grant each
 * machine granted_rights of its domain. Called before rill_browser_open; the
 * library is copied except its userdata. Each open registers and grants it
 * before the entry is selected, so a program needing a native or a grant the
 * module does not provide is refused at open (rill_browser_diagnostic says
 * what is missing). A Host ABI 3.0 callback receives its rill_native_call as
 * a uint64_t value (WebAssembly i64, BigInt at a JavaScript export).
 * Returns 0 on success. */
int rill_browser_add_native_library(const struct rill_native_library* library,
                                    uint32_t granted_rights);

/* Run the exported function `name` at the next open instead of main (NULL or ""
 * for main). */
void rill_browser_set_entry(const char* name);
/* After a run, until the next open: the entry's typed result, as
 * rill_machine_result gives it (a native interface instance's library, host
 * id and interface witness, or a scalar's whole cell). 0 on success. The
 * witness is the closed machine's; a module resolves the witnesses it needs in
 * its library's bind callback. */
int rill_browser_exit_result(struct rill_exit_result* out);

/* Replace the text rill_browser_diagnostic returns, so a module's own
 * JavaScript-facing verbs can report a refusal the way the host's do. */
void rill_browser_set_diagnostic(const char* text);

/* The verbs the page calls (caldril-runtime.js). Exported to JavaScript by
 * every module built with rill_vm_browser_module.
 *
 * rill_browser_allow adds one `--allow` value, read with the command-line
 * hosts' grammar (SERVICE-IO-009, HOST-WASM-STEP), to what the next open grants; values
 * accumulate. rill_browser_open's `allow` is one more value, or empty. Both
 * return 2 for a value the grammar refuses (a usage error, found before the
 * module is read); open returns 1 for any other failure. */
int rill_browser_allow(const char* value);
int rill_browser_open(const char* module_path, const char* module_directory,
                      const char* allow);
/* As open, with a total in unsigned decimal text (Host ABI 3.2), or empty for unlimited. */
int rill_browser_open_counted(const char* module_path, const char* module_directory,
                              const char* allow, const char* limit);
typedef struct rill_browser_module_file {
  const char* label;
  const uint8_t* bytes;
  size_t len;
} rill_browser_module_file;
/* Open an entry and an ordered list of labelled RMOD byte buffers. The buffers
 * and labels are consumed during this call. Uses the same allow, limit and
 * status conventions as open_counted. No directory lookup is performed. */
int rill_browser_open_files(const rill_browser_module_file* entry,
                            const rill_browser_module_file* modules, size_t count,
                            const char* allow, const char* limit);
/* Borrow the open machine for Host ABI metadata queries. NULL if closed.
 * The pointer is valid until the next open or close. */
const rill_machine* rill_browser_current_machine(void);
int rill_browser_declare_service(uint32_t kind, uint32_t contract_id, uint32_t version,
                                 uint32_t rights_domain, const uint32_t* operations,
                                 uint32_t operation_count);
int rill_browser_grant_service(uint32_t kind, uint32_t rights);
int rill_browser_step(uint32_t budget);
int rill_browser_poll(void);
void rill_browser_take_output(void);
/* Enable trap records for the next open (CONTRACT-HOST-015). */
void rill_browser_enable_trap_stream(void);
/* The seed of the next open's random numbers, in two halves
 * (rill_machine_seed_random). A program opened without one traps where it
 * asks for a random number. */
void rill_browser_seed_random(uint32_t high, uint32_t low);

/* Fix the next open's wall clock to signed Unix milliseconds. Grants no rights. */
void rill_browser_fix_wall_ms(uint32_t high, uint32_t low);
/* Select the next chunk in write order: 1 stdout, 2 stderr, 3 trap record,
 * 0 if empty. Read output_data/output_length before the next take. */
int rill_browser_take_console_chunk(void);
const char* rill_browser_output_data(void);
size_t rill_browser_output_length(void);
int rill_browser_push_input(const char* bytes, int len);
int rill_browser_end_input(void);
double rill_browser_deadline_ms(void);
const char* rill_browser_instructions(void);
int rill_browser_exit_code(void);
/* Host ABI 3.1, feature "trap-details". */
const char* rill_browser_trap_details(void);
const char* rill_browser_report(void);
const char* rill_browser_diagnostic(void);
const char* rill_browser_load_details(void);
void rill_browser_request_shutdown(void);
void rill_browser_close(void);

#ifdef __cplusplus
}
#endif

#endif /* RILL_BROWSER_HOST_H */
