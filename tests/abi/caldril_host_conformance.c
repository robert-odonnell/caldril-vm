/* Host ABI conformance client (CONTRACT-HOST-ABI).
 *
 * A plain C program that embeds the machine only through caldril/caldril_host.h,
 * proving the header is C and the library needs nothing else. Run without
 * arguments it checks the verbs that need no program; the program scenarios
 * take a compiled module and are driven by HostAbiConformanceTests:
 *
 *   rill_host_conformance console <module>   print through a host console
 *   rill_host_conformance trap <module>      a trap exit record with frames
 *   rill_host_conformance shutdown <module>  shutdown while a request waits
 *   rill_host_conformance late <module>      a completion after the deadline
 *   rill_host_conformance debug <module>     stepping, breakpoints, and frames
 *   rill_host_conformance custom <module>    a service this host defines
 *   rill_host_conformance stdhost <module>   the standard services, opted in
 *
 * The stdhost scenario includes caldril/caldril_stdhost.h as well, because that
 * library's whole claim is that a host which has implemented none of this
 * gets the four standard services working by linking it.
 *
 * Exit code 0 means every check passed; each failed check is printed.
 */

#include "caldril/caldril_host.h"
#include "caldril/caldril_native.h"
#include "caldril/caldril_stdhost.h"
#include "../support/native_isolate_probe.h"

#include <fenv.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__x86_64__) || defined(_M_X64)
#include <xmmintrin.h>
#endif

static int failures = 0;

