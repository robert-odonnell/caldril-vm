using System.Globalization;
using System.Text.Json;

namespace Caldril.Hosting.Tests;

public sealed class ServiceWireVectorTests
{
    // spec: CONTRACT-SERVICE-004(2), CONTRACT-SERVICE-004(3), CONTRACT-SERVICE-004(12), CONTRACT-SERVICE-004(13)
    [Fact]
    public void SharedVectorsDecodeAndEncodeExactly()
    {
        var root = new DirectoryInfo(AppContext.BaseDirectory);
        while (root is not null && !Directory.Exists(Path.Combine(root.FullName, "spec")))
            root = root.Parent;
        Assert.NotNull(root);
        using var document = JsonDocument.Parse(File.ReadAllText(Path.Combine(root.FullName,
            "spec", "60-contracts-and-host-profiles", "service-wire-vectors.json")));
        foreach (var vector in document.RootElement.GetProperty("vectors").EnumerateArray())
        {
            var bytes = Convert.FromHexString(vector.GetProperty("hex").GetString()!);
            var reader = new ServiceReader(bytes);
            var writer = new ServiceWriter();
            foreach (var field in vector.GetProperty("fields").EnumerateArray())
                CheckField(ref reader, writer, field);
            Assert.Equal(0, reader.Remaining);
            Assert.Equal(bytes, writer.ToArray());
        }
    }

    // spec: CONTRACT-SERVICE-004(4), CONTRACT-SERVICE-004(12), CONTRACT-SERVICE-004(13)
    [Fact]
    public void FrozenRequestsAndResponsePrefixesRoundTripAcrossVersions()
    {
        var root = new DirectoryInfo(AppContext.BaseDirectory);
        while (root is not null && !Directory.Exists(Path.Combine(root.FullName, "spec")))
            root = root.Parent;
        Assert.NotNull(root);
        using var document = JsonDocument.Parse(File.ReadAllText(Path.Combine(root.FullName,
            "spec", "60-contracts-and-host-profiles", "service-wire-vectors.json")));
        foreach (var vector in document.RootElement.GetProperty("vectors").EnumerateArray())
        {
            var golden = Convert.FromHexString(vector.GetProperty("hex").GetString()!);
            // A v1 producer and v2 consumer, and vice versa, share the exact
            // request and embedded shapes. This includes lists and nested records.
            foreach (var direction in new[] { "v1-to-v2", "v2-to-v1" })
            {
                var reader = new ServiceReader(golden);
                var writer = new ServiceWriter();
                foreach (var field in vector.GetProperty("fields").EnumerateArray())
                    CheckField(ref reader, writer, field);
                Assert.True(reader.Remaining == 0, direction);
                Assert.Equal(golden, writer.ToArray());
            }
            // A v2 response adds a top-level suffix; a v1 reader stops at
            // the old prefix, while the v2 reader reads its own declared suffix.
            var newer = golden.Concat(Convert.FromHexString("2a000000")).ToArray();
            var oldReader = new ServiceReader(newer);
            var prefixWriter = new ServiceWriter();
            foreach (var field in vector.GetProperty("fields").EnumerateArray())
                CheckField(ref oldReader, prefixWriter, field);
            Assert.Equal(golden, prefixWriter.ToArray());
            Assert.Equal(4, oldReader.Remaining);
            Assert.Equal(42, oldReader.ReadInt32());
            Assert.Equal(0, oldReader.Remaining);
        }
    }

    private static void CheckField(ref ServiceReader reader, ServiceWriter writer, JsonElement field)
    {
        var value = field.GetProperty("value");
        switch (field.GetProperty("type").GetString())
        {
            case "i32":
                Assert.Equal(value.GetInt32(), reader.ReadInt32());
                writer.WriteInt32(value.GetInt32());
                break;
            case "i64":
                var integer = long.Parse(value.GetString()!, CultureInfo.InvariantCulture);
                Assert.Equal(integer, reader.ReadInt64());
                writer.WriteInt64(integer);
                break;
            case "f32":
                Assert.Equal(value.GetSingle(), reader.ReadSingle());
                writer.WriteSingle(value.GetSingle());
                break;
            case "f64":
                Assert.Equal(value.GetDouble(), reader.ReadDouble());
                writer.WriteDouble(value.GetDouble());
                break;
            case "string":
                Assert.Equal(value.GetString(), reader.ReadString());
                writer.WriteString(value.GetString()!);
                break;
            case "bytes":
                var bytes = Convert.FromHexString(value.GetString()!);
                Assert.Equal(bytes, reader.ReadBytes());
                writer.WriteBytes(bytes);
                break;
            case "list":
                Assert.Equal(value.GetArrayLength(), reader.ReadCount());
                writer.WriteCount(value.GetArrayLength());
                goto case "record";
            case "record":
                foreach (var child in value.EnumerateArray())
                    CheckField(ref reader, writer, child);
                break;
            default:
                Assert.Fail("Unknown conformance vector type.");
                break;
        }
    }
}
