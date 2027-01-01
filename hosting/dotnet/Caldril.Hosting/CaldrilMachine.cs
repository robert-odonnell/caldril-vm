using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;
using System.Text.Json;

namespace Caldril.Hosting;

/// <summary>How a Caldril program ended.</summary>
public enum RillExitStatus
{
    /// <summary>The entry function returned.</summary>
    Returned = 0,

    /// <summary>The root isolate trapped.</summary>
    Trapped = 1,

    /// <summary>The host asked the machine to stop.</summary>
    Shutdown = 2,

    /// <summary>
    /// The host stopped stepping a program that had not ended: a hard stop at a step, deadline
    /// or cancellation limit, or a program waiting on nothing (<see cref="RillExit.StopReason"/>).
    /// The machine ran no guest code afterwards and can only be disposed.
    /// </summary>
    Stopped = 3,
}

/// <summary>The outcome of a run.</summary>
/// <param name="Status">How the program ended.</param>
/// <param name="Value">The entry's return value's low 32 bits, when it returned; <see cref="RillMachine.Result"/> has it typed.</param>
/// <param name="TrapName">The trap's name, when it trapped.</param>
/// <param name="Report">The machine's own account of the exit, including frames, in the fixed form of CONTRACT-HOST-004(6).</param>
public sealed record RillExit(RillExitStatus Status, int Value, string TrapName, string Report)
{
    /// <summary>
    /// The trap's number from the closed catalogue (VM-TRAP-001), 0 unless it trapped; 31 is a
    /// program-defined code, named by <see cref="TrapName"/>. A host maps this, never the text,
    /// to its own fixed codes.
    /// </summary>
    public uint TrapCode { get; init; }

    /// <summary>The trap's message, escaped and bounded (CONTRACT-HOST-004(6)).</summary>
    public string Message { get; init; } = string.Empty;

    /// <summary>The bounded causal stack and optional refusal of a trapped run.</summary>
    public RillTrapDetails? TrapDetails { get; init; }

    /// <summary>Why the host stopped the run, when <see cref="Status"/> is <see cref="RillExitStatus.Stopped"/>.</summary>
    public RillStopReason StopReason { get; init; }
}

/// <summary>A failed Host ABI call.</summary>
public sealed class RillException : Exception
{
    internal RillException(string message) : base(message) { }

    /// <summary>The decoded load refusal, when reported by the VM.</summary>
    public RillLoadDetails? LoadDetails { get; init; }
}

/// <summary>
/// One Caldril program, loaded and run through the Host ABI.
/// </summary>
/// <remarks>
/// A machine is configured and then run once. Modules are loaded, an entry is
/// selected, services are registered and grants are bound, all before the run;
/// after it starts, authority moves only through the program's own capability
/// operations (CONTRACT-HOST-002).
///
/// A .NET integration is a host in exactly the sense the ABI means: it owns
/// the process and decides what the program may reach. Nothing here is a
/// plugin interface into a running machine, because the machine has no such
/// interface to offer.
///
/// Threads (CONTRACT-HOST-010(4)): separate machines are
/// independent and may run at the same time on separate threads. One machine is
/// driven by one thread at a time, which may be a different thread from one step
/// to the next; a second thread that drives it at the same time is refused with
/// <see cref="InvalidOperationException"/>. <see cref="RequestShutdown"/> may be
/// called from any thread.
/// </remarks>
public sealed partial class RillMachine : IDisposable
{
    private readonly List<ServiceRegistration> registrations = [];
    private readonly List<NativeRegistration> nativeRegistrations = [];
    private readonly Dictionary<string, GCHandle> nativeState = new(StringComparer.Ordinal);
    private RillProgramHandle? preparedProgram;
    private IntPtr handle;
    private NativeMethods.TrapStreamWriter? trapWriter;
    private bool started;
    private bool stepping;
    private int driving;

    private RillMachine(IntPtr handle) => this.handle = handle;

    /// <summary>
    /// Creates a machine with the library's default options, bounded by
    /// <see cref="RillBudget.Default"/> until the host sets its own budget.
    /// </summary>
    public static RillMachine Create()
    {
        RillRuntime.EnsureCompatible();
        var status = NativeMethods.rill_machine_create(IntPtr.Zero, out var handle);
        if (status != NativeMethods.Ok || handle == IntPtr.Zero)
            throw new RillException($"rill_machine_create failed ({Describe(status)})");
        return Adopt(handle);
    }