#define CHECK(condition)                                                        \
  do {                                                                          \
    if (!(condition)) {                                                         \
      fprintf(stderr, "%s:%d: check failed: %s\n", __FILE__, __LINE__, #condition); \
      ++failures;                                                               \
    }                                                                           \
  } while (0)

/* ------------------------------------------------------------------------ */
/* A scripted console service                                               */
/* ------------------------------------------------------------------------ */

#define CONSOLE_WRITE 1u
#define CONSOLE_READ_LINE 4u

typedef struct console_state {
  rill_machine* machine;
  int shutdown_on_read;   /* Request shutdown when a line read arrives */
  char output[256];
  size_t output_len;
  rill_request* held;     /* A line read left unanswered */
  int cancelled;
  int discarded;
  size_t discarded_len;
  int released;
} console_state;

static void console_request(void* userdata, rill_request* request, const rill_request_info* info) {
  console_state* state = (console_state*)userdata;
  if (info->op == CONSOLE_WRITE) {
    /* console.write's text is a variable-length field: a little-endian u32
     * byte length, then that many bytes (CONTRACT-SERVICE-004). A host
     * written straight against the ABI decodes it itself, which is what this
     * harness is here to demonstrate. */
    uint32_t text_len = 0;
    if (info->len < 4) {
      CHECK(rill_request_complete(request, RILL_COMPLETE_ERROR, 2, NULL, 0) == RILL_OK);
      return;
    }
    text_len = (uint32_t)info->bytes[0] | ((uint32_t)info->bytes[1] << 8) |
               ((uint32_t)info->bytes[2] << 16) | ((uint32_t)info->bytes[3] << 24);
    if (text_len > info->len - 4) {
      CHECK(rill_request_complete(request, RILL_COMPLETE_ERROR, 2, NULL, 0) == RILL_OK);
      return;
    }
    if (state->output_len + text_len < sizeof(state->output)) {
      memcpy(state->output + state->output_len, info->bytes + 4, text_len);
      state->output_len += text_len;
    }
    CHECK(rill_request_complete(request, RILL_COMPLETE_RESPONSE, 0, NULL, 0) == RILL_OK);
    return;
  }
  if (info->op == CONSOLE_READ_LINE) {
    state->held = request;
    if (state->shutdown_on_read)
      CHECK(rill_machine_request_shutdown(state->machine) == RILL_OK);
    return;
  }
  CHECK(rill_request_complete(request, RILL_COMPLETE_ERROR, 2, NULL, 0) == RILL_OK);
}

static void console_cancel(void* userdata, rill_request* request) {
  console_state* state = (console_state*)userdata;
  CHECK(request == state->held);
  CHECK(rill_request_is_ended(request) == 1);
  ++state->cancelled;
}

static void console_discarded(void* userdata, const rill_request_info* info,
                              const uint8_t* response, size_t len) {
  console_state* state = (console_state*)userdata;
  (void)response;
  CHECK(info->op == CONSOLE_READ_LINE);
  ++state->discarded;
  state->discarded_len = len;
}

static void console_release(void* userdata) { ++((console_state*)userdata)->released; }

static rill_service_vtable console_vtable(void) {
  rill_service_vtable vtable;
  memset(&vtable, 0, sizeof(vtable));
  vtable.struct_size = sizeof(vtable);
  vtable.on_request = console_request;
  vtable.on_cancel = console_cancel;
  vtable.on_discarded = console_discarded;
  vtable.release = console_release;
  return vtable;
}

/* ------------------------------------------------------------------------ */
/* Helpers                                                                  */
/* ------------------------------------------------------------------------ */

static uint8_t* read_file(const char* path, size_t* len) {
  FILE* file = fopen(path, "rb");
  uint8_t* bytes = NULL;
  long size = 0;
  if (!file)
    return NULL;
  if (fseek(file, 0, SEEK_END) == 0 && (size = ftell(file)) > 0 && fseek(file, 0, SEEK_SET) == 0) {
    bytes = (uint8_t*)malloc((size_t)size);
    if (bytes && fread(bytes, 1, (size_t)size, file) != (size_t)size) {
      free(bytes);
      bytes = NULL;
    }
  }
  fclose(file);
  *len = (size_t)size;
  return bytes;
}

static int load_file(rill_machine* machine, rill_program* program, const char* path) {
  size_t len = 0;
  rill_status status;
  uint8_t* bytes = read_file(path, &len);
  if (!bytes) {
    fprintf(stderr, "cannot read module %s\n", path);
    ++failures;
    return 0;
  }
  status = rill_machine_load_module(machine, bytes, len);
  if (status == RILL_OK && program)
    status = rill_program_load_module(program, bytes, len);
  free(bytes);
  CHECK(status == RILL_OK);
  return status == RILL_OK;
}

/* Load the module, then every module it references from the same directory. */
static int load_graph_into(rill_machine* machine, rill_program* program, const char* path) {
  char directory[512];
  char name[256];
  char reference[800];
  const char* slash = strrchr(path, '/');
  const char* backslash = strrchr(path, '\\');
  size_t directory_len = 0;
  size_t referrer = 0;
  size_t len = 0;
  int attempts = 0;
  if (backslash && (!slash || backslash > slash))
    slash = backslash;
  directory_len = slash ? (size_t)(slash - path) + 1 : 0;
  if (directory_len >= sizeof(directory))
    return 0;
  memcpy(directory, path, directory_len);
  directory[directory_len] = '\0';
  if (!load_file(machine, program, path))
    return 0;
  for (;;) {
    CHECK(rill_machine_unresolved_module(machine, &referrer, name, sizeof(name), &len) == RILL_OK);
    if (len == 0)
      return 1;
    CHECK(referrer <= (size_t)attempts);
    if (++attempts > 8)
      return 0;
    snprintf(reference, sizeof(reference), "%s%s.rmod", directory, name);
    if (!load_file(machine, program, reference))
      return 0;
  }
}

static int load_graph(rill_machine* machine, const char* path) {
  return load_graph_into(machine, NULL, path);
}

// spec: VM-NATIVE-004(1)
static void native_isolates(const char* path, int mode) {
  isolate_probe_state state = {0};
  if (mode == 2)
    state.refuse = 2;
  const rill_native_library library = isolate_probe_library(mode ? &state : NULL);
  rill_machine* machine = NULL;
  rill_exit_record exit = {0};
  exit.struct_size = sizeof(exit);
  if (rill_machine_create(NULL, &machine) != RILL_OK) {
    CHECK(machine != NULL);
    return;
  }
  if (load_graph(machine, path)) {
    // Exercise an allocation of exactly the pre-3.4 struct size.
    rill_native_library* registration = malloc(library.struct_size);
    CHECK(registration != NULL);
    if (!registration) {
      rill_machine_destroy(machine);
      return;
    }
    memcpy(registration, &library, library.struct_size);
    CHECK(rill_native_register(machine, registration) == RILL_OK);
    free(registration);
    CHECK(rill_native_grant(machine, library.name, 1) == RILL_OK);
    CHECK(rill_grant_root(machine, RILL_SERVICE_SPAWN, RILL_RIGHT_INVOKE) == RILL_OK);
    CHECK(rill_machine_select_entry(machine, NULL) == RILL_OK);
    CHECK(rill_machine_run(machine, &exit) == RILL_OK);
    if (exit.status == RILL_EXIT_TRAPPED) {
      char trap[128];
      size_t len = 0;
      CHECK(rill_exit_trap_name(machine, trap, sizeof(trap), &len) == RILL_OK);
      if (len < sizeof(trap))
        printf("trap %.*s\n", (int)len, trap);
    } else {
      CHECK(exit.status == RILL_EXIT_RETURNED);
      printf("returned %d\n", exit.value);
    }
  }
  rill_machine_destroy(machine);
  if (mode)
    CHECK(isolate_probe_finished(&state));
}

typedef enum {
  FP_NEAREST,
  FP_UPWARD,
#if defined(__x86_64__) || defined(_M_X64)
  FP_SSE_UPWARD,
  FP_FLUSH_DENORMALS,
#endif
} fp_mode;

static const fp_mode fp_modes[] = {
  FP_NEAREST, FP_UPWARD,
#if defined(__x86_64__) || defined(_M_X64)
  FP_SSE_UPWARD, FP_FLUSH_DENORMALS,
#endif
};

typedef struct {
  int rounding;
#if defined(__x86_64__) || defined(_M_X64)
  unsigned int mxcsr;
#endif
} fp_state;

static fp_state read_fp_state(void) {
  fp_state state;
  state.rounding = fegetround();
#if defined(__x86_64__) || defined(_M_X64)
  state.mxcsr = _mm_getcsr();
#endif
  return state;
}

static void check_fp_state(fp_state expected) {
  const fp_state current = read_fp_state();
  CHECK(current.rounding == expected.rounding);
#if defined(__x86_64__) || defined(_M_X64)
  CHECK(current.mxcsr == expected.mxcsr);
#endif
}

static void apply_fp_mode(fp_mode mode) {
  switch (mode) {
    case FP_NEAREST: CHECK(fesetround(FE_TONEAREST) == 0); break;
    case FP_UPWARD: CHECK(fesetround(FE_UPWARD) == 0); break;
#if defined(__x86_64__) || defined(_M_X64)
    case FP_SSE_UPWARD: _MM_SET_ROUNDING_MODE(_MM_ROUND_UP); break;
    case FP_FLUSH_DENORMALS: _mm_setcsr(_mm_getcsr() | 0x8040u); break; /* FTZ and DAZ */
#endif
  }
}

static fp_state set_host_fp_state(fp_mode mode) {
  CHECK(fesetenv(FE_DFL_ENV) == 0);
  apply_fp_mode(mode);
#if defined(__x86_64__) || defined(_M_X64)
  _mm_setcsr(_mm_getcsr() | _MM_EXCEPT_DIV_ZERO);
#endif
  return read_fp_state();
}

/* spec: VM-EXEC-018(1), VM-EXEC-019(5) */
static void snapshot_rounding(const char* path) {
  const char* entry = "rounding.ts.result";
  fenv_t saved;
  CHECK(fegetenv(&saved) == 0);
  for (size_t i = 0; i < sizeof(fp_modes) / sizeof(fp_modes[0]); ++i) {
    rill_program* program = NULL;
    rill_machine* fresh = NULL;
    rill_machine* restored = NULL;
    rill_program_init_mode mode = RILL_PROGRAM_INIT_FRESH;
    uint64_t units = 0;
    rill_exit_record exit = {0};
    rill_exit_result expected = {0}, actual = {0};
    exit.struct_size = sizeof(exit);
    expected.struct_size = sizeof(expected);
    actual.struct_size = sizeof(actual);

    CHECK(rill_program_create(NULL, &program) == RILL_OK);
    CHECK(rill_machine_create(NULL, &fresh) == RILL_OK);
    CHECK(load_graph_into(fresh, program, path));
    const fp_state host = set_host_fp_state(fp_modes[i]);
    CHECK(rill_program_prepare(program, entry) == RILL_OK);
    check_fp_state(host);
    CHECK(rill_program_initialization(program, &mode, &units) == RILL_OK);
    CHECK(mode == RILL_PROGRAM_INIT_SNAPSHOT);
    CHECK(rill_machine_select_entry(fresh, entry) == RILL_OK);
    CHECK(rill_machine_create_from_program(program, NULL, &restored) == RILL_OK);

    if (fp_modes[i] != FP_NEAREST) {
      CHECK(rill_machine_begin(fresh) == RILL_E_STATE);
      CHECK(rill_machine_run(fresh, &exit) == RILL_OK);
      CHECK(exit.status == RILL_EXIT_TRAPPED);
      CHECK(exit.trap_code == RILL_TRAP_FLOATING_POINT_ENVIRONMENT);
      check_fp_state(host);
      CHECK(fesetenv(FE_DFL_ENV) == 0);
      CHECK(rill_machine_run(restored, &exit) == RILL_OK);
      CHECK(exit.status == RILL_EXIT_RETURNED);
      rill_machine_destroy(restored);
      rill_machine_destroy(fresh);
      rill_program_release(program);
      continue;
    }
    CHECK(rill_machine_run(fresh, &exit) == RILL_OK);
    CHECK(exit.status == RILL_EXIT_RETURNED);
    check_fp_state(host);
    CHECK(rill_machine_result(fresh, &expected) == RILL_OK);
    CHECK(expected.kind == RILL_RESULT_SCALAR);
    CHECK(expected.value == UINT64_C(0x0008000000000000));
    CHECK(rill_machine_run(restored, &exit) == RILL_OK);
    CHECK(exit.status == RILL_EXIT_RETURNED);
    check_fp_state(host);
    CHECK(rill_machine_result(restored, &actual) == RILL_OK);
    CHECK(actual.kind == RILL_RESULT_SCALAR);
    CHECK(actual.value == expected.value);
    rill_machine_destroy(restored);
    rill_machine_destroy(fresh);
    rill_program_release(program);
  }
  CHECK(fesetenv(&saved) == 0);
}

typedef struct {
  fp_state host;
  fp_mode callback_mode;
} fp_callback;

static void change_fp_state(const fp_callback* callback) {
  check_fp_state(callback->host);
  apply_fp_mode(callback->callback_mode);
#if defined(__x86_64__) || defined(_M_X64)
  _mm_setcsr(_mm_getcsr() ^ _MM_EXCEPT_DIV_ZERO);
#endif
}

static int change_rounding(void* userdata, rill_native_call call) {
  (void)call;
  change_fp_state(userdata);
  return 0;
}

static const char* change_bind_rounding(void* userdata, const rill_machine* machine, uint32_t library) {
  (void)machine;
  (void)library;
  change_fp_state(userdata);
  return NULL;
}

/* spec: VM-EXEC-018(1), VM-EXEC-018(2), VM-EXEC-019(5) */
static void fresh_rounding(const char* path) {
  fenv_t saved;
  CHECK(fegetenv(&saved) == 0);
  for (size_t i = 0; i < sizeof(fp_modes) / sizeof(fp_modes[0]); ++i) {
    fp_callback callback;
    callback.callback_mode = fp_modes[i];
    rill_native_method method = {"IRounding.Change", "v:", 0, change_rounding, &callback};
    const char* rights[] = {"change"};
    rill_native_interface api = {"IRounding", 1, NULL, NULL, &method, 1};
    rill_native_library library = {
        sizeof(library), "test.rounding", 1, rights, 1, &api, 1,
        NULL, change_bind_rounding, &callback, NULL, NULL, NULL};
    rill_machine* machine = NULL;
    rill_exit_record exit = {0};
    rill_exit_result result = {0};
    exit.struct_size = sizeof(exit);
    result.struct_size = sizeof(result);
    CHECK(rill_machine_create(NULL, &machine) == RILL_OK);
    CHECK(load_graph(machine, path));
    CHECK(rill_native_register(machine, &library) == RILL_OK);
    CHECK(rill_native_grant(machine, library.name, 1) == RILL_OK);
    callback.host = set_host_fp_state(FP_NEAREST);
    CHECK(rill_machine_select_entry(machine, NULL) == RILL_OK);
    check_fp_state(callback.host);
    CHECK(rill_machine_run(machine, &exit) == RILL_OK);
    check_fp_state(callback.host);
    if (fp_modes[i] == FP_NEAREST) {
      CHECK(exit.status == RILL_EXIT_RETURNED);
      CHECK(rill_machine_result(machine, &result) == RILL_OK);
      CHECK(result.kind == RILL_RESULT_SCALAR);
      CHECK(result.value == UINT64_C(0x0008000000000000));
    } else {
      CHECK(exit.status == RILL_EXIT_TRAPPED);
      CHECK(exit.trap_code == RILL_TRAP_FLOATING_POINT_ENVIRONMENT);
    }
    rill_machine_destroy(machine);
  }
  CHECK(fesetenv(&saved) == 0);
}

/* spec: CONTRACT-HOST-012(1),
 * CONTRACT-HOST-012(2) */
static void preparation_work(const char* path) {
  const uint32_t thresholds[] = {0, 128, 1};
  uint64_t default_units = 0;
  for (size_t i = 0; i < sizeof(thresholds) / sizeof(thresholds[0]); ++i) {
    rill_machine_options options = {sizeof(options), thresholds[i]};
    rill_program* program = NULL;
    rill_machine* graph = NULL;
    rill_program_init_mode mode = RILL_PROGRAM_INIT_NONE;
    uint64_t units = 0;
    CHECK(rill_program_create(&options, &program) == RILL_OK);
    CHECK(rill_machine_create(NULL, &graph) == RILL_OK);
    CHECK(load_graph_into(graph, program, path));
    CHECK(rill_program_prepare(program, "preparation_work.ts.result") == RILL_OK);
    CHECK(rill_program_initialization(program, &mode, &units) == RILL_OK);
    if (thresholds[i] == 1) {
      char diagnostic[256] = {0};
      size_t length = 0;
      rill_machine* machine = NULL;
      rill_exit_record exit = {0};
      rill_exit_result result = {0};
      exit.struct_size = sizeof(exit);
      result.struct_size = sizeof(result);
      CHECK(mode == RILL_PROGRAM_INIT_FRESH);
      CHECK(units == 0);
      CHECK(rill_program_diagnostic(program, diagnostic, sizeof(diagnostic), &length) == RILL_OK);
      CHECK(strstr(diagnostic, "preparation work allowance of 1048576 units") != NULL);
      CHECK(rill_machine_create_from_program(program, NULL, &machine) == RILL_OK);
      CHECK(rill_machine_run(machine, &exit) == RILL_OK);
      CHECK(exit.status == RILL_EXIT_RETURNED);
      CHECK(rill_machine_result(machine, &result) == RILL_OK);
      CHECK(result.value == UINT64_C(0x4091300000000000)); /* 1100.0 */
      rill_machine_destroy(machine);
    } else {
      CHECK(mode == RILL_PROGRAM_INIT_SNAPSHOT);
      CHECK(units > 0);
      if (thresholds[i] == 0)
        default_units = units;
      else
        CHECK(units == default_units);
    }
    rill_machine_destroy(graph);
    rill_program_release(program);
  }
}

/* A machine with the program loaded and its entry selected, and nothing
 * registered on it yet: what a host holds when it decides what the program it
 * is about to run may reach. */
static rill_machine* prepare_machine(const char* path) {
  rill_machine* machine = NULL;
  char diagnostic[1024];
  size_t len = 0;
  CHECK(rill_machine_create(NULL, &machine) == RILL_OK);
  if (!load_graph(machine, path)) {
    rill_machine_destroy(machine);
    return NULL;
  }
  if (rill_machine_select_entry(machine, NULL) != RILL_OK) {
    rill_machine_diagnostic(machine, diagnostic, sizeof(diagnostic), &len);
    fprintf(stderr, "select_entry failed: %s\n", diagnostic);
    ++failures;
    rill_machine_destroy(machine);
    return NULL;
  }
  return machine;
}

/* The same, with this file's own scripted console registered on it. */
static rill_machine* prepare(const char* path, console_state* console) {
  rill_service_vtable vtable = console_vtable();
  rill_machine* machine = prepare_machine(path);
  if (!machine)
    return NULL;
  console->machine = machine;
  CHECK(rill_service_register(machine, RILL_SERVICE_CONSOLE, &vtable, console) == RILL_OK);
  CHECK(rill_grant_root(machine, RILL_SERVICE_CONSOLE, RILL_RIGHT_READ | RILL_RIGHT_WRITE) ==
        RILL_OK);
  return machine;
}

static rill_exit_record run(rill_machine* machine) {
  rill_exit_record exit_record;
  memset(&exit_record, 0, sizeof(exit_record));
  exit_record.struct_size = sizeof(exit_record);
  CHECK(rill_machine_run(machine, &exit_record) == RILL_OK);
  return exit_record;
}

/* ------------------------------------------------------------------------ */
/* Scenarios                                                                */
/* ------------------------------------------------------------------------ */

/* spec: CONTRACT-HOST-006(4) */
static void selftest(void) {
  rill_machine* machine = NULL;
  rill_machine_options options;
  rill_exit_record exit_record;
  rill_service_vtable vtable = console_vtable();
  rill_context_vtable contexts;
  rill_drive_result drive;
  console_state console;
  const uint8_t garbage[] = {1, 2, 3, 4, 5, 6, 7, 8};
  char small[4];
  char text[256];
  size_t len = 0;
  uint32_t registers = 0;

  CHECK((rill_abi_version() >> 16) == RILL_ABI_VERSION_MAJOR);
  CHECK(rill_has_feature("trace") == 1);
  CHECK(rill_has_feature("debug") == 1);
  CHECK(rill_has_feature("step") == 1);
  CHECK(rill_has_feature("step-poll") == 1);
  CHECK(rill_abi_version() == 0x00050004u);
  CHECK(rill_has_feature("module-origins") == 1);
  CHECK(rill_has_feature("load-details") == 1);
  CHECK(rill_has_feature("trap-stream") == 1);
  CHECK(rill_has_feature("native-isolates") == 1);
  CHECK(rill_has_feature("random-seed") == 1);
  CHECK(rill_has_feature("debug-task-object") == 1);
  // spec: CONTRACT-HOST-006(5)
  CHECK(rill_has_feature("function-origin") == 1);
  CHECK(rill_has_feature("machine-image") == 1);
  CHECK(rill_machine_image_build() && strlen(rill_machine_image_build()) >= 64);
  CHECK(rill_native_call_isolate(0) == 0);
  CHECK(rill_native_call_instance(0) == NULL);
  CHECK(rill_has_feature("trap-details") == 1);
  CHECK(rill_has_feature("host-mailboxes") == 0);
  CHECK(rill_has_feature("requests") == 0);
  CHECK(rill_has_feature(NULL) == 0);

  memset(&options, 0, sizeof(options));
  CHECK(rill_machine_create(&options, &machine) == RILL_E_INVALID_ARGUMENT);
  CHECK(machine == NULL);
  options.struct_size = sizeof(options);
  options.gc_alloc_threshold = 64;
  CHECK(rill_machine_create(&options, &machine) == RILL_OK);
  CHECK(machine != NULL);

  /* Load failures are statuses with a diagnostic. */
  CHECK(rill_machine_load_module(machine, garbage, sizeof(garbage)) == RILL_E_MODULE);
  CHECK(rill_machine_diagnostic(machine, small, sizeof(small), &len) == RILL_E_BUFFER_TOO_SMALL);
  CHECK(len > sizeof(small));
  CHECK(rill_machine_diagnostic(machine, text, sizeof(text), &len) == RILL_OK);
  CHECK(strstr(text, "invalid module") != NULL);
  CHECK(strlen(text) == len);
  CHECK(rill_machine_select_entry(machine, NULL) == RILL_E_MODULE);

  /* With nothing loaded, nothing is unresolved: the answer is the empty text,
   * terminated, in a buffer of any size above zero (found by the sanitizer
   * build: an empty text was copied from a null pointer). */
  {
    size_t referrer = 7;
    text[0] = 'x';
    CHECK(rill_machine_unresolved_module(machine, &referrer, text, sizeof(text), &len) == RILL_OK);
    CHECK(len == 0 && text[0] == '\0' && referrer == 0);
    CHECK(rill_machine_unresolved_module(machine, &referrer, NULL, 0, &len) == RILL_E_BUFFER_TOO_SMALL);
    CHECK(len == 0);
  }

  /* The budgeted drive is its own way to run a machine (HOST-WASM-STEP). Its
   * verbs check their arguments and refuse a machine that has no entry to
   * drive, exactly as run does. */
  memset(&drive, 0, sizeof(drive));
  CHECK(rill_machine_step(machine, 1, &drive) == RILL_E_INVALID_ARGUMENT);
  drive.struct_size = sizeof(drive);
  CHECK(rill_machine_step(NULL, 1, &drive) == RILL_E_INVALID_ARGUMENT);
  CHECK(rill_machine_step(machine, 1, NULL) == RILL_E_INVALID_ARGUMENT);
  /* Nothing is selected, so there is nothing to begin or step. */
  CHECK(rill_machine_begin(machine) == RILL_E_STATE);
  CHECK(rill_machine_step(machine, 1, &drive) == RILL_E_STATE);
  CHECK(rill_machine_poll(machine, &drive) == RILL_E_STATE);
  CHECK(rill_machine_poll(machine, NULL) == RILL_E_INVALID_ARGUMENT);
  memset(&exit_record, 0, sizeof(exit_record));
  exit_record.struct_size = sizeof(exit_record);
  CHECK(rill_machine_exit(machine, &exit_record) == RILL_E_STATE);
  CHECK(rill_machine_begin(NULL) == RILL_E_INVALID_ARGUMENT);

  /* Where isolates run is settled before a drive, and the vtable is read by
   * the size the caller compiled against. */
  memset(&contexts, 0, sizeof(contexts));
  CHECK(rill_machine_set_contexts(machine, &contexts, NULL) == RILL_E_INVALID_ARGUMENT);
  contexts.struct_size = sizeof(contexts);
  CHECK(rill_machine_set_contexts(machine, &contexts, NULL) == RILL_OK);
  CHECK(rill_machine_set_contexts(machine, NULL, NULL) == RILL_OK);
  CHECK(rill_machine_set_contexts(NULL, &contexts, NULL) == RILL_E_INVALID_ARGUMENT);

  /* Reading a value is a debugging verb: it answers only while a machine is
   * stopped in debugging, and never for a machine that is merely loaded. */
  {
    rill_debug_value value;
    memset(&value, 0, sizeof(value));
    value.struct_size = sizeof(value);
    rill_debug_task task = {0};
    rill_debug_value_slot result = {0};
    task.struct_size = sizeof(task);
    result.struct_size = sizeof(result);
    CHECK(rill_debug_task_object(machine, 0, &task, &result) == RILL_E_STATE);
    CHECK(rill_debug_task_object(NULL, 0, &task, &result) == RILL_E_INVALID_ARGUMENT);
    CHECK(rill_debug_value_info(machine, 4, &value) == RILL_E_STATE);
    CHECK(rill_debug_string_read(machine, 6, 0, text, sizeof(text), &len) == RILL_E_STATE);
    CHECK(rill_type_name(machine, 1, text, sizeof(text), &len) == RILL_E_STATE);
    {
      int32_t state = 0;
      CHECK(rill_debug_module_state(machine, 0, &state) == RILL_E_STATE);
      CHECK(rill_debug_module_state(NULL, 0, &state) == RILL_E_INVALID_ARGUMENT);
      CHECK(rill_debug_module_state(machine, 0, NULL) == RILL_E_INVALID_ARGUMENT);
      CHECK(rill_debug_awaiting_fiber(machine, 0, &state) == RILL_E_STATE);
      CHECK(rill_debug_awaiting_fiber(machine, 0, NULL) == RILL_E_INVALID_ARGUMENT);
      CHECK(rill_debug_inspect_fiber(machine, 0) == RILL_E_STATE);
      CHECK(rill_debug_inspect_fiber(NULL, 0) == RILL_E_INVALID_ARGUMENT);
      CHECK(rill_debug_resume_to(machine, 0, 1, NULL) == RILL_E_INVALID_ARGUMENT);
      CHECK(rill_debug_bigint_text(machine, 4, text, sizeof(text), &len) == RILL_E_STATE);
    }
    CHECK(rill_debug_slot_type(machine, 0, RILL_DEBUG_SLOT_LOCAL, 0, &registers) ==
          RILL_E_STATE);
    /* A 1.1-sized slot struct is refused by a 1.2 verb, and the 1.1 verbs go
     * on taking it: a new group defines its own structs (CONTRACT-HOST-006). */
    {
      rill_debug_value_slot narrow;
      memset(&narrow, 0, sizeof(narrow));
      narrow.struct_size = (uint32_t)sizeof(rill_debug_slot);
      CHECK(rill_debug_array_element(machine, 12, 0, &narrow) == RILL_E_INVALID_ARGUMENT);
    }
    /* A null machine is an argument error wherever it appears. */
    CHECK(rill_debug_value_info(NULL, 4, &value) == RILL_E_INVALID_ARGUMENT);
    CHECK(rill_debug_string_read(NULL, 6, 0, text, sizeof(text), &len) ==
          RILL_E_INVALID_ARGUMENT);
  }

  /* Nothing runs before an entry is selected. */
  memset(&exit_record, 0, sizeof(exit_record));
  exit_record.struct_size = sizeof(exit_record);
  CHECK(rill_machine_run(machine, &exit_record) == RILL_E_STATE);
  CHECK(rill_exit_report(machine, text, sizeof(text), &len) == RILL_E_STATE);

  /* Grants stay within each service's rights. */
  CHECK(rill_grant_root(machine, (rill_service_kind)0, RILL_RIGHT_INVOKE) ==
        RILL_E_INVALID_ARGUMENT);
  CHECK(rill_grant_root(machine, RILL_SERVICE_CONSOLE, RILL_RIGHT_INVOKE) ==
        RILL_E_INVALID_ARGUMENT);
  CHECK(rill_grant_root(machine, RILL_SERVICE_CLOCK, RILL_RIGHT_INVOKE | RILL_RIGHT_DELEGATE) ==
        RILL_OK);

  /* One registration per kind; spawn is not a host service. */
  memset(&console, 0, sizeof(console));
  CHECK(rill_service_register(machine, RILL_SERVICE_SPAWN, &vtable, &console) ==
        RILL_E_INVALID_ARGUMENT);
  /* CONTRACT-DISCIPLINE-004(2): kind 6 cannot be registered or granted. */
  {
    const rill_service_operation op = {1, RILL_RIGHT_INVOKE};
    const rill_service_contract contract = {
        sizeof(rill_service_contract), 1, 1, RILL_RIGHT_INVOKE, 1, &op, 0, NULL
    };
    CHECK(rill_service_register(machine, (rill_service_kind)6, &vtable, &console) ==
          RILL_E_INVALID_ARGUMENT);
    CHECK(rill_service_register_contract(machine, 6, &contract, &vtable, &console) ==
          RILL_E_INVALID_ARGUMENT);
    CHECK(rill_grant_root(machine, (rill_service_kind)6, RILL_RIGHT_INVOKE) ==
          RILL_E_INVALID_ARGUMENT);
  }
  CHECK(rill_service_register(machine, RILL_SERVICE_CONSOLE, &vtable, &console) == RILL_OK);
  CHECK(rill_service_register(machine, RILL_SERVICE_CONSOLE, &vtable, &console) == RILL_E_STATE);

  rill_machine_destroy(machine);
  CHECK(console.released == 1);
}

/* ------------------------------------------------------------------------ */
/* A host-defined service (ABI 1.3)                                         */
/*                                                                          */
/* Kind 37 is not a service this project defines: it exists only because    */
/* this host registered a contract for it. Nothing in the machine knows its */
/* operations, its rights, or its name -- the registration is the admission */
/* table, which is what lets a host in another runtime expose its own       */
/* interface to a Caldril program.                                             */
/* ------------------------------------------------------------------------ */

#define CALC_SERVICE 37u
#define CALC_ADD 1u
#define CALC_SHOUT 2u

typedef struct calc_state {
  int requests;
} calc_state;

static uint32_t read_u32(const uint8_t* bytes) {
  return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16) |
         ((uint32_t)bytes[3] << 24);
}

