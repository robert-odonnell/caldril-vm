using System.Diagnostics;

namespace Caldril.Hosting.Tests;

// The programs tests run, each in a directory of its own removed when the test is done with it:
// TypeScript compiled by the built caldril-compile in bin/, or, for what TypeScript cannot express, a saved
// module of compiled Caldril whose source is beside it. Tests that use them skip when bin/ has no caldril-compile
// or caldril_host.
internal static class TestPrograms
{
    // `Std` holds the libraries the program links.
    internal sealed record Compiled(string Bin, string Program, string Directory, string Std) : IDisposable
    {
        public string ObjectFile => Path.ChangeExtension(Program, ".rhil");

        // A machine with the program loaded and its entry selected after `configure` runs.
        public RillMachine Load(Action<RillMachine>? configure = null, string? entry = null)
        {
            RillRuntime.UseLibraryDirectory(Bin);
            var machine = RillMachine.Create();
            try
            {
                machine.LoadProgram(Program, Std);
                configure?.Invoke(machine);
                machine.SelectEntry(entry);
                return machine;
            }
            catch
            {
                machine.Dispose();
                throw;
            }
        }

        public void Dispose()
        {
            if (System.IO.Directory.Exists(Directory))
                System.IO.Directory.Delete(Directory, recursive: true);
        }
    }

    // A saved module, by its path in components/caldril-vm without the extension, with the saved
    // modules it references beside it. It links the Std and Prelude in tests/natives/std.
    internal static Compiled Saved(string path, params string[] references)
    {
        var bin = BuiltTools().Bin;
        var component = Path.Combine(RepositoryRoot(), "components", "caldril-vm");
        var name = Path.GetFileName(path);
        var directory = NewDirectory(name);
        foreach (var module in references.Prepend(path))
            File.Copy(Path.Combine(component, module + ".rmod"), Path.Combine(directory, Path.GetFileName(module) + ".rmod"));
        return new Compiled(bin, Path.Combine(directory, name + ".rmod"), directory,
            Path.Combine(component, "tests", "natives", "std"));
    }

    // One of the saved modules in Programs/.
    internal static Compiled Program(string name, params string[] references) =>
        Saved(Programs + name, [.. references.Select(static reference => Programs + reference)]);

    private const string Programs = "hosting/dotnet/Caldril.Hosting.Tests/Programs/";

    private static (string Bin, string Compiler) BuiltTools()
    {
        var bin = Path.Combine(RepositoryRoot(), "bin");
        var compiler = Path.Combine(bin, OperatingSystem.IsWindows() ? "caldril-compile.exe" : "caldril-compile");
        var hostLibrary = Path.Combine(bin, OperatingSystem.IsWindows() ? "caldril_host.dll" : "libcaldril_host.so");
        Assert.SkipUnless(
            File.Exists(compiler) && File.Exists(hostLibrary),
            "run rl run package.build or rl run dev.build first: this test drives the built compiler and host library.");
        return (bin, compiler);
    }

    private static string NewDirectory(string name)
    {
        var directory = Path.Combine(Path.GetTempPath(), "caldril-hosting-" + name + "-" + Guid.NewGuid().ToString("N"));
        Directory.CreateDirectory(directory);
        return directory;
    }

    // Compiles name.ts: a program whose entry is the file itself, or a library whose exported
    // functions are entries, as "name.ts.function".
    internal static Task<Compiled> CompileAsync(
        string name, string source, bool program = false, params string[] references) =>
        CompileAtLevelAsync(4, name, source, program, references);

    internal static Task<Compiled> CompileLibraryAsync(string name, string source, params string[] references) =>
        BuildAsync(4, name, source, Output.Library, references);

    internal static Task<Compiled> CompileAtLevelAsync(
        int level, string name, string source, bool program = false, params string[] references) =>
        BuildAsync(level, name, source, program ? Output.Program : Output.Host, references);

    private enum Output { Program, Library, Host }

    private static async Task<Compiled> BuildAsync(
        int level, string name, string source, Output output, string[] references)
    {
        var (bin, compiler) = BuiltTools();
        var directory = NewDirectory(name);
        var program = output == Output.Program;
        var file = name + (output == Output.Host ? ".Host.rmod" : ".rmod");
        var compiled = new Compiled(bin, Path.Combine(directory, file), directory, Path.Combine(bin, "std"));
        try
        {
            await File.WriteAllTextAsync(Path.Combine(directory, name + ".ts"), source);
            var input = Path.Combine(directory, name + ".rproj");
            var main = program ? $"main: {name}.ts\n" : "";
            await File.WriteAllTextAsync(input,
                $"module: {name}\nlanguage: typescript\n{main}files:\n  {name}.ts\n");
            await RunAsync("compile", input, "-o", program ? compiled.Program : compiled.ObjectFile);
            if (output == Output.Host)
                await RunAsync("link", "--host", name, "-r", compiled.ObjectFile, "-o", compiled.Program);
            return compiled;
        }
        catch
        {
            compiled.Dispose();
            throw;
        }

        async Task RunAsync(params string[] arguments)
        {
            var start = new ProcessStartInfo(compiler)
            {
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                UseShellExecute = false,
            };
            foreach (var argument in arguments)
                start.ArgumentList.Add(argument);
            start.ArgumentList.Add("--level");
            start.ArgumentList.Add(level.ToString(System.Globalization.CultureInfo.InvariantCulture));
            foreach (var reference in references)
            {
                start.ArgumentList.Add("-r");
                start.ArgumentList.Add(reference);
            }
            using var process = Process.Start(start) ?? throw new InvalidOperationException("could not start caldril-compile");
            var standardOutput = process.StandardOutput.ReadToEndAsync();
            var standardError = process.StandardError.ReadToEndAsync();
            await process.WaitForExitAsync();
            Assert.True(process.ExitCode == 0, $"caldril-compile failed:\n{await standardOutput}{await standardError}");
        }
    }

    internal static async Task RunHostAbiScenarioAsync(string scenario, Compiled compiled, params string[] dependencies)
    {
        foreach (var name in dependencies)
            File.Copy(Path.Combine(compiled.Std, name + ".rmod"), Path.Combine(compiled.Directory, name + ".rmod"));
        var preset = OperatingSystem.IsWindows() ? "windows-msvc" : "linux-gcc";
        var executable = OperatingSystem.IsWindows() ? "rill_host_conformance.exe" : "rill_host_conformance";
        var build = Path.Combine(RepositoryRoot(), "components", "caldril-vm", "out", "build", preset);
        var client = Path.Combine(build, "Debug", executable);
        if (!File.Exists(client))
            client = Path.Combine(build, "Release", executable);
        Assert.SkipUnless(File.Exists(client), "run rl run dev.build first: this test drives rill_host_conformance.");
        var start = new ProcessStartInfo(client)
        {
            UseShellExecute = false,
            RedirectStandardOutput = true,
            RedirectStandardError = true,
        };
        start.ArgumentList.Add(scenario);
        start.ArgumentList.Add(compiled.Program);
        using var process = Process.Start(start) ?? throw new InvalidOperationException("could not start the Host ABI client");
        var output = process.StandardOutput.ReadToEndAsync();
        var error = process.StandardError.ReadToEndAsync();
        await process.WaitForExitAsync(TestContext.Current.CancellationToken);
        Assert.True(process.ExitCode == 0, $"{await output}{await error}");
    }

    internal static string RepositoryRoot()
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