    internal static RillMachine Adopt(IntPtr handle, RillProgramHandle? program = null)
    {
        var machine = new RillMachine(handle);
        try
        {
            machine.SetBudget(RillBudget.Default);
            machine.preparedProgram = program;
        }
        catch
        {
            machine.Dispose();
            throw;
        }
        return machine;
    }

    /// <summary>The budget the machine will run under.</summary>
    public RillBudget Budget { get; private set; } = RillBudget.Default;

    /// <summary>Loads one RMOD module. The first module loaded is the entry module.</summary>
    public void LoadModule(byte[] module)
    {
        ArgumentNullException.ThrowIfNull(module);
        Check(NativeMethods.rill_machine_load_module(Handle, module, (nuint)module.Length),
              "rill_machine_load_module");
    }


    /// <summary>Loads one RMOD module with a label for diagnostics.</summary>
    public void LoadModule(byte[] module, string origin)
    {
        ArgumentNullException.ThrowIfNull(module);
        ArgumentNullException.ThrowIfNull(origin);
        if (!RillRuntime.SupportsModuleOrigins)
            throw new RillException("caldril_host does not support module origins");
        Check(NativeMethods.rill_machine_load_module_from(Handle, module, (nuint)module.Length, origin),
              "rill_machine_load_module");
    }

    /// <summary>Loads one RMOD module, using its path as the diagnostic label.</summary>
    public void LoadModuleFile(string path)
    {
        var bytes = File.ReadAllBytes(path);
        if (RillRuntime.SupportsModuleOrigins)
            LoadModule(bytes, path);
        else
            LoadModule(bytes);
    }

    /// <summary>Loads each file in order, using the module name encoded in its bytes.</summary>
    public void LoadModuleFiles(IEnumerable<string> paths)
    {
        ArgumentNullException.ThrowIfNull(paths);
        foreach (var path in paths)
            LoadModuleFile(path);
    }

    /// <summary>Loads an entry and its explicitly supplied module files, then selects the entry.</summary>
    public void LoadProgramFromFiles(string entryModulePath, IEnumerable<string> modulePaths, string? exportName = null)
    {
        ArgumentNullException.ThrowIfNull(modulePaths);
        if (!RillRuntime.SupportsModuleOrigins)
            throw new RillException("caldril_host does not support module origins");
        LoadModuleFile(entryModulePath);
        LoadModuleFiles(modulePaths);
        SelectEntry(exportName);
    }

    /// <summary>
    /// Loads an entry module and every module it references, looking for each
    /// beside its referrer and then in <paramref name="searchDirectories"/>.
    /// </summary>
    /// <remarks>
    /// The machine finds no files of its own (CONTRACT-HOST-001): it names
    /// what it still needs and the host decides where modules come from. This
    /// is the ordinary answer to that, so that a host wanting the ordinary
    /// answer does not have to write the loop.
    /// </remarks>
    public void LoadProgram(string entryModulePath, params string[] searchDirectories) =>
        LoadProgramFiles(entryModulePath, searchDirectories, LoadModuleFile,
            (out nuint referrer) => ReadUnresolved(Handle, NativeMethods.rill_machine_unresolved_module, out referrer));

    internal delegate string FindUnresolvedModule(out nuint referrer);

    internal static void LoadProgramFiles(string entryModulePath, string[] searchDirectories,
                                          Action<string> load, FindUnresolvedModule unresolved)
    {
        ArgumentNullException.ThrowIfNull(entryModulePath);
        var entry = Path.GetFullPath(entryModulePath);
        if (!File.Exists(entry))
            throw new FileNotFoundException($"module not found: {entryModulePath}", entry);
        load(entry);

        var loaded = new List<string> { entry };
        var attempted = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        while (true)
        {
            var name = unresolved(out var referrer);
            if (string.IsNullOrEmpty(name))
                return;
            var referrerDirectory = Path.GetDirectoryName(loaded[(int)referrer]) ?? ".";
            if (!attempted.Add(name) ||
                !TryResolve(name, referrerDirectory, searchDirectories, out var path))
            {
                var origin = loaded[(int)referrer];
                var message = $"module '{name}', referenced by '{origin}', was not found";
                throw new RillException(message)
                {
                    LoadDetails = RillRuntime.SupportsLoadDetails ? new("module-missing", "link", null, origin,
                        message, new Dictionary<string, string>(StringComparer.Ordinal)
                        {
                            ["dependency"] = name,
                            ["expected"] = name,
                            ["actual"] = "missing"
                        }) : null
                };
            }
            load(path);
            loaded.Add(path);
        }
    }

