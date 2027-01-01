namespace Caldril.Hosting.Services;

// spec: CONTRACT-SERVICE-004(5)
/// <summary>Register with ClockServiceDispatcher. Tests may supply a UTC clock.</summary>
public sealed class HostClock(TimeProvider? wall = null) : IClockService
{
    public ValueTask<long> NowMsAsync(CancellationToken cancellationToken) =>
        ValueTask.FromResult(Environment.TickCount64);

    public ValueTask<long> WallMsAsync(CancellationToken cancellationToken) =>
        ValueTask.FromResult((wall ?? TimeProvider.System).GetUtcNow().ToUnixTimeMilliseconds());
}
