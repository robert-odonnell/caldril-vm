// The fs world service, for a .NET host.
//
// Generated from the fs service contract by
// Caldril.ServiceGen. Do not edit.

using System;
using System.Threading;
using System.Threading.Tasks;

namespace Caldril.Hosting.Services;

// Error codes this service may answer with. A service answers only
// these; anything else an operation throws becomes Unhandled.
public static class FileSystemServiceErrors
{
    public const int OpenFailed = 1;
    public const int Denied = 2;
    public const int InvalidHandle = 3;
    public const int IoFailed = 4;
    public const int BadRequest = 5;
    /// <summary>An operation threw something this contract does not name.</summary>
    public const int Unhandled = ServiceErrors.Unhandled;
}

/// <summary>The fs service, as a .NET host implements it.</summary>
/// <remarks>
/// Every operation is asynchronous because the machine calls it on an
/// isolate thread that must not block. Throw
/// <see cref="ServiceErrorException"/> to answer with one of
/// <see cref="FileSystemServiceErrors"/>; anything else becomes
/// <see cref="FileSystemServiceErrors.Unhandled"/>. The cancellation token fires
/// when the requester stops waiting, so long work should observe it.
/// </remarks>
public interface IFileSystemService
{
    ValueTask<int> OpenAsync(int mode, string path, CancellationToken cancellationToken);
    ValueTask CloseAsync(int handle, CancellationToken cancellationToken);
    ValueTask<byte[]> ReadAsync(int handle, int count, CancellationToken cancellationToken);
    ValueTask<int> WriteAsync(int handle, byte[] data, CancellationToken cancellationToken);
    ValueTask<int> SeekAsync(int handle, int offset, int whence, CancellationToken cancellationToken);
}

/// <summary>Decodes fs requests and calls an <see cref="IFileSystemService"/>.</summary>
public sealed class FileSystemServiceDispatcher : IServiceDispatcher
{
    /// <summary>The service kind this contract is registered under.</summary>
    public const byte Kind = 2;

    /// <summary>FNV-1a of "rill.service.fs".</summary>
    public const uint ContractId = 2512241866u;

    public const uint Version = 2u;

    private readonly IFileSystemService service;

    public FileSystemServiceDispatcher(IFileSystemService service) =>
        this.service = service ?? throw new ArgumentNullException(nameof(service));

    public ServiceContractDescriptor Contract { get; } = new(
        Kind,
        ContractId,
        Version,
        ServiceRights.Read | ServiceRights.Write | ServiceRights.Delegate,
        [
            new(1u, ServiceRights.Read | ServiceRights.Write),  // open
            new(2u, ServiceRights.Read | ServiceRights.Write),  // close
            new(3u, ServiceRights.Read),  // read
            new(4u, ServiceRights.Write),  // write
            new(5u, ServiceRights.Read | ServiceRights.Write),  // seek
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
                    var mode = reader.ReadInt32();
                    var path = reader.ReadString();
                    decodingRequest = false;
                    var result = await service.OpenAsync(mode, path, cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    writer.WriteInt32(result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                case 2u:
                {
                    decodingRequest = true;
                    var reader = new ServiceReader(request);
                    var handle = reader.ReadInt32();
                    decodingRequest = false;
                    await service.CloseAsync(handle, cancellationToken).ConfigureAwait(false);
                    return ServiceAnswer.Response([]);
                }

                case 3u:
                {
                    decodingRequest = true;
                    var reader = new ServiceReader(request);
                    var handle = reader.ReadInt32();
                    var count = reader.ReadInt32();
                    decodingRequest = false;
                    var result = await service.ReadAsync(handle, count, cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    writer.WriteBytes(result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                case 4u:
                {
                    decodingRequest = true;
                    var reader = new ServiceReader(request);
                    var handle = reader.ReadInt32();
                    var data = reader.ReadBytes();
                    decodingRequest = false;
                    var result = await service.WriteAsync(handle, data, cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    writer.WriteInt32(result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                case 5u:
                {
                    decodingRequest = true;
                    var reader = new ServiceReader(request);
                    var handle = reader.ReadInt32();
                    var offset = reader.ReadInt32();
                    var whence = reader.ReadInt32();
                    decodingRequest = false;
                    var result = await service.SeekAsync(handle, offset, whence, cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    writer.WriteInt32(result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                default:
                    // The machine admits only operations this contract
                    // declares, so reaching here means the dispatcher and
                    // the registered contract disagree.
                    return ServiceAnswer.Error(FileSystemServiceErrors.Unhandled);
            }
        }
        // SERVICE-IO-004(2): malformed wire fields use the contract's BadRequest.
        catch (ServiceRequestFormatException) when (decodingRequest)
        {
            return ServiceAnswer.Error(FileSystemServiceErrors.BadRequest);
        }
        catch (ServiceErrorException failure)
        {
            return ServiceAnswer.Error(failure.Code);
        }
        catch (OperationCanceledException)
        {
            // The requester already stopped waiting; the machine has
            // ended the request and discards whatever arrives.
            return ServiceAnswer.Error(FileSystemServiceErrors.Unhandled);
        }
        catch (Exception)
        {
            return ServiceAnswer.Error(FileSystemServiceErrors.Unhandled);
        }
    }
}

/// <summary>An <see cref="IFileSystemService"/> that answers every operation with a default.</summary>
/// <remarks>For running a Caldril program with no real service behind it.</remarks>
public class FileSystemServiceStub : IFileSystemService
{
    public virtual ValueTask<int> OpenAsync(int mode, string path, CancellationToken cancellationToken) =>
        ValueTask.FromResult<int>(0);

    public virtual ValueTask CloseAsync(int handle, CancellationToken cancellationToken) =>
        ValueTask.CompletedTask;

    public virtual ValueTask<byte[]> ReadAsync(int handle, int count, CancellationToken cancellationToken) =>
        ValueTask.FromResult<byte[]>([]);

    public virtual ValueTask<int> WriteAsync(int handle, byte[] data, CancellationToken cancellationToken) =>
        ValueTask.FromResult<int>(0);

    public virtual ValueTask<int> SeekAsync(int handle, int offset, int whence, CancellationToken cancellationToken) =>
        ValueTask.FromResult<int>(0);
}
