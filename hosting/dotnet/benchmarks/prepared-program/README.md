# Prepared-program request benchmark

This benchmark times the C Host ABI used by Caldril.Hosting. It reads all RMOD bytes into
memory and prepares one program before the request trials. See the measurements in
[Prepared programs](../../../../../../engineering/prepared-program-design.html#prepared-request-latency-and-attribution).

## Build and run

Run from the repository root on Linux with GCC 15. The optional CPU affinity below keeps
the benchmark on one logical CPU. Choose a CPU in your affinity mask.

```bash
set -o pipefail
export MSBUILDDISABLENODEREUSE=1 DOTNET_CLI_USE_MSBUILD_SERVER=0 UseSharedCompilation=false
rl run dev.build -- --skip-wasm
rl run vm.build -- --config release --target caldril_host
bench=components/caldril-vm/hosting/dotnet/benchmarks/prepared-program
out=.tmp/prepared-program
host=components/caldril-vm/out/build/linux-gcc/Release
mkdir -p "$out"
export LD_LIBRARY_PATH="$PWD/$host"
bin/caldril-compile "$bench/policy.ts" -o "$out/policy.rmod"
cp "$bench/floor.rmod" "$out/floor.rmod"
bin/caldril-compile "$bench/ScopeFacade.rproj" -o "$out/ScopeFacade.rmod"
bin/caldril-compile "$bench/ScopePolicy.rproj" -r "$out/ScopeFacade.rmod" -o "$out/ScopePolicy.rmod"
g++-15 -std=c++20 -O2 -g -Wall -Wextra -Wpedantic -Werror -Icomponents/caldril-vm/include \
  "$bench/benchmark.cpp" -L"$host" -lcaldril_host -o "$out/benchmark"
libs=(bin/std/Caldril.TypeScript.Runtime.rmod)
cpu=7
taskset -c "$cpu" "$out/benchmark" "$out/policy.rmod" "${libs[@]}"
taskset -c "$cpu" "$out/benchmark" "$out/floor.rmod"
taskset -c "$cpu" "$out/benchmark" --scopes "$out/ScopePolicy.rmod" "$out/ScopeFacade.rmod" "${libs[@]}"
sha256sum "$out/"{policy,floor,ScopePolicy,ScopeFacade}.rmod "${libs[@]}"
```

The original TypeScript policy checks an operation against a `Set<string>`. The floor, a prebuilt module
(`floor.caldril` is its source), checks the operation against literals and needs no library. The scope policy
checks each scope in turn. One prepared program serves 0, 3, 10 and 30 scopes.
The harness binds a packed UTF-8 array through per-machine native userdata. The test facade, a TypeScript
library of native interfaces, returns the array in one callback and makes a typed decision object. It registers ambient test methods with no grants or world services. With scopes
present, `orders.write` comes last.
The harness checks the returned decision and exactly three native calls for each request
(operation ID, scopes and decision).

## Timing and accounting

- The whole-request interval runs from prepared create to the typed result. Destroy is timed
  separately. The phase timings are separate trials with clocks at Ready, after userdata and
  `rill_machine_begin`, after all initializers, and after the result. `begin` sets up the session,
  entry frame and first initializer frame. Preparation, accounting queries and result checks
  are outside the whole-request interval.
- Calibration uses a trace and one-unit stepped slices to find each generated `<init>` through
  its `RET`, including work in callees. The ABI can charge more than one unit for one dispatch.
  Read cumulative units, heap and live-allocation peaks, and native calls at each return.
  Time the matching budgets without tracing, once for all initializers and in separate trials
  once per initializer. A module slice includes the VM work that advances to the next frame and
  the cost of its ABI drive call. Peak counters are cumulative high-water marks.
- Warm the cases 20 times and time them 10,000 times each, rotating the first case and reversing
  the order on alternate rounds. Print the median and nearest-rank p95 and p99. The legacy
  fresh versus prepared comparison runs afterwards with 200 samples per Ready path, alternating
  the two paths in a separate series.
- Trace calibration executes the original initializer boundaries. A timed first slice that
  covers the whole prefix can install the snapshot. Per-module timing for a multi-initializer
  program drives the original boundaries because its first slice covers only one initializer.
- Read process RSS from `/proc/self/smaps_rollup` at the warmed baseline and after each 1,000
  full create/run/destroy cycles. The same prepared handle stays alive through ten batches for
  each scenario. The harness also checks that a machine survives release of the host's program handle.

The positional form accepts a synchronous policy with the entry module first and its dependencies
after it. Initializer attribution recognizes the TypeScript frontend's generated `<init>` names.

## Profile

Repeat a selected request phase enough times to collect CPU samples. `--scopes --profile`
uses the 30-scope request. In the call graph, entry samples pass through `profilePhase` and
initializer samples pass through `stepInitializer`. Use DWARF unwinding for the Release library.

```bash
perf record -g --call-graph dwarf -o "$out/scopes-entry.perf" -- \
  taskset -c "$cpu" "$out/benchmark" --scopes --profile entry 200000 \
  "$out/ScopePolicy.rmod" "$out/ScopeFacade.rmod" "${libs[@]}"
perf report --stdio -i "$out/scopes-entry.perf"
```

On Linux x86-64, the fallback records leaf PCs with a 1 ms process CPU timer when the selected
`rill_machine_step` is in progress. The entry uses budget 50000. To sample an initializer, use
`--profile init` and the calibrated combined initializer budget for that fixture. GNU binutils
resolve PCs in the Release library. Stripped system libraries use the loader's exported names
where available. This method produces leaf samples only.

```bash
gcc-15 -O2 -shared -fPIC -Wall -Wextra -Werror -Icomponents/caldril-vm/include \
  "$bench/profile-sample.c" -ldl -o "$out/sample.so"
taskset -c "$cpu" env LD_PRELOAD="$PWD/$out/sample.so" BENCH_PROFILE_BUDGET=50000 \
  BENCH_PROFILE_OUTPUT="$out/scopes-entry.tsv" "$out/benchmark" --scopes --profile entry 200000 \
  "$out/ScopePolicy.rmod" "$out/ScopeFacade.rmod" "${libs[@]}"
python3 "$bench/profile-symbols.py" "$out/scopes-entry.tsv"
```
