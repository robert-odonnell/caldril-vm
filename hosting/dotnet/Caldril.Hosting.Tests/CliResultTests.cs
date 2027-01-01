using System.Diagnostics;
using System.Text.Json;

namespace Caldril.Hosting.Tests;

public sealed class CliResultTests
{
    private static readonly int[] DirectTrapOrder = [2, 3, 1];
    private static readonly int[] NestedTrapOrder = [2, 4, 3, 1];

    // spec: VM-DIAG-009(6)
    [Theory]
    [InlineData("returned", "cli_returned", 42, null)]
    [InlineData("trapped", "cli_trapped", 1, null)]
    [InlineData("exhausted", "cli_returned", 3, null)]
    [InlineData("refused", "cli_no_entry", 1, "entry-missing")]
    [InlineData("refused", "cli_unusable_entry", 1, "entry-unusable")]
    public async Task ResultFileRetainsTheExitStatusStreamsAndAccounting(string outcome, string name, int code, string? refusalCode)
    {
        using var compiled = TestPrograms.Program(name);
        var resultPath = Path.Combine(compiled.Directory, "result.json");
        var ordinary = await Run();
        var reported = await Run("--result-out", resultPath);
        Assert.Equal(ordinary, reported);
        Assert.Equal(code, reported.Code);

        using var json = JsonDocument.Parse(await File.ReadAllTextAsync(resultPath, TestContext.Current.CancellationToken));
        var row = json.RootElement;
        Assert.Equal(outcome, row.GetProperty("status").GetString());
        Assert.Equal(code, row.GetProperty("exitCode").GetInt32());
        if (outcome == "refused")
        {
            Assert.Equal(refusalCode, row.GetProperty("load").GetProperty("code").GetString());
            RillRuntime.UseLibraryDirectory(compiled.Bin);
            using var machine = RillMachine.Create();
            machine.LoadModuleFile(compiled.Program);
            var refusal = Assert.Throws<RillException>(() => machine.SelectEntry());
            Assert.Equal(refusalCode, refusal.LoadDetails?.Code);
        }
        else if (outcome == "exhausted")
        {
            Assert.False(row.TryGetProperty("load", out _));
            Assert.False(row.TryGetProperty("value", out _));
        }
        else
        {
            var units = row.GetProperty("instructions").GetUInt64();
            Assert.True(units > 0);
            Assert.Contains($"instructions: {units}", ordinary.Error, StringComparison.Ordinal);
            Assert.Equal(units, row.GetProperty("resources").GetProperty("steps").GetUInt64());
            if (outcome == "trapped")
                Assert.Equal("AssertFail", row.GetProperty("trap").GetProperty("name").GetString());
            else
                Assert.Equal(42, row.GetProperty("value").GetInt32());
        }

        async Task<(int Code, string Output, string Error)> Run(params string[] options)
        {
            var runner = Path.Combine(compiled.Bin, OperatingSystem.IsWindows() ? "caldril-run.exe" : "caldril-run");
            var start = new ProcessStartInfo(runner) { RedirectStandardOutput = true, RedirectStandardError = true };
            foreach (var argument in new[] { compiled.Program, "--report-instructions", "--report-resources" }
                .Concat(outcome == "exhausted" ? ["--max-instructions", "0"] : []).Concat(options))
                start.ArgumentList.Add(argument);
            using var process = Process.Start(start)!;
            var output = process.StandardOutput.ReadToEndAsync();
            var error = process.StandardError.ReadToEndAsync();
            await process.WaitForExitAsync(TestContext.Current.CancellationToken);
            return (process.ExitCode, await output, await error);
        }
    }

