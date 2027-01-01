using Caldril.Hosting.Services;

namespace Caldril.Hosting.Tests;

public sealed class TrapStreamTests
{
    // spec: CONTRACT-HOST-015(1), CONTRACT-HOST-015(3), CONTRACT-HOST-015(4), CONTRACT-HOST-015(5), CONTRACT-HOST-015(7)
    [Theory]
    [InlineData("direct")]
    [InlineData("fiber")]
    [InlineData("nested")]
    public void JoinedRecordsPrecedeTheirParentsAndKeepSourceFrames(string route)
    {
        using var program = TestPrograms.Program("join_" + route);
        using var ordinary = program.Load(GrantSpawn);
        var baseline = ordinary.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
        using var observed = program.Load(GrantSpawn);
        var records = new List<RillTrapRecord>();
        observed.SetTrapStream(records.Add);
        var exit = observed.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);

        Assert.Equal(RillExitStatus.Trapped, exit.Status);
        Assert.Equal(baseline, exit);
        Assert.Equal(ordinary.Accounting(), observed.Accounting());
        Assert.Equal(route == "nested" ? new uint[] { 3, 2, 1 } : [2, 1],
            records.Select(record => record.Isolate));
        Assert.Null(records[0].Joined);
        for (var i = 1; i < records.Count; ++i)
        {
            Assert.Equal(records[i - 1].Isolate, records[i].Joined);
            Assert.Equal(records[i].Isolate, records[i - 1].Parent);
        }
        Assert.Null(records[^1].Parent);
        Assert.Equal(records[^1].Joined, exit.TrapDetails?.Joined);
        Assert.Equal(records[^1].Frames.AsEnumerable(), exit.TrapDetails!.Frames.AsEnumerable());
        Assert.Equal("AssertFail", records[0].Name);

        var frame = records[0].Frames[0];
        Assert.Equal("join_" + route, frame.Module);
        Assert.Equal("fail", frame.Function);
        var span = Assert.IsType<RillSourceSpan>(frame.Source);
        Assert.EndsWith($"join_{route}.rill", span.File);
        Assert.True(span.Start < span.End);

        if (route == "fiber")
        {
            var frames = records[^1].Frames;
            Assert.Equal("main", frames[^1].Function);
            Assert.Equal("join", frames[^2].Function);
            Assert.NotNull(frames[^2].Resume);
        }
    }

    // spec: CONTRACT-HOST-015(2), CONTRACT-HOST-015(5)
    // An outcome is data, and a child can trap
    // without a reader. The host gets both before the root returns.
    [Fact]
    public void SteppingReportsObservedAndUnobservedTrapsWhileTheRootStillRuns()
    {
        using var program = TestPrograms.Program("live_stream");
        using var machine = program.Load(GrantSpawn);
        var records = new List<RillTrapRecord>();
        machine.SetTrapStream(records.Add);
        machine.Begin();
        Assert.Throws<RillException>(() => machine.SetTrapStream(null));
        bool live = false;
        RillDriveResult drive;
        do
        {
            TestContext.Current.CancellationToken.ThrowIfCancellationRequested();
            drive = machine.Step(16);
            live |= records.Count == 2 && drive.State != RillDriveState.Exited;
        } while (drive.State != RillDriveState.Exited);

        Assert.Equal(42, machine.Exit().Value);
        Assert.True(live);
        Assert.Equal(new uint[] { 2, 3 }, records.Select(record => record.Isolate));
        Assert.All(records, record =>
        {
            Assert.Equal(1u, record.Parent);
            Assert.Null(record.Joined);
        });
    }

    // spec: CONTRACT-HOST-015(2), CONTRACT-HOST-015(6)
    [Fact]
    public void ThreadedTrapsReachTheManagedHandlerOnceEvenIfItThrows()
    {
        using var program = TestPrograms.Program("threaded_stream");
        using var machine = program.Load(GrantSpawn);
        var records = new List<RillTrapRecord>();
        machine.SetTrapStream(record =>
        {
            records.Add(record);
            throw new InvalidOperationException("host callback failure");
        });
        GC.Collect();
        Assert.Equal(42, machine.Run().Value);
        Assert.Equal(new uint[] { 2, 3, 4, 5 }, records.Select(record => record.Isolate).Order());
        Assert.All(records, record => Assert.Equal("fail", record.Frames[0].Function));
    }

    // spec: CONTRACT-HOST-015(1), CONTRACT-HOST-015(4)
    [Fact]
    public void APreparedMachineDoesNotReadProvenanceFromGuestText()
    {
        using var compiled = TestPrograms.Program("fake_join");
        RillRuntime.UseLibraryDirectory(compiled.Bin);
        using var program = RillProgram.Create();
        program.LoadProgram(compiled.Program, compiled.Std);
        program.Prepare();
        using var machine = program.CreateMachine();
        var records = new List<RillTrapRecord>();
        var removedCalls = 0;
        machine.SetTrapStream(_ => ++removedCalls);
        machine.SetTrapStream(null);
        machine.SetTrapStream(records.Add);

        var exit = machine.Run();
        Assert.Equal(0, removedCalls);
        Assert.Null(Assert.IsType<RillTrapDetails>(exit.TrapDetails).Joined);
        var root = Assert.Single(records);
        Assert.Null(root.Joined);
        Assert.Null(root.Parent);
        Assert.Contains("Joined isolate 2 trapped: made up", root.Message);
    }

    private static void GrantSpawn(RillMachine machine) => machine.GrantRoot(5, ServiceRights.Invoke | ServiceRights.Delegate);
}
