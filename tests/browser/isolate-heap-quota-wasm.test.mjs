// A child isolate's heap quota (VM-CAP-008)
// behaves the same on the native VM and the WebAssembly VM: seven concurrent children under the
// default quota, a stated quota and its exhaustion, and a quota above the spawner's budget.
// TypeScript runs one child at a time and turns a child's trap into an Error, so the proofs are saved
// compiled Caldril.
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFile, mkdir } from 'node:fs/promises';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { fileURLToPath } from 'node:url';
import { RillRuntime } from '../../src/tools/browser/caldril-runtime.js';
import { assertJoinedChild } from './host-result-assertions.mjs';

const run = promisify(execFile);
const root = new URL('../../../../', import.meta.url);
const std = new URL('../natives/std/', import.meta.url);
const proof = name => fileURLToPath(new URL(`../portable/proofs/${name}.rmod`, import.meta.url));
const scratch = new URL('.tmp/isolate-heap-quota-test/', root);
const runnerPath = process.env.CALDRIL_RUN_PATH ?? fileURLToPath(new URL(process.platform === 'win32' ? 'bin/caldril-run.exe' : 'bin/caldril-run', root));

await mkdir(scratch, { recursive: true });

// Each proof's stdout, and for a trapping proof the start of its trap report.
const proofs = [
    ['child_heap_default_seven',
        'seven default children hold their quotas at once\nand all seven completed\n', null],
    ['child_heap_stated_quota',
        'a stated quota of 1 MiB holds 600,000 bytes\n', 'trap BudgetExhausted: Joined isolate '],
    ['child_heap_quota_widening',
        '', 'trap CapabilityWidening: isolate spawn: the heap quota exceeds the spawner\'s heap budget\n'],
];

async function wasm(bytes, budget, onTrap) {
    const create = (await import(new URL('../../out/build/emscripten/caldril-vm.js', import.meta.url))).default;
    const vm = await create({ noInitialRun: true,
        wasmBinary: await readFile(new URL('../../out/build/emscripten/caldril-vm.wasm', import.meta.url)) });
    for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);
    for (const name of ['Std.rmod', 'Prelude.rmod'])
        vm.FS.writeFile(`/caldril/std/${name}`, await readFile(new URL(name, std)));
    const instructions = vm.cwrap('rill_browser_instructions', 'string', []);
    let previous = 0n;
    let overdraft = false;
    const checkSlice = count => {
        assert.ok(count >= previous);
        overdraft ||= count - previous > BigInt(budget);
        previous = count;
    };
    const result = await new RillRuntime(vm, [], []).run(bytes, { allow: 'all', budget, onTrap,
        onProgress: budget && (() => checkSlice(BigInt(instructions()))),
    });
    if (budget) {
        checkSlice(BigInt(result.instructions));
        assert.ok(overdraft, "guest work overdraws at least one small slice");
    }
    return result;
}

for (const [name, stdout, trap] of proofs) {
    test(`${name} agrees on the native and the WebAssembly VM`, async () => {
        const output = proof(name);
        const traps = fileURLToPath(new URL(`${name}.jsonl`, scratch));
        const native = await run(runnerPath, [output, '--module-path', fileURLToPath(std), '--allow', 'all',
            '--traps-out', traps], { cwd: fileURLToPath(scratch) })
            .then((result) => ({ ...result, status: 0 }))
            .catch((error) => ({ stdout: error.stdout, stderr: error.stderr, status: error.code }));
        const records = [];
        const browser = await wasm(new Uint8Array(await readFile(output)), undefined, record => records.push(record));

        assert.equal(native.stdout, stdout, 'native stdout');
        assert.equal(browser.output, native.stdout, 'wasm stdout');
        if (name === 'child_heap_stated_quota')
            assertJoinedChild(native.stderr, await readFile(traps, 'utf8'), browser, records);
        else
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

// spec: HOST-STEP-002(2), HOST-STEP-003(2), VM-DIAG-014(2)
test('all seven deferred isolates share the instruction limit even at one boundary per drive', async () => {
    const output = proof('child_heap_default_seven');
    const args = [output, '--module-path', fileURLToPath(std), '--allow', 'all'];
    const bytes = await readFile(output);
    const browser = await wasm(bytes, 1);
    assert.equal(browser.exitCode, 0, browser.error);
    assert.equal(browser.output, proofs[0][1]);
    const count = BigInt(browser.instructions);
    const exact = await run(runnerPath, [...args, '--report-instructions', '--max-instructions', String(count)]);
    assert.equal(exact.stdout, browser.output);
    assert.equal(exact.stderr.trimEnd(), `instructions: ${count}`);
    for (const limit of [count / 2n, count - 1n]) {
        await assert.rejects(run(runnerPath, [...args, '--max-instructions', String(limit)]),
            error => {
                const reached = new RegExp(`^instruction budget ${limit} exhausted at (\\d+)$`)
                    .exec(error.stderr.trimEnd())?.[1];
                return error.code === 3 && reached !== undefined && BigInt(reached) >= limit;
            });
    }
});
