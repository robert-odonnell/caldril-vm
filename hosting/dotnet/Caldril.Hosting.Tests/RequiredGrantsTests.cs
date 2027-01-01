namespace Caldril.Hosting.Tests;

// The grants a module's intrinsic calls require, reported at load from the intrinsic table
// (INTRINSIC-004(4), ABI 2.3), and the dispatch's check of one of them when it is not given
// (INTRINSIC-004(3)).
public sealed class RequiredGrantsTests
{
    private const byte Clock = 3;
    private const uint Invoke = 1u << 4;

    // spec: INTRINSIC-004(3), INTRINSIC-004(4)
    [Fact]
    public void AModuleReportsTheFixedGrantsItsIntrinsicCallsNeed()
    {
        using var compiled = TestPrograms.Program("sleeper");

        using (var machine = compiled.Load())
        {
            var program = Assert.Single(machine.Modules, module => module.Name == "sleeper");
            Assert.Equal(
                [new RillRequiredGrant(Clock, Invoke)],
                program.RequiredGrants);
            // Prelude declares types only: it calls nothing.
            Assert.Empty(Assert.Single(machine.Modules, module => module.Name == "Prelude").RequiredGrants);

            // The machine does not refuse the module; the first call without its grant traps.
            var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
            Assert.Equal(RillExitStatus.Trapped, exit.Status);
            Assert.Equal("GrantMissing", exit.TrapName);
            Assert.Contains("timer_wait_ms requires clock:invoke", exit.Message, StringComparison.Ordinal);
        }
    }
}
