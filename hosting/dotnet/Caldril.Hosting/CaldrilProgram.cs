using System.Runtime.InteropServices;
using System.Text.Json;
using System.Text.Json.Serialization;
using Microsoft.Win32.SafeHandles;

namespace Caldril.Hosting;

/// <summary>Loads and verifies modules once, then creates independent machines from them.</summary>
/// <remarks>
/// Before preparation, configure and load on one thread. After <see cref="Prepare"/>,
/// the program can be used on several threads. Each machine still needs its own grants,
/// services, budget and private module state. Disposing the program leaves
/// machines already created from it usable.
/// </remarks>
public sealed class RillProgram : IDisposable
{
    private readonly RillProgramHandle handle;
    private readonly object gate = new();
    private bool disposed;
    private bool preparing;
    private bool prepared;

    private RillProgram(IntPtr handle) => this.handle = new RillProgramHandle(handle);

    /// <summary>Creates an empty program to prepare.</summary>
    public static RillProgram Create()
    {
        RillRuntime.EnsureCompatible();
        if (NativeMethods.rill_has_feature("program") == 0)
            throw new RillException("caldril_host does not support prepared programs");
        var status = NativeMethods.rill_program_create(IntPtr.Zero, out var program);
        if (status != NativeMethods.Ok)
            throw new RillException($"rill_program_create failed ({RillMachine.Describe(status)})");
        return new RillProgram(program);
    }

    /// <summary>Loads one RMOD module. The first module loaded is the entry module.</summary>
    public void LoadModule(byte[] module)
    {
        ArgumentNullException.ThrowIfNull(module);
        lock (gate)
            Check(NativeMethods.rill_program_load_module(Handle, module, (nuint)module.Length),
                  "rill_program_load_module");
    }

    /// <summary>Loads one RMOD module with a label for diagnostics.</summary>
    public void LoadModule(byte[] module, string origin)
    {
        ArgumentNullException.ThrowIfNull(module);
        ArgumentNullException.ThrowIfNull(origin);
        if (!RillRuntime.SupportsModuleOrigins)
            throw new RillException("caldril_host does not support module origins");
        lock (gate)
            Check(NativeMethods.rill_program_load_module_from(Handle, module, (nuint)module.Length, origin),
                  "rill_program_load_module");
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
        lock (gate)
        {
            foreach (var path in paths)
                LoadModuleFile(path);
        }
    }

    /// <summary>Loads an entry and its explicitly supplied module files, then prepares the program.</summary>
    public void LoadProgramFromFiles(string entryModulePath, IEnumerable<string> modulePaths, string? exportName = null)
    {
        ArgumentNullException.ThrowIfNull(modulePaths);
        if (!RillRuntime.SupportsModuleOrigins)
            throw new RillException("caldril_host does not support module origins");
        lock (gate)
        {
            LoadModuleFile(entryModulePath);
            LoadModuleFiles(modulePaths);
            Prepare(exportName);
        }
    }

    /// <summary>Loads the entry and its references, resolving from the referrer and search directories.</summary>
    public void LoadProgram(string entryModulePath, params string[] searchDirectories)
    {
        lock (gate)
        {
            string Unresolved(out nuint referrer) => RillMachine.ReadUnresolved(
                Handle, NativeMethods.rill_program_unresolved_module, out referrer);
            RillMachine.LoadProgramFiles(entryModulePath, searchDirectories,
                LoadModuleFile, Unresolved);
        }
    }

    /// <summary>Registers a native contract and its callbacks before preparation.</summary>
    public void RegisterNatives(RillNativeLibrary library)
    {
        ArgumentNullException.ThrowIfNull(library);
        lock (gate)
        {
            var native = Handle;
            if (prepared)
                throw new InvalidOperationException("the program is already prepared");
            handle.Natives.EnsureCapacity(handle.Natives.Count + 1);
            var registration = new NativeRegistration(library);
            if (!handle.Natives.TryAdd(library.Name, registration))
            {
                registration.Dispose();
                throw new RillException($"native library {library.Name} is already registered");
            }
            try
            {
                registration.Register(native, prepared: true);
            }
            catch
            {
                handle.Natives.Remove(library.Name);
                registration.Dispose();
                throw;
            }
        }
    }

    /// <summary>Links and verifies the modules, binds native contracts, selects the entry and captures eligible initialization.</summary>
    public void Prepare(string? exportName = null)
    {
        lock (gate)
        {
            var native = Handle;
            int status;
            preparing = true;
            try
            {
                status = NativeMethods.rill_program_prepare(native, exportName);
            }
            finally
            {
                preparing = false;
            }
            Check(status, "rill_program_prepare");
            prepared = true;
        }
    }

    /// <summary>The selected entry and the module byte digests in load order, in Host ABI format.</summary>
    public string Identity
    {
        get
        {
            lock (gate)
            {
                var identity = RillMachine.ReadText(Handle, NativeMethods.rill_program_identity, out var status);
                Check(status, "rill_program_identity");
                return identity;
            }
        }
    }

