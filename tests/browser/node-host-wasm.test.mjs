// Check file contents on both Caldril VMs.
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFile, mkdir, writeFile } from 'node:fs/promises';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { fileURLToPath } from 'node:url';
import { loadRillRuntime, RillRuntime } from '../../src/tools/browser/caldril-runtime.js';

const root = new URL('../../../../', import.meta.url);
test('A program writes the expected files on native and WASM', async () => {
    const scratch = new URL('.tmp/node-host-test/', root);
    const compiler = process.env.CALDRIL_COMPILE_PATH ?? fileURLToPath(new URL(process.platform === 'win32' ? 'bin/caldril-compile.exe' : 'bin/caldril-compile', root));
    const run = promisify(execFile);
    await mkdir(new URL('sources/', scratch), { recursive: true });
    const source = await readFile(new URL('./node-host.ts', import.meta.url));
    await writeFile(new URL('sources/node-host.ts', scratch), source);
    const project = new URL('program.rproj', scratch);
    await writeFile(project, 'module: NodeHost\nmain: sources/node-host.ts\nfiles:\n  sources/node-host.ts\n');
    const output = new URL('NodeHost.rmod', scratch);
    await run(compiler, ['compile', '--level', '4', fileURLToPath(project), '--output', fileURLToPath(output)]);
    const nativeVm = process.env.CALDRIL_RUN_PATH ?? fileURLToPath(new URL(process.platform === 'win32' ? 'bin/caldril-run.exe' : 'bin/caldril-run', root));
    const args = [fileURLToPath(output), '--allow', 'fs:write'];
    const native = await run(nativeVm, args, { cwd: fileURLToPath(scratch) });
    const createRillVm = (await import(new URL('../../out/build/emscripten/caldril-vm.js', import.meta.url))).default;
    const vm = await createRillVm({ noInitialRun: true,
        wasmBinary: await readFile(new URL('../../out/build/emscripten/caldril-vm.wasm', import.meta.url)),
    });
    for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);
    const runtime = new RillRuntime(vm, [], []);
    const result = await runtime.run(new Uint8Array(await readFile(output)), { allow: 'fs:write' });
    assert.equal(result.error, '');
    assert.equal(result.exitCode, 0);
    assert.deepEqual(Object.keys(result.files), ['generated.html', 'generated.md']);
    const expected = {
        'generated.html': '<p>Opérations 🌍 &amp; &lt;x&gt;</p>\n',
        'generated.md': [
            '# 1.20 2.00',
            '2.67',
            '4/4/8/1.25/1.25/4',
            '4/0.5/13/5.000000000000/5.000000000000/true/true/4.25/17',
            '1/2.67/true',
            '1000000000000000100|100000000000000000000|1e+21|0.000001|1e-7|5e-324|1.7976931348623157e+308|-0|NaN|Infinity|-Infinity',
            '0.5235987756/0.5463024898/2',
        ].join('\n') + '\n',
    };
    for (const [name, text] of Object.entries(expected)) {
        const bytes = Buffer.from(text);
        assert.deepEqual(await readFile(new URL(name, scratch)), bytes);
        assert.deepEqual(Buffer.from(result.files[name]), bytes);
    }
    assert.match(result.instructions, /^[1-9][0-9]*$/);
    const counted = await run(nativeVm, [...args, '--report-instructions'], { cwd: fileURLToPath(scratch) });
    assert.equal(counted.stdout, native.stdout);
    assert.equal(counted.stderr.trimEnd(), `instructions: ${result.instructions}`);
    const denied = await runtime.run(new Uint8Array(await readFile(output)), { allow: 'fs:read' });
    assert.notEqual(denied.exitCode, 0);
    assert.match(denied.error, /the program's fs grant does not allow it/);
    assert.deepEqual(denied.files, {});
});

test('A linked program runs after fetching only the VM', async (context) => {
    const bundle = new URL('bin/wasm/', root);
    const requested = [];
    context.mock.method(globalThis, 'fetch', async (url) => {
        requested.push(String(url));
        return new Response(await readFile(new URL(url)), { headers: { 'content-type': 'application/wasm' } });
    });
    const runtime = await loadRillRuntime({ moduleUrl: new URL('caldril-vm.js', bundle) });
    assert.deepEqual(requested.filter((url) => url.endsWith('.rmod')), []);

    const scratch = new URL('.tmp/node-host-load/', root);
    await mkdir(scratch, { recursive: true });
    const source = new URL('hello.ts', scratch);
    await writeFile(source, 'console.log("hello");\n');
    const compiler = process.env.CALDRIL_COMPILE_PATH ?? fileURLToPath(new URL(process.platform === 'win32' ? 'bin/caldril-compile.exe' : 'bin/caldril-compile', root));
    const output = new URL('hello.rmod', scratch);
    await promisify(execFile)(compiler, ['compile', '--level', '4', fileURLToPath(source), '--output', fileURLToPath(output)]);
    const program = new Uint8Array(await readFile(output));
    const result = await runtime.run(program, { allow: 'console:write' });
    assert.deepEqual([result.exitCode, result.output, result.error], [0, 'hello\n', '']);
    assert.deepEqual(requested.filter(url => /\.(rmod|rhil)$/.test(url)), []);

    // Saved Caldril programs retain their explicit module requirements.
    const seeds = new URL('../fuzz/seeds/', import.meta.url);
    const saved = await readFile(new URL('library.rmod', seeds));
    const missing = await runtime.run(saved, { allow: 'console:write' });
    assert.equal(missing.exitCode, 70);
    assert.match(missing.error, /module not found: Std/);
    const references = {
        'Std.rmod': await readFile(new URL('lib/Std.rmod', seeds)),
        'Prelude.rmod': await readFile(new URL('lib/Prelude.rmod', seeds)),
    };
    const linked = await runtime.run(saved, { allow: 'console:write', references });
    assert.equal(linked.exitCode, 69, linked.error);
});
