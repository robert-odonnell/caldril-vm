// The numbers of Math.random come from the seed that the host gives with the run, and are the same on both VMs.
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFile, mkdir, writeFile } from 'node:fs/promises';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { fileURLToPath } from 'node:url';
import { RillRuntime } from '../../src/tools/browser/caldril-runtime.js';

const root = new URL('../../../../', import.meta.url);
const run = promisify(execFile);
const exe = process.platform === 'win32' ? '.exe' : '';

// spec: TS-TEXT-009(2), TS-TEXT-009(3), TS-TEXT-009(4), TS-TEXT-009(5)
test('A seed gives the native numbers in WebAssembly, and a run without one traps', async () => {
    const scratch = new URL('.tmp/random-test/', root);
    await mkdir(scratch, { recursive: true });
    await writeFile(new URL('random.ts', scratch),
        'for (let i = 0; i < 1000; i++) console.log(Math.random());\nconsole.log(runIsolated(() => String(Math.random())));\n');
    const compiler = process.env.CALDRIL_COMPILE_PATH ?? fileURLToPath(new URL('bin/caldril-compile' + exe, root));
    await writeFile(new URL('program.rproj', scratch), 'module: Random\nmain: random.ts\nfiles:\n  random.ts\n');
    const output = fileURLToPath(new URL('Random.rmod', scratch));
    await run(compiler, ['compile', '--level', '4', fileURLToPath(new URL('program.rproj', scratch)), '--output', output]);

    const build = new URL('../../out/build/emscripten/', import.meta.url);
    const create = (await import(new URL('caldril-vm.js', build))).default;
    const vm = await create({ noInitialRun: true, wasmBinary: await readFile(new URL('caldril-vm.wasm', build)) });
    for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);
    const runtime = new RillRuntime(vm, [], []);
    const bytes = new Uint8Array(await readFile(output));
    const allow = ['console:write', 'spawn:invoke'];

    const runnerPath = process.env.CALDRIL_RUN_PATH ?? fileURLToPath(new URL('bin/caldril-run' + exe, root));
    for (const seed of [0n, 1n, 2n ** 64n - 1n]) {
        const native = await run(runnerPath, [output,
            '--allow', 'console:write', '--allow', 'spawn:invoke', '--seed', String(seed)]);
        const wasm = await runtime.run(bytes, { allow, seed });
        assert.equal(wasm.error, '');
        assert.equal(wasm.output, native.stdout.replaceAll('\r\n', '\n'));
    }

    // The seed was for that run only.
    const without = await runtime.run(bytes, { allow });
    assert.notEqual(without.exitCode, 0);
    assert.match(without.error, /random numbers need a seed/);

    for (const seed of [-1, 2n ** 64n, 0.5, '1'])
        await assert.rejects(async () => runtime.run(bytes, { allow, seed }), /seed must be/);
});
