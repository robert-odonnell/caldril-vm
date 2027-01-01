using Caldril.Hosting;

namespace Caldril.Hosting.Tests;

// The .NET side of the wire format (CONTRACT-SERVICE-004). The C++ host codec
// and the Std one are tested where they live; this covers the third
// implementation, which a .NET service's requests and responses pass through.
public sealed class ServiceWireTests
{
    // spec: SERVICE-IO-004(2)
    [Fact]
    public async Task MalformedOpenRequestReturnsBadRequest()
    {
        var dispatcher = new Services.FileSystemServiceDispatcher(new Services.FileSystemServiceStub());
        var answer = await dispatcher.InvokeAsync(1, [0, 0, 0, 0, 4, 0, 0, 0], CancellationToken.None);

        Assert.Equal(Services.FileSystemServiceErrors.BadRequest, answer.Code);
    }

    private sealed class FailingFileSystem : Services.FileSystemServiceStub
    {
        public override ValueTask<int> OpenAsync(int mode, string path, CancellationToken cancellationToken) =>
            throw new ServiceRequestFormatException("failure inside the host implementation");
    }

    [Fact]
    public async Task HostImplementationFailuresKeepTheUnhandledCode()
    {
        var dispatcher = new Services.FileSystemServiceDispatcher(new FailingFileSystem());
        var answer = await dispatcher.InvokeAsync(1, new byte[8], CancellationToken.None);
        Assert.Equal(Services.FileSystemServiceErrors.Unhandled, answer.Code);
    }

    // spec: CONTRACT-SERVICE-004(2), CONTRACT-SERVICE-004(3)
    [Fact]
    public void EveryFieldTypeRoundTrips()
    {
        var writer = new ServiceWriter();
        writer.WriteInt32(-42);
        writer.WriteString("héllo");
        writer.WriteInt64(long.MinValue);
        writer.WriteBytes([1, 2, 3]);
        writer.WriteSingle(1.5f);
        writer.WriteDouble(-0.25d);
        writer.WriteString(string.Empty);
        writer.WriteInt32(7);

        var reader = new ServiceReader(writer.ToArray());

        Assert.Equal(-42, reader.ReadInt32());
        Assert.Equal("héllo", reader.ReadString());
        Assert.Equal(long.MinValue, reader.ReadInt64());
        Assert.Equal([1, 2, 3], reader.ReadBytes());
        Assert.Equal(1.5f, reader.ReadSingle());
        Assert.Equal(-0.25d, reader.ReadDouble());
        Assert.Equal(string.Empty, reader.ReadString());
        Assert.Equal(7, reader.ReadInt32());
        Assert.Equal(0, reader.Remaining);
    }

    // spec: CONTRACT-SERVICE-004(3)
    [Fact]
    public void AStringWithHalfASurrogatePairFailsAndIsNamed()
    {
        // Not theory data: the test runner replaces half of a pair in it.
        foreach (var (text, named) in new[]
                 {
                     ("odd\uD800.txt", "odd\\uD800.txt"), ("\uDC00", "\\uDC00"),
                     ("\uDE00\uD83D", "\\uDE00\\uD83D"), ("😀 \uD83D", "😀 \\uD83D"),
                 })
        {
            var writer = new ServiceWriter();
            writer.WriteString("before 😀");
            var written = writer.ToArray();

            var failure = Assert.Throws<ArgumentException>(() => writer.WriteString(text));

            Assert.Contains($"\"{named}\"", failure.Message);
            Assert.Equal(written, writer.ToArray());
        }
    }

    private sealed class OddArguments : Services.ArgsServiceStub
    {
        public override ValueTask<string> GetAsync(int index, CancellationToken cancellationToken) => new("odd\uD800.txt");
    }

    [Fact]
    public async Task AResponseWithHalfASurrogatePairAnswersAnError()
    {
        var answer = await new Services.ArgsServiceDispatcher(new OddArguments()).InvokeAsync(2, new byte[4], CancellationToken.None);
        Assert.Equal(ServiceErrors.Unhandled, answer.Code);
        Assert.Empty(answer.Bytes);
    }

    // A variable field carries its own length, so it need not come last and a
    // fixed field after one still decodes.
    // spec: CONTRACT-SERVICE-004(3)
    [Fact]
    public void AVariableFieldNeedNotComeLast()
    {
        var writer = new ServiceWriter();
        writer.WriteInt32(1);
        writer.WriteString("path");
        writer.WriteInt32(2);

        var reader = new ServiceReader(writer.ToArray());

        Assert.Equal(1, reader.ReadInt32());
        Assert.Equal("path", reader.ReadString());
        Assert.Equal(2, reader.ReadInt32());
    }

    // An older client reads the response fields it knows and ignores a newer
    // service's appended fields. A newer client binding to an older service
    // traps ServiceContractMismatch at bind (CONTRACT-SERVICE-004(11)).
    // spec: CONTRACT-SERVICE-004(4)
    [Fact]
    public void TrailingBytesAreIgnored()
    {
        var writer = new ServiceWriter();
        writer.WriteString("known");
        writer.WriteInt32(99);

        var reader = new ServiceReader(writer.ToArray());

        Assert.Equal("known", reader.ReadString());
        Assert.Equal(4, reader.Remaining);
    }

    // spec: CONTRACT-SERVICE-004(2)
    [Fact]
    public void AMessageThatEndsInsideAFieldIsRejected()
    {
        var writer = new ServiceWriter();
        writer.WriteInt32(1);
        var truncated = writer.ToArray()[..2];

        var reader = new ServiceReader(truncated);

        Assert.Throws<ServiceRequestFormatException>(() => reader.ReadInt32());
    }

    // A length near uint.MaxValue must not wrap the cursor into a plausible
    // offset; it is simply a message that ends inside a field.
    // spec: CONTRACT-SERVICE-004(3)
    [Fact]
    public void ALengthPastTheEndIsRejected()
    {
        var reader = new ServiceReader([0xFF, 0xFF, 0xFF, 0xFF, 1, 2, 3]);

        Assert.Throws<ServiceRequestFormatException>(() => reader.ReadString());
    }

    // A record is its fields inline and a list is a count then its elements,
    // so a list of two points is four bytes and then four doubles - no tags, no
    // lengths, nothing between the elements.
    // spec: CONTRACT-SERVICE-004(13)
    [Fact]
    public void AListIsACountAndThenItsElementsInline()
    {
        var writer = new ServiceWriter();
        writer.WriteCount(2);
        writer.WriteDouble(1);
        writer.WriteDouble(2);
        writer.WriteDouble(3);
        writer.WriteDouble(4);
        var message = writer.ToArray();

        Assert.Equal(4 + (4 * 8), message.Length);
        Assert.Equal<byte[]>([2, 0, 0, 0], message[..4]);

        var reader = new ServiceReader(message);
        Assert.Equal(2, reader.ReadCount());
        Assert.Equal(1, reader.ReadDouble());
        Assert.Equal(2, reader.ReadDouble());
        Assert.Equal(3, reader.ReadDouble());
        Assert.Equal(4, reader.ReadDouble());
        Assert.Equal(0, reader.Remaining);
    }

    // An element count is read before anything is built from it, so a message
    // cannot ask a host to allocate more than it could possibly contain.
    // spec: CONTRACT-SERVICE-004(13)
    [Fact]
    public void ACountLargerThanTheMessageIsRejected()
    {
        var reader = new ServiceReader([0xFF, 0xFF, 0xFF, 0x7F, 1, 2, 3, 4]);

        Assert.Throws<ServiceRequestFormatException>(() => reader.ReadCount());
    }
}
