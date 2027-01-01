using System.Buffers.Binary;
using System.Globalization;
using System.Text;

namespace Caldril.Hosting;

/// <summary>Reads a world-service message field by field (CONTRACT-SERVICE-004).</summary>
/// <remarks>
/// Fields appear in contract order and are read in sequence: an i32 is four
/// little-endian bytes and an i64 eight, an f32 and f64 their IEEE 754 bit
/// patterns, and a string or bytes field a four-byte length followed by that
/// many bytes. A record field is its own fields in declaration order, inline,
/// with no tag and no length of its own - the rule the message follows, one
/// level down - and a list field is a four-byte element count and then that
/// many encoded elements. A reader stops after the fields its own contract
/// declares and ignores whatever follows. Compatible evolution freezes request
/// and embedded record shapes and only appends top-level response suffixes;
/// an older client may bind to a newer service, never the reverse.
///
/// A request comes from a program that may be wrong about its own contract, so
/// every read is checked: running past the end throws
/// <see cref="ServiceRequestFormatException"/>, which a generated dispatcher
/// maps to BadRequest when the contract declares that error (SERVICE-IO-004).
/// </remarks>
public struct ServiceReader
{
    private static readonly UTF8Encoding Utf8 = new(false, true);
    private readonly byte[] message;
    private int cursor;

    public ServiceReader(byte[] message)
    {
        this.message = message ?? throw new ArgumentNullException(nameof(message));
        cursor = 0;
    }

    /// <summary>Bytes after the fields read so far. A decoder ignores them.</summary>
    public readonly int Remaining => message.Length - cursor;

    public int ReadInt32() => BinaryPrimitives.ReadInt32LittleEndian(Take(4));

    internal byte ReadByte() => Take(1)[0];

    public long ReadInt64() => BinaryPrimitives.ReadInt64LittleEndian(Take(8));

    public float ReadSingle() => BitConverter.Int32BitsToSingle(ReadInt32());

    public double ReadDouble() => BitConverter.Int64BitsToDouble(ReadInt64());

    public byte[] ReadBytes() => Variable().ToArray();

    /// <summary>The element count a list field begins with.</summary>
    /// <remarks>
    /// Checked against what is left of the message before anything is built
    /// from it. Every encoded element is at least four bytes, so a count past
    /// the remaining length cannot be honest, and refusing it here is what
    /// stops a four-byte field asking a host to allocate four billion
    /// elements.
    /// </remarks>
    public int ReadCount()
    {
        var count = BinaryPrimitives.ReadUInt32LittleEndian(Take(4));
        if (count > (long)Remaining)
            throw new ServiceRequestFormatException("a list declares more elements than the message can hold");
        return (int)count;
    }

    public string ReadString()
    {
        // CONTRACT-SERVICE-004(3): malformed UTF-8 is a malformed field.
        try { return Utf8.GetString(Variable()); }
        catch (DecoderFallbackException)
        {
            throw new ServiceRequestFormatException("a string field is not valid UTF-8");
        }
    }

    private ReadOnlySpan<byte> Variable()
    {
        var length = BinaryPrimitives.ReadUInt32LittleEndian(Take(4));
        // Compared as a long so a length near uint.MaxValue cannot wrap the
        // cursor into a plausible-looking offset.
        if (length > (long)Remaining)
            throw new ServiceRequestFormatException("a field's length runs past the end of the message");
        return Take((int)length);
    }

    private ReadOnlySpan<byte> Take(int count)
    {
        if (Remaining < count)
            throw new ServiceRequestFormatException("the message ends inside a field");
        var span = message.AsSpan(cursor, count);
        cursor += count;
        return span;
    }
}

/// <summary>Builds a world-service message field by field (CONTRACT-SERVICE-004).</summary>
public sealed class ServiceWriter
{
    private static readonly UTF8Encoding Utf8 = new(false, true);
    private readonly List<byte> message = [];

    internal int Length => message.Count;
    internal void WriteByte(byte value) => message.Add(value);

    public void WriteInt32(int value)
    {
        Span<byte> bytes = stackalloc byte[4];
        BinaryPrimitives.WriteInt32LittleEndian(bytes, value);
        message.AddRange(bytes);
    }

    public void WriteInt64(long value)
    {
        Span<byte> bytes = stackalloc byte[8];
        BinaryPrimitives.WriteInt64LittleEndian(bytes, value);
        message.AddRange(bytes);
    }

    public void WriteSingle(float value) => WriteInt32(BitConverter.SingleToInt32Bits(value));

    public void WriteDouble(double value) => WriteInt64(BitConverter.DoubleToInt64Bits(value));

    /// <summary>Writes the element count a list field begins with.</summary>
    public void WriteCount(int count)
    {
        ArgumentOutOfRangeException.ThrowIfNegative(count);
        WriteInt32(count);
    }

    public void WriteBytes(byte[] value)
    {
        ArgumentNullException.ThrowIfNull(value);
        WriteInt32(value.Length);
        message.AddRange(value);
    }

    /// <summary>Writes a string field.</summary>
    /// <exception cref="ArgumentException">
    /// The text has half of a surrogate pair, as a Windows file name can. No string field can hold
    /// it (CONTRACT-SERVICE-004(3)), so the call fails and does not send another text.
    /// </exception>
    public void WriteString(string value)
    {
        ArgumentNullException.ThrowIfNull(value);
        byte[] bytes;
        try
        {
            bytes = Utf8.GetBytes(value);
        }
        catch (EncoderFallbackException)
        {
            throw new ArgumentException($"the service gave the string \"{Escaped(value)}\", which has half of a surrogate pair and which a string field cannot hold", nameof(value));
        }
        WriteBytes(bytes);
    }

    // The text with each half of a pair written as \uXXXX, so that a log shows which text it was.
    private static string Escaped(string value)
    {
        var text = new StringBuilder(value.Length);
        for (var index = 0; index < value.Length; index++)
        {
            if (!char.IsSurrogate(value[index]))
                text.Append(value[index]);
            else if (char.IsSurrogatePair(value, index))
                text.Append(value[index++]).Append(value[index]);
            else
                text.Append(CultureInfo.InvariantCulture, $"\\u{(int)value[index]:X4}");
        }
        return text.ToString();
    }

    public byte[] ToArray() => [.. message];
}
