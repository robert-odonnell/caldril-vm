/** @intrinsic service_request */
declare function send(grant: number, contractId: number, version: number, op: number, request: Uint8Array, deadlineMs: number): number | Uint8Array;

// 12 when the request held its turn, 21 when the other fiber ran during it.
let order = 0;
const other = Promise.resolve().then(() => { order = order * 10 + 2; });
if (typeof send(66, 123, 1, 1, new Uint8Array(0), 0) === "number") throw new Error("request");
order = order * 10 + 1;
await other;
console.log(order);
