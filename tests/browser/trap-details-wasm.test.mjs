import test from 'node:test';
import assert from 'node:assert/strict';
import { execFileSync } from 'node:child_process';
import { mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { RillRuntime } from '../../src/tools/browser/caldril-runtime.js';

const root = fileURLToPath(new URL('../../../../', import.meta.url));
const bundle = join(root, 'bin', 'wasm');
const windows = process.platform === 'win32';
const parts = `// é🌍 stands before every span.
export async function build(sizes: number[], index: number): Promise<number> {
  return sizes[index];
}

export async function part(index: number): Promise<number> {
  const size = await build([], index);
  return size + 1;
}
`;

// spec: CONTRACT-HOST-004(7), VM-DIAG-007(4)
test('the native and browser hosts report the same trap and awaiting stack', async t => {
    const kept = await mkdtemp(join(tmpdir(), 'caldril-trap-details-'));
    t.after(() => rm(kept, { recursive: true, force: true }));
    const compilerPath = join(root, 'bin', windows ? 'caldril-compile.exe' : 'caldril-compile');
    const compile = async (level, name, source, manifest, ...references) => {
        await writeFile(join(kept, name.toLowerCase() + '.ts'), source);
        await writeFile(join(kept, name + '.rproj'), `module: ${name}\nlanguage: typescript\n${manifest}files:\n  ${name.toLowerCase()}.ts\n`);
        const output = join(kept, name + (manifest ? '.rmod' : '.rhil'));
        execFileSync(compilerPath, ['compile', '--level', level, join(kept, name + '.rproj'), '--output', output, ...references.flatMap(file => ['-r', file])]);
        return output;
    };
    const library = await compile('3', 'Parts', parts, '');
    const path = await compile('3', 'App', 'import { part } from "Parts/parts.ts";\nconsole.log(await part(3));\n', 'main: app.ts\n', library);
    const createVm = (await import(new URL('../../../../bin/wasm/caldril-vm.js', import.meta.url))).default;
    const vm = await createVm({ noInitialRun: true, wasmBinary: await readFile(join(bundle, 'caldril-vm.wasm')) });
    assert.ok(vm._rill_abi_version() >= 0x0005_0000);
    for (const dir of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(dir);

    const client = process.env.RILL_HOST_CONFORMANCE_PATH ??
        join(root, 'components', 'caldril-vm', 'out', 'build', windows ? 'windows-msvc' : 'linux-gcc', 'Debug',
            windows ? 'rill_host_conformance.exe' : 'rill_host_conformance');
    const [native] = execFileSync(client, ['trap-details', path], { encoding: 'utf8' }).split(/\r?\n/);
    const runtime = new RillRuntime(vm, [], []);
    const bytes = await readFile(path);
    const wasm = await runtime.run(bytes, { maxInstructions: 100_000 });
    assert.equal(wasm.exitCode, 1);
    assert.equal(JSON.stringify(wasm.trapDetails), native);
    const { name, frames, truncated } = wasm.trapDetails;
    assert.equal(name, 'InvalidArray');
    assert.equal(truncated, false);
    const at = (file, source, text) => {
        const start = Buffer.byteLength(source.slice(0, source.indexOf(text)));
        return { file, start, end: start + Buffer.byteLength(text) };
    };
    assert.deepEqual(frames[0].source, at('Parts/parts.ts', parts, 'sizes[index]'));
    // Neither async call had stopped, so each is still being started: its own frame hands over its
    // turn, and the frame after it stands at the call (VM-FIBER-006(6)).
    const awaiting = frames.filter(frame => frame.resume);
    assert.deepEqual(awaiting.map(frame => frame.function), ['build', 'part']);
    assert.ok(awaiting.every(frame => frame.module === 'Parts' && frame.resume.pc > frame.pc && frame.resume.source !== null));
    const caller = frame => frames[frames.indexOf(frame) + 1];
    assert.deepEqual(caller(awaiting[0]).source, at('Parts/parts.ts', parts, 'build([], index)'));
    assert.equal(caller(awaiting[1]).module, 'App');

    // spec: CONTRACT-HOST-004(7)
    await t.test('the browser runtime checks ABI major 5 before querying trap details', async () => {
        const abiVersion = vm._rill_abi_version;
        try {
            vm._rill_abi_version = () => 0x0005_0000;
            const supported = await new RillRuntime(vm, [], []).run(bytes);
            assert.deepEqual(supported.trapDetails, wasm.trapDetails);

            vm._rill_abi_version = () => 0x0004_0003;
            const oldMajor = await new RillRuntime(vm, [], []).run(bytes);
            assert.equal(oldMajor.exitCode, 70);
            assert.match(oldMajor.error, /requires caldril_host ABI major 5/);
            assert.equal(Object.hasOwn(oldMajor, 'trapDetails'), false);
        } finally {
            vm._rill_abi_version = abiVersion;
        }
    });

    // spec: CONTRACT-HOST-004(7)
    await t.test('the browser runtime reports traps with a VM that lacks the details export', async () => {
        delete vm._rill_browser_trap_details;
        const olderRuntime = new RillRuntime(vm, [], []);
        const result = await olderRuntime.run(bytes);
        assert.equal(result.exitCode, wasm.exitCode);
        assert.equal(result.error, wasm.error);
        assert.equal(Object.hasOwn(result, 'trapDetails'), false);
    });
});

// spec: CONTRACT-HOST-015(3), CONTRACT-HOST-015(4), CONTRACT-HOST-015(5)
test('the stepped native and browser hosts stream the same child and root records', async t => {
    const kept = await mkdtemp(join(tmpdir(), 'caldril-trap-stream-'));
    t.after(() => rm(kept, { recursive: true, force: true }));
    // TypeScript cannot read a child's outcome and then join it, so the program is saved compiled Caldril.
    const module = fileURLToPath(new URL('./saved/join-stream.rmod', import.meta.url));
    const std = fileURLToPath(new URL('../natives/std/', import.meta.url));
    const traps = join(kept, 'traps.jsonl');
    const runnerPath = process.env.CALDRIL_RUN_PATH ?? join(root, 'bin', windows ? 'caldril-run.exe' : 'caldril-run');
    assert.throws(() => execFileSync(runnerPath, [module, '--allow', 'spawn:invoke',
        '--module-path', std, '--report-instructions', '--traps-out', traps],
    { stdio: ['ignore', 'pipe', 'pipe'] }), { status: 1 });
    const native = (await readFile(traps, 'utf8')).trimEnd().split(/\r?\n/);

    const createVm = (await import(new URL('../../../../bin/wasm/caldril-vm.js', import.meta.url))).default;
    const vm = await createVm({ noInitialRun: true, wasmBinary: await readFile(join(bundle, 'caldril-vm.wasm')) });
    for (const dir of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(dir);
    for (const file of ['Prelude.rmod', 'Std.rmod'])
        vm.FS.writeFile('/caldril/std/' + file, await readFile(join(std, file)));

    const bytes = await readFile(module);
    const records = [];
    let continuedAfterChild = false;
    const run = await new RillRuntime(vm, [], []).run(bytes, {
        allow: 'spawn:invoke', budget: 32,
        onTrap: record => records.push(record),
        onProgress: () => { continuedAfterChild ||= records.length === 1; },
    });
    assert.equal(run.exitCode, 1);
    assert.equal(run.trapDetails.joined, 2);
    assert.ok(continuedAfterChild);
    assert.deepEqual(records.map(record => record.isolate), [2, 1]);
    assert.deepEqual(records.map(record => JSON.stringify(record)), native);

    delete vm._rill_browser_enable_trap_stream;
    const older = await new RillRuntime(vm, [], []).run(bytes, {
        allow: 'spawn:invoke',
        onTrap: () => assert.fail('the legacy VM has no trap stream'),
    });
    assert.deepEqual(older.trapDetails, run.trapDetails);
});
