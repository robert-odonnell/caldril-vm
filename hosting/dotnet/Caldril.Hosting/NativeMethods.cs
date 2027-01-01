using System.Runtime.InteropServices;

namespace Caldril.Hosting;

// The Host ABI verbs this library uses (CONTRACT-HOST-ABI, CONTRACT-HOST-NATIVES),
// exported by caldril_host.dll: the lifecycle, both drives, the budget, services,
// host natives and their values, the typed result, accounting and module
// identity. Debugging, tracing, execution contexts and the
// read-only program inspection beyond module names and digests are left to
// callers of the C ABI.
internal static partial class NativeMethods
{
    internal const string Library = "caldril_host";

    internal const int Ok = 0;
    internal const int ErrorInvalidArgument = 1;
    internal const int ErrorState = 2;
    internal const int ErrorModule = 3;
    internal const int ErrorNotFound = 4;
    internal const int ErrorBufferTooSmall = 5;
    internal const int ErrorEnded = 6;
    internal const int ErrorInternal = 7;

    internal const int CompleteResponse = 0;
    internal const int CompleteError = 1;
    internal const int CompleteDrop = 2;

    [LibraryImport(Library)]
    internal static partial uint rill_abi_version();

    [LibraryImport(Library)]
    internal static partial int rill_machine_create(IntPtr options, out IntPtr machine);

    [LibraryImport(Library)]
    internal static partial int rill_program_create(IntPtr options, out IntPtr program);

    [LibraryImport(Library)]
    internal static partial void rill_program_release(IntPtr program);

    [LibraryImport(Library)]
    internal static partial int rill_program_load_module(IntPtr program, [In] byte[] bytes, nuint length);

