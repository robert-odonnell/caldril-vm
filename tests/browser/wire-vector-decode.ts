// Reads the shared all-fields vector from service 66's answer.

/** @intrinsic service_request */
declare function send(grant: number, contractId: number, version: number, op: number, request: Uint8Array, deadlineMs: number): number | Uint8Array;
/** @intrinsic string_from_bytes_utf8 */
declare function decode(bytes: Uint8Array): string;

const response = send(66, 123, 1, 1, new Uint8Array(0), 0);
if (typeof response === "number") throw new Error(`error ${response}`);
const answer = response;
const view = new DataView(answer.buffer);
let at = 0;
function int(): number { at += 4; return view.getInt32(at - 4, true); }
function bytes(): Uint8Array { const size = int(); at += size; return answer.slice(at - size, at); }

console.log(int());
at += 8; console.log(view.getBigInt64(at - 8, true));
at += 4; console.log(view.getFloat32(at - 4, true));
at += 8; console.log(view.getFloat64(at - 8, true));
console.log(decode(bytes()));
console.log(bytes().join(" "));
console.log(`"${decode(bytes())}"`);
const rows: string[] = [];
for (let left = int(); left > 0; left--) {
    const row: number[] = [];
    for (let cells = int(); cells > 0; cells--) row.push(int());
    rows.push(`[${row.join(" ")}]`);
}
console.log(rows.join(" "));
console.log(decode(bytes()), at === answer.length);
