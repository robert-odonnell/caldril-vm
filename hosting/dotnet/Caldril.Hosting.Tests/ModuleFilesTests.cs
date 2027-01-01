using System.Buffers.Binary;
using System.Text;

namespace Caldril.Hosting.Tests;

public sealed class ModuleFilesTests
{
    // spec: CONTRACT-HOST-004(2)
    [Theory]
    [InlineData(24, "interface-conformance-invalid")]
    [InlineData(32, "provision-invalid")]
    [InlineData(34, "module-invalid")]
    public void InvalidMetadataRetainsItsCode(uint section, string code)
    {
        var root = TestPrograms.RepositoryRoot();
        var bin = Path.Combine(root, "bin");
        var host = Path.Combine(bin, OperatingSystem.IsWindows() ? "caldril_host.dll" : "libcaldril_host.so");
        Assert.SkipUnless(File.Exists(host), "run rl run dev.build first");
        RillRuntime.UseLibraryDirectory(bin);

        var seed = File.ReadAllBytes(Path.Combine(root, "components", "caldril-vm", "tests", "fuzz", "seeds", "tiny.rmod"));
        byte[] payload = [0];
        const int rowSize = 12;
        var directory = (int)BinaryPrimitives.ReadUInt32LittleEndian(seed.AsSpan(12));
        var rows = (int)BinaryPrimitives.ReadUInt32LittleEndian(seed.AsSpan(8));
        var insert = directory + rows * rowSize;
        var image = new byte[seed.Length + rowSize + payload.Length];
        seed.AsSpan(0, insert).CopyTo(image);
        seed.AsSpan(insert).CopyTo(image.AsSpan(insert + rowSize));
        payload.CopyTo(image, seed.Length + rowSize);
        BinaryPrimitives.WriteUInt32LittleEndian(image.AsSpan(8), (uint)(rows + 1));
        for (var row = directory; row < insert; row += rowSize)
        {
            var offset = image.AsSpan(row + 4);
            BinaryPrimitives.WriteUInt32LittleEndian(offset, BinaryPrimitives.ReadUInt32LittleEndian(offset) + rowSize);
        }
        BinaryPrimitives.WriteUInt32LittleEndian(image.AsSpan(insert), section);
        BinaryPrimitives.WriteUInt32LittleEndian(image.AsSpan(insert + 4), (uint)(seed.Length + rowSize));
        BinaryPrimitives.WriteUInt32LittleEndian(image.AsSpan(insert + 8), (uint)payload.Length);

        using var machine = RillMachine.Create();
        var exception = Assert.Throws<RillException>(() => machine.LoadModule(image, "invalid.bundle"));
        var details = Assert.IsType<RillLoadDetails>(exception.LoadDetails);
        Assert.Equal(code, details.Code);
        Assert.Equal("decode", details.Stage);
        Assert.Equal("tiny", details.Module);
        Assert.Equal("invalid.bundle", details.Origin);
        Assert.Contains(section == 34 ? "ORIGINS" : code, details.Message, StringComparison.Ordinal);
    }

    // spec: CONTRACT-HOST-004(2)
    [Fact]
    public void AProviderWithAnIncompatibleTypeReportsBothFingerprints()
    {
        using var importer = TestPrograms.Saved("tests/fuzz/seeds/library");
        RillRuntime.UseLibraryDirectory(importer.Bin);
        var modules = Path.Combine(TestPrograms.RepositoryRoot(), "components", "caldril-vm", "tests", "fuzz", "seeds", "lib");

        // Change the expected contract for List in the saved Caldril importer.
        // Its content pin still names the exact bytes of Std.
        var image = File.ReadAllBytes(importer.Program);
        var provider = File.ReadAllBytes(Path.Combine(modules, "Std.rmod"));
        var fingerprint = Convert.FromHexString("f1157306db78c622906edf7106db2febaf949d521fd43953d7fa787ba8b6ca9f");
        var offset = image.AsSpan().IndexOf(fingerprint);
        Assert.True(offset >= 0 && provider.AsSpan().IndexOf(fingerprint) >= 0);
        image[offset] ^= 1;

        using var machine = RillMachine.Create();
        machine.LoadModule(image, "importer.bundle");
        machine.LoadModule(provider, "provider.bundle");
        machine.LoadModuleFile(Path.Combine(modules, "Prelude.rmod"));
        var exception = Assert.Throws<RillException>(() => machine.SelectEntry());
        var details = Assert.IsType<RillLoadDetails>(exception.LoadDetails);
        Assert.Equal("dependency-contract-mismatch", details.Code);
        Assert.Equal("library", details.Module);
        Assert.Equal("importer.bundle", details.Origin);
        Assert.Equal("Std", details.Data!["dependency"]);
        Assert.Equal("List", details.Data["name"]);
        Assert.Equal(Convert.ToHexStringLower(fingerprint), details.Data["actual"]);
        fingerprint[0] ^= 1;
        Assert.Equal(Convert.ToHexStringLower(fingerprint), details.Data["expected"]);
    }

