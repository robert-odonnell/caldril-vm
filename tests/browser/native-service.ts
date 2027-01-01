// Calls the echo service native_service_module.cpp registers as kind 200: op 1 answers with the
// request twice over. Prints the answer's length when the answer is the request repeated.

/** @intrinsic service_request */
declare function send(grant: number, contractId: number, version: number, op: number, request: Uint8Array, deadlineMs: number): number | Uint8Array;

const request = new Uint8Array([6, 0, 0, 0, 110, 97, 116, 105, 118, 101]);
const answer = send(200, 4242, 1, 1, request, 0);
if (typeof answer === "number") throw new Error(`error ${answer}`);
if (answer.join() !== [...request, ...request].join()) throw new Error("not the request twice");
console.log(answer.length);
