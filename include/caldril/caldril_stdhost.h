/* Caldril standard world services (CONTRACT-SERVICE-004)
 *
 * The console, file system, clock, and process arguments this project
 * defines, implemented once over the Host ABI so that a host does not have to
 * implement all four again before it can print a line. `rill_stdhost` is a
 * static library beside `caldril_host`: it uses nothing of the machine that
 * caldril/caldril_host.h does not already offer, so linking it is a convenience a
 * host takes rather than a privilege it is granted.
 *
 * Opt in, service by service. There is one verb per service and no verb that
 * registers them all, because registering is how a host says what the
 * programs it runs can reach at all: a host with no business opening files
 * simply never calls the file-system verb, and a program that asks for one
 * traps instead of finding one.
 *
 * Registering is not granting. A registered service is still reachable only
 * by an isolate holding a grant for it, so a host that registers the file
 * system decides separately, through rill_grant_root, whether the program may
 * read, write, or neither.
 *
 * Nothing here sandboxes. The console is this process's standard streams, the
 * file system opens whatever paths this process can open, and the clock is
 * the system's; the grant is the only gate, and a host that needs a narrower
 * one writes its own service instead of taking this one.
 *
 * Each verb registers before the run and returns what rill_service_register
 * returns: RILL_E_STATE when that kind is already registered or the machine
 * has left the setup phase, RILL_E_INVALID_ARGUMENT for a null machine or an
 * options struct whose struct_size this library does not recognise. What a
 * service allocates -- the console's reader thread, the file worker -- it
 * owns; rill_machine_destroy releases it.
 *
 * Threading matches the ABI: a service answers on the thread that asked,
 * except that file operations run on one ordered worker thread, and a line
 * read is answered when a line arrives rather than by waiting for one.
 */

#ifndef RILL_STDHOST_H
#define RILL_STDHOST_H

#include <stddef.h>
#include <stdint.h>

#include "caldril/caldril_host.h"

#ifdef __cplusplus
extern "C" {
#endif

/* How the console meets the process around it. A NULL options pointer, or a
 * zeroed struct with its struct_size set, means this process's standard
 * output and standard input as they are. */
typedef struct rill_stdhost_console_options {
  uint32_t struct_size; /* sizeof(rill_stdhost_console_options) */

  /* Where the program's output goes instead of standard output. A host that
   * owns standard output itself -- one speaking a protocol over it, or one
   * with a window to draw in -- takes the bytes here. They are not
   * terminated, and the call may come from any isolate thread, but never from
   * two at once. */
  void (*write)(void* userdata, const char* bytes, size_t len);

  /* Called once, after the console has written its last byte, so that
   * userdata can be freed. */
  void (*release)(void* userdata);

  void* userdata;

  /* Non-zero: the program reads end of input at once instead of this
   * process's standard input. A host that reads standard input for its own
   * purposes must set this, because the console's reader thread would
   * otherwise race it for the same handle and consume what was meant for the
   * host. */
  int32_t close_standard_input;

  /* Non-zero: if standard input is a terminal, put it into
   * character-at-a-time mode without echo, restored when the process exits.
   * console.canRead and console.tryReadChar see nothing until Enter
   * otherwise, because it is the terminal and not this library that holds the
   * line. It changes the mode of the whole process's terminal, which is why a
   * host asks for it rather than getting it with the console. */
  int32_t raw_terminal;

  /* SERVICE-IO-001(1): optional standard-error sink, with the same userdata,
   * serialization and release as write. NULL selects process stderr. */
  void (*write_error)(void* userdata, const char* bytes, size_t len);
} rill_stdhost_console_options;

/* RILL_SERVICE_CONSOLE: write, writeLine, writeByte, readLine, canRead,
 * tryReadChar, writeErrorLine. Writes need RILL_RIGHT_WRITE and reads RILL_RIGHT_READ.
 * options may be NULL. */
rill_status rill_stdhost_register_console(rill_machine* machine,
                                          const rill_stdhost_console_options* options);

/* Take the console's input over: the program reads what this host hands it
 * through rill_stdhost_console_push_input rather than this process's standard
 * input, and a read finds nothing yet rather than end of input until the host
 * says there is no more.
 *
 * This is the other answer to the problem close_standard_input solves. A host
 * that has standard input and wants it for itself closes the console's;
 * a host that has no standard input at all but does have input to give -- a
 * browser page with a text box -- takes it over instead, because a closed
 * input is at its end for good and cannot be reopened.
 *
 * Call it after registering the console and before the program's first read.
 * It reports RILL_E_STATE when the machine has no standard console. */
rill_status rill_stdhost_console_take_input(rill_machine* machine);

/* Hand the console input bytes, as its reader would have read them from
 * standard input, and say with end_of_input whether that is the last of them.
 * Bytes are copied before the call returns. Taking input over is implied, so
 * a host that only ever pushes need not ask first.
 *
 * A line is bytes ending in a newline, which is what console.readLine waits
 * for and what console.tryReadChar spells out a byte at a time; a host
 * handing over what someone typed sends the newline too, or nothing will read
 * as a line.
 * len may be 0, and bytes may then be NULL, which is how a host says only
 * that the input has ended. It reports RILL_E_STATE when the machine has no
 * standard console. */
rill_status rill_stdhost_console_push_input(rill_machine* machine, const void* bytes,
                                            size_t len, int32_t end_of_input);

/* RILL_SERVICE_FS: open, close, read, write, seek, on the paths this process
 * can reach. Opening for reading needs RILL_RIGHT_READ and opening for
 * writing RILL_RIGHT_WRITE. A handle belongs to the isolate that opened it;
 * another isolate presenting it is told the handle is invalid, so a handle is
 * not a way to pass authority a grant did not give. */
rill_status rill_stdhost_register_file_system(rill_machine* machine);

/* RILL_SERVICE_CLOCK: nowMs, a monotonic count of milliseconds whose zero
 * means nothing in particular, and wallMs, UTC milliseconds since 1970.
 * Both need RILL_RIGHT_INVOKE. */
rill_status rill_stdhost_register_clock(rill_machine* machine);

/* Register the same service with a fixed wall time. Elapsed time still runs. */
rill_status rill_stdhost_register_fixed_clock(rill_machine* machine, int64_t wall_ms);

/* RILL_SERVICE_ARGS: count and get. Needs RILL_RIGHT_INVOKE.
 *
 * The arguments are passed in rather than read from the process, because
 * which of a host's own arguments belong to the program is the host's to
 * decide: caldril-run passes what follows the module path, and a host that embeds
 * Caldril inside a larger program has no command line worth handing on. The
 * strings are copied before the call returns; count may be 0, and args may
 * then be NULL. */
rill_status rill_stdhost_register_args(rill_machine* machine, int32_t count,
                                       const char* const* args);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* RILL_STDHOST_H */
