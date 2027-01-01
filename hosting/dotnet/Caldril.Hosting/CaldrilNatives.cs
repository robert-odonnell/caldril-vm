using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Text;

namespace Caldril.Hosting;

/// <summary>A native method or factory, called in the calling isolate's execution context.</summary>
/// <remarks>
/// Return with <see cref="RillNativeCall.Return(RillValue)"/> or
/// <see cref="RillNativeCall.ReturnStringArray"/>. Throw
/// <see cref="RillNativeException"/> to fail the call, which traps <c>NativeFailed</c> with its
/// message. Any other exception fails the call too, with a message naming only its type, so the
/// host's own exception text never reaches the program or its trap report.
/// </remarks>
public delegate void RillNativeMethod(RillNativeCall call);

/// <summary>A native call's failure, which traps <c>NativeFailed</c> with this message.</summary>
public sealed class RillNativeException : Exception
{
    /// <summary>Fails the native call with <paramref name="message"/>.</summary>
    public RillNativeException(string message) : base(message) { }
}

/// <summary>
/// A library of native interfaces the host implements (CONTRACT-HOST-NATIVES): a name, a
/// version, a rights domain of at most 32 named rights, and its interfaces.
/// </summary>
/// <remarks>
/// The program declares what it calls (<c>native("name", version = 1, grants = [...])</c>), and
/// <see cref="RillMachine.SelectEntry"/> binds every native it names, and checks every right it
/// needs, before anything runs; anything missing refuses the program (VM-NATIVE-001).
/// Methods, factories and finalizers must be safe for concurrent use by isolates,
/// including isolates sharing a machine and its userdata.
/// </remarks>
public sealed class RillNativeLibrary
{
    private readonly List<RillNativeInterface> interfaces = [];

    /// <summary>Declares a library.</summary>
    /// <param name="name">The name the program's declarations use, e.g. <c>example.policy</c>.</param>
    /// <param name="version">Must equal the declaration's version.</param>
    /// <param name="rights">The rights domain; right <c>i</c> is bit <c>i</c>.</param>
    public RillNativeLibrary(string name, uint version, params string[] rights)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(name);
        ArgumentNullException.ThrowIfNull(rights);
        if (rights.Length > 32)
            throw new ArgumentOutOfRangeException(nameof(rights), "a library has at most 32 rights");
        Name = name;
        Version = version;
        Rights = [.. rights];
    }

    /// <summary>The library's name.</summary>
    public string Name { get; }

    /// <summary>The library's version.</summary>
    public uint Version { get; }

    /// <summary>The rights domain, right <c>i</c> being bit <c>i</c>.</summary>
    public IReadOnlyList<string> Rights { get; }

    /// <summary>The interfaces offered.</summary>
    public IReadOnlyList<RillNativeInterface> Interfaces => interfaces;

    /// <summary>
    /// Runs once after the program is bound, before anything runs: resolve the witnesses the
    /// host needs from <see cref="RillProgramTypes"/>, and return text to refuse the program,
    /// or null to accept it.
    /// </summary>
    public Func<RillProgramTypes, string?>? Bind { get; set; }

    /// <summary>
    /// The host ID of an object freed by its owning isolate's collector or heap teardown.
    /// Runs once per object, including retained root results released by Dispose.
    /// </summary>
    public Action<ulong>? Finalize { get; set; }

    /// <summary>Creates the instance for a granted isolate. Throw to refuse startup.</summary>
    public Func<uint, object?>? IsolateOpen { get; set; }

    /// <summary>Closes a successfully opened instance after all of its objects are finalized.</summary>
    public Action<uint, object?>? IsolateClose { get; set; }

    /// <summary>Finalizes an object with its isolate's instance, superseding <see cref="Finalize"/>.</summary>
    public Action<object?, ulong>? IsolateFinalize { get; set; }

    /// <summary>The bit mask of the named rights.</summary>
    public uint RightsMask(params string[] names)
    {
        ArgumentNullException.ThrowIfNull(names);
        var mask = 0u;
        foreach (var name in names)
        {
            var index = Rights.ToList().IndexOf(name);
            if (index < 0)
                throw new ArgumentException($"'{name}' is not a right of {Name}", nameof(names));
            mask |= 1u << index;
        }
        return mask;
    }

    /// <summary>Offers a native interface, with its factory (<c>create&lt;T&gt;()</c>) when given.</summary>
    /// <param name="name">The interface's name as declared.</param>
    /// <param name="requiredRights">Rights every method and the factory need.</param>
    /// <param name="create">The factory, or null for none.</param>
    public RillNativeInterface Interface(string name, uint requiredRights = 0, RillNativeMethod? create = null)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(name);
        var offered = new RillNativeInterface(name, requiredRights, create);
        interfaces.Add(offered);
        return offered;
    }
}

