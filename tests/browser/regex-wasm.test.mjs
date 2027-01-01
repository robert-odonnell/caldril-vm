import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFile, writeFile, mkdtemp, rm } from 'node:fs/promises';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { fileURLToPath } from 'node:url';
import { join } from 'node:path';
import { tmpdir } from 'node:os';
import { RillRuntime } from '../../src/tools/browser/caldril-runtime.js';

const root = new URL('../../../../', import.meta.url);
const run = promisify(execFile);

// spec: TS-REGEXP-006(1,2). Without u, empty matches advance one UTF-16 unit.
// spec: INTRINSIC-012(1)
// spec: INTRINSIC-012(6)
test('regex results, traps and work agree on native and browser VMs', async () => {
    const scratch = await mkdtemp(join(tmpdir(), 'regex-'));
    try {
        const tool = name => fileURLToPath(new URL('bin/' + name + (process.platform === 'win32' ? '.exe' : ''), root));
        const compiler = process.env.CALDRIL_COMPILE_PATH ?? tool('caldril-compile');
        const nativeVm = process.env.CALDRIL_RUN_PATH ?? tool('caldril-run');
        const vmModule = new URL('../../out/build/emscripten/', import.meta.url);
        const createVm = (await import(new URL('caldril-vm.js', vmModule))).default;
        const vm = await createVm({ noInitialRun: true, wasmBinary: await readFile(new URL('caldril-vm.wasm', vmModule)) });
        for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);
        const runtime = new RillRuntime(vm, [], []);
        async function build(name, source) {
            const input = join(scratch, name + '.ts');
            const output = join(scratch, name + '.rmod');
            await writeFile(input, source);
            await run(compiler, ['compile', '--level', '4', input, '--output', output], { cwd: scratch });
            return output;
        }
        const success = await build('RegexSuccess', `
            const r = /(?<letter>a)?b/;
            const m = r.exec("😀b");
            if (m === null || m.index !== 2 || m[0] !== "b" || m[1] !== undefined)
                throw new Error("capture or UTF-16 position");
            if ("${'a'.repeat(4096)}d".replace(/[ac]*b|a/g, "x").length !== 4097)
                throw new Error("global replacement");
            const matches = "😀".matchAll(/()/g);
            if (matches.next().value?.index !== 0 || matches.next().value?.index !== 1 ||
                matches.next().value?.index !== 2 || !matches.next().done)
                throw new Error("empty matches");
            if ("1234567.5".replace(/\\B(?=(?:\\d{3})+(?!\\d))(?<!\\.\\d*)/g, ",") !== "1,234,567.5")
                throw new Error("lookahead or lookbehind");
            if ("né 日本 12".match(/\\p{L}+/gu)?.join("|") !== "né|日本" || !/^\\p{Script=Greek}+$/u.test("αβγ"))
                throw new Error("Unicode property");
        `);
        const native = await run(nativeVm, [success, '--report-instructions']);
        const browser = await runtime.run(await readFile(success));
        assert.equal(browser.exitCode, 0, browser.error);
        assert.equal(native.stderr.trim(), `instructions: ${browser.instructions}`);

        const limited = await runtime.run(await readFile(success), { maxInstructions: 8000 });
        assert.match(limited.error, /instruction budget 8000 exhausted/);
        await assert.rejects(run(nativeVm, [success, '--max-instructions', '8000']), error => {
            assert.equal(error.code, limited.exitCode);
            assert.equal(error.stderr.replaceAll('\r\n', '\n'), limited.error);
            return true;
        });

        const malformed = await build('RegexTrap', `
            /** @intrinsic regex_match */
            declare function match(pattern: string, flags: string, text: string, start: number, mode: number): number[] | undefined;
            match("a", "", "a", 0, 99);
        `);
        const trap = await runtime.run(await readFile(malformed));
        assert.match(trap.error, /invalid regex match mode/);
        await assert.rejects(run(nativeVm, [malformed, '--report-instructions']), error => {
            assert.equal(error.code, trap.exitCode);
            assert.equal(error.stderr.replaceAll('\r\n', '\n').trimEnd(),
                `${trap.error.trimEnd()}\ninstructions: ${trap.instructions}`);
            return true;
        });
    } finally {
        await rm(scratch, { recursive: true, force: true });
    }
});
