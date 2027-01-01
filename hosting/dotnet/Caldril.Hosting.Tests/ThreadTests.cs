namespace Caldril.Hosting.Tests;

// Separate machines on separate threads (CONTRACT-HOST-010(4)): each is
// independent, so eight at once compute what one computes alone, step for step. The program
// hashes and compares a shared record graph, the work @hash_builtin and @equals_builtin now do
// once per record (INTRINSIC-007(3)): unfolded, it is 2^40 paths.
public sealed class ThreadTests
{
    // spec: CONTRACT-HOST-010(4), INTRINSIC-007(3)
    [Fact]
    public async Task SeparateMachinesOnSeparateThreadsComputeAlike()
    {
        using var compiled = TestPrograms.Program("graph");
        (int Value, ulong Steps) RunOnce()
        {
            using var machine = compiled.Load();
            var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
            Assert.True(exit.Status == RillExitStatus.Returned, exit.Report);
            return (exit.Value, machine.Accounting().Steps);
        }

        var alone = RunOnce();
        Assert.NotEqual(-1, alone.Value);
        var threads = Enumerable.Range(0, 8)
            .Select(_ => Task.Factory.StartNew(RunOnce, TaskCreationOptions.LongRunning))
            .ToArray();
        var together = await Task.WhenAll(threads);
        Assert.All(together, run => Assert.Equal(alone, run));
    }
}
