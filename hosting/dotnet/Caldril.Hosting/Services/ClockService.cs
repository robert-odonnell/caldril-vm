// The clock world service, for a .NET host.
//
// Generated from the clock service contract by
// Caldril.ServiceGen. Do not edit.

using System;
using System.Threading;
using System.Threading.Tasks;

namespace Caldril.Hosting.Services;

// Error codes this service may answer with. A service answers only
// these; anything else an operation throws becomes Unhandled.
public static class ClockServiceErrors
{
    public const int BadRequest = 1;
    /// <summary>An operation threw something this contract does not name.</summary>
    public const int Unhandled = ServiceErrors.Unhandled;
}

/// <summary>The clock service, as a .NET host implements it.</summary>
/// <remarks>
/// Every operation is asynchronous because the machine calls it on an
/// isolate thread that must not block. Throw
/// <see cref="ServiceErrorException"/> to answer with one of
/// <see cref="ClockServiceErrors"/>; anything else becomes
/// <see cref="ClockServiceErrors.Unhandled"/>. The cancellation token fires
/// when the requester stops waiting, so long work should observe it.
/// </remarks>
public interface IClockService
{
    ValueTask<long> NowMsAsync(CancellationToken cancellationToken);
    ValueTask<long> WallMsAsync(CancellationToken cancellationToken);
}

/// <summary>Decodes clock requests and calls an <see cref="IClockService"/>.</summary>
public sealed class ClockServiceDispatcher : IServiceDispatcher
{
    /// <summary>The service kind this contract is registered under.</summary>
    public const byte Kind = 3;

    /// <summary>FNV-1a of "rill.service.clock".</summary>
    public const uint ContractId = 3494826937u;

    public const uint Version = 3u;

    private readonly IClockService service;

    public ClockServiceDispatcher(IClockService service) =>
        this.service = service ?? throw new ArgumentNullException(nameof(service));

    public ServiceContractDescriptor Contract { get; } = new(
        Kind,
        ContractId,
        Version,
        ServiceRights.Invoke | ServiceRights.Delegate,
        [
            new(1u, ServiceRights.Invoke),  // nowMs
            new(2u, ServiceRights.Invoke),  // wallMs
        ]);

    public async ValueTask<ServiceAnswer> InvokeAsync(
        uint op, byte[] request, CancellationToken cancellationToken)
    {
        try
        {
            switch (op)
            {
                case 1u:
                {
                    var result = await service.NowMsAsync(cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    writer.WriteInt64(result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                case 2u:
                {
                    var result = await service.WallMsAsync(cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    writer.WriteInt64(result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                default:
                    // The machine admits only operations this contract
                    // declares, so reaching here means the dispatcher and
                    // the registered contract disagree.
                    return ServiceAnswer.Error(ClockServiceErrors.Unhandled);
            }
        }
        catch (ServiceErrorException failure)
        {
            return ServiceAnswer.Error(failure.Code);
        }
        catch (OperationCanceledException)
        {
            // The requester already stopped waiting; the machine has
            // ended the request and discards whatever arrives.
            return ServiceAnswer.Error(ClockServiceErrors.Unhandled);
        }
        catch (Exception)
        {
            return ServiceAnswer.Error(ClockServiceErrors.Unhandled);
        }
    }
}

/// <summary>An <see cref="IClockService"/> that answers every operation with a default.</summary>
/// <remarks>For running a Caldril program with no real service behind it.</remarks>
public class ClockServiceStub : IClockService
{
    public virtual ValueTask<long> NowMsAsync(CancellationToken cancellationToken) =>
        ValueTask.FromResult<long>(0L);

    public virtual ValueTask<long> WallMsAsync(CancellationToken cancellationToken) =>
        ValueTask.FromResult<long>(0L);
}