    private static bool TryResolve(
        string name, string referrerDirectory, string[] searchDirectories, out string path)
    {
        var fileName = name.EndsWith(".rmod", StringComparison.OrdinalIgnoreCase)
            ? name
            : name + ".rmod";
        foreach (var directory in new[] { referrerDirectory }.Concat(searchDirectories).Append("."))
        {
            var candidate = Path.GetFullPath(Path.Combine(directory, fileName));
            if (File.Exists(candidate))
            {
                path = candidate;
                return true;
            }
        }
        path = string.Empty;
        return false;
    }

    // The name of a module a loaded module references but that is not loaded,
    // with the load index of the first module that referenced it. Empty once
    // every reference is resolved.
    internal delegate int UnresolvedVerb(IntPtr handle, out nuint referrer, byte[] buffer,
                                         nuint capacity, out nuint length);

    internal static string ReadUnresolved(IntPtr handle, UnresolvedVerb verb, out nuint referrer)
    {
        var buffer = new byte[512];
        var status = verb(
            handle, out referrer, buffer, (nuint)buffer.Length, out var length);
        if (status == NativeMethods.ErrorBufferTooSmall)
        {
            buffer = new byte[length + 1];
            status = verb(
                handle, out referrer, buffer, (nuint)buffer.Length, out length);
        }
        if (status != NativeMethods.Ok)
            throw new RillException($"querying unresolved modules failed ({Describe(status)})");
        return Encoding.UTF8.GetString(buffer, 0, (int)length);
    }

    /// <summary>Links and verifies the loaded modules and selects the entry, `main` by default.</summary>
    public void SelectEntry(string? exportName = null) =>
        Check(NativeMethods.rill_machine_select_entry(Handle, exportName), "rill_machine_select_entry");

    /// <summary>
    /// Registers a generated dispatcher as the implementation of its service
    /// kind, together with the contract it answers.
    /// </summary>
    /// <remarks>
    /// The contract registered here is the admission table for that kind: the
    /// machine holds none of its own. A program reaches this service only
    /// through a grant, which <see cref="GrantRoot"/> binds.
    /// </remarks>
    public void RegisterService(IServiceDispatcher dispatcher)
    {
        ArgumentNullException.ThrowIfNull(dispatcher);
        RequireNotStarted();
        var registration = new ServiceRegistration(dispatcher);
        try
        {
            registration.Register(Handle);
        }
        catch
        {
            registration.Dispose();
            throw;
        }
        registrations.Add(registration);
    }

    /// <summary>Binds the root isolate's grant for a service kind.</summary>
    /// <remarks>
    /// Rights must lie within the domain the service's registered contract
    /// declared, so a host-defined service is granted only after it is
    /// registered.
    /// </remarks>
    public void GrantRoot(byte kind, uint rights)
    {
        RequireNotStarted();
        Check(NativeMethods.rill_grant_root(Handle, kind, rights), "rill_grant_root");
    }

    /// <summary>Binds the root isolate's grant for a registered service, with every right it carries.</summary>
    public void GrantRoot(IServiceDispatcher dispatcher)
    {
        ArgumentNullException.ThrowIfNull(dispatcher);
        GrantRoot(dispatcher.Contract.Kind, dispatcher.Contract.RightsDomain);
    }

    /// <summary>Gives the run the seed of its random numbers, <c>Math.random</c> (TS-TEXT-009).</summary>
    /// <remarks>
    /// The same seed gives the same numbers, in every build of the VM. There is no default: a
    /// program that asks for a random number in a run with no seed traps. For other numbers in
    /// each run, pass <c>BitConverter.ToUInt64(RandomNumberGenerator.GetBytes(8))</c>.
    /// </remarks>
    public void SeedRandom(ulong seed)
    {
        RequireNotStarted();
        Check(NativeMethods.rill_machine_seed_random(Handle, seed), "rill_machine_seed_random");
    }

    /// <summary>Sets every limit the machine runs under (CONTRACT-HOST-002(4), CONTRACT-HOST-006(6)).</summary>
    /// <remarks>Every limit is finite; see <see cref="RillBudget"/>.</remarks>
    public void SetBudget(RillBudget budget)
    {
        ArgumentNullException.ThrowIfNull(budget);
        RequireNotStarted();
        var native = budget.ToNative();
        Check(NativeMethods.rill_machine_set_budget(Handle, native), "rill_machine_set_budget");
        Budget = budget;
    }

