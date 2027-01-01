using System.Runtime.CompilerServices;
using System.Runtime.InteropServices;
using System.Runtime.ExceptionServices;

namespace Caldril.Hosting;

/// <summary>A copy of the one request held at a deferred service boundary.</summary>
/// <remarks>Id is local to an execution. A durable host assigns the external operation ID.</remarks>
public sealed record RillPendingCall(ulong Id, byte Service, uint Contract, uint Version,
    uint Operation, bool Waits, byte[] Request);

/// <summary>A pause either freezes the machine and returns its image or leaves it unchanged.</summary>
public abstract record RillPauseResult
{
    private RillPauseResult() { }

    /// <summary>Keep the machine frozen until publication is resolved.</summary>
    public sealed record Paused(byte[] Snapshot, RillPendingCall Pending) : RillPauseResult;

    /// <summary>The reason this machine could not be captured.</summary>
    public sealed record Refused(string Reason) : RillPauseResult;
}

public sealed partial class RillMachine
{
    private bool deferred;
    private sealed class Reservation(Func<ulong, ulong> refill)
    {
        internal ExceptionDispatchInfo? Error;
        internal ulong Add(ulong needed) => refill(needed);
    }

    [UnmanagedCallersOnly(CallConvs = [typeof(CallConvCdecl)])]
    private static ulong Refill(nint context, ulong needed)
    {
        var state = (Reservation)GCHandle.FromIntPtr(context).Target!;
        try { return state.Add(needed); }
        catch (Exception ex)
        {
            state.Error = ExceptionDispatchInfo.Capture(ex);
            return 0;
        }
    }

    /// <summary>Drive a deferred machine with a separate pre-paid work reservation.
    /// The last instruction can cross the slice. The callback must first reserve the additional
    /// units and return their count. If it returns too few or throws, discard the machine.</summary>
    public unsafe RillDriveResult StepReserved(ulong slice, ulong reserved, Func<ulong, ulong> refill)
    {
        ArgumentNullException.ThrowIfNull(refill);
        if (slice == 0 || slice > reserved) throw new ArgumentOutOfRangeException(nameof(slice));
        EnterDrive();
        try
        {
            if (!stepping || !deferred)
                throw new InvalidOperationException("Start a deferred machine before stepping with reservations.");
            var state = new Reservation(refill);
            var handle = GCHandle.Alloc(state);
            var result = new RillDriveResultNative { StructSize = (uint)Unsafe.SizeOf<RillDriveResultNative>() };
            int status;
            try
            {
                status = NativeMethods.rill_machine_step_reserved(Handle, slice, reserved,
                    (nint)(delegate* unmanaged[Cdecl]<nint, ulong, ulong>)&Refill, GCHandle.ToIntPtr(handle), ref result);
            }
            finally { handle.Free(); }
            state.Error?.Throw();
            Check(status, "rill_machine_step_reserved");
            return new RillDriveResult((RillDriveState)result.State, result.StepsUsed, result.DeadlineMs, result.IsolatesDriven);
        }
        finally { LeaveDrive(); }
    }

    /// <summary>Start stepping with explicit host delivery of every service reply.</summary>
    /// <remarks>The dispatcher supplies the service contract. The VM does not call it in this mode.</remarks>
    public void BeginDeferred(ulong maxSteps) => StartDeferred(maxSteps, default, false);

    /// <summary>Restore a trusted image into a fresh machine after configuring the program, services,
    /// grants, seed and limits. Dispose the machine if this call fails.</summary>
    public void Restore(ReadOnlySpan<byte> snapshot, ulong maxSteps)
    {
        if (snapshot.IsEmpty) throw new ArgumentException("The snapshot is empty.", nameof(snapshot));
        StartDeferred(maxSteps, snapshot, true);
    }

    private unsafe void StartDeferred(ulong limit, ReadOnlySpan<byte> snapshot, bool restoring)
    {
        EnterDrive();
        try
        {
            RequireNotStarted();
            if (NativeMethods.rill_has_feature("machine-image") == 0)
                throw new NotSupportedException("Deferred calls require Caldril Host ABI 5.4 or later.");
            started = true;
            fixed (byte* pointer = snapshot)
            {
                if (restoring)
                    Check(NativeMethods.rill_machine_restore(Handle, limit, pointer, (nuint)snapshot.Length),
                        "rill_machine_restore");
                else
                    Check(NativeMethods.rill_machine_begin_deferred(Handle, limit), "rill_machine_begin_deferred");
            }
            deferred = true;
            stepping = true;
        }
        finally { LeaveDrive(); }
    }

