using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using Caldril.Hosting.Services;

namespace Caldril.Hosting.Tests;

// The stepped drive and its hard stop (CONTRACT-HOST-010(3)): a program
// that never ends, even in a finally, is stopped at the limit the host chose, and runs nothing
// afterwards. The blocking Run's shutdown is cooperative and could not stop it.
public sealed class SteppedDriveTests
{
    // spec: CONTRACT-HOST-004(7)
    [Fact]
    public async Task ATrappedExitExposesStructuredFrames()
    {
        // Level 3 checks the missing item at the read. Level 4 refuses it.
        using var program = await TestPrograms.CompileAtLevelAsync(3, "trap_details", """
            const items = [1];
            function pick(at: number): number { return items[at]; }
            export function run(): number { return pick(1); }
            """);
        using var machine = program.Load(entry: "trap_details.ts.run");
        Assert.True(RillRuntime.AbiVersion >> 16 == 5);
        var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
        Assert.Equal(RillExitStatus.Trapped, exit.Status);
        var details = Assert.IsType<RillTrapDetails>(exit.TrapDetails);
        Assert.False(details.Truncated);
        Assert.Collection(details.Frames,
            frame => Assert.Equal("pick", frame.Function),
            frame => Assert.Equal("run", frame.Function));
    }

    private const string Forever = """
        let n = 0;
        try {
          n = 1;
        } finally {
          while (true) n = n + 1;
        }
        """;

    private const string Counts = """
        export function count(): number {
          let total = 0;
          for (let i = 0; i < 1000; i++) total += i;
          return total % 1000;
        }
        """;

    private const string CountsEntry = "counts.ts.count";

    // Sixteen concatenations with a staging copy and a heap copy.
    private const string Doubles = """
        let s = "0123456789abcdef";
        for (let i = 0; i < 16; i++) s = s + s;
        """;

    // Execution contexts are set through the C ABI, as in CONTRACT-HOST-010(1).
    [UnsafeAccessor(UnsafeAccessorKind.Method, Name = "get_Handle")]
    private static extern IntPtr GetHandle(RillMachine machine);

    [StructLayout(LayoutKind.Sequential)]
    private struct ContextVtable
    {
        public uint StructSize;
        public IntPtr Start;
        public IntPtr Reclaim;
    }

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate uint SelectShare(IntPtr data, uint isolate, out ulong share);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int SetContextsWithStepShares(IntPtr machine, ref ContextVtable contexts,
                                                   SelectShare select, IntPtr data);

    // spec: HOST-STEP-005(2), CONTRACT-HOST-010(1)
    [Fact]
    public async Task AShareSelectorRefusesBothLegacyDrivesAndAllowsARetryWithLimits()
    {
        using var compiled = await TestPrograms.CompileAsync("counts", Counts);
        var libraryName = OperatingSystem.IsWindows() ? "caldril_host.dll" : "libcaldril_host.so";
        var library = NativeLibrary.Load(Path.Combine(compiled.Bin, libraryName));
        try
        {
            SelectShare defer = (IntPtr _, uint _, out ulong share) =>
            {
                share = 0;
                return 1; // RILL_CONTEXT_DEFERRED
            };
            using var machine = compiled.Load(entry: CountsEntry);
            var setContexts = Marshal.GetDelegateForFunctionPointer<SetContextsWithStepShares>(
                NativeLibrary.GetExport(library, "rill_machine_set_contexts_with_step_shares"));
            var contexts = new ContextVtable { StructSize = (uint)Marshal.SizeOf<ContextVtable>() };
            Assert.Equal(0, setContexts(GetHandle(machine), ref contexts, defer, IntPtr.Zero));
            const string reason = "a context step share selector requires a fixed-share drive";
            Assert.Contains(reason, Assert.Throws<RillException>(() => machine.Run()).Message, StringComparison.Ordinal);
            Assert.Contains(reason, Assert.Throws<RillException>(machine.Begin).Message, StringComparison.Ordinal);
            var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
            Assert.Equal(RillExitStatus.Returned, exit.Status);
            Assert.Equal(500, machine.Result().Value.AsDouble());
            GC.KeepAlive(defer);
        }
        finally
        {
            NativeLibrary.Free(library);
        }
    }

    // spec: HOST-STEP-002(7), VM-CAP-009(4), VM-CAP-009(5), VM-ISO-006(4)
    [Fact]
    public void AChildAllowanceLeavesEnoughSharedCreditForTheSupervisorAndItsSibling()
    {
        var token = TestContext.Current.CancellationToken;
        using var compiled = TestPrograms.Saved("tests/portable/proofs/child_unit_allowance");
        var nativeOutput = new BoundaryOutput();
        using var threaded = compiled.Load(machine => GrantSupervisionProof(machine, nativeOutput));
        var independent = threaded.Run();
        Assert.Equal(RillExitStatus.Returned, independent.Status);
        Assert.Equal(0, independent.Value);

        using var counted = compiled.Load(machine => GrantSupervisionProof(machine, new BoundaryOutput()));
        var measured = counted.Run(RillRunLimits.Default, token);
        Assert.Equal(RillExitStatus.Returned, measured.Status);
        Assert.Equal(0, measured.Value);
        var units = counted.Accounting().Steps;
        Assert.True(units > 256);

        var deferredOutput = new BoundaryOutput();
        using var limited = compiled.Load(machine => GrantSupervisionProof(machine, deferredOutput));
        var exact = limited.Run(RillRunLimits.Default with { MaxSteps = units, SliceSteps = 1 }, token);
        Assert.Equal(RillExitStatus.Returned, exact.Status);
        Assert.Equal(0, exact.Value);
        Assert.Equal(units, limited.Accounting().Steps);
        Assert.StartsWith("isolate unit allowance 32 exhausted at ", nativeOutput.Line);
        Assert.Equal(nativeOutput.Line, deferredOutput.Line);
    }