    /// <summary>
    /// Bounds the root subtree's isolates, fibers, queue capacity and in-flight requests, and
    /// optionally its heap; the other limits keep the values <see cref="Budget"/> has.
    /// </summary>
    /// <param name="isolates">Live descendant isolates; by default <see cref="RillBudget.Default"/>'s.</param>
    /// <param name="fibers">Live spawned fibers; by default <see cref="RillBudget.Default"/>'s.</param>
    /// <param name="queueCapacity">The sum of open mailbox capacities; by default <see cref="RillBudget.Default"/>'s.</param>
    /// <param name="inflightRequests">Live world-service requests; by default <see cref="RillBudget.Default"/>'s.</param>
    /// <param name="maxHeapBytes">
    /// The root subtree's heap budget in logical bytes, or <see langword="null"/> to keep the
    /// current one. Each child isolate's quota is reserved from its spawner's budget: the quota
    /// its manifest states, or by default an eighth of the spawner's (VM-CAP-008). Zero is
    /// refused.
    /// </param>
    public void SetBudget(
        uint? isolates = null,
        uint? fibers = null,
        uint? queueCapacity = null,
        uint? inflightRequests = null,
        uint? maxHeapBytes = null)
    {
        if (maxHeapBytes == 0)
            throw new ArgumentOutOfRangeException(nameof(maxHeapBytes), "a heap budget is at least one byte");
        SetBudget(Budget with
        {
            Isolates = isolates ?? RillBudget.Default.Isolates,
            Fibers = fibers ?? RillBudget.Default.Fibers,
            QueueCapacity = queueCapacity ?? RillBudget.Default.QueueCapacity,
            InflightRequests = inflightRequests ?? RillBudget.Default.InflightRequests,
            MaxHeapBytes = maxHeapBytes ?? Budget.MaxHeapBytes,
        });
    }

    /// <summary>
    /// Registers a library of native interfaces the host implements, and grants the machine
    /// <paramref name="grantRights"/> of its rights domain (CONTRACT-HOST-NATIVES). Call it before
    /// <see cref="SelectEntry"/>, which binds every native the program names and refuses the
    /// program if one is missing or a right it needs was not granted.
    /// </summary>
    public void RegisterNatives(RillNativeLibrary library, uint grantRights)
    {
        ArgumentNullException.ThrowIfNull(library);
        RequireNotStarted();
        var registration = new NativeRegistration(library);
        try
        {
            registration.Register(Handle);
        }
        catch
        {
            registration.Dispose();
            throw;
        }
        nativeRegistrations.Add(registration);
        if (grantRights != 0)
            GrantNatives(library.Name, grantRights);
    }

    /// <summary>Grants the machine rights of a registered native library; a second grant replaces the first.</summary>
    public void GrantNatives(string library, uint rights)
    {
        ArgumentNullException.ThrowIfNull(library);
        RequireNotStarted();
        Check(NativeMethods.rill_native_grant(Handle, library, rights), "rill_native_grant");
    }

    /// <summary>Sets state visible to this prepared machine's callbacks through <see cref="RillNativeCall.State"/>.</summary>
    public void SetNativeState(string library, object? state)
    {
        ArgumentNullException.ThrowIfNull(library);
        var machine = Handle;
        RequireNotStarted();
        if (preparedProgram is null)
            throw new InvalidOperationException("native state requires a machine from a prepared program");
        if (!preparedProgram.Natives.TryGetValue(library, out var registration))
            throw new ArgumentException($"native library '{library}' is not registered", nameof(library));

        nativeState.EnsureCapacity(nativeState.Count + 1);
        var invocation = GCHandle.Alloc(new NativeInvocation(registration, state));
        try
        {
            Check(NativeMethods.rill_native_set_userdata(machine, library, GCHandle.ToIntPtr(invocation)),
                  "rill_native_set_userdata");
        }
        catch
        {
            invocation.Free();
            throw;
        }
        if (nativeState.TryGetValue(library, out var previous))
            previous.Free();
        nativeState[library] = invocation;
    }

    /// <summary>The program's type witnesses and native bindings, once an entry is selected.</summary>
    public RillProgramTypes Types => new(Handle);

