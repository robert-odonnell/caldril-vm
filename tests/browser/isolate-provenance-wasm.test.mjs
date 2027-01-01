// Isolate handles carry provenance (VM-ISO-010),
// and behave the same on the native VM and the WebAssembly
// VM: a handle joins and cancels where it was spawned, captured or attached; an observer cannot
// cancel; a handle without the delegate right cannot be handed on. TypeScript has no isolate handles,
// so the proofs are saved compiled Caldril. The forged identifiers, which source cannot write, are in
// components/caldril-vm/tests/portable/isolate_provenance_tests.cpp, which runs on both VMs too.
//
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { fileURLToPath } from 'node:url';
import { RillRuntime } from '../../src/tools/browser/caldril-runtime.js';

const run = promisify(execFile);
const root = new URL('../../../../', import.meta.url);
const std = new URL('../natives/std/', import.meta.url);
const proof = name => fileURLToPath(new URL(`../portable/proofs/${name}.rmod`, import.meta.url));
const runnerPath = process.env.CALDRIL_RUN_PATH ?? fileURLToPath(new URL(process.platform === 'win32' ? 'bin/caldril-run.exe' : 'bin/caldril-run', root));

// Each proof's stdout, and for a trapping proof the start of its trap report.
const proofs = [
    ['isolate_handle_transfer',
        'a captured handle joins in the isolate it was handed to\n' +
        'the spawner\'s own handle still joins\n' +
        'an attached handle joins in the isolate that received it\n' +
        'a delegated handle cancels, and the spawner joins the cancelled isolate\n' +
        'an observer joins\n', null],
    ['isolate_handle_observer',
        'an observer holds join alone\n',
        'trap InvalidCapability: isolate cancel: isolate handle lacks the required right\n'],
    ['isolate_handle_not_delegable',
        'an observer cannot be handed on\n',
        'trap CapabilityWidening: captured capability does not carry the delegate right\n'],
];

async function wasm(bytes) {
    const create = (await import(new URL('../../out/build/emscripten/caldril-vm.js', import.meta.url))).default;
    const vm = await create({ noInitialRun: true,
        wasmBinary: await readFile(new URL('../../out/build/emscripten/caldril-vm.wasm', import.meta.url)) });
    for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);
    for (const name of ['Std.rmod', 'Prelude.rmod'])
        vm.FS.writeFile(`/caldril/std/${name}`, await readFile(new URL(name, std)));
    return new RillRuntime(vm, [], []).run(bytes, { allow: 'all' });
}

// spec: VM-ISO-010(3), VM-ISO-010(4)
for (const [name, stdout, trap] of proofs) {
    test(`${name} agrees on the native and the WebAssembly VM`, async () => {
        const output = proof(name);
        const native = await run(runnerPath, [output, '--module-path', fileURLToPath(std), '--allow', 'all'])
            .then((result) => ({ ...result, status: 0 }))
            .catch((error) => ({ stdout: error.stdout, stderr: error.stderr, status: error.code }));
        const browser = await wasm(new Uint8Array(await readFile(output)));

        assert.equal(native.stdout, stdout, 'native stdout');
        assert.equal(browser.output, native.stdout, 'wasm stdout');
        assert.equal(browser.error, native.stderr, 'native/wasm stderr');
        assert.equal(browser.exitCode, native.status, 'native/wasm exit status');
        if (trap === null) {
            assert.equal(native.status, 0, native.stderr);
            assert.equal(native.stderr, '');
        } else {
            assert.equal(native.status, 1, 'native exit status');
            assert.ok(native.stderr.startsWith(trap), native.stderr);
        }
    });
}