static void write_u32(uint8_t* bytes, uint32_t value) {
  bytes[0] = (uint8_t)value;
  bytes[1] = (uint8_t)(value >> 8);
  bytes[2] = (uint8_t)(value >> 16);
  bytes[3] = (uint8_t)(value >> 24);
}

static void calc_request(void* userdata, rill_request* request, const rill_request_info* info) {
  calc_state* state = (calc_state*)userdata;
  ++state->requests;
  if (info->op == CALC_ADD) {
    uint8_t out[4];
    int32_t sum = 0;
    if (info->len < 8) {
      CHECK(rill_request_complete(request, RILL_COMPLETE_ERROR, 1, NULL, 0) == RILL_OK);
      return;
    }
    sum = (int32_t)read_u32(info->bytes) + (int32_t)read_u32(info->bytes + 4);
    write_u32(out, (uint32_t)sum);
    CHECK(rill_request_complete(request, RILL_COMPLETE_RESPONSE, 0, out, sizeof(out)) == RILL_OK);
    return;
  }
  if (info->op == CALC_SHOUT) {
    /* A length-prefixed string in, a length-prefixed string out, uppercased
     * (CONTRACT-SERVICE-004). The host owns this layout: it wrote the
     * contract the Caldril client was generated from. */
    uint8_t out[64];
    uint32_t text_len = 0;
    uint32_t index = 0;
    if (info->len < 4) {
      CHECK(rill_request_complete(request, RILL_COMPLETE_ERROR, 1, NULL, 0) == RILL_OK);
      return;
    }
    text_len = read_u32(info->bytes);
    if (text_len > info->len - 4 || text_len > sizeof(out) - 4) {
      CHECK(rill_request_complete(request, RILL_COMPLETE_ERROR, 1, NULL, 0) == RILL_OK);
      return;
    }
    write_u32(out, text_len);
    for (index = 0; index < text_len; ++index) {
      const uint8_t value = info->bytes[4 + index];
      out[4 + index] = (value >= 'a' && value <= 'z') ? (uint8_t)(value - 32) : value;
    }
    CHECK(rill_request_complete(
              request, RILL_COMPLETE_RESPONSE, 0, out, (size_t)(4 + text_len)) == RILL_OK);
    return;
  }
  CHECK(rill_request_complete(request, RILL_COMPLETE_ERROR, 1, NULL, 0) == RILL_OK);
}

