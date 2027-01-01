using Caldril.Hosting.Services;

namespace Caldril.Hosting.Tests;

// Whether other fibers run while a .NET handler works is the contract's to
// say, not the handler's timing (VM-FIBER-013).
public sealed class ServiceTurnTests
{
    private sealed class SlowConsole : ConsoleServiceStub
    {
        private readonly TaskCompletionSource otherRan = new(TaskCreationOptions.RunContinuationsAsynchronously);

        public List<string> Lines { get; } = [];

        public override async ValueTask WriteAsync(string text, CancellationToken cancellationToken)
        {
            Lines.Add(text.Trim());
            if (text.StartsWith('4'))
                otherRan.SetResult();
            await Task.Delay(5, cancellationToken);
        }

        public override ValueTask WriteLineAsync(string text, CancellationToken cancellationToken) =>
            WriteAsync(text, cancellationToken);

        // Answers only once the other fiber has printed, so it must wait.
        public override async ValueTask<string> ReadLineAsync(CancellationToken cancellationToken)
        {
            Lines.Add("read");
            await otherRan.Task.WaitAsync(cancellationToken);
            return "";
        }
    }

    // spec: VM-FIBER-013(1), VM-FIBER-013(3), CONTRACT-SERVICE-004(15)
    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public async Task ASlowHandlerHoldsTheTurnAndAWaitingOperationDoesNot(bool asynchronous)
    {
        using var program = await TestPrograms.CompileAsync("service-turn", $$"""
            /** @intrinsic service_request */
            declare function send(grant: number, contractId: number, version: number, op: number, request: Uint8Array, deadlineMs: number): number | Uint8Array;
            const other = Promise.resolve().then(() => { console.log(4); });
            console.log(1);
            console.log(2);
            send(1, {{ConsoleServiceDispatcher.ContractId}}, {{ConsoleServiceDispatcher.Version}}, 4, new Uint8Array(0), 0);
            await other;
            console.log(5);
            """, program: true);
        using var machine = program.Load();
        var console = new SlowConsole();
        machine.RegisterService(new ConsoleServiceDispatcher(console));
        machine.GrantRoot(ConsoleServiceDispatcher.Kind, ServiceRights.Read | ServiceRights.Write);

        var exit = asynchronous
            ? await machine.RunAsync(RillRunLimits.Default, TestContext.Current.CancellationToken)
            : machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);

        Assert.True(exit.Status == RillExitStatus.Returned, exit.Report);
        Assert.Equal(["1", "2", "read", "4", "5"], console.Lines);
    }

    private sealed class PendingConsole : ConsoleServiceStub
    {
        public TaskCompletionSource Started { get; } = new(TaskCreationOptions.RunContinuationsAsynchronously);
        public TaskCompletionSource Finish { get; } = new(TaskCreationOptions.RunContinuationsAsynchronously);

        public override async ValueTask WriteLineAsync(string text, CancellationToken cancellationToken)
        {
            Started.TrySetResult();
            await Finish.Task;
        }

        public override ValueTask WriteAsync(string text, CancellationToken cancellationToken) =>
            WriteLineAsync(text, cancellationToken);
    }

    // spec: CONTRACT-HOST-010(3)
    [Fact]
    public async Task CancellationWhileAwaitingAReplyStopsTheDriveAndReleasesTheMachine()
    {
        using var program = await TestPrograms.CompileAsync("pending", "console.log(42);", program: true);
        var console = new PendingConsole();
        using var stop = CancellationTokenSource.CreateLinkedTokenSource(TestContext.Current.CancellationToken);
        try
        {
            using var machine = program.Load();
            machine.RegisterService(new ConsoleServiceDispatcher(console));
            machine.GrantRoot(ConsoleServiceDispatcher.Kind, ServiceRights.Write);
            var run = machine.RunAsync(RillRunLimits.Default, stop.Token);
            await console.Started.Task.WaitAsync(TimeSpan.FromSeconds(5), stop.Token);
            Assert.False(run.IsCompleted);
            Assert.Throws<InvalidOperationException>(() => machine.Step(1));
            await stop.CancelAsync();
            var exit = await run.WaitAsync(TimeSpan.FromSeconds(5), TestContext.Current.CancellationToken);
            Assert.Equal(RillStopReason.Cancelled, exit.StopReason);
            Assert.True(machine.Accounting().StepsCounted);
        }
        finally
        {
            // A host is allowed to finish after cancellation and disposal.
            console.Finish.TrySetResult();
        }
    }

    private sealed class Unmarked(IServiceDispatcher inner) : IServiceDispatcher
    {
        public ServiceContractDescriptor Contract { get; } = inner.Contract with
        {
            Operations = [.. inner.Contract.Operations.Select(static operation => operation with { Waits = false })],
        };

        public ValueTask<ServiceAnswer> InvokeAsync(uint op, byte[] request, CancellationToken cancellationToken) =>
            inner.InvokeAsync(op, request, cancellationToken);
    }

    // spec: CONTRACT-SERVICE-004(16), CONTRACT-HOST-005
    [Fact]
    public async Task APublishedContractCannotBeRegisteredWithOtherWaits()
    {
        using var program = await TestPrograms.CompileAsync("service-turn-refused", "console.log(1);", program: true);
        using var machine = program.Load();
        Assert.Throws<RillException>(() =>
            machine.RegisterService(new Unmarked(new ConsoleServiceDispatcher(new ConsoleServiceStub()))));
    }
}