/// <summary>One native interface of a <see cref="RillNativeLibrary"/>.</summary>
public sealed class RillNativeInterface
{
    private readonly List<(string Symbol, string? Slots, uint Rights, RillNativeMethod Call)> methods = [];

    internal RillNativeInterface(string name, uint requiredRights, RillNativeMethod? create)
    {
        Name = name;
        RequiredRights = requiredRights;
        Create = create;
    }

    /// <summary>The interface's name.</summary>
    public string Name { get; }

    /// <summary>Rights every method and the factory need.</summary>
    public uint RequiredRights { get; }

    /// <summary>The factory, or null.</summary>
    public RillNativeMethod? Create { get; }

    internal IReadOnlyList<(string Symbol, string? Slots, uint Rights, RillNativeMethod Call)> Methods => methods;

    /// <summary>Implements a method.</summary>
    /// <param name="symbol"><c>Interface.Method</c>, or the declaration's <c>native(name = ...)</c>.</param>
    /// <param name="call">The implementation.</param>
    /// <param name="slots">
    /// The slot kinds, <c>"&lt;return&gt;:&lt;parameters&gt;"</c> with the receiver, e.g. <c>"i:oo"</c>
    /// (v void, z bool, i i32, b u8, l i64, f f32, d f64, s string, a array, o any other
    /// reference, S a non-null string array result); null accepts any.
    /// </param>
    /// <param name="requiredRights">Rights this method needs beyond the interface's.</param>
    public RillNativeInterface Method(string symbol, RillNativeMethod call, string? slots = null, uint requiredRights = 0)
    {
        ArgumentException.ThrowIfNullOrWhiteSpace(symbol);
        ArgumentNullException.ThrowIfNull(call);
        methods.Add((symbol, slots, requiredRights, call));
        return this;
    }
}

/// <summary>
/// The program's type witnesses and native bindings, readable from a library's
/// <see cref="RillNativeLibrary.Bind"/> callback and, once an entry is selected, from
/// <see cref="RillMachine.Types"/>.
/// </summary>
// spec: CONTRACT-NATIVES-002(3), CONTRACT-NATIVES-003(2)
public sealed class RillProgramTypes
{
    private readonly IntPtr machine;

    internal RillProgramTypes(IntPtr machine) => this.machine = machine;

    /// <summary>One past the largest witness; witnesses are 1 to Count - 1.</summary>
    public uint Count => NativeMethods.rill_native_type_count(machine);

    /// <summary>The witness's kind.</summary>
    public RillTypeKind Kind(RillType type) => (RillTypeKind)NativeMethods.rill_native_type_kind(machine, type.Id);

    /// <summary>Whether the witness is nullable.</summary>
    public bool IsNullable(RillType type) => NativeMethods.rill_native_type_nullable(machine, type.Id) != 0;

    /// <summary>A record's, class's, native interface's or map's name; empty otherwise.</summary>
    public string Name(RillType type) => Utf8(NativeMethods.rill_native_type_name(machine, type.Id));

    /// <summary>A record's or class's fields, a union's members, a tuple's elements, a map's K and V, an array's element.</summary>
    public IReadOnlyList<RillType> Items(RillType type)
    {
        var count = (int)NativeMethods.rill_native_type_items(machine, type.Id);
        var items = new RillType[count];
        for (var index = 0; index < count; ++index)
            items[index] = new RillType(NativeMethods.rill_native_type_item(machine, type.Id, (nuint)index));
        return items;
    }