static rill_service_vtable calc_vtable(void) {
  rill_service_vtable vtable;
  memset(&vtable, 0, sizeof(vtable));
  vtable.struct_size = sizeof(vtable);
  vtable.on_request = calc_request;
  return vtable;
}

static const rill_service_operation calc_operations[] = {
  {CALC_ADD, RILL_RIGHT_INVOKE},
  {CALC_SHOUT, RILL_RIGHT_WRITE}
};

static rill_service_contract calc_contract(void) {
  rill_service_contract contract;
  memset(&contract, 0, sizeof(contract));
  contract.struct_size = sizeof(contract);
  contract.contract_id = 0xCA1CADD1u;
  contract.version = 1u;
  contract.rights_domain = RILL_RIGHT_INVOKE | RILL_RIGHT_WRITE | RILL_RIGHT_DELEGATE;
  contract.operation_count = (uint32_t)(sizeof(calc_operations) / sizeof(calc_operations[0]));
  contract.operations = calc_operations;
  return contract;
}

/* CONTRACT-SERVICE-004(15), (16), CONTRACT-HOST-005: which operations wait.
 * Every contract here is registered under a kind of its own, or refused. */
static void waiting_operations(rill_machine* machine, const rill_service_vtable* vtable) {
  static const uint32_t unknown[] = {CALC_ADD, 99};
  static const uint32_t shout[] = {CALC_SHOUT};
  static const uint32_t read_line[] = {CONSOLE_READ_LINE};
  static const rill_service_operation console[] = {{1, RILL_RIGHT_WRITE}, {CONSOLE_READ_LINE, RILL_RIGHT_READ}};
  rill_service_contract contract = calc_contract();
  calc_state calc;
  memset(&calc, 0, sizeof(calc));
  CHECK(rill_has_feature("service-waits") == 1);

  contract.waiting_count = 2;
  contract.waiting_operations = unknown;
  CHECK(rill_service_register_contract(machine, 40, &contract, vtable, &calc) == RILL_E_INVALID_ARGUMENT);
  contract.waiting_operations = NULL;
  CHECK(rill_service_register_contract(machine, 40, &contract, vtable, &calc) == RILL_E_INVALID_ARGUMENT);
  contract.waiting_count = 1;
  contract.waiting_operations = shout;
  contract.struct_size = (uint32_t)offsetof(rill_service_contract, waiting_operations);
  CHECK(rill_service_register_contract(machine, 40, &contract, vtable, &calc) == RILL_E_INVALID_ARGUMENT);
  contract.struct_size = (uint32_t)sizeof(contract);
  CHECK(rill_service_register_contract(machine, 40, &contract, vtable, &calc) == RILL_OK);

  /* The published console contract says that readLine waits, and nothing else. */
  contract.contract_id = 1999118142u;
  contract.version = 3;
  contract.rights_domain = RILL_RIGHT_READ | RILL_RIGHT_WRITE;
  contract.operations = console;
  contract.waiting_count = 0;
  contract.waiting_operations = NULL;
  CHECK(rill_service_register_contract(machine, 41, &contract, vtable, &calc) == RILL_E_INVALID_ARGUMENT);
  contract.waiting_count = 1;
  contract.waiting_operations = read_line;
  CHECK(rill_service_register_contract(machine, 41, &contract, vtable, &calc) == RILL_OK);
  contract.struct_size = (uint32_t)offsetof(rill_service_contract, waiting_count);
  CHECK(rill_service_register_contract(machine, 42, &contract, vtable, &calc) == RILL_OK);
}

static void custom_scenario(const char* path) {
  console_state console;
  calc_state calc;
  rill_machine* machine;
  rill_exit_record exit_record;
  rill_service_vtable vtable = calc_vtable();
  rill_service_contract contract = calc_contract();
  static const rill_service_operation unreachable[] = {{CALC_ADD, RILL_RIGHT_READ}};
  rill_service_contract bad = contract;

  memset(&console, 0, sizeof(console));
  memset(&calc, 0, sizeof(calc));
  machine = prepare(path, &console);
  if (!machine)
    return;

  /* Nothing has registered this kind, so there is no contract to say which
   * rights a grant for it may carry, and no grant can be made. */
  CHECK(rill_grant_root(machine, (rill_service_kind)CALC_SERVICE, RILL_RIGHT_INVOKE) ==
        RILL_E_INVALID_ARGUMENT);

  /* An operation admitting a right the contract's own domain excludes would
   * describe an operation no grant for this service could ever reach. */
  bad.operations = unreachable;
  bad.operation_count = 1u;
  CHECK(rill_service_register_contract(machine, (uint8_t)CALC_SERVICE, &bad, &vtable, &calc) ==
        RILL_E_INVALID_ARGUMENT);

  waiting_operations(machine, &vtable);

  /* The layout before ABI 4.3 ends before the list, and is still accepted. */
  contract.struct_size = (uint32_t)offsetof(rill_service_contract, waiting_count);
  CHECK(rill_service_register_contract(
            machine, (uint8_t)CALC_SERVICE, &contract, &vtable, &calc) == RILL_OK);
  /* One registration per kind, host-defined or not. */
  CHECK(rill_service_register_contract(
            machine, (uint8_t)CALC_SERVICE, &contract, &vtable, &calc) == RILL_E_STATE);

  /* read is outside the domain this contract declared. */
  CHECK(rill_grant_root(machine, (rill_service_kind)CALC_SERVICE, RILL_RIGHT_READ) ==
        RILL_E_INVALID_ARGUMENT);
  CHECK(rill_grant_root(machine, (rill_service_kind)CALC_SERVICE,
                        RILL_RIGHT_INVOKE | RILL_RIGHT_WRITE) == RILL_OK);

  exit_record = run(machine);
  CHECK(exit_record.status == RILL_EXIT_RETURNED);
  CHECK(exit_record.value == 42);
  CHECK(calc.requests == 2);
  rill_machine_destroy(machine);
  CHECK(console.released == 1);
}

/* ------------------------------------------------------------------------ */
/* The standard services, taken from rill_stdhost                           */
/* ------------------------------------------------------------------------ */

/* What this host keeps of the program's output. Standard output belongs to
 * the test runner, so the console is told to hand the bytes here instead --
 * the same door a debug adapter or a windowed host uses. */
typedef struct stdhost_output {
  char text[256];
  size_t len;
  int released;
} stdhost_output;

static void stdhost_write(void* userdata, const char* bytes, size_t len) {
  stdhost_output* out = (stdhost_output*)userdata;
  if (out->len + len <= sizeof(out->text)) {
    memcpy(out->text + out->len, bytes, len);
    out->len += len;
  }
}

static void stdhost_release(void* userdata) { ++((stdhost_output*)userdata)->released; }

/* A host that implements no service of its own: it links rill_stdhost, opts
 * in to the four standard services, grants the rights it is willing to give,
 * and runs. The program prints, asks the clock for the time, and counts the
 * arguments this host handed it, so its exit value proves that three
 * services registered through the public header answered. */
static void stdhost_scenario(const char* path) {
  static const char* const program_args[] = {"alpha", "beta", "gamma"};
  stdhost_output out;
  rill_stdhost_console_options console;
  rill_stdhost_console_options unknown;
  rill_machine* machine;
  rill_exit_record exit_record;

  memset(&out, 0, sizeof(out));
  memset(&console, 0, sizeof(console));
  console.struct_size = sizeof(console);
  console.write = stdhost_write;
  console.release = stdhost_release;
  console.userdata = &out;
  /* This process's standard input belongs to whoever started it. */
  console.close_standard_input = 1;

  machine = prepare_machine(path);
  if (!machine)
    return;

  /* An options struct from a header this library does not know is refused
   * rather than read past its end. */
  unknown = console;
  unknown.struct_size = (uint32_t)(sizeof(unknown) + 8u);
  CHECK(rill_stdhost_register_console(machine, &unknown) == RILL_E_INVALID_ARGUMENT);
  CHECK(rill_stdhost_register_console(NULL, &console) == RILL_E_INVALID_ARGUMENT);
  CHECK(rill_stdhost_register_args(machine, -1, program_args) == RILL_E_INVALID_ARGUMENT);

  CHECK(rill_stdhost_register_console(machine, &console) == RILL_OK);
  /* One registration per kind, whoever supplies the service. */
  CHECK(rill_stdhost_register_console(machine, NULL) == RILL_E_STATE);
  CHECK(rill_stdhost_register_file_system(machine) == RILL_OK);
  CHECK(rill_stdhost_register_clock(machine) == RILL_OK);
  CHECK(rill_stdhost_register_fixed_clock(machine, 0) == RILL_E_STATE);
  CHECK(rill_stdhost_register_args(machine, 3, program_args) == RILL_OK);

  /* Registering is not granting: the file system is registered and reaches
   * nothing, because no grant for it was made. */
  CHECK(rill_grant_root(machine, RILL_SERVICE_CONSOLE, RILL_RIGHT_WRITE) == RILL_OK);
  CHECK(rill_grant_root(machine, RILL_SERVICE_CLOCK, RILL_RIGHT_INVOKE) == RILL_OK);
  CHECK(rill_grant_root(machine, RILL_SERVICE_ARGS, RILL_RIGHT_INVOKE) == RILL_OK);

  exit_record = run(machine);
  CHECK(exit_record.status == RILL_EXIT_RETURNED);
  CHECK(exit_record.value == 3);
  CHECK(out.len == 3 && memcmp(out.text, "42\n", 3) == 0);

  rill_machine_destroy(machine);
  /* The console, the file worker and the argument list were the machine's to
   * free, and freeing them released what this host lent the console. */
  CHECK(out.released == 1);
}

static void console_scenario(const char* path) {
  console_state console;
  rill_machine* machine;
  rill_exit_record exit_record;
  memset(&console, 0, sizeof(console));
  machine = prepare(path, &console);
  if (!machine)
    return;
  exit_record = run(machine);
  CHECK(exit_record.status == RILL_EXIT_RETURNED);
  CHECK(exit_record.value == 7);
  CHECK(console.output_len == 3 && memcmp(console.output, "42\n", 3) == 0);
  rill_machine_destroy(machine);
  CHECK(console.released == 1);
}

/* CONTRACT-HOST-015(1),(3),(6): the borrowed string is terminated on
 * entry to the callback and can be copied by the host. */
typedef struct trap_stream_state {
  size_t count;
  char record[RILL_TRAP_DETAILS_MAX_BYTES + 1];
} trap_stream_state;

static void collect_trap(void* userdata, const char* json, size_t len) {
  trap_stream_state* state = userdata;
  ++state->count;
  CHECK(len <= RILL_TRAP_DETAILS_MAX_BYTES);
  if (len <= RILL_TRAP_DETAILS_MAX_BYTES) {
    CHECK(json[len] == 0);
    CHECK(strlen(json) == len);
    memcpy(state->record, json, len + 1);
  }
}

