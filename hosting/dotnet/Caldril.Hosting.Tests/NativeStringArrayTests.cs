namespace Caldril.Hosting.Tests;

public sealed class NativeStringArrayTests
{
    private static TestPrograms.Compiled Compiled() => TestPrograms.Saved("tests/natives/native_string_array");

    private static RillNativeLibrary Library(RillNativeMethod returnValues)
    {
        var library = new RillNativeLibrary("test.string-array", 1);
        library.Interface("IRequest").Method("IRequest.values", returnValues, slots: "S:");
        return library;
    }

    private static void ReturnValues(RillNativeCall call) =>
        call.ReturnStringArray(["", "café", "01234567890123456789012345678901"]);

    // spec: CONTRACT-NATIVES-008(2), VM-NATIVE-003(4)
    [Fact]
    public void RillReadsTheStringArrayReturnedByDotNet()
    {
        using var compiled = Compiled();
        using var machine = compiled.Load(m => m.RegisterNatives(Library(ReturnValues), 0));
        var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
        Assert.True(exit.Status == RillExitStatus.Returned, exit.Report);
        Assert.Equal(42, exit.Value);
        Assert.Equal(1ul, machine.Accounting().NativeCalls);
    }

    // spec: CONTRACT-NATIVES-008(1), CONTRACT-NATIVES-004(1)
    [Theory]
    [InlineData(false, "ArgumentNullException")]
    [InlineData(true, ": failed")]
    public void ManagedFailuresTrapTheNativeCall(bool outOfMemory, string message)
    {
        using var compiled = Compiled();
        using var machine = compiled.Load(m => m.RegisterNatives(Library(call =>
        {
#pragma warning disable CA2201 // Simulate a failed allocation at the callback boundary.
            if (outOfMemory)
                throw new OutOfMemoryException();
#pragma warning restore CA2201
            call.ReturnStringArray(["valid", null!]);
        }), 0));
        var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
        Assert.Equal(RillExitStatus.Trapped, exit.Status);
        Assert.Equal("NativeFailed", exit.TrapName);
        Assert.Contains(message, exit.Report, StringComparison.Ordinal);
    }

    // A string is Unicode text, so half of a surrogate pair is refused and never becomes another character.
    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public async Task AStringWithHalfASurrogatePairFailsTheCall(bool half)
    {
        using var compiled = await TestPrograms.CompileAsync("NativeString", """
            /** @library test.string-array */
            export declare const IRequest: { text(): string; };
            if (IRequest.text() !== "a😀") throw new Error("another text");
            """, program: true);
        var library = new RillNativeLibrary("test.string-array", 1);
        library.Interface("IRequest").Method("IRequest.text", call => call.Return(call.NewString(half ? "a\ud800b" : "a\ud83d\ude00")));
        using var machine = compiled.Load(m => m.RegisterNatives(library, 0));
        var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
        Assert.True(exit.Status == (half ? RillExitStatus.Trapped : RillExitStatus.Returned), exit.Report);
        if (half)
            Assert.Contains("the host gave a string with half of a surrogate pair", exit.Report, StringComparison.Ordinal);
    }

    // spec: CONTRACT-NATIVES-008(1), VM-NATIVE-001(1)
    [Fact]
    public async Task AnArrayOfAnotherElementTypeIsRefusedAtLoad()
    {
        using var compiled = await TestPrograms.CompileAsync("NativeWrongElement", """
            /** @library test.string-array */
            export declare const IRequest: { values(): number[]; };
            console.log(IRequest.values().length);
            """, program: true);
        var error = Assert.Throws<RillException>(() =>
            compiled.Load(m => m.RegisterNatives(Library(_ => throw new InvalidOperationException()), 0)));
        Assert.Contains("IRequest.values", error.Message, StringComparison.Ordinal);
        Assert.Contains("NativeSignatureMismatch: host requires array<string>", error.Message, StringComparison.Ordinal);
    }

    // spec: CONTRACT-NATIVES-008(3), CONTRACT-NATIVES-008(4)
    [Fact]
    public void NativeStringArrayCopyOverdrawsAndAnUnfundedBatchLeavesTheHeapAlone()
    {
        using var compiled = Compiled();
        var library = Library(ReturnValues);
        using var machine = compiled.Load(m => m.RegisterNatives(library, 0));

        // CALL_NATIVE pays for dispatch and ancestry, three lengths, the
        // UTF-8 scan and two array passes, then four published allocations.
        machine.Begin();
        var before = machine.Accounting();
        var step = machine.Step(1);
        Assert.Equal(RillDriveState.Runnable, step.State);
        Assert.Equal(42ul, step.StepsUsed);
        var copied = machine.Accounting();
        Assert.Equal(1ul, copied.NativeCalls);
        Assert.Equal(before.PeakHeapBytes + 177, copied.PeakHeapBytes);
        Assert.Equal(before.PeakLiveAllocations + 4, copied.PeakLiveAllocations);

        using var limited = compiled.Load(m => m.RegisterNatives(library, 0));
        var stopped = limited.Run(RillRunLimits.Default with { MaxSteps = 1 }, TestContext.Current.CancellationToken);
        Assert.Equal(RillStopReason.StepLimit, stopped.StopReason);
        Assert.Equal(step.StepsUsed, limited.Accounting().Steps);

        using var unfunded = compiled.Load(m =>
        {
            m.RegisterNatives(library, 0);
            m.SetBudget(RillBudget.Default with { MaxHeapBytes = checked((uint)(copied.PeakHeapBytes - 1)) });
        });
        unfunded.Begin();
        Assert.Equal(RillDriveState.Exited, unfunded.Step(1).State);
        var failed = unfunded.Exit();
        Assert.Equal(RillExitStatus.Trapped, failed.Status);
        Assert.Equal("BudgetExhausted", failed.TrapName);
        Assert.Equal(before.PeakHeapBytes, unfunded.Accounting().PeakHeapBytes);
        Assert.Equal(before.PeakLiveAllocations, unfunded.Accounting().PeakLiveAllocations);
    }
}
