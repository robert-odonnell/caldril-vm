using System.Security.Cryptography;

namespace Caldril.Hosting.Tests;

public sealed class ProviderTests
{
    // spec: CONTRACT-HOST-013(1), CONTRACT-HOST-013(2), VM-LOAD-020(1), VM-LOAD-020(2)
    [Fact]
    public async Task CanListProvidersOnThePreparedProgram()
    {
        using var tokens = await TestPrograms.CompileLibraryAsync("ProvisionTokens", """
            export interface Generator { get(): number; }
            export const Parts: Provision<Generator> = Symbol("parts");
            export const Empty: Provision<Generator> = Symbol("empty");
            export const Service = Symbol("service");
            export function first(): number { return providers(Parts).at(0).create().get(); }
            """);
        using var alpha = await TestPrograms.CompileLibraryAsync("AlphaProvider", Provider("Gear"), tokens.ObjectFile);
        using var zeta = await TestPrograms.CompileLibraryAsync("ZetaProvider", Provider("Plate"), tokens.ObjectFile);
        using var entry = await TestPrograms.CompileAsync("ProvisionEntry", """
            import { first } from "ProvisionTokens/ProvisionTokens.ts";
            if (first() !== 1) throw new Error("providers");
            """, program: true, references: [tokens.ObjectFile, zeta.ObjectFile, alpha.ObjectFile]);
        RillRuntime.UseLibraryDirectory(entry.Bin);
        Assert.True(RillRuntime.SupportsProvisions);
        using var program = RillProgram.Create();
        Assert.Throws<RillException>(() => program.Providers("ProvisionTokens", "ProvisionTokens.ts/Parts"));
        program.LoadProgramFromFiles(entry.Program, []);
        Assert.Empty(program.Providers("ProvisionTokens", "ProvisionTokens.ts/Empty"));
        Assert.Throws<RillException>(() => program.Providers("ProvisionTokens", "ProvisionTokens.ts/Service"));
        var providers = program.Providers("ProvisionTokens", "ProvisionTokens.ts/Parts");
        Assert.Equal(["AlphaProvider", "ZetaProvider"], providers.Select(provider => provider.Module));
        Assert.Equal(["AlphaProvider.ts/Gear", "ZetaProvider.ts/Plate"], providers.Select(provider => provider.Type));
        Assert.Equal([Digest(alpha), Digest(zeta)], providers.Select(provider => provider.Digest));
        using var machine = program.CreateMachine();
        Assert.Equal(RillExitStatus.Returned, machine.Run().Status);

        static string Digest(TestPrograms.Compiled library) =>
            Convert.ToHexStringLower(SHA256.HashData(File.ReadAllBytes(library.ObjectFile)));

        static string Provider(string name) => $$"""
            import { Parts, type Generator } from "ProvisionTokens/ProvisionTokens.ts";
            export class {{name}} implements Generator { get(): number { return 1; } }
            provide(Parts, {{name}});
            """;
    }

    // spec: RMOD-PROVISIONS-001(1), RMOD-PROVISIONS-001(2)
    [Fact]
    public async Task TheNativeReaderChecksProvisionRowsBeforePreparation()
    {
        using var fixture = TestPrograms.Program("provision_rows");
        await TestPrograms.RunHostAbiScenarioAsync("provision-rows", fixture);
    }
}