    /// <summary>How module initialization will start and the charged units captured at preparation.</summary>
    /// <remarks>The fallback reason is available when preparation kept per-isolate initialization.</remarks>
    public RillProgramInitialization Initialization
    {
        get
        {
            lock (gate)
            {
                var native = Handle;
                if (NativeMethods.rill_has_feature("program-init") == 0)
                    throw new NotSupportedException("caldril_host does not report prepared initialization");
                Check(NativeMethods.rill_program_initialization(native, out var mode, out var units),
                      "rill_program_initialization");
                var reason = mode == RillProgramInitializationMode.Fresh
                    ? RillMachine.ReadText(native, NativeMethods.rill_program_diagnostic, out _)
                    : null;
                return new RillProgramInitialization(mode, units, reason);
            }
        }
    }

    /// <summary>Lists the providers for a declared provision token in linked order.</summary>
    public IReadOnlyList<RillProvider> Providers(string tokenModule, string tokenName)
    {
        ArgumentException.ThrowIfNullOrEmpty(tokenModule);
        ArgumentException.ThrowIfNullOrEmpty(tokenName);
        if (tokenModule.Contains('\0') || tokenName.Contains('\0'))
            throw new ArgumentException("A token identity cannot contain NUL.");
        lock (gate)
        {
            if (!RillRuntime.SupportsProvisions)
                throw new NotSupportedException("The Host ABI lacks the provisions feature.");
            var json = RillMachine.ReadText(Handle, Read, out var status);
            Check(status, "rill_program_providers");
            return JsonSerializer.Deserialize(json, RillProviderJsonContext.Default.RillProviderArray)!;
        }

        int Read(IntPtr program, byte[] buffer, nuint capacity, out nuint length) =>
            NativeMethods.rill_program_providers(program, tokenModule, tokenName, buffer, capacity, out length);
    }

    /// <summary>Creates a ready machine with its own state and <see cref="RillBudget.Default"/>.</summary>
    public RillMachine CreateMachine()
    {
        lock (gate)
        {
            // The C machine retains the linked program. Keep the managed callbacks alive
            // as well, including through finalization during that machine's destruction.
            var native = Handle;
            var retained = false;
            handle.DangerousAddRef(ref retained);
            try
            {
                var status = NativeMethods.rill_machine_create_from_program(native, IntPtr.Zero, out var machine);
                Check(status, "rill_machine_create_from_program");
                var result = RillMachine.Adopt(machine, handle);
                retained = false;
                return result;
            }
            finally
            {
                if (retained)
                    handle.DangerousRelease();
            }
        }
    }

    /// <inheritdoc/>
    public void Dispose()
    {
        lock (gate)
        {
            if (preparing)
                throw new InvalidOperationException("the program is preparing");
            disposed = true;
            handle.Dispose();
        }
    }

    private IntPtr Handle
    {
        get
        {
            ObjectDisposedException.ThrowIf(disposed, this);
            if (preparing)
                throw new InvalidOperationException("the program is preparing");
            return handle.DangerousGetHandle();
        }
    }

    private void Check(int status, string verb)
    {
        if (status == NativeMethods.Ok)
            return;
        var diagnostic = RillMachine.ReadText(Handle, NativeMethods.rill_program_diagnostic, out _);
        var detail = diagnostic.Length == 0 ? string.Empty : $": {diagnostic}";
        throw new RillException($"{verb} failed ({RillMachine.Describe(status)}){detail}")
        {
            LoadDetails = RillMachine.ReadLoadDetails(status, Handle, NativeMethods.rill_program_load_details)
        };
    }
}

/// <summary>The initialization information for a successfully prepared program.</summary>
public readonly record struct RillProgramInitialization(
    RillProgramInitializationMode Mode, ulong Units, string? FallbackReason);

/// <summary>The outcome of the module initialization probe.</summary>
public enum RillProgramInitializationMode
{
    /// <summary>The program has no module initializers.</summary>
    None = 0,
    /// <summary>Preparation captured a snapshot for compatible starts.</summary>
    Snapshot = 1,
    /// <summary>Each isolate runs its own module initializers.</summary>
    Fresh = 2,
}

/// <summary>A key identifying the exact module and exported class of a provider.</summary>
public sealed record RillProvider(
    [property: JsonPropertyName("module")] string Module,
    [property: JsonPropertyName("digest")] string Digest,
    [property: JsonPropertyName("type")] string Type);

[JsonSerializable(typeof(RillProvider[]))]
internal sealed partial class RillProviderJsonContext : JsonSerializerContext;

internal sealed class RillProgramHandle : SafeHandleZeroOrMinusOneIsInvalid
{
    internal RillProgramHandle(IntPtr program) : base(ownsHandle: true) => SetHandle(program);

    internal Dictionary<string, NativeRegistration> Natives { get; } = new(StringComparer.Ordinal);

    protected override bool ReleaseHandle()
    {
        NativeMethods.rill_program_release(handle);
        foreach (var registration in Natives.Values)
            registration.Dispose();
        Natives.Clear();
        return true;
    }
}
