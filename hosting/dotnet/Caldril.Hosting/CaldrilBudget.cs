namespace Caldril.Hosting;

/// <summary>
/// Every limit a machine runs under: the root subtree's four counts and the five execution
/// limits of <c>rill_budget</c> (CONTRACT-HOST-002(4), CONTRACT-HOST-006(6)).
/// </summary>
/// <remarks>
/// <para>
/// Every limit is finite. The C ABI leaves the four subtree counts unlimited when a host sets
/// none (CONTRACT-HOST-002(5)); this library does not, so a machine it creates is bounded
/// before the host says anything (CONTRACT-HOST-010(2)). The defaults are
/// <see cref="Default"/>; a host states its own profile with <c>with</c>, for example
/// <c>RillBudget.Default with { MaxHeapBytes = 1 &lt;&lt; 20, Fibers = 1 }</c>.
/// </para>
/// <para>
/// Zero is a limit, not "the default": zero isolates, fibers, queue capacity or in-flight
/// requests forbids them. The five execution limits must be at least one, and
/// <see cref="RillMachine.SetBudget(RillBudget)"/> refuses zero for them rather than letting
/// the C ABI read it as its own default.
/// </para>
/// </remarks>
public sealed record RillBudget
{
    /// <summary>The library's defaults: finite, sized for ordinary programs.</summary>
    public static RillBudget Default { get; } = new();

    /// <summary>Live descendant isolates of the root. Default 16.</summary>
    public uint Isolates { get; init; } = 16;

    /// <summary>Live spawned fibers in the root subtree. Default 4,096.</summary>
    public uint Fibers { get; init; } = 4096;

    /// <summary>The sum of open mailbox capacities in the root subtree. Default 65,536.</summary>
    public uint QueueCapacity { get; init; } = 65536;

    /// <summary>Live world-service requests in the root subtree. Default 1,024.</summary>
    public uint InflightRequests { get; init; } = 1024;

    /// <summary>Call depth of any fiber. Default 4,096, the machine's own.</summary>
    public uint MaxCallDepth { get; init; } = 4096;

    /// <summary>
    /// The root subtree's heap in logical bytes; a child isolate's quota is reserved from it
    /// (VM-CAP-008). Default 512 MiB, the machine's own.
    /// </summary>
    public uint MaxHeapBytes { get; init; } = 512u * 1024 * 1024;

    /// <summary>One allocation in logical bytes. Default 64 MiB, the machine's own.</summary>
    public uint MaxSingleAllocationBytes { get; init; } = 64u * 1024 * 1024;

    /// <summary>Live heap allocations per isolate. Default 1,024,000, the machine's own.</summary>
    public uint MaxLiveAllocations { get; init; } = 1024000;

    /// <summary>Native calls per run. Default 1,000,000, the machine's own.</summary>
    public uint MaxNativeCalls { get; init; } = 1000000;

    internal RillBudgetNative ToNative()
    {
        Require(MaxCallDepth, nameof(MaxCallDepth));
        Require(MaxHeapBytes, nameof(MaxHeapBytes));
        Require(MaxSingleAllocationBytes, nameof(MaxSingleAllocationBytes));
        Require(MaxLiveAllocations, nameof(MaxLiveAllocations));
        Require(MaxNativeCalls, nameof(MaxNativeCalls));
        return new RillBudgetNative
        {
            StructSize = (uint)System.Runtime.CompilerServices.Unsafe.SizeOf<RillBudgetNative>(),
            Isolates = Isolates,
            Fibers = Fibers,
            QueueCapacity = QueueCapacity,
            InflightRequests = InflightRequests,
            MaxCallDepth = MaxCallDepth,
            MaxHeapBytes = MaxHeapBytes,
            MaxSingleAllocationBytes = MaxSingleAllocationBytes,
            MaxLiveAllocations = MaxLiveAllocations,
            MaxNativeCalls = MaxNativeCalls,
        };
    }

    private static void Require(uint value, string name)
    {
        if (value == 0)
            throw new ArgumentOutOfRangeException(name, $"{name} is at least one");
    }
}