    /// <summary>A record's or class's field name, by the index <see cref="Items"/> uses; null when there is none.</summary>
    public string? FieldName(RillType type, int index)
    {
        var name = NativeMethods.rill_native_type_field(machine, type.Id, (nuint)index);
        return name == IntPtr.Zero ? null : Utf8(name);
    }

    /// <summary>A string choice's texts.</summary>
    public IReadOnlyList<string> Choices(RillType type)
    {
        var count = (int)NativeMethods.rill_native_type_choices(machine, type.Id);
        var choices = new string[count];
        for (var index = 0; index < count; ++index)
            choices[index] = Utf8(NativeMethods.rill_native_type_choice(machine, type.Id, (nuint)index));
        return choices;
    }

    /// <summary>
    /// The first witness of the given kind and name, e.g. a record the host builds; None when
    /// the program has none.
    /// </summary>
    public RillType Find(RillTypeKind kind, string name)
    {
        ArgumentNullException.ThrowIfNull(name);
        for (var id = 1u; id < Count; ++id)
        {
            var type = new RillType(id);
            if (Kind(type) == kind && Name(type) == name)
                return type;
        }
        return RillType.None;
    }

    /// <summary>Every native the program names, bound.</summary>
    public IReadOnlyList<RillNativeBinding> Bindings
    {
        get
        {
            var count = (int)NativeMethods.rill_native_binding_count(machine);
            var bindings = new RillNativeBinding[count];
            for (var index = 0; index < count; ++index)
            {
                var binding = new RillNativeBindingNative { StructSize = (uint)Unsafe.SizeOf<RillNativeBindingNative>() };
                if (NativeMethods.rill_native_binding_get(machine, (nuint)index, ref binding) != NativeMethods.Ok)
                    throw new RillException($"rill_native_binding_get failed for binding {index}");
                var arguments = new RillType[binding.Arity];
                for (var argument = 0; argument < arguments.Length; ++argument)
                    arguments[argument] = new RillType(NativeMethods.rill_native_binding_arg(machine, (nuint)index, (nuint)argument));
                bindings[index] = new RillNativeBinding(
                    binding.Library, Utf8(binding.InterfaceName), Utf8(binding.Symbol),
                    (binding.Flags & 1) != 0, (binding.Flags & 2) != 0, arguments, new RillType(binding.Result));
            }
            return bindings;
        }
    }

    internal static string Utf8(IntPtr text) => text == IntPtr.Zero ? string.Empty : Marshal.PtrToStringUTF8(text) ?? string.Empty;
}

/// <summary>One native the program names, as the machine bound it.</summary>
/// <param name="Library">The library's index, the order of registration.</param>
/// <param name="InterfaceName">The interface's name.</param>
/// <param name="Symbol">The method's symbol; empty for a factory.</param>
/// <param name="IsFactory">A <c>create&lt;T&gt;()</c>: no symbol, no receiver.</param>
/// <param name="IsStatic">A static native: no receiver.</param>
/// <param name="Arguments">Argument witnesses, a method's receiver first.</param>
/// <param name="Result">The result's witness.</param>
public sealed record RillNativeBinding(
    uint Library, string InterfaceName, string Symbol, bool IsFactory, bool IsStatic,
    IReadOnlyList<RillType> Arguments, RillType Result);

/// <summary>
/// One native call, valid only while its method runs: its arguments, its result, and the
/// verbs that read and build the program's values.
/// </summary>
/// <remarks>
/// Cells are borrowed for the call and no collection runs inside it. Every verb that fails
/// throws <see cref="RillNativeException"/>, which fails the call.
/// </remarks>
public sealed class RillNativeCall
{
    private static readonly UTF8Encoding StrictUtf8 = new(false, true);
    private ulong call;

    internal RillNativeCall(ulong call) => this.call = call;

    /// <summary>The current machine's state for this native library, if supplied by the host.</summary>
    public object? State { get; internal set; }

    internal void End() => call = 0;

    private ulong Handle => call != 0
        ? call
        : throw new InvalidOperationException("a native call is valid only while its method runs");

