/* Additional ABI clauses; included only by the C conformance test client. */
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <time.h>
#endif
#if defined(_MSC_VER)
__declspec(thread) static int clause_thread_marker;
#else
static _Thread_local int clause_thread_marker;
#endif

typedef struct clause_trace_state {
  const int* calling_thread;
  int steps;
} clause_trace_state;

static void clause_trace(void* userdata, const rill_trace_step* step) {
  clause_trace_state* state = (clause_trace_state*)userdata;
  CHECK(state->calling_thread == &clause_thread_marker);
  CHECK(step->struct_size >= sizeof(*step));
  CHECK(step->module_name != NULL && step->function_name != NULL && step->opcode_name != NULL);
  ++state->steps;
}

static void clause_text_and_layout(const char* path) {
  rill_machine* machine = NULL;
  char text[1024];
  char* exact;
  size_t len = 0;
  size_t reported = 0;
  rill_budget budget;
  rill_exit_record record;
  rill_service_vtable vtable = console_vtable();
  console_state console;
  CHECK(rill_machine_create(NULL, &machine) == RILL_OK);
  if (!load_graph(machine, path)) { rill_machine_destroy(machine); return; }
  CHECK(rill_abi_version() == ((uint32_t)RILL_ABI_VERSION_MAJOR << 16 | RILL_ABI_VERSION_MINOR));
  CHECK(rill_has_feature("trace") == 1 && rill_has_feature("debug") == 1);
  CHECK(rill_has_feature("unknown-conformance-feature") == 0);
  CHECK(RILL_OK == 0 && RILL_E_INVALID_ARGUMENT == 1 && RILL_E_STATE == 2 &&
        RILL_E_MODULE == 3 && RILL_E_NOT_FOUND == 4 && RILL_E_BUFFER_TOO_SMALL == 5 &&
        RILL_E_ENDED == 6 && RILL_E_INTERNAL == 7);
  CHECK(rill_machine_select_entry(machine, "not_an_export") == RILL_E_NOT_FOUND);
  CHECK(rill_machine_diagnostic(machine, text, sizeof(text), &len) == RILL_OK);
  CHECK(len > 0 && strstr(text, "not_an_export") != NULL);
  exact = (char*)malloc(len + 2);
  CHECK(exact != NULL);
  if (exact) {
    memset(exact, 'x', len + 2);
    CHECK(rill_machine_diagnostic(machine, exact, len, &reported) == RILL_E_BUFFER_TOO_SMALL);
    CHECK(reported == len && exact[len] == 'x');
    CHECK(rill_machine_diagnostic(machine, exact, len + 1, &reported) == RILL_OK);
    CHECK(reported == len && exact[len] == '\0' && exact[len + 1] == 'x');
    CHECK(memcmp(exact, text, len) == 0);
    free(exact);
  }
  memset(&budget, 0, sizeof(budget));
  /* rill_budget's execution limits are an optional tail after the original
     20 bytes, which callers of that layout still pass ("natives: count budgets
     are configurable and omitted ABI fields reset defaults"). That layout is
     the size this version requires, and one byte less is refused. */
  budget.struct_size = (uint32_t)offsetof(rill_budget, max_call_depth) - 1;
  CHECK(rill_machine_set_budget(machine, &budget) == RILL_E_INVALID_ARGUMENT);
  memset(&record, 0, sizeof(record));
  record.struct_size = sizeof(record) - 1;
  CHECK(rill_machine_run(machine, &record) == RILL_E_INVALID_ARGUMENT);
  memset(&console, 0, sizeof(console));
  vtable.struct_size = sizeof(vtable) - 1;
  CHECK(rill_service_register(machine, RILL_SERVICE_CONSOLE, &vtable, &console) == RILL_E_INVALID_ARGUMENT);
  rill_machine_destroy(machine);
}

