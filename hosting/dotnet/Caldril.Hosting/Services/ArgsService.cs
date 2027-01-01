// The args world service, for a .NET host.
//
// Generated from the args service contract by
// Caldril.ServiceGen. Do not edit.

using System;
using System.Threading;
using System.Threading.Tasks;

namespace Caldril.Hosting.Services;

// Error codes this service may answer with. A service answers only
// these; anything else an operation throws becomes Unhandled.
public static class ArgsServiceErrors
{
    public const int BadRequest = 1;
    /// <summary>An operation threw something this contract does not name.</summary>
    public const int Unhandled = ServiceErrors.Unhandled;
}

/// <summary>The args service, as a .NET host implements it.</summary>
/// <remarks>
/// Every operation is asynchronous because the machine calls it on an
/// isolate thread that must not block. Throw
/// <see cref="ServiceErrorException"/> to answer with one of
/// <see cref="ArgsServiceErrors"/>; anything else becomes
/// <see cref="ArgsServiceErrors.Unhandled"/>. The cancellation token fires
/// when the requester stops waiting, so long work should observe it.
/// </remarks>
public interface IArgsService
{
    ValueTask<int> CountAsync(CancellationToken cancellationToken);
    ValueTask<string> GetAsync(int index, CancellationToken cancellationToken);
}

/// <summary>Decodes args requests and calls an <see cref="IArgsService"/>.</summary>
public sealed class ArgsServiceDispatcher : IServiceDispatcher
{
    /// <summary>The service kind this contract is registered under.</summary>
    public const byte Kind = 4;

    /// <summary>FNV-1a of "rill.service.args".</summary>
    public const uint ContractId = 1005082872u;

    public const uint Version = 2u;

    private readonly IArgsService service;

    public ArgsServiceDispatcher(IArgsService service) =>
        this.service = service ?? throw new ArgumentNullException(nameof(service));

    public ServiceContractDescriptor Contract { get; } = new(
        Kind,
        ContractId,
        Version,
        ServiceRights.Invoke | ServiceRights.Delegate,
        [
            new(1u, ServiceRights.Invoke),  // count
            new(2u, ServiceRights.Invoke),  // get
        ]);

    public async ValueTask<ServiceAnswer> InvokeAsync(
        uint op, byte[] request, CancellationToken cancellationToken)
    {
        var decodingRequest = false;
        try
        {
            switch (op)
            {
                case 1u:
                {
                    var result = await service.CountAsync(cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    writer.WriteInt32(result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                case 2u:
                {
                    decodingRequest = true;
                    var reader = new ServiceReader(request);
                    var index = reader.ReadInt32();
                    decodingRequest = false;
                    var result = await service.GetAsync(index, cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    writer.WriteString(result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                default:
                    // The machine admits only operations this contract
                    // declares, so reaching here means the dispatcher and
                    // the registered contract disagree.
                    return ServiceAnswer.Error(ArgsServiceErrors.Unhandled);
            }
        }
        // SERVICE-IO-004(2): malformed wire fields use the contract's BadRequest.
        catch (ServiceRequestFormatException) when (decodingRequest)
        {
            return ServiceAnswer.Error(ArgsServiceErrors.BadRequest);
        }
        catch (ServiceErrorException failure)
        {
            return ServiceAnswer.Error(failure.Code);
        }
        catch (OperationCanceledException)
        {
            // The requester already stopped waiting; the machine has
            // ended the request and discards whatever arrives.
            return ServiceAnswer.Error(ArgsServiceErrors.Unhandled);
        }
        catch (Exception)
        {
            return ServiceAnswer.Error(ArgsServiceErrors.Unhandled);
        }
    }
}

/// <summary>An <see cref="IArgsService"/> that answers every operation with a default.</summary>
/// <remarks>For running a Caldril program with no real service behind it.</remarks>
public class ArgsServiceStub : IArgsService
{
    public virtual ValueTask<int> CountAsync(CancellationToken cancellationToken) =>
        ValueTask.FromResult<int>(0);

    public virtual ValueTask<string> GetAsync(int index, CancellationToken cancellationToken) =>
        ValueTask.FromResult<string>(string.Empty);
}
