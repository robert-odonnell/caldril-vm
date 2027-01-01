using System.Collections.Concurrent;
using System.Security.Cryptography;

namespace Caldril.Hosting.Tests;

// Host natives from .NET (CONTRACT-HOST-NATIVES): the shape of a sample policy, whose input
// the host builds in the guest's heap and whose decision the host reads, and the entry's typed
// result. Plus the loaded modules' identities (CONTRACT-HOST-009(3)).
public sealed class NativesTests
{
    private sealed class PolicyHost
    {
        public RillType Request;
        public RillType Strings;
        public (bool Allow, string Reason)? Decided;
        public string? DriveRefusal;
        public RillMachine? Machine;
    }

    private static RillNativeLibrary Library(PolicyHost host)
    {
        var library = new RillNativeLibrary("test.policy", 1, "read", "decide")
        {
            Bind = types =>
            {
                host.Request = types.Find(RillTypeKind.Record, "Request");
                host.Strings = types.Items(host.Request)[1];
                return host.Request == RillType.None ? "no Request record" : null;
            },
        };
        library.Interface("IRequest", library.RightsMask("read"))
            .Method("IRequest.Input", call =>
            {
                var request = call.NewRecord(host.Request);
                call.SetField(request, host.Request, 0, call.NewString("orders.create"));
                var scopes = call.NewArray(host.Strings, 2);
                call.SetElement(scopes, 0, call.NewString("read"));
                call.SetElement(scopes, 1, call.NewString("admin"));
                call.SetField(request, host.Request, 1, scopes);
                call.SetField(request, host.Request, 2, RillValue.FromDouble(0.25));
                call.Return(request);
                // The root native runs on the thread that is already driving the machine.
                try
                {
                    host.Machine?.Step(1);
                }
                catch (InvalidOperationException refused)
                {
                    host.DriveRefusal = refused.Message;
                }
            })
            .Method("IRequest.Decide", call =>
            {
                var decision = call.Argument(0);
                var type = call.TypeOf(decision);
                host.Decided = (call.Field(decision, type, 0).AsBoolean(), call.ReadString(call.Field(decision, type, 1))!);
                call.Return(RillValue.FromInt32(7));
            }, slots: "i:o", requiredRights: library.RightsMask("decide"));
        return library;
    }

    // spec: CONTRACT-NATIVES-004(3)
    [Theory]
    [InlineData(0)]
    [InlineData(4)]
    public async Task EitherAbsentReferenceIsNullToAHost(byte absent)
    {
        using var compiled = TestPrograms.Program("native_absent");
        // `absent` is written over the absent reference that the compiler stores in `none`, the
        // I32_CONST (opcode, register, value) after the marker's bits and its five-byte ST_LOCAL.
        var module = await File.ReadAllBytesAsync(compiled.Program, TestContext.Current.CancellationToken);
        var next = module.AsSpan().IndexOf((ReadOnlySpan<byte>)[0x78, 0x56, 0x34, 0x12]) + 9;
        Assert.True(next >= 9 && module[next] == 0 && module.AsSpan(next + 3, 4).IndexOfAnyExcept((byte)0) < 0);
        module[next + 3] = absent;
        await File.WriteAllBytesAsync(compiled.Program, module, TestContext.Current.CancellationToken);

        var seen = string.Empty;
        var library = new RillNativeLibrary("test.absent", 1);
        library.Interface("IAbsent", 0).Method("IAbsent.Look", call =>
        {
            var item = call.Argument(3);
            var type = call.TypeOf(item);
            var items = call.Argument(4);
            seen = $"{call.Argument(1).IsNull} {call.Argument(2).AsInt32()} {call.Field(item, type, 0).IsNull} "
                + $"{call.Field(item, type, 1).AsInt32()} {call.Element(items, 0).IsNull} {call.ReadString(call.Element(items, 1))}";
            call.Return(RillValue.FromInt32(1));
        });
        using var machine = compiled.Load(m => m.RegisterNatives(library, 0));
        var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
        Assert.True(exit.Status == RillExitStatus.Returned, exit.Report);
        Assert.Equal("True 4 True 4 True text", seen);
    }

    // spec: VM-NATIVE-004(1)
    [Fact]
    public async Task NativeCallbacksReportTheCallingIsolate()
    {
        using var compiled = await TestPrograms.CompileAsync("native_isolates", """
            /**
             * @library test.isolates
             * @grants read
             */
            export declare const IProbe: { Caller(): number; };
            function child(): string { return runIsolated(() => String(IProbe.Caller()), { grants: ["test.isolates"] }); }
            export function callers(): number { return IProbe.Caller() * 100 + Number(child()) * 10 + Number(child()); }
            """);
        var library = new RillNativeLibrary("test.isolates", 1, "read");
        var read = library.RightsMask("read");
        library.Interface("IProbe", read)
            .Method("IProbe.Caller", call => call.Return(RillValue.FromDouble(call.IsolateId)), slots: "d:");
        using var machine = compiled.Load(m => m.RegisterNatives(library, read), "native_isolates.ts.callers");
        Assert.True(RillRuntime.SupportsNativeIsolates);
        machine.GrantRoot(5, 16);
        var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
        Assert.True(exit.Status == RillExitStatus.Returned, exit.Report);
        Assert.Equal(123, machine.Result().Value.AsDouble());
    }

