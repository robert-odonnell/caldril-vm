// The client of contracts/greeter.json. On the wire an i32 is 4 bytes, little-endian; a string is its
// UTF-8 length and bytes; a list is its count and items; a record is its fields in order.

/** @intrinsic service_request */
declare function send(grant: number, contractId: number, version: number, op: number, request: Uint8Array, deadlineMs: number): number | Uint8Array;
/** @intrinsic string_to_bytes_utf8 */
declare function encode(text: string): Uint8Array;
/** @intrinsic string_from_bytes_utf8 */
declare function decode(bytes: Uint8Array): string;

export interface Guest { readonly name: string; readonly seat: number; }
export interface Party { readonly host: string; readonly guests: readonly Guest[]; }
export interface Inner { readonly label: string; }
export interface Middle { readonly inner: Inner; }
export interface Nested { readonly middle: Middle; readonly rows: readonly (readonly number[])[]; }

// The error the service answers for a name with nothing in it.
export const emptyName = 1;

class Writer {
    private bytes = new Uint8Array(64);
    private count = 0;

    int(value: number): void {
        this.reserve(4);
        new DataView(this.bytes.buffer).setInt32(this.count, value, true);
        this.count += 4;
    }

    text(value: string): void {
        const encoded = encode(value);
        this.int(encoded.length);
        this.reserve(encoded.length);
        this.bytes.set(encoded, this.count);
        this.count += encoded.length;
    }

    done(): Uint8Array { return this.bytes.slice(0, this.count); }

    private reserve(more: number): void {
        if (this.count + more <= this.bytes.length) return;
        const grown = new Uint8Array((this.count + more) * 2);
        grown.set(this.bytes);
        this.bytes = grown;
    }
}

class Reader {
    private at = 0;

    constructor(private readonly bytes: Uint8Array) {}

    int(): number {
        this.at += 4;
        return new DataView(this.bytes.buffer).getInt32(this.at - 4, true);
    }

    text(): string {
        const length = this.int();
        this.at += length;
        return decode(this.bytes.slice(this.at - length, this.at));
    }
}

// The answer, or the code of the error. The host checks the kind, contract and version of each request,
// so a program built against another version of the contract is refused.
function request(op: number, body: Uint8Array): number | Uint8Array {
    return send(16, 1841714129, 3, op, body, 0);
}

// For an operation the contract gives no error.
function answer(op: number, body: Uint8Array): Reader {
    const response = request(op, body);
    if (typeof response === "number") throw new Error(`greeter operation ${op} failed with ${response}`);
    return new Reader(response);
}

export function greet(name: string): string | number {
    const body = new Writer();
    body.text(name);
    const response = request(1, body.done());
    return typeof response === "number" ? response : new Reader(response).text();
}

export function greeted(): number {
    return answer(2, new Uint8Array(0)).int();
}

export function greetParty(party: Party): string | number {
    const body = new Writer();
    body.text(party.host);
    body.int(party.guests.length);
    for (const guest of party.guests) {
        body.text(guest.name);
        body.int(guest.seat);
    }
    const response = request(3, body.done());
    return typeof response === "number" ? response : new Reader(response).text();
}

export function seating(): Guest[] {
    const reader = answer(4, new Uint8Array(0));
    const guests: Guest[] = [];
    for (let left = reader.int(); left > 0; left--) {
        const name = reader.text();
        guests.push({ name, seat: reader.int() });
    }
    return guests;
}

export function echoNested(value: Nested): Nested {
    const body = new Writer();
    body.text(value.middle.inner.label);
    body.int(value.rows.length);
    for (const row of value.rows) {
        body.int(row.length);
        for (const item of row) body.int(item);
    }
    const reader = answer(5, body.done());
    const label = reader.text();
    const rows: number[][] = [];
    for (let left = reader.int(); left > 0; left--) {
        const row: number[] = [];
        for (let items = reader.int(); items > 0; items--) row.push(reader.int());
        rows.push(row);
    }
    return { middle: { inner: { label } }, rows };
}
