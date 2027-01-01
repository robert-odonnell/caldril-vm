namespace Caldril.Hosting;

/// <summary>
/// One cell as the Host ABI passes it (<c>rill_value</c>): a non-null scalar's bits, or a
/// reference in the low 32 bits, 0 being null.
/// </summary>
/// <remarks>
/// A reference is an opaque identity, valid only for the native call that received or made
/// it: keep a host id, never the cell (CONTRACT-HOST-008(6)). Use the
/// <see cref="RillNativeCall"/> verbs to read what it refers to.
/// </remarks>
/// <param name="Cell">The raw 64-bit cell.</param>
public readonly record struct RillValue(ulong Cell)
{
    /// <summary>The null reference.</summary>
    public static RillValue Null => default;

    /// <summary>Whether this is the null reference.</summary>
    public bool IsNull => Cell == 0;

    /// <summary>A <c>bool</c>: 0 or 1.</summary>
    public static RillValue FromBoolean(bool value) => new(value ? 1ul : 0ul);

    /// <summary>An <c>i32</c> in the low half.</summary>
    public static RillValue FromInt32(int value) => new((uint)value);

    /// <summary>An <c>i64</c>, the whole cell.</summary>
    public static RillValue FromInt64(long value) => new((ulong)value);

    /// <summary>An <c>f32</c>, as its IEEE 754 bits in the low half.</summary>
    public static RillValue FromSingle(float value) => new(BitConverter.SingleToUInt32Bits(value));

    /// <summary>An <c>f64</c> (a TypeScript <c>number</c>), as its IEEE 754 bits.</summary>
    public static RillValue FromDouble(double value) => new(BitConverter.DoubleToUInt64Bits(value));

    /// <summary>The cell as a <c>bool</c>.</summary>
    public bool AsBoolean() => (Cell & 1) != 0;

    /// <summary>The cell's low half as an <c>i32</c>.</summary>
    public int AsInt32() => unchecked((int)(uint)Cell);

    /// <summary>The cell as an <c>i64</c>.</summary>
    public long AsInt64() => unchecked((long)Cell);

    /// <summary>The cell's low half as an <c>f32</c>.</summary>
    public float AsSingle() => BitConverter.UInt32BitsToSingle((uint)Cell);

    /// <summary>The cell as an <c>f64</c>.</summary>
    public double AsDouble() => BitConverter.UInt64BitsToDouble(Cell);
}

/// <summary>
/// A type witness (<c>rill_type</c>): a machine-wide number for one type as the program
/// declared it, valid from the bind until the machine is disposed. 0 is no type.
/// </summary>
/// <param name="Id">The witness number.</param>
// spec: CONTRACT-NATIVES-003(1)
public readonly record struct RillType(uint Id)
{
    /// <summary>No type.</summary>
    public static RillType None => default;
}

/// <summary>What kind of type a witness is (<c>rill_type_kind</c>).</summary>
#pragma warning disable CA1720 // The names are the ABI's kinds, which include primitive type names.
public enum RillTypeKind
{
    /// <summary>No type.</summary>
    None = 0,
    /// <summary><c>void</c>.</summary>
    Void,
    /// <summary><c>bool</c>.</summary>
    Bool,
    /// <summary><c>i32</c>.</summary>
    I32,
    /// <summary><c>u8</c>.</summary>
    U8,
    /// <summary><c>i64</c>.</summary>
    I64,
    /// <summary><c>f32</c>.</summary>
    F32,
    /// <summary><c>f64</c>.</summary>
    F64,
    /// <summary><c>string</c>.</summary>
    String,
    /// <summary>An array; its one item is the element type.</summary>
    Array,
    /// <summary>A record; its items are its fields.</summary>
    Record,
    /// <summary>A class; its items are its fields, inherited ones first.</summary>
    Class,
    /// <summary>A union; its items are its members.</summary>
    Union,
    /// <summary>A string choice; its choices are its texts.</summary>
    Choice,
    /// <summary>A native interface.</summary>
    Native,
    /// <summary>A tuple; its items are its elements.</summary>
    Tuple,
    /// <summary><c>object</c>.</summary>
    Object,
    /// <summary>Any other type.</summary>
    Other,
    /// <summary><c>Std.Map&lt;K, V&gt;</c>; its items are K and V.</summary>
    Map,
}
#pragma warning restore CA1720
