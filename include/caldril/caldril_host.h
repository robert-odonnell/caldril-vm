/* Caldril Host ABI (CONTRACT-HOST-ABI, CONTRACT-NATIVE-RUN)
 *
 * The C boundary through which a native process embeds the Caldril machine. A
 * host creates a machine, loads verified modules, registers world services,
 * binds the root isolate's grants and budget, selects an entry, and runs it.
 * Only POD structs, opaque handles, and callbacks with userdata cross this
 * boundary: no C++ type, exception, VM pointer, or heap reference does.
 *
 * Status. Every verb that can fail returns rill_status. Load, link, and
 * verification failures leave a message in rill_machine_diagnostic.
 *
 * Strings out. Functions that produce text take (buf, cap, len): the full
 * length (without the terminator) is stored in *len, and the text is copied
 * with a terminator when cap > *len; otherwise RILL_E_BUFFER_TOO_SMALL is
 * returned and buf is left untouched. buf may be NULL when cap is 0.
 *
 * Bytes in. Every byte buffer the host passes is copied before the call
 * returns.
 *
 * Threading. A machine is driven by one thread. While rill_machine_run is in
 * progress, other threads may call only rill_machine_request_shutdown and the
 * rill_request_* verbs.
 */

#ifndef RILL_HOST_H
#define RILL_HOST_H

#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
#if defined(RILL_HOST_BUILD)
#define RILL_HOST_API __declspec(dllexport)
#else
#define RILL_HOST_API __declspec(dllimport)
#endif
#else
#define RILL_HOST_API __attribute__((visibility("default")))
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* The ABI version this header describes. rill_abi_version reports the
 * library's; a host refuses a library whose major version differs. */
#define RILL_ABI_VERSION_MAJOR 5u
/* 2.1: RILL_TRAP_PROGRAM_CODE and rill_budget's optional tail.
 * 2.2: rill_machine_accounting, rill_module_digest, and fixed trap text.
 * 2.3: rill_module_required_grant_count and rill_module_required_grant
 * (T1).
 * 2.4: a step's budget, steps_used and rill_accounting's steps count charged
 * units, not instruction boundaries (HOST-STEP-002); no verb
 * or struct changes.
 * 2.5: prepared programs (feature "program").
 * 3.0: uint64_t native callback contexts and validated native strings,
 * including string array results (feature "native-string-array"),
 * and prepare-time module initialization (feature "program-init").
 * 3.1: bounded structured trap diagnostics (feature "trap-details").
 * 3.2: opt-in fixed C0 step shares and machine-wide accounting.
 * 3.3: rill_machine_load_module_from and rill_program_load_module_from,
 * diagnostic labels for loaded modules (feature "module-origins").
 * 3.4: native grants and library instances per isolate, with
 * rill_native_call_isolate and rill_native_call_instance (feature
 * "native-isolates"), and floating-point environment checks.
 * 3.5: listing the linked program's providers (feature "provisions").
 * 3.6: host requests and single-use guest replies (feature "requests").
 * 4.0 (CONTRACT-HOST-006(2)): service kind 6 is retired. Its registration
 * and grant are refused; all available optional features keep their names.
 * 4.1: structured load refusals (feature "load-details").
 * 4.2: live isolate trap records (feature "trap-stream").
 * 4.3: a request holds its fiber's turn until the host answers, unless its
 * contract lists the operation as waiting (feature "service-waits").
 * 5.0 (CONTRACT-HOST-006(2)): host requests are retired: the verbs of 3.6,
 * rill_reply_vtable, RILL_E_FULL and the feature "requests". Custom sections
 * are too: rill_read_custom_sections, and compositionRefusal in the trap
 * details and the trap records. rill_debug_module_state and
 * the verbs after it are new.
 * 5.1: rill_machine_seed_random (feature "random-seed").
 * 5.2: rill_debug_task_object (feature "debug-task-object").
 * 5.3: rill_function_module_name (feature "function-origin").
 * 5.4: deferred requests and pause/restore (feature "machine-image"). */
#define RILL_ABI_VERSION_MINOR 4u
#define RILL_ABI_VERSION ((RILL_ABI_VERSION_MAJOR << 16) | RILL_ABI_VERSION_MINOR)

typedef enum rill_status {
  RILL_OK = 0,
  RILL_E_INVALID_ARGUMENT = 1, /* A null handle, bad enum, or bad struct_size */
  RILL_E_STATE = 2,            /* The verb is not valid in the machine's current state */
  RILL_E_MODULE = 3,           /* Load, link, or verification failed; see the diagnostic */
  RILL_E_NOT_FOUND = 4,        /* The named entry does not exist */
  RILL_E_BUFFER_TOO_SMALL = 5, /* See "Strings out" */
  RILL_E_ENDED = 6,            /* The request had already ended; the completion was discarded */
  RILL_E_INTERNAL = 7         /* An unexpected failure inside the machine */
  /* Status 8 is retired; extension interpretation belongs to its host.
   * Status 9 is retired; it reported a full request inbox. */
} rill_status;

/* World services a machine can reach. Spawn has no host implementation; its
 * grant only lets isolates spawn children.
 *
 * A service kind is a uint8_t, not a closed set (ABI 1.3). These are the
 * kinds this project defines; 1 through RILL_SERVICE_LAST_RESERVED are
 * reserved for it, and a host defines its own from
 * RILL_SERVICE_FIRST_HOST_DEFINED upward by registering a contract for them
 * (rill_service_register_contract). Nothing resolves a kind by name, so two
 * independently shipped services that pick the same number are told apart by
 * their contract identity rather than by the machine. */
typedef enum rill_service_kind {
  RILL_SERVICE_CONSOLE = 1,
  RILL_SERVICE_FS = 2,
  RILL_SERVICE_CLOCK = 3,
  RILL_SERVICE_ARGS = 4,
  RILL_SERVICE_SPAWN = 5
  /* Kind 6 is retired. */
} rill_service_kind;

#define RILL_SERVICE_LAST_RESERVED 15u
#define RILL_SERVICE_FIRST_HOST_DEFINED 16u

/* Rights a grant carries. Console and fs take read and write; clock, args,
 * and spawn take invoke. Any grant may add delegate. */
#define RILL_RIGHT_DELEGATE (1u << 2)
#define RILL_RIGHT_INVOKE (1u << 4)
#define RILL_RIGHT_READ (1u << 5)
#define RILL_RIGHT_WRITE (1u << 6)

/* Budget value meaning "no limit". */
#define RILL_UNLIMITED UINT32_MAX

typedef struct rill_machine rill_machine;
typedef struct rill_program rill_program;
typedef struct rill_request rill_request;

/* ------------------------------------------------------------------------ */
/* Versioning and features                                                  */
/* ------------------------------------------------------------------------ */

RILL_HOST_API uint32_t rill_abi_version(void);

/* 1 when the library supports the named optional feature, else 0.
 * Features: "trace" (rill_machine_set_trace), "debug" (rill_debug_*),
 * "step" (rill_machine_begin/step/exit and rill_machine_set_contexts),
 * "step-poll" (rill_machine_poll),
 * "program" (rill_program_* and rill_machine_create_from_program),
 * "program-init" (rill_program_initialization),
 * "provisions" (rill_program_providers and rill_machine_providers),
 * "trap-stream" (rill_machine_set_trap_stream),
 * "service-waits" (waiting_operations in rill_service_contract),
 * "random-seed" (rill_machine_seed_random),
 * "debug-task-object" (rill_debug_task_object),
 * "function-origin" (rill_function_module_name),
 * "machine-image" (deferred service calls, reserved steps and pause/restore),
 * "native-string-array" (rill_native_return_string_array in caldril_native.h). */
