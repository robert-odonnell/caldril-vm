// The browser runtime reads `allow` as the command line reads `--allow` (SERVICE-IO-009;
// HOST-WASM-STEP, Page service bridge): the same values grant the same rights on the native VM
// and the WebAssembly VM, and a value the command line refuses is the same usage error on both,
// exit status 2 with the command line's `error:` line, before the module is read. The C2
// differential found the difference this pins (engineering/caldril-compiler-c2-design.html, step H2):
// the browser read `console:read,write` as two services, and granted rights for `console:` and
// `console:read,`, which caldril-run refuses.
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFile, mkdir } from 'node:fs/promises';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { fileURLToPath } from 'node:url';
import { RillRuntime } from '../../src/tools/browser/caldril-runtime.js';

const run = promisify(execFile);
const root = new URL('../../../../', import.meta.url);
const scratch = new URL('.tmp/allow-wasm-test/', root);
const compiler = process.env.CALDRIL_COMPILE_PATH ?? fileURLToPath(new URL(process.platform === 'win32' ? 'bin/caldril-compile.exe' : 'bin/caldril-compile', root));
const runnerPath = process.env.CALDRIL_RUN_PATH ?? fileURLToPath(new URL(process.platform === 'win32' ? 'bin/caldril-run.exe' : 'bin/caldril-run', root));

await mkdir(scratch, { recursive: true });
const module = fileURLToPath(new URL('console_authority.rmod', scratch));
await run(compiler, ['compile', '--level', '4', fileURLToPath(new URL('../portable/proofs/console_authority.ts', import.meta.url)), '--output', module]);
const bytes = new Uint8Array(await readFile(module));
const createVm = (await import(new URL('../../out/build/emscripten/caldril-vm.js', import.meta.url))).default;
const vm = await createVm({ noInitialRun: true, wasmBinary: await readFile(new URL('../../out/build/emscripten/caldril-vm.wasm', import.meta.url)) });
for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);

async function native(values, program = module) {
    const args = [program, ...values.flatMap(value => ['--allow', value])];
    return run(runnerPath, args).then(result => ({ status: 0, ...result }))
        .catch(error => ({ status: error.code, stdout: error.stdout, stderr: error.stderr }));
}

// Each value list, what the program prints with it, and the usage error a refused list gives.
const cases = [
    [['console:read,write'], 'authority\n', null],
    [['console:read', 'console:write'], 'authority\n', null],
    [['console:read'], '', null],
    [['console:'], '', 'missing right for --allow: console:'],
    [['console:read,'], '', 'missing right for --allow: console:read,'],
    [['console:read,console:write'], '', 'unknown right for --allow: console:write'],
    [['console:write', 'clock:read'], '', 'the clock service carries no read right'],
];

for (const [values, output, refusal] of cases) {
    test(`allow ${JSON.stringify(values)} means the same on both VMs`, async () => {
        const browser = await new RillRuntime(vm, [], []).run(bytes, { allow: values.length === 1 ? values[0] : values });
        const command = await native(values);
        assert.equal(browser.output, output);
        assert.equal(command.stdout, output);
        if (refusal) {
            assert.equal(browser.exitCode, 2);
            assert.equal(command.status, 2);
            assert.equal(browser.error, `error: ${refusal}\n`);
            assert.equal(command.stderr.split('\n')[0], `error: ${refusal}`);
        } else if (output) {
            assert.equal(browser.exitCode, 0);
            assert.equal(command.status, 0);
        } else {
            // Read alone: the program's write traps GrantMissing on both.
            assert.match(browser.error, /^trap GrantMissing: /);
            assert.match(command.stderr, /^trap GrantMissing: /);
        }
    });
}

// The browser host gathers the values for one open. A list refused part-way ends its run before
// the module is read, and the values before the refused one are not carried into the next run.
test('a refused allow list grants nothing to the next run', async () => {
    const runtime = new RillRuntime(vm, [], []);
    const refused = await runtime.run(bytes, { allow: ['console:read,write', 'clock:read'] });
    assert.equal(refused.exitCode, 2);
    const next = await runtime.run(bytes, { allow: 'console:read' });
    assert.equal(next.output, '');
    assert.match(next.error, /^trap GrantMissing: /);
});

// SERVICE-IO-001(1), VM-CAP-001, 03-profile.md §6. Compare both streams even on success.
test('console.error and console.log use independent streams on both VMs', async () => {
    const program = fileURLToPath(new URL('streams.rmod', scratch));
    await run(compiler, ['compile', '--level', '4', fileURLToPath(new URL('console-streams.ts', import.meta.url)), '--output', program]);
    const programBytes = await readFile(program);
    const runtime = new RillRuntime(vm, [], []);
    for (const allow of [[], ['console:read'], ['console:write']]) {
        const stdout = [], stderr = [], order = [];
        function capture(stream, text) {
            stream.push(text);
            order.push(text);
        }
        const browser = await runtime.run(programBytes, {
            allow, onOutput: text => capture(stdout, text), onErrorOutput: text => capture(stderr, text),
        });
        const command = await native(allow, program);
        if (allow.includes('console:write')) {
            assert.equal(command.status, 0, command.stderr);
            assert.equal(browser.exitCode, 0, browser.error);
            assert.equal(command.stdout.replaceAll('\r\n', '\n'), 'one\ntwo\n');
            assert.equal(command.stderr.replaceAll('\r\n', '\n'), 'first Ω\n\nlast\n');
            assert.equal(browser.output, 'one\ntwo\n');
            assert.equal(browser.error, 'first Ω\n\nlast\n');
            assert.equal(order.join(''), 'first Ω\none\n\ntwo\nlast\n');
            assert.equal(stdout.join(''), browser.output);
            assert.equal(stderr.join(''), browser.error);
        } else {
            assert.notEqual(command.status, 0);
            assert.notEqual(browser.exitCode, 0);
            assert.match(command.stderr, /^trap GrantMissing:/);
            assert.match(browser.error, /^trap GrantMissing:/);
            assert.doesNotMatch(command.stderr, /first Ω/);
            assert.doesNotMatch(browser.error, /first Ω/);
            assert.equal(command.stdout, '');
            assert.equal(browser.output, '');
            assert.deepEqual(stdout, []);
            assert.deepEqual(stderr, []);
        }
    }
});

// CONTRACT-SERVICE-004(11): a runtime can still collect stdout through the original browser API.
test('a module using the original browser output API can still print', async () => {
    const legacy = new Proxy(vm, {
        get(target, name) {
            return name === '_rill_browser_take_console_chunk' ? undefined : target[name];
        },
    });
    const run = await new RillRuntime(legacy, [], []).run(bytes, { allow: 'console:write' });
    assert.equal(run.exitCode, 0, run.error);
    assert.equal(run.output, 'authority\n');
    assert.equal(run.error, '');
});