    /// <summary>Every module of the linked program, with its digests and the grants its intrinsic calls require, once an entry is selected.</summary>
    public IReadOnlyList<RillModuleIdentity> Modules
    {
        get
        {
            Check(NativeMethods.rill_module_count(Handle, out var count), "rill_module_count");
            var modules = new RillModuleIdentity[(int)count];
            for (var index = 0u; index < count; ++index)
            {
                var module = index;
                var name = Text((IntPtr machine, byte[] buffer, nuint capacity, out nuint length) =>
                    NativeMethods.rill_module_name(machine, module, buffer, capacity, out length));
                var digest = new RillModuleDigestNative { StructSize = (uint)Unsafe.SizeOf<RillModuleDigestNative>() };
                Check(NativeMethods.rill_module_digest_get(Handle, index, ref digest), "rill_module_digest_get");
                Check(NativeMethods.rill_module_required_grant_count(Handle, index, out var grantCount),
                      "rill_module_required_grant_count");
                var grants = new RillRequiredGrant[(int)grantCount];
                for (nuint grant = 0; grant < grantCount; ++grant)
                {
                    var required = new RillRequiredGrantNative { StructSize = (uint)Unsafe.SizeOf<RillRequiredGrantNative>() };
                    Check(NativeMethods.rill_module_required_grant(Handle, index, grant, ref required),
                          "rill_module_required_grant");
                    grants[(int)grant] = new RillRequiredGrant((byte)required.Kind, required.Rights);
                }
                modules[index] = new RillModuleIdentity(name, Hex(digest, content: true), Hex(digest, content: false))
                {
                    RequiredGrants = grants,
                };
            }
            return modules;
        }
    }

    private static unsafe string Hex(RillModuleDigestNative digest, bool content) =>
        Convert.ToHexStringLower(new ReadOnlySpan<byte>(content ? digest.ContentSha256 : digest.BytesSha256, 32));

    /// <summary>
    /// Runs the selected entry to completion on the calling thread, each isolate on a thread of
    /// its own (HOST-NATIVE-002). A machine runs once.
    /// </summary>
    /// <remarks>
    /// This blocking run has no hard stop: <see cref="RequestShutdown"/> is cooperative, and a
    /// program looping in a <c>finally</c> or waiting on its own mailbox never honours it. A host
    /// running code it does not trust uses <see cref="Run(RillRunLimits, CancellationToken)"/>.
    /// </remarks>
    public RillExit Run()
    {
        EnterDrive();
        try
        {
            RequireNotStarted();
            started = true;
            var record = new RillExitRecord { StructSize = (uint)Unsafe.SizeOf<RillExitRecord>() };
            var status = NativeMethods.rill_machine_run(Handle, ref record);
            if (status == NativeMethods.ErrorState || (preparedProgram is not null && status == NativeMethods.ErrorModule))
                started = false;
            Check(status, "rill_machine_run");
            return ExitOf(record);
        }
        finally
        {
            LeaveDrive();
        }
    }

    /// <summary>
    /// Runs the selected entry on the calling thread through the stepped drive, and stops it
    /// hard at the first limit it reaches (CONTRACT-HOST-010(3)).
    /// </summary>
    /// <remarks>
    /// The machine is advanced in slices of <see cref="RillRunLimits.SliceSteps"/> units,
    /// isolates included (HOST-WASM-STEP), and the limits are checked between slices. A unit is
    /// an instruction, and an intrinsic or an instruction whose work grows with an operand is
    /// charged its work (HOST-STEP-002), so the step limit bounds what the program
    /// does, not only how many instructions it dispatches; it is the count
    /// <see cref="Accounting"/> reports. A stopped run reports <see cref="RillExitStatus.Stopped"/> and its reason, runs
    /// no guest code afterwards (no <c>finally</c>, no cleanup) and leaves a machine that can
    /// only report its <see cref="Accounting"/> and be disposed. A machine runs once.
    /// </remarks>
    // spec: HOST-STEP-004(3)
    public RillExit Run(RillRunLimits limits, CancellationToken cancellation = default) =>
        RunCoreAsync(limits, false, cancellation).GetAwaiter().GetResult();

    /// <summary>
    /// Drives the selected entry with the same limits and accounting as <see cref="Run(RillRunLimits, CancellationToken)"/>.
    /// Runs slices on the calling thread until the first wait. A service reply can resume the drive
    /// on another thread. Await the run before disposing the machine, even after cancellation.
    /// </summary>
    public Task<RillExit> RunAsync(RillRunLimits limits, CancellationToken cancellation = default) =>
        RunCoreAsync(limits, true, cancellation);

