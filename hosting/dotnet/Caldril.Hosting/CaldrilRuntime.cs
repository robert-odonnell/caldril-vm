using System.Reflection;
using System.Runtime.InteropServices;

namespace Caldril.Hosting;

/// <summary>Finds the native <c>caldril_host</c> library this library calls into.</summary>
/// <remarks>
/// The package carries <c>caldril_host</c> for each platform it was built for
/// (<c>runtimes/&lt;rid&gt;/native</c>), and .NET's default probing loads it from
/// there or from beside the application: that is the only place it is looked for
/// unless the host says otherwise (CONTRACT-HOST-010(5)).
/// A host that keeps the library somewhere of its own names the directory with
/// <see cref="UseLibraryDirectory"/>, or opts in to the <c>RILL_HOST_DIR</c>
/// environment variable with <see cref="UseEnvironmentDirectory"/>. The variable
/// is never read otherwise, so the environment cannot choose the native code a
/// host runs.
/// </remarks>
public static class RillRuntime
{
    private const uint AbiMajor = 5;

    /// <summary>The environment variable naming the directory holding caldril_host.</summary>
    public const string DirectoryVariable = "RILL_HOST_DIR";

    private static readonly Lock Gate = new();
    private static string? libraryDirectory;
    private static bool environmentDirectory;
    private static bool resolverInstalled;
    private static volatile bool compatibleAbi;

    /// <summary>Loads <c>caldril_host</c> from this directory rather than by default probing.</summary>
    public static void UseLibraryDirectory(string directory)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(directory);
        lock (Gate)
        {
            libraryDirectory = Path.GetFullPath(directory);
            Install();
        }
    }

    /// <summary>
    /// Loads <c>caldril_host</c> from the directory the <c>RILL_HOST_DIR</c> environment variable
    /// names, when it names one; without this call the variable is not read.
    /// </summary>
    public static void UseEnvironmentDirectory()
    {
        lock (Gate)
        {
            environmentDirectory = true;
            Install();
        }
    }

    /// <summary>The ABI version of the native library, major in the high half.</summary>
    /// <remarks>Loads the library, so it reports whether resolution works at all.</remarks>
    public static uint AbiVersion
    {
        get
        {
            EnsureInstalled();
            return NativeMethods.rill_abi_version();
        }
    }

    internal static void EnsureCompatible()
    {
        if (compatibleAbi)
            return;
        var version = AbiVersion;
        if (!IsCompatible(version))
            throw new RillException($"caldril_host ABI {version >> 16}.{version & 0xffff} is incompatible with Caldril.Hosting (requires major {AbiMajor})");
        compatibleAbi = true;
    }

    /// <summary>The native build required by a saved machine or a repeatable start.</summary>
    public static string MachineImageBuild
    {
        get
        {
            EnsureCompatible();
            if (NativeMethods.rill_has_feature("machine-image") == 0)
                throw new NotSupportedException("Machine images require Caldril Host ABI 5.4 or later.");
            return Marshal.PtrToStringUTF8(NativeMethods.rill_machine_image_build())
                ?? throw new RillException("The VM did not supply a machine image build.");
        }
    }

    internal static bool SupportsTrapDetails =>
        IsCompatible(AbiVersion) && NativeMethods.rill_has_feature("trap-details") != 0;

    /// <summary>Whether the loaded VM can stream isolate traps.</summary>
    public static bool SupportsTrapStream =>
        IsCompatible(AbiVersion) && NativeMethods.rill_has_feature("trap-stream") != 0;

    // CONTRACT-HOST-006(4)
    internal static bool SupportsLoadDetails =>
        IsCompatible(AbiVersion) && NativeMethods.rill_has_feature("load-details") != 0;

    internal static bool SupportsModuleOrigins =>
        IsCompatible(AbiVersion) && NativeMethods.rill_has_feature("module-origins") != 0;

    /// <summary>Whether the loaded VM supports native grants and call identity for child isolates.</summary>
    public static bool SupportsNativeIsolates =>
        IsCompatible(AbiVersion) && NativeMethods.rill_has_feature("native-isolates") != 0;

    /// <summary>Whether the loaded runtime reports linked providers.</summary>
    public static bool SupportsProvisions =>
        IsCompatible(AbiVersion) && NativeMethods.rill_has_feature("provisions") != 0;

    internal static void EnsureFixedShares()
    {
        var version = AbiVersion;
        if (!IsCompatible(version))
            throw new RillException($"A step limit requires caldril_host ABI major {AbiMajor} (found {version >> 16}.{version & 0xffff})");
    }

    private static bool IsCompatible(uint version) => version >> 16 == AbiMajor;

    private static void EnsureInstalled()
    {
        lock (Gate)
            Install();
    }

    private static void Install()
    {
        if (resolverInstalled)
            return;
        NativeLibrary.SetDllImportResolver(typeof(RillRuntime).Assembly, Resolve);
        resolverInstalled = true;
    }

    private static IntPtr Resolve(string libraryName, Assembly assembly, DllImportSearchPath? searchPath)
    {
        if (!string.Equals(libraryName, NativeMethods.Library, StringComparison.Ordinal))
            return IntPtr.Zero;

        foreach (var directory in Candidates())
        {
            foreach (var fileName in FileNames())
            {
                var path = Path.Combine(directory, fileName);
                if (File.Exists(path) && NativeLibrary.TryLoad(path, out var handle))
                    return handle;
            }
        }
        // Nothing named a file that exists, so fall back to the runtime's own
        // probing, whose failure message is the more useful one.
        return IntPtr.Zero;
    }

    private static IEnumerable<string> Candidates()
    {
        if (libraryDirectory is { } chosen)
            yield return chosen;
        if (environmentDirectory &&
            Environment.GetEnvironmentVariable(DirectoryVariable) is { Length: > 0 } fromEnvironment)
            yield return fromEnvironment;
    }

    private static IEnumerable<string> FileNames()
    {
        yield return NativeMethods.Library + ".dll";
        yield return "lib" + NativeMethods.Library + ".so";
        yield return "lib" + NativeMethods.Library + ".dylib";
    }
}
