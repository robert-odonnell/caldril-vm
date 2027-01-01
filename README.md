# Caldril VM

This repository is the Caldril VM: the standalone C++ runtime for RMOD v10
modules. It contains the RMOD reader, linker, verifier, template loader,
interpreter, host services, and the Host ABI. The command-line tools are
`caldril-run`, `caldril-debug`, `caldril-trace`, `caldril-disassemble`, and
`caldril-observe`. `hosting/dotnet`
is the .NET hosting library, Caldril.Hosting, built on the Host ABI. It contains no
Caldril frontend or compiler.

caldril-system mounts it at `components/caldril-vm`. The VM builds on its own with
the CMake presets below; the browser tests and the hosting tests also use the
compiler that caldril-system packages in its `bin/`.

## Build with Visual C++

The repository-level Windows gate discovers the latest installed Visual Studio
or Build Tools instance with `vswhere`, imports its x64 developer environment,
and then builds both the VM and compiler:

```powershell
pwsh -NoProfile -File ..\..\eng\test-windows.ps1
```

To build only the VM, first open an x64 Visual Studio developer PowerShell.
Then, from this directory:

```powershell
cmake --preset windows-msvc
cmake --build --preset windows-msvc-debug
ctest --preset windows-msvc-debug
```

Release executables are built with:

```powershell
cmake --build --preset windows-msvc-release
ctest --preset windows-msvc-release
cmake --install out/build/windows-msvc --config Release
```

The tools are placed under `out/build/windows-msvc/<configuration>` by Ninja
Multi-Config. The preset invokes `cl.exe`, so it uses the current Visual C++
toolchain without depending on a particular Visual Studio release or requiring
the IDE. The install command copies the Release executables to
`out/install/windows-msvc/bin`.

## Build with GCC 15 on Linux

On Linux the VM is built by GCC 15 (`gcc-15`/`g++-15`, from the
`ubuntu-toolchain-r/test` PPA on Ubuntu 24.04), with CMake and Ninja, through the `linux-gcc` preset. Warnings are
errors here too, and the floating-point flags are the same explicit
`-ffp-contract=off -fno-fast-math`. From this directory:

```bash
cmake --preset linux-gcc
cmake --build --preset linux-gcc-debug
ctest --preset linux-gcc-debug
cmake --build --preset linux-gcc-release
ctest --preset linux-gcc-release
```

The preset `linux-gcc-asan` is the same build with AddressSanitizer and
UndefinedBehaviorSanitizer in every target, in `out/build/linux-gcc-asan`
(`cmake --preset linux-gcc-asan`, `ctest --preset linux-gcc-asan-debug`, or
`rl run vm.test --preset linux-gcc-asan`). The module loader's mutation fuzzer,
`rill_vm_loader_fuzz`, runs a short pass as the CTest test `loader-fuzz` and
longer ones through `rl run vm.fuzz`; see
[`../../engineering/vm-loader-hardening.html`](../../engineering/vm-loader-hardening.html).

The tools land in `out/build/linux-gcc/<configuration>` beside
`libcaldril_host.so`, which they find through an RPATH of `$ORIGIN`, so a copy of
the directory keeps working; `../../eng/build-linux.sh` packages them into `bin`,
and lays out the host SDK in `bin/sdk` (headers, `caldril_host`, `rill_stdhost` and the
Caldril.Hosting package) with the CMake package [`sdk/CaldrilHostConfig.cmake`](sdk/CaldrilHostConfig.cmake).
The shared library exports the Host ABI and hides the runtime linked into it,
as the Windows DLL does. `../../eng/test-linux.sh` is the Linux counterpart of the
Windows gate, and `../../scripts/setup/linux.sh` installs the toolchain.

## Tools

- `caldril-disassemble <module.rmod>` prints the RMOD header and section directory, then
  disassembles ordinary functions and reports how many templates it holds.
- `caldril-observe <module.rmod> <report.json> 0` verifies a module graph and writes
  a JSON report. Replace `0` with a limit from 1 to 20,000 to record execution.
- `caldril-run <module.rmod>` loads the complete module graph, verifies it, and runs
  `main`.
- `caldril-trace <module.rmod>` performs the same verified load and writes an
  instruction trace to stderr while the program runs.