static void trap_scenario(const char* path) {
  console_state console;
  rill_machine* machine;
  rill_exit_record exit_record;
  rill_frame frame;
  char text[1024];
  size_t len = 0;
  trap_stream_state stream = {0};
  trap_stream_state removed = {0};
  const char* prefix = "{\"type\":\"trap\",\"isolate\":1,\"parent\":null,";
  memset(&console, 0, sizeof(console));
  machine = prepare(path, &console);
  if (!machine)
    return;
  CHECK(rill_machine_set_trap_stream(NULL, collect_trap, &stream) == RILL_E_INVALID_ARGUMENT);
  CHECK(rill_machine_set_trap_stream(machine, collect_trap, &stream) == RILL_OK);
  exit_record = run(machine);
  CHECK(stream.count == 1);
  CHECK(strncmp(stream.record, prefix, strlen(prefix)) == 0);
  CHECK(rill_machine_set_trap_stream(machine, NULL, NULL) == RILL_E_STATE);
  CHECK(rill_exit_trap_details(machine, text, sizeof(text), &len) == RILL_OK);
  CHECK(strcmp(stream.record + strlen(prefix), text + 1) == 0);
  CHECK(strstr(text, "\"joined\":null") != NULL);
  CHECK(exit_record.status == RILL_EXIT_TRAPPED);
  CHECK(exit_record.frame_count >= 2);
  CHECK(rill_exit_trap_name(machine, text, sizeof(text), &len) == RILL_OK);
  CHECK(strcmp(text, "DivByZero") == 0);
  CHECK(rill_exit_frame_function(machine, 0, text, sizeof(text), &len) == RILL_OK);
  CHECK(strcmp(text, "divide") == 0);
  CHECK(rill_exit_frame_function(machine, 1, text, sizeof(text), &len) == RILL_OK);
  CHECK(strcmp(text, "main") == 0);
  memset(&frame, 0, sizeof(frame));
  frame.struct_size = sizeof(frame);
  CHECK(rill_exit_frame(machine, 0, &frame) == RILL_OK);
  CHECK(frame.module_index == 0);
  CHECK(rill_exit_frame(machine, exit_record.frame_count, &frame) == RILL_E_INVALID_ARGUMENT);
  CHECK(rill_exit_report(machine, text, sizeof(text), &len) == RILL_OK);
  CHECK(strncmp(text, "trap DivByZero: ", 16) == 0);
  CHECK(strstr(text, "at divide") != NULL);
  /* A machine runs once. */
  CHECK(rill_machine_run(machine, &exit_record) == RILL_E_STATE);
  rill_machine_destroy(machine);
  CHECK(stream.count == 1);

  machine = prepare(path, &console);
  if (!machine)
    return;
  stream.count = 0;
  CHECK(rill_machine_set_trap_stream(machine, collect_trap, &removed) == RILL_OK);
  CHECK(rill_machine_set_trap_stream(machine, NULL, NULL) == RILL_OK);
  CHECK(rill_machine_set_trap_stream(machine, collect_trap, &stream) == RILL_OK);
  CHECK(rill_debug_begin(machine) == RILL_OK);
  CHECK(rill_machine_set_trap_stream(machine, NULL, NULL) == RILL_E_STATE);
  {
    rill_debug_stop stop = {0};
    stop.struct_size = sizeof(stop);
    CHECK(rill_debug_resume(machine, &stop) == RILL_OK);
    CHECK(stop.reason == RILL_DEBUG_EXITED);
    CHECK(stream.count == 1);
    CHECK(rill_debug_exit(machine, &exit_record) == RILL_OK);
    CHECK(exit_record.status == RILL_EXIT_TRAPPED);
    CHECK(stream.count == 1);
    CHECK(removed.count == 0);
  }
  rill_machine_destroy(machine);
}

// spec: CONTRACT-HOST-004(7), VM-DIAG-007(4)
// The browser comparison supplies the same source-compiled graph here.
static void trap_details_scenario(const char* path) {
  rill_machine* machine = prepare_machine(path);
  char text[RILL_TRAP_DETAILS_MAX_BYTES + 1] = {0};
  size_t len = 0;
  size_t actual = 0;
  if (!machine)
    return;
  CHECK(rill_exit_trap_details(machine, NULL, 0, &len) == RILL_E_STATE);
  CHECK(run(machine).status == RILL_EXIT_TRAPPED);
  CHECK(rill_exit_trap_details(machine, NULL, 0, &len) == RILL_E_BUFFER_TOO_SMALL);
  CHECK(len > 0 && len <= RILL_TRAP_DETAILS_MAX_BYTES);
  CHECK(rill_exit_trap_details(machine, text, sizeof(text), &actual) == RILL_OK);
  CHECK(len == actual && actual == strlen(text));
  CHECK(strstr(text, "\"name\":") && strstr(text, "\"code\":") && strstr(text, "\"message\":"));
  puts(text);
  rill_machine_destroy(machine);
}

/* ABI 2.1: a program-defined error code reports
 * RILL_TRAP_PROGRAM_CODE with its display name. */
static void program_code_scenario(const char* path) {
  console_state console;
  rill_machine* machine;
  rill_exit_record exit_record;
  char text[1024];
  size_t len = 0;
  const char* suffix = ".Api.Failure";
  memset(&console, 0, sizeof(console));
  machine = prepare(path, &console);
  if (!machine)
    return;
  exit_record = run(machine);
  CHECK(exit_record.status == RILL_EXIT_TRAPPED);
  CHECK(RILL_TRAP_PROGRAM_CODE == 31u);
  CHECK(exit_record.trap_code == RILL_TRAP_PROGRAM_CODE);
  CHECK(rill_exit_trap_name(machine, text, sizeof(text), &len) == RILL_OK);
  CHECK(len > strlen(suffix) && strcmp(text + len - strlen(suffix), suffix) == 0);
  CHECK(rill_exit_report(machine, text, sizeof(text), &len) == RILL_OK);
  CHECK(strncmp(text, "trap ", 5) == 0);
  CHECK(strstr(text, ".Api.Failure: it failed") != NULL);
  rill_machine_destroy(machine);
}

static void shutdown_scenario(const char* path) {
  console_state console;
  rill_machine* machine;
  rill_exit_record exit_record;
  trap_stream_state stream = {0};
  memset(&console, 0, sizeof(console));
  console.shutdown_on_read = 1;
  machine = prepare(path, &console);
  if (!machine)
    return;
  CHECK(rill_machine_set_trap_stream(machine, collect_trap, &stream) == RILL_OK);
  exit_record = run(machine);
  CHECK(exit_record.status == RILL_EXIT_SHUTDOWN);
  CHECK(console.held != NULL);
  CHECK(console.cancelled == 1);
  if (console.held) {
    const uint8_t line[] = {'x'};
    CHECK(rill_request_complete(console.held, RILL_COMPLETE_RESPONSE, 0, line, sizeof(line)) ==
          RILL_E_ENDED);
    CHECK(console.discarded == 1);
  }
  rill_machine_destroy(machine);
  CHECK(console.released == 1);
  CHECK(stream.count == 0); /* CONTRACT-HOST-015(2) */
}

/* A task that faults with nobody joining it: the exit record
 * is TRAPPED with the fault's code and message, and the report ends by saying
 * the fiber was never joined. With shutdown_on_read the host asks the machine
 * to stop while the entry waits on a read, after the task faulted: the fault
 * still outranks the shutdown, so the status is TRAPPED, not SHUTDOWN. */
static void task_fault_scenario(const char* path, int shutdown_on_read) {
  console_state console;
  rill_machine* machine;
  rill_exit_record exit_record;
  char text[1024];
  size_t len = 0;
  memset(&console, 0, sizeof(console));
  console.shutdown_on_read = shutdown_on_read;
  machine = prepare(path, &console);
  if (!machine)
    return;
  exit_record = run(machine);
  CHECK(exit_record.status == RILL_EXIT_TRAPPED);
  CHECK(exit_record.frame_count >= 1);
  CHECK(rill_exit_trap_name(machine, text, sizeof(text), &len) == RILL_OK);
  CHECK(strcmp(text, "AssertFail") == 0);
  CHECK(rill_exit_message(machine, text, sizeof(text), &len) == RILL_OK);
  CHECK(strcmp(text, "lost task") == 0);
  CHECK(rill_exit_report(machine, text, sizeof(text), &len) == RILL_OK);
  CHECK(strncmp(text, "trap AssertFail: lost task\n", 27) == 0);
  CHECK(strstr(text, "\nfiber 1 faulted and was never joined\n") != NULL);
  if (shutdown_on_read) {
    CHECK(console.held != NULL);
    CHECK(console.cancelled == 1);
  } else {
    CHECK(console.output_len == 3 && memcmp(console.output, "42\n", 3) == 0);
  }
  rill_machine_destroy(machine);
}

static void late_scenario(const char* path) {
  console_state console;
  rill_machine* machine;
  rill_exit_record exit_record;
  rill_request_info info;
  const uint8_t line[] = {'l', 'a', 't', 'e'};
  memset(&console, 0, sizeof(console));
  machine = prepare(path, &console);
  if (!machine)
    return;
  exit_record = run(machine);
  /* The program returns its request's result error: DeadlineExceeded. */
  CHECK(exit_record.status == RILL_EXIT_RETURNED);
  CHECK(exit_record.value == -5);
  CHECK(console.cancelled == 1);
  CHECK(console.held != NULL);
  rill_machine_destroy(machine);
  /* The held handle outlives the machine; so does the service. */
  CHECK(console.released == 0);
  if (console.held) {
    memset(&info, 0, sizeof(info));
    info.struct_size = sizeof(info);
    CHECK(rill_request_get_info(console.held, &info) == RILL_OK);
    CHECK(info.op == CONSOLE_READ_LINE);
    CHECK(info.service == RILL_SERVICE_CONSOLE);
    CHECK(rill_request_complete(console.held, RILL_COMPLETE_RESPONSE, 0, line, sizeof(line)) ==
          RILL_E_ENDED);
  }
  CHECK(console.discarded == 1);
  CHECK(console.discarded_len == sizeof(line));
  CHECK(console.released == 1);
}

