// One bridge per VM instance. Promises only publish to this queue; C++ drains
// it between steps. Forgetting an entry also invalidates its late completion.
export const PageServiceErrors = Object.freeze({
    unhandled: 0x7fffffff,
    responseTooLarge: 0x7ffffffe,
    invalidResponse: 0x7ffffffd,
});

export class PageServiceBridge {
    #dispatch;
    #entries = new Map();
    #maximum;

    constructor(dispatch, maximumResponseBytes = 64 * 1024 * 1024) {
        this.#dispatch = dispatch;
        this.#maximum = maximumResponseBytes;
    }

    start(id, kind, op, request) {
        const entry = {};
        this.#entries.set(id, entry);
        const settle = (answer) => {
            if (this.#entries.get(id) !== entry) return;
            try {
                if (answer == null) entry.error = PageServiceErrors.unhandled;
                else if (answer.error !== undefined) {
                    entry.error = Number.isInteger(answer.error) && answer.error > 0 &&
                        answer.error <= 0x7fffffff ? answer.error : PageServiceErrors.invalidResponse;
                } else {
                    const bytes = answer.response ?? answer;
                    if (!(bytes instanceof Uint8Array)) entry.error = PageServiceErrors.invalidResponse;
                    else if (bytes.byteLength > this.#maximum) entry.error = PageServiceErrors.responseTooLarge;
                    else entry.bytes = bytes.slice();
                }
            } catch { entry.error = PageServiceErrors.invalidResponse; }
        };
        try {
            const answer = this.#dispatch?.(kind, op, request);
            if (answer && typeof answer.then === 'function')
                Promise.resolve(answer).then(settle, () => settle({ error: PageServiceErrors.unhandled }));
            else settle(answer);
        } catch { settle({ error: PageServiceErrors.unhandled }); }
    }

    // -1 pending, -2 error, otherwise the exact allocation needed by C++.
    poll(id) {
        const entry = this.#entries.get(id);
        return !entry ? -3 : entry.error !== undefined ? -2 : entry.bytes?.byteLength ?? -1;
    }
    error(id) { return this.#entries.get(id)?.error ?? PageServiceErrors.unhandled; }
    take(id) { return this.#entries.get(id).bytes; }
    forget(id) { this.#entries.delete(id); }
    clear() { this.#entries.clear(); }
}
