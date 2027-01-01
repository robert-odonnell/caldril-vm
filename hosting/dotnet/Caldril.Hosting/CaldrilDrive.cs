namespace Caldril.Hosting;

/// <summary>Where a stepped machine stands after a step (<c>rill_drive_state</c>).</summary>
public enum RillDriveState
{
    /// <summary>The budget ran out with work still runnable; step again.</summary>
    Runnable = 0,

    /// <summary>Nothing is runnable and nothing external is owed: the machine waits on time.</summary>
    Idle = 1,

    /// <summary>Nothing is runnable because host work (a service request) is outstanding.</summary>
    Blocked = 2,

    /// <summary>The program ended; collect it with <see cref="RillMachine.Exit"/>.</summary>
    Exited = 3,

    /// <summary>The machine reached its total step limit.</summary>
    Exhausted = 4,
}

/// <summary>What one step or poll did (<c>rill_drive_result</c>).</summary>
/// <param name="State">Where the machine stands.</param>
/// <param name="StepsUsed">Units charged on this drive, including deferred isolates (HOST-STEP-002).</param>
/// <param name="DeadlineMs">When <see cref="RillDriveState.Idle"/>, milliseconds until the earliest timer; -1 for none.</param>
/// <param name="IsolatesDriven">Machine-driven isolates advanced, not counting the root.</param>
public readonly record struct RillDriveResult(RillDriveState State, ulong StepsUsed, long DeadlineMs, ulong IsolatesDriven);

/// <summary>
/// The limits <see cref="RillMachine.Run(RillRunLimits, CancellationToken)"/> stops a run at:
/// a hard stop, which the program cannot see, delay or refuse.
/// </summary>
/// <remarks>
/// The machine checks its total at instruction boundaries. The host checks deadlines and
/// cancellation between slices of <see cref="SliceSteps"/> units plus any overdraft
/// (HOST-STEP-002, CONTRACT-HOST-010(3)).
/// </remarks>
public sealed record RillRunLimits
{
    /// <summary>The library's defaults: 100,000,000 steps, no deadline, 50,000-step slices.</summary>
    public static RillRunLimits Default { get; } = new();

    /// <summary>Units the run may be charged in all (HOST-STEP-002), the count <see cref="RillMachine.Accounting"/> reports. Default 100,000,000.</summary>
    public ulong MaxSteps { get; init; } = 100_000_000;

    /// <summary>Wall-clock time the run may take, from its first step; null for none.</summary>
    public TimeSpan? Deadline { get; init; }

    /// <summary>Units per step. Default 50,000, the browser runner's slice.</summary>
    public ulong SliceSteps { get; init; } = 50_000;
}

/// <summary>Why <see cref="RillMachine.Run(RillRunLimits, CancellationToken)"/> stopped a run the program had not ended.</summary>
public enum RillStopReason
{
    /// <summary>The program ended; it was not stopped.</summary>
    None = 0,

    /// <summary>It took <see cref="RillRunLimits.MaxSteps"/> steps.</summary>
    StepLimit = 1,

    /// <summary>It ran past <see cref="RillRunLimits.Deadline"/>.</summary>
    Deadline = 2,

    /// <summary>The host's cancellation token was cancelled.</summary>
    Cancelled = 3,

    /// <summary>
    /// Nothing was runnable, no timer was due and no host work was owed: the program waits on
    /// something that can never happen, such as its own mailbox.
    /// </summary>
    Stalled = 4,
}

/// <summary>What a run used (<c>rill_machine_accounting</c>, ABI 2.2).</summary>
/// <param name="StepsCounted">Whether <see cref="Steps"/> is available.</param>
/// <param name="Steps">Charged units reported by the stepped drive (HOST-STEP-002).</param>
/// <param name="PeakHeapBytes">The root isolate's peak logical heap bytes.</param>
/// <param name="PeakLiveAllocations">The root isolate's peak live allocations.</param>
/// <param name="NativeCalls">Native calls the root isolate made.</param>
/// <param name="PeakCallDepth">The root isolate's deepest call.</param>
/// <param name="PeakIsolates">The most descendant isolates the root subtree held at once.</param>
/// <param name="PeakFibers">The most spawned fibers the root subtree held at once.</param>
/// <param name="PeakQueueCapacity">The most mailbox queue capacity the root subtree held at once.</param>
/// <param name="PeakInflightRequests">The most world-service requests in flight at once.</param>
public sealed record RillAccounting(
    bool StepsCounted, ulong Steps, ulong PeakHeapBytes, ulong PeakLiveAllocations, ulong NativeCalls,
    uint PeakCallDepth, uint PeakIsolates, uint PeakFibers, uint PeakQueueCapacity, uint PeakInflightRequests);

/// <summary>What the entry returned (<c>rill_result_kind</c>).</summary>
public enum RillResultKind
{
    /// <summary>void, null, or the run did not return.</summary>
    None = 0,

    /// <summary>A scalar: <see cref="RillResult.Value"/> is the whole cell.</summary>
    Scalar = 1,

    /// <summary>A host object: library, host id and interface witness.</summary>
    HostObject = 2,

    /// <summary>Another reference, which is not readable after the run.</summary>
    Reference = 3,
}

/// <summary>
/// The entry's typed result (<c>rill_machine_result</c>): its declared kind and its value, so a
/// TypeScript <c>number</c> is read as the <c>f64</c> it is rather than as 32 bits of it.
/// </summary>
/// <param name="Kind">What the entry returned.</param>
/// <param name="ValueKind">The kind of the entry's declared return type.</param>
/// <param name="Value">A scalar's whole cell.</param>
/// <param name="Library">A host object's library, the order of registration.</param>
/// <param name="HostId">A host object's id.</param>
/// <param name="Type">A host object's interface witness.</param>
public sealed record RillResult(
    RillResultKind Kind, RillTypeKind ValueKind, RillValue Value, uint Library, ulong HostId, RillType Type);

/// <summary>A loaded module's identity (ABI 2.2, <c>rill_module_digest_get</c>).</summary>
/// <param name="Name">The module's name.</param>
/// <param name="ContentSha256">What an importing module pins it by (RMOD-DEPENDENCY-001).</param>
/// <param name="BytesSha256">The SHA-256 of exactly the bytes the host loaded, as a replay record names it.</param>
public sealed record RillModuleIdentity(string Name, string ContentSha256, string BytesSha256)
{
    /// <summary>
    /// The fixed grants the module's intrinsic calls require, one per service kind in kind order
    /// (ABI 2.3, <c>rill_module_required_grant</c>; INTRINSIC-004(4)). A host can refuse a
    /// program that needs a grant it will not give before running it; the machine does not
    /// refuse it, and a call made without its grant traps <c>GrantMissing</c>.
    /// </summary>
    public IReadOnlyList<RillRequiredGrant> RequiredGrants { get; init; } = [];
}

/// <summary>A service kind and the rights (<c>RILL_RIGHT_*</c>) a module's intrinsic calls need of it.</summary>
/// <param name="Kind">The service kind, as <see cref="RillMachine.GrantRoot(byte, uint)"/> takes it.</param>
/// <param name="Rights">The rights mask.</param>
public sealed record RillRequiredGrant(byte Kind, uint Rights);
