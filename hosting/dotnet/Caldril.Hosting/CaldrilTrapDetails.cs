using System.Collections.Immutable;
using System.Text.Json.Serialization;

namespace Caldril.Hosting;

/// <summary>Module-supplied debug information for a half-open source span in UTF-8 bytes.</summary>
public sealed record RillSourceSpan(string File, uint Start, uint End);

/// <summary>The continuation of an async join, or of a caller still waiting on a handoff (CONTRACT-HOST-004(7)), including its source when available.</summary>
public sealed record RillTrapResume(uint Pc, RillSourceSpan? Source);

/// <summary>A trap or call site, or an async join or a caller still waiting on a handoff when <see cref="Resume"/> is present.</summary>
public sealed record RillTrapFrame(string Module, string Function, uint Pc,
    RillSourceSpan? Source, RillTrapResume? Resume);

/// <summary>A trap's frames in innermost-first order, with any truncation marked.</summary>
public record RillTrapDetails(ImmutableArray<RillTrapFrame> Frames, bool Truncated)
{
    /// <summary>The display name, when supplied by the VM.</summary>
    public string? Name { get; init; }

    /// <summary>The trap code number, when supplied by the VM.</summary>
    public uint? Code { get; init; }

    /// <summary>The bounded trap message, when supplied by the VM.</summary>
    public string? Message { get; init; }

    /// <summary>The isolate joined by the exception that ended this isolate, if any.</summary>
    public uint? Joined { get; init; }

    /// <inheritdoc/>
    public virtual bool Equals(RillTrapDetails? other) =>
        other is not null && EqualityContract == other.EqualityContract && Truncated == other.Truncated &&
        Name == other.Name &&
        Code == other.Code && Message == other.Message && Joined == other.Joined &&
        Frames.AsSpan().SequenceEqual(other.Frames.AsSpan());

    /// <inheritdoc/>
    public override int GetHashCode()
    {
        var hash = new HashCode();
        hash.Add(EqualityContract);
        hash.Add(Truncated);
        hash.Add(Name);
        hash.Add(Code);
        hash.Add(Message);
        hash.Add(Joined);
        foreach (var frame in Frames.AsSpan())
            hash.Add(frame);
        return hash.ToHashCode();
    }
}

/// <summary>A live trap record with the trapped isolate and its spawner.</summary>
/// <param name="Isolate">The diagnostic identifier of the trapped isolate.</param>
/// <param name="Parent">The spawner's identifier, or null for the root.</param>
public sealed record RillTrapRecord(uint Isolate, uint? Parent, ImmutableArray<RillTrapFrame> Frames,
    bool Truncated)
    : RillTrapDetails(Frames, Truncated);

/// <summary>A VM load refusal with a stable code and optional facts about the failure.</summary>
public sealed record RillLoadDetails(string Code, string Stage, string? Module, string? Origin,
    string Message, IReadOnlyDictionary<string, string>? Data);

[JsonSourceGenerationOptions(PropertyNamingPolicy = JsonKnownNamingPolicy.CamelCase)]
[JsonSerializable(typeof(RillTrapDetails))]
[JsonSerializable(typeof(RillTrapRecord))]
[JsonSerializable(typeof(RillLoadDetails))]
internal sealed partial class TrapDetailsJsonContext : JsonSerializerContext;