static void clause_frozen_authority(const char* path, int debug) {
  rill_machine* machine = prepare_machine(path);
  rill_budget budget = {sizeof(rill_budget), 1, 2, 3, 4, 0, 0, 0, 0, 0};
  rill_service_vtable vtable = console_vtable();
  console_state console;
  rill_exit_record record;
  if (!machine) return;
  memset(&console, 0, sizeof(console));
  CHECK(rill_machine_set_budget(machine, &budget) == RILL_OK);
  CHECK(rill_has_feature("random-seed") == 1);
  CHECK(rill_machine_seed_random(NULL, 1) == RILL_E_INVALID_ARGUMENT);
  CHECK(rill_machine_seed_random(machine, 1) == RILL_OK);
  CHECK(rill_machine_seed_random(machine, 2) == RILL_OK);
  CHECK(rill_grant_root(machine, RILL_SERVICE_CLOCK, RILL_RIGHT_INVOKE) == RILL_OK);
  if (debug) {
    CHECK(rill_debug_begin(machine) == RILL_OK);
  } else {
    record = run(machine);
    CHECK(record.status == RILL_EXIT_RETURNED && record.value == 42);
  }
  CHECK(rill_machine_set_budget(machine, &budget) == RILL_E_STATE);
  CHECK(rill_machine_seed_random(machine, 1) == RILL_E_STATE);
  CHECK(rill_grant_root(machine, RILL_SERVICE_CLOCK, RILL_RIGHT_INVOKE) == RILL_E_STATE);
  CHECK(rill_service_register(machine, RILL_SERVICE_CONSOLE, &vtable, &console) == RILL_E_STATE);
  CHECK(rill_machine_select_entry(machine, NULL) == RILL_E_STATE);
  if (debug) {
    rill_debug_stop stop;
    int steps;
    memset(&stop, 0, sizeof(stop));
    stop.struct_size = sizeof(stop);
    for (steps = 0; steps < 100 && stop.reason != RILL_DEBUG_EXITED; ++steps)
      CHECK(rill_debug_resume(machine, &stop) == RILL_OK);
    CHECK(stop.reason == RILL_DEBUG_EXITED);
    memset(&record, 0, sizeof(record));
    record.struct_size = sizeof(record);
    CHECK(rill_debug_exit(machine, &record) == RILL_OK);
    CHECK(record.status == RILL_EXIT_RETURNED && record.value == 42);
  }
  rill_machine_destroy(machine);
}

static void clause_run(const char* path, const char* mode) {
  rill_machine* machine;
  rill_exit_record record;
  clause_trace_state trace = {&clause_thread_marker, 0};
  if (strcmp(mode, "copy") == 0) {
    size_t len;
    uint8_t* bytes = read_file(path, &len);
    CHECK(rill_machine_create(NULL, &machine) == RILL_OK);
    CHECK(bytes != NULL);
    if (!bytes) { rill_machine_destroy(machine); return; }
    CHECK(rill_machine_load_module(machine, bytes, len) == RILL_OK);
    memset(bytes, 0xA5, len);
    free(bytes);
    CHECK(rill_machine_select_entry(machine, NULL) == RILL_OK);
  } else {
    machine = prepare_machine(path);
  }
  if (!machine) return;
  CHECK(rill_machine_set_trace(machine, clause_trace, &trace) == RILL_OK);
  if (strcmp(mode, "preshutdown") == 0)
    CHECK(rill_machine_request_shutdown(machine) == RILL_OK);
  if (strcmp(mode, "unregistered") == 0)
    CHECK(rill_grant_root(machine, RILL_SERVICE_CONSOLE, RILL_RIGHT_WRITE) == RILL_OK);
  record = run(machine);
  if (strcmp(mode, "preshutdown") == 0) {
    CHECK(record.status == RILL_EXIT_SHUTDOWN);
    CHECK(trace.steps == 0);
  } else if (strcmp(mode, "unregistered") == 0) {
    char name[128];
    size_t length = 0;
    CHECK(record.status == RILL_EXIT_TRAPPED);
    CHECK(rill_exit_trap_name(machine, name, sizeof(name), &length) == RILL_OK);
    CHECK(strcmp(name, "PeerTerminated") == 0);
  } else {
    CHECK(record.status == RILL_EXIT_RETURNED && record.value == 42);
    CHECK(record.trap_code == 0 && record.frame_count == 0);
    CHECK(trace.steps > 0);
  }
  CHECK(rill_machine_run(machine, &record) == RILL_E_STATE);
  rill_machine_destroy(machine);
}

