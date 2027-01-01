using System.Security.Cryptography;
using System.Text;
using Caldril.Hosting.Services;

namespace Caldril.Hosting.Tests;

public sealed class PreparedProgramTests
{
    private const string Policy = """
        /**
         * @library test.prepared
         * @grants read
         */
        export declare const IRequest: { Input(): number; };
        export function answer(): number { return IRequest.Input() + ("ready".length - 5); }
        """;

    private static RillNativeLibrary Library(RillNativeMethod input)
    {
        var library = new RillNativeLibrary("test.prepared", 1, "read");
        library.Interface("IRequest", requiredRights: 1).Method("IRequest.Input", input, slots: "d:");
        return library;
    }

    // spec: CONTRACT-HOST-011(1), CONTRACT-HOST-011(3), VM-DIAG-003(7)
    [Fact]
    public async Task ASecondMachineUsesThePreparedProgramAndChecksItsOwnGrants()
    {
        using var compiled = await TestPrograms.CompileAsync("prepared_reuse", Policy);
        const string entry = "prepared_reuse.ts.answer";
        var binds = 0;
        var calls = 0;
        var library = Library(call => call.Return(RillValue.FromDouble(40 + ++calls)));
        library.Bind = _ => { ++binds; return null; };

        using var fresh = compiled.Load(machine =>
            machine.RegisterNatives(Library(call => call.Return(RillValue.FromDouble(41))), 1), entry);
        var freshExit = fresh.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
        Assert.True(freshExit.Status == RillExitStatus.Returned, freshExit.Report);
        Assert.Equal("prepared_reuse.Host", Assert.Single(fresh.Modules).Name);

        RillRuntime.UseLibraryDirectory(compiled.Bin);
        using var program = RillProgram.Create();
        program.LoadProgram(compiled.Program, compiled.Std);
        program.RegisterNatives(library);
        program.Prepare(entry);
        var digest = Convert.ToHexStringLower(SHA256.HashData(File.ReadAllBytes(compiled.Program)));
        Assert.StartsWith($"{entry.Length}:{entry}\n{digest}\n", program.Identity, StringComparison.Ordinal);
        Assert.Equal(1, binds);

        using var first = program.CreateMachine();
        first.GrantNatives(library.Name, 1);
        var firstExit = first.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
        Assert.True(firstExit.Status == RillExitStatus.Returned, firstExit.Report);
        Assert.Equal(41, fresh.Result().Value.AsDouble());
        Assert.Equal(41, first.Result().Value.AsDouble());
        Assert.Equal(fresh.Accounting().Steps, first.Accounting().Steps);

        File.Delete(compiled.Program);
        using var second = program.CreateMachine();
        var refusal = Assert.Throws<RillException>(() => second.Run(RillRunLimits.Default,
            TestContext.Current.CancellationToken));
        Assert.Contains("grant test.prepared:read is not given", refusal.Message, StringComparison.Ordinal);
        Assert.Equal(1, calls);
        second.GrantNatives(library.Name, 1);
        var secondExit = second.Run();
        Assert.True(secondExit.Status == RillExitStatus.Returned, secondExit.Report);
        Assert.Equal(42, second.Result().Value.AsDouble());
        Assert.False(second.Accounting().StepsCounted);
        Assert.Equal(1, binds);
    }

    private sealed class Request
    {
        public int Value = 41;
    }

    // spec: CONTRACT-HOST-011(2), HOST-NATIVE-003(4)
    [Fact]
    public async Task TwoThreadsRunOneProgramWithIndependentMachineState()
    {
        using var compiled = await TestPrograms.CompileAsync("prepared_threads", Policy);
        using var rendezvous = new Barrier(2);
        var token = TestContext.Current.CancellationToken;
        var library = Library(call =>
        {
            if (!rendezvous.SignalAndWait(TimeSpan.FromSeconds(10), token))
                throw new RillNativeException("the second machine did not enter");
            var request = (Request)call.State!;
            call.Return(RillValue.FromDouble(++request.Value));
        });

        RillRuntime.UseLibraryDirectory(compiled.Bin);
        using var program = RillProgram.Create();
        program.LoadProgram(compiled.Program, compiled.Std);
        program.RegisterNatives(library);
        program.Prepare("prepared_threads.ts.answer");
        using var first = program.CreateMachine();
        using var second = program.CreateMachine();
        program.Dispose();
        Assert.Throws<ObjectDisposedException>(program.CreateMachine);

        (double Value, ulong Steps, int Thread) Run(RillMachine machine)
        {
            var request = new Request();
            machine.SetNativeState(library.Name, request);
            machine.GrantNatives(library.Name, 1);
            var exit = machine.Run(RillRunLimits.Default, token);
            Assert.True(exit.Status == RillExitStatus.Returned, exit.Report);
            Assert.Equal(42, request.Value);
            return (machine.Result().Value.AsDouble(), machine.Accounting().Steps, Environment.CurrentManagedThreadId);
        }

        var firstRun = Task.Factory.StartNew(() => Run(first), token, TaskCreationOptions.LongRunning, TaskScheduler.Default);
        var secondRun = Task.Factory.StartNew(() => Run(second), token, TaskCreationOptions.LongRunning, TaskScheduler.Default);
        var runs = await Task.WhenAll(firstRun, secondRun);
        Assert.NotEqual(runs[0].Thread, runs[1].Thread);
        Assert.Equal(42, runs[0].Value);
        Assert.Equal((runs[0].Value, runs[0].Steps), (runs[1].Value, runs[1].Steps));
    }

