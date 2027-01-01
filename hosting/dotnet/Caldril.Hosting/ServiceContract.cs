using System.Threading;
using System.Threading.Tasks;

namespace Caldril.Hosting;

/// <summary>Rights a service binding may carry (VM-CAPABILITIES).</summary>
/// <remarks>
/// Service rights share one bit space with mailbox rights; delegate means the
/// same for both. Rights are coarse by design: a service that needs a finer
/// split registers as two kinds rather than growing scopes.
/// </remarks>
public static class ServiceRights
{
    public const uint Delegate = 1u << 2;
    public const uint Invoke = 1u << 4;
    public const uint Read = 1u << 5;
    public const uint Write = 1u << 6;
}

/// <summary>Reserved service error codes.</summary>
public static class ServiceErrors
{
    /// <summary>
    /// An operation threw something its contract does not name. Reserved, so
    /// no contract may use this code for an error of its own.
    /// </summary>
    public const int Unhandled = int.MaxValue;
}

/// <summary>What the provider promises if a host loses the outcome of a recorded request.</summary>
public enum ServiceRecovery
{
    /// <summary>Require an operator to supply the outcome.</summary>
    None,
    /// <summary>Issuing this request again has no external side effects.</summary>
    ReadOnly,
    /// <summary>The provider deduplicates requests under a stable operation ID.</summary>
    IdempotentById,
    /// <summary>Look up the outcome by ID. A missing outcome requires reconciliation.</summary>
    QueryableById,
}

/// <summary>One operation a service answers.</summary>
/// <param name="Op">The operation number on the wire.</param>
/// <param name="AnyOfRights">
/// The calling binding must hold at least one of these, or the request traps
/// GrantMissing before the service sees it.
/// </param>
/// <param name="Waits">
/// Whether other fibers of the calling isolate run until the answer arrives.
/// Otherwise the request holds the isolate's turn (VM-FIBER-013).
/// </param>
public readonly record struct ServiceOperationDescriptor(uint Op, uint AnyOfRights, bool Waits = false)
{
    /// <summary>Defaults to manual reconciliation. A right to read alone makes no retry promise.</summary>
    public ServiceRecovery Recovery { get; init; }
}

/// <summary>What a service promises, as the machine registers it.</summary>
/// <remarks>
/// The machine keeps no admission table of its own: this is
/// the admission table for the kind. A service kind means whatever the host
/// that registered it says it means.
/// </remarks>
public sealed record ServiceContractDescriptor(
    byte Kind,
    uint ContractId,
    uint Version,
    uint RightsDomain,
    IReadOnlyList<ServiceOperationDescriptor> Operations);

/// <summary>A service's answer to one request: response bytes, or an error code.</summary>
public readonly struct ServiceAnswer
{
    private ServiceAnswer(byte[] bytes, int code)
    {
        Bytes = bytes;
        Code = code;
    }

    /// <summary>The response bytes, empty when <see cref="Code"/> is set.</summary>
    public byte[] Bytes { get; }

    /// <summary>A positive contract error code, or zero for a response.</summary>
    public int Code { get; }

    public bool IsError => Code != 0;

    public static ServiceAnswer Response(byte[] bytes) => new(bytes, 0);

    public static ServiceAnswer Error(int code) => new([], code);
}

/// <summary>Decodes requests for one service kind and calls its implementation.</summary>
/// <remarks>Generated per contract by caldril-servicegen.</remarks>
public interface IServiceDispatcher
{
    /// <summary>The contract this dispatcher answers, for registration.</summary>
    ServiceContractDescriptor Contract { get; }

    /// <summary>
    /// Answers one request. Never throws: everything an operation can raise is
    /// turned into an error code, because a managed exception escaping the
    /// machine's callback would end the process.
    /// </summary>
    ValueTask<ServiceAnswer> InvokeAsync(uint op, byte[] request, CancellationToken cancellationToken);
}

/// <summary>Answers the current request with one of its contract's error codes.</summary>
public sealed class ServiceErrorException : Exception
{
    public ServiceErrorException(int code)
        : base($"the service answered with error {code}") => Code = code;

    public ServiceErrorException(int code, string message) : base(message) => Code = code;

    /// <summary>A positive error code from the service's own contract.</summary>
    public int Code { get; }
}

/// <summary>A request whose bytes do not match the contract's layout.</summary>
public sealed class ServiceRequestFormatException : Exception
{
    public ServiceRequestFormatException(string message) : base(message) { }
}
