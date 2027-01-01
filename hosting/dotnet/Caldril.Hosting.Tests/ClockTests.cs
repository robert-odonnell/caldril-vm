using System.Buffers.Binary;
using Caldril.Hosting.Services;

namespace Caldril.Hosting.Tests;

// spec: CONTRACT-SERVICE-004(5)
public sealed class ClockTests
{
    private sealed class BeforeEpoch : TimeProvider
    {
        public override DateTimeOffset GetUtcNow() => DateTimeOffset.UnixEpoch.AddTicks(-1);
    }

    [Fact]
    public async Task ClockAnswersWithSignedMilliseconds()
    {
        var clock = new ClockServiceDispatcher(new HostClock(new BeforeEpoch()));
        var answer = await clock.InvokeAsync(2, [], CancellationToken.None);
        Assert.Equal(8, answer.Bytes.Length);
        Assert.Equal(-1L, BinaryPrimitives.ReadInt64LittleEndian(answer.Bytes));
        var elapsed = await clock.InvokeAsync(1, [], CancellationToken.None);
        Assert.True(BinaryPrimitives.ReadInt64LittleEndian(elapsed.Bytes) >= 0);
    }
}