    [LibraryImport(Library, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int rill_program_load_module_from(
        IntPtr program, [In] byte[] bytes, nuint length, string origin);

    [LibraryImport(Library)]
    internal static partial int rill_program_unresolved_module(
        IntPtr program, out nuint referrer, [Out] byte[] buffer, nuint capacity, out nuint length);

    [LibraryImport(Library, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int rill_program_prepare(IntPtr program, string? exportName);

    [LibraryImport(Library)]
    internal static partial int rill_program_diagnostic(
        IntPtr program, [Out] byte[] buffer, nuint capacity, out nuint length);

    [LibraryImport(Library)]
    internal static partial int rill_program_load_details(
        IntPtr program, [Out] byte[] buffer, nuint capacity, out nuint length);

    [LibraryImport(Library)]
    internal static partial int rill_program_initialization(
        IntPtr program, out RillProgramInitializationMode mode, out ulong units);

    [LibraryImport(Library)]
    internal static partial int rill_program_identity(
        IntPtr program, [Out] byte[] buffer, nuint capacity, out nuint length);

    [LibraryImport(Library, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int rill_program_providers(
        IntPtr program, string tokenModule, string tokenName, [Out] byte[] buffer, nuint capacity, out nuint length);

    [LibraryImport(Library)]
    internal static partial int rill_machine_create_from_program(IntPtr program, IntPtr options, out IntPtr machine);

    [LibraryImport(Library)]
    internal static partial int rill_program_native_register(IntPtr program, in RillNativeLibraryNative library);

    [LibraryImport(Library, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int rill_native_set_userdata(IntPtr machine, string library, IntPtr userdata);

    [LibraryImport(Library)]
    internal static partial void rill_machine_destroy(IntPtr machine);

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    internal delegate void TrapStreamWriter(IntPtr userdata, IntPtr json, nuint length);

    [LibraryImport(Library)]
    internal static partial int rill_machine_set_trap_stream(
        IntPtr machine, IntPtr write, IntPtr userdata);

    [LibraryImport(Library)]
    internal static partial int rill_machine_diagnostic(
        IntPtr machine, [Out] byte[] buffer, nuint capacity, out nuint length);

    [LibraryImport(Library)]
    internal static partial int rill_machine_load_details(
        IntPtr machine, [Out] byte[] buffer, nuint capacity, out nuint length);

    [LibraryImport(Library)]
    internal static partial int rill_machine_load_module(
        IntPtr machine, [In] byte[] bytes, nuint length);

    [LibraryImport(Library, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int rill_machine_load_module_from(
        IntPtr machine, [In] byte[] bytes, nuint length, string origin);

    [LibraryImport(Library)]
    internal static partial int rill_machine_unresolved_module(
        IntPtr machine, out nuint referrer, [Out] byte[] buffer, nuint capacity, out nuint length);

    [LibraryImport(Library, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int rill_machine_select_entry(IntPtr machine, string? exportName);

    [LibraryImport(Library)]
    internal static partial int rill_service_register_contract(
        IntPtr machine, byte kind, in RillServiceContract contract,
        in RillServiceVtable vtable, IntPtr userdata);

    [LibraryImport(Library)]
    internal static partial int rill_request_complete(
        IntPtr request, int completion, int error, IntPtr bytes, nuint length);

    [LibraryImport(Library)]
    internal static partial int rill_grant_root(IntPtr machine, int kind, uint rights);

    [LibraryImport(Library)]
    internal static partial int rill_machine_set_budget(IntPtr machine, in RillBudgetNative budget);

    [LibraryImport(Library)]
    internal static partial int rill_machine_seed_random(IntPtr machine, ulong seed);

    [LibraryImport(Library)]
    internal static partial int rill_machine_run(IntPtr machine, ref RillExitRecord record);

    [LibraryImport(Library)]
    internal static partial int rill_machine_request_shutdown(IntPtr machine);

    [LibraryImport(Library)]
    internal static partial int rill_exit_trap_name(
        IntPtr machine, [Out] byte[] buffer, nuint capacity, out nuint length);

    [LibraryImport(Library)]
    internal static partial int rill_exit_message(
        IntPtr machine, [Out] byte[] buffer, nuint capacity, out nuint length);

    [LibraryImport(Library)]
    internal static partial int rill_exit_report(
        IntPtr machine, [Out] byte[] buffer, nuint capacity, out nuint length);

    [LibraryImport(Library)]
    internal static partial int rill_exit_trap_details(
        IntPtr machine, [Out] byte[] buffer, nuint capacity, out nuint length);

    // ---- The stepped drive (HOST-WASM-STEP) ----

    [LibraryImport(Library, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int rill_has_feature(string name);

    [LibraryImport(Library)]
    internal static partial int rill_machine_begin_with_step_limit(IntPtr machine, ulong limit);

    [LibraryImport(Library)]
    internal static partial int rill_machine_begin(IntPtr machine);

    [LibraryImport(Library)]
    internal static partial int rill_machine_step(IntPtr machine, ulong budget, ref RillDriveResultNative result);

    [LibraryImport(Library)]
    internal static partial int rill_machine_poll(IntPtr machine, ref RillDriveResultNative result);

    [LibraryImport(Library)]
    internal static partial int rill_machine_exit(IntPtr machine, ref RillExitRecord record);

    // ---- Accounting, identity and the typed result (ABI 2.2, 1.5) ----

    [LibraryImport(Library)]
    internal static partial int rill_machine_accounting(IntPtr machine, ref RillAccountingNative accounting);

    [LibraryImport(Library)]
    internal static partial int rill_module_count(IntPtr machine, out nuint count);

    [LibraryImport(Library)]
    internal static partial int rill_module_name(
        IntPtr machine, uint module, [Out] byte[] buffer, nuint capacity, out nuint length);

    [LibraryImport(Library)]
    internal static partial int rill_module_digest_get(IntPtr machine, uint module, ref RillModuleDigestNative digest);

    [LibraryImport(Library)]
    internal static partial int rill_module_required_grant_count(IntPtr machine, uint module, out nuint count);

    [LibraryImport(Library)]
    internal static partial int rill_module_required_grant(
        IntPtr machine, uint module, nuint index, ref RillRequiredGrantNative grant);

    [LibraryImport(Library)]
    internal static partial int rill_machine_result(IntPtr machine, ref RillExitResultNative result);

    // ---- Host natives: registration and bindings (caldril_native.h) ----

    [LibraryImport(Library)]
    internal static partial int rill_native_register(IntPtr machine, in RillNativeLibraryNative library);

    [LibraryImport(Library, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int rill_native_grant(IntPtr machine, string library, uint rights);

    [LibraryImport(Library)]
    internal static partial nuint rill_native_binding_count(IntPtr machine);

    [LibraryImport(Library)]
    internal static partial int rill_native_binding_get(IntPtr machine, nuint index, ref RillNativeBindingNative binding);

    [LibraryImport(Library)]
    internal static partial uint rill_native_binding_arg(IntPtr machine, nuint index, nuint argument);

    // ---- Type witnesses ----

    [LibraryImport(Library)]
    internal static partial uint rill_native_type_count(IntPtr machine);

    [LibraryImport(Library)]
    internal static partial int rill_native_type_kind(IntPtr machine, uint type);

    [LibraryImport(Library)]
    internal static partial int rill_native_type_nullable(IntPtr machine, uint type);

    [LibraryImport(Library)]
    internal static partial IntPtr rill_native_type_name(IntPtr machine, uint type);

    [LibraryImport(Library)]
    internal static partial nuint rill_native_type_items(IntPtr machine, uint type);

    [LibraryImport(Library)]
    internal static partial uint rill_native_type_item(IntPtr machine, uint type, nuint index);

    [LibraryImport(Library)]
    internal static partial IntPtr rill_native_type_field(IntPtr machine, uint type, nuint index);

    [LibraryImport(Library)]
    internal static partial nuint rill_native_type_choices(IntPtr machine, uint type);

    [LibraryImport(Library)]
    internal static partial IntPtr rill_native_type_choice(IntPtr machine, uint type, nuint index);

    // ---- The call ----

    [LibraryImport(Library)]
    internal static partial IntPtr rill_native_call_machine(ulong call);

    [LibraryImport(Library)]
    internal static partial uint rill_native_call_isolate(ulong call);

    [LibraryImport(Library)]
    internal static partial IntPtr rill_native_call_instance(ulong call);

    [LibraryImport(Library)]
    internal static partial nuint rill_native_call_binding(ulong call);

    [LibraryImport(Library)]
    internal static partial nuint rill_native_arg_count(ulong call);

    [LibraryImport(Library)]
    internal static partial ulong rill_native_arg(ulong call, nuint index);

    [LibraryImport(Library)]
    internal static partial uint rill_native_arg_type(ulong call, nuint index);

    [LibraryImport(Library)]
    internal static partial uint rill_native_result_type(ulong call);

    [LibraryImport(Library)]
    internal static partial void rill_native_return(ulong call, ulong value);

    [LibraryImport(Library, StringMarshalling = StringMarshalling.Utf8)]
    internal static partial int rill_native_fail(ulong call, string message);

    // ---- Reading values ----

    [LibraryImport(Library)]
    internal static partial int rill_value_is_null(ulong value);

    [LibraryImport(Library)]
    internal static partial int rill_value_unbox(ulong call, ulong value, out ulong payload);

    [LibraryImport(Library)]
    internal static partial IntPtr rill_value_string(ulong call, ulong value, out nuint length);

    [LibraryImport(Library)]
    internal static partial int rill_value_length(ulong call, ulong array, out nuint length);

    [LibraryImport(Library)]
    internal static partial int rill_value_element(ulong call, ulong array, nuint index, out ulong element);

    [LibraryImport(Library)]
    internal static partial int rill_value_field(ulong call, ulong value, uint type, nuint field, out ulong result);

    [LibraryImport(Library)]
    internal static partial int rill_value_member(ulong call, ulong value, uint unionType, out nuint member);

    [LibraryImport(Library)]
    internal static partial uint rill_value_type(ulong call, ulong value);

    [LibraryImport(Library)]
    internal static partial int rill_value_host_id(ulong call, ulong value, out ulong hostId);

    [LibraryImport(Library)]
    internal static partial int rill_value_map_length(ulong call, ulong map, uint mapType, out nuint length);

    [LibraryImport(Library)]
    internal static partial int rill_value_map_entry(
        ulong call, ulong map, uint mapType, nuint index, out ulong key, out ulong value);

    // ---- Building values ----

    [LibraryImport(Library)]
    internal static partial int rill_new_string(ulong call, [In] byte[] text, nuint length, out ulong value);

    [LibraryImport(Library)]
    internal static unsafe partial int rill_native_return_string_array(ulong call, byte* bytes,
        nuint byteCount, nuint* lengths, nuint count);

    [LibraryImport(Library)]
    internal static partial int rill_new_array(ulong call, uint arrayType, nuint length, out ulong value);

    [LibraryImport(Library)]
    internal static partial int rill_array_set(ulong call, ulong array, nuint index, ulong value);

    [LibraryImport(Library)]
    internal static partial int rill_new_record(ulong call, uint type, out ulong value);

    [LibraryImport(Library)]
    internal static partial int rill_record_set(ulong call, ulong record, uint type, nuint field, ulong value);

    [LibraryImport(Library)]
    internal static partial int rill_box(ulong call, uint scalarType, ulong payload, out ulong value);

    [LibraryImport(Library)]
    internal static partial int rill_new_map(ulong call, uint mapType, out ulong value);

    [LibraryImport(Library)]
    internal static partial int rill_map_add(ulong call, ulong map, uint mapType, ulong key, ulong value);

    [LibraryImport(Library)]
    internal static partial int rill_new_host(ulong call, uint nativeType, ulong hostId, out ulong value);

    [LibraryImport(Library)]
    internal static partial int rill_new_host_in_library(
        ulong call, uint nativeType, uint library, ulong hostId, out ulong value);
}

[StructLayout(LayoutKind.Sequential)]
internal struct RillDriveResultNative
{
    public uint StructSize;
    public uint State;
    public ulong StepsUsed;
    public long DeadlineMs;
    public ulong IsolatesDriven;
}

[StructLayout(LayoutKind.Sequential)]
internal struct RillAccountingNative
{
    public uint StructSize;
    public uint Flags;
    public ulong Steps;
    public ulong PeakHeapBytes;
    public ulong PeakLiveAllocations;
    public ulong NativeCalls;
    public uint PeakCallDepth;
    public uint PeakIsolates;
    public uint PeakFibers;
    public uint PeakQueueCapacity;
    public uint PeakInflightRequests;
    public uint Reserved;
}

[StructLayout(LayoutKind.Sequential)]
internal struct RillRequiredGrantNative
{
    public uint StructSize;
    public uint Kind;
    public uint Rights;
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct RillModuleDigestNative
{
    public uint StructSize;
    public fixed byte ContentSha256[32];
    public fixed byte BytesSha256[32];
}

[StructLayout(LayoutKind.Sequential)]
internal struct RillExitResultNative
{
    public uint StructSize;
    public uint Kind;
    public uint ValueKind;
    public uint Library;
    public ulong Value;
    public ulong HostId;
    public uint Type;
}

[StructLayout(LayoutKind.Sequential)]
internal struct RillNativeMethodNative
{
    public IntPtr Symbol;
    public IntPtr Slots;
    public uint RequiredRights;
    public IntPtr Call;
    public IntPtr Userdata;
}

[StructLayout(LayoutKind.Sequential)]
internal struct RillNativeInterfaceNative
{
    public IntPtr Name;
    public uint RequiredRights;
    public IntPtr Create;
    public IntPtr CreateUserdata;
    public IntPtr Methods;
    public nuint MethodCount;
}

[StructLayout(LayoutKind.Sequential)]
internal struct RillNativeLibraryNative
{
    public uint StructSize;
    public IntPtr Name;
    public uint Version;
    public IntPtr Rights;
    public nuint RightCount;
    public IntPtr Interfaces;
    public nuint InterfaceCount;
    public IntPtr Finalize;
    public IntPtr Bind;
    public IntPtr Userdata;
    public IntPtr IsolateOpen;
    public IntPtr IsolateClose;
    public IntPtr IsolateFinalize;
}

[StructLayout(LayoutKind.Sequential)]
internal struct RillNativeBindingNative
{
    public uint StructSize;
    public uint Library;
    public IntPtr InterfaceName;
    public IntPtr Symbol;
    public uint Flags;
    public uint Arity;
    public uint Result;
}

[StructLayout(LayoutKind.Sequential)]
internal struct RillServiceOperation
{
    public uint Op;
    public uint AnyOfRights;
}

[StructLayout(LayoutKind.Sequential)]
internal struct RillServiceContract
{
    public uint StructSize;
    public uint ContractId;
    public uint Version;
    public uint RightsDomain;
    public uint OperationCount;
    public IntPtr Operations;
    public uint WaitingCount;
    public IntPtr WaitingOperations;
}

[StructLayout(LayoutKind.Sequential)]
internal struct RillServiceVtable
{
    public uint StructSize;
    public IntPtr OnRequest;
    public IntPtr OnCancel;
    public IntPtr OnDiscarded;
    public IntPtr Release;
}

[StructLayout(LayoutKind.Sequential)]
internal struct RillRequestInfo
{
    public uint StructSize;
    public uint Service;
    public uint Op;
    public uint Rights;
    public ulong Client;
    public IntPtr Bytes;
    public nuint Length;
    public long DeadlineMs;
}

[StructLayout(LayoutKind.Sequential)]
internal struct RillExitRecord
{
    public uint StructSize;
    public uint Status;
    public int Value;
    public uint TrapCode;
    public nuint FrameCount;
}

// rill_budget as ABI 2.1 lays it out: struct_size, the four subtree limits and
// the five execution limits (CONTRACT-HOST-006(6)). Zero in an
// execution limit selects the library's portable default; RillBudget never
// passes zero, so every limit it sets is the one the host asked for.
[StructLayout(LayoutKind.Sequential)]
internal struct RillBudgetNative
{
    public uint StructSize;
    public uint Isolates;
    public uint Fibers;
    public uint QueueCapacity;
    public uint InflightRequests;
    // caldril_host.h's optional tail: zero selects the portable default.
    public uint MaxCallDepth;
    public uint MaxHeapBytes;
    public uint MaxSingleAllocationBytes;
    public uint MaxLiveAllocations;
    public uint MaxNativeCalls;
}