    private static async Task<TestPrograms.Compiled> CompileInitializationAsync()
    {
        var source = await File.ReadAllTextAsync(Path.Combine(TestPrograms.RepositoryRoot(),
            "components", "caldril-vm", "tests", "portable", "proofs", "prepared_initialization.ts"));
        return await TestPrograms.CompileAsync("prepared_initialization", source);
    }

    private const string VerifyEntry = "prepared_initialization.ts.verify";

    // spec: CONTRACT-HOST-012(1), CONTRACT-HOST-012(2)
    [Fact]
    public async Task AutomaticCollectionCanExhaustThePreparationWorkAllowance()
    {
        var source = Path.Combine(TestPrograms.RepositoryRoot(), "components", "caldril-vm", "tests", "portable", "proofs", "preparation_work.ts");
        using var compiled = await TestPrograms.CompileAsync("preparation_work",
            await File.ReadAllTextAsync(source, TestContext.Current.CancellationToken));
        await TestPrograms.RunHostAbiScenarioAsync("preparation-work", compiled);
    }

    private static RillProgram Prepare(TestPrograms.Compiled compiled, string entry, RillNativeLibrary? native = null)
    {
        RillRuntime.UseLibraryDirectory(compiled.Bin);
        var program = RillProgram.Create();
        try
        {
            program.LoadProgram(compiled.Program, compiled.Std);
            if (native is not null)
                program.RegisterNatives(native);
            program.Prepare(entry);
            return program;
        }
        catch
        {
            program.Dispose();
            throw;
        }
    }

    // spec: VM-ISO-011(3), VM-ISO-009(2)
    [Fact]
    public async Task GuestSpawnPreservesBootstrapRootsThroughFreshInitialization()
    {
        using var helper = await TestPrograms.CompileLibraryAsync("Bootstrap", """
            const added = [2];
            function increment(): number {
              if (added.length === 0) throw new Error("missing increment");
              return added[0];
            }
            export function roundTrip(): string {
              const captured = 40;
              return runIsolated(() => String(increment() + captured));
            }
            """);
        using var compiled = await TestPrograms.CompileAsync("bootstrap_initialization", """
            import { roundTrip } from "Bootstrap/Bootstrap.ts";
            function initialize(): number {
              let values = [0, 2];
              // Cross the default GC allocation threshold during initialization.
              for (let i = 0; i < 2050; i++) values = [i, 2];
              if (values.length <= 1) throw new Error("missing value");
              return values[1];
            }
            const initialized = initialize();
            export function verify(): void { console.log(initialized + ":" + roundTrip()); }
            """, references: [helper.ObjectFile]);
        const string entry = "bootstrap_initialization.ts.verify";
        using var program = Prepare(compiled, entry);
        var initialization = program.Initialization;
        var limits = RillRunLimits.Default with { SliceSteps = 250_000 };
        Assert.Equal(RillProgramInitializationMode.Snapshot, initialization.Mode);
        Assert.InRange(initialization.Units, 1UL, limits.SliceSteps);
        using var fresh = compiled.Load(entry: entry);
        using var prepared = program.CreateMachine();
        fresh.GrantRoot(5, 16 | 4);
        prepared.GrantRoot(5, 16 | 4);
        var expected = Run(fresh, limits);
        Assert.True(expected.Exit.Status == RillExitStatus.Returned, expected.Exit.Report);
        Assert.Equal("2:42\n", expected.Text);
        Assert.Equal(expected, Run(prepared, limits));
    }

