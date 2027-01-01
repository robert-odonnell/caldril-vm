using Caldril.Hosting.Services;

namespace Caldril.Hosting.Tests;

public sealed class MachineImageTests
{
    private const ulong Limit = 500_000;

    private static RillMachine Load(TestPrograms.Compiled program, bool grant = true) =>
        program.Load(machine =>
        {
            machine.RegisterService(new ConsoleServiceDispatcher(new ConsoleServiceStub()));
            if (grant) machine.GrantRoot(ConsoleServiceDispatcher.Kind, ServiceRights.Write);
        });

    // spec: CONTRACT-HOST-016(1), CONTRACT-HOST-016(2), CONTRACT-HOST-016(5)
    [Fact]
    public async Task ADeferredCallRemainsPendingUntilTheHostCompletesItOnce()
    {
        using var program = await TestPrograms.CompileAsync("pause", "console.log(1); console.log(2);", program: true);
        using var machine = Load(program);
        machine.BeginDeferred(Limit);
        Assert.IsType<RillPauseResult.Refused>(machine.RequestPause());
        Assert.Equal(RillDriveState.Blocked, machine.Step(Limit).State);
        var call = machine.Pending;
        Assert.Equal(ConsoleServiceDispatcher.ContractId, call.Contract);
        Assert.NotEmpty(call.Request);
        Assert.IsType<RillPauseResult.Refused>(machine.RequestPause(32));
        var frozen = Assert.IsType<RillPauseResult.Paused>(machine.RequestPause());
        Assert.Equal(call.Id, frozen.Pending.Id);
        Assert.Throws<RillException>(() => machine.Step(1));
        Assert.Throws<RillException>(() => machine.Complete(call.Id, ServiceAnswer.Response([])));
        machine.CancelPause();
        machine.Complete(call.Id, ServiceAnswer.Response([]));
        Assert.Equal(RillDriveState.Blocked, machine.Step(Limit).State);
        Assert.NotEqual(call.Id, machine.Pending.Id);
        Assert.Throws<RillException>(() => machine.Complete(call.Id, ServiceAnswer.Response([])));
        machine.Complete(machine.Pending.Id, ServiceAnswer.Response([]));
        Assert.Equal(RillDriveState.Exited, machine.Step(Limit).State);
        Assert.Equal(RillExitStatus.Returned, machine.Exit().Status);
    }

    // spec: CONTRACT-HOST-006(5), CONTRACT-HOST-016(1), CONTRACT-HOST-016(3), CONTRACT-HOST-016(5)
    [Fact]
    public async Task ANewMachineRequiresTheSameGrantsAndAllowanceAndKeepsTheCallAndCharges()
    {
        using var program = await TestPrograms.CompileAsync("restore", "console.log(7);", program: true);
        RillPauseResult.Paused saved;
        RillAccounting accounting;
        using (var machine = Load(program))
        {
            Assert.NotEmpty(RillRuntime.MachineImageBuild);
            machine.BeginDeferred(Limit);
            Assert.Equal(RillDriveState.Blocked, machine.Step(Limit).State);
            accounting = machine.Accounting();
            saved = Assert.IsType<RillPauseResult.Paused>(machine.RequestPause());
            machine.ConfirmPause();
            Assert.Throws<InvalidOperationException>(() => machine.Step(1));
            Assert.Throws<RillException>(machine.CancelPause);
        }

        using (var changed = Load(program))
            Assert.Throws<RillException>(() => changed.Restore(saved.Snapshot, Limit + 1));
        using (var revoked = Load(program, grant: false))
            Assert.Throws<RillException>(() => revoked.Restore(saved.Snapshot, Limit));
        using (var damaged = Load(program))
            Assert.Throws<RillException>(() => damaged.Restore(saved.Snapshot.AsSpan(1), Limit));

        using var restored = Load(program);
        restored.Restore(saved.Snapshot, Limit);
        Assert.Equal(saved.Pending.Id, restored.Pending.Id);
        Assert.Equal(saved.Pending.Request, restored.Pending.Request);
        Assert.Equal(accounting, restored.Accounting());
        restored.Complete(restored.Pending.Id, ServiceAnswer.Response([]));
        Assert.Equal(RillDriveState.Exited, restored.Step(Limit).State);
        Assert.Equal(RillExitStatus.Returned, restored.Exit().Status);
    }

    // spec: CONTRACT-HOST-016(4)
    [Fact]
    public async Task ExtraWorkNeedsAReservationBeforeTheMachineCanContinue()
    {
        using var program = await TestPrograms.CompileAsync("reserve", "console.log(3);", program: true);
        using var machine = Load(program);
        machine.BeginDeferred(Limit);
        ulong reserved = 0;
        RillDriveResult step;
        do
        {
            reserved++;
            step = machine.StepReserved(1, 1, amount => { reserved += amount; return amount; });
            Assert.True(machine.Accounting().Steps <= reserved);
        } while (step.State == RillDriveState.Runnable);
        Assert.Equal(RillDriveState.Blocked, step.State);
        Assert.True(reserved < Limit);

        using var shortfall = Load(program);
        shortfall.BeginDeferred(Limit);
        Assert.Throws<RillException>(() =>
        {
            while (shortfall.StepReserved(1, 1, static _ => 0).State == RillDriveState.Runnable) { }
        });
        Assert.IsType<RillPauseResult.Refused>(shortfall.RequestPause());
    }
}