RILL_HOST_API int rill_has_feature(const char* name);

/* ------------------------------------------------------------------------ */
/* Machine lifecycle                                                        */
/* ------------------------------------------------------------------------ */

typedef struct rill_machine_options {
  uint32_t struct_size;        /* sizeof(rill_machine_options) */
  uint32_t gc_alloc_threshold; /* Allocations between collections; 0 = default */
} rill_machine_options;

/* options may be NULL for defaults. Machine creation returns RILL_E_STATE
 * if this runtime's machine generations are exhausted. */
RILL_HOST_API rill_status rill_machine_create(const rill_machine_options* options,
                                              rill_machine** out);

/* A program is mutable until prepare succeeds. A failed prepare is terminal. */
RILL_HOST_API rill_status rill_program_create(const rill_machine_options* options,
                                              rill_program** out);
RILL_HOST_API rill_status rill_program_load_module(rill_program* program,
                                                   const uint8_t* bytes, size_t len);
/* As above, with a copied, diagnostic-only UTF-8 label. NULL or empty omits it.
 * Available when rill_has_feature("module-origins") returns nonzero. */
RILL_HOST_API rill_status rill_program_load_module_from(rill_program* program,
    const uint8_t* bytes, size_t len, const char* origin_utf8);
RILL_HOST_API rill_status rill_program_unresolved_module(const rill_program* program,
    size_t* referrer, char* buf, size_t cap, size_t* len);
RILL_HOST_API rill_status rill_program_prepare(rill_program* program, const char* export_name);
RILL_HOST_API rill_status rill_program_diagnostic(const rill_program* program,
                                                  char* buf, size_t cap, size_t* len);
/* ABI 4.1, feature "load-details". Standard text buffer. */
RILL_HOST_API rill_status rill_program_load_details(const rill_program* program,
                                                    char* buf, size_t cap, size_t* len);
typedef enum rill_program_init_mode {
  RILL_PROGRAM_INIT_NONE = 0,     /* No module initializers. */
  RILL_PROGRAM_INIT_SNAPSHOT = 1, /* Preparation captured initialized state. */
  RILL_PROGRAM_INIT_FRESH = 2     /* Initializers run per isolate. See program diagnostic. */
} rill_program_init_mode;

/* Available after successful prepare. units counts the saved initializer work
 * for SNAPSHOT and is zero otherwise. Both output arguments are required. */
RILL_HOST_API rill_status rill_program_initialization(const rill_program* program,
    rill_program_init_mode* mode, uint64_t* units);
/* Prepared identity: decimal byte length, ':', entry name, newline; then one
 * lowercase SHA-256 hex digest and newline per module in load order. */
RILL_HOST_API rill_status rill_program_identity(const rill_program* program,
                                                char* buf, size_t cap, size_t* len);
/* Linked provider keys in canonical order, as UTF-8 JSON. Standard text buffer.
 * RILL_E_STATE before linking, RILL_E_NOT_FOUND for a missing or ambiguous token.
 * token_name is the declared name, optionally qualified as scope/name.
 * A provision token with no providers gives []. */
RILL_HOST_API rill_status rill_program_providers(const rill_program* program,
    const char* token_module, const char* token_name, char* buf, size_t cap, size_t* len);
RILL_HOST_API rill_status rill_machine_providers(const rill_machine* machine,
    const char* token_module, const char* token_name, char* buf, size_t cap, size_t* len);
/* Release the host reference. Existing machines keep the program alive. */
RILL_HOST_API void rill_program_release(rill_program* program);
/* Creates a Ready machine with independent state and no grants. NULL options
 * (or a zero field) use the defaults passed to rill_program_create.
 * The same machine-generation limit applies as for rill_machine_create. */
RILL_HOST_API rill_status rill_machine_create_from_program(const rill_program* program,
    const rill_machine_options* options, rill_machine** out);

/* Frees the machine. Request handles the host still holds stay valid; see
 * rill_service_vtable.release. */
RILL_HOST_API void rill_machine_destroy(rill_machine* machine);

/* The message of the last RILL_E_MODULE or RILL_E_NOT_FOUND failure. */
RILL_HOST_API rill_status rill_machine_diagnostic(const rill_machine* machine,
                                                  char* buf, size_t cap, size_t* len);

/* ABI 4.1, feature "load-details". Bounded UTF-8 JSON or empty text.
 * Uses the buffer convention and size bound of rill_exit_trap_details. */
#define RILL_LOAD_DETAILS_MAX_BYTES RILL_TRAP_DETAILS_MAX_BYTES
RILL_HOST_API rill_status rill_machine_load_details(const rill_machine* machine,
                                                    char* buf, size_t cap, size_t* len);

/* ------------------------------------------------------------------------ */
/* Modules                                                                  */
/* ------------------------------------------------------------------------ */

/* Decode and check one RMOD module. Call once per module of the program; the
 * first module loaded is the entry module. A module whose name is already
 * loaded is refused. Valid until an entry is selected. */
RILL_HOST_API rill_status rill_machine_load_module(rill_machine* machine,
                                                   const uint8_t* bytes, size_t len);
/* As above, with a copied, diagnostic-only UTF-8 label. NULL or empty omits it.
 * Available when rill_has_feature("module-origins") returns nonzero. */
RILL_HOST_API rill_status rill_machine_load_module_from(rill_machine* machine,
    const uint8_t* bytes, size_t len, const char* origin_utf8);

/* The name of a module that a loaded module references but that is not yet
 * loaded, with the load index of the first module referencing it in
 * *referrer. *len is 0 (and buf holds "") when every reference is loaded. */
RILL_HOST_API rill_status rill_machine_unresolved_module(const rill_machine* machine,
                                                         size_t* referrer,
                                                         char* buf, size_t cap, size_t* len);

/* Link and verify the loaded modules, then select the entry function by its
 * exported name in the entry module; NULL selects `main`. A name without its
 * file or namespace selects the only exported function so named, and two are
 * refused. An export of a TypeScript program runs the program's top-level code
 * first. No module can be loaded afterwards. */
RILL_HOST_API rill_status rill_machine_select_entry(rill_machine* machine,
                                                    const char* export_name);

/* ------------------------------------------------------------------------ */
/* Program inspection                                                       */
/* ------------------------------------------------------------------------ */

/* What the linked program says about itself: its modules, their functions,
 * and the debug spans that tie program counters to source. A source location
 * is a document path and a byte range within it, never the text itself — the
 * machine finds no files, so a host that wants lines reads the document it
 * names. These verbs answer once an entry is selected, and never run
 * anything. */

RILL_HOST_API rill_status rill_module_count(const rill_machine* machine, size_t* out);

/* The module's name, as its RMOD carries it. */
RILL_HOST_API rill_status rill_module_name(const rill_machine* machine, uint32_t module_index,
                                           char* buf, size_t cap, size_t* len);

/* The document path a span's source_id names, as the compiler recorded it.
 * Source ids number a module's own documents, so a span is only meaningful
 * together with the module it came from. */
RILL_HOST_API rill_status rill_module_source_path(const rill_machine* machine,
                                                  uint32_t module_index, uint32_t source_id,
                                                  char* buf, size_t cap, size_t* len);

