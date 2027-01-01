// Run after eng/build-windows.ps1 and eng/build-wasm.ps1, or an incremental
// rill_vm_browser build. Exercises the actual Emscripten host, not a VM mock.
import test, { before } from 'node:test';
import assert from 'node:assert/strict';
import { readFile, mkdir } from 'node:fs/promises';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { fileURLToPath } from 'node:url';
import { RillRuntime } from '../../src/tools/browser/caldril-runtime.js';

const compilerPath = process.platform === 'win32' ? 'bin/caldril-compile.exe' : 'bin/caldril-compile';

const root = new URL('../../../../', import.meta.url);
const contract = { kind: 66, contractId: 123, version: 1, rightsDomain: 16 | 64 | 4,
    operations: [{ op: 1, rights: 16 }, { op: 2, rights: 64 }] };
let runtime, vm, program, decodeProgram, constantsProgram, asyncProgram, turnProgram;
function service(body, rights = 16, promised = contract) {
    const source = `export const contract = ${JSON.stringify(promised)}; ${body}`;
    return { module: `data:text/javascript;base64,${Buffer.from(source).toString('base64')}`, rights };
}
before(async () => {
    const createRillVm = (await import(new URL('../../out/build/emscripten/caldril-vm.js', import.meta.url))).default;
    vm = await createRillVm({ noInitialRun: true,
        wasmBinary: await readFile(new URL('../../out/build/emscripten/caldril-vm.wasm', import.meta.url)),
    });
    for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);
    runtime = new RillRuntime(vm, [], []);
    const scratch = new URL('.tmp/browser-tests/', root);
    await mkdir(scratch, { recursive: true });
    async function compile(name) {
        const output = new URL(`${name}.rmod`, scratch);
        await promisify(execFile)(fileURLToPath(new URL(compilerPath, root)), [
            'compile', '--level', '4', fileURLToPath(new URL(`./${name}.ts`, import.meta.url)), '--output', fileURLToPath(output),
        ], { cwd: fileURLToPath(root) });
        return new Uint8Array(await readFile(output));
    }
    program = await compile('page-service');
    decodeProgram = await compile('wire-vector-decode');
    constantsProgram = await compile('module-constants');
    asyncProgram = await compile('async-page-service');
    turnProgram = await compile('page-service-turn');
});

// The programs print what the request came to.
const print = 'console:write';

test('a page-service worker completes before its waiting caller continues', async () => {
    for (const budget of [1, 50000]) {
        const result = await runtime.run(asyncProgram, { budget, allow: print, services: [service(
            'export async function dispatch() { await new Promise(resolve => setTimeout(resolve, 5)); return new Uint8Array(41); }')] });
        assert.equal(result.error, '');
        assert.equal(result.output, '42\n');
    }
});

// VM-FIBER-013(1), CONTRACT-SERVICE-004(15)
test('a page service holds the turn, however late it answers, unless its operation waits', async () => {
    const waiting = { ...contract, operations: contract.operations.map(operation => ({ ...operation, waits: true })) };
    const inside = 'export function dispatch() { return new Uint8Array(1); }';
    const late = 'export async function dispatch() { await new Promise(resolve => setTimeout(resolve, 5)); return new Uint8Array(1); }';
    for (const [body, promised, expected] of [[inside, contract, 12], [late, contract, 12], [late, waiting, 21]]) {
        for (const budget of [1, 50000]) {
            const result = await runtime.run(turnProgram, { budget, allow: print, services: [service(body, 16, promised)] });
            assert.equal(result.error, '');
            assert.equal(result.output, `${expected}\n`);
        }
    }
});

test('module constants preserve identity and each browser run gets fresh isolate state', async () => {
    for (let run = 0; run < 2; run++) {
        const result = await runtime.run(constantsProgram);
        assert.equal(result.error, '');
        assert.equal(result.exitCode, 0);
    }
});

test('declares, registers and answers a service asynchronously above 64KB', async () => {
    const result = await runtime.run(program, { allow: print, services: [service(
        'export async function dispatch() { await new Promise(r => setTimeout(r, 5)); return new Uint8Array(100000); }')] });
    assert.equal(result.error, '');
    assert.equal(result.output, 'length 100000\n');
});

