// Exercises standard service kind 2 through the actual WASM host and MEMFS.
import test, { before } from 'node:test';
import assert from 'node:assert/strict';
import { readFile, mkdir, writeFile } from 'node:fs/promises';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { fileURLToPath } from 'node:url';
import { RillRuntime } from '../../src/tools/browser/caldril-runtime.js';
import { collectFiles } from '../../src/tools/browser/caldril-files.js';

const root = new URL('../../../../', import.meta.url);
let vm, runtime, writeProgram, copyProgram;
const decode = bytes => new TextDecoder().decode(bytes);

before(async () => {
    const createRillVm = (await import(new URL('../../out/build/emscripten/caldril-vm.js', import.meta.url))).default;
    vm = await createRillVm({ noInitialRun: true,
        wasmBinary: await readFile(new URL('../../out/build/emscripten/caldril-vm.wasm', import.meta.url)),
    });
    for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);
    runtime = new RillRuntime(vm, [], []);
    const scratch = new URL('.tmp/browser-filesystem-tests/', root);
    await mkdir(scratch, { recursive: true });
    async function compile(name) {
        const output = new URL(`${name}.rmod`, scratch);
        await promisify(execFile)(fileURLToPath(new URL(process.platform === 'win32' ? 'bin/caldril-compile.exe' : 'bin/caldril-compile', root)), [
            'compile', '--level', '4', fileURLToPath(new URL(`./${name}.ts`, import.meta.url)),
            '--output', fileURLToPath(output),
        ], { cwd: fileURLToPath(root) });
        return new Uint8Array(await readFile(output));
    }
    writeProgram = await compile('filesystem-write');
    copyProgram = await compile('filesystem-copy');
});

test('source-relative writes with only fs:write are captured under the run root', async () => {
    const result = await runtime.run(writeProgram, { workingDirectory: 'parts', allow: 'fs:write' });
    assert.equal(result.error, '');
    assert.equal(result.exitCode, 0);
    assert.deepEqual(Object.keys(result.files), ['track-plate-ops.md']);
    assert.equal(decode(result.files['track-plate-ops.md']), '# Opérations 🌍\n');
});

test('native and browser standard hosts write identical UTF-8 output bytes', async () => {
    const directory = new URL('.tmp/browser-filesystem-tests/native/', root);
    const cwd = new URL('parts/', directory);
    await mkdir(cwd, { recursive: true });
    const module = new URL('program.rmod', directory);
    await writeFile(module, writeProgram);
    await promisify(execFile)(fileURLToPath(new URL(process.platform === 'win32' ? 'bin/caldril-run.exe' : 'bin/caldril-run', root)), [
        fileURLToPath(module), '--allow', 'fs:write',
    ], { cwd: fileURLToPath(cwd) });
    const browser = await runtime.run(writeProgram, { workingDirectory: 'parts', allow: 'fs:write' });
    assert.equal(browser.exitCode, 0);
    assert.deepEqual([...await readFile(new URL('track-plate-ops.md', directory))], [...browser.files['track-plate-ops.md']]);
});

test('nested UTF-8 inputs and outputs survive mounting and recursive capture', async () => {
    const text = '<p>Opérations 🌍 & ampersand</p>\n';
    const result = await runtime.run(copyProgram, {
        workingDirectory: 'parts', allow: 'fs', files: { 'parts/nested/input.txt': text },
    });
    assert.equal(result.error, '');
    assert.equal(result.exitCode, 0);
    assert.deepEqual(Object.keys(result.files), ['parts/nested/input.txt', 'parts/nested/output.html']);
    assert.equal(decode(result.files['parts/nested/output.html']), text);
    // The next run has no relative access to the previous run's nested input.
    const next = await runtime.run(copyProgram, { workingDirectory: 'parts', allow: 'fs' });
    assert.equal(next.exitCode, 1);
    assert.match(next.error, /Opening 'nested\/input\.txt' failed: the file cannot be opened/);
    assert.deepEqual(next.files, {});
});

test('standard filesystem rights deny a write on a read grant and all access without a grant', async () => {
    const readOnly = await runtime.run(writeProgram, { workingDirectory: 'parts', allow: 'fs:read' });
    assert.equal(readOnly.exitCode, 1);
    assert.match(readOnly.error, /the program's fs grant does not allow it/);
    assert.deepEqual(readOnly.files, {});
    const noGrant = await runtime.run(writeProgram, { workingDirectory: 'parts', allow: '' });
    assert.match(noGrant.error, /GrantMissing/);
    assert.deepEqual(noGrant.files, {});
});

test('mount validation precedes writes and does not poison subsequent runs', async () => {
    for (const name of ['../escape', '/absolute', 'a/../../escape', 'C:/escape', 'a\\b', 'a/./b', 'a//b', 'a\0b', 'Main.rmod']) {
        await assert.rejects(runtime.run(writeProgram, { files: { [name]: 'bad' } }), /Invalid|replace/);
    }
    await assert.rejects(runtime.run(writeProgram, { workingDirectory: '../escape' }), /Invalid/);
    await assert.rejects(runtime.run(writeProgram, { moduleName: '../escape' }), /Invalid/);
    await assert.rejects(runtime.run(writeProgram, { references: { '../escape': new Uint8Array() } }), /Invalid/);
    const next = await runtime.run(writeProgram, { workingDirectory: 'parts', allow: 'fs:write' });
    assert.equal(next.exitCode, 0);
});

test('capture ignores symbolic links to ancestors and files outside the run root', () => {
    vm.FS.mkdir('/capture-test');
    vm.FS.writeFile('/capture-test/regular.txt', new Uint8Array([42]));
    vm.FS.symlink('/capture-test', '/capture-test/loop');
    vm.FS.writeFile('/outside.txt', new Uint8Array([73]));
    vm.FS.symlink('/outside.txt', '/capture-test/outside');
    const files = collectFiles(vm.FS, '/capture-test');
    assert.deepEqual(Object.keys(files), ['regular.txt']);
    assert.deepEqual([...files['regular.txt']], [42]);
    assert.equal(Object.getPrototypeOf(files), Object.prototype);
});