RILL_HOST_API rill_status rill_function_count(const rill_machine* machine,
                                              uint32_t module_index, size_t* out);
RILL_HOST_API rill_status rill_function_name(const rill_machine* machine, uint32_t module_index,
                                             uint32_t function_index, char* buf, size_t cap,
                                             size_t* len);
/* A function's source library, or the loaded module's name for local code.
 * Module and function indices still address the one loaded image. */
RILL_HOST_API rill_status rill_function_module_name(const rill_machine* machine,
                                                    uint32_t module_index, uint32_t function_index,
                                                    char* buf, size_t cap, size_t* len);

/* One entry of a function's debug line table: the program counters
 * [pc_start, pc_end) that a source range covers. */
typedef struct rill_debug_span {
  uint32_t struct_size; /* sizeof(rill_debug_span) */
  uint32_t pc_start;
  uint32_t pc_end;
  uint32_t source_id;
  uint32_t span_start;
  uint32_t span_end;
} rill_debug_span;

RILL_HOST_API rill_status rill_function_span_count(const rill_machine* machine,
                                                   uint32_t module_index,
                                                   uint32_t function_index, size_t* out);
RILL_HOST_API rill_status rill_function_span(const rill_machine* machine, uint32_t module_index,
                                             uint32_t function_index, size_t index,
                                             rill_debug_span* out);

/* What identifies a loaded module (ABI 2.2). content_sha256 is the SHA-256
 * an importing module pins it by (RMOD-DEPENDENCY-001, VM-LOAD-012): of its
 * bytes with its own dependency digests zeroed, so that it names the module's
 * content whatever versions of its dependencies it was built against.
 * bytes_sha256 is the SHA-256 of exactly the bytes the host loaded, which is
 * what a replay record names. Neither is a signature: they say which module
 * ran, not who made it. */
typedef struct rill_module_digest {
  uint32_t struct_size; /* sizeof(rill_module_digest) */
  uint8_t content_sha256[32];
  uint8_t bytes_sha256[32];
} rill_module_digest;

/* The digests of the module at module_index; its name is rill_module_name. */
RILL_HOST_API rill_status rill_module_digest_get(const rill_machine* machine,
                                                 uint32_t module_index,
                                                 rill_module_digest* out);

/* A fixed grant a module's intrinsic calls require (ABI 2.3): the service and
 * the rights (RILL_RIGHT_*) some CALL_INTRINSIC in the module needs of the
 * isolate that runs it, as the intrinsic table declares them
 * (caldril-contracts/intrinsics.json, INTRINSIC-004(4)). A host may refuse a program
 * whose modules require a grant it will not give, before running it. The
 * machine does not refuse it at load: a call made without its grant traps
 * GrantMissing (INTRINSIC-004(3)). One entry per service, in service order. */
typedef struct rill_required_grant {
  uint32_t struct_size; /* sizeof(rill_required_grant) */
  uint32_t kind;        /* rill_service_kind */
  uint32_t rights;
} rill_required_grant;

RILL_HOST_API rill_status rill_module_required_grant_count(const rill_machine* machine,
                                                           uint32_t module_index, size_t* out);
RILL_HOST_API rill_status rill_module_required_grant(const rill_machine* machine,
                                                     uint32_t module_index, size_t index,
                                                     rill_required_grant* out);

/* The function's disassembly, one instruction per line. */
RILL_HOST_API rill_status rill_function_disassembly(const rill_machine* machine,
                                                    uint32_t module_index,
                                                    uint32_t function_index, char* buf,
                                                    size_t cap, size_t* len);

/* ------------------------------------------------------------------------ */
/* World services                                                           */
/* ------------------------------------------------------------------------ */

/* One request as the service sees it. Valid until the request is completed
 * (bytes included). */
typedef struct rill_request_info {
  uint32_t struct_size;    /* sizeof(rill_request_info) */
  uint32_t service;        /* rill_service_kind */
  uint32_t op;             /* Operation number from the service contract */
  uint32_t rights;         /* Rights of the binding the request was made through */
  uint64_t client;         /* Opaque, stable token of the requesting isolate */
  const uint8_t* bytes;    /* Request bytes in the contract's wire layout */
  size_t len;
  int64_t deadline_ms;     /* Milliseconds left when dispatched; -1 for none */
} rill_request_info;

typedef struct rill_service_vtable {
  uint32_t struct_size; /* sizeof(rill_service_vtable) */

  /* Accept one admitted request. Runs on an isolate thread and must not
   * block. The host owns `request` until it completes it, exactly once,
   * from any thread and possibly before on_request returns. */
  void (*on_request)(void* userdata, rill_request* request, const rill_request_info* info);

  /* Optional. The requester stopped waiting (cancellation or deadline) before
   * the request completed. The host still completes it; that completion is
   * discarded. May run concurrently with rill_request_complete on another
   * thread; `request` stays valid for the length of the call. */
  void (*on_cancel)(void* userdata, rill_request* request);

  /* Optional. A response arrived for a request that had already ended. Free
   * whatever it carries (close a file opened for it). info and response are
   * valid for the length of the call. */
  void (*on_discarded)(void* userdata, const rill_request_info* info,
                       const uint8_t* response, size_t len);

  /* Optional. The machine and every request no longer need the service;
   * userdata may be freed. */
  void (*release)(void* userdata);
} rill_service_vtable;

/* One operation a service answers. The calling binding must hold at least one
 * right in any_of_rights, or the request traps GrantMissing. */
typedef struct rill_service_operation {
  uint32_t op;
  uint32_t any_of_rights;
} rill_service_operation;

/* What a service promises: the operations it answers and the identity a Caldril
 * client can check before it calls (CONTRACT-SERVICE-004).
 *
 * The machine keeps no compiled-in table of operations, so this IS the
 * admission table for the kind. Declaring it grants the host no authority it
 * did not already have: it implements the service and issues its grants
 * either way, and a misdeclared contract can only misdescribe that host's own
 * service. What the declaration buys is the check a Caldril program makes when
 * it binds, which catches a client and a service built from different
 * versions of a contract.
 *
 * contract_id is the FNV-1a 32-bit hash of the contract's qualified name and
 * version is its version; a generated client carries both and refuses to bind
 * against a mismatch. rights_domain is every right a grant for this kind may
 * carry, including RILL_RIGHT_DELEGATE: rill_grant_root refuses anything
 * outside it. operations points at operation_count entries and is copied.
 *
 * A request holds its fiber's turn: until the host completes it, no other
 * fiber of the same isolate runs, whether the answer comes inside on_request or
 * later. waiting_operations lists the operations that let other fibers run
 * instead, because their answer depends on something other than this host's own
 * work: a person, a message, or another fiber of the same isolate. An operation
 * that needs another fiber and is not listed never ends by itself.
 *
 * The list is ABI 4.3's optional tail (feature "service-waits"). struct_size is
 * either offsetof(rill_service_contract, waiting_count), which lists nothing,
 * or the whole struct. A contract this project publishes keeps its own list: the
 * short form takes it, and the long form must repeat it for the operations it
 * registers, or the registration is refused. */
typedef struct rill_service_contract {
  uint32_t struct_size;
  uint32_t contract_id;
  uint32_t version;
  uint32_t rights_domain;
  uint32_t operation_count;
  const rill_service_operation* operations;
  uint32_t waiting_count;
  const uint32_t* waiting_operations; /* Operation numbers from operations */
} rill_service_contract;