    private sealed class BoundaryOutput : ConsoleServiceStub
    {
        public string Line { get; private set; } = "";

        public override ValueTask WriteLineAsync(string value, CancellationToken cancellationToken)
        {
            Line = value;
            return ValueTask.CompletedTask;
        }
    }

    private static void GrantSupervisionProof(RillMachine machine, BoundaryOutput output)
    {
        machine.RegisterService(new ConsoleServiceDispatcher(output));
        machine.GrantRoot(ConsoleServiceDispatcher.Kind, ServiceRights.Write);
        machine.GrantRoot(5, ServiceRights.Invoke);
    }

    // spec: CONTRACT-HOST-010(3), CONTRACT-HOST-009(2), HOST-STEP-002(1), HOST-STEP-002(2)
    [Fact]
    public async Task TheStepLimitAndTheAccountingCountAnIntrinsicsWork()
    {
        using var doubles = await TestPrograms.CompileAsync("doubles", Doubles, program: true);
        const ulong concatenations = 16 * 9 + 4 * ((1ul << 16) - 1);

        // Run to the end: the accounting counts the units the concatenations charged.
        using (var machine = doubles.Load())
        {
            var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
            Assert.True(exit.Status == RillExitStatus.Returned, exit.Report);
                        var steps = machine.Accounting().Steps;
            Assert.InRange(steps, concatenations, concatenations + 1_000);
        }

        // A concatenation reached with positive credit overdraws the total.
        // The reported count is the same for each slice width.
        ulong? stopped = null;
        foreach (var slice in new ulong[] { 1, 7, 50_000 })
        {
            using var machine = doubles.Load();
            var exit = machine.Run(RillRunLimits.Default with { MaxSteps = 50_000, SliceSteps = slice },
                TestContext.Current.CancellationToken);
            Assert.Equal(RillStopReason.StepLimit, exit.StopReason);
            var steps = machine.Accounting().Steps;
            Assert.InRange(steps, 50_000ul + 1, concatenations);
            Assert.Equal(stopped ?? steps, steps);
            stopped = steps;
        }
    }

    // spec: CONTRACT-HOST-010(3), CONTRACT-HOST-009(2), HOST-STEP-002
    [Fact]
    public async Task AHardStopEndsARunTheProgramWillNotEndAndCountsItsSteps()
    {
        using var forever = await TestPrograms.CompileAsync("forever", Forever, program: true);

        // At the step limit, exactly.
        using (var machine = forever.Load())
        {
            var exit = machine.Run(RillRunLimits.Default with { MaxSteps = 1_000_000, SliceSteps = 30_000 }, TestContext.Current.CancellationToken);
            Assert.Equal(RillExitStatus.Stopped, exit.Status);
            Assert.Equal(RillStopReason.StepLimit, exit.StopReason);
            var used = machine.Accounting();
            Assert.True(used.StepsCounted);
            Assert.Equal(1_000_000ul, used.Steps);
            Assert.Throws<InvalidOperationException>(() => machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken));
        }

        // At a deadline, and on the host's cancellation.
        using (var machine = forever.Load())
        {
            var exit = machine.Run(RillRunLimits.Default with
            {
                MaxSteps = ulong.MaxValue,
                Deadline = TimeSpan.FromMilliseconds(50),
            }, TestContext.Current.CancellationToken);
            Assert.Equal(RillStopReason.Deadline, exit.StopReason);
        }
        using (var machine = forever.Load())
        {
            using var cancelled = new CancellationTokenSource();
            cancelled.Cancel();
            var exit = machine.Run(RillRunLimits.Default with { MaxSteps = ulong.MaxValue }, cancelled.Token);
            Assert.Equal(RillStopReason.Cancelled, exit.StopReason);
            Assert.Equal(0ul, machine.Accounting().Steps);
        }

        // A program that ends is unaffected, and its count is the same whatever the slice.
        using var counts = await TestPrograms.CompileAsync("counts", Counts);
        ulong? steps = null;
        foreach (var slice in new ulong[] { 1, 7, 50_000 })
        {
            using var machine = counts.Load(entry: CountsEntry);
            var exit = machine.Run(RillRunLimits.Default with { SliceSteps = slice }, TestContext.Current.CancellationToken);
            Assert.True(exit.Status == RillExitStatus.Returned, exit.Report);
            Assert.Equal(500, machine.Result().Value.AsDouble());
            var used = machine.Accounting().Steps;
            Assert.Equal(steps ?? used, used);
            steps = used;
        }

        // The host can drive the steps itself.
        using (var machine = counts.Load(entry: CountsEntry))
        {
            machine.Begin();
            ulong taken = 0;
            RillDriveResult drive;
            do
            {
                drive = machine.Step(1000);
                taken += drive.StepsUsed;
            } while (drive.State == RillDriveState.Runnable);
            Assert.Equal(RillDriveState.Exited, drive.State);
            Assert.Equal(500, machine.Result().Value.AsDouble());
            Assert.Equal(steps, taken);
        }
    }
}
