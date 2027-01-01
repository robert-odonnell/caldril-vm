// Sends the shared all-fields vector to service 66, and prints the answer's length or the error's code.

/** @intrinsic service_request */
declare function send(grant: number, contractId: number, version: number, op: number, request: Uint8Array, deadlineMs: number): number | Uint8Array;
/** @intrinsic string_to_bytes_utf8 */
declare function encode(text: string): Uint8Array;

const request = new Uint8Array(85);
const view = new DataView(request.buffer);
let at = 0;
function int(value: number): void { view.setInt32(at, value, true); at += 4; }
function bytes(value: Uint8Array): void { int(value.length); request.set(value, at); at += value.length; }

int(-42);
view.setBigInt64(at, -9223372036854775808n, true); at += 8;
view.setFloat32(at, 1.5, true); at += 4;
view.setFloat64(at, -0.25, true); at += 8;
bytes(encode("héllo 🌍"));
bytes(new Uint8Array([0, 1, 254, 255]));
bytes(encode(""));
int(2);
int(2); int(-42); int(73);
int(0);
bytes(encode("three deep"));

const response = send(66, 123, 1, 1, request, 0);
console.log(typeof response === "number" ? `error ${response}` : `length ${response.length}`);