/* Register the host's implementation of a service kind before the run,
 * together with the contract it answers (ABI 1.3). The vtable, the contract,
 * and its operations are copied. At most one registration per kind; Spawn
 * and retired kind 6 cannot be registered.
 *
 * kind is any value from 1 to 255. A host defining its own service uses
 * RILL_SERVICE_FIRST_HOST_DEFINED or above; the reserved range is for the
 * services this project defines, so registering one of those means providing
 * that service, and the Caldril client generated for it will bind against the
 * contract given here. */
RILL_HOST_API rill_status rill_service_register_contract(
    rill_machine* machine, uint8_t kind, const rill_service_contract* contract,
    const rill_service_vtable* vtable, void* userdata);

/* Register a reserved service whose contract the machine already knows
 * (ABI 1.0). Equivalent to rill_service_register_contract with the contract
 * this project publishes for that kind (console v2; newer implementations
 * supply their version using rill_service_register_contract), and defined only for the reserved
 * kinds: a host-defined service has no contract the machine could supply, so
 * it must use rill_service_register_contract. */
RILL_HOST_API rill_status rill_service_register(rill_machine* machine,
                                                rill_service_kind kind,
                                                const rill_service_vtable* vtable,
                                                void* userdata);

typedef enum rill_completion {
  RILL_COMPLETE_RESPONSE = 0, /* ok, carrying the response bytes */
  RILL_COMPLETE_ERROR = 1,    /* the contract's positive error code */
  RILL_COMPLETE_DROP = 2      /* the service gives up: the requester traps PeerTerminated */
} rill_completion;

/* Complete a request and release the handle. Thread-safe; bytes are copied.
 * Returns RILL_E_ENDED when the requester had already stopped waiting (the
 * response then goes to on_discarded). */
RILL_HOST_API rill_status rill_request_complete(rill_request* request,
                                                rill_completion completion,
                                                int32_t error,
                                                const uint8_t* bytes, size_t len);

/* 1 once the requester stopped waiting, else 0. Thread-safe. */
RILL_HOST_API int rill_request_is_ended(const rill_request* request);

/* The request's description. Thread-safe. */
RILL_HOST_API rill_status rill_request_get_info(const rill_request* request,
                                                rill_request_info* out);

/* ------------------------------------------------------------------------ */
/* Root authority                                                           */
/* ------------------------------------------------------------------------ */

/* Grant the root isolate a service with the given rights before the run.
 * A second grant for a kind replaces the first. The rights must be within
 * the service's domain. The machine grants nothing by default. */
RILL_HOST_API rill_status rill_grant_root(rill_machine* machine,
                                          rill_service_kind kind, uint32_t rights);

/* ABI 2.0 defines the first 20 bytes: struct_size and the four subtree limits.
 * ABI 2.1 appends the optional execution limits after them; zero or an absent
 * field selects the portable default. struct_size must end at a field boundary:
 * 20 bytes, or 20 plus whole tail fields up to sizeof(rill_budget). A size that
 * ends inside a field or past the last one is refused with
 * RILL_E_INVALID_ARGUMENT and changes nothing, so RILL_OK means every field the
 * host passed was read. A host that runs against an older library passes the
 * size that library's version defines (rill_abi_version). */
typedef struct rill_budget {
  uint32_t struct_size;       /* sizeof(rill_budget), or a shorter field boundary */
  uint32_t isolates;          /* Live descendant isolates */
  uint32_t fibers;            /* Live spawned fibers */
  uint32_t queue_capacity;    /* Sum of open mailbox capacities */
  uint32_t inflight_requests; /* Live world-service requests */
  /* ABI 2.1's optional tail; zero or an absent field selects the portable default. */
#ifdef __cplusplus
  uint32_t max_call_depth = 0;              /* Default 4096 */
  uint32_t max_heap_bytes = 0;              /* Default 512 MiB, subtree */
  uint32_t max_single_allocation_bytes = 0; /* Default 64 MiB */
  uint32_t max_live_allocations = 0;        /* Default 1024000 per isolate */
  uint32_t max_native_calls = 0;            /* Default 1000000 per run */
#else
  uint32_t max_call_depth;              /* Default 4096 */
  uint32_t max_heap_bytes;              /* Default 512 MiB, subtree */
  uint32_t max_single_allocation_bytes; /* Default 64 MiB */
  uint32_t max_live_allocations;        /* Default 1024000 per isolate */
  uint32_t max_native_calls;            /* Default 1000000 per run */
#endif
} rill_budget;

/* Bound resources before the run. Depth and memory have finite defaults. A
 * struct_size that ends inside a field, or past sizeof(rill_budget), is refused. */
RILL_HOST_API rill_status rill_machine_set_budget(rill_machine* machine,
                                                  const rill_budget* budget);

/* Give the run the seed of its random numbers (Math.random), before the run
 * (ABI 5.1, feature "random-seed"). The seed alone fixes the numbers: the same
 * seed gives the same ones in every build of the machine. Each isolate the
 * program starts gets a seed of its own, derived from its parent's. A second
 * call replaces the first. There is no default: a program that asks for a
 * random number in a run with no seed traps GrantMissing. A host that wants
 * other numbers in each run draws a fresh seed for each. */
RILL_HOST_API rill_status rill_machine_seed_random(rill_machine* machine, uint64_t seed);

/* ------------------------------------------------------------------------ */
/* Run                                                                      */
/* ------------------------------------------------------------------------ */

typedef enum rill_exit_status {
  RILL_EXIT_RETURNED = 0, /* The entry returned `value` */
  RILL_EXIT_TRAPPED = 1,  /* The root isolate trapped; see trap_code and frames */
  RILL_EXIT_SHUTDOWN = 2  /* The host requested shutdown and the run was cancelled */
} rill_exit_status;

/* ABI 2.1: a trap of a program-defined error code reports
 * this trap_code; rill_exit_trap_name gives its display name, the defining
 * module's identity, namespace path and name joined by '.'. */
#define RILL_TRAP_PROGRAM_CODE 31u
#define RILL_TRAP_FLOATING_POINT_ENVIRONMENT 32u

typedef struct rill_exit_record {
  uint32_t struct_size; /* sizeof(rill_exit_record) */
  uint32_t status;      /* rill_exit_status */
  int32_t value;        /* The entry's return value; 0 when it returned an object */
  uint32_t trap_code;   /* The trap code number (0 unless trapped); a
                           program-defined code is RILL_TRAP_PROGRAM_CODE */
  size_t frame_count;   /* Stack frames at the trap */
} rill_exit_record;

/* Run the selected entry to completion on the calling thread. A machine runs
 * once. */
RILL_HOST_API rill_status rill_machine_run(rill_machine* machine, rill_exit_record* out);

/* ---------------------------------------------------------------------------
 * Where isolates run (HOST-WASM-STEP)
 *
 * An isolate is an independent execution context, and what a context is
 * belongs to the host: an OS thread where there are threads, a slice of the
 * host's own loop where there are not. A host that says nothing gets one
 * thread per isolate, which is HOST-NATIVE-002 and is what rill_machine_run
 * expects.
 * ------------------------------------------------------------------------ */

/* How a host answered a request for somewhere to run an isolate. */
typedef enum rill_context_start {
  /* The context is running. It calls entry once and reclaims itself. */
  RILL_CONTEXT_STARTED = 0,
  /* The host has none to give. The machine advances this isolate in slices
   * of its own drive instead, and never calls entry. Only a machine driven
   * by rill_machine_step can answer this. */
  RILL_CONTEXT_DEFERRED = 1,
  /* The host will not start this isolate; the spawning fiber traps. */
  RILL_CONTEXT_REFUSED = 2
} rill_context_start;

