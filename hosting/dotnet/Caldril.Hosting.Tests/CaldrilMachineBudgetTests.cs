namespace Caldril.Hosting.Tests;

// SetBudget's heap budget: the root
// subtree's heap in logical bytes, of which a default child isolate's quota is
// an eighth (VM-CAP-008). It drives the packaged caldril-compile
// and caldril_host from bin/ and skips when they are absent.
public sealed class RillMachineBudgetTests
{
    private const uint MiB = 1024 * 1024;

    // A root that allocates 2,000,000 bytes, and one whose default child allocates 600,000.
    private const string RootSource = """
        export function allocate(): number {
          const block = new Uint8Array(2000000);
          if (block.length === 0) throw new Error("empty block");
          block[0] = 3;
          return block[0];
        }
        """;

    private const string ChildSource = """
        export function allocate(): number {
          return Number(runIsolated(() => {
            const block = new Uint8Array(600000);
            if (block.length === 0) throw new Error("empty block");
            block[0] = 4;
            return String(block[0]);
          }));
        }
        """;

    // spec: VM-CAP-008(5)
    [Fact]
    public async Task SetBudgetBoundsTheRootHeapAndRefusesZero()
    {
        using var compiled = await TestPrograms.CompileAsync("root_heap", RootSource);

        using (var machine = compiled.Load(entry: "root_heap.ts.allocate"))
        {
            Assert.Throws<ArgumentOutOfRangeException>(() => machine.SetBudget(maxHeapBytes: 0));
            machine.SetBudget(maxHeapBytes: 1 * MiB);
            var exit = machine.Run();
            Assert.Equal(RillExitStatus.Trapped, exit.Status);
            Assert.Contains("BudgetExhausted", exit.TrapName, StringComparison.Ordinal);
            Assert.Contains("heap byte budget exhausted", exit.Report, StringComparison.Ordinal);
        }

        using (var machine = compiled.Load(entry: "root_heap.ts.allocate"))
        {
            machine.SetBudget(maxHeapBytes: 4 * MiB);
            var exit = machine.Run();
            Assert.True(exit.Status == RillExitStatus.Returned, exit.Report);
            Assert.Equal(3, machine.Result().Value.AsDouble());
        }
    }

    // A 4 MiB root gives a default child 512 KiB, too little for 600,000
    // bytes; an 8 MiB root gives it 1 MiB.
    // spec: VM-CAP-008(2), VM-CAP-008(5)
    [Theory]
    [InlineData(4u, false)]
    [InlineData(8u, true)]
    public async Task ADefaultChildQuotaIsAnEighthOfTheHostsHeapBudget(uint mebibytes, bool fits)
    {
        using var compiled = await TestPrograms.CompileAsync("child_heap", ChildSource);
        using var machine = compiled.Load(entry: "child_heap.ts.allocate");
        // Spawn, with invoke and delegate (CONTRACT-HOST-002).
        machine.GrantRoot(5, 16 | 4);
        machine.SetBudget(maxHeapBytes: mebibytes * MiB);
        var traps = new List<RillTrapRecord>();
        machine.SetTrapStream(traps.Add);
        var exit = machine.Run();
        if (fits)
        {
            Assert.True(exit.Status == RillExitStatus.Returned, exit.Report);
            Assert.Equal(4, machine.Result().Value.AsDouble());
        }
        else
        {
            // The child's trap reaches the root as an Error.
            Assert.Equal(RillExitStatus.Trapped, exit.Status);
            Assert.Contains("heap byte budget exhausted", exit.Message, StringComparison.Ordinal);
            Assert.Equal((2u, "BudgetExhausted"), traps.Select(trap => (trap.Isolate, trap.Name)).First());
        }
    }
}