    // spec: CONTRACT-HOST-010(3), HOST-STEP-002(1)
    private async Task<RillExit> RunCoreAsync(RillRunLimits limits, bool asynchronous, CancellationToken cancellation)
    {
        ArgumentNullException.ThrowIfNull(limits);
        if (limits.SliceSteps == 0)
            throw new ArgumentOutOfRangeException(nameof(limits), "a slice is at least one step");
        using var ready = new ReplySignal();
        EnterDrive();
        try
        {
            foreach (var service in registrations)
                service.ReplyReady = ready.Notify;
            BeginCore(limits.MaxSteps);
            var clock = System.Diagnostics.Stopwatch.StartNew();
            while (true)
            {
                if (cancellation.IsCancellationRequested)
                    return Stopped(RillStopReason.Cancelled);
                if (limits.Deadline is { } deadline && clock.Elapsed >= deadline)
                    return Stopped(RillStopReason.Deadline);
                var drive = Drive(limits.SliceSteps);
                switch (drive.State)
                {
                    case RillDriveState.Exited:
                        return ExitCore();
                    case RillDriveState.Exhausted:
                        return Stopped(RillStopReason.StepLimit);
                    case RillDriveState.Runnable:
                        continue;
                    case RillDriveState.Idle when drive.DeadlineMs < 0:
                        return Stopped(RillStopReason.Stalled);
                    case RillDriveState.Idle:
                    case RillDriveState.Blocked:
                        // With a single isolate, a pending managed service wakes us itself.
                        // Independent isolates can unblock without a managed notification.
                        var delay = drive.State == RillDriveState.Idle
                            ? (int)Math.Clamp(drive.DeadlineMs, 1, int.MaxValue)
                            : Budget.Isolates == 0 && registrations.Count != 0 ? int.MaxValue : 1;
                        if (limits.Deadline is { } until)
                        {
                            var left = (until - clock.Elapsed).TotalMilliseconds;
                            if (left <= 0)
                                return Stopped(RillStopReason.Deadline);
                            delay = (int)Math.Min(delay, Math.Ceiling(left));
                        }
                        try
                        {
                            if (asynchronous)
                                await ready.Semaphore.WaitAsync(delay, cancellation).ConfigureAwait(false);
                            else
                                ready.Semaphore.Wait(delay, cancellation);
                        }
                        catch (OperationCanceledException) when (cancellation.IsCancellationRequested)
                        {
                            return Stopped(RillStopReason.Cancelled);
                        }
                        continue;
                }
            }
        }
        finally
        {
            foreach (var service in registrations)
                service.ReplyReady = null;
            LeaveDrive();
        }
    }

    // A reply between Drive and Wait must be remembered. Multiple queued replies require one
    // wake-up. Close the signal under the same lock as a late callback's Release.
    private sealed class ReplySignal : IDisposable
    {
        private readonly Lock gate = new();
        private bool closed;
        internal SemaphoreSlim Semaphore { get; } = new(0, 1);

        internal void Notify()
        {
            lock (gate)
            {
                if (!closed && Semaphore.CurrentCount == 0)
                    Semaphore.Release();
            }
        }

        public void Dispose()
        {
            lock (gate)
            {
                closed = true;
                Semaphore.Dispose();
            }
        }
    }

    private static RillExit Stopped(RillStopReason reason) =>
        new(RillExitStatus.Stopped, 0, string.Empty, string.Empty) { StopReason = reason };

    /// <summary>
    /// Prepares the selected entry for the stepped drive without running it (HOST-WASM-STEP):
    /// the host owns the loop, calling <see cref="Step"/> until it reports
    /// <see cref="RillDriveState.Exited"/>, then <see cref="Exit"/>. Isolates the program spawns
    /// are advanced by the same steps. A machine runs once, by one drive.
    /// </summary>
    public void Begin()
    {
        EnterDrive();
        try
        {
            BeginCore();
        }
        finally
        {
            LeaveDrive();
        }
    }

    // spec: HOST-STEP-001(1)
    private void BeginCore(ulong? maxSteps = null)
    {
        RequireNotStarted();
        if (maxSteps.HasValue)
            RillRuntime.EnsureFixedShares();
        started = true;
        var status = maxSteps is { } limit
            ? NativeMethods.rill_machine_begin_with_step_limit(Handle, limit)
            : NativeMethods.rill_machine_begin(Handle);
        if (status == NativeMethods.ErrorState || (preparedProgram is not null && status == NativeMethods.ErrorModule))
            started = false;
        Check(status, maxSteps.HasValue ? "rill_machine_begin_with_step_limit" : "rill_machine_begin");
        stepping = true;
    }

    /// <summary>
    /// Advances the machine by <paramref name="budget"/> units, shared between the root and every
    /// deferred isolate it drives (HOST-STEP-002). An admitted instruction completes and may
    /// overdraw the slice. A
    /// budget of 0 takes one boundary, so a step always makes progress.
    /// </summary>
    public RillDriveResult Step(ulong budget)
    {
        EnterDrive();
        try
        {
            return Drive(budget);
        }
        finally
        {
            LeaveDrive();
        }
    }

    /// <summary>Settles pending work without admitting a new instruction.</summary>
    public RillDriveResult Poll()
    {
        EnterDrive();
        try
        {
            return Drive(null);
        }
        finally
        {
            LeaveDrive();
        }
    }

