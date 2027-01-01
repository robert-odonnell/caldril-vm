// Run after eng/build-wasm.sh (or eng/build-wasm.ps1), which builds
// rill_vm_native_service_test beside caldril-vm.js. Exercises a module that
// links the browser host with a service written in C++
// (rill_browser_add_native_service): the page drives it with
// the same RillRuntime as caldril-vm.js, and declares no page service at all.
import test, { before } from 'node:test';
import assert from 'node:assert/strict';
import { readFile, mkdir } from 'node:fs/promises';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { fileURLToPath } from 'node:url';
import { RillRuntime } from '../../src/tools/browser/caldril-runtime.js';

const compilerPath = process.platform === 'win32' ? 'bin/caldril-compile.exe' : 'bin/caldril-compile';
const root = new URL('../../../../', import.meta.url);
const build = new URL('../../out/build/emscripten/', import.meta.url);
const INVOKE = 16;
const READ = 32;

let vm, runtime, program, addEcho, releases, requests, declare, diagnostic, open, close;

before(async () => {
    const create = (await import(new URL('caldril-native-service-test.js', build))).default;
    vm = await create({ noInitialRun: true,
        wasmBinary: await readFile(new URL('caldril-native-service-test.wasm', build)) });
    for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);
    runtime = new RillRuntime(vm, [], []);
    addEcho = vm.cwrap('rill_test_add_echo', 'number', ['number', 'number', 'number']);
    releases = vm.cwrap('rill_test_releases', 'number', []);
    requests = vm.cwrap('rill_test_requests', 'number', []);
    declare = vm.cwrap('rill_browser_declare_service', 'number',
        ['number', 'number', 'number', 'number', 'array', 'number']);
    diagnostic = vm.cwrap('rill_browser_diagnostic', 'string', []);
    open = vm.cwrap('rill_browser_open', 'number', ['string', 'string', 'string']);
    close = vm.cwrap('rill_browser_close', null, []);

    const output = new URL('.tmp/browser-tests/native-service.rmod', root);
    await mkdir(new URL('.tmp/browser-tests/', root), { recursive: true });
    await promisify(execFile)(fileURLToPath(new URL(compilerPath, root)), [
        'compile', '--level', '4', fileURLToPath(new URL('./native-service.ts', import.meta.url)),
        '--output', fileURLToPath(output),
    ], { cwd: fileURLToPath(root) });
    program = new Uint8Array(await readFile(output));
});

test('a service linked into the module answers a program through the Host ABI', async () => {
    const before = { releases: releases(), requests: requests() };
    assert.equal(addEcho(200, INVOKE, 0), 0, diagnostic());
    const result = await runtime.run(program, { allow: 'console:write' });
    assert.equal(result.error, '');
    // "native" on the wire is a 4-byte length and 6 bytes, answered twice.
    assert.equal(result.output, '20\n');
    assert.equal(requests() - before.requests, 1);
    // The run closed the host, which released the service once.
    assert.equal(releases() - before.releases, 1);
});

test('registration grants nothing without granted rights', async () => {
    assert.equal(addEcho(200, 0, 0), 0, diagnostic());
    const result = await runtime.run(program, { allow: 'all' });
    assert.equal(result.exitCode, 1);
    assert.match(result.error, /GrantMissing/);
});

test('a grant the operation does not admit traps, and one outside the domain is refused', async () => {
    assert.equal(addEcho(200, READ, 0), 0, diagnostic());
    const result = await runtime.run(program, { allow: '' });
    assert.equal(result.exitCode, 1);
    assert.match(result.error, /GrantMissing/);

    assert.equal(addEcho(200, 64, 0), 1);
    assert.match(diagnostic(), /rights domain/);
    close();
});

test('duplicate kinds are refused, against native and page services alike', () => {
    assert.equal(addEcho(201, INVOKE, 0), 0, diagnostic());
    assert.equal(addEcho(201, INVOKE, 0), 1);
    assert.match(diagnostic(), /duplicate/);
    const operations = new Uint8Array(new Uint32Array([1, INVOKE]).buffer);
    assert.equal(declare(201, 1, 1, INVOKE, operations, 1), 1);
    assert.match(diagnostic(), /duplicate/);
    assert.equal(declare(202, 1, 1, INVOKE, operations, 1), 0, diagnostic());
    assert.equal(addEcho(202, INVOKE, 0), 1);
    assert.match(diagnostic(), /duplicate/);
    close();
    // Closing forgot both, so the kinds are free again.
    assert.equal(addEcho(201, INVOKE, 0), 0, diagnostic());
    assert.equal(addEcho(202, INVOKE, 0), 0, diagnostic());
    close();
});

test('malformed registrations are refused', () => {
    for (const [broken, reason] of [[1, /vtable/], [2, /vtable/], [3, /operations/]]) {
        assert.equal(addEcho(203, INVOKE, broken), 1);
        assert.match(diagnostic(), reason);
    }
    assert.equal(addEcho(0, INVOKE, 0), 1);
    assert.match(diagnostic(), /kind/);
    close();
});

test('the registration outlives each machine and is released once, by close', () => {
    vm.FS.mkdir('/run/native');
    vm.FS.writeFile('/run/native/Main.rmod', program);
    const before = releases();
    assert.equal(addEcho(204, INVOKE, 0), 0, diagnostic());
    // Each open tears down the machine before it; neither releases the service.
    assert.equal(open('/run/native/Main.rmod', '/caldril/std', ''), 0, diagnostic());
    assert.equal(open('/run/native/Main.rmod', '/caldril/std', ''), 0, diagnostic());
    assert.equal(releases(), before);
    // Adding while a machine is open is refused.
    assert.equal(addEcho(205, INVOKE, 0), 1);
    assert.match(diagnostic(), /before opening/);
    close();
    assert.equal(releases(), before + 1);
    close();
    assert.equal(releases(), before + 1);
});
