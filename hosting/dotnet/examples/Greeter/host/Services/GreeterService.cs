// The greeter world service, for a .NET host.
//
// Generated from the greeter service contract by
// Caldril.ServiceGen. Do not edit.

using System;
using System.Collections.Generic;
using System.Threading;
using System.Threading.Tasks;
using Caldril.Hosting;

namespace Greeter.Host.Services;

// Error codes this service may answer with. A service answers only
// these; anything else an operation throws becomes Unhandled.
public static class GreeterServiceErrors
{
    public const int EmptyName = 1;
    /// <summary>An operation threw something this contract does not name.</summary>
    public const int Unhandled = ServiceErrors.Unhandled;
}

/// <summary>The greeter service, as a .NET host implements it.</summary>
/// <remarks>
/// Every operation is asynchronous because the machine calls it on an
/// isolate thread that must not block. Throw
/// <see cref="ServiceErrorException"/> to answer with one of
/// <see cref="GreeterServiceErrors"/>; anything else becomes
/// <see cref="GreeterServiceErrors.Unhandled"/>. The cancellation token fires
/// when the requester stops waiting, so long work should observe it.
/// </remarks>
public interface IGreeterService
{
    ValueTask<string> GreetAsync(string name, CancellationToken cancellationToken);
    ValueTask<int> GreetedAsync(CancellationToken cancellationToken);
    ValueTask<string> GreetPartyAsync(Party party, CancellationToken cancellationToken);
    ValueTask<IReadOnlyList<Guest>> SeatingAsync(CancellationToken cancellationToken);
    ValueTask<Nested> EchoNestedAsync(Nested value, CancellationToken cancellationToken);
}

/// <summary>The greeter contract's Guest record.</summary>
public sealed record Guest(string Name, int Seat);

/// <summary>The greeter contract's Party record.</summary>
public sealed record Party(string Host, IReadOnlyList<Guest> Guests);

/// <summary>The greeter contract's Inner record.</summary>
public sealed record Inner(string Label);

/// <summary>The greeter contract's Middle record.</summary>
public sealed record Middle(Inner Inner);

/// <summary>The greeter contract's Nested record.</summary>
public sealed record Nested(Middle Middle, IReadOnlyList<IReadOnlyList<int>> Rows);

/// <summary>Reads and writes the greeter contract's record types.</summary>
public static class GreeterServiceWire
{
    public static Guest ReadGuest(ref ServiceReader reader) =>
        new(reader.ReadString(), reader.ReadInt32());

    public static void WriteGuest(ServiceWriter writer, Guest value)
    {
        writer.WriteString(value.Name);
        writer.WriteInt32(value.Seat);
    }

    public static IReadOnlyList<Guest> ReadGuestList(ref ServiceReader reader)
    {
        var count = reader.ReadCount();
        var values = new Guest[count];
        for (var index = 0; index < count; index++)
            values[index] = ReadGuest(ref reader);
        return values;
    }

    public static void WriteGuestList(ServiceWriter writer, IReadOnlyList<Guest> value)
    {
        writer.WriteCount(value.Count);
        foreach (var element in value)
            WriteGuest(writer, element);
    }

    public static Party ReadParty(ref ServiceReader reader) =>
        new(reader.ReadString(), ReadGuestList(ref reader));

    public static void WriteParty(ServiceWriter writer, Party value)
    {
        writer.WriteString(value.Host);
        WriteGuestList(writer, value.Guests);
    }

    public static Inner ReadInner(ref ServiceReader reader) =>
        new(reader.ReadString());

    public static void WriteInner(ServiceWriter writer, Inner value)
    {
        writer.WriteString(value.Label);
    }

    public static Middle ReadMiddle(ref ServiceReader reader) =>
        new(ReadInner(ref reader));

    public static void WriteMiddle(ServiceWriter writer, Middle value)
    {
        WriteInner(writer, value.Inner);
    }

    public static IReadOnlyList<int> ReadI32List(ref ServiceReader reader)
    {
        var count = reader.ReadCount();
        var values = new int[count];
        for (var index = 0; index < count; index++)
            values[index] = reader.ReadInt32();
        return values;
    }

    public static void WriteI32List(ServiceWriter writer, IReadOnlyList<int> value)
    {
        writer.WriteCount(value.Count);
        foreach (var element in value)
            writer.WriteInt32(element);
    }