    /// <summary>The calling isolate's ID within the machine's execution. The root's ID is 1.</summary>
    public uint IsolateId
    {
        get
        {
            var handle = Handle;
            if (!RillRuntime.SupportsNativeIsolates)
                throw new NotSupportedException("The Host ABI lacks the native-isolates feature.");
            return NativeMethods.rill_native_call_isolate(handle);
        }
    }

    /// <summary>The calling isolate's instance of the library, if supplied at isolate startup.</summary>
    public object? Instance
    {
        get
        {
            var handle = Handle;
            if (!RillRuntime.SupportsNativeIsolates)
                throw new NotSupportedException("The Host ABI lacks the native-isolates feature.");
            return NativeRegistration.InstanceTarget(NativeMethods.rill_native_call_instance(handle));
        }
    }

    /// <summary>The program's type witnesses.</summary>
    public RillProgramTypes Types => new(NativeMethods.rill_native_call_machine(Handle));

    /// <summary>The binding this call is (<see cref="RillProgramTypes.Bindings"/>).</summary>
    public int Binding => (int)NativeMethods.rill_native_call_binding(Handle);

    /// <summary>The number of arguments, a method's receiver included.</summary>
    public int ArgumentCount => (int)NativeMethods.rill_native_arg_count(Handle);

    /// <summary>An argument; 0 is a method's receiver.</summary>
    public RillValue Argument(int index) => new(NativeMethods.rill_native_arg(Handle, (nuint)index));

    /// <summary>An argument's declared witness.</summary>
    public RillType ArgumentType(int index) => new(NativeMethods.rill_native_arg_type(Handle, (nuint)index));

    /// <summary>The result's declared witness.</summary>
    public RillType ResultType => new(NativeMethods.rill_native_result_type(Handle));

    /// <summary>Sets the call's result.</summary>
    public void Return(RillValue value) => NativeMethods.rill_native_return(Handle, value.Cell);

    /// <summary>Copies strings into the guest heap and sets an <c>S</c> result.</summary>
    /// <remarks>Requires the Host ABI <c>native-string-array</c> feature.</remarks>
    // spec: CONTRACT-NATIVES-008(2)
    public unsafe void ReturnStringArray(ReadOnlySpan<string> values)
    {
        var handle = Handle;
        if (NativeMethods.rill_has_feature("native-string-array") == 0)
            throw new RillNativeException("the Host ABI lacks the native-string-array feature");

        var lengths = new nuint[values.Length];
        var byteCount = 0;
        for (var i = 0; i < values.Length; i++)
        {
            var length = StrictUtf8.GetByteCount(values[i]);
            lengths[i] = (nuint)length;
            byteCount = checked(byteCount + length);
        }

        var bytes = new byte[byteCount];
        var offset = 0;
        for (var i = 0; i < values.Length; i++)
            offset += StrictUtf8.GetBytes(values[i].AsSpan(), bytes.AsSpan(offset, (int)lengths[i]));

        fixed (byte* payload = bytes)
        fixed (nuint* sizes = lengths)
            Check(NativeMethods.rill_native_return_string_array(handle, payload, (nuint)byteCount,
                sizes, (nuint)lengths.Length), "native string array return");
    }

    /// <summary>A string's text, or null when the value is not a string.</summary>
    public string? ReadString(RillValue value)
    {
        var text = NativeMethods.rill_value_string(Handle, value.Cell, out var length);
        return text == IntPtr.Zero ? null : Marshal.PtrToStringUTF8(text, checked((int)length));
    }

    /// <summary>A box's payload.</summary>
    public RillValue Unbox(RillValue value) =>
        Check(NativeMethods.rill_value_unbox(Handle, value.Cell, out var payload), "unbox") ? new(payload) : default;

    /// <summary>An array's length.</summary>
    public int Length(RillValue array) =>
        Check(NativeMethods.rill_value_length(Handle, array.Cell, out var length), "length") ? checked((int)length) : 0;

    /// <summary>An array's element.</summary>
    public RillValue Element(RillValue array, int index) =>
        Check(NativeMethods.rill_value_element(Handle, array.Cell, (nuint)index, out var element), "element") ? new(element) : default;