    private RillDriveResult Drive(ulong? budget)
    {
        if (!stepping)
            throw new InvalidOperationException("the machine is not being stepped: call Begin first");
        var result = new RillDriveResultNative { StructSize = (uint)Unsafe.SizeOf<RillDriveResultNative>() };
        var status = budget is { } steps
            ? NativeMethods.rill_machine_step(Handle, steps, ref result)
            : NativeMethods.rill_machine_poll(Handle, ref result);
        Check(status, budget is null ? "rill_machine_poll" : "rill_machine_step");
        return new RillDriveResult((RillDriveState)result.State, result.StepsUsed, result.DeadlineMs, result.IsolatesDriven);
    }

    /// <summary>The outcome, once a step has reported <see cref="RillDriveState.Exited"/>.</summary>
    public RillExit Exit()
    {
        EnterDrive();
        try
        {
            return ExitCore();
        }
        finally
        {
            LeaveDrive();
        }
    }

    private RillExit ExitCore()
    {
        if (!stepping)
            throw new InvalidOperationException("the machine is not being stepped: call Begin first");
        var record = new RillExitRecord { StructSize = (uint)Unsafe.SizeOf<RillExitRecord>() };
        Check(NativeMethods.rill_machine_exit(Handle, ref record), "rill_machine_exit");
        return ExitOf(record);
    }

    private RillExit ExitOf(RillExitRecord record)
    {
        var status = (RillExitStatus)record.Status;
        var trapped = status == RillExitStatus.Trapped;
        return new RillExit(
            status,
            record.Value,
            trapped ? Text(NativeMethods.rill_exit_trap_name) : string.Empty,
            Text(NativeMethods.rill_exit_report))
        {
            TrapCode = record.TrapCode,
            Message = trapped ? Text(NativeMethods.rill_exit_message) : string.Empty,
            TrapDetails = trapped && RillRuntime.SupportsTrapDetails
                ? JsonSerializer.Deserialize(Text(NativeMethods.rill_exit_trap_details),
                    TrapDetailsJsonContext.Default.RillTrapDetails)
                : null,
        };
    }

    /// <summary>
    /// The machine's charged units and resource peaks.
    /// Readable while stepping, after a stop, and once the machine is done.
    /// </summary>
    public RillAccounting Accounting()
    {
        var used = new RillAccountingNative { StructSize = (uint)Unsafe.SizeOf<RillAccountingNative>() };
        Check(NativeMethods.rill_machine_accounting(Handle, ref used), "rill_machine_accounting");
        return new RillAccounting(
            (used.Flags & 1) != 0, used.Steps, used.PeakHeapBytes, used.PeakLiveAllocations, used.NativeCalls,
            used.PeakCallDepth, used.PeakIsolates, used.PeakFibers, used.PeakQueueCapacity, used.PeakInflightRequests);
    }

    /// <summary>
    /// The entry's typed result, once the program has exited: a scalar with its declared kind,
    /// or a host object's library, id and interface witness (CONTRACT-NATIVES).
    /// </summary>
    public RillResult Result()
    {
        var result = new RillExitResultNative { StructSize = (uint)Unsafe.SizeOf<RillExitResultNative>() };
        Check(NativeMethods.rill_machine_result(Handle, ref result), "rill_machine_result");
        return new RillResult(
            (RillResultKind)result.Kind, (RillTypeKind)result.ValueKind, new RillValue(result.Value),
            result.Library, result.HostId, new RillType(result.Type));
    }

    private void EnterDrive()
    {
        if (Interlocked.CompareExchange(ref driving, 1, 0) != 0)
            throw new InvalidOperationException("another thread is driving this machine; a machine is driven by one thread at a time");
    }

    private void LeaveDrive() => Volatile.Write(ref driving, 0);

