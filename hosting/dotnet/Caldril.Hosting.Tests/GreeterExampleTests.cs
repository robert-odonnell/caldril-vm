using System.Diagnostics;

namespace Caldril.Hosting.Tests;

// The worked example, end to end: a contract, a .NET service implementing it,
// and a program calling it (P5).
//
// This is the conformance case for the whole decision. `greeter` is kind 16 —
// a service nothing in the compiler, the standard library or the machine has
// heard of. If it answers a program, then a host in another runtime can
// expose its own interface, which is what the decision set out to make
// possible.
public sealed class GreeterExampleTests
{
    // spec: CONTRACT-HOST-005, CONTRACT-HOST-001, CONTRACT-SERVICE-002, CONTRACT-SERVICE-004(12), CONTRACT-SERVICE-004(13)
    [Fact]
    public async Task AProgramCallsAServiceDefinedInDotNet()
    {
        var root = RepositoryRoot();
        var example = Path.Combine(root, "components", "caldril-vm", "hosting", "dotnet", "examples", "Greeter");
        var binaries = Path.Combine(root, "bin");
        var compiler = Path.Combine(binaries, OperatingSystem.IsWindows() ? "caldril-compile.exe" : "caldril-compile");
        var hostLibrary = Path.Combine(binaries, OperatingSystem.IsWindows() ? "caldril_host.dll" : "libcaldril_host.so");
        Assert.SkipUnless(
            File.Exists(compiler) && File.Exists(hostLibrary),
            "run eng/build-windows.ps1 or eng/build-linux.sh first: this test drives the built compiler and host library.");

        var program = Path.Combine(example, "program");
        var compile = await RunAsync(
            compiler,
            ["compile", "--level", "4", "greeter.rproj", "--output", "greeter.rmod"],
            program,
            root);
        Assert.True(compile.ExitCode == 0, $"caldril-compile failed:\n{compile.Output}{compile.Error}");

        var host = await RunAsync(
            "dotnet",
            [
                "run",
                "--project", Path.Combine(example, "host", "Greeter.Host.csproj"),
                "--no-build",
                "--",
                Path.Combine(program, "greeter.rmod"),
                Path.Combine(binaries, "std"),
            ],
            example,
            root);

        // The program ends without throwing only if the service counted both
        // greetings, refused the empty name with its own error code, and read
        // back the party it sent. The last two lines are the composite wire: a record
        // carrying a list of records went out as one request, and a list of
        // records came back, with neither side counting a byte.
        Assert.True(host.ExitCode == 0, $"the example host failed:\n{host.Output}{host.Error}");
        Assert.Equal("", host.Error);
        var lines = host.Output
            .Split('\n', StringSplitOptions.RemoveEmptyEntries)
            .Select(static line => line.TrimEnd('\r'))
            .ToArray();
        Assert.Equal(
            [
                "Hello, world, from .NET",
                "Hello, Caldril, from .NET",
                "greeted 2 times",
                "an empty name was refused",
                "The house welcomes Ada at 1, Grace at 2",
                "seat 2 is Grace",
                "nested composites round trip",
            ],
            lines);
    }

    // spec: SERVICE-IO-001(1), CONTRACT-SERVICE-004(8)
    [Fact]
    public async Task SystemConsoleWritesToTheTwoProcessStreams()
    {
        using var compiled = await TestPrograms.CompileAsync("Streams", """
            console.log("one"); console.error("error"); console.log("two"); console.error("");
            """, program: true);
        var root = RepositoryRoot();
        var host = Path.Combine(root, "components", "caldril-vm", "hosting", "dotnet", "examples", "Greeter", "host", "Greeter.Host.csproj");
        var run = await RunAsync("dotnet", ["run", "--project", host, "--no-build", "--", compiled.Program, compiled.Std],
            compiled.Directory, root);
        Assert.True(run.ExitCode == 0, run.Error);
        Assert.Equal("one\ntwo\n", run.Output.ReplaceLineEndings("\n"));
        Assert.Equal("error\n\n", run.Error.ReplaceLineEndings("\n"));
    }

    private sealed record Run(int ExitCode, string Output, string Error);

    private static async Task<Run> RunAsync(
        string fileName, string[] arguments, string workingDirectory, string root)
    {
        var start = new ProcessStartInfo(fileName)
        {
            WorkingDirectory = workingDirectory,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
            UseShellExecute = false,
        };
        foreach (var argument in arguments)
            start.ArgumentList.Add(argument);
        // The host library finds caldril_host beside the built tools.
        start.Environment[RillRuntime.DirectoryVariable] = Path.Combine(root, "bin");

        using var process = Process.Start(start)
            ?? throw new InvalidOperationException($"could not start {fileName}");
        var standardOutput = process.StandardOutput.ReadToEndAsync();
        var standardError = process.StandardError.ReadToEndAsync();
        await process.WaitForExitAsync();
        return new Run(process.ExitCode, await standardOutput, await standardError);
    }

    private static string RepositoryRoot()
    {
        for (var directory = new DirectoryInfo(AppContext.BaseDirectory);
             directory is not null;
             directory = directory.Parent)
        {
            if (Directory.Exists(Path.Combine(directory.FullName, "components", "caldril-vm", "hosting", "dotnet")))
                return directory.FullName;
        }
        throw new DirectoryNotFoundException("repository root with components/caldril-vm/hosting/dotnet not found");
    }
}