typedef struct rill_context_vtable {
  uint32_t struct_size; /* sizeof(rill_context_vtable) */
  /* Run entry(arg) as an independent context; returns a rill_context_start.
   * entry runs to the end of that isolate's execution, so a provider that
   * answers STARTED must not run it on the machine's own thread. */
  uint32_t (*start)(void* userdata, uint32_t isolate, void (*entry)(void*), void* arg);
  /* Release whatever start reserved. Called once, after that isolate ends. */
  void (*reclaim)(void* userdata, uint32_t isolate);
} rill_context_vtable;

/* Supply the provider before the drive starts. A null vtable restores the
 * default. */
RILL_HOST_API rill_status rill_machine_set_contexts(rill_machine* machine,
                                                    const rill_context_vtable* vtable,
                                                    void* userdata);

/* ABI 3.2. Before start, choose placement for a fixed-share drive:
 * STARTED requests an independent context with *share units (initially zero);
 * DEFERRED uses the root's share without calling start; REFUSED fails the spawn.
 * The VM reserves the share before calling start. No start is called if the
 * reservation fails, and a refused or deferred start returns its reservation.
 * A provider installed by the 3.0 verb lacks a share selector and is refused
 * at spawn in a fixed-share drive. Installing a selector makes
 * rill_machine_run, rill_machine_begin and rill_debug_begin return RILL_E_STATE. */
typedef uint32_t (*rill_context_step_share_fn)(void* userdata, uint32_t isolate, uint64_t* share);
RILL_HOST_API rill_status rill_machine_set_contexts_with_step_shares(
    rill_machine* machine, const rill_context_vtable* vtable,
    rill_context_step_share_fn select_share, void* userdata);

/* ---------------------------------------------------------------------------
 * Budgeted drive (HOST-WASM-STEP)
 *
 * A host that owns the event loop drives the machine rather than handing it a
 * thread: rill_machine_begin, then rill_machine_step until it reports exited,
 * then rill_machine_exit. Isolates the provider defers are time-sliced by the
 * same drive. A machine runs once, by one of run or begin, never both.
 * ------------------------------------------------------------------------ */

typedef enum rill_drive_state {
  /* The budget ran out with work still runnable; step again. */
  RILL_DRIVE_RUNNABLE = 0,
  /* Nothing is runnable and nothing external is owed: the machine waits on
   * time. deadline_ms says how long, or -1 for no deadline. */
  RILL_DRIVE_IDLE = 1,
  /* The machine waits for the host. A service completion can
   * make work ready again. While a request holds its fiber's turn, only its
   * completion can, even if other fibers are ready or a timer is due. */
  RILL_DRIVE_BLOCKED = 2,
  /* The program ended; collect it with rill_machine_exit. */
  RILL_DRIVE_EXITED = 3,
  /* The root share stopped the drive before its next dispatch. Reported
   * once; later step/poll calls return RILL_E_STATE. rill_machine_exit
   * reports BudgetExhausted. */
  RILL_DRIVE_EXHAUSTED = 4
} rill_drive_state;

typedef struct rill_drive_result {
  uint32_t struct_size;   /* sizeof(rill_drive_result) */
  uint32_t state;         /* rill_drive_state */
  uint64_t steps_used;    /* work on this drive, including its deferred isolates */
  int64_t deadline_ms;    /* when state is IDLE; -1 for no deadline */
  uint64_t isolates_driven; /* machine-driven isolates advanced, excluding the root */
} rill_drive_result;

/* Prepare the selected entry without running it. */
RILL_HOST_API rill_status rill_machine_begin(rill_machine* machine);

/* ABI 3.2. Reserve the whole total for the root and deferred isolates.
 * Zero allows no dispatch. */
RILL_HOST_API rill_status rill_machine_begin_with_step_limit(rill_machine* machine, uint64_t limit);

/* ABI 3.2. Reserve root_share units of total for the root and deferred
 * isolates. root_share > total returns RILL_E_INVALID_ARGUMENT. The
 * remaining units are available to independent contexts. */
RILL_HOST_API rill_status rill_machine_begin_with_step_shares(
    rill_machine* machine, uint64_t total, uint64_t root_share);

/* ABI 5.4, feature "machine-image". Opt in before the first step. Service
 * requests park without calling on_request. The host handles them after a
 * blocked step. Supply one isolate, no native grants or external contexts.
 * There must be exactly one request and no other wake source to pause. */
typedef struct rill_pending_call {
  uint32_t struct_size;
  uint32_t service;
  uint64_t id;
  uint32_t contract;
  uint32_t version;
  uint32_t operation;
  uint32_t waits;
  const uint8_t* data; /* borrowed until completion or destruction */
  size_t length;
} rill_pending_call;

/* Process-lifetime build identifier. Pin generation-zero replay to this value too. */
RILL_HOST_API const char* rill_machine_image_build(void);
RILL_HOST_API rill_status rill_machine_begin_deferred(rill_machine* machine, uint64_t limit);
/* Step a deferred machine against a host reservation. Use 0 < slice <= reserved.
 * A boundary can cost more than the slice. Before accepting a debit above the
 * reservation, call refill on this thread for at least the additional units.
 * The callback must not throw or re-enter this machine. Returning less than
 * needed (or a null callback) refuses the debit. Return RILL_E_STATE and
 * discard the execution on refusal. No service request is dispatched. */
typedef uint64_t (*rill_work_refill)(void* context, uint64_t needed);
RILL_HOST_API rill_status rill_machine_step_reserved(rill_machine* machine, uint64_t slice, uint64_t reserved,
                                                      rill_work_refill refill, void* context,
                                                      rill_drive_result* out);
RILL_HOST_API rill_status rill_machine_pending(rill_machine* machine, rill_pending_call* out);
/* error is zero for response bytes, positive for a service error without bytes. */
RILL_HOST_API rill_status rill_machine_complete(rill_machine* machine, uint64_t id, int32_t error,
                                               const uint8_t* data, size_t length);
/* Only after a blocked step. Success freezes the machine. Copy the bytes
 * before confirm, cancel or destruction. Failure leaves it usable and
 * rill_machine_diagnostic gives the reason. max_bytes is at most 512 MiB. */
RILL_HOST_API rill_status rill_machine_request_pause(rill_machine* machine, size_t max_bytes,
                                                    const uint8_t** data, size_t* length);
/* Confirm after durable publication, then destroy. Cancel only when the
 * snapshot cannot be published. Neither operation dispatches the request. */
RILL_HOST_API rill_status rill_machine_confirm_pause(rill_machine* machine);
RILL_HOST_API rill_status rill_machine_cancel_pause(rill_machine* machine);
/* Use a new, identically configured machine and a trusted snapshot. This
 * leaves the machine blocked on the original call. Destroy on failure. */
RILL_HOST_API rill_status rill_machine_restore(rill_machine* machine, uint64_t limit,
                                              const uint8_t* data, size_t length);

/* Advance by `budget` units (ABI 2.4), shared between the root
 * and every deferred isolate. Dispatch costs one unit plus actual work
 * (OPCODE-006). An instruction admitted with positive credit completes and
 * steps_used includes its work even if it overdraws the share. A budget of 0
 * takes one boundary, so a step always makes progress. A native string or
 * string array copy can overdraw the slice once the host supplies the size. */