/* Debugging: stepping, breakpoints, frames, and slots (CONTRACT-HOST-ABI). */
static void debug_scenario(const char* path) {
  console_state console;
  rill_machine* machine;
  rill_exit_record exit_record;
  rill_debug_stop stop;
  rill_debug_frame_info frame;
  rill_debug_span span;
  rill_debug_slot slot;
  char text[1024];
  size_t modules = 0;
  size_t functions = 0;
  size_t spans = 0;
  size_t frames = 0;
  size_t len = 0;
  uint32_t registers = 0;
  uint32_t breakpoint_pc = 0;
  uint32_t breakpoint_function = 0;
  uint32_t first_pc = 0;
  int steps = 0;
  int saw_breakpoint = 0;
  memset(&console, 0, sizeof(console));
  machine = prepare(path, &console);
  if (!machine)
    return;

  CHECK(rill_has_feature("debug") == 1);

  /* The program describes itself once its entry is selected. */
  CHECK(rill_module_count(machine, &modules) == RILL_OK);
  CHECK(modules >= 1);
  CHECK(rill_module_name(machine, 0, text, sizeof(text), &len) == RILL_OK);
  CHECK(strlen(text) == len && len > 0);
  CHECK(rill_module_name(machine, (uint32_t)modules, text, sizeof(text), &len) ==
        RILL_E_INVALID_ARGUMENT);
  CHECK(rill_function_count(machine, 0, &functions) == RILL_OK);
  CHECK(functions >= 1);
  CHECK(rill_function_module_name(machine, 0, 0, text, sizeof(text), &len) == RILL_OK);
  CHECK(strlen(text) == len && len > 0);
  CHECK(rill_function_module_name(machine, 0, (uint32_t)functions, text, sizeof(text), &len) ==
        RILL_E_INVALID_ARGUMENT);

  /* A debug verb is refused until the host asks for debugging. */
  memset(&stop, 0, sizeof(stop));
  stop.struct_size = sizeof(stop);
  CHECK(rill_debug_step(machine, &stop) == RILL_E_STATE);
  CHECK(rill_debug_frame_count(machine, &frames) == RILL_E_STATE);
  CHECK(rill_debug_breakpoint_add(machine, 0, 0, 0) == RILL_E_STATE);

  CHECK(rill_debug_begin(machine) == RILL_OK);
  CHECK(rill_debug_begin(machine) == RILL_E_STATE);
  /* A debugged machine is not run; it is driven. */
  memset(&exit_record, 0, sizeof(exit_record));
  exit_record.struct_size = sizeof(exit_record);
  CHECK(rill_machine_run(machine, &exit_record) == RILL_E_STATE);
  /* Its outcome cannot be collected before it ends. */
  CHECK(rill_debug_exit(machine, &exit_record) == RILL_E_STATE);

  /* A breakpoint names a boundary within a function's code. */
  CHECK(rill_debug_breakpoint_add(machine, 0, 0, 0xffffu) == RILL_E_INVALID_ARGUMENT);
  CHECK(rill_debug_breakpoint_remove(machine, 0, 0, 0) == RILL_E_NOT_FOUND);

  /* One instruction at a time, from the entry's first boundary. */
  memset(&stop, 0, sizeof(stop));
  stop.struct_size = sizeof(stop);
  CHECK(rill_debug_step(machine, &stop) == RILL_OK);
  CHECK(stop.reason == RILL_DEBUG_STEPPED);
  CHECK(stop.frame_depth >= 1);
  CHECK(stop.opcode_name != NULL && stop.opcode_name[0] != '\0');
  first_pc = stop.pc;

  /* The stopped fiber's frames and slots read back. */
  CHECK(rill_debug_frame_count(machine, &frames) == RILL_OK);
  CHECK(frames == stop.frame_depth);
  memset(&frame, 0, sizeof(frame));
  frame.struct_size = sizeof(frame);
  CHECK(rill_debug_frame(machine, 0, &frame) == RILL_OK);
  CHECK(frame.module_index == stop.module_index);
  CHECK(frame.function_index == stop.function_index);
  CHECK(rill_debug_frame(machine, frames, &frame) == RILL_E_INVALID_ARGUMENT);
  CHECK(rill_debug_frame_function(machine, 0, text, sizeof(text), &len) == RILL_OK);
  CHECK(strlen(text) == len && len > 0);
  CHECK(rill_debug_slot_count(machine, 0, RILL_DEBUG_SLOT_REGISTER, &registers) == RILL_OK);
  CHECK(registers > 0);
  memset(&slot, 0, sizeof(slot));
  slot.struct_size = sizeof(slot);
  CHECK(rill_debug_slot_read(machine, 0, RILL_DEBUG_SLOT_REGISTER, 0, &slot) == RILL_OK);
  CHECK(rill_debug_slot_read(machine, 0, RILL_DEBUG_SLOT_REGISTER, registers, &slot) ==
        RILL_E_INVALID_ARGUMENT);

  /* A span names the source a program counter came from, and the module
   * names the document that source lives in. */
  CHECK(rill_function_span_count(machine, 0, stop.function_index, &spans) == RILL_OK);
  CHECK(spans >= 1);
  if (spans >= 1) {
    memset(&span, 0, sizeof(span));
    span.struct_size = sizeof(span);
    CHECK(rill_function_span(machine, 0, stop.function_index, spans - 1, &span) == RILL_OK);
    CHECK(span.pc_end > span.pc_start);
    CHECK(span.source_id != 0);
    CHECK(rill_module_source_path(machine, 0, span.source_id, text, sizeof(text), &len) ==
          RILL_OK);
    CHECK(strstr(text, "debug") != NULL);
    CHECK(rill_module_source_path(machine, 0, 0, text, sizeof(text), &len) ==
          RILL_E_INVALID_ARGUMENT);
    /* The last span's first instruction is a boundary a resume can stop at. */
    breakpoint_pc = span.pc_start;
    breakpoint_function = stop.function_index;
  }

  /* A slot that holds a reference reads through to what it points at: a
   * string's bytes, an array's elements, an object's fields. Which of those
   * the fixture holds depends on the program, so the scenario checks the
   * shape of every answer rather than one value in particular. */
  {
    rill_debug_value value;
    rill_debug_value_slot part;
    uint32_t declared = 0;
    uint32_t locals = 0;
    uint32_t index = 0;

    memset(&value, 0, sizeof(value));
    value.struct_size = sizeof(value);
    /* The null handle is not a value, and neither is a plain number. */
    CHECK(rill_debug_value_info(machine, 0, &value) == RILL_E_INVALID_ARGUMENT);
    /* A type the program does not number has no name, which is not a failure. */
    CHECK(rill_type_name(machine, 0xffffffu, text, sizeof(text), &len) == RILL_OK);
    CHECK(len == 0);

    CHECK(rill_debug_slot_count(machine, 0, RILL_DEBUG_SLOT_LOCAL, &locals) == RILL_OK);
    for (index = 0; index < locals; ++index) {
      memset(&slot, 0, sizeof(slot));
      slot.struct_size = sizeof(slot);
      if (rill_debug_slot_read(machine, 0, RILL_DEBUG_SLOT_LOCAL, index, &slot) != RILL_OK)
        continue;
      /* Every slot answers for the type it was declared with, which
       * rill_debug_slot does not carry. */
      CHECK(rill_debug_slot_type(machine, 0, RILL_DEBUG_SLOT_LOCAL, index, &declared) ==
            RILL_OK);
      /* Every local is one cell. */
      CHECK(slot.in_memory == 0);
      if (slot.bits == 0 || !slot.has_type)
        continue;
      memset(&value, 0, sizeof(value));
      value.struct_size = sizeof(value);
      if (rill_debug_value_info(machine, (int32_t)slot.bits, &value) != RILL_OK)
        continue;
      CHECK(value.kind != RILL_DEBUG_REF_NONE);
      if (!value.alive) {
        CHECK(value.length == 0);
        continue;
      }
      if (value.kind == RILL_DEBUG_REF_STRING) {
        CHECK(rill_debug_string_read(machine, (int32_t)slot.bits, 0, text, sizeof(text),
                                     &len) == RILL_OK);
        CHECK(len == value.length);
        /* Reading from the end gives nothing, not an error. */
        CHECK(rill_debug_string_read(machine, (int32_t)slot.bits, value.length, text,
                                     sizeof(text), &len) == RILL_OK);
        CHECK(len == 0);
      } else if (value.kind == RILL_DEBUG_REF_ARRAY) {
        if (value.length > 0) {
          memset(&part, 0, sizeof(part));
          part.struct_size = sizeof(part);
          CHECK(rill_debug_array_element(machine, (int32_t)slot.bits, 0, &part) == RILL_OK);
          CHECK(part.has_type == 1);
        }
        memset(&part, 0, sizeof(part));
        part.struct_size = sizeof(part);
        CHECK(rill_debug_array_element(machine, (int32_t)slot.bits, value.length, &part) ==
              RILL_E_INVALID_ARGUMENT);
      } else if (value.kind == RILL_DEBUG_REF_OBJECT && value.length > 0) {
        memset(&part, 0, sizeof(part));
        part.struct_size = sizeof(part);
        CHECK(rill_debug_object_field(machine, (int32_t)slot.bits, 0, &part) == RILL_OK);
        CHECK(rill_debug_object_field_name(machine, (int32_t)slot.bits, 0, text, sizeof(text),
                                           &len) == RILL_OK);
        memset(&part, 0, sizeof(part));
        part.struct_size = sizeof(part);
        CHECK(rill_debug_object_field(machine, (int32_t)slot.bits, value.length, &part) ==
              RILL_E_INVALID_ARGUMENT);
      }
      /* Whatever it holds, the machine names its type. */
      CHECK(rill_type_name(machine, value.type_id, text, sizeof(text), &len) == RILL_OK);
    }
  }

  /* This program's modules keep no state of their own; no module is last. */
  {
    int32_t state = -1;
    CHECK(rill_debug_module_state(machine, 0, &state) == RILL_OK && state == 0);
    CHECK(rill_debug_module_state(machine, UINT32_MAX, &state) == RILL_E_NOT_FOUND);
    /* Nothing waits for the only fiber, and reading it again reads the same. */
    CHECK(rill_debug_awaiting_fiber(machine, stop.fiber_id, &state) == RILL_OK && state == -1);
    CHECK(rill_debug_awaiting_fiber(machine, INT32_MAX, &state) == RILL_E_NOT_FOUND);
    CHECK(rill_debug_inspect_fiber(machine, stop.fiber_id) == RILL_OK);
    CHECK(rill_debug_inspect_fiber(machine, INT32_MAX) == RILL_E_NOT_FOUND);
    {
      rill_debug_task task;
      rill_debug_value_slot held;
      memset(&task, 0, sizeof(task));
      CHECK(rill_debug_task_info(machine, stop.fiber_id, &task) == RILL_E_INVALID_ARGUMENT);
      task.struct_size = sizeof(task);
      CHECK(rill_debug_task_info(machine, stop.fiber_id, &task) == RILL_OK);
      CHECK(task.state == RILL_DEBUG_TASK_RUNNING && task.thrown == 0);
      CHECK(rill_debug_task_info(machine, -1, &task) == RILL_E_NOT_FOUND);
      memset(&held, 0, sizeof(held));
      /* CONTRACT-HOST-006(3), VM-DIAG-013(7). Refusal leaves both outputs alone. */
      CHECK(rill_debug_task_object(machine, 0, &task, &held) == RILL_E_INVALID_ARGUMENT);
      held.struct_size = sizeof(held);
      task.struct_size = 0;
      CHECK(rill_debug_task_object(machine, 0, &task, &held) == RILL_E_INVALID_ARGUMENT);
      task.struct_size = sizeof(task);
      held.bits = 42;
      CHECK(rill_debug_task_object(machine, 0, &task, &held) == RILL_E_NOT_FOUND);
      CHECK(rill_debug_task_object(machine, INT32_MAX, &task, &held) == RILL_E_NOT_FOUND);
      CHECK(held.bits == 42 && task.state == RILL_DEBUG_TASK_RUNNING);
      CHECK(rill_debug_unbox(machine, 0, &held) == RILL_E_NOT_FOUND);
      CHECK(rill_debug_bigint_text(machine, 0, text, sizeof(text), &len) == RILL_E_NOT_FOUND);
      CHECK(rill_debug_byte_element(machine, 0, 0, &held) == RILL_E_NOT_FOUND);
    }
    {
      rill_debug_bytes bytes;
      memset(&bytes, 0, sizeof(bytes));
      CHECK(rill_debug_byte_view(machine, 0, &bytes) == RILL_E_INVALID_ARGUMENT);
      bytes.struct_size = sizeof(bytes);
      CHECK(rill_debug_byte_view(machine, 0, &bytes) == RILL_E_NOT_FOUND);
    }
  }

  /* A disassembly is text, one line per instruction. */
  CHECK(rill_function_disassembly(machine, 0, stop.function_index, text, sizeof(text), &len) ==
        RILL_OK);
  CHECK(strlen(text) == len && len > 0);

  /* A resume stops before the instruction the breakpoint names, and stopping
   * there again after resuming proves the boundary is not skipped. */
  CHECK(rill_debug_breakpoint_add(machine, 0, breakpoint_function, breakpoint_pc) == RILL_OK);
  for (steps = 0; steps < 64; ++steps) {
    memset(&stop, 0, sizeof(stop));
    stop.struct_size = sizeof(stop);
    CHECK(rill_debug_resume(machine, &stop) == RILL_OK);
    if (stop.reason == RILL_DEBUG_BREAKPOINT) {
      CHECK(stop.pc == breakpoint_pc);
      CHECK(stop.function_index == breakpoint_function);
      saw_breakpoint = 1;
      break;
    }
    if (stop.reason != RILL_DEBUG_BLOCKED)
      break;
  }
  CHECK(saw_breakpoint == 1);
  CHECK(first_pc != breakpoint_pc || saw_breakpoint == 1);

  /* Without it, resuming to the depth of the fiber's frames stops at the
   * instruction after, as a step does. */
  CHECK(rill_debug_breakpoint_remove(machine, 0, breakpoint_function, breakpoint_pc) ==
        RILL_OK);
  {
    const uint32_t depth = stop.frame_depth;
    const int32_t fiber = stop.fiber_id;
    CHECK(rill_debug_resume_to(machine, fiber, depth, &stop) == RILL_OK);
    CHECK(stop.reason == RILL_DEBUG_EXITED ||
          (stop.reason == RILL_DEBUG_STEPPED && stop.fiber_id == fiber &&
           stop.frame_depth <= depth && stop.pc != breakpoint_pc));
  }
  CHECK(rill_debug_breakpoint_add(machine, 0, breakpoint_function, breakpoint_pc) == RILL_OK);

  /* Removing it lets the program run out. */
  CHECK(rill_debug_breakpoint_remove(machine, 0, breakpoint_function, breakpoint_pc) ==
        RILL_OK);
  CHECK(rill_debug_breakpoint_clear(machine) == RILL_OK);
  for (steps = 0; steps < 1024; ++steps) {
    memset(&stop, 0, sizeof(stop));
    stop.struct_size = sizeof(stop);
    CHECK(rill_debug_resume(machine, &stop) == RILL_OK);
    if (stop.reason == RILL_DEBUG_EXITED)
      break;
  }
  CHECK(stop.reason == RILL_DEBUG_EXITED);

  /* The outcome is the one a straight run would have reported. */
  memset(&exit_record, 0, sizeof(exit_record));
  exit_record.struct_size = sizeof(exit_record);
  CHECK(rill_debug_exit(machine, &exit_record) == RILL_OK);
  CHECK(exit_record.status == RILL_EXIT_RETURNED);
  CHECK(exit_record.value == 7);
  CHECK(console.output_len == 3 && memcmp(console.output, "42\n", 3) == 0);

  /* Once it is done, it is done: the exit verbs answer and the debug verbs
   * do not. */
  CHECK(rill_exit_report(machine, text, sizeof(text), &len) == RILL_OK);
  CHECK(rill_debug_step(machine, &stop) == RILL_E_STATE);
  CHECK(rill_debug_exit(machine, &exit_record) == RILL_E_STATE);
  CHECK(rill_type_name(machine, 1, text, sizeof(text), &len) == RILL_E_STATE);
  CHECK(rill_debug_string_read(machine, 6, 0, text, sizeof(text), &len) == RILL_E_STATE);
  CHECK(rill_debug_slot_type(machine, 0, RILL_DEBUG_SLOT_LOCAL, 0, &registers) ==
        RILL_E_STATE);

  rill_machine_destroy(machine);
  CHECK(console.released == 1);
}

