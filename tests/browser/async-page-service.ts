/** @intrinsic service_request */
declare function send(grant: number, contractId: number, version: number, op: number, request: Uint8Array, deadlineMs: number): number | Uint8Array;

async function worker(): Promise<number> {
    const response = send(66, 123, 1, 1, new Uint8Array(0), 0);
    return typeof response === "number" ? -1 : response.length;
}

console.log(await worker() + 1);