static void clause_budget(const char* path, const char* resource) {
  console_state console;
  rill_machine* machine;
  rill_exit_record record;
  rill_budget budget = {sizeof(rill_budget), UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, 0, 0, 0, 0, 0};
  char trap[128];
  size_t len;
  memset(&console, 0, sizeof(console));
  machine = prepare(path, &console);
  if (!machine) return;
  CHECK(rill_grant_root(machine, RILL_SERVICE_SPAWN, RILL_RIGHT_INVOKE) == RILL_OK);
  if (strcmp(resource, "isolates") == 0) budget.isolates = 0;
  if (strcmp(resource, "fibers") == 0) budget.fibers = 0;
  if (strcmp(resource, "queue") == 0) budget.queue_capacity = 0;
  if (strcmp(resource, "requests") == 0) budget.inflight_requests = 0;
  CHECK(rill_machine_set_budget(machine, &budget) == RILL_OK);
  record = run(machine);
  if (strcmp(resource, "requests") == 0) {
    CHECK(record.status == RILL_EXIT_RETURNED && record.value == -3);
    CHECK(console.held == NULL); /* Admission failed before reaching the host. */
  } else {
    CHECK(record.status == RILL_EXIT_TRAPPED);
    CHECK(rill_exit_trap_name(machine, trap, sizeof(trap), &len) == RILL_OK);
    CHECK(strcmp(trap, "BudgetExhausted") == 0);
  }
  rill_machine_destroy(machine);
}

/* rill_budget's struct_size ends at a field boundary (CONTRACT-HOST-006(6)): ABI 2.0's 20 bytes, then each field of
   2.1's optional tail. Every other size, one that ends inside a field or past
   the struct, is refused and changes nothing, and an accepted size reads no
   byte beyond itself. The program recurses 100 calls deep and returns 100. */
static void clause_budget_sizes(const char* path) {
  const size_t accepted[] = {
      offsetof(rill_budget, max_call_depth), offsetof(rill_budget, max_heap_bytes),
      offsetof(rill_budget, max_single_allocation_bytes), offsetof(rill_budget, max_live_allocations),
      offsetof(rill_budget, max_native_calls), sizeof(rill_budget)};
  rill_machine* machine;
  rill_exit_record record;
  rill_budget budget;
  char trap[128];
  size_t len = 0;
  size_t size;
  size_t index;
  memset(&budget, 0, sizeof(budget));
  budget.isolates = budget.fibers = budget.queue_capacity = budget.inflight_requests = UINT32_MAX;

  /* A 2.1 depth limit binds the run, and a refused size, which would have reset
     it to the default, changes nothing. */
  machine = prepare_machine(path);
  if (!machine) return;
  for (size = 0; size <= sizeof(rill_budget) + 2 * sizeof(uint32_t); ++size) {
    int boundary = 0;
    for (index = 0; index < sizeof(accepted) / sizeof(accepted[0]); ++index)
      if (size == accepted[index]) boundary = 1;
    budget.struct_size = (uint32_t)size;
    CHECK(rill_machine_set_budget(machine, &budget) == (boundary ? RILL_OK : RILL_E_INVALID_ARGUMENT));
  }
  budget.struct_size = sizeof(rill_budget);
  budget.max_call_depth = 16;
  CHECK(rill_machine_set_budget(machine, &budget) == RILL_OK);
  budget.max_call_depth = 0;
  budget.struct_size = (uint32_t)(offsetof(rill_budget, max_heap_bytes) + 2);
  CHECK(rill_machine_set_budget(machine, &budget) == RILL_E_INVALID_ARGUMENT);
  budget.struct_size = (uint32_t)(sizeof(rill_budget) + sizeof(uint32_t));
  CHECK(rill_machine_set_budget(machine, &budget) == RILL_E_INVALID_ARGUMENT);
  record = run(machine);
  CHECK(record.status == RILL_EXIT_TRAPPED);
  CHECK(rill_exit_trap_name(machine, trap, sizeof(trap), &len) == RILL_OK);
  CHECK(strcmp(trap, "BudgetExhausted") == 0);
  rill_machine_destroy(machine);

  /* ABI 2.0's 20 bytes read no tail: the depth limit behind them is not seen,
     and the default lets the program return. */
  machine = prepare_machine(path);
  if (!machine) return;
  budget.max_call_depth = 16;
  budget.struct_size = (uint32_t)offsetof(rill_budget, max_call_depth);
  CHECK(rill_machine_set_budget(machine, &budget) == RILL_OK);
  record = run(machine);
  CHECK(record.status == RILL_EXIT_RETURNED && record.value == 100);
  rill_machine_destroy(machine);
}