RILL_HOST_API rill_status rill_machine_step(rill_machine* machine, uint64_t budget,
                                            rill_drive_result* out);

/* Optional "step-poll" feature: settle pending work without admitting a new
 * instruction. RUNNABLE means another instruction would be needed. */
RILL_HOST_API rill_status rill_machine_poll(rill_machine* machine, rill_drive_result* out);

/* The outcome, once a drive has reported RILL_DRIVE_EXITED or RILL_DRIVE_EXHAUSTED. */
RILL_HOST_API rill_status rill_machine_exit(rill_machine* machine, rill_exit_record* out);

/* Ask a running machine to stop. Thread-safe; before the run it makes the run
 * end at once. Every request the program is waiting on ends as cancelled.
 *
 * Cleanup may still make requests, to flush and close files, and waits for
 * their answers; there is no time limit. Ask a second time to end those as
 * cancelled too, and any that cleanup makes later. */
RILL_HOST_API rill_status rill_machine_request_shutdown(rill_machine* machine);

/* What a run used (ABI 2.2), the counts a host reports and alarms on. They
 * replace the RILL_VM_PROFILE environment variable, which made the library
 * write to the process's standard error.
 *
 * steps sums the stepped drive's reports (HOST-STEP-002). The flag is
 * unset for blocking and debugger drives.
 * The heap, live allocations, native calls and call depth are the root
 * isolate's, in the units its budget counts (logical bytes, VM-CAP-008); the
 * isolates, fibers, queue capacity and in-flight requests are the most the
 * root subtree held at once, the resources rill_budget's first four fields
 * limit. Every peak is a high-water mark, never reset. */
#define RILL_ACCOUNTING_STEPS 1u

typedef struct rill_accounting {
  uint32_t struct_size; /* sizeof(rill_accounting) */
  uint32_t flags;       /* RILL_ACCOUNTING_STEPS when steps was counted */
  uint64_t steps;
  uint64_t peak_heap_bytes;
  uint64_t peak_live_allocations;
  uint64_t native_calls;
  uint32_t peak_call_depth;
  uint32_t peak_isolates;
  uint32_t peak_fibers;
  uint32_t peak_queue_capacity;
  uint32_t peak_inflight_requests;
  uint32_t reserved; /* zero */
} rill_accounting;

/* The machine's accounting so far. Answers while it steps (the counts up to
 * the last step, so a host that stops a run part way still reports it) and
 * once it is done; RILL_E_STATE before a run or debug session begins, and
 * while rill_machine_run is still running. */
RILL_HOST_API rill_status rill_machine_accounting(const rill_machine* machine,
                                                  rill_accounting* out);

/* ABI 3.2. Machine-wide accounting for a drive begun with fixed shares.
 * steps includes work completed on independent contexts and overdrafts and
 * saturates at UINT64_MAX. available is the unreserved machine credit.
 * RILL_E_STATE if the fixed-share drive has not begun. */
typedef struct rill_step_accounting {
  uint32_t struct_size; /* sizeof(rill_step_accounting) */
  uint32_t reserved;    /* zero */
  uint64_t steps;
  uint64_t available;
} rill_step_accounting;

RILL_HOST_API rill_status rill_machine_step_accounting(const rill_machine* machine,
                                                       rill_step_accounting* out);

/* The trap's code name ("DivByZero", or a program code's display name such
 * as "Caldril.TypeScript.Runtime.Error") and message.
 *
 * Fixed trap text (ABI 2.2, CONTRACT-HOST-004(6)): a program chooses its trap
 * message and a program code's name, so both, and the function names in a
 * report, are written in a fixed form: a backslash as "\\"; a byte outside
 * well-formed UTF-8, a C0 control or DEL as "\xHH"; a C1 control, U+2028,
 * U+2029 and the bidirectional controls as "\u{HHHH}". A message is cut to
 * 4096 bytes and a name to 256, at a whole character, ending " [+N bytes]".
 * A report lists at most 64 frames, the innermost 48 and the outermost 16,
 * with a line "  ... N frames omitted" between them, and at most 16 task
 * fault notes. rill_exit_frame and rill_exit_frame_function still report
 * every frame. */
RILL_HOST_API rill_status rill_exit_trap_name(const rill_machine* machine,
                                              char* buf, size_t cap, size_t* len);
RILL_HOST_API rill_status rill_exit_message(const rill_machine* machine,
                                            char* buf, size_t cap, size_t* len);

/* The trap and its stack as text, one frame per line. */
RILL_HOST_API rill_status rill_exit_report(const rill_machine* machine,
                                           char* buf, size_t cap, size_t* len);

/* ABI 3.1, feature "trap-details". Bounded UTF-8 JSON, or empty for a
 * non-trap. See CONTRACT-HOST-004(7) for the fields and their meaning. */
#define RILL_TRAP_DETAILS_MAX_BYTES 16384u
RILL_HOST_API rill_status rill_exit_trap_details(const rill_machine* machine,
                                                char* buf, size_t cap, size_t* len);

typedef struct rill_frame {
  uint32_t struct_size;  /* sizeof(rill_frame) */
  uint32_t module_index; /* Load index of the frame's module */
  uint32_t pc;
  uint32_t source_id;    /* Debug source id; 0 when the frame has no span */
  uint32_t span_start;
  uint32_t span_end;
} rill_frame;

/* Frame 0 is where the trap happened. */
RILL_HOST_API rill_status rill_exit_frame(const rill_machine* machine, size_t index,
                                          rill_frame* out);
RILL_HOST_API rill_status rill_exit_frame_function(const rill_machine* machine,
                                                   size_t index,
                                                   char* buf, size_t cap, size_t* len);

/* ------------------------------------------------------------------------ */
/* Tracing (feature "trace")                                                */
/* ------------------------------------------------------------------------ */

/* One instruction boundary of the root isolate. The strings are valid for the
 * length of the callback. */
typedef struct rill_trace_step {
  uint32_t struct_size;
  const char* module_name;
  const char* function_name;
  const char* opcode_name;
  uint32_t pc;
  uint32_t source_id; /* 0 when the instruction has no span */
  uint32_t span_start;
  uint32_t span_end;
} rill_trace_step;

typedef void (*rill_trace_fn)(void* userdata, const rill_trace_step* step);

/* Observe every instruction the root isolate executes; set before the run. */
RILL_HOST_API rill_status rill_machine_set_trace(rill_machine* machine,
                                                 rill_trace_fn trace, void* userdata);

/* ------------------------------------------------------------------------ */
/* Trap stream (feature "trap-stream", CONTRACT-HOST-015)                   */
/* ------------------------------------------------------------------------ */

typedef void (*rill_trap_stream_fn)(void* userdata, const char* json, size_t len);

/* Set before the run. A null writer removes it. Calls are serialized for the
 * machine and may run on any isolate thread. The UTF-8 JSON and its terminating
 * NUL are valid only during the call; len excludes the terminator. The writer
 * must not block or call the machine. */
RILL_HOST_API rill_status rill_machine_set_trap_stream(rill_machine* machine,
                                                      rill_trap_stream_fn write, void* userdata);

/* ------------------------------------------------------------------------ */
/* Debugging (feature "debug")                                              */
/* ------------------------------------------------------------------------ */

