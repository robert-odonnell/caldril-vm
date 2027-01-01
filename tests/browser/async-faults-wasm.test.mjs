// Hold the packaged VM to the same source programs and exact native
// outcomes as the TypeScript promise and async-order suites, including linked private faults
// (VM-FIBER-006(5)) and the order of started bodies and settled awaits (VM-FIBER-005(5), VM-FIBER-006(6)).
import test from 'node:test';
import assert from 'node:assert/strict';
import { execFileSync, spawnSync } from 'node:child_process';
import { mkdtemp, readdir, readFile, rm } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { RillRuntime } from '../../src/tools/browser/caldril-runtime.js';

const root = fileURLToPath(new URL('../../../../', import.meta.url));
const bundle = join(root, 'bin', 'wasm');
const runnerPath = process.env.CALDRIL_RUN_PATH ?? join(root, 'bin', process.platform === 'win32' ? 'caldril-run.exe' : 'caldril-run');

test('TypeScript task fault reports and results agree on native and WASM', async t => {
    const kept = await mkdtemp(join(tmpdir(), 'caldril-async-faults-'));
    t.after(() => rm(kept, { recursive: true, force: true }));
    execFileSync('dotnet', ['test', 'tests/Caldril.TypeScript.Frontend.Tests', '--filter', 'FullyQualifiedName~AsyncFaultTests|FullyQualifiedName~PromiseReactionTests|FullyQualifiedName~PromiseExecutorTests|FullyQualifiedName~PromiseCombinatorTests|FullyQualifiedName~AsyncOrderTests'], {
        cwd: join(root, 'components', 'caldril-compiler'),
        env: { ...process.env, CALDRIL_RUN_PATH: runnerPath, RILL_TS_KEEP_DIR: kept },
        stdio: 'inherit',
    });
    const modules = (await readdir(kept)).filter(name => name.endsWith('.rmod')).sort();
    assert.ok(modules.length > 0, 'the suites kept their modules');

    const { default: createVm } = await import(new URL('../../../../bin/wasm/caldril-vm.js', import.meta.url));
    const vm = await createVm({ noInitialRun: true, wasmBinary: await readFile(join(bundle, 'caldril-vm.wasm')) });
    for (const dir of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(dir);
    const runtime = new RillRuntime(vm, [], []);

    for (const name of modules) {
        const program = join(kept, name);
        const native = spawnSync(runnerPath, [program, '--allow', 'console', '--allow', 'clock:invoke',
            '--max-instructions', '1000000000']);
        assert.ifError(native.error);
        const wasm = await runtime.run(await readFile(program), { allow: ['console', 'clock:invoke'], moduleFiles: [] });
        assert.equal(wasm.exitCode, native.status, name);
        assert.deepEqual(Buffer.from(wasm.output), native.stdout, name);
        assert.deepEqual(Buffer.from(wasm.error), native.stderr, name);
    }
});