typedef struct clause_request_state {
  rill_request* pending;
  uint64_t client;
  int calls;
  const int* calling_thread;
} clause_request_state;

static void clause_request(void* userdata, rill_request* request, const rill_request_info* info) {
  clause_request_state* state = (clause_request_state*)userdata;
  rill_request_info current;
  CHECK(state->calling_thread == &clause_thread_marker);
  memset(&current, 0, sizeof(current));
  current.struct_size = sizeof(current);
  CHECK(rill_request_is_ended(request) == 0);
  CHECK(rill_request_get_info(request, &current) == RILL_OK);
  CHECK(current.client == info->client && current.op == info->op && current.len == info->len);
  ++state->calls;
  if (info->op == CONSOLE_READ_LINE) {
    CHECK(info->len == 3 && info->bytes[0] == 1 && info->bytes[1] == 2 && info->bytes[2] == 3);
    state->pending = request;
    state->client = info->client;
  } else {
    uint8_t answer[] = {42};
    rill_request_info held;
    CHECK(info->client == state->client);
    CHECK(state->pending != NULL);
    memset(&held, 0, sizeof(held));
    held.struct_size = sizeof(held);
    CHECK(rill_request_get_info(state->pending, &held) == RILL_OK);
    CHECK(held.len == 3 && held.bytes[0] == 1 && held.bytes[1] == 2 && held.bytes[2] == 3);
    CHECK(rill_request_complete(state->pending, RILL_COMPLETE_RESPONSE, 0, answer, 1) == RILL_OK);
    answer[0] = 0; /* Completion must have copied the response before returning. */
    state->pending = NULL;
    CHECK(rill_request_complete(request, RILL_COMPLETE_RESPONSE, 0, NULL, 0) == RILL_OK);
  }
}

static void clause_request_lifetime(const char* path) {
  clause_request_state state;
  rill_service_vtable vtable;
  rill_machine* machine = prepare_machine(path);
  rill_exit_record record;
  if (!machine) return;
  memset(&state, 0, sizeof(state));
  state.calling_thread = &clause_thread_marker;
  memset(&vtable, 0, sizeof(vtable));
  vtable.struct_size = sizeof(vtable);
  vtable.on_request = clause_request;
  CHECK(rill_service_register(machine, RILL_SERVICE_CONSOLE, &vtable, &state) == RILL_OK);
  CHECK(rill_grant_root(machine, RILL_SERVICE_CONSOLE, RILL_RIGHT_READ | RILL_RIGHT_WRITE) == RILL_OK);
  record = run(machine);
  CHECK(record.status == RILL_EXIT_RETURNED && record.value == 42);
  CHECK(state.calls == 2 && state.pending == NULL);
  rill_machine_destroy(machine);
}

