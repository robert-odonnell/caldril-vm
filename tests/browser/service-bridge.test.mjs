import test from 'node:test';
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { PageServiceBridge, PageServiceErrors } from '../../src/tools/browser/caldril-service-bridge.js';
import { ServiceReader, ServiceWriter, dispatcher, read, write } from '../../../caldril-compiler/src/csharp/tools/caldril-browser/wwwroot/caldril-wire.js';

test('synchronous and asynchronous responses are queued and copied', async () => {
    const bytes = new Uint8Array([1, 2, 3]);
    const bridge = new PageServiceBridge((kind, op, request) => {
        assert.equal(kind, 66);
        assert.deepEqual(request, new Uint8Array([9]));
        return op === 1 ? bytes : Promise.resolve(bytes);
    });
    bridge.start(1, 66, 1, new Uint8Array([9]));
    assert.equal(bridge.poll(1), 3);
    bytes[0] = 7;
    assert.equal(bridge.take(1)[0], 1);
    bridge.start(2, 66, 2, new Uint8Array([9]));
    assert.equal(bridge.poll(2), -1);
    await Promise.resolve();
    assert.equal(bridge.poll(2), 3);
    bridge.forget(1);
    assert.equal(bridge.poll(1), -3);
});

test('large responses grow beyond 64KB; exceeding the declared limit is distinct', () => {
    const large = new Uint8Array(100_000).fill(17);
    const bridge = new PageServiceBridge(() => large);
    bridge.start(1, 66, 1, new Uint8Array());
    assert.equal(bridge.poll(1), large.length);
    assert.deepEqual(bridge.take(1), large);
    const limited = new PageServiceBridge(() => large, 99_999);
    limited.start(1, 66, 1, new Uint8Array());
    assert.equal(limited.error(1), PageServiceErrors.responseTooLarge);
});

test('missing dispatchers, thrown and rejected calls, and malformed answers are contained', async () => {
    for (const dispatch of [undefined, () => undefined, () => { throw Error('bad'); }, () => Promise.reject(Error('bad'))]) {
        const bridge = new PageServiceBridge(dispatch);
        bridge.start(1, 66, 1, new Uint8Array());
        await Promise.resolve();
        assert.equal(bridge.error(1), PageServiceErrors.unhandled);
    }
    for (const answer of [4, [], { error: -1 }, { response: 'bad' }]) {
        const bridge = new PageServiceBridge(() => answer);
        bridge.start(1, 66, 1, new Uint8Array());
        assert.equal(bridge.error(1), PageServiceErrors.invalidResponse);
    }
    const bridge = new PageServiceBridge(() => ({ error: 27 }));
    bridge.start(1, 66, 1, new Uint8Array());
    assert.equal(bridge.error(1), 27);
});

test('late completions cannot resurrect canceled entries or corrupt a reused id', async () => {
    let finish;
    const bridge = new PageServiceBridge(() => new Promise(resolve => { finish = resolve; }));
    bridge.start(1, 66, 1, new Uint8Array());
    const previous = finish;
    bridge.clear();
    bridge.start(1, 66, 1, new Uint8Array());
    previous(new Uint8Array([9]));
    await Promise.resolve();
    assert.equal(bridge.poll(1), -1);
    finish(new Uint8Array([2]));
    await Promise.resolve();
    assert.deepEqual(bridge.take(1), new Uint8Array([2]));
});

test('table dispatcher awaits values and handles decode, call and encode failures', async () => {
    const dispatch = dispatcher({
        1: { request: [read.i32], call: async x => x + 1, response: write.i32 },
        2: { request: [], call: async () => { throw Error(); } },
        3: { request: [], call: () => 1, response: () => { throw Error(); } },
    });
    const writer = new ServiceWriter();
    writer.writeI32(41);
    assert.equal(new ServiceReader(await dispatch(1, writer.toBytes())).readI32(), 42);
    assert.deepEqual(await dispatch(1, new Uint8Array()), { error: 1 });
    assert.deepEqual(await dispatch(2, new Uint8Array()), { error: 3 });
    assert.deepEqual(await dispatch(3, new Uint8Array()), { error: PageServiceErrors.unhandled });
    assert.deepEqual(await dispatch(4, new Uint8Array()), { error: PageServiceErrors.unhandled });
});

const vectors = JSON.parse(await readFile(new URL('../../../../spec/60-contracts-and-host-profiles/service-wire-vectors.json', import.meta.url), 'utf8'));
function checkField(reader, writer, field) {
    if (field.type === 'record' || field.type === 'list') {
        if (field.type === 'list') {
            assert.equal(reader.readCount(), field.value.length);
            writer.writeCount(field.value.length);
        }
        for (const value of field.value) checkField(reader, writer, value);
        return;
    }
    const value = field.type === 'i64' ? BigInt(field.value)
        : field.type === 'bytes' ? new Uint8Array(Buffer.from(field.value, 'hex')) : field.value;
    assert.deepEqual(read[field.type](reader), value);
    write[field.type](writer, value);
}
for (const vector of vectors.vectors) {
    test(`shared wire vector: ${vector.name}`, () => {
        const bytes = new Uint8Array(Buffer.from(vector.hex, 'hex'));
        const reader = new ServiceReader(bytes);
        const writer = new ServiceWriter();
        vector.fields.forEach(field => checkField(reader, writer, field));
        assert.equal(reader.remaining, 0);
        assert.deepEqual(writer.toBytes(), bytes);
    });
}