    /// <summary>A record's or class instance's field, by its witness's field index.</summary>
    public RillValue Field(RillValue value, RillType type, int field) =>
        Check(NativeMethods.rill_value_field(Handle, value.Cell, type.Id, (nuint)field, out var result), "field") ? new(result) : default;

    /// <summary>Which member of a union witness the value is.</summary>
    public int Member(RillValue value, RillType unionType) =>
        Check(NativeMethods.rill_value_member(Handle, value.Cell, unionType.Id, out var member), "member") ? (int)member : 0;

    /// <summary>The exact witness of a record, class instance or host object; None when the program has none.</summary>
    public RillType TypeOf(RillValue value) => new(NativeMethods.rill_value_type(Handle, value.Cell));

    /// <summary>A host object's id.</summary>
    public ulong HostId(RillValue value) =>
        Check(NativeMethods.rill_value_host_id(Handle, value.Cell, out var id), "host id") ? id : 0;

    /// <summary>A <c>Std.Map</c>'s live entries, in insertion order.</summary>
    public IReadOnlyList<(RillValue Key, RillValue Value)> MapEntries(RillValue map, RillType mapType)
    {
        Check(NativeMethods.rill_value_map_length(Handle, map.Cell, mapType.Id, out var length), "map length");
        var entries = new (RillValue, RillValue)[checked((int)length)];
        for (var index = 0; index < entries.Length; ++index)
        {
            Check(NativeMethods.rill_value_map_entry(Handle, map.Cell, mapType.Id, (nuint)index, out var key, out var value), "map entry");
            entries[index] = (new RillValue(key), new RillValue(value));
        }
        return entries;
    }

    /// <summary>A new string. Text with half of a surrogate pair fails the call: a Caldril string cannot hold it.</summary>
    public RillValue NewString(string text)
    {
        ArgumentNullException.ThrowIfNull(text);
        byte[] bytes;
        try
        {
            bytes = StrictUtf8.GetBytes(text);
        }
        catch (EncoderFallbackException)
        {
            throw new RillNativeException("the host gave a string with half of a surrogate pair, which a Caldril string cannot hold");
        }
        Check(NativeMethods.rill_new_string(Handle, bytes, (nuint)bytes.Length, out var value), "new string");
        return new(value);
    }

    /// <summary>A new array of an array witness, its elements zero.</summary>
    public RillValue NewArray(RillType arrayType, int length)
    {
        Check(NativeMethods.rill_new_array(Handle, arrayType.Id, (nuint)length, out var value), "new array");
        return new(value);
    }

    /// <summary>Sets an array's element.</summary>
    public void SetElement(RillValue array, int index, RillValue value) =>
        Check(NativeMethods.rill_array_set(Handle, array.Cell, (nuint)index, value.Cell), "array set");

    /// <summary>A new record, or a class instance with no constructor run, its fields zero.</summary>
    public RillValue NewRecord(RillType type)
    {
        Check(NativeMethods.rill_new_record(Handle, type.Id, out var value), "new record");
        return new(value);
    }

    /// <summary>Sets a new record's field, by its witness's field index.</summary>
    public void SetField(RillValue record, RillType type, int field, RillValue value) =>
        Check(NativeMethods.rill_record_set(Handle, record.Cell, type.Id, (nuint)field, value.Cell), "record set");

    /// <summary>A box of a scalar witness, for a nullable scalar.</summary>
    public RillValue Box(RillType scalarType, RillValue payload)
    {
        Check(NativeMethods.rill_box(Handle, scalarType.Id, payload.Cell, out var value), "box");
        return new(value);
    }

    /// <summary>An empty <c>Std.Map</c> of a map witness.</summary>
    public RillValue NewMap(RillType mapType)
    {
        Check(NativeMethods.rill_new_map(Handle, mapType.Id, out var value), "new map");
        return new(value);
    }

    /// <summary>Appends an entry to a map; keys must be distinct.</summary>
    public void MapAdd(RillValue map, RillType mapType, RillValue key, RillValue value) =>
        Check(NativeMethods.rill_map_add(Handle, map.Cell, mapType.Id, key.Cell, value.Cell), "map add");