    // spec: HOST-STEP-002(6), CONTRACT-HOST-009(2), CONTRACT-HOST-010(3), CONTRACT-HOST-011(2), VM-ISO-001(3)
    [Fact]
    public async Task APreparedMachineUsesTheFixedShareOnItsOptInDrive()
    {
        var token = TestContext.Current.CancellationToken;
        using var compiled = TestPrograms.Saved("tests/portable/proofs/metering_context_total");
        using var program = Prepare(compiled, "main");
        const ulong limit = 2048;

        void CheckBlockingRun()
        {
            using var blocking = program.CreateMachine();
            blocking.GrantRoot(5, 16);
            var completed = blocking.Run();
            Assert.True(completed.Status == RillExitStatus.Returned, completed.Report);
            Assert.Equal(0, completed.Value);
            Assert.False(blocking.Accounting().StepsCounted);
            Assert.Equal(0UL, blocking.Accounting().Steps);
        }

        await Task.WhenAll(Task.Run(CheckBlockingRun, token), Task.Run(CheckBlockingRun, token));

        using var stepped = program.CreateMachine();
        stepped.GrantRoot(5, 16);
        var stopped = stepped.Run(RillRunLimits.Default with { MaxSteps = limit }, token);
        Assert.Equal(RillExitStatus.Stopped, stopped.Status);
        Assert.Equal(RillStopReason.StepLimit, stopped.StopReason);
        var used = stepped.Accounting();
        Assert.True(used.StepsCounted);
        Assert.Equal(limit, used.Steps);
    }

    private sealed class Output(Action? afterMutation) : ConsoleServiceStub
    {
        private readonly StringBuilder text = new();

        public override ValueTask WriteAsync(string value, CancellationToken cancellationToken)
        {
            text.Append(value);
            return ValueTask.CompletedTask;
        }

        public override ValueTask WriteLineAsync(string value, CancellationToken cancellationToken)
        {
            if (value == "mutated")
                afterMutation?.Invoke();
            return WriteAsync(value + "\n", cancellationToken);
        }

        public override string ToString() => text.ToString();
    }

    private static (RillExit Exit, string Text, RillAccounting Accounting) Run(
        RillMachine machine, RillRunLimits? limits = null, Action? afterMutation = null)
    {
        var output = new Output(afterMutation);
        machine.RegisterService(new ConsoleServiceDispatcher(output));
        machine.GrantRoot(ConsoleServiceDispatcher.Kind, ServiceRights.Write);
        var exit = machine.Run(limits ?? RillRunLimits.Default, TestContext.Current.CancellationToken);
        return (exit, output.ToString(), machine.Accounting());
    }

    // spec: CONTRACT-HOST-012(2), CONTRACT-HOST-012(3)
    // spec: OPCODE-007(1), OPCODE-007(2)
    [Fact]
    public async Task SnapshotMatchesFreshOutputAccountingAndLimits()
    {
        using var compiled = await CompileInitializationAsync();
        using var program = Prepare(compiled, VerifyEntry);
        var initialization = program.Initialization;
        Assert.Equal(RillProgramInitializationMode.Snapshot, initialization.Mode);
        Assert.True(initialization.Units > 0);
        Assert.Null(initialization.FallbackReason);

        using var fresh = compiled.Load(entry: VerifyEntry);
        using var snapshot = program.CreateMachine();
        var expected = Run(fresh);
        Assert.True(expected.Exit.Status == RillExitStatus.Returned, expected.Exit.Report);
        Assert.Equal("first:42:2\n", expected.Text);
        Assert.Equal(expected, Run(snapshot));

        using var shortFresh = compiled.Load(entry: VerifyEntry);
        using var shortPrepared = program.CreateMachine();
        var shortLimit = RillRunLimits.Default with { MaxSteps = initialization.Units - 1 };
        var stopped = Run(shortFresh, shortLimit);
        Assert.Equal(RillStopReason.StepLimit, stopped.Exit.StopReason);
        Assert.Equal(stopped, Run(shortPrepared, shortLimit));

        using var tightFresh = compiled.Load(entry: VerifyEntry);
        using var tightPrepared = program.CreateMachine();
        var tightBudget = RillBudget.Default with { MaxLiveAllocations = 3 };
        tightFresh.SetBudget(tightBudget);
        tightPrepared.SetBudget(tightBudget);
        var trapped = Run(tightFresh);
        Assert.Equal("BudgetExhausted", trapped.Exit.TrapName);
        Assert.Equal(trapped, Run(tightPrepared));
    }