#include "host_clause_scenarios.h"

static uint32_t metadata_count(const uint8_t* bytes, uint32_t* cursor) {
  uint32_t value = 0, shift = 0;
  uint8_t part;
  do { part = bytes[(*cursor)++]; value |= (uint32_t)(part & 127) << shift; shift += 7; }
  while ((part & 128) && shift < 32);
  return value;
}

/* Loads and links a module alone. Returns whether it is refused with `expected`,
 * or, for a null `expected`, whether it is accepted. */
static int load_is_refused(const uint8_t* bytes, size_t size, const char* expected) {
  rill_machine* machine = NULL;
  char text[1024];
  size_t len = 0;
  int matches;
  rill_status status = rill_machine_create(NULL, &machine);
  CHECK(status == RILL_OK);
  if (status != RILL_OK) return 0;
  status = rill_machine_load_module(machine, bytes, size);
  if (status == RILL_OK) status = rill_machine_select_entry(machine, NULL);
  if (!expected) {
    matches = status == RILL_OK;
  } else {
    matches = status == RILL_E_MODULE &&
              rill_machine_diagnostic(machine, text, sizeof(text), &len) == RILL_OK &&
              strstr(text, expected) != NULL;
  }
  rill_machine_destroy(machine);
  return matches;
}

/* spec: RMOD-CONFORMANCE-001(3), VM-LOAD-014(1) */
static void interface_conformance_scenario(const char* path) {
  size_t size = 0;
  uint8_t* bytes = read_file(path, &size);
  CHECK(bytes != NULL);
  if (!bytes) return;
  CHECK(load_is_refused(bytes, size, NULL));
  {
    uint32_t directory = read_u32(bytes + 12), count = read_u32(bytes + 8), i;
    int found = 0;
    for (i = 0; i < count; ++i) {
      uint8_t* entry = bytes + directory + i * 12;
      if (read_u32(entry) == 24) {
        uint32_t offset = read_u32(entry + 4), payload_size = read_u32(entry + 8), field;
        /* Refuse forged export/class/interface/constructor/count references
           in the independent native reader, before any initialization. */
        CHECK(payload_size >= 31);
        for (field = 6; field <= 22; field += 4) {
          uint32_t saved = read_u32(bytes + offset + field);
          write_u32(bytes + offset + field, UINT32_MAX);
          CHECK(load_is_refused(bytes, size, "interface-conformance-invalid"));
          write_u32(bytes + offset + field, saved);
        }
        found = 1;
      }
    }
    CHECK(found);
    /* Forge witness and dispatch together: both name the constructor,
       which has a different callable signature than the interface method. */
    {
      uint32_t witness = 0, itable = 0, member = 0, target = 0;
      for (i = 0; i < count; ++i) {
        uint8_t* entry = bytes + directory + i * 12;
        if (read_u32(entry) == 24) witness = read_u32(entry + 4);
        if (read_u32(entry) == 14) itable = read_u32(entry + 4);
      }
      CHECK(witness && itable);
      if (witness && itable) {
        uint32_t p = itable + 4, classes = metadata_count(bytes, &p), c;
        uint32_t wanted_class = read_u32(bytes + witness + 10);
        uint32_t wanted_interface = read_u32(bytes + witness + 14);
        uint32_t constructor = read_u32(bytes + witness + 18);
        member = witness + 27; /* tag byte + local function index */
        for (c = 0; c < classes; ++c) {
          uint32_t klass = read_u32(bytes + p), interfaces, j; p += 4;
          interfaces = metadata_count(bytes, &p);
          for (j = 0; j < interfaces; ++j) {
            uint32_t iface = read_u32(bytes + p), methods, m; p += 4;
            methods = metadata_count(bytes, &p);
            for (m = 0; m < methods; ++m) {
              uint32_t parameters = metadata_count(bytes, &p); p += parameters * 7 + 5;
              if (klass == wanted_class && iface == wanted_interface && m == 0) target = p;
              p += 4;
            }
          }
        }
        CHECK(target != 0);
        if (target) {
          uint32_t old_member = read_u32(bytes + member), old_target = read_u32(bytes + target);
          write_u32(bytes + member, constructor); write_u32(bytes + target, constructor);
          CHECK(load_is_refused(bytes, size, "closed interface dispatch signature mismatch"));
          write_u32(bytes + member, old_member); write_u32(bytes + target, old_target);
          puts("joint witness/dispatch signature forgery refused");
        }
      }
    }
  }
  free(bytes);
}

// spec: CONTRACT-HOST-013(1), CONTRACT-HOST-013(2), VM-LOAD-020(2), VM-LOAD-020(3)
static void provisions_scenario(int count, char** files) {
  rill_program* program = NULL;
  rill_machine* direct = NULL;
  size_t len = 0;
  char diagnostic[1024];
  char* json;
  int i;
  CHECK(rill_has_feature("provisions") == 1);
  CHECK(rill_machine_create(NULL, &direct) == RILL_OK);
  CHECK(rill_machine_providers(direct, "ProvisionTokens", "tokens.ts/Parts", NULL, 0, &len) == RILL_E_STATE);
  CHECK(rill_program_create(NULL, &program) == RILL_OK);
  CHECK(rill_program_providers(program, "ProvisionTokens", "tokens.ts/Parts", NULL, 0, &len) == RILL_E_STATE);
  for (i = 0; i < count; ++i) {
    size_t size = 0;
    uint8_t* bytes = read_file(files[i], &size);
    CHECK(bytes != NULL);
    if (bytes) {
      CHECK(rill_program_load_module_from(program, bytes, size, files[i]) == RILL_OK);
      CHECK(rill_machine_load_module_from(direct, bytes, size, files[i]) == RILL_OK);
      free(bytes);
    }
  }
  if (rill_program_prepare(program, NULL) != RILL_OK) {
    CHECK(rill_program_diagnostic(program, diagnostic, sizeof(diagnostic), &len) == RILL_OK);
    fprintf(stderr, "%s\n", diagnostic);
    CHECK(0);
    rill_machine_destroy(direct);
    rill_program_release(program);
    return;
  }
  CHECK(rill_machine_select_entry(direct, NULL) == RILL_OK);
  size_t modules = 0;
  CHECK(rill_module_count(direct, &modules) == RILL_OK);
  CHECK(modules == (size_t)count);
  /* CONTRACT-HOST-013(2). Only a provision in its declaring module has a list. */
  CHECK(rill_program_providers(program, "ProvisionTokens", "tokens.ts/Missing", NULL, 0, &len) == RILL_E_NOT_FOUND);
  CHECK(rill_program_providers(program, "ZetaProvider", "gear.ts/Extra", NULL, 0, &len) == RILL_E_NOT_FOUND);
  CHECK(rill_program_providers(program, "ProvisionTokens", "tokens.ts/Service", NULL, 0, &len) == RILL_E_NOT_FOUND);
  CHECK(rill_program_providers(program, "AlphaProvider", "gear.ts/Shared", NULL, 0, &len) == RILL_E_NOT_FOUND);
  CHECK(rill_program_providers(program, "AlphaProvider", "gear.ts/Extra", diagnostic, sizeof(diagnostic), &len) == RILL_OK);
  CHECK(len == 2 && strcmp(diagnostic, "[]") == 0);
  CHECK(rill_program_providers(program, "ProvisionTokens", "tokens.ts/Empty", diagnostic, sizeof(diagnostic), &len) == RILL_OK);
  CHECK(len == 2 && strcmp(diagnostic, "[]") == 0);
  CHECK(rill_program_providers(program, "ProvisionTokens", "tokens.ts/Parts", NULL, 0, &len) == RILL_E_BUFFER_TOO_SMALL);
  json = (char*)malloc(len + 1);
  CHECK(json != NULL);
  if (json) {
    rill_machine* machine = NULL;
    size_t machine_len = 0;
    CHECK(rill_program_providers(program, "ProvisionTokens", "tokens.ts/Parts", json, len, &len) == RILL_E_BUFFER_TOO_SMALL);
    CHECK(rill_program_providers(program, "ProvisionTokens", "tokens.ts/Parts", json, len + 1, &len) == RILL_OK);
    CHECK(rill_machine_create_from_program(program, NULL, &machine) == RILL_OK);
    CHECK(rill_machine_providers(machine, "ProvisionTokens", "tokens.ts/Parts", diagnostic, sizeof(diagnostic), &machine_len) == RILL_OK);
    CHECK(machine_len == len && strcmp(json, diagnostic) == 0);
    CHECK(rill_machine_providers(direct, "ProvisionTokens", "tokens.ts/Parts", diagnostic, sizeof(diagnostic), &machine_len) == RILL_OK);
    CHECK(machine_len == len && strcmp(json, diagnostic) == 0);
    rill_machine_destroy(machine);
    puts(json);
    free(json);
  }
  rill_machine_destroy(direct);
  rill_program_release(program);

  /* Two copies of a provider would contribute the same key. Module identity
     already makes this inadmissible when the second file is loaded. */
  {
    const char* first = "first-provider.bundle";
    const char* second = "copy-provider.bundle";
    size_t size = 0;
    uint8_t* bytes = read_file(files[count == 1 ? 0 : 1], &size);
    CHECK(bytes != NULL);
    CHECK(rill_program_create(NULL, &program) == RILL_OK);
    if (bytes) {
      CHECK(rill_program_load_module_from(program, bytes, size, first) == RILL_OK);
      CHECK(rill_program_load_module_from(program, bytes, size, second) == RILL_E_MODULE);
      CHECK(rill_program_diagnostic(program, diagnostic, sizeof(diagnostic), &len) == RILL_OK);
      CHECK(strstr(diagnostic, "duplicate provider key") != NULL);
      CHECK(strstr(diagnostic, "[file 'first-provider.bundle'] [file 'copy-provider.bundle']") != NULL);
      free(bytes);
    }
    rill_program_release(program);
  }
}

