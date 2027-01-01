using System.Collections.Concurrent;
using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;

namespace Caldril.Hosting;

// Binds one generated dispatcher to a service kind on a machine.
//
// The whole of this file exists to respect two rules the ABI states and one it
// cannot. on_request runs on an isolate thread and must not block
// (CONTRACT-HOST-005), so a request is decoded and handed to the dispatcher
// without waiting for it; the request is completed later, from whatever thread
// finishes the work, which the ABI expressly allows. Request bytes are valid
// until the request completes, but they are copied at once anyway, because
// holding the machine's memory across an await would make the lifetime a
// question rather than a fact.
//
// The rule the ABI cannot state is that a managed exception must never leave
// one of these callbacks: an exception escaping an [UnmanagedCallersOnly]
// method ends the process rather than becoming a status the C++ boundary could
// turn into RILL_E_INTERNAL. Every callback therefore catches everything.
internal sealed class ServiceRegistration : IDisposable
{
    private readonly IServiceDispatcher dispatcher;
    // Publish the answer to the machine before waking its stepped driver.
    // A completion can race cancellation and outlive the registration.
    internal volatile Action? ReplyReady;
    private readonly ConcurrentDictionary<IntPtr, CancellationTokenSource> live = new();
    private GCHandle self;

    internal ServiceRegistration(IServiceDispatcher dispatcher)
    {
        this.dispatcher = dispatcher;
        self = GCHandle.Alloc(this);
    }

    internal unsafe void Register(IntPtr machine)
    {
        var contract = dispatcher.Contract;
        var operations = contract.Operations
            .Select(static operation => new RillServiceOperation
            {
                Op = operation.Op,
                AnyOfRights = operation.AnyOfRights,
            })
            .ToArray();
        if (operations.Length == 0)
            throw new RillException($"service kind {contract.Kind} declares no operations");

        var waiting = contract.Operations
            .Where(static operation => operation.Waits)
            .Select(static operation => operation.Op)
            .ToArray();

        // The machine copies the contract and its operations, so pinning them
        // for the length of the call is enough.
        fixed (RillServiceOperation* pinned = operations)
        fixed (uint* pinnedWaiting = waiting)
        {
            var native = new RillServiceContract
            {
                StructSize = (uint)Unsafe.SizeOf<RillServiceContract>(),
                ContractId = contract.ContractId,
                Version = contract.Version,
                RightsDomain = contract.RightsDomain,
                OperationCount = (uint)operations.Length,
                Operations = (IntPtr)pinned,
                WaitingCount = (uint)waiting.Length,
                WaitingOperations = (IntPtr)pinnedWaiting,
            };
            var vtable = new RillServiceVtable
            {
                StructSize = (uint)Unsafe.SizeOf<RillServiceVtable>(),
                OnRequest = (IntPtr)(delegate* unmanaged[Cdecl]<IntPtr, IntPtr, IntPtr, void>)&OnRequest,
                OnCancel = (IntPtr)(delegate* unmanaged[Cdecl]<IntPtr, IntPtr, void>)&OnCancel,
                OnDiscarded = IntPtr.Zero,
                Release = IntPtr.Zero,
            };
            var status = NativeMethods.rill_service_register_contract(
                machine, contract.Kind, native, vtable, GCHandle.ToIntPtr(self));
            if (status != NativeMethods.Ok)
            {
                throw new RillException(
                    $"rill_service_register_contract failed for kind {contract.Kind} (status {status})");
            }
        }
    }

    public void Dispose()
    {
        // The machine has cancelled its requests. A dispatcher can still be
        // unwinding or observing its token. RunAsync owns each token source.
        ReplyReady = null;
        live.Clear();
        if (self.IsAllocated)
            self.Free();
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(System.Runtime.CompilerServices.CallConvCdecl)])]
    private static void OnRequest(IntPtr userdata, IntPtr request, IntPtr infoPointer)
    {
        try
        {
            var registration = Resolve(userdata);
            var info = Marshal.PtrToStructure<RillRequestInfo>(infoPointer);
            var bytes = new byte[(int)info.Length];
            if (bytes.Length != 0)
                Marshal.Copy(info.Bytes, bytes, 0, bytes.Length);
            registration.Begin(request, info.Op, bytes);
        }
        catch
        {
            // Nothing else can answer this request, and leaving it parked
            // forever is worse than telling the program its peer gave up.
            Drop(request);
        }
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(System.Runtime.CompilerServices.CallConvCdecl)])]
    private static void OnCancel(IntPtr userdata, IntPtr request)
    {
        try
        {
            if (Resolve(userdata).live.TryGetValue(request, out var source))
                source.Cancel();
        }
        catch
        {
            // The requester has already stopped waiting; there is nothing
            // left to report a failure to.
        }
    }

    private static ServiceRegistration Resolve(IntPtr userdata) =>
        GCHandle.FromIntPtr(userdata).Target as ServiceRegistration
            ?? throw new InvalidOperationException("the service registration has been released");

    // Starts the work and returns at once: on_request must not block. The
    // continuation completes the request from whatever thread finishes it.
    private void Begin(IntPtr request, uint op, byte[] bytes)
    {
        var source = new CancellationTokenSource();
        live[request] = source;
        _ = RunAsync(request, op, bytes, source);
    }

    private async Task RunAsync(
        IntPtr request, uint op, byte[] bytes, CancellationTokenSource source)
    {
        ServiceAnswer answer;
        try
        {
            answer = await dispatcher.InvokeAsync(op, bytes, source.Token).ConfigureAwait(false);
        }
        catch (Exception)
        {
            // A generated dispatcher answers rather than throws, so reaching
            // here means a hand-written one did not hold to that.
            answer = ServiceAnswer.Error(ServiceErrors.Unhandled);
        }
        finally
        {
            live.TryRemove(request, out _);
            source.Dispose();
        }
        Complete(request, answer);
        ReplyReady?.Invoke();
    }

    private static unsafe void Complete(IntPtr request, ServiceAnswer answer)
    {
        // RILL_E_ENDED here means the requester stopped waiting while the work
        // ran; the answer goes to on_discarded and there is nothing further to
        // do. Both outcomes are ordinary, so neither is reported.
        if (answer.IsError)
        {
            _ = NativeMethods.rill_request_complete(
                request, NativeMethods.CompleteError, answer.Code, IntPtr.Zero, 0);
            return;
        }
        var bytes = answer.Bytes;
        fixed (byte* pinned = bytes)
        {
            _ = NativeMethods.rill_request_complete(
                request, NativeMethods.CompleteResponse, 0, (IntPtr)pinned, (nuint)bytes.Length);
        }
    }

    private static void Drop(IntPtr request) =>
        _ = NativeMethods.rill_request_complete(
            request, NativeMethods.CompleteDrop, 0, IntPtr.Zero, 0);
}
