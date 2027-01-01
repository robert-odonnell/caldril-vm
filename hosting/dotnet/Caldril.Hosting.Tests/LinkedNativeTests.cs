namespace Caldril.Hosting.Tests;

public sealed class LinkedNativeTests
{
    // spec: CMP-NATIVE-001(1), CMP-NATIVE-001(2), CMP-NATIVE-001(4), RMOD-NATIVE-001(2), VM-NATIVE-001(1), VM-NATIVE-001(2)
    // spec: CMP-NATIVE-001(5), CONTRACT-HOST-004(2)
    [Fact]
    public void DirectNativeCallsThroughAReferenceUseTheDeclaredSymbolsSignaturesAndGrants()
    {
        using var consumer = TestPrograms.Program("CounterApp", "CounterApi");

        static RillNativeLibrary Library(string staticSlots)
        {
            var library = new RillNativeLibrary("test.linked-counter", 2, "read", "extra");
            library.Interface("Counter", requiredRights: 1, create: call => call.Return(call.NewHost(call.ResultType, 40)))
                .Method("read-count", call => call.Return(RillValue.FromInt32((int)call.HostId(call.Argument(0)))),
                    slots: "i:o", requiredRights: 2);
            library.Interface("Defaults", requiredRights: 1)
                .Method("read-default", call => call.Return(RillValue.FromInt32(2)), slots: staticSlots);
            return library;
        }

        var missingLibrary = Assert.Throws<RillException>(() => consumer.Load());
        var missing = Assert.IsType<RillLoadDetails>(missingLibrary.LoadDetails);
        Assert.Equal("native-binding-missing", missing.Code);
        Assert.Equal("test.linked-counter", missing.Data!["library"]);

        var missingGrant = Assert.Throws<RillException>(() =>
            consumer.Load(machine => machine.RegisterNatives(Library("i:"), 1)));
        Assert.Contains("grant test.linked-counter:extra is not given", missingGrant.Message, StringComparison.Ordinal);
        Assert.Contains("read-count", missingGrant.Message, StringComparison.Ordinal);
        var grant = Assert.IsType<RillLoadDetails>(missingGrant.LoadDetails);
        Assert.Equal("grant-missing", grant.Code);
        Assert.Equal("extra", grant.Data!["right"]);

        var wrongSignature = Assert.Throws<RillException>(() =>
            consumer.Load(machine => machine.RegisterNatives(Library("s:"), 3)));
        Assert.Contains("read-default", wrongSignature.Message, StringComparison.Ordinal);
        Assert.Contains("slot kinds differ (module i:, host s:)", wrongSignature.Message, StringComparison.Ordinal);
        var mismatch = Assert.IsType<RillLoadDetails>(wrongSignature.LoadDetails);
        Assert.Equal("native-binding-mismatch", mismatch.Code);
        Assert.Equal("i:", mismatch.Data!["expected"]);
        Assert.Equal("s:", mismatch.Data["actual"]);

        using var machine = consumer.Load(machine => machine.RegisterNatives(Library("i:"), 3));
        var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
        Assert.True(exit.Status == RillExitStatus.Returned, exit.Report);
        Assert.Equal(42, exit.Value);
        Assert.Equal(3ul, machine.Accounting().NativeCalls);
    }
}