    /// <summary>A host object of a native interface witness, with the host's id.</summary>
    public RillValue NewHost(RillType nativeType, ulong hostId)
    {
        Check(NativeMethods.rill_new_host(Handle, nativeType.Id, hostId, out var value), "new host object");
        return new(value);
    }

    /// <summary>A host object owned by another registered library, by its index.</summary>
    public RillValue NewHostIn(RillType nativeType, uint library, ulong hostId)
    {
        Check(NativeMethods.rill_new_host_in_library(Handle, nativeType.Id, library, hostId, out var value), "new host object");
        return new(value);
    }

    private static bool Check(int status, string verb) =>
        status == 0 ? true : throw new RillNativeException($"{verb} failed");
}

// Registers a RillNativeLibrary with a machine and keeps what its callbacks reach
// alive until the machine is destroyed. The C ABI copies the library's names and
// tables at once and keeps only the userdata pointers, which are GCHandles here.
// No managed exception may leave a callback: one escaping an
// [UnmanagedCallersOnly] method ends the process.
internal sealed record NativeInvocation(NativeRegistration Registration, object? State);

internal sealed class NativeRegistration : IDisposable
{
    private readonly RillNativeLibrary library;
    private readonly List<GCHandle> handles = [];
    private GCHandle self;
    private IntPtr refusal;
    private Dictionary<(string Interface, string Symbol), RillNativeMethod>? preparedMethods;
    private readonly Dictionary<int, RillNativeMethod> boundMethods = [];
    private Func<RillProgramTypes, string?>? preparedBind;
    private Action<ulong>? preparedFinalize;
    private readonly Func<uint, object?>? isolateOpen;
    private readonly Action<uint, object?>? isolateClose;
    private readonly Action<object?, ulong>? isolateFinalize;

    internal NativeRegistration(RillNativeLibrary library)
    {
        this.library = library;
        isolateOpen = library.IsolateOpen;
        isolateClose = library.IsolateClose;
        isolateFinalize = library.IsolateFinalize;
        self = GCHandle.Alloc(this);
    }