test('a program writes the shared all-fields vector', async () => {
    const vectors = JSON.parse(await readFile(new URL('spec/60-contracts-and-host-profiles/service-wire-vectors.json', root), 'utf8'));
    const expected = vectors.vectors.find(vector => vector.name === 'all-fields').hex;
    const result = await runtime.run(program, { allow: print, services: [service(`
        export function dispatch(op, request) {
            const hex = Array.from(request, b => b.toString(16).padStart(2, '0')).join('');
            return hex === '${expected}' ? new Uint8Array(42) : { error: 91 };
        }`)] });
    assert.equal(result.error, '');
    assert.equal(result.output, 'length 42\n');
});

test('a program reads the shared all-fields vector on the VM', async () => {
    const vectors = JSON.parse(await readFile(new URL('spec/60-contracts-and-host-profiles/service-wire-vectors.json', root), 'utf8'));
    const bytes = Array.from(Buffer.from(vectors.vectors.find(vector => vector.name === 'all-fields').hex, 'hex'));
    const result = await runtime.run(decodeProgram, { allow: print, services: [service(`
        export function dispatch() { return new Uint8Array(${JSON.stringify(bytes)}); }`)] });
    assert.equal(result.error, '');
    assert.equal(result.output, '-42\n-9223372036854775808n\n1.5\n-0.25\nhéllo 🌍\n0 1 254 255\n""\n[-42 73] []\nthree deep true\n');
});

test('service errors, no dispatcher and rejected promises cross as result errors', async () => {
    for (const [body, expected] of [
        ['export function dispatch() { return { error: 27 }; }', 27],
        ['', 0x7fffffff],
        ['export async function dispatch() { throw Error("failure"); }', 0x7fffffff],
        ['export function dispatch() { return { response: "bad" }; }', 0x7ffffffd],
        ['export function dispatch() { return new Uint8Array(64 * 1024 * 1024 + 1); }', 0x7ffffffe],
    ]) {
        const result = await runtime.run(program, { allow: print, services: [service(body)] });
        assert.equal(result.error, '');
        assert.equal(result.output, `error ${expected}\n`);
    }
});

test('registration grants nothing; grants are narrowed and validated', async () => {
    const body = 'export function dispatch() { return new Uint8Array(1); }';
    for (const rights of [undefined, 64]) {
        const descriptor = service(body);
        if (rights === undefined) delete descriptor.rights;
        else descriptor.rights = rights;
        const result = await runtime.run(program, { allow: 'all', services: [descriptor] });
        assert.equal(result.exitCode, 1);
        assert.match(result.error, /GrantMissing/);
    }
    await assert.rejects(runtime.run(program, { services: [service(body, 128)] }), /invalid grant/);
    // A failed declaration must not poison the next run.
    const result = await runtime.run(program, { allow: print, services: [service(body)] });
    assert.equal(result.error, '');
    assert.equal(result.output, 'length 1\n');
});

test('shutdown releases an outstanding promise without waiting for it', async () => {
    const result = await runtime.run(program, {
        services: [service('export function dispatch() { return new Promise(() => {}); }')],
        onProgress: ({ steps }) => { if (steps === 2) runtime.requestShutdown(); },
    });
    assert.equal(result.exitCode, 1);
    const next = await runtime.run(program, { allow: print, services: [service('export function dispatch() { return new Uint8Array(7); }')] });
    assert.equal(next.error, '');
    assert.equal(next.output, 'length 7\n');
});

test('two module instances keep separate dispatchers', async () => {
    const createRillVm = (await import(new URL('../../out/build/emscripten/caldril-vm.js', import.meta.url))).default;
    const otherVm = await createRillVm({ noInitialRun: true,
        wasmBinary: await readFile(new URL('../../out/build/emscripten/caldril-vm.wasm', import.meta.url)),
    });
    for (const directory of ['/caldril', '/caldril/std', '/run']) otherVm.FS.mkdir(directory);
    const other = new RillRuntime(otherVm, [], []);
    const results = await Promise.all([runtime.run(program, { allow: print, services: [service('export async function dispatch() { await new Promise(r => setTimeout(r, 5)); return new Uint8Array(11); }')] }),
        other.run(program, { allow: print, services: [service('export function dispatch() { return new Uint8Array(22); }')] })]);
    assert.deepEqual(results.map(r => r.output), ['length 11\n', 'length 22\n']);
    assert.deepEqual(results.map(r => r.error), ['', '']);
});
