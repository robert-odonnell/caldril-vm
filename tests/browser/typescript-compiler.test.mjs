// spec: CMP-EMIT-013
import test from 'node:test';
import assert from 'node:assert/strict';
import { execFileSync, spawnSync } from 'node:child_process';
import { mkdir, mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { loadRillCompiler } from '../../../../bin/wasm/caldril-compiler.js';
import { RillRuntime } from '../../src/tools/browser/caldril-runtime.js';

// spec: CMP-SOURCE-009(4)
test('caldril-browser and caldril-compile emit identical TypeScript programs and libraries', async t => {
    const bin = fileURLToPath(new URL('../../../../bin/', import.meta.url));
    const scratch = await mkdtemp(join(tmpdir(), 'caldril-browser-ts-'));
    const exe = process.platform === 'win32' ? '.exe' : '';
    t.after(() => rm(scratch, { recursive: true, force: true }));
    const fetchOver = globalThis.fetch;
    t.mock.method(globalThis, 'fetch', async (url, ...rest) => new URL(url).protocol === 'file:'
        ? new Response(await readFile(new URL(url))) : fetchOver(url, ...rest));
    const log = ['log', 'warn', 'error'].map(name => t.mock.method(console, name));
    const compiler = await loadRillCompiler();
    for (const stream of log) {
        for (const call of stream.mock.calls)
            assert.doesNotMatch(call.arguments.join(' '), /Error loading symbol file/);
        stream.mock.restore();
    }
    const runtimePath = '/caldril/std/Caldril.TypeScript.Runtime.rhil';
    assert.deepEqual(Buffer.from(compiler.readBytes(runtimePath)), await readFile(join(bin, 'std', 'Caldril.TypeScript.Runtime.rhil')));
    await assert.rejects(compiler.compile('', { language: 'unsupported' }), /unknown language unsupported.*typescript/);

    const seed = async (name, text) => {
        compiler.writeText('/caldril/project/' + name, text);
        await writeFile(join(scratch, name), text);
    };
    const desktop = async (source, output, ...args) => {
        execFileSync(join(bin, 'caldril-compile' + exe), ['compile', source, '-o', output, ...args], { cwd: scratch });
        return readFile(join(scratch, output));
    };

    const { default: createVm } = await import('../../../../bin/wasm/caldril-vm.js');
    const vm = await createVm({ noInitialRun: true, wasmBinary: await readFile(join(bin, 'wasm/caldril-vm.wasm')) });
    for (const path of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(path);
    const runtime = new RillRuntime(vm, [], []);
    async function compareRuns(module, outputFile, expected) {
        const native = execFileSync(join(bin, 'caldril-run' + exe),
            [join(scratch, outputFile), '--allow', 'console']);
        const wasm = await runtime.run(module, { allow: 'console', moduleFiles: [] });
        assert.equal(wasm.exitCode, 0, wasm.error);
        assert.equal(wasm.error, '');
        assert.equal(native.toString().replaceAll('\r\n', '\n'), expected);
        assert.equal(wasm.output, expected);
    }

    const source = 'const word: string = "compiled";\nconsole.log(word.slice(3));\n';
    await seed('Main.ts', source);
    // Both use Main.ts and the shared output buffers, one command after the other.
    const [single, refused] = await Promise.all([
        compiler.compile(source, { language: 'typescript' }),
        compiler.compile('const bad: number = "bad";', { language: 'typescript' }),
    ]);
    assert.notEqual(refused.exitCode, 0);
    assert.match(refused.error, /TS2322/);
    assert.equal(refused.diagnostics.length, 1);
    assert.equal(refused.diagnostics[0].externalCode, 'TS2322');
    assert.ok(refused.error.includes(refused.diagnostics[0].message));
    assert.equal(refused.module, null);
    assert.equal(refused.debugNames, null);
    assert.equal(single.exitCode, 0, single.error);
    assert.deepEqual(single.diagnostics, []);
    assert.equal(single.debugNames, null);
    // spec: CMP-DRIVER-005(1)
    const debug = await compiler.compile('let count = 0;\nfunction bump(by: number) { count += by; }\nbump(2);\n', { debug: true });
    assert.equal(debug.exitCode, 0, debug.error);
    assert.match(debug.debugNames, /^rdbg 3\nmodule Main\nbytes [0-9a-f]{64}\n/);
    assert.match(debug.debugNames, /\n  mut 0 1\.1 count\n[^]*\n  arg 0 by /);
    compiler.writeText('/caldril/Main.ts', source);
    // Compare the facade with the command's default language level.
    const inferred = await compiler.run(['compile', '/caldril/Main.ts', '-o', '/caldril/Main.rmod']);
    assert.equal(inferred.exitCode, 0, inferred.error);
    assert.deepEqual(compiler.readBytes('/caldril/Main.rmod'), single.module);
    assert.deepEqual(Buffer.from(single.module), await desktop('Main.ts', 'Main.rmod', '--lang', 'typescript'));
    await compareRuns(single.module, 'Main.rmod', 'piled\n');

    // spec: CMP-HIL-001. Compare the same requested level on both hosts.
    const checked = await compiler.run(['compile', '--level', '4', '/caldril/Main.ts', '-o', '/caldril/Main.rmod']);
    assert.equal(checked.exitCode, 0, checked.error);
    const image = compiler.readBytes('/caldril/Main.rmod');
    assert.deepEqual(Buffer.from(image), await desktop('Main.ts', 'Main.rmod', '--level', '4', '--lang', 'typescript'));
    await compareRuns(image, 'Main.rmod', 'piled\n');

    // A unique decomposed filename keeps its spelling in the module and imports.
    await mkdir(join(scratch, 'src'));
    await seed('src/cafe\u0301.ts', 'export function twice(s: string): string { return s + s; }\n');
    await seed('src/start.ts', 'import { twice } from "./cafe\u0301.ts";\nconsole.log(twice("hi").slice(1));\n');
    await seed('app.rproj', 'module: Words\nlanguage: typescript\nmain: src/start.ts\nfiles:\n  src/start.ts\n  src/cafe\u0301.ts\n');
    async function project(name, output) {
        const result = await compiler.run(['compile', '--level', '4', '/caldril/project/' + name, '-o', '/caldril/project/' + output]);
        assert.equal(result.exitCode, 0, result.error);
        const bytes = compiler.readBytes('/caldril/project/' + output);
        assert.deepEqual(Buffer.from(bytes), await desktop(name, output, '--level', '4'));
        return bytes;
    }
    const app = await project('app.rproj', 'Words.rmod');
    await compareRuns(app, 'Words.rmod', 'ihi\n');

    // A manifest without main emits the object its consumer links by module identity.
    await seed('lib.rproj', 'module: Lib\nlanguage: typescript\nfiles:\n  src/cafe\u0301.ts\n');
    const object = await project('lib.rproj', 'Lib.rhil');
    assert.equal(Buffer.from(object).toString('ascii', 0, 4), 'RHIL');
    // Each client now sees only the published library object.
    compiler.delete('/caldril/project/src/cafe\u0301.ts');
    await rm(join(scratch, 'src/cafe\u0301.ts'));
    await seed('use.ts', 'import { twice } from "Lib/src/cafe\u0301.ts";\nfunction tag(s: string): string { return s + "!"; }\nconsole.log(tag(twice(tag("a"))));\n');
    await seed('use.rproj', 'module: Use\nlanguage: typescript\nmain: use.ts\nfiles:\n  use.ts\nreferences:\n  Lib.rhil\n');
    const consumer = await project('use.rproj', 'Use.rmod');
    await compareRuns(consumer, 'Use.rmod', 'a!a!!\n');

    // A stale in-memory graph must never mask damage to its input.
    const damaged = object.slice();
    damaged[damaged.length - 1] ^= 1;
    compiler.writeBytes('/caldril/project/Lib.rhil', damaged);
    await writeFile(join(scratch, 'Lib.rhil'), damaged);
    const rejected = await compiler.run(['compile', '/caldril/project/use.rproj', '-o', '/caldril/project/bad.rmod']);
    const nativeRejected = spawnSync(join(bin, 'caldril-compile' + exe), ['compile', 'use.rproj', '-o', 'bad.rmod'],
        { cwd: scratch, encoding: 'utf8' });
    assert.equal(rejected.exitCode, 1);
    assert.equal(nativeRejected.status, rejected.exitCode);
    assert.match(rejected.error, /damaged HIL object/i);
    assert.match(nativeRejected.stderr, /damaged HIL object/i);
    assert.equal(compiler.exists('/caldril/project/bad.rmod'), false);

    await seed('bad.ts', Array.from({ length: 65 }, (_, i) => `missing${i};`).join('\n'));
    await seed('good.ts', 'export class Good {}');
    await seed('inspect.rproj', 'module: Inspection\nlanguage: typescript\nfiles:\n  bad.ts\n  good.ts\n');
    async function inspectErrors(...level) {
        const options = [...level, '--error-limit', '100000'];
        const browser = await compiler.inspect(['compile', '/caldril/project/inspect.rproj', ...options]);
        const native = spawnSync(join(bin, 'caldril-compile' + exe), ['compile', 'inspect.rproj', ...options, '--metadata'],
            { cwd: scratch, encoding: 'utf8' });
        assert.equal(browser.exitCode, 1);
        assert.equal(native.status, browser.exitCode);
        const results = [browser.sources, JSON.parse(native.stdout)];
        for (const rows of results) {
            const bad = rows.find(row => row.path.endsWith('bad.ts'));
            const good = rows.find(row => row.path.endsWith('good.ts'));
            assert.equal(bad.diagnostics.length, 65);
            assert.deepEqual(good.diagnostics, []);
        }
        return results;
    }
    // spec: CMP-DRIVER-003(1)
    for (const rows of await inspectErrors('--level', '4')) {
        assert.equal(rows.find(row => row.path.endsWith('good.ts')).classes[0].identity, 'good.ts.Good');
    }

    const composed = 'caf\u00e9.ts';
    const decomposed = composed.normalize('NFD');
    await seed('names.rproj', `module: Names\nlanguage: typescript\nfiles:\n  ${composed}\n  ${decomposed}\n`);
    const duplicate = await compiler.run(['compile', '--level', '4', '/caldril/project/names.rproj']);
    const nativeDuplicate = spawnSync(join(bin, 'caldril-compile' + exe), ['compile', '--level', '4', 'names.rproj'], { cwd: scratch, encoding: 'utf8' });
    assert.equal(duplicate.exitCode, 1);
    assert.equal(nativeDuplicate.status, duplicate.exitCode);
    assert.match(duplicate.error, /duplicate source path/);
    assert.match(nativeDuplicate.stderr, /duplicate source path/);
});