    internal unsafe void Register(IntPtr machine, bool prepared = false)
    {
        var supportsInstances = RillRuntime.SupportsNativeIsolates;
        if (!supportsInstances && (isolateOpen is not null || isolateClose is not null || isolateFinalize is not null))
            throw new NotSupportedException("The Host ABI lacks the native-isolates feature.");
        if (prepared)
        {
            preparedMethods = [];
            preparedBind = library.Bind;
            preparedFinalize = library.Finalize;
        }
        var strings = new List<IntPtr>();
        IntPtr Text(string? text)
        {
            if (text is null)
                return IntPtr.Zero;
            var pointer = Marshal.StringToCoTaskMemUTF8(text);
            strings.Add(pointer);
            return pointer;
        }
        IntPtr Method(RillNativeMethod method)
        {
            var handle = GCHandle.Alloc(method);
            handles.Add(handle);
            return GCHandle.ToIntPtr(handle);
        }

        try
        {
            var call = (IntPtr)(delegate* unmanaged[Cdecl]<IntPtr, ulong, int>)&OnCall;
            var interfaces = new RillNativeInterfaceNative[library.Interfaces.Count];
            var tables = new RillNativeMethodNative[library.Interfaces.Count][];
            var pins = new List<GCHandle>();
            try
            {
                for (var index = 0; index < interfaces.Length; ++index)
                {
                    var offered = library.Interfaces[index];
                    if (preparedMethods is not null)
                    {
                        if (offered.Create is not null)
                            preparedMethods.TryAdd((offered.Name, string.Empty), offered.Create);
                        foreach (var method in offered.Methods)
                            preparedMethods.TryAdd((offered.Name, method.Symbol), method.Call);
                    }
                    tables[index] = [.. offered.Methods.Select(method => new RillNativeMethodNative
                    {
                        Symbol = Text(method.Symbol),
                        Slots = Text(method.Slots),
                        RequiredRights = method.Rights,
                        Call = call,
                        Userdata = Method(method.Call),
                    })];
                    var pinned = GCHandle.Alloc(tables[index], GCHandleType.Pinned);
                    pins.Add(pinned);
                    interfaces[index] = new RillNativeInterfaceNative
                    {
                        Name = Text(offered.Name),
                        RequiredRights = offered.RequiredRights,
                        Create = offered.Create is null ? IntPtr.Zero : call,
                        CreateUserdata = offered.Create is null ? IntPtr.Zero : Method(offered.Create),
                        Methods = pinned.AddrOfPinnedObject(),
                        MethodCount = (nuint)tables[index].Length,
                    };
                }
                var rights = library.Rights.Select(Text).ToArray();
                fixed (RillNativeInterfaceNative* interfaceTable = interfaces)
                fixed (IntPtr* rightTable = rights)
                {
                    var native = new RillNativeLibraryNative
                    {
                        StructSize = supportsInstances
                            ? (uint)Unsafe.SizeOf<RillNativeLibraryNative>()
                            : (uint)Marshal.OffsetOf<RillNativeLibraryNative>(nameof(RillNativeLibraryNative.IsolateOpen)),
                        Name = Text(library.Name),
                        Version = library.Version,
                        Rights = (IntPtr)rightTable,
                        RightCount = (nuint)rights.Length,
                        Interfaces = (IntPtr)interfaceTable,
                        InterfaceCount = (nuint)interfaces.Length,
                        Finalize = (IntPtr)(delegate* unmanaged[Cdecl]<IntPtr, ulong, void>)&OnFinalize,
                        Bind = (IntPtr)(delegate* unmanaged[Cdecl]<IntPtr, IntPtr, uint, IntPtr>)&OnBind,
                        Userdata = GCHandle.ToIntPtr(self),
                        IsolateOpen = isolateOpen is null ? IntPtr.Zero
                            : (IntPtr)(delegate* unmanaged[Cdecl]<IntPtr, uint, IntPtr*, int>)&OnIsolateOpen,
                        IsolateClose = isolateOpen is null ? IntPtr.Zero
                            : (IntPtr)(delegate* unmanaged[Cdecl]<IntPtr, uint, IntPtr, void>)&OnIsolateClose,
                        IsolateFinalize = isolateFinalize is null ? IntPtr.Zero
                            : (IntPtr)(delegate* unmanaged[Cdecl]<IntPtr, IntPtr, ulong, void>)&OnIsolateFinalize,
                    };
                    var status = prepared
                        ? NativeMethods.rill_program_native_register(machine, native)
                        : NativeMethods.rill_native_register(machine, native);
                    if (status != NativeMethods.Ok)
                    {
                        var verb = prepared ? "rill_program_native_register" : "rill_native_register";
                        throw new RillException($"{verb} failed for {library.Name} ({RillMachine.Describe(status)})");
                    }
                }
            }
            finally
            {
                foreach (var pin in pins)
                    pin.Free();
            }
        }
        finally
        {
            // Everything but the userdata is copied by the time the call returns.
            foreach (var pointer in strings)
                Marshal.FreeCoTaskMem(pointer);
        }
    }

