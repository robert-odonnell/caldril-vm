// Compare the same compiled module on both VMs (INTRINSIC-CORE-008).
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFile, mkdir, writeFile } from 'node:fs/promises';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { fileURLToPath } from 'node:url';
import { RillRuntime } from '../../src/tools/browser/caldril-runtime.js';

const root = new URL('../../../../', import.meta.url);
const run = promisify(execFile);
const lines = (text) => text.replaceAll('\r\n', '\n').split('\n').filter((line) => line !== '');

test('TypeScript Math agrees on the native and WebAssembly VMs', async () => {
    const scratch = new URL('.tmp/math-parity-test/', root);
    await mkdir(scratch, { recursive: true });
    const source = await readFile(new URL('./math-parity.ts', import.meta.url), 'utf8');
    await writeFile(new URL('math-parity.ts', scratch), source);

    const compiler = process.env.CALDRIL_COMPILE_PATH ?? fileURLToPath(new URL(process.platform === 'win32' ? 'bin/caldril-compile.exe' : 'bin/caldril-compile', root));
    const project = new URL('program.rproj', scratch);
    await writeFile(project, 'module: MathParity\nmain: math-parity.ts\nfiles:\n  math-parity.ts\n');
    const output = new URL('MathParity.rmod', scratch);
    await run(compiler, ['compile', '--level', '4', fileURLToPath(project), '--output', fileURLToPath(output)]);

    const nativeVm = process.env.CALDRIL_RUN_PATH ?? fileURLToPath(new URL(process.platform === 'win32' ? 'bin/caldril-run.exe' : 'bin/caldril-run', root));
    const native = await run(nativeVm, [fileURLToPath(output), '--allow', 'console:write'], { cwd: fileURLToPath(scratch), maxBuffer: 64 * 1024 * 1024 });

    const createRillVm = (await import(new URL('../../out/build/emscripten/caldril-vm.js', import.meta.url))).default;
    const vm = await createRillVm({ noInitialRun: true,
        wasmBinary: await readFile(new URL('../../out/build/emscripten/caldril-vm.wasm', import.meta.url)),
    });
    for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);
    const wasm = await new RillRuntime(vm, [], []).run(new Uint8Array(await readFile(output)), { allow: 'console:write' });
    assert.equal(wasm.error, '');
    assert.equal(wasm.exitCode, 0);

    const expected = lines(native.stdout);
    const actual = lines(wasm.output);
    assert.ok(expected.length > 0, 'native VM produced no results');
    assert.equal(actual.length, expected.length, 'WebAssembly and native result counts differ');
    for (const [i, line] of actual.entries())
        assert.equal(line, expected[i], `line ${i + 1}: WebAssembly ${line}, native ${expected[i]}`);
});
