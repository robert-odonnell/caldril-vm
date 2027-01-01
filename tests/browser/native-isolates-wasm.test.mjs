import test, { before } from 'node:test';
import assert from 'node:assert/strict';
import { copyFile, mkdir, readFile } from 'node:fs/promises';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { fileURLToPath } from 'node:url';
import { RillRuntime } from '../../src/tools/browser/caldril-runtime.js';

const exec = promisify(execFile);
const root = new URL('../../../../', import.meta.url);
const build = new URL('../../out/build/emscripten/', import.meta.url);
const output = new URL('.tmp/browser-tests/native-isolates/', root);
const windows = process.platform === 'win32';
const native = fileURLToPath(new URL(windows
    ? '../../out/build/windows-msvc/Debug/rill_host_conformance.exe'
    : '../../out/build/linux-gcc/Debug/rill_host_conformance', import.meta.url));

let vm, runtime;
before(async () => {
    const { default: create } = await import(new URL('caldril-native-service-test.js', build));
    vm = await create({ noInitialRun: true,
        wasmBinary: await readFile(new URL('caldril-native-service-test.wasm', build)) });
    for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);
    await mkdir(output, { recursive: true });
    for (const name of ['Prelude.rmod', 'Std.rmod']) {
        const module = new URL(`../natives/std/${name}`, import.meta.url);
        vm.FS.writeFile(`/caldril/std/${name}`, await readFile(module));
        await copyFile(module, new URL(name, output));
    }
    runtime = new RillRuntime(vm, [], []);
});

// Two children at once, each with its own rights for the library, and a number for the host to read:
// TypeScript has none of these, so the programs are saved compiled Caldril.
async function compare(name, outcome, mode = 0) {
    const module = new URL(`isolates-${name}.rmod`, output);
    await copyFile(new URL(`./saved/isolates-${name}.rmod`, import.meta.url), module);
    const scenario = ['native-isolates', 'native-instances', 'native-instance-refused'][mode];
    const { stdout } = await exec(native, [scenario, fileURLToPath(module)]);
    assert.equal(stdout.split(/\r?\n/)[0], outcome);
    assert.equal(vm._rill_test_add_isolate_probe(mode), 0);
    const result = await runtime.run(await readFile(module), { allow: 'spawn:invoke' });
    if (outcome.startsWith('returned ')) {
        assert.equal(result.error, '');
        assert.equal(`returned ${result.exitCode}`, outcome);
    } else {
        assert.match(result.error, new RegExp(`\\b${outcome.slice(5)}\\b`));
    }
    if (mode) assert.equal(vm._rill_test_isolate_probe_finished(), 1);
}

// spec: VM-NATIVE-004(1)
test('native and WebAssembly calls identify both granted children', async () => {
    await compare('granted', 'returned 23');
});

// spec: VM-NATIVE-004(1)
test('native and WebAssembly both require an explicit grant for a rights-free call', async () => {
    await compare('ungranted', 'trap GrantMissing');
    await compare('zero-rights', 'returned 23');
});

// spec: VM-NATIVE-004(1)
test('native and WebAssembly both reject a wider library grant', async () => {
    await compare('wider', 'trap CapabilityWidening');
});

// spec: VM-NATIVE-004(1), VM-NATIVE-004(2)
test('native and WebAssembly close each library instance after its objects', async () => {
    await compare('instances', 'returned 23', 1);
});

// spec: VM-NATIVE-004(1)
test('native and WebAssembly trap at spawn when a library refuses to open', async () => {
    await compare('instances', 'trap NativeFailed', 2);
});


// spec: CONTRACT-HOST-004(2)
test('Browser load failures distinguish missing bindings, mismatched versions, and missing grants', async () => {
    // The library returns an i32, which a TypeScript native method cannot, so these are saved too.
    for (const [name, registered, code] of [
        ['missing', false, 'native-binding-missing'],
        ['version', true, 'native-binding-mismatch'],
        ['grant', true, 'grant-missing'],
    ]) {
        const module = new URL(`./saved/load-${name}.rmod`, import.meta.url);
        if (registered)
            assert.equal(vm._rill_test_add_isolate_probe(0), 0);
        const result = await runtime.run(await readFile(module));
        assert.equal(result.loadDetails?.code, code, result.error);
        assert.equal(result.loadDetails.stage, 'link');
        assert.equal(result.loadDetails.data.library, 'test.isolates');
    }
});
