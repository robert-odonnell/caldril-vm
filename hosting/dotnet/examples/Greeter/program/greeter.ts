// A program calling a service that exists only because a .NET host registered
// it. Kind 16 is host-defined: nothing in the compiler, the TypeScript runtime
// or the machine has heard of `greeter`, and the client beside this file is
// written to the same contract the host implements, contracts/greeter.json.
//
// Reaching it is exactly like reaching the console, because it is the same
// mechanism: a grant the host gives, and a correlated request.
import { echoNested, emptyName, greet, greeted, greetParty, seating } from "./greeter_service.ts";

// What an answer should be; an error code here ends the program.
function expect<T>(answer: T | number): T {
    if (typeof answer === "number") throw new Error(`the greeter answered error ${answer}`);
    return answer;
}

console.log(expect<string>(greet("world")));
console.log(expect<string>(greet("Caldril")));

// The service counts what it has answered, so this proves the two calls above
// reached the same .NET object rather than a fresh one each time.
const count = greeted();
console.log(`greeted ${count} times`);

// A service error is an ordinary result, not a trap: the host answers EmptyName
// and the program decides what to do about it.
if (greet("") !== emptyName) throw new Error("an empty name was greeted");
console.log("an empty name was refused");
if (count !== 2) throw new Error("the count is wrong");

// A request may carry a record, and a record may carry a list of records. The
// guests are values here, and the client packs them.
const guests = [{ name: "Ada", seat: 1 }, { name: "Grace", seat: 2 }];
console.log(expect<string>(greetParty({ host: "The house", guests })));

// And back the other way: the host answers with the list it was given, so what
// returns proves the records survived the round trip.
const seated = seating();
if (seated.length !== 2 || seated[1].name !== "Grace") throw new Error("the seating is wrong");
console.log(`seat ${seated[1].seat} is ${seated[1].name}`);

const echoed = echoNested({ middle: { inner: { label: "three deep" } }, rows: [[-42, 73], [], [99]] });
if (JSON.stringify(echoed.rows) !== "[[-42,73],[],[99]]" || echoed.middle.inner.label !== "three deep")
    throw new Error("the nested value is wrong");
console.log("nested composites round trip");
