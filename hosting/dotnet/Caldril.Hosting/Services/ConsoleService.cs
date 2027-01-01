// The console world service, for a .NET host.
//
// Generated from the console service contract by
// Caldril.ServiceGen. Do not edit.

using System;
using System.Threading;
using System.Threading.Tasks;

namespace Caldril.Hosting.Services;

// Error codes this service may answer with. A service answers only
// these; anything else an operation throws becomes Unhandled.
public static class ConsoleServiceErrors
{
    public const int IoFailed = 1;
    public const int BadRequest = 2;
    /// <summary>An operation threw something this contract does not name.</summary>
    public const int Unhandled = ServiceErrors.Unhandled;
}

/// <summary>The console service, as a .NET host implements it.</summary>
/// <remarks>
/// Every operation is asynchronous because the machine calls it on an
/// isolate thread that must not block. Throw
/// <see cref="ServiceErrorException"/> to answer with one of
/// <see cref="ConsoleServiceErrors"/>; anything else becomes
/// <see cref="ConsoleServiceErrors.Unhandled"/>. The cancellation token fires
/// when the requester stops waiting, so long work should observe it.
/// </remarks>
public interface IConsoleService
{
    ValueTask WriteAsync(string text, CancellationToken cancellationToken);
    ValueTask WriteLineAsync(string text, CancellationToken cancellationToken);
    ValueTask WriteByteAsync(int value, CancellationToken cancellationToken);
    ValueTask<string> ReadLineAsync(CancellationToken cancellationToken);
    ValueTask<int> CanReadAsync(CancellationToken cancellationToken);
    ValueTask<int> TryReadCharAsync(CancellationToken cancellationToken);
    ValueTask WriteErrorLineAsync(string text, CancellationToken cancellationToken);
}

/// <summary>Decodes console requests and calls an <see cref="IConsoleService"/>.</summary>
public sealed class ConsoleServiceDispatcher : IServiceDispatcher
{
    /// <summary>The service kind this contract is registered under.</summary>
    public const byte Kind = 1;

    /// <summary>FNV-1a of "rill.service.console".</summary>
    public const uint ContractId = 1999118142u;

    public const uint Version = 3u;

    private readonly IConsoleService service;

    public ConsoleServiceDispatcher(IConsoleService service) =>
        this.service = service ?? throw new ArgumentNullException(nameof(service));

    public ServiceContractDescriptor Contract { get; } = new(
        Kind,
        ContractId,
        Version,
        ServiceRights.Read | ServiceRights.Write | ServiceRights.Delegate,
        [
            new(1u, ServiceRights.Write),  // write
            new(2u, ServiceRights.Write),  // writeLine
            new(3u, ServiceRights.Write),  // writeByte
            new(4u, ServiceRights.Read, Waits: true),  // readLine
            new(5u, ServiceRights.Read),  // canRead
            new(6u, ServiceRights.Read),  // tryReadChar
            new(7u, ServiceRights.Write),  // writeErrorLine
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
                    decodingRequest = true;
                    var reader = new ServiceReader(request);
                    var text = reader.ReadString();
                    decodingRequest = false;
                    await service.WriteAsync(text, cancellationToken).ConfigureAwait(false);
                    return ServiceAnswer.Response([]);
                }

                case 2u:
                {
                    decodingRequest = true;
                    var reader = new ServiceReader(request);
                    var text = reader.ReadString();
                    decodingRequest = false;
                    await service.WriteLineAsync(text, cancellationToken).ConfigureAwait(false);
                    return ServiceAnswer.Response([]);
                }

                case 3u:
                {
                    decodingRequest = true;
                    var reader = new ServiceReader(request);
                    var value = reader.ReadInt32();
                    decodingRequest = false;
                    await service.WriteByteAsync(value, cancellationToken).ConfigureAwait(false);
                    return ServiceAnswer.Response([]);
                }

                case 4u:
                {
                    var result = await service.ReadLineAsync(cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    writer.WriteString(result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                case 5u:
                {
                    var result = await service.CanReadAsync(cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    writer.WriteInt32(result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                case 6u:
                {
                    var result = await service.TryReadCharAsync(cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    writer.WriteInt32(result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                case 7u:
                {
                    decodingRequest = true;
                    var reader = new ServiceReader(request);
                    var text = reader.ReadString();
                    decodingRequest = false;
                    await service.WriteErrorLineAsync(text, cancellationToken).ConfigureAwait(false);
                    return ServiceAnswer.Response([]);
                }

                default:
                    // The machine admits only operations this contract
                    // declares, so reaching here means the dispatcher and
                    // the registered contract disagree.
                    return ServiceAnswer.Error(ConsoleServiceErrors.Unhandled);
            }
        }
        // SERVICE-IO-004(2): malformed wire fields use the contract's BadRequest.
        catch (ServiceRequestFormatException) when (decodingRequest)
        {
            return ServiceAnswer.Error(ConsoleServiceErrors.BadRequest);
        }
        catch (ServiceErrorException failure)
        {
            return ServiceAnswer.Error(failure.Code);
        }
        catch (OperationCanceledException)
        {
            // The requester already stopped waiting; the machine has
            // ended the request and discards whatever arrives.
            return ServiceAnswer.Error(ConsoleServiceErrors.Unhandled);
        }
        catch (Exception)
        {
            return ServiceAnswer.Error(ConsoleServiceErrors.Unhandled);
        }
    }
}

/// <summary>An <see cref="IConsoleService"/> that answers every operation with a default.</summary>
/// <remarks>For running a Caldril program with no real service behind it.</remarks>
public class ConsoleServiceStub : IConsoleService
{
    public virtual ValueTask WriteAsync(string text, CancellationToken cancellationToken) =>
        ValueTask.CompletedTask;

    public virtual ValueTask WriteLineAsync(string text, CancellationToken cancellationToken) =>
        ValueTask.CompletedTask;

    public virtual ValueTask WriteByteAsync(int value, CancellationToken cancellationToken) =>
        ValueTask.CompletedTask;

    public virtual ValueTask<string> ReadLineAsync(CancellationToken cancellationToken) =>
        ValueTask.FromResult<string>(string.Empty);

    public virtual ValueTask<int> CanReadAsync(CancellationToken cancellationToken) =>
        ValueTask.FromResult<int>(0);

    public virtual ValueTask<int> TryReadCharAsync(CancellationToken cancellationToken) =>
        ValueTask.FromResult<int>(0);

    public virtual ValueTask WriteErrorLineAsync(string text, CancellationToken cancellationToken) =>
        ValueTask.CompletedTask;
}
