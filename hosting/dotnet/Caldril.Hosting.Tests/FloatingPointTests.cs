using System.Runtime.InteropServices;

namespace Caldril.Hosting.Tests;

public sealed class FloatingPointTests
{
    // spec: VM-EXEC-018(1), VM-EXEC-019(5)
    [Fact]
    public async Task CanonicalSnapshotMatchesFreshInitializationUnderHostFloatingPointModes()
    {
        using var compiled = await TestPrograms.CompileAsync("rounding", """
            function add(a: number, b: number): number { return a + b; }
            function mul(a: number, b: number): number { return a * b; }
            const rounded = add(1.0, 1.1102230246251565e-16);
            const tiny = mul(2.2250738585072014e-308, 0.5);
            const doubled = mul(1.1125369292536007e-308, 2.0);
            export function result(): number {
              if (rounded !== 1.0) return rounded;
              if (doubled !== 2.2250738585072014e-308) return doubled;
              return tiny;
            }
            """);
        await TestPrograms.RunHostAbiScenarioAsync("snapshot-rounding", compiled);
    }

    // spec: VM-EXEC-018(1), VM-EXEC-018(2), VM-EXEC-019(5)
    [Fact]
    public async Task FreshExecutionUsesCanonicalFloatingPointAcrossNativeCalls()
    {
        using var compiled = TestPrograms.Program("fresh_rounding");
        await TestPrograms.RunHostAbiScenarioAsync("fresh-rounding", compiled, "Std", "Prelude");
    }

    [DllImport("libm.so.6", EntryPoint = "fesetround")]
    private static extern int SetRound(int mode);

    [DllImport("libm.so.6", EntryPoint = "fegetround")]
    private static extern int GetRound();

    // spec: VM-EXEC-018(2)
    [Fact]
    public async Task ManagedNativeThatChangesRoundingTrapsAndRestoresControls()
    {
        Assert.SkipUnless(OperatingSystem.IsLinux() && RuntimeInformation.ProcessArchitecture == Architecture.X64,
            "This test uses glibc's x64 rounding constants.");
        using var compiled = await TestPrograms.CompileAsync("managed_rounding", """
            /**
             * @library test.managed-rounding
             * @grants change
             */
            export declare const IMode: { Change(): number; };
            IMode.Change();
            """, program: true);
        var library = new RillNativeLibrary("test.managed-rounding", 1, "change");
        library.Interface("IMode", 1).Method("IMode.Change", call =>
        {
            Assert.Equal(0, SetRound(0x800));
            call.Return(RillValue.FromDouble(42));
        }, slots: "d:");
        using var machine = compiled.Load(m => m.RegisterNatives(library, 1));
        int saved = GetRound();
        try
        {
            Assert.Equal(0, SetRound(0));
            var exit = machine.Run();
            Assert.Equal(RillExitStatus.Trapped, exit.Status);
            Assert.Equal("FloatingPointEnvironment", exit.TrapName);
            Assert.Equal(32u, exit.TrapCode);
            Assert.Equal(0, GetRound());
        }
        finally
        {
            Assert.Equal(0, SetRound(saved));
        }
    }
}