static void clause_shutdown_finally(const char* path) {
  console_state console;
  rill_machine* machine;
  rill_exit_record record;
  memset(&console, 0, sizeof(console));
  console.shutdown_on_read = 1;
  machine = prepare(path, &console);
  if (!machine) return;
  record = run(machine);
  CHECK(record.status == RILL_EXIT_SHUTDOWN);
  CHECK(console.output_len == 2 && memcmp(console.output, "9\n", 2) == 0);
  if (console.held)
    CHECK(rill_request_complete(console.held, RILL_COMPLETE_DROP, 0, NULL, 0) == RILL_E_ENDED);
  rill_machine_destroy(machine);
}

static void clause_shutdown_trap(const char* path) {
  console_state console;
  rill_machine* machine;
  rill_exit_record record;
  memset(&console, 0, sizeof(console));
  console.shutdown_on_read = 1;
  machine = prepare(path, &console);
  if (!machine) return;
  record = run(machine);
  CHECK(record.status == RILL_EXIT_TRAPPED);
  {
    char name[32];
    size_t length = 0;
    CHECK(rill_exit_trap_name(machine, name, sizeof(name), &length) == RILL_OK);
    CHECK(length == 9 && memcmp(name, "DivByZero", 9) == 0);
  }
  CHECK(console.output_len == 0);
  if (console.held)
    CHECK(rill_request_complete(console.held, RILL_COMPLETE_DROP, 0, NULL, 0) == RILL_E_ENDED);
  rill_machine_destroy(machine);
}

typedef struct clause_worker_state {
  rill_machine* machine;
  rill_request* request;
  int shutdown;
  int started;
#ifdef _WIN32
  HANDLE thread;
#else
  pthread_t thread;
#endif
} clause_worker_state;

