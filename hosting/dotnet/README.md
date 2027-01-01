# Caldril.Hosting

Embeds the Caldril machine in a .NET process through the Caldril Host ABI (`caldril_host`), which the
package carries for each platform it was built for under `runtimes/<rid>/native`. The library
adds no authority of its own: the host decides what a program may reach, and the rules are the
Host ABI chapter's (`spec/60-contracts-and-host-profiles/07-host-abi.html`, in particular the rule
on this library, which states its defaults, its hard stop, its thread rule and how it finds
`caldril_host`).

This binding requires Host ABI major version 5. Trap details need the optional
`trap-details` feature. `SetTrapStream` hands the host each isolate's trap as it happens, whether or
not anything joins that isolate; it needs the optional `trap-stream` feature. `Run(RillRunLimits)` reserves its step limit for the root
and deferred isolates.
`Accounting().Steps` counts work from the stepped drive and
`Accounting().StepsCounted` is false after the blocking `Run()`.

With ABI 5.4 and `machine-image`, `BeginDeferred` leaves service calls for the host to answer.
After `Step` returns `Blocked`, read `Pending` and call `Complete`, or ask for an image with
`RequestPause`. On success, copy and save the image. Call `ConfirmPause` once the save commits
and dispose the machine. Call `CancelPause` only if the save definitely failed. Recreate the
same program, bindings and limits on a fresh machine before calling `Restore` and `Complete`.
The host decides who may resume and verifies that the stored image belongs to this wait.
For coordination across workers, see [Caldril.Durable](https://github.com/robert-odonnell/caldril-embedding/blob/main/DURABLE.md).

```csharp
using var machine = RillMachine.Create();          // bounded by RillBudget.Default
machine.LoadProgram("policy.rmod", "std");
machine.RegisterNatives(library, library.RightsMask("read"));
machine.SelectEntry("check");                       // binds and checks every native first
var exit = machine.Run(RillRunLimits.Default with { MaxSteps = 200_000, Deadline = TimeSpan.FromMilliseconds(5) });
if (exit.Status == RillExitStatus.Returned)
    Console.WriteLine(machine.Result().Value.AsDouble());
Console.WriteLine(machine.Accounting().Steps);      // exact, the same on every host
```

Prepare the policy once when the host handles more than one request:

```csharp
using var program = RillProgram.Create();
program.LoadProgram("policy.rmod", "std");
program.RegisterNatives(library);
program.Prepare("check");

// Repeat for each request. Separate machines may run on separate threads.
using var invocation = program.CreateMachine();
invocation.GrantNatives(library.Name, library.RightsMask("read"));
invocation.SetNativeState(library.Name, request);  // Native callbacks read RillNativeCall.State.
var decision = invocation.Run(RillRunLimits.Default);
```

- `await machine.RunAsync(limits, cancellationToken)` drives the same slices and keeps the same
  accounting. A pending service can release the caller's thread until it replies. Await the
  result before disposing the machine, including after cancellation. A late reply is discarded.
- `Run(RillRunLimits, CancellationToken)` steps the machine and stops it hard at a step limit, a
  deadline or a cancellation; `Run()` is the blocking run, whose shutdown is cooperative.
- `Accounting().Steps` counts the root and its deferred isolates on the stepped drive. After
  blocking `Run()`, `Accounting().StepsCounted` is false and `Steps` is zero. Each machine
  created from a prepared program starts its own total and pays for any snapshot it installs.
- `RillBudget` holds all nine limits, every one finite by default.
- `RillNativeLibrary` implements native interfaces a program declares; `RillNativeCall` reads and
  builds the program's values.
- `Result()` is the entry's typed result, `Accounting()` what the run used, `Modules` the loaded
  modules with their SHA-256 digests.
- One machine is driven by one thread at a time; separate machines may run at once.

Build the package with `rl run hosting.pack` after `rl run package.build`.
