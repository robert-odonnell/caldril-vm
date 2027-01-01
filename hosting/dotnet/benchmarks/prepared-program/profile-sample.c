#define _GNU_SOURCE
#include <dlfcn.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include <ucontext.h>
#include <caldril/caldril_host.h>

/* A leaf-PC sampler for the single-threaded Linux/x86-64 harness when perf
 * events are unavailable. The drive budget selects the phase to sample. */
static rill_status (*next_step)(rill_machine *, uint64_t, rill_drive_result *);
static uint64_t budget_filter;
static volatile sig_atomic_t in_phase;
static volatile sig_atomic_t n;
static uintptr_t pcs[200000];
static const char *output_path;

static void sample(int signal, siginfo_t *info, void *ctx) {
  (void)signal;
  (void)info;
  if (in_phase && n < (sig_atomic_t)(sizeof(pcs) / sizeof(pcs[0])))
    pcs[n++] = ((const ucontext_t *)ctx)->uc_mcontext.gregs[REG_RIP];
}

__attribute__((constructor)) static void start_sampling(void) {
  next_step = dlsym(RTLD_NEXT, "rill_machine_step");
  const char *budget = getenv("BENCH_PROFILE_BUDGET");
  output_path = getenv("BENCH_PROFILE_OUTPUT");
  if (!next_step || !budget || !output_path) {
    fputs("profile sampler requires BENCH_PROFILE_BUDGET and BENCH_PROFILE_OUTPUT\n", stderr);
    exit(1);
  }
  budget_filter = strtoull(budget, NULL, 10);
  const struct sigaction action = {.sa_sigaction = sample, .sa_flags = SA_SIGINFO | SA_RESTART};
  const struct itimerval timer = {{0, 1000}, {0, 1000}};
  if (sigaction(SIGPROF, &action, NULL) || setitimer(ITIMER_PROF, &timer, NULL))
    abort();
}

rill_status rill_machine_step(rill_machine *machine, uint64_t budget, rill_drive_result *out) {
  in_phase = budget == budget_filter;
  rill_status result = next_step(machine, budget, out);
  in_phase = 0;
  return result;
}

__attribute__((destructor)) static void dump_samples(void) {
  const struct itimerval timer = {{0, 0}, {0, 0}};
  if (setitimer(ITIMER_PROF, &timer, NULL))
    abort();
  FILE *file = fopen(output_path, "w");
  if (!file)
    abort();
  if (n == (sig_atomic_t)(sizeof(pcs) / sizeof(pcs[0])))
    fputs("profile sample buffer full\n", stderr);
  for (sig_atomic_t i = 0; i < n; ++i) {
    Dl_info location;
    if (dladdr((void *)pcs[i], &location)) {
      const uintptr_t offset = pcs[i] - (uintptr_t)location.dli_fbase;
      fprintf(file, "%s\t%jx\t%s\n", location.dli_fname, (uintmax_t)offset,
              location.dli_sname ? location.dli_sname : "??");
    } else {
      fputs("??\t0\t??\n", file);
    }
  }
  fclose(file);
}