    public static IReadOnlyList<IReadOnlyList<int>> ReadI32ListList(ref ServiceReader reader)
    {
        var count = reader.ReadCount();
        var values = new IReadOnlyList<int>[count];
        for (var index = 0; index < count; index++)
            values[index] = ReadI32List(ref reader);
        return values;
    }

    public static void WriteI32ListList(ServiceWriter writer, IReadOnlyList<IReadOnlyList<int>> value)
    {
        writer.WriteCount(value.Count);
        foreach (var element in value)
            WriteI32List(writer, element);
    }

    public static Nested ReadNested(ref ServiceReader reader) =>
        new(ReadMiddle(ref reader), ReadI32ListList(ref reader));

    public static void WriteNested(ServiceWriter writer, Nested value)
    {
        WriteMiddle(writer, value.Middle);
        WriteI32ListList(writer, value.Rows);
    }
}

/// <summary>Decodes greeter requests and calls an <see cref="IGreeterService"/>.</summary>
public sealed class GreeterServiceDispatcher : IServiceDispatcher
{
    /// <summary>The service kind this contract is registered under.</summary>
    public const byte Kind = 16;

    /// <summary>FNV-1a of "rill.service.greeter".</summary>
    public const uint ContractId = 1841714129u;

    public const uint Version = 3u;

    private readonly IGreeterService service;

    public GreeterServiceDispatcher(IGreeterService service) =>
        this.service = service ?? throw new ArgumentNullException(nameof(service));

    public ServiceContractDescriptor Contract { get; } = new(
        Kind,
        ContractId,
        Version,
        ServiceRights.Invoke | ServiceRights.Delegate,
        [
            new(1u, ServiceRights.Invoke),  // greet
            new(2u, ServiceRights.Invoke),  // greeted
            new(3u, ServiceRights.Invoke),  // greetParty
            new(4u, ServiceRights.Invoke),  // seating
            new(5u, ServiceRights.Invoke),  // echoNested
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
                    var reader = new ServiceReader(request);
                    var name = reader.ReadString();
                    var result = await service.GreetAsync(name, cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    writer.WriteString(result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                case 2u:
                {
                    var result = await service.GreetedAsync(cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    writer.WriteInt32(result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                case 3u:
                {
                    var reader = new ServiceReader(request);
                    var party = GreeterServiceWire.ReadParty(ref reader);
                    var result = await service.GreetPartyAsync(party, cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    writer.WriteString(result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                case 4u:
                {
                    var result = await service.SeatingAsync(cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    GreeterServiceWire.WriteGuestList(writer, result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                case 5u:
                {
                    var reader = new ServiceReader(request);
                    var value = GreeterServiceWire.ReadNested(ref reader);
                    var result = await service.EchoNestedAsync(value, cancellationToken).ConfigureAwait(false);
                    var writer = new ServiceWriter();
                    GreeterServiceWire.WriteNested(writer, result);
                    return ServiceAnswer.Response(writer.ToArray());
                }

                default:
                    // The machine admits only operations this contract
                    // declares, so reaching here means the dispatcher and
                    // the registered contract disagree.
                    return ServiceAnswer.Error(GreeterServiceErrors.Unhandled);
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
            return ServiceAnswer.Error(GreeterServiceErrors.Unhandled);
        }
        catch (Exception)
        {
            return ServiceAnswer.Error(GreeterServiceErrors.Unhandled);
        }
    }
}

/// <summary>An <see cref="IGreeterService"/> that answers every operation with a default.</summary>
/// <remarks>For running a Caldril program with no real service behind it.</remarks>
public class GreeterServiceStub : IGreeterService
{
    public virtual ValueTask<string> GreetAsync(string name, CancellationToken cancellationToken) =>
        ValueTask.FromResult<string>(string.Empty);

    public virtual ValueTask<int> GreetedAsync(CancellationToken cancellationToken) =>
        ValueTask.FromResult<int>(0);

    public virtual ValueTask<string> GreetPartyAsync(Party party, CancellationToken cancellationToken) =>
        ValueTask.FromResult<string>(string.Empty);

    public virtual ValueTask<IReadOnlyList<Guest>> SeatingAsync(CancellationToken cancellationToken) =>
        ValueTask.FromResult<IReadOnlyList<Guest>>([]);

    public virtual ValueTask<Nested> EchoNestedAsync(Nested value, CancellationToken cancellationToken) =>
        ValueTask.FromResult<Nested>(new Nested(new Middle(new Inner(string.Empty)), []));
}