// spec: RMOD-PROVISIONS-001(2)
static void refuse_foreign_provision_class(rill_machine* machine, uint8_t* bytes, size_t size,
                                           uint32_t strings, uint32_t types, uint32_t witness) {
  uint32_t cursor = strings;
  uint32_t count = metadata_count(bytes, &cursor), foreign = UINT32_MAX, index;
  uint32_t class_type = read_u32(bytes + witness + 10), class_owner = 0;
  for (index = 0; index < count; ++index) {
    const uint32_t length = metadata_count(bytes, &cursor);
    if (length == 7 && memcmp(bytes + cursor, "Prelude", 7) == 0)
      foreign = index;
    cursor += length;
  }
  cursor = types + 2;
  count = metadata_count(bytes, &cursor);
  CHECK(class_type < count);
  for (index = 0; index <= class_type && index < count; ++index) {
    const uint8_t kind = bytes[cursor++];
    if (kind == 0) {
      ++cursor;
    } else if (kind == 1) {
      const uint32_t owner = cursor;
      uint32_t namespace_count;
      cursor += 4;
      namespace_count = metadata_count(bytes, &cursor);
      cursor += namespace_count * 4 + 8;
      if (index == class_type)
        class_owner = owner;
    } else {
      CHECK(0); /* The fixture uses only built-in and closed nominal types. */
      return;
    }
  }
  CHECK(foreign != UINT32_MAX && class_owner != 0);
  if (foreign != UINT32_MAX && class_owner != 0) {
    char diagnostic[1024];
    size_t len = 0;
    const uint32_t original = read_u32(bytes + class_owner);
    write_u32(bytes + class_owner, foreign);
    CHECK(rill_machine_load_module_from(machine, bytes, size, "foreign-class.bundle") == RILL_E_MODULE);
    CHECK(rill_machine_diagnostic(machine, diagnostic, sizeof(diagnostic), &len) == RILL_OK);
    CHECK(strstr(diagnostic, "[file 'foreign-class.bundle']") != NULL);
    write_u32(bytes + class_owner, original);
  }
}

// spec: RMOD-PROVISIONS-001(1), RMOD-PROVISIONS-001(2), RMOD-SECTIONS-010(1)
static void provision_rows_scenario(const char* path) {
  size_t size = 0, len = 0;
  uint8_t* bytes = read_file(path, &size);
  uint32_t directory, count, offset = 0, witness = 0, tokens = 0, tokens_end = 0, i;
  uint32_t strings = 0, types = 0;
  char diagnostic[1024];
  static const uint32_t rows[][4] = {
    {1, 0, 0, 1},          /* symbol token */
    {2, 0, 0, 1},          /* different nominal interface */
    {UINT32_MAX, 0, 0, 1}, /* token out of range */
    {0, UINT32_MAX, 0, 1}, /* witness out of range */
    {0, 1, 0, 0},          /* descending rows */
    {0, 0, 0, 0},          /* duplicate row */
  };
  CHECK(bytes != NULL);
  if (!bytes) return;
  directory = read_u32(bytes + 12);
  count = read_u32(bytes + 8);
  for (i = 0; i < count; ++i) {
    const uint8_t* section = bytes + directory + i * 12;
    if (read_u32(section) == 1) strings = read_u32(section + 4);
    if (read_u32(section) == 2) types = read_u32(section + 4);
    if (read_u32(section) == 32) offset = read_u32(section + 4);
    if (read_u32(section) == 24) witness = read_u32(section + 4);
    if (read_u32(section) == 17) {
      tokens = read_u32(section + 4);
      tokens_end = tokens + read_u32(section + 8);
    }
  }
  CHECK(offset && witness && tokens && strings && types && tokens_end <= size && read_u32(bytes + offset + 2) == 2);
  if (!offset || !witness || !tokens || !strings || !types || tokens_end > size) { free(bytes); return; }
  for (i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
    rill_machine* machine = NULL;
    uint8_t saved[16];
    uint32_t field;
    memcpy(saved, bytes + offset + 6, sizeof(saved));
    for (field = 0; field < 4; ++field)
      write_u32(bytes + offset + 6 + field * 4, rows[i][field]);
    CHECK(rill_machine_create(NULL, &machine) == RILL_OK);
    CHECK(rill_machine_load_module_from(machine, bytes, size, "bad-provider.bundle") == RILL_E_MODULE);
    CHECK(rill_machine_diagnostic(machine, diagnostic, sizeof(diagnostic), &len) == RILL_OK);
    CHECK(strstr(diagnostic, "provision-invalid") != NULL);
    CHECK(strstr(diagnostic, "[file 'bad-provider.bundle']") != NULL);
    rill_machine_destroy(machine);
    memcpy(bytes + offset + 6, saved, sizeof(saved));
  }
  {
    rill_machine* machine = NULL;
    uint8_t saved = bytes[tokens_end - 1];
    CHECK(rill_machine_create(NULL, &machine) == RILL_OK);
    bytes[tokens_end - 1] = 255;
    CHECK(rill_machine_load_module(machine, bytes, size) == RILL_E_MODULE);
    CHECK(rill_machine_diagnostic(machine, diagnostic, sizeof(diagnostic), &len) == RILL_OK);
    CHECK(strstr(diagnostic, "TOKENS token kind is invalid") != NULL);
    bytes[tokens_end - 1] = saved;
    bytes[tokens] = 1; /* An older schema cannot carry kind bytes. */
    CHECK(rill_machine_load_module(machine, bytes, size) == RILL_E_MODULE);
    CHECK(rill_machine_diagnostic(machine, diagnostic, sizeof(diagnostic), &len) == RILL_OK);
    CHECK(strstr(diagnostic, "TOKENS requires explicit kinds") != NULL);
    bytes[tokens] = 2;
    refuse_foreign_provision_class(machine, bytes, size, strings, types, witness);
    /* A provision cannot use an export of the interface as its class. */
    write_u32(bytes + witness + 6, 0);
    CHECK(rill_machine_load_module(machine, bytes, size) == RILL_E_MODULE);
    CHECK(rill_machine_diagnostic(machine, diagnostic, sizeof(diagnostic), &len) == RILL_OK);
    CHECK(strstr(diagnostic, "interface-conformance-invalid") != NULL);
    rill_machine_destroy(machine);
  }
  free(bytes);
}

int main(int argc, char** argv) {
  if (argc == 1) {
    selftest();
  } else if (argc >= 3 && strcmp(argv[1], "provisions") == 0) {
    provisions_scenario(argc - 2, argv + 2);
  } else if (argc == 3 && strcmp(argv[1], "provision-rows") == 0) {
    provision_rows_scenario(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "snapshot-rounding") == 0) {
    snapshot_rounding(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "fresh-rounding") == 0) {
    fresh_rounding(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "preparation-work") == 0) {
    preparation_work(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "interface-conformance") == 0) {
    interface_conformance_scenario(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "native-isolates") == 0) {
    native_isolates(argv[2], 0);
  } else if (argc == 3 && strcmp(argv[1], "native-instances") == 0) {
    native_isolates(argv[2], 1);
  } else if (argc == 3 && strcmp(argv[1], "native-instance-refused") == 0) {
    native_isolates(argv[2], 2);
  } else if (argc == 3 && strcmp(argv[1], "console") == 0) {
    console_scenario(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "trap") == 0) {
    trap_scenario(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "trap-details") == 0) {
    trap_details_scenario(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "program-code") == 0) {
    program_code_scenario(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "shutdown") == 0) {
    shutdown_scenario(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "task-fault") == 0) {
    task_fault_scenario(argv[2], 0);
  } else if (argc == 3 && strcmp(argv[1], "task-fault-shutdown") == 0) {
    task_fault_scenario(argv[2], 1);
  } else if (argc == 3 && strcmp(argv[1], "late") == 0) {
    late_scenario(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "debug") == 0) {
    debug_scenario(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "custom") == 0) {
    custom_scenario(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "stdhost") == 0) {
    stdhost_scenario(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "text-layout") == 0) {
    clause_text_and_layout(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "frozen-run") == 0) {
    clause_frozen_authority(argv[2], 0);
  } else if (argc == 3 && strcmp(argv[1], "frozen-debug") == 0) {
    clause_frozen_authority(argv[2], 1);
  } else if (argc == 3 && strcmp(argv[1], "request-lifetime") == 0) {
    clause_request_lifetime(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "shutdown-trap") == 0) {
    clause_shutdown_trap(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "shutdown-finally") == 0) {
    clause_shutdown_finally(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "thread-complete") == 0) {
    clause_cross_thread(argv[2], 0);
  } else if (argc == 3 && strcmp(argv[1], "thread-shutdown") == 0) {
    clause_cross_thread(argv[2], 1);
  } else if (argc == 3 && strcmp(argv[1], "nested-debug") == 0) {
    clause_nested_debug(argv[2], 0);
  } else if (argc == 3 && strcmp(argv[1], "slot-types") == 0) {
    clause_slot_types(argv[2]);
  } else if (argc == 3 && strcmp(argv[1], "nested-debug-untyped") == 0) {
    clause_nested_debug(argv[2], 1);
  } else if (argc == 3 && strncmp(argv[1], "io-", 3) == 0) {
    clause_io(argv[2], argv[1] + 3);
  } else if (argc == 3 && strncmp(argv[1], "clause-", 7) == 0) {
    clause_run(argv[2], argv[1] + 7);
  } else if (argc == 3 && strcmp(argv[1], "abi-budget-sizes") == 0) {
    clause_budget_sizes(argv[2]);
  } else if (argc == 3 && strncmp(argv[1], "budget-", 7) == 0) {
    clause_budget(argv[2], argv[1] + 7);
  } else {
    fprintf(stderr,
            "usage: rill_host_conformance "
            "[console|trap|shutdown|late|debug|custom|stdhost <module>]\n");
    return 2;
  }
  if (failures == 0)
    printf("conformance passed\n");
  return failures == 0 ? 0 : 1;
}