    /// <summary>Read a copy of the held call after a blocked step or a restore.</summary>
    public RillPendingCall Pending
    {
        get
        {
            EnterDrive();
            try { return ReadPending(); }
            finally { LeaveDrive(); }
        }
    }

    private unsafe RillPendingCall ReadPending()
    {
        var call = new PendingCallNative { StructSize = (uint)Unsafe.SizeOf<PendingCallNative>() };
        Check(NativeMethods.rill_machine_pending(Handle, ref call), "rill_machine_pending");
        return new(call.Id, checked((byte)call.Service), call.Contract, call.Version, call.Operation,
            call.Waits != 0, new ReadOnlySpan<byte>(call.Data, checked((int)call.Length)).ToArray());
    }

    /// <summary>Complete the original request once. Call Step to deliver the answer to the guest.</summary>
    public unsafe void Complete(ulong id, ServiceAnswer answer)
    {
        ArgumentNullException.ThrowIfNull(answer.Bytes);
        EnterDrive();
        try
        {
            fixed (byte* data = answer.Bytes)
                Check(NativeMethods.rill_machine_complete(Handle, id, answer.Code, data, (nuint)answer.Bytes.Length),
                    "rill_machine_complete");
        }
        finally { LeaveDrive(); }
    }

    /// <summary>Try to freeze a blocked machine. The host owns the returned bytes.</summary>
    public unsafe RillPauseResult RequestPause(int maxBytes = 64 * 1024 * 1024)
    {
        ArgumentOutOfRangeException.ThrowIfNegativeOrZero(maxBytes);
        EnterDrive();
        try
        {
            var status = NativeMethods.rill_machine_request_pause(Handle, (nuint)maxBytes, out var data, out var size);
            if (status == NativeMethods.ErrorState)
                return new RillPauseResult.Refused(Text(NativeMethods.rill_machine_diagnostic));
            Check(status, "rill_machine_request_pause");
            try
            {
                return new RillPauseResult.Paused(new ReadOnlySpan<byte>(data, checked((int)size)).ToArray(), ReadPending());
            }
            catch
            {
                // The caller never received any bytes to publish.
                Check(NativeMethods.rill_machine_cancel_pause(Handle), "rill_machine_cancel_pause");
                throw;
            }
        }
        finally { LeaveDrive(); }
    }

    /// <summary>Retire the machine after its image was committed. Dispose it next.</summary>
    public void ConfirmPause()
    {
        EnterDrive();
        try
        {
            Check(NativeMethods.rill_machine_confirm_pause(Handle), "rill_machine_confirm_pause");
            stepping = false;
        }
        finally { LeaveDrive(); }
    }

    /// <summary>Unfreeze only when the image cannot be committed.</summary>
    public void CancelPause()
    {
        EnterDrive();
        try { Check(NativeMethods.rill_machine_cancel_pause(Handle), "rill_machine_cancel_pause"); }
        finally { LeaveDrive(); }
    }
}

[StructLayout(LayoutKind.Sequential)]
internal unsafe struct PendingCallNative
{
    public uint StructSize, Service;
    public ulong Id;
    public uint Contract, Version, Operation, Waits;
    public byte* Data;
    public nuint Length;
}

internal static partial class NativeMethods
{
    [LibraryImport(Library)]
    internal static partial nint rill_machine_image_build();
    [LibraryImport(Library)]
    internal static partial int rill_machine_step_reserved(nint machine, ulong slice, ulong reserved,
        nint refill, nint context, ref RillDriveResultNative result);
    [LibraryImport(Library)]
    internal static partial int rill_machine_begin_deferred(nint machine, ulong limit);

    [LibraryImport(Library)]
    internal static partial int rill_machine_pending(nint machine, ref PendingCallNative call);

    [LibraryImport(Library)]
    internal static unsafe partial int rill_machine_complete(nint machine, ulong id, int error, byte* data, nuint length);

    [LibraryImport(Library)]
    internal static unsafe partial int rill_machine_request_pause(nint machine, nuint maxBytes, out byte* data, out nuint length);

    [LibraryImport(Library)]
    internal static partial int rill_machine_confirm_pause(nint machine);

    [LibraryImport(Library)]
    internal static partial int rill_machine_cancel_pause(nint machine);

    [LibraryImport(Library)]
    internal static unsafe partial int rill_machine_restore(nint machine, ulong limit, byte* data, nuint length);
}