    public void Dispose()
    {
        foreach (var handle in handles)
            handle.Free();
        handles.Clear();
        if (self.IsAllocated)
            self.Free();
        if (refusal != IntPtr.Zero)
        {
            Marshal.FreeCoTaskMem(refusal);
            refusal = IntPtr.Zero;
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static int OnCall(IntPtr userdata, ulong call)
    {
        RillNativeCall? managed = null;
        try
        {
            managed = new RillNativeCall(call);
            var target = GCHandle.FromIntPtr(userdata).Target;
            var method = target as RillNativeMethod;
            if (target is NativeInvocation invocation)
            {
                managed.State = invocation.State;
                invocation.Registration.boundMethods.TryGetValue(managed.Binding, out method);
            }
            if (method is null)
                return NativeMethods.rill_native_fail(call, "the host's native is gone");
            method(managed);
            return 0;
        }
#pragma warning disable CA1031 // Nothing may leave an unmanaged callback.
        catch (Exception failure)
        {
            if (failure is OutOfMemoryException)
                return 1;
            try
            {
                var message = failure is RillNativeException
                    ? failure.Message : "the host's native threw " + failure.GetType().Name;
                return NativeMethods.rill_native_fail(call, message);
            }
            catch (Exception)
            {
                // Constructing or marshalling the diagnostic can also fail.
                return 1;
            }
        }
#pragma warning restore CA1031
        finally
        {
            managed?.End();
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void OnFinalize(IntPtr userdata, ulong hostId)
    {
        try
        {
            var registration = RegistrationTarget(userdata);
            if (registration is not null)
            {
                var finalize = registration.preparedMethods is null
                    ? registration.library.Finalize : registration.preparedFinalize;
                finalize?.Invoke(hostId);
            }
        }
#pragma warning disable CA1031 // Nothing may leave an unmanaged callback.
        catch (Exception)
#pragma warning restore CA1031
        {
            // A finaliser that throws has nothing to report to: the object is gone either way.
        }
    }

    internal static object? InstanceTarget(IntPtr instance) =>
        instance == IntPtr.Zero ? null : GCHandle.FromIntPtr(instance).Target;

    private static NativeRegistration? RegistrationTarget(IntPtr userdata) =>
        GCHandle.FromIntPtr(userdata).Target switch
        {
            NativeRegistration defaults => defaults,
            NativeInvocation invocation => invocation.Registration,
            _ => null,
        };

#pragma warning disable CA1031 // Exceptions cannot cross the ABI.
    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static unsafe int OnIsolateOpen(IntPtr userdata, uint isolate, IntPtr* instance)
    {
        try
        {
            if (RegistrationTarget(userdata)?.isolateOpen is not { } open)
                return 1;
            var value = open(isolate);
            *instance = value is null ? IntPtr.Zero : GCHandle.ToIntPtr(GCHandle.Alloc(value));
            return 0;
        }
        catch (Exception)
        {
            return 1;
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void OnIsolateClose(IntPtr userdata, uint isolate, IntPtr instance)
    {
        try
        {
            RegistrationTarget(userdata)?.isolateClose?.Invoke(isolate, InstanceTarget(instance));
        }
        catch (Exception)
        {
        }
        finally
        {
            if (instance != IntPtr.Zero)
                GCHandle.FromIntPtr(instance).Free();
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static void OnIsolateFinalize(IntPtr userdata, IntPtr instance, ulong hostId)
    {
        try
        {
            RegistrationTarget(userdata)?.isolateFinalize?.Invoke(InstanceTarget(instance), hostId);
        }
        catch (Exception)
        {
        }
    }
#pragma warning restore CA1031

    // spec: CONTRACT-NATIVES-002(2)
    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static IntPtr OnBind(IntPtr userdata, IntPtr machine, uint libraryIndex)
    {
        try
        {
            if (GCHandle.FromIntPtr(userdata).Target is not NativeRegistration registration)
                return IntPtr.Zero;
            var types = new RillProgramTypes(machine);
            var methods = registration.preparedMethods;
            if (methods is not null)
            {
                var bindings = types.Bindings;
                for (var index = 0; index < bindings.Count; index++)
                {
                    var binding = bindings[index];
                    if (binding.Library == libraryIndex)
                        registration.boundMethods.Add(index, methods[(binding.InterfaceName, binding.Symbol)]);
                }
            }
            var bind = methods is null ? registration.library.Bind : registration.preparedBind;
            var text = bind?.Invoke(types);
            return text is null ? IntPtr.Zero : registration.Refuse(text);
        }
#pragma warning disable CA1031 // Nothing may leave an unmanaged callback.
        catch (Exception failure)
#pragma warning restore CA1031
        {
            return GCHandle.FromIntPtr(userdata).Target is NativeRegistration registration
                ? registration.Refuse("the host's bind callback threw " + failure.GetType().Name)
                : IntPtr.Zero;
        }
    }

    // The machine copies a refusal at once; this keeps it until then.
    private IntPtr Refuse(string text)
    {
        if (refusal != IntPtr.Zero)
            Marshal.FreeCoTaskMem(refusal);
        refusal = Marshal.StringToCoTaskMemUTF8(text);
        return refusal;
    }

}
