namespace Caldril.Hosting.Tests;

// Every limit is finite by default, and every one the host sets reaches the machine
// (CONTRACT-HOST-010(2), CONTRACT-HOST-006(6)).
public sealed class BudgetTests
{
    private const string Deep = """
        function down(n: number): number { return n === 0 ? 0 : down(n - 1) + 1; }
        export function deep(): number { return down(100); }
        """;

    // spec: CONTRACT-HOST-010(2), CONTRACT-HOST-006(6)
    [Fact]
    public async Task EveryLimitIsFiniteByDefaultAndEachOneSetIsTheMachines()
    {
        using var fibers = TestPrograms.Program("fibers");

        using (var machine = fibers.Load())
        {
            Assert.Equal(RillBudget.Default, machine.Budget);
            Assert.True(machine.Budget.Isolates < uint.MaxValue && machine.Budget.Fibers < uint.MaxValue &&
                        machine.Budget.QueueCapacity < uint.MaxValue && machine.Budget.InflightRequests < uint.MaxValue);
            Assert.Throws<ArgumentOutOfRangeException>(() => machine.SetBudget(RillBudget.Default with { MaxNativeCalls = 0 }));
            var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
            Assert.True(exit.Status == RillExitStatus.Returned, exit.Report);
            Assert.Equal(3, exit.Value);
            Assert.Equal(2u, machine.Accounting().PeakFibers);
        }

        // A subtree count: one fiber, not two.
        using (var machine = fibers.Load(static machine => machine.SetBudget(RillBudget.Default with { Fibers = 1 })))
        {
            var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
            Assert.Equal(RillExitStatus.Trapped, exit.Status);
            Assert.Equal(25u, exit.TrapCode);
            Assert.Equal("BudgetExhausted", exit.TrapName);
        }

        // An execution limit: a call depth of 50, under a program that goes 101 deep.
        using var deep = await TestPrograms.CompileAsync("deep", Deep);
        using (var machine = deep.Load(
                   static machine => machine.SetBudget(RillBudget.Default with { MaxCallDepth = 50 }), "deep.ts.deep"))
        {
            var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
            Assert.Equal(RillExitStatus.Trapped, exit.Status);
            Assert.Equal("call depth budget exhausted", exit.Message);
        }
        using (var machine = deep.Load(entry: "deep.ts.deep"))
        {
            var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
            Assert.True(exit.Status == RillExitStatus.Returned, exit.Report);
            Assert.Equal(100, machine.Result().Value.AsDouble());
            Assert.Equal(102u, machine.Accounting().PeakCallDepth);
        }
    }
}