    // spec: CONTRACT-HOST-012(1), CONTRACT-HOST-012(3), VM-GC-006(3)
    [Fact]
    public async Task AWeakMapBuiltInAnInitializerIsCopiedForEachMachine()
    {
        using var compiled = await TestPrograms.CompileAsync("prepared_weak", """
            class Key { constructor(public id: number) {} }
            const kept = new Key(1);
            const counts = new WeakMap<Key, number>();
            counts.set(kept, 41);
            for (let i = 0; i < 100; i++) counts.set(new Key(i), i);
            export function verify(): void {
                const next = (counts.get(kept) ?? 0) + 1;
                counts.set(kept, next);
                console.log(next, counts.has(new Key(2)));
            }
            """);
        const string Entry = "prepared_weak.ts.verify";
        using var program = Prepare(compiled, Entry);
        Assert.Null(program.Initialization.FallbackReason);
        Assert.Equal(RillProgramInitializationMode.Snapshot, program.Initialization.Mode);

        using var fresh = compiled.Load(entry: Entry);
        var expected = Run(fresh);
        Assert.True(expected.Exit.Status == RillExitStatus.Returned, expected.Exit.Report);
        Assert.Equal("42 false\n", expected.Text);
        for (var round = 0; round < 2; round++)
        {
            using var machine = program.CreateMachine();
            Assert.Equal(expected, Run(machine));
        }
    }

    // spec: CONTRACT-HOST-012(1), CONTRACT-HOST-012(2)
    [Fact]
    public async Task NativeInInitializerRunsOnlyInTheMachine()
    {
        using var compiled = await TestPrograms.CompileAsync("prepared_native", """
            /**
             * @library test.prepared
             * @grants read
             */
            export declare const IRequest: { Input(): string; };
            let observed = IRequest.Input();
            export function verify(): void { console.log(observed); }
            """);
        var calls = 0;
        var library = new RillNativeLibrary("test.prepared", 1, "read");
        library.Interface("IRequest", requiredRights: 1).Method("IRequest.Input", call => call.Return(call.NewString($"{++calls}")), slots: "s:");
        using var program = Prepare(compiled, "prepared_native.ts.verify", library);

        var initialization = program.Initialization;
        Assert.Equal(RillProgramInitializationMode.Fresh, initialization.Mode);
        Assert.Equal(0UL, initialization.Units);
        Assert.Contains("reached CALL_NATIVE", initialization.FallbackReason, StringComparison.Ordinal);
        Assert.Equal(0, calls);

        using var machine = program.CreateMachine();
        machine.GrantNatives(library.Name, 1);
        var result = Run(machine);
        Assert.True(result.Exit.Status == RillExitStatus.Returned, result.Exit.Report);
        Assert.Equal("1\n", result.Text);
        Assert.Equal(1, calls);
    }

    // spec: VM-ISO-011(1), CONTRACT-HOST-011(2)
    [Fact]
    public async Task ConcurrentMachinesAndALaterMachineGetPrivateInitializedObjects()
    {
        using var compiled = await CompileInitializationAsync();
        using var program = Prepare(compiled, "prepared_initialization.ts.verifyConcurrent");
        Assert.Equal(RillProgramInitializationMode.Snapshot, program.Initialization.Mode);
        Assert.InRange(program.Initialization.Units, 1UL, RillRunLimits.Default.SliceSteps);
        using var firstMutation = new ManualResetEventSlim();
        using var bothMutated = new Barrier(2);
        var token = TestContext.Current.CancellationToken;
        var timeout = TimeSpan.FromSeconds(10);

        // Order the writes so shared state would increment from 42 to 44.
        // Neither machine reads the result until both have written.
        int RunConcurrent(bool first)
        {
            if (!first)
                Assert.True(firstMutation.Wait(timeout, token), "the first machine did not mutate");
            using var machine = program.CreateMachine();
            var result = Run(machine, afterMutation: () =>
            {
                if (first)
                    firstMutation.Set();
                if (!bothMutated.SignalAndWait(timeout, token))
                    throw new TimeoutException("the peer machine did not mutate");
            });
            Assert.True(result.Exit.Status == RillExitStatus.Returned, result.Exit.Report);
            Assert.Equal("mutated\nfirst:42:2\n", result.Text);
            return Environment.CurrentManagedThreadId;
        }

        var firstRun = Task.Factory.StartNew(() => RunConcurrent(true), token, TaskCreationOptions.LongRunning, TaskScheduler.Default);
        var secondRun = Task.Factory.StartNew(() => RunConcurrent(false), token, TaskCreationOptions.LongRunning, TaskScheduler.Default);
        var threads = await Task.WhenAll(firstRun, secondRun);
        Assert.NotEqual(threads[0], threads[1]);

        using var later = program.CreateMachine();
        var laterRun = Run(later);
        Assert.True(laterRun.Exit.Status == RillExitStatus.Returned, laterRun.Exit.Report);
        Assert.Equal("mutated\nfirst:42:2\n", laterRun.Text);
    }
}