- `caldril-debug <module.rmod>` performs the same verified load but takes commands at a
  prompt instead of running: breakpoints by `file:line` or function name,
  stepping by source line (`step`, `next`, `finish`) or by instruction
  (`stepi`), a backtrace with frame selection, source listing, disassembly, and
  `info locals` / `info registers` for the selected frame, and `print <name>`
  for one binding and what it holds. A string prints as its text, an array as
  its elements, and an object, record, or struct as its fields; a path reads
  further into one (`print who.name`, `print numbers[2]`,
  `print board.rows[0].width`). Locals and fields are named when the
  program was compiled with `--debug` and its `.rdbg` sidecar sits beside the
  module, and `info module` lists the file's top-level variables; without it locals still
  read back by slot and fields by ordinal. Type `help` at
  the prompt for the full list. It additionally accepts `--break
  <file:line|function>`, repeated `--source-path <directory>` for sources that
  have moved since the program was compiled, and `--start` to begin running at
  once. The debugger and the program share one standard input, so a line typed
  while the program waits on a console read goes to the program.

  `caldril-debug <module.rmod> --dap` serves the Debug Adapter Protocol on standard
  input and output instead of the prompt, so a protocol client drives the same
  session: breakpoints by line, the call stack and named locals, values that
  open in the variables view — an array's elements, an object's fields, a
  struct's fields, each opening in turn — evaluation of a name or a path into
  a value in a frame, and the program's own output as protocol output rather
  than on the protocol stream. It serves `initialize`, `launch`, `attach`,
  `setBreakpoints`, `setExceptionBreakpoints`, `configurationDone`, `threads`, `stackTrace`, `scopes`,
  `variables`, `evaluate`, `source`, `disassemble`, `continue`, `next`,
  `stepIn`, `stepOut`, `pause`, `terminate`, and `disconnect`. Any DAP client can drive it
  directly. The extension under caldril-compiler's `editors/vscode` registers the debug type VS
  Code needs, and compiles TypeScript projects and shows their errors. Standard input and
  output become binary in this mode, so that a frame's byte count and its CRLF
  separators survive the Windows console layer.

  Serving the protocol there costs the program its console: one process has
  one standard input, so a program that read a line would be reading the
  protocol. It is therefore given none — a console read reports end of input
  rather than racing the adapter for bytes. `caldril-debug <module.rmod> --dap-pipe
  <path>` serves the same protocol over a named pipe (a Unix domain socket off
  Windows) instead, which leaves the standard streams to the program: run that
  way in a terminal, it reads and writes its console exactly as it does under
  the prompt, and its output is its own rather than relayed. When the session ends
  there, `caldril-debug` waits for Enter, so that the terminal does not close with the output. A bare name is
  taken to mean a pipe of that name, so `--dap-pipe caldril-dap-1` is enough.