/* A machine the host puts into debugging stops at instruction boundaries and
 * answers for the state of the fiber it stopped: its frames, and the
 * registers and locals those frames hold. This is the one place the ABI reads
 * program state, and only because the host asked for it: a machine never
 * enters debugging on its own, a debugged machine runs nothing the host did
 * not drive, and stopping changes no value the program computes.
 *
 * Drive a debugged machine with rill_debug_step (one instruction) or
 * rill_debug_resume (until a breakpoint, a park, or the exit). Both report
 * where the machine now stands, before the instruction they name runs. Once a
 * stop reports RILL_DEBUG_EXITED, rill_debug_exit collects the outcome the
 * same way a run does. */

typedef enum rill_debug_stop_reason {
  RILL_DEBUG_STEPPED = 0,    /* An instruction boundary was reached */
  RILL_DEBUG_BREAKPOINT = 1, /* A breakpoint names the instruction not yet run */
  RILL_DEBUG_BLOCKED = 2,    /* Every fiber rests on a timer, a service, or a peer */
  RILL_DEBUG_EXITED = 3      /* The program ended; see rill_debug_exit */
} rill_debug_stop_reason;

/* Where a debugged machine stands. opcode_name points at static text and
 * stays valid for the life of the library. */
typedef struct rill_debug_stop {
  uint32_t struct_size;   /* sizeof(rill_debug_stop) */
  uint32_t reason;        /* rill_debug_stop_reason */
  uint32_t module_index;  /* Load index of the stopped frame's module */
  uint32_t function_index;/* Function index within that module */
  uint32_t pc;            /* The instruction that has not yet run */
  uint32_t opcode;        /* Its raw opcode number */
  const char* opcode_name;
  uint32_t source_id;     /* 0 when no span covers the pc */
  uint32_t span_start;
  uint32_t span_end;
  int32_t fiber_id;       /* The fiber the machine stopped on */
  uint32_t frame_depth;   /* That fiber's call depth, counting the stopped frame */
} rill_debug_stop;

/* Put a ready machine into debugging. Grants, budget, services, and the
 * selected entry are fixed at this point exactly as a run fixes them. */
RILL_HOST_API rill_status rill_debug_begin(rill_machine* machine);

/* Run one instruction boundary of the next runnable fiber. */
RILL_HOST_API rill_status rill_debug_step(rill_machine* machine, rill_debug_stop* out);

/* Run at full speed until a breakpoint names the next instruction, every
 * fiber rests, or the program ends. */
RILL_HOST_API rill_status rill_debug_resume(rill_machine* machine, rill_debug_stop* out);

/* Resume, and stop also where this fiber is about to run an instruction with
 * at most depth frames: where a call has returned or thrown, or an await has
 * ended. That stop reports RILL_DEBUG_STEPPED. When the fiber ends first, the
 * one that waits for it stops as it goes on; with none waiting, whichever runs
 * next. New in 5.0. */
RILL_HOST_API rill_status rill_debug_resume_to(rill_machine* machine, int32_t fiber_id,
                                               uint32_t depth, rill_debug_stop* out);

/* Collect a finished debugged run's outcome, as rill_machine_run reports it,
 * and leave the machine done: the rill_exit_* verbs answer afterwards.
 * Returns RILL_E_STATE while the program can still run. */
RILL_HOST_API rill_status rill_debug_exit(rill_machine* machine, rill_exit_record* out);

/* Stop before the named instruction. Adding a breakpoint twice names it once,
 * and removing one that is not set reports RILL_E_NOT_FOUND. */
RILL_HOST_API rill_status rill_debug_breakpoint_add(rill_machine* machine,
                                                    uint32_t module_index,
                                                    uint32_t function_index, uint32_t pc);
RILL_HOST_API rill_status rill_debug_breakpoint_remove(rill_machine* machine,
                                                       uint32_t module_index,
                                                       uint32_t function_index, uint32_t pc);
RILL_HOST_API rill_status rill_debug_breakpoint_clear(rill_machine* machine);

/* One frame of a stopped fiber. Unlike a trap's rill_frame, it names the
 * function too, so a debugger can disassemble it or set a breakpoint in it. */
typedef struct rill_debug_frame_info {
  uint32_t struct_size;    /* sizeof(rill_debug_frame_info) */
  uint32_t module_index;   /* Load index of the frame's module */
  uint32_t function_index; /* Function index within that module */
  uint32_t pc;             /* The frame's position: the stopped instruction, or
                            * for a caller the call it is suspended at */
  uint32_t resume_pc;      /* Where the frame resumes: for a caller, the
                            * instruction after that call */
  uint32_t source_id;      /* 0 when no span covers the pc */
  uint32_t span_start;
  uint32_t span_end;
} rill_debug_frame_info;

/* The frames of the fiber the machine stopped on, frame 0 being the one
 * executing. A frame reports where it resumes: the stopped instruction for
 * frame 0, and the call it waits on for the frames beneath it. */
RILL_HOST_API rill_status rill_debug_frame_count(const rill_machine* machine, size_t* out);
RILL_HOST_API rill_status rill_debug_frame(const rill_machine* machine, size_t index,
                                           rill_debug_frame_info* out);
RILL_HOST_API rill_status rill_debug_frame_function(const rill_machine* machine, size_t index,
                                                    char* buf, size_t cap, size_t* len);

typedef enum rill_debug_slot_kind {
  RILL_DEBUG_SLOT_REGISTER = 0,
  RILL_DEBUG_SLOT_LOCAL = 1
} rill_debug_slot_kind;

/* One of a stopped frame's slots. bits holds the raw cell, a 32-bit value in
 * its low half; value_type is the module's slot typing (RMOD value kinds) and
 * has_type is 0 when the module carries none. in_memory is always 0: every
 * register and local is one cell. */
typedef struct rill_debug_slot {
  uint32_t struct_size; /* sizeof(rill_debug_slot) */
  uint32_t value_type;  /* RMOD value kind; see CONTRACT-RMOD */
  uint32_t has_type;
  uint32_t in_memory;
  int64_t bits;
} rill_debug_slot;

RILL_HOST_API rill_status rill_debug_slot_count(const rill_machine* machine, size_t frame,
                                                rill_debug_slot_kind kind, uint32_t* out);
RILL_HOST_API rill_status rill_debug_slot_read(const rill_machine* machine, size_t frame,
                                               rill_debug_slot_kind kind, uint32_t index,
                                               rill_debug_slot* out);


/* ------------------------------------------------------------------------ */
/* Reading a value a stopped program holds (feature "debug", ABI 1.2)       */
/* ------------------------------------------------------------------------ */

/* A slot that holds a reference reports a handle: the number the program
 * itself carries. These verbs read what one points at — a string's bytes, an
 * array's elements, an object's fields — so a debugger can show a value
 * rather than a handle number.
 *
 * This stays within CONTRACT-HOST-008's bounds. Reading happens only while a
 * machine is stopped in debugging, nothing here is writable, no verb hands
 * out an address, and a nested reference comes back as another handle to be
 * read the same way. A handle the program has dropped, or one whose store has
 * exited, reports that it is not alive rather than stale contents. */

/* One value, as the 1.2 verbs report it: a slot, plus the type it was
 * declared with. It is a struct of its own rather than a wider
 * rill_debug_slot, because a 1.1 host passes a 1.1-sized slot and would be
 * refused by a verb that required more (CONTRACT-HOST-006). */
