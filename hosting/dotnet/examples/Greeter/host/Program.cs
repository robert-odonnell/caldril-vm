using Greeter.Host.Services;
using Caldril.Hosting;
using Caldril.Hosting.Services;

namespace Greeter.Host;

// A .NET host for a program, exposing a service of its own.
//
// `greeter` is not a service this project defines. It exists because this host
// registered a contract for kind 16, and the program's client was
// written to that same contract. Neither the compiler nor the machine
// knows what a greeter is.
//
// The host also implements the console, which is a service the project does
// define: the same generated shape serves both, because a reserved service and
// a host-defined one differ only in who wrote the contract.
internal static class Program
{
    private static int Main(string[] args)
    {
        if (args.Length < 1)
        {
            Console.Error.WriteLine("usage: Greeter.Host <program.rmod> [module-directory...]");
            return 2;
        }

        // The example runs beside a build tree rather than from a package, so it
        // opts in to finding caldril_host where RILL_HOST_DIR says.
        RillRuntime.UseEnvironmentDirectory();
        using var machine = RillMachine.Create();
        machine.LoadProgram(args[0], args[1..]);
        machine.SelectEntry();

        // A service is registered with the contract it answers, and then
        // granted. Without the grant the program cannot reach it at all, which
        // is the whole point: the host decides, not the program.
        var greeter = new GreeterServiceDispatcher(new GreeterService());
        machine.RegisterService(greeter);
        machine.GrantRoot(greeter);

        var console = new ConsoleServiceDispatcher(new SystemConsole());
        machine.RegisterService(console);
        machine.GrantRoot(console);

        var exit = machine.Run();
        if (exit.Status != RillExitStatus.Returned)
        {
            Console.Error.WriteLine(exit.Report);
            return 1;
        }
        return exit.Value;
    }
}

// The service behind kind 16. An ordinary object: the generated dispatcher
// decodes the wire and calls it, so nothing here mentions bytes, capabilities
// or the machine.
internal sealed class GreeterService : IGreeterService
{
    private int greeted;

    public ValueTask<string> GreetAsync(string name, CancellationToken cancellationToken)
    {
        // Answering with one of the contract's own error codes is a throw; the
        // program sees an ordinary failed result, not a trap.
        if (string.IsNullOrWhiteSpace(name))
            throw new ServiceErrorException(GreeterServiceErrors.EmptyName);

        Interlocked.Increment(ref greeted);
        return ValueTask.FromResult($"Hello, {name}, from .NET");
    }

    public ValueTask<int> GreetedAsync(CancellationToken cancellationToken) =>
        ValueTask.FromResult(Volatile.Read(ref greeted));

    // A record arrives as a record. Nothing here counts bytes or walks a
    // cursor: the guests came across as a list of two-field records and the
    // generated dispatcher rebuilt them before this was called.
    public ValueTask<string> GreetPartyAsync(Party party, CancellationToken cancellationToken)
    {
        if (string.IsNullOrWhiteSpace(party.Host))
            throw new ServiceErrorException(GreeterServiceErrors.EmptyName);

        seated = party.Guests;
        var names = string.Join(", ", party.Guests.Select(guest => $"{guest.Name} at {guest.Seat}"));
        return ValueTask.FromResult($"{party.Host} welcomes {names}");
    }

    public ValueTask<IReadOnlyList<Guest>> SeatingAsync(CancellationToken cancellationToken) =>
        ValueTask.FromResult(Volatile.Read(ref seated));

    public ValueTask<Nested> EchoNestedAsync(Nested value, CancellationToken cancellationToken) =>
        ValueTask.FromResult(value);

    private IReadOnlyList<Guest> seated = [];
}

// The console, implemented against the contract this project publishes for
// kind 1. A host gets no standard services for free; it provides them, or the
// program cannot print.
internal sealed class SystemConsole : IConsoleService
{
    public ValueTask WriteAsync(string text, CancellationToken cancellationToken)
    {
        Console.Out.Write(text);
        return ValueTask.CompletedTask;
    }

    public ValueTask WriteLineAsync(string text, CancellationToken cancellationToken)
    {
        Console.Out.WriteLine(text);
        return ValueTask.CompletedTask;
    }

    // SERVICE-IO-001(1)
    public ValueTask WriteErrorLineAsync(string text, CancellationToken cancellationToken)
    {
        try
        {
            Console.Error.WriteLine(text);
        }
        catch (IOException)
        {
            throw new ServiceErrorException(ConsoleServiceErrors.IoFailed);
        }
        return ValueTask.CompletedTask;
    }

    public ValueTask WriteByteAsync(int value, CancellationToken cancellationToken)
    {
        Console.Out.Write((char)value);
        return ValueTask.CompletedTask;
    }

    public ValueTask<string> ReadLineAsync(CancellationToken cancellationToken) =>
        ValueTask.FromResult(Console.In.ReadLine() ?? string.Empty);

    public ValueTask<int> CanReadAsync(CancellationToken cancellationToken) =>
        ValueTask.FromResult(Console.In.Peek() >= 0 ? 1 : 0);

    public ValueTask<int> TryReadCharAsync(CancellationToken cancellationToken) =>
        ValueTask.FromResult(Console.In.Read());
}