    /// <summary>Sets the live trap handler before running, or clears it with null.</summary>
    /// <remarks>The VM serializes calls, which may arrive on any isolate thread.
    /// The handler must return promptly and may not call this machine. An exception it
    /// throws is discarded.</remarks>
    public unsafe void SetTrapStream(Action<RillTrapRecord>? handler)
    {
        var machine = Handle;
        if (!RillRuntime.SupportsTrapStream)
            throw new NotSupportedException("The Caldril VM does not support trap streaming.");

        NativeMethods.TrapStreamWriter? writer = handler is null ? null : (_, bytes, length) =>
        {
            try
            {
                var json = new ReadOnlySpan<byte>((void*)bytes, checked((int)length));
                var reader = new Utf8JsonReader(json);
                using var message = JsonDocument.ParseValue(ref reader);
                if (message.RootElement.TryGetProperty("type", out var type) && type.ValueEquals("trap") &&
                    message.RootElement.Deserialize(TrapDetailsJsonContext.Default.RillTrapRecord) is { } record)
                    handler(record);
            }
            catch (Exception)
            {
                // Managed exceptions cannot escape into the VM.
            }
        };
        var function = writer is null ? IntPtr.Zero : Marshal.GetFunctionPointerForDelegate(writer);
        Check(NativeMethods.rill_machine_set_trap_stream(machine, function, IntPtr.Zero),
            "rill_machine_set_trap_stream");
        trapWriter = writer;
    }

    /// <summary>
    /// Asks a running machine to stop. Safe to call from any thread. Cleanup may still make
    /// service requests and wait for them; a second call ends those too (HOST-NATIVE-004(2)).
    /// </summary>
    public void RequestShutdown() =>
        Check(NativeMethods.rill_machine_request_shutdown(Handle), "rill_machine_request_shutdown");

    /// <inheritdoc/>
    public void Dispose()
    {
        if (handle != IntPtr.Zero)
        {
            NativeMethods.rill_machine_destroy(handle);
            GC.KeepAlive(trapWriter);
            trapWriter = null;
            handle = IntPtr.Zero;
        }
        // Request handles outlive the machine, so a registration is released
        // only once nothing can reach it any more.
        foreach (var registration in registrations)
            registration.Dispose();
        registrations.Clear();
        // Host objects are finalised by the destroy above, so the natives'
        // callbacks are released only after it.
        foreach (var registration in nativeRegistrations)
            registration.Dispose();
        nativeRegistrations.Clear();
        foreach (var state in nativeState.Values)
            state.Free();
        nativeState.Clear();
        preparedProgram?.DangerousRelease();
        preparedProgram = null;
    }

    private IntPtr Handle => handle != IntPtr.Zero
        ? handle
        : throw new ObjectDisposedException(nameof(RillMachine));

    private void RequireNotStarted()
    {
        if (started)
            throw new InvalidOperationException("the machine has already run");
    }

    private void Check(int status, string verb)
    {
        if (status == NativeMethods.Ok)
            return;
        var diagnostic = Text(NativeMethods.rill_machine_diagnostic);
        var detail = string.IsNullOrEmpty(diagnostic) ? string.Empty : $": {diagnostic}";
        throw new RillException($"{verb} failed ({Describe(status)}){detail}")
        {
            LoadDetails = ReadLoadDetails(status, Handle, NativeMethods.rill_machine_load_details)
        };
    }

    // CONTRACT-HOST-004(2), CONTRACT-HOST-006(4)
    internal static RillLoadDetails? ReadLoadDetails(int status, IntPtr handle, TextVerb verb)
    {
        if ((status != NativeMethods.ErrorModule && status != NativeMethods.ErrorNotFound) ||
            !RillRuntime.SupportsLoadDetails)
            return null;
        var json = ReadText(handle, verb, out _);
        return json.Length == 0 ? null : JsonSerializer.Deserialize(json, TrapDetailsJsonContext.Default.RillLoadDetails);
    }

    internal delegate int TextVerb(IntPtr machine, byte[] buffer, nuint capacity, out nuint length);

    // Text comes back through (buf, cap, len): the full length always lands in
    // len, so a buffer that was too small is retried at the size it asked for.
    private string Text(TextVerb verb) => ReadText(Handle, verb, out _);

    internal static string ReadText(IntPtr handle, TextVerb verb, out int status)
    {
        var buffer = new byte[512];
        status = verb(handle, buffer, (nuint)buffer.Length, out var length);
        if (status == NativeMethods.ErrorBufferTooSmall)
        {
            buffer = new byte[length + 1];
            status = verb(handle, buffer, (nuint)buffer.Length, out length);
        }
        return status == NativeMethods.Ok ? Encoding.UTF8.GetString(buffer, 0, (int)length) : string.Empty;
    }

    internal static string Describe(int status) => status switch
    {
        NativeMethods.ErrorInvalidArgument => "invalid argument",
        NativeMethods.ErrorState => "wrong state",
        NativeMethods.ErrorModule => "module rejected",
        NativeMethods.ErrorNotFound => "not found",
        NativeMethods.ErrorBufferTooSmall => "buffer too small",
        NativeMethods.ErrorEnded => "request already ended",
        NativeMethods.ErrorInternal => "internal error",
        _ => $"status {status}",
    };
}