#ifdef _WIN32
static DWORD WINAPI clause_worker(void* userdata) {
#else
static void* clause_worker(void* userdata) {
#endif
  clause_worker_state* state = (clause_worker_state*)userdata;
  rill_request_info info;
  uint8_t response[] = {42};
  rill_status status;
  memset(&info, 0, sizeof(info));
  info.struct_size = sizeof(info);
  CHECK(rill_request_get_info(state->request, &info) == RILL_OK);
  CHECK(info.service == RILL_SERVICE_CONSOLE && info.op == CONSOLE_READ_LINE);
  CHECK(rill_request_is_ended(state->request) == 0);
  if (state->shutdown) CHECK(rill_machine_request_shutdown(state->machine) == RILL_OK);
  status = rill_request_complete(state->request, RILL_COMPLETE_RESPONSE, 0, response, 1);
  CHECK(status == RILL_OK || (state->shutdown && status == RILL_E_ENDED));
  return 0;
}

static void clause_start_worker(void* userdata, rill_request* request, const rill_request_info* info) {
  clause_worker_state* state = (clause_worker_state*)userdata;
  (void)info;
  state->request = request;
#ifdef _WIN32
  state->thread = CreateThread(NULL, 0, clause_worker, state, 0, NULL);
  CHECK(state->thread != NULL);
  state->started = state->thread != NULL;
#else
  state->started = pthread_create(&state->thread, NULL, clause_worker, state) == 0;
  CHECK(state->started);
#endif
}

static void clause_cross_thread(const char* path, int shutdown) {
  clause_worker_state state;
  rill_service_vtable vtable;
  rill_exit_record record;
  memset(&state, 0, sizeof(state));
  memset(&vtable, 0, sizeof(vtable));
  state.shutdown = shutdown;
  state.machine = prepare_machine(path);
  if (!state.machine) return;
  vtable.struct_size = sizeof(vtable);
  vtable.on_request = clause_start_worker;
  CHECK(rill_service_register(state.machine, RILL_SERVICE_CONSOLE, &vtable, &state) == RILL_OK);
  CHECK(rill_grant_root(state.machine, RILL_SERVICE_CONSOLE, RILL_RIGHT_READ) == RILL_OK);
  record = run(state.machine);
  CHECK(state.started);
  if (state.started) {
#ifdef _WIN32
    CHECK(WaitForSingleObject(state.thread, 5000) == WAIT_OBJECT_0);
    CloseHandle(state.thread);
#else
    CHECK(pthread_join(state.thread, NULL) == 0);
#endif
  }
  CHECK(record.status == (uint32_t)(shutdown ? RILL_EXIT_SHUTDOWN : RILL_EXIT_RETURNED));
  if (!shutdown) CHECK(record.value == 42);
  rill_machine_destroy(state.machine);
}

typedef struct clause_io_state {
  int opened;
  int closed;
  int requests;
  uint32_t fail_op;
  int fail_call;  // which call of fail_op fails; 0 fails every one
  int fail_op_calls;
} clause_io_state;

static void clause_io_request(void* userdata, rill_request* request, const rill_request_info* info) {
  clause_io_state* state = (clause_io_state*)userdata;
  uint8_t bytes[8] = {0};
  size_t len = 0;
  ++state->requests;
  if (info->service != RILL_SERVICE_FS ||
      (info->op == state->fail_op && (++state->fail_op_calls == state->fail_call || state->fail_call == 0))) {
    CHECK(rill_request_complete(request, RILL_COMPLETE_ERROR, 1, NULL, 0) == RILL_OK);
    return;
  }
  if (info->op == 1) { ++state->opened; write_u32(bytes, 17); len = 4; }
  else {
    CHECK(info->len >= 4 && read_u32(info->bytes) == 17);
    if (info->op == 2) ++state->closed;
    else if (info->op == 3) { write_u32(bytes, 1); bytes[4] = 42; len = 5; }
    else {
      // A seek (op 5) to the start answers position 0; the file is one byte long.
      const int to_start = info->op == 5 && info->len >= 12 && read_u32(info->bytes + 8) == 0;
      write_u32(bytes, to_start ? 0u : 1u);
      len = 4;
    }
  }
  CHECK(rill_request_complete(request, RILL_COMPLETE_RESPONSE, 0, bytes, len) == RILL_OK);
}

static void clause_io(const char* path, const char* mode) {
  rill_machine* machine = prepare_machine(path);
  rill_service_vtable vtable;
  rill_exit_record record;
  clause_io_state state = {0};
  if (!machine) return;
  memset(&vtable, 0, sizeof(vtable));
  vtable.struct_size = sizeof(vtable);
  vtable.on_request = clause_io_request;
  if (strncmp(mode, "fs-", 3) == 0) {
    // fs-<op> fails every call of the operation; fs-<op>-<n> fails only its nth call.
    const char* call = strchr(mode + 3, '-');
    state.fail_op = (uint32_t)atoi(mode + 3);
    state.fail_call = call ? atoi(call + 1) : 0;
    CHECK(rill_service_register(machine, RILL_SERVICE_FS, &vtable, &state) == RILL_OK);
    CHECK(rill_grant_root(machine, RILL_SERVICE_FS, RILL_RIGHT_READ | RILL_RIGHT_WRITE) == RILL_OK);
  } else {
    // CONTRACT-SERVICE-004(11): a v2 host never receives the v3 request.
    if (strcmp(mode, "console-v2") == 0) {
      CHECK(rill_service_register(machine, RILL_SERVICE_CONSOLE, &vtable, &state) == RILL_OK);
    } else {
      const rill_service_operation ops[] = {{1, RILL_RIGHT_WRITE}, {2, RILL_RIGHT_WRITE},
          {3, RILL_RIGHT_WRITE}, {4, RILL_RIGHT_READ}, {5, RILL_RIGHT_READ}, {6, RILL_RIGHT_READ}, {7, RILL_RIGHT_WRITE}};
      const uint32_t waiting[] = {CONSOLE_READ_LINE};
      const rill_service_contract console = {sizeof(console), 1999118142u, 3, RILL_RIGHT_READ | RILL_RIGHT_WRITE,
          sizeof(ops) / sizeof(ops[0]), ops, 1, waiting};
      CHECK(rill_service_register_contract(machine, RILL_SERVICE_CONSOLE, &console, &vtable, &state) == RILL_OK);
    }
    CHECK(rill_service_register(machine, RILL_SERVICE_CLOCK, &vtable, &state) == RILL_OK);
    CHECK(rill_grant_root(machine, RILL_SERVICE_CONSOLE, RILL_RIGHT_READ | RILL_RIGHT_WRITE) == RILL_OK);
    CHECK(rill_grant_root(machine, RILL_SERVICE_CLOCK, RILL_RIGHT_INVOKE) == RILL_OK);
  }
  record = run(machine);
  if (strncmp(mode, "fs-", 3) == 0) {
    CHECK(record.status == RILL_EXIT_RETURNED && record.value == 42);
    CHECK(state.opened == 1 && state.closed == 1);
  } else {
    char name[128];
    size_t length = 0;
    CHECK(record.status == RILL_EXIT_TRAPPED);
    CHECK(rill_exit_trap_name(machine, name, sizeof(name), &length) == RILL_OK);
    if (strcmp(mode, "console-v2") == 0) {
      CHECK(strcmp(name, "ServiceContractMismatch") == 0);
      CHECK(state.requests == 0);
    } else {
      CHECK(strcmp(name, "ServiceFailed") == 0);
    }
  }
  rill_machine_destroy(machine);
}

static void clause_slot_types(const char* path) {
  rill_machine* machine = prepare_machine(path);
  rill_debug_stop stop;
  int steps;
  int generic_seen = 0;
  int ordinary_typed = 0;
  if (!machine) return;
  CHECK(rill_debug_begin(machine) == RILL_OK);
  memset(&stop, 0, sizeof(stop)); stop.struct_size = sizeof(stop);
  for (steps = 0; steps < 1000; ++steps) {
    char name[256];
    size_t length = 0;
    uint32_t count = 0;
    uint32_t index;
    int generic;
    CHECK(rill_debug_step(machine, &stop) == RILL_OK);
    if (stop.reason == RILL_DEBUG_EXITED) break;
    CHECK(rill_debug_frame_function(machine, 0, name, sizeof(name), &length) == RILL_OK);
    generic = strstr(name, "identity") != NULL;
    CHECK(rill_debug_slot_count(machine, 0, RILL_DEBUG_SLOT_REGISTER, &count) == RILL_OK);
    for (index = 0; index < count; ++index) {
      uint32_t type = UINT32_MAX;
      CHECK(rill_debug_slot_type(machine, 0, RILL_DEBUG_SLOT_REGISTER, index, &type) == RILL_OK);
      if (generic) { CHECK(type == 0); generic_seen = 1; }
      else if (type != 0) ordinary_typed = 1;
    }
  }
  CHECK(generic_seen && ordinary_typed);
  CHECK(stop.reason == RILL_DEBUG_EXITED);
  rill_machine_destroy(machine);
}

static void clause_nested_debug(const char* path, int untyped) {
  rill_machine* machine = NULL;
  rill_machine_options options = {sizeof(rill_machine_options), 1};
  rill_debug_stop stop;
  rill_exit_record record;
  int32_t captured = 0;
  int saw_nested = 0;
  int saw_collected = 0;
  int steps;
  CHECK(rill_machine_create(&options, &machine) == RILL_OK);
  if (!load_graph(machine, path)) { rill_machine_destroy(machine); return; }
  CHECK(rill_machine_select_entry(machine, NULL) == RILL_OK);
  CHECK(rill_debug_begin(machine) == RILL_OK);
  memset(&stop, 0, sizeof(stop));
  stop.struct_size = sizeof(stop);
  for (steps = 0; steps < 20000; ++steps) {
    uint32_t slots = 0;
    uint32_t index;
    CHECK(rill_debug_step(machine, &stop) == RILL_OK);
    if (captured) {
      rill_debug_value old;
      memset(&old, 0, sizeof(old));
      old.struct_size = sizeof(old);
      CHECK(rill_debug_value_info(machine, captured, &old) == RILL_OK);
      if (!old.alive && !saw_collected) {
        rill_debug_value_slot stale;
        memset(&stale, 0, sizeof(stale)); stale.struct_size = sizeof(stale);
        rill_debug_task task = {0};
        task.struct_size = sizeof(task);
        CHECK(rill_debug_task_object(machine, captured, &task, &stale) == RILL_E_NOT_FOUND);
        CHECK(old.length == 0);
        CHECK(rill_debug_array_element(machine, captured, 0, &stale) == RILL_E_INVALID_ARGUMENT);
        saw_collected = 1;
      }
    }
    if (stop.reason == RILL_DEBUG_EXITED) break;
    if (rill_debug_slot_count(machine, 0, RILL_DEBUG_SLOT_REGISTER, &slots) != RILL_OK) continue;
    for (index = 0; index < slots; ++index) {
      rill_debug_slot slot;
      rill_debug_value outer, inner;
      rill_debug_value_slot child, number;
      memset(&slot, 0, sizeof(slot)); slot.struct_size = sizeof(slot);
      memset(&outer, 0, sizeof(outer)); outer.struct_size = sizeof(outer);
      memset(&inner, 0, sizeof(inner)); inner.struct_size = sizeof(inner);
      memset(&child, 0, sizeof(child)); child.struct_size = sizeof(child);
      memset(&number, 0, sizeof(number)); number.struct_size = sizeof(number);
      if (rill_debug_slot_read(machine, 0, RILL_DEBUG_SLOT_REGISTER, index, &slot) != RILL_OK) continue;
      if (rill_debug_value_info(machine, (int32_t)slot.bits, &outer) != RILL_OK ||
          !outer.alive || outer.kind != RILL_DEBUG_REF_OBJECT || outer.length != 1) continue;
      /* VM-FIBER-006(7). A live ordinary object has no receipt. */
      {
        rill_debug_task task = {0};
        task.struct_size = sizeof(task);
        CHECK(rill_debug_task_object(machine, (int32_t)slot.bits, &task, &child) == RILL_E_NOT_FOUND);
      }
      CHECK(rill_debug_object_field(machine, (int32_t)slot.bits, 0, &child) == RILL_OK);
      if (rill_debug_value_info(machine, (int32_t)child.bits, &inner) != RILL_OK ||
          !inner.alive || inner.kind != RILL_DEBUG_REF_ARRAY || inner.length != 1) continue;
      CHECK(rill_debug_array_element(machine, (int32_t)child.bits, 0, &number) == RILL_OK);
      if (number.bits != 42) continue;
      {
        char name[128];
        size_t length = 0;
        CHECK(number.type_id != 0);
        CHECK(rill_type_name(machine, number.type_id, name, sizeof(name), &length) == RILL_OK);
        CHECK(strcmp(name, "i32") == 0);
        if (untyped) {
          CHECK(child.type_id == 0);
          CHECK(rill_type_name(machine, child.type_id, name, sizeof(name), &length) == RILL_OK);
          CHECK(length == 0 && name[0] == '\0');
        } else {
          CHECK(child.type_id != 0);
          CHECK(rill_type_name(machine, child.type_id, name, sizeof(name), &length) == RILL_OK);
          CHECK(strstr(name, "i32") != NULL);
        }
      }
      if (!captured) captured = (int32_t)child.bits;
      saw_nested = 1;
    }
  }
  CHECK(saw_nested && saw_collected);
  CHECK(stop.reason == RILL_DEBUG_EXITED);
  memset(&record, 0, sizeof(record)); record.struct_size = sizeof(record);
  CHECK(rill_debug_exit(machine, &record) == RILL_OK);
  CHECK(record.status == RILL_EXIT_RETURNED && record.value == 42);
  rill_machine_destroy(machine);
}