typedef struct rill_debug_value_slot {
  uint32_t struct_size; /* sizeof(rill_debug_value_slot) */
  uint32_t value_type;  /* RMOD value kind; see CONTRACT-RMOD */
  uint32_t has_type;
  uint32_t in_memory;
  /* The type the value was declared with, as rill_type_name reports it, or 0
   * when the module records none for it. A reference is read through this:
   * it is what says a handle holds a List rather than an Iterator. */
  uint32_t type_id;
  int64_t bits;
} rill_debug_value_slot;

/* The type a stopped frame's register or local was declared with, which
 * rill_debug_slot does not carry. Reports 0 for a slot whose module records
 * no type, which is not a failure. */
RILL_HOST_API rill_status rill_debug_slot_type(const rill_machine* machine, size_t frame,
                                               rill_debug_slot_kind kind, uint32_t index,
                                               uint32_t* out);

typedef enum rill_debug_ref_kind {
  RILL_DEBUG_REF_NONE = 0, /* Not a reference, or the null handle */
  RILL_DEBUG_REF_STRING = 1,
  RILL_DEBUG_REF_ARRAY = 2,
  RILL_DEBUG_REF_OBJECT = 3
} rill_debug_ref_kind;

/* What a handle points at. length counts a string's bytes, an array's
 * elements, or an object's readable fields, and is 0 when alive is 0. */
typedef struct rill_debug_value {
  uint32_t struct_size; /* sizeof(rill_debug_value) */
  uint32_t kind;        /* rill_debug_ref_kind */
  uint32_t alive;       /* 0 once the value is collected or its store exited */
  uint32_t type_id;     /* The object's class, or the array's element type */
  uint32_t length;
  uint32_t store_id;    /* Always 0: an isolate has one store */
} rill_debug_value;

/* Describe the value a handle points at. A handle that is not a reference at
 * all reports RILL_E_INVALID_ARGUMENT; the null handle is not a value. */
RILL_HOST_API rill_status rill_debug_value_info(const rill_machine* machine,
                                                int32_t handle,
                                                rill_debug_value* out);

/* The name the program gives a runtime type, as it reads in source. An
 * unnumbered type reports an empty name rather than failing. */
RILL_HOST_API rill_status rill_type_name(const rill_machine* machine, uint32_t type_id,
                                         char* buf, size_t cap, size_t* len);

/* A string's bytes, from `offset`, reported the way every other text verb
 * reports one: `len` is how many bytes remain from `offset` on, and a buffer
 * too small to hold them plus a terminator says so rather than truncating.
 * These are the program's own UTF-8, copied out unvalidated, and a string
 * that holds a zero byte is why `len` and not the terminator bounds it. */
RILL_HOST_API rill_status rill_debug_string_read(const rill_machine* machine,
                                                 int32_t handle, uint32_t offset,
                                                 char* buf, size_t cap, size_t* len);

/* One element of an array, typed by the array's element type. */
RILL_HOST_API rill_status rill_debug_array_element(const rill_machine* machine,
                                                   int32_t handle, uint32_t index,
                                                   rill_debug_value_slot* out);

/* One field of an object, in the order its class declares them. The field's
 * value fills `out`; its name comes back through rill_debug_object_field_name,
 * which reports an empty name for a module that carries none. */
RILL_HOST_API rill_status rill_debug_object_field(const rill_machine* machine,
                                                  int32_t handle, uint32_t index,
                                                  rill_debug_value_slot* out);
RILL_HOST_API rill_status rill_debug_object_field_name(const rill_machine* machine,
                                                       int32_t handle, uint32_t index,
                                                       char* buf, size_t cap, size_t* len);

/* The object a module keeps its own state in (MODULE_INIT), in the isolate that
 * is stopped, by the module's load index. Its fields are read as any other
 * object's are. Reports the null handle for a module that has no state or whose
 * initializer has not yet published it, and RILL_E_NOT_FOUND for an index that
 * names no module. */
RILL_HOST_API rill_status rill_debug_module_state(const rill_machine* machine,
                                                  uint32_t module_index, int32_t* out);

/* The fiber that waits for this one: at an await, or behind a call to an async
 * function that has not awaited yet. Reports -1 when none does, and
 * RILL_E_NOT_FOUND for an id that names no fiber. */
RILL_HOST_API rill_status rill_debug_awaiting_fiber(const rill_machine* machine,
                                                    int32_t fiber_id, int32_t* out);

/* Have the frame and slot verbs read this fiber's frames, until the machine
 * is next driven. The program is not changed. A fiber with no frames reports
 * RILL_E_NOT_FOUND. */
RILL_HOST_API rill_status rill_debug_inspect_fiber(rill_machine* machine, int32_t fiber_id);

typedef enum rill_debug_task_state {
  RILL_DEBUG_TASK_RUNNING = 0,
  RILL_DEBUG_TASK_COMPLETED = 1,
  RILL_DEBUG_TASK_FAULTED = 2
} rill_debug_task_state;

/* Whether the fiber that runs a task has ended. thrown is the handle of what
 * a faulted one threw, or 0 when that is no value of the program's. */
typedef struct rill_debug_task {
  uint32_t struct_size; /* sizeof(rill_debug_task) */
  uint32_t state;       /* rill_debug_task_state */
  int32_t thrown;
} rill_debug_task;

RILL_HOST_API rill_status rill_debug_task_info(const rill_machine* machine, int32_t fiber_id,
                                               rill_debug_task* out);

/* VM-DIAG-013(7-8). Inspect a task handle read from this debug session,
 * even after its worker retires. An invalid or unbound handle reports
 * RILL_E_NOT_FOUND. result has a type only for a materialized success value.
 * Reading neither runs a view nor observes a fault. */
RILL_HOST_API rill_status rill_debug_task_object(const rill_machine* machine, int32_t handle,
                                                 rill_debug_task* out,
                                                 rill_debug_value_slot* result);

/* The number or Boolean a box holds: a scalar where a reference is expected.
 * A handle to anything else reports RILL_E_NOT_FOUND. */
RILL_HOST_API rill_status rill_debug_unbox(const rill_machine* machine, int32_t handle,
                                           rill_debug_value_slot* out);

/* A bigint's decimal digits. A handle to anything else reports
 * RILL_E_NOT_FOUND. */
RILL_HOST_API rill_status rill_debug_bigint_text(const rill_machine* machine, int32_t handle,
                                                 char* buf, size_t cap, size_t* len);

/* A byte buffer, or a view of one. kind is the VM's byte-storage kind
 * (INTRINSIC-013(1)), 0 for a buffer. A handle to anything else reports
 * RILL_E_NOT_FOUND. */
typedef struct rill_debug_bytes {
  uint32_t struct_size; /* sizeof(rill_debug_bytes) */
  uint32_t kind;
  uint32_t length;      /* Elements; bytes for a buffer or a DataView */
  uint32_t byte_offset; /* Of the view in its buffer */
} rill_debug_bytes;

RILL_HOST_API rill_status rill_debug_byte_view(const rill_machine* machine, int32_t handle,
                                               rill_debug_bytes* out);

/* One of its elements: an f64, or an i64 for the two bigint kinds, whose bits
 * are unsigned for BigUint64. Past the end reports RILL_E_NOT_FOUND. */
RILL_HOST_API rill_status rill_debug_byte_element(const rill_machine* machine, int32_t handle,
                                                  uint32_t index, rill_debug_value_slot* out);

#ifdef __cplusplus
}
#endif

#endif /* RILL_HOST_H */
