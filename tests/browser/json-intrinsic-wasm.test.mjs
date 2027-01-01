import test from 'node:test';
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

// spec: INTRINSIC-010(1), INTRINSIC-010(3)
test('JSON intrinsic output, traps and metering agree on native and browser VMs', async () => {
    const scratch = await mkdtemp(join(tmpdir(), 'json-intrinsic-'));
    try {
        const tool = name => fileURLToPath(new URL('bin/' + name + (process.platform === 'win32' ? '.exe' : ''), root));
        const compiler = process.env.CALDRIL_COMPILE_PATH ?? tool('caldril-compile');
        const nativeVm = process.env.CALDRIL_RUN_PATH ?? tool('caldril-run');
        const output = join(scratch, 'JsonIntrinsic.rmod');
        const source = fileURLToPath(new URL('./json-intrinsic.ts', import.meta.url));
        await run(compiler, ['compile', '--level', '4', source, '--output', output], { cwd: scratch });
        const args = [output, '--allow', 'console:write'];
        const native = await run(nativeVm, [...args, '--report-instructions'], { cwd: scratch });
        assert.equal(native.stdout.replaceAll('\r\n', '\n'),
            '{"1":1,"2":2,"y":"😀","z":[0,null,null],"__proto__":false}\n' +
            '{"1":true,"2":["\\b","\\n"],"first":0.000001,"01":1e-7}\ntrue\ntrue\ntrue\n' +
            '{"abc":5,"":2,"a":6,"a\\u0000":4}\n' +
            '[9007199254740992,5e-324,0,1.7976931348623157e+308]\n');

        const vmModule = new URL('../../out/build/emscripten/', import.meta.url);
        const createVm = (await import(new URL('caldril-vm.js', vmModule))).default;
        const vm = await createVm({ noInitialRun: true, wasmBinary: await readFile(new URL('caldril-vm.wasm', vmModule)) });
        for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);
        // CONTRACT-DISCIPLINE-004(2)
        const retired = vm.ccall('rill_browser_declare_service', 'number', Array(6).fill('number'),
            [6, 3779025911, 1, 16, 0, 0]);
        assert.equal(retired, 1);
        assert.equal(vm.ccall('rill_browser_diagnostic', 'string', [], []), 'unknown service kind');

        const runtime = new RillRuntime(vm, [], []);
        const image = new Uint8Array(await readFile(output));
        const browser = await runtime.run(image, { allow: 'console:write' });
        assert.equal(browser.error, '');
        assert.equal(browser.exitCode, 0);
        assert.equal(browser.output, native.stdout.replaceAll('\r\n', '\n'));
        assert.equal(native.stderr.trim(), `instructions: ${browser.instructions}`);

        const entry = join(scratch, 'root.ts');
        const rootModule = join(scratch, 'Root.rmod');
        await writeFile(entry, `
            const text = '{"answer":42}';
            const parsed: unknown = JSON.parse(text);
            if (typeof parsed === "function" || typeof parsed === "symbol" || parsed === undefined) throw new Error("not a JSON value");
            if (JSON.stringify(parsed) !== text) throw new Error("JSON round trip");
        `);
        await run(compiler, ['compile', '--level', '4', entry, '--output', rootModule], { cwd: scratch });
        const rootNative = await run(nativeVm, [rootModule, '--report-instructions']);
        const rootBrowser = await runtime.run(await readFile(rootModule));
        assert.equal(rootBrowser.exitCode, 0, rootBrowser.error);
        assert.equal(rootNative.stderr.trim(), `instructions: ${rootBrowser.instructions}`);

        const project = join(scratch, 'JsonChild.rproj');
        const library = join(scratch, 'JsonChild.rhil');
        await writeFile(project, 'module: JsonChild\nlanguage: typescript\nfiles:\n  codec.ts\n');
        await writeFile(join(scratch, 'codec.ts'), `
            export function roundTrip(text: string): string {
                const parsed: unknown = JSON.parse(text);
                if (typeof parsed === "function" || typeof parsed === "symbol" || parsed === undefined) throw new Error("not a JSON value");
                return JSON.stringify(parsed);
            }
        `);
        await run(compiler, ['compile', '--level', '4', project, '--output', library], { cwd: scratch });
        const runner = join(scratch, 'runner.ts');
        const childModule = join(scratch, 'Runner.rmod');
        await writeFile(runner, String.raw`
            import { roundTrip } from "JsonChild/codec.ts";
            const text = "{\"b\":2,\"a\":1}";
            if (runIsolated(() => roundTrip(text)) !== text) throw new Error("the child's JSON");
        `);
        await run(compiler, ['compile', '--level', '4', runner, '--output', childModule, '-r', library], { cwd: scratch });
        const childNative = await run(nativeVm, [
            childModule, '--allow', 'spawn:invoke', '--report-instructions',
        ]);
        const childBrowser = await runtime.run(await readFile(childModule), {
            allow: 'spawn:invoke',
        });
        assert.equal(childBrowser.exitCode, 0, childBrowser.error);
        assert.equal(childNative.stderr.trim(), `instructions: ${childBrowser.instructions}`);

        const bad = join(scratch, 'malformed.ts');
        const badModule = join(scratch, 'Malformed.rmod');
        // INTRINSIC-010. Invalid output modes trap before walking the value.
        await writeFile(bad, `
            /** @intrinsic render_value */
            declare function render(value: unknown, names: unknown, gap: string, style: number, level: number): unknown;
            // TS-RECORD-001(22). Array indices precede other strings. 2^32 - 1 is not an index.
            const ordered = JSON.stringify({ "4294967295": true, "2": null, "first": false, "1": 1 });
            if (ordered !== '{"1":1,"2":null,"4294967295":true,"first":false}') throw new Error(ordered);
            render(ordered, null, "", 99, 0);
        `);
        await run(compiler, ['compile', '--level', '4', bad, '--output', badModule], { cwd: scratch });
        const trap = await runtime.run(await readFile(badModule));
        assert.match(trap.error, /TypeMismatch/);
        await assert.rejects(run(nativeVm, [badModule, '--report-instructions']), error => {
            assert.equal(error.code, trap.exitCode);
            assert.equal(error.stderr.replaceAll('\r\n', '\n').trimEnd(),
                `${trap.error.trimEnd()}\ninstructions: ${trap.instructions}`);
            return true;
        });
    } finally {
        await rm(scratch, { recursive: true, force: true });
    }
});