`caldril-run`, `caldril-trace`, and `caldril-debug` accept `--entry <export>` (the export's own name, or its qualified name where two share it), repeated
`--module-path <directory>`, and `--raw-console`. Arguments after `--` are made
available to the Caldril program. The tools look for a referenced module in the `std` folder beside the real
executable, following links, and then beside the referring RMOD. One or more
`--module-path <directory>` options replace `std` in that search, in order.
`--module <file>` loads a specific dependency before the search. The working
directory is not searched. A missing module or a SHA-256 mismatch fails the
load and names the directories searched.

For a deterministic work limit, run `caldril-run program.rmod --max-instructions N`.
N is an unsigned 64-bit decimal count. Zero allows no instruction to start.
`--report-instructions` also works by itself and writes `instructions: C` to
stderr at exit. The count includes module initialization, other fibers and
spawned isolates. A parked instruction costs one across suspension and resumption.

If the next instruction would exceed N, `caldril-run` exits with status **3** and
writes `instruction budget N exhausted at C` to stderr, where C includes any
overdraft and owed work. An exact-limit return
keeps the program's own status, and a trap keeps its report and status 1.
A program returning 3 itself has no exhaustion diagnostic. Invalid options
exit with status 2. See [the tool rules](../../spec/50-virtual-machine/15-diagnostics-and-observability.html).

The Windows host layer uses the Win32 console API and Visual C++ CRT console
functions. Fibers park in the per-isolate scheduler. Internal work, filesystem
completion, ports, joins, cancellation, and timer deadlines wait on and notify
the isolate's OS-backed scheduler signal. POSIX terminal support
remains behind platform guards, so Windows builds do not include `poll.h`,
`unistd.h`, or `termios.h`.

The native suite covers RMOD loading, linking, verification,
template stamping transactions, execution, scheduling/cancellation, isolates,
GC, disassembly, and debugger stepping without invoking a compiler.
## Build for the browser

The runtime also targets WebAssembly, so a page can run an RMOD v10 module
without a server. The toolchain is Emscripten, which the .NET `wasm-tools`
workload already installs, so nothing separate is needed:

```powershell
dotnet workload install wasm-tools
pwsh -NoProfile -File ..\..\eng\build-wasm.ps1
```

On Linux, `../../eng/build-wasm.sh` does the same with the workload's Linux
packs, which carry the same Emscripten release (3.1.56) and use the system
`python3`.

That builds `rill_vm_browser` from `src/tools/browser`, and places
`caldril-vm.js`, `caldril-vm.wasm`, and the `caldril-runtime.js` wrapper beside the
browser compiler in `bin/wasm`.

The browser host implements the WASM step profile
([`HOST-WASM-STEP`](../../spec/60-contracts-and-host-profiles/09-wasm-step-profile.html)):
a page owns its event loop and will not give the machine a thread, so the host
drives the machine rather than being blocked by it. It calls
`rill_machine_begin`, then `rill_machine_step` with a budget of charged units
until a step reports exit or exhaustion. Between steps the page
repaints, a host service can complete, and a program parked on a timer costs
nothing. The host sees the runtime only through `caldril/caldril_host.h` and
`caldril/caldril_stdhost.h`, so it is exactly what a third-party host would write.

Modules are read from the Emscripten file system, so references resolve there
as they do on disk:

```js
import { loadRillRuntime } from './caldril-runtime.js';

const caldril = await loadRillRuntime();
const library = new Uint8Array(await (await fetch('./std/Caldril.TypeScript.Runtime.rmod')).arrayBuffer());
const { exitCode, output, error, files } = await caldril.run(moduleBytes, {
    references: { 'Caldril.TypeScript.Runtime.rmod': library },
    allow: 'console:write',
});
```

A page that holds its modules as bytes, under names of its own, passes them
as `moduleFiles` instead: a complete list of `{ label, bytes }`, the
toolchain's modules included, with no directory search at all. Each module is
known by the name it encodes, whatever its label; the label only names the
file in a refusal (a duplicate name, a missing import, a pin that does not
match, an invalid module), and `moduleLabel` names the entry. A module nothing
references loads as well, so a page can load every module it has and let the
entry decide. In C the same is `rill_browser_open_files`, and natively
`caldril-run --module <file>` (`CONTRACT-HOST-004(8)`).

```js
const result = await caldril.run(entryBytes, {
    moduleLabel: 'app.bundle',
    moduleFiles: [{ label: 'std.bundle', bytes: std }, { label: 'parts.bundle', bytes: parts }],
});
```

`run` takes the same authority `--allow` takes, and grants no service by default:
a console write then traps exactly as it does under `caldril-run` (`VM-CAP-001`).
Pass `allow: 'console:write'`, or an array of such values, for what the program
needs. What it can reach is inside the page: an in-memory file system and no
network.

### The page is the console

A page has neither of the streams a console usually is, so the host takes both
ends through `rill_stdhost`: output goes to a sink the page drains between
steps, and input is whatever the page pushes in
(`rill_stdhost_console_take_input`, `rill_stdhost_console_push_input`). That is
the other answer to what `close_standard_input` solves — a host with no
standard input at all, but with input to give, takes the console's input over
instead of closing it, because a closed input is at its end for good.

Output is taken byte for byte as the program wrote it, not line by line, so a
prompt with no newline after it appears when it is written rather than when
the next line ends. That is what an interactive program needs, and it is why
`onOutput` exists beside the `output` the result carries:

```js
const running = caldril.run(moduleBytes, {
    onOutput: (text) => screen.append(text),
    // A program polling for input is runnable and getting nothing done, so an
    // interactive run lets the page rest between steps once it goes quiet.
    idleSleepMs: 8,
});

// Whatever someone typed, with the newline its reader is waiting for.
caldril.writeInput(`${line}\n`);
```

### Driving from a worker

Handing the event loop back between steps keeps a page responsive, but it is
still the page's event loop, and a program that polls for input is runnable
work competing with the document that draws it. `caldril-worker.js` gives the
drive a thread of its own; `loadRillRuntimeInWorker` is the page's end of it
and answers the same verbs over messages:

```js
import { loadRillRuntimeInWorker } from './caldril-runtime.js';

const caldril = await loadRillRuntimeInWorker();
const ended = caldril.run(moduleBytes, { onOutput: (text) => screen.append(text) });
caldril.writeInput(`${line}\n`);
```

Nothing about the host changes: the worker loads the same `caldril-runtime.js`
and calls the same verbs. Input arrives while the run is still outstanding
because the drive yields to the worker's event loop between steps, which is
when a message waiting there is delivered. The callbacks in `run`'s options
cannot cross a thread, so the page's end keeps them and calls them with what
the worker reports.

### Services written in C++ in the same module

A page's own services are JavaScript (`services` in `run`'s options). A module
can also carry services written in C or C++, which the machine calls directly
through the Host ABI, as a native host's are. The browser host
is the object library `rill_browser_host`, and `rill_vm_browser_module` builds
a module with it exactly as `caldril-vm.js` is built; that module's own code
registers its services before the page opens a program:

```cmake
add_subdirectory(${RILL_SYSTEM_ROOT}/components/caldril-vm caldril-vm EXCLUDE_FROM_ALL)
add_executable(my_vm main.cpp services.cpp)
rill_vm_browser_module(my_vm my-vm createMyVm)  # my-vm.js, my-vm.wasm
```

```cpp
#include "caldril/caldril_browser_host.h"

// Before rill_browser_open; the registration lasts until rill_browser_close.
rill_browser_add_native_service(200, &contract, &vtable, state, RILL_RIGHT_INVOKE);
```

The module exports every `rill_browser_*` verb, so `new RillRuntime(vm, [],
[])` drives it unchanged. Registration grants the root only the rights passed;
a duplicate kind, a grant outside the contract's domain or an incomplete
vtable is refused with the reason in `rill_browser_diagnostic`. The machine
never calls the service's `release`; `rill_browser_close` does, once. Built
as a subdirectory, `components/caldril-vm/` defines no tests, and a native consumer links
`caldril_host` and `rill_stdhost` instead.

Native method and factory callbacks take `rill_native_call` by value as their
second argument. Build linked C and C++ hosts against headers of the library's
Host ABI major version. The browser module links with WebAssembly i64 support for
JavaScript exports, where a callback context is a `BigInt`.

### Where isolates run

An isolate is an independent execution context, and what a context *is*
belongs to the host: `HOST-NATIVE-002` already made the thread optional. The
runtime asks an `IExecutionContexts` provider
(`src/runtime/vm/isolate/execution_context.h`), which answers one of three
ways — it started the isolate, it has none to give and the machine should
advance it, or it refuses. With the default provider a blocking drive gets
one OS thread per isolate, and a stepped drive time-slices its isolates.
Fixed C0 shares are opt-in. Use
`rill_machine_begin_with_step_limit` to give the root and deferred isolates the full
total. A host that starts independent contexts uses
`rill_machine_begin_with_step_shares` and
`rill_machine_set_contexts_with_step_shares` to reserve credit for them before they start.
`rill_machine_step_accounting` reports the combined charge and unreserved credit.

The browser answers "none to give", so the machine time-slices those isolates
inside its own drive: a step divides its budget between the root and each
deferred isolate. Spawning and joining isolates therefore work in a page, on the
one thread a page has.

`RILL_VM_SINGLE_THREADED` remains as a build option for a platform with no
threads at all. It supplies a refusing provider and runs file I/O on the
caller, in submission order.

### What the browser runtime still gives up

- **Standard input is the page's to supply.** There is no reader thread and no
  stream to read, so the console's input is whatever the page hands over with
  `writeInput`. A page that hands over nothing leaves a reading program
  waiting, exactly as an empty terminal would; `endInput` is what says there
  will be no more.
- **File I/O runs on the caller** under `RILL_VM_SINGLE_THREADED`. The ordered
  queue still runs operations in submission order, so a handle sees its
  operations in sequence; what is lost is the overlap, not the ordering.

Everything else is the runtime `caldril-run` runs: the same loader, verifier,
interpreter, fibers, GC, traps, and grants. Two portability points are worth
knowing. Emscripten compiles catch blocks away unless asked, and the runtime
catches, so the browser build is linked with `-fwasm-exceptions`; that needs a
browser with WebAssembly exception handling. And libc++ still has no
floating-point `std::from_chars`, so `src/runtime/vm/intrinsics/parse_float.h`
supplies one. `tests/native/parse_float_tests.cpp` holds it to what the native
`std::from_chars` answers, case by case.

The browser runtime is deliberately outside `eng/verify-windows.ps1`, so the
clean-clone gate does not require the `wasm-tools` workload.

### The same bits on every host

A program computes the same floating-point bits in the browser as under
`caldril-run` (`INTRINSIC-CORE-008(3)`). Host math libraries can differ in the last bit.
`src/runtime/vm/f64_math.h` routes transcendental intrinsics to the bundled
fdlibm port in `third_party/ieee754`. The C library supplies correctly rounded
`sqrt` and the exact results of `floor`, `ceil`, `trunc`, `round` and `fmod`.
Every target is compiled without floating-point contraction (`/fp:precise`;
`-ffp-contract=off -fno-fast-math`), because a fused multiply-add rounds once
where the source rounds twice.

`rill_vm_portable_tests` checks both builds against the recorded math and
number formatting in `tests/portable/fixtures/f64-math.bin` over 34,451 inputs
and 3,224 power pairs. Regenerate it with `rl run vm.generate-math-fixture`
after a native build. CTest runs the native tests. The command
`..\..\eng\build-wasm.ps1 -Test` builds them with Emscripten and runs them under Node.