    // spec: CONTRACT-HOST-004(2), CONTRACT-HOST-004(8), CONTRACT-HOST-010(1), CONTRACT-HOST-011(1)
    [Theory]
    [InlineData(false)]
    [InlineData(true)]
    public void LoadsRenamedFilesAndNamesThemWhenRefused(bool prepared)
    {
        var root = TestPrograms.RepositoryRoot();
        var bin = Path.Combine(root, "bin");
        var host = Path.Combine(bin, OperatingSystem.IsWindows() ? "caldril_host.dll" : "libcaldril_host.so");
        Assert.SkipUnless(File.Exists(host), "run rl run dev.build first");
        RillRuntime.UseLibraryDirectory(bin);

        var fixtures = Path.Combine(root, "components", "caldril-vm", "tests", "fuzz", "seeds");
        var entryBytes = File.ReadAllBytes(Path.Combine(fixtures, "library.rmod"));
        var stdBytes = File.ReadAllBytes(Path.Combine(fixtures, "lib", "Std.rmod"));
        var prelude = Path.Combine(fixtures, "lib", "Prelude.rmod");
        var scratch = Directory.CreateTempSubdirectory("caldril-module-files-");
        try
        {
            var entry = Write("entry.bundle", entryBytes);
            var std = Write("provider.bundle", stdBytes);
            // Changing a message leaves the module valid, with another content digest.
            stdBytes[stdBytes.AsSpan().IndexOf("dependency factory failed"u8)] ^= 0x20;
            var stale = Write("stale.bundle", stdBytes);
            var broken = Write("broken.bundle", []);
            stdBytes[4] = 99;
            var unsupported = Write("unsupported.bundle", stdBytes);
            var copy = Write("copy.bundle", entryBytes);

            Check([std, prelude], null, null);
            Check([copy], "module-invalid", null, "duplicate module name", $"[file '{entry}'] [file '{copy}']");
            Check([], "module-missing", null, "imported module missing: Std", entry);
            Check([stale], "digest-mismatch", null, "ImportDigestMismatch", entry, stale);
            Check([broken], "module-invalid", null, "invalid module: file too small for header", broken);
            Check([unsupported], "unsupported-format-version", null, "unsupported module version", unsupported);
            Check([std, prelude], "entry-missing", "absent", "exported entry function not found: absent");

            string Write(string name, byte[] bytes)
            {
                var path = Path.Combine(scratch.FullName, name);
                File.WriteAllBytes(path, bytes);
                return path;
            }

            void Check(string[] files, string? code, string? export, params string[] messageParts)
            {
                using var program = prepared ? RillProgram.Create() : null;
                using var machine = prepared ? null : RillMachine.Create();
                void Load()
                {
                    if (program is not null)
                        program.LoadProgramFromFiles(entry, files, export);
                    else
                        machine!.LoadProgramFromFiles(entry, files, export);
                }

                if (code is null)
                {
                    Load();
                    return;
                }
                var error = Assert.Throws<RillException>(Load);
                var details = Assert.IsType<RillLoadDetails>(error.LoadDetails);
                Assert.Equal(code, details.Code);
                Assert.EndsWith(details.Message, error.Message, StringComparison.Ordinal);
                // File labels in diagnostics escape backslashes on Windows.
                foreach (var part in messageParts)
                    Assert.Contains(part.Replace(@"\", @"\\", StringComparison.Ordinal), error.Message, StringComparison.Ordinal);
            }
        }
        finally
        {
            scratch.Delete(recursive: true);
        }
    }
}