    // spec: VM-DIAG-009(7), VM-DIAG-009(8)
    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public async Task TrapsFileKeepsStreamsAndRendersTheJoinedChain(bool nested)
    {
        var name = nested ? "cli_stream_nested" : "cli_stream";
        using var compiled = TestPrograms.Program(name);
        var trapsPath = Path.Combine(compiled.Directory, "traps.jsonl");
        var resultPath = Path.Combine(compiled.Directory, "result.json");
        var baseline = await Run();
        Assert.Equal(baseline, await Run("--traps-out", trapsPath, "--result-out", resultPath));
        Assert.Equal(1, baseline.Code);
        Assert.Contains("running", baseline.Output);
        Assert.DoesNotContain("caused by isolate 2:", baseline.Error);
        Assert.Contains("caused by isolate 3:", baseline.Error);
        Assert.Contains(name + "!fail", baseline.Error);
        Assert.Matches(name + @"\.rill:\d+\.\.\d+", baseline.Error);
        Assert.Equal(nested, baseline.Error.Contains("caused by isolate 4:", StringComparison.Ordinal));
        if (nested)
            Assert.True(baseline.Error.IndexOf("caused by isolate 3:", StringComparison.Ordinal) <
                        baseline.Error.IndexOf("caused by isolate 4:", StringComparison.Ordinal));
        Assert.DoesNotContain("Remote stack trace:", baseline.Error);

        var token = TestContext.Current.CancellationToken;
        var lines = await File.ReadAllLinesAsync(trapsPath, token);
        var records = lines.Select(line => JsonSerializer.Deserialize<JsonElement>(line)).ToArray();
        Assert.Equal(nested ? NestedTrapOrder : DirectTrapOrder,
            records.Select(record => record.GetProperty("isolate").GetInt32()));
        Assert.All(lines, line => Assert.StartsWith("{\"type\":\"trap\",", line));
        var result = JsonSerializer.Deserialize<JsonElement>(await File.ReadAllTextAsync(resultPath, token));
        Assert.Equal(3, result.GetProperty("trap").GetProperty("joined").GetInt32());

        var refused = await Run("--traps-out", Path.Combine(compiled.Directory, "absent", "traps.jsonl"));
        Assert.Equal(1, refused.Code);
        Assert.Empty(refused.Output);
        Assert.Contains("unable to open traps output", refused.Error);

        async Task<(int Code, string Output, string Error)> Run(params string[] extra)
        {
            var runner = Path.Combine(compiled.Bin, OperatingSystem.IsWindows() ? "caldril-run.exe" : "caldril-run");
            var start = new ProcessStartInfo(runner) { RedirectStandardOutput = true, RedirectStandardError = true };
            foreach (var arg in new[] { compiled.Program, "--allow", "all", "--module-path", compiled.Std,
                         "--report-instructions", "--report-resources" }.Concat(extra))
                start.ArgumentList.Add(arg);
            using var process = Process.Start(start)!;
            var output = process.StandardOutput.ReadToEndAsync();
            var error = process.StandardError.ReadToEndAsync();
            await process.WaitForExitAsync(TestContext.Current.CancellationToken);
            return (process.ExitCode, await output, await error);
        }
    }

    // spec: VM-DIAG-009(7)
    [Fact(Timeout = 60_000)]
    public async Task TrapsFileFlushesBeforeTheParentExits()
    {
        using var compiled = TestPrograms.Program("cli_live");
        var trapsPath = Path.Combine(compiled.Directory, "traps.jsonl");
        var runner = Path.Combine(compiled.Bin, OperatingSystem.IsWindows() ? "caldril-run.exe" : "caldril-run");
        var start = new ProcessStartInfo(runner)
        {
            RedirectStandardInput = true, RedirectStandardOutput = true, RedirectStandardError = true,
        };
        foreach (var arg in new[] { compiled.Program, "--allow", "all", "--module-path", compiled.Std,
                     "--traps-out", trapsPath })
            start.ArgumentList.Add(arg);
        using var process = Process.Start(start)!;
        var token = TestContext.Current.CancellationToken;
        try
        {
            Assert.Equal("ready", await process.StandardOutput.ReadLineAsync(token));
            Assert.False(process.HasExited);
            var line = await File.ReadAllTextAsync(trapsPath, token);
            Assert.EndsWith("\n", line);
            var record = JsonSerializer.Deserialize<JsonElement>(line);
            Assert.Equal(2, record.GetProperty("isolate").GetInt32());
        }
        finally
        {
            process.StandardInput.Close();
            if (token.IsCancellationRequested && !process.HasExited)
                process.Kill();
        }

        await process.WaitForExitAsync(token);
        Assert.Equal(0, process.ExitCode);
        Assert.Empty(await process.StandardError.ReadToEndAsync(token));
        Assert.Single(await File.ReadAllLinesAsync(trapsPath, token));
    }

}