    // spec: VM-NATIVE-004(1), VM-NATIVE-004(2), CONTRACT-NATIVES-001(4), CONTRACT-NATIVES-004(8)
    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void NativeIsolatesOwnAndFinalizeTheirLibraryInstances(bool refuse)
    {
        using var compiled = TestPrograms.Program("native_instances");
        var plugins = new ConcurrentDictionary<uint, PluginInstance>();
        var closed = new List<uint>();
        var library = new RillNativeLibrary("test.managed-plugin", 1, "use")
        {
            IsolateOpen = id =>
            {
                if (refuse && id == 2)
                    throw new InvalidOperationException("refused");
                var instance = new PluginInstance(id);
                Assert.True(plugins.TryAdd(id, instance));
                return instance;
            },
            IsolateFinalize = (value, hostId) =>
            {
                var instance = (PluginInstance)value!;
                instance.Finalized.Add(hostId);
            },
            IsolateClose = (id, value) =>
            {
                var instance = (PluginInstance)value!;
                instance.FinalizedAtClose.AddRange(instance.Finalized);
                lock (closed)
                    closed.Add(id == instance.Id ? id : 0);
            },
        };
        library.Interface("IPlugin", 1, call =>
        {
            Assert.Same(plugins[call.IsolateId], call.Instance);
            call.Return(call.NewHost(call.ResultType, 7));
        }).Method("IPlugin.Caller", call =>
        {
            var instance = Assert.IsType<PluginInstance>(call.Instance);
            Assert.Equal(call.IsolateId, instance.Id);
            call.Return(RillValue.FromInt32((int)instance.Id));
        }, slots: "i:o");

        using var machine = compiled.Load(m => m.RegisterNatives(library, 1));
        machine.GrantRoot(5, 16);
        var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
        if (refuse)
        {
            Assert.Equal(RillExitStatus.Trapped, exit.Status);
            Assert.Equal("NativeFailed", exit.TrapName);
            Assert.Equal([1u], closed);
        }
        else
        {
            Assert.True(exit.Status == RillExitStatus.Returned, exit.Report);
            Assert.Equal(23, exit.Value);
            Assert.Equal([1u, 2u, 3u], closed.Order());
            Assert.NotSame(plugins[2], plugins[3]);
            foreach (var id in new[] { 2u, 3u })
            {
                Assert.Equal([7ul], plugins[id].Finalized);
                Assert.Equal([7ul], plugins[id].FinalizedAtClose);
            }
        }
        Assert.Empty(plugins[1].Finalized);
    }

    private sealed class PluginInstance(uint id)
    {
        public uint Id { get; } = id;
        public List<ulong> Finalized { get; } = [];
        public List<ulong> FinalizedAtClose { get; } = [];
    }

    // spec: CONTRACT-HOST-010(1), CONTRACT-HOST-010(4), CONTRACT-HOST-010(6), CONTRACT-HOST-009(3), CONTRACT-NATIVES-001(1)
    [Fact]
    public void APolicyReadsHostInputAndReturnsATypedDecision()
    {
        using var compiled = TestPrograms.Program("policy");
        var host = new PolicyHost();
        var library = Library(host);

        // Without the decide right the program is refused before anything runs.
        RillRuntime.UseLibraryDirectory(compiled.Bin);
        using (var refused = RillMachine.Create())
        {
            refused.LoadProgram(compiled.Program, compiled.Std);
            refused.RegisterNatives(library, library.RightsMask("read"));
            var error = Assert.Throws<RillException>(() => refused.SelectEntry("check"));
            Assert.Contains("decide", error.Message, StringComparison.Ordinal);
        }

        using var machine = compiled.Load(
            machine => machine.RegisterNatives(library, library.RightsMask("read", "decide")), "check");
        host.Machine = machine;
        var exit = machine.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
        Assert.True(exit.Status == RillExitStatus.Returned, exit.Report);
        Assert.Equal((true, "orders.create"), host.Decided);
        Assert.Contains("one thread at a time", host.DriveRefusal, StringComparison.Ordinal);

        // A number is read as the f64 it is, not as 32 bits of it.
        var result = machine.Result();
        Assert.Equal(RillResultKind.Scalar, result.Kind);
        Assert.Equal(RillTypeKind.F64, result.ValueKind);
        Assert.Equal(7.125, result.Value.AsDouble());
        Assert.Equal(2ul, machine.Accounting().NativeCalls);

        // A native that throws fails the call; only the exception's type reaches the program.
        var failing = new RillNativeLibrary("test.policy", 1, "read", "decide");
        failing.Interface("IRequest", failing.RightsMask("read"))
            .Method("IRequest.Input", static _ => throw new InvalidOperationException("secret token 1234"))
            .Method("IRequest.Decide", static call => call.Return(RillValue.FromInt32(0)),
                    requiredRights: failing.RightsMask("decide"));
        using (var thrown = compiled.Load(
                   machine => machine.RegisterNatives(failing, failing.RightsMask("read", "decide")), "check"))
        {
            var failed = thrown.Run(RillRunLimits.Default, TestContext.Current.CancellationToken);
            Assert.Equal(RillExitStatus.Trapped, failed.Status);
            Assert.Equal("NativeFailed", failed.TrapName);
            Assert.Contains("the host's native threw InvalidOperationException", failed.Message, StringComparison.Ordinal);
            Assert.DoesNotContain("secret", failed.Report, StringComparison.Ordinal);
        }

        // The modules that ran, by name and digest: the bytes' digest is the file's.
        var policy = Assert.Single(machine.Modules, module => module.Name == "policy");
        Assert.Equal(Convert.ToHexStringLower(SHA256.HashData(File.ReadAllBytes(compiled.Program))), policy.BytesSha256);
        Assert.Matches("^[0-9a-f]{64}$", policy.ContentSha256);
    }
}
