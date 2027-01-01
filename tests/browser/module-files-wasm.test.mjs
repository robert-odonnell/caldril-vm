import test from 'node:test';
import assert from 'node:assert/strict';
import { mkdtemp, readFile, rm, writeFile } from 'node:fs/promises';
import { createHash } from 'node:crypto';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import { RillRuntime } from '../../src/tools/browser/caldril-runtime.js';
import { assertJoinedChild } from './host-result-assertions.mjs';

// spec: CONTRACT-HOST-004(2), CONTRACT-HOST-004(8), VM-DIAG-009(1)
test('Explicit module files link by their encoded names and report their labels', async () => {
    const bin = new URL('../../../../bin/', import.meta.url);
    const { default: create } = await import(new URL('wasm/caldril-vm.js', bin));
    const vm = await create({
        noInitialRun: true,
        wasmBinary: await readFile(new URL('wasm/caldril-vm.wasm', bin)),
    });
    for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);
    const runtime = new RillRuntime(vm, [], []);
    const fixtures = new URL('../fuzz/seeds/', import.meta.url);
    const entry = await readFile(new URL('library.rmod', fixtures));
    const std = await readFile(new URL('lib/Std.rmod', fixtures));
    const prelude = await readFile(new URL('lib/Prelude.rmod', fixtures));
    vm.FS.writeFile('/caldril/std/Std.rmod', std);
    vm.FS.writeFile('/caldril/std/Prelude.rmod', prelude);
    const provider = { label: 'deps/stä ndard.bundle', bytes: std };
    const run = (moduleFiles, options = {}) => runtime.run(entry, {
        moduleLabel: 'inputs/app.bundle',
        moduleFiles,
        allow: 'console:write',
        ...options,
    });

    const result = await run([provider, { label: 'deps/prelude.bundle', bytes: prelude }], {
        maxInstructions: 1_000_000,
    });
    const path = (name) => fileURLToPath(new URL(name, fixtures));
    const native = spawnSync(fileURLToPath(new URL(process.platform === 'win32' ? 'caldril-run.exe' : 'caldril-run', bin)),
        [path('library.rmod'), '--module', path('lib/Std.rmod'), '--module', path('lib/Prelude.rmod'),
            '--allow', 'console:write', '--max-instructions', '1000000', '--report-instructions'],
        { encoding: 'utf8' });
    assert.equal(native.status, 69, native.error?.message ?? native.stderr);
    assert.equal(result.exitCode, native.status, result.error);
    assert.equal(result.output, native.stdout);
    assert.equal(result.error, '');
    assert.equal(native.stderr.trim(), `instructions: ${result.instructions}`);

    // A module nothing references still loads: a host may load every file it has and then select.
    const tiny = await readFile(new URL('tiny.rmod', fixtures));
    const withExtra = await run([provider, { label: 'deps/prelude.bundle', bytes: prelude },
        { label: 'deps/tiny.bundle', bytes: tiny }]);
    assert.equal(withExtra.exitCode, native.status, withExtra.error);
    assert.equal(withExtra.output, native.stdout);

    const stale = Buffer.from(std);
    const message = stale.indexOf('dependency factory failed');
    assert.ok(message >= 0);
    stale[message] ^= 0x20; // Valid module, different content digest.
    const unsupported = Buffer.from(std);
    unsupported[4] = 99;
    const cases = [
        [[provider, { ...provider, label: 'deps/copy.bundle' }], /duplicate module name 'Std'/, 'module-invalid', 'decode', provider.label, 'deps/copy.bundle'],
        [[], /imported module missing: Std/, 'module-missing', 'link', 'inputs/app.bundle'],
        [[{ ...provider, bytes: stale }], /ImportDigestMismatch/, 'digest-mismatch', 'link', 'inputs/app.bundle', provider.label],
        [[{ label: 'deps/broken.bundle', bytes: new Uint8Array() }], /invalid module/, 'module-invalid', 'decode', 'deps/broken.bundle'],
        [[{ ...provider, bytes: unsupported }], /unsupported module version/, 'unsupported-format-version', 'decode', provider.label],
    ];
    for (const [files, reason, code, stage, ...labels] of cases) {
        const refusal = await run(files);
        assert.equal(refusal.exitCode, 70);
        assert.match(refusal.error, reason);
        assert.equal(refusal.loadDetails.code, code);
        assert.equal(refusal.loadDetails.stage, stage);
        assert.match(refusal.loadDetails.message, reason);
        for (const label of labels) assert.ok(refusal.error.includes(label), refusal.error);
    }
});

// spec: CONTRACT-HOST-006(4)
test('A browser VM without load-details keeps reporting text refusals', async () => {
    const bin = new URL('../../../../bin/wasm/', import.meta.url);
    const { default: create } = await import(new URL('caldril-vm.js', bin));
    const vm = await create({
        noInitialRun: true,
        wasmBinary: await readFile(new URL('caldril-vm.wasm', bin)),
    });
    for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);
    vm._rill_abi_version = () => 0x00050000;
    const ccall = vm.ccall.bind(vm);
    vm.ccall = (name, type, types, args) => name === 'rill_has_feature' && args[0] === 'load-details'
        ? 0 : ccall(name, type, types, args);
    const run = await new RillRuntime(vm, [], []).run(new Uint8Array(0), { moduleFiles: [] });
    assert.match(run.error, /invalid module: file too small for header/);
    assert.equal(Object.hasOwn(run, 'loadDetails'), false);
});

// spec: CONTRACT-HOST-004(2)
test('Invalid metadata codes survive both the browser host and the native ABI', async () => {
    const bin = new URL('../../../../bin/', import.meta.url);
    const { default: create } = await import(new URL('wasm/caldril-vm.js', bin));
    const vm = await create({
        noInitialRun: true,
        wasmBinary: await readFile(new URL('wasm/caldril-vm.wasm', bin)),
    });
    for (const dir of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(dir);
    const runtime = new RillRuntime(vm, [], []);
    const seed = await readFile(new URL('../fuzz/seeds/tiny.rmod', import.meta.url));
    const directory = await mkdtemp(join(tmpdir(), 'caldril-metadata-details-'));
    try {
        const cases = [
            [24, 'interface-conformance-invalid'],
            [32, 'provision-invalid'],
            [34, 'module-invalid'],
            [25, 'module-invalid'],
            [26, 'module-invalid'],
            [27, 'module-invalid'],
        ];
        // The section directory is refused before the module's name is read.
        const retired = { 25: 'CUSTOM_SECTIONS', 26: 'EXTENSIONS', 27: 'SOURCE_ENTRIES' };
        const runnerPath = fileURLToPath(new URL(process.platform === 'win32' ? 'caldril-run.exe' : 'caldril-run', bin));
        const payload = Buffer.from([0]);
        for (const [section, code] of cases) {
            const rows = seed.readUInt32LE(8);
            const directoryStart = seed.readUInt32LE(12);
            const insert = directoryStart + rows * 12;
            const image = Buffer.concat([seed.subarray(0, insert), Buffer.alloc(12), seed.subarray(insert), payload]);
            image.writeUInt32LE(rows + 1, 8);
            for (let row = directoryStart; row < insert; row += 12)
                image.writeUInt32LE(image.readUInt32LE(row + 4) + 12, row + 4);
            image.writeUInt32LE(section, insert);
            image.writeUInt32LE(seed.length + 12, insert + 4);
            image.writeUInt32LE(payload.length, insert + 8);

            const label = join(directory, code + '.rmod');
            const resultPath = join(directory, code + '.json');
            await writeFile(label, image);
            const native = spawnSync(runnerPath, [label, '--result-out', resultPath], { encoding: 'utf8' });
            assert.equal(native.status, 1, native.error?.message ?? native.stderr);
            const result = await runtime.run(image, { moduleLabel: label, moduleFiles: [] });
            assert.equal(result.loadDetails?.code, code, result.error);
            assert.equal(result.loadDetails.stage, 'decode');
            assert.equal(result.loadDetails.module, Object.hasOwn(retired, section) ? undefined : 'tiny');
            if (retired[section]) assert.match(result.error, new RegExp(`section ${retired[section]} \\(${section}\\) is retired`));
            assert.deepEqual(JSON.parse(await readFile(resultPath, 'utf8')).load, result.loadDetails);
        }
    } finally { await rm(directory, { recursive: true, force: true }); }
});

// spec: CONTRACT-HOST-004(2), VM-DIAG-009(6)
test('A pinned provider with an incompatible contract reports its fingerprints in both VMs', async () => {
    const bin = new URL('../../../../bin/', import.meta.url);
    const tool = (name) => fileURLToPath(new URL(process.platform === 'win32' ? name + '.exe' : name, bin));
    const directory = await mkdtemp(join(tmpdir(), 'caldril-load-contract-'));
    try {
        // The saved Caldril graph has a real module import. Change only List's
        // expected fingerprint, preserving the importing module's pin on Std.
        const fixtures = new URL('../fuzz/seeds/', import.meta.url);
        const consumer = { path: join(directory, 'consumer.rmod'), bytes: await readFile(new URL('library.rmod', fixtures)) };
        const dependencies = await Promise.all(['Std', 'Prelude'].map(async name => {
            const label = fileURLToPath(new URL('lib/' + name + '.rmod', fixtures));
            return { label, bytes: await readFile(label) };
        }));
        const fingerprint = Buffer.from('f1157306db78c622906edf7106db2febaf949d521fd43953d7fa787ba8b6ca9f', 'hex');
        const offset = consumer.bytes.indexOf(fingerprint);
        assert.ok(offset >= 0 && dependencies[0].bytes.includes(fingerprint));
        consumer.bytes[offset] ^= 1;
        await writeFile(consumer.path, consumer.bytes);

        const { default: create } = await import(new URL('wasm/caldril-vm.js', bin));
        const vm = await create({
            noInitialRun: true,
            wasmBinary: await readFile(new URL('wasm/caldril-vm.wasm', bin)),
        });
        for (const dir of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(dir);
        const runtime = new RillRuntime(vm, [], []);
        const browser = await runtime.run(consumer.bytes, {
            moduleLabel: consumer.path, moduleFiles: dependencies,
        });
        assert.equal(browser.loadDetails?.code, 'dependency-contract-mismatch', browser.error);
        assert.equal(browser.loadDetails.data.dependency, 'Std');
        assert.equal(browser.loadDetails.data.name, 'List');
        assert.equal(browser.loadDetails.data.actual, fingerprint.toString('hex'));
        fingerprint[0] ^= 1;
        assert.equal(browser.loadDetails.data.expected, fingerprint.toString('hex'));
        const resultPath = join(directory, 'result.json');
        const native = spawnSync(tool('caldril-run'), [consumer.path, ...dependencies.flatMap(m => ['--module', m.label]), '--result-out', resultPath],
            { encoding: 'utf8' });
        assert.equal(native.status, 1, native.error?.message ?? native.stderr);
        const result = JSON.parse(await readFile(resultPath, 'utf8'));
        assert.equal(result.status, 'refused');
        assert.deepEqual(result.load, browser.loadDetails);

        // A TypeScript program's entry takes no arguments, so this one is saved compiled Caldril.
        const invalidEntry = await readFile(new URL('./saved/entry-unusable.rmod', import.meta.url));
        const refused = await runtime.run(invalidEntry, { moduleFiles: [] });
        assert.equal(refused.loadDetails?.code, 'entry-unusable', refused.error);
        assert.equal(refused.loadDetails.data.actual, '1');

        const noEntry = await readFile(new URL('../../hosting/dotnet/Caldril.Hosting.Tests/Programs/cli_no_entry.rmod', import.meta.url));
        const missing = await runtime.run(noEntry, { moduleFiles: [] });
        assert.equal(missing.loadDetails?.code, 'entry-missing', missing.error);
        assert.equal(missing.loadDetails.data.entry, 'main');
    } finally { await rm(directory, { recursive: true, force: true }); }
});

async function providerFixture() {
    const root = new URL('../../../../', import.meta.url);
    const executable = (name) => process.platform === 'win32' ? name + '.exe' : name;
    const bin = new URL('bin/', root);
    const { default: create } = await import(new URL('wasm/caldril-vm.js', bin));
    const vm = await create({ noInitialRun: true, wasmBinary: await readFile(new URL('wasm/caldril-vm.wasm', bin)) });
    for (const path of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(path);
    const runtime = new RillRuntime(vm, [], []);
    const runnerPath = fileURLToPath(new URL(executable('caldril-run'), bin));
    const runNative = (main, dependencies, extra = []) => spawnSync(runnerPath,
        [main.label, ...dependencies.flatMap(module => ['--module', module.label]), '--allow', 'all', ...extra],
        { encoding: 'utf8' });
    return { root, executable, bin, vm, runtime, runNative };
}

function providerCompiler(compiler, directory) {
    return async (name, text, references, typescript) => {
        const source = join(directory, typescript.source);
        const path = join(directory, name + (typescript.main ? '.rmod' : '.rhil'));
        await writeFile(source, text);
        const project = join(directory, name + '.rproj');
        const main = typescript.main ? `main: ${typescript.source}\n` : '';
        await writeFile(project, `module: ${name}\nlanguage: typescript\n${main}files:\n  ${typescript.source}\n`);
        const run = spawnSync(compiler, ['compile', '--level', typescript.level ?? '4', project, '--output', path,
            ...references.flatMap(reference => ['-r', reference])], { encoding: 'utf8' });
        if (typescript.refusal) {
            assert.equal(run.status, 1, run.error?.message ?? (run.stdout + run.stderr));
            assert.match(run.stdout + run.stderr, typescript.refusal);
            return;
        }
        assert.equal(run.status, 0, run.error?.message ?? (run.stdout + run.stderr));
        return { label: path, bytes: await readFile(path) };
    };
}

// spec: CONTRACT-HOST-013(2), VM-LOAD-020(1), VM-LOAD-020(2)
test('Native and browser discover and construct the same linked providers', async () => {
    const { root, executable, bin, vm, runtime, runNative } = await providerFixture();
    const preset = process.platform === 'win32' ? 'windows-msvc' : 'linux-gcc';
    const client = process.env.RILL_HOST_CONFORMANCE_PATH ?? fileURLToPath(new URL(
        `components/caldril-vm/out/build/${preset}/Debug/${executable('rill_host_conformance')}`, root));
    const directory = await mkdtemp(join(tmpdir(), 'caldril-provider-abi-'));
    try {
        const compile = providerCompiler(fileURLToPath(new URL(executable('caldril-compile'), bin)), directory);
        const source = name => readFile(new URL(`./providers/${name}.ts`, import.meta.url), 'utf8');
        const tokens = await compile('ProvisionTokens', await source('tokens'), [], { source: 'tokens.ts' });
        const alpha = await compile('AlphaProvider', await source('gear'), [tokens.label], { source: 'gear.ts' });
        const zeta = await compile('ZetaProvider', await source('plate'), [tokens.label], { source: 'plate.ts' });
        const entry = await compile('ProvisionEntry', await source('guest'), [tokens.label, zeta.label, alpha.label],
            { source: 'guest.ts', main: true });
        // TypeScript profile §6. Cross the isolate boundary with keys, not objects.
        await compile('CapturedProvider', `
            import { Parts } from "ProvisionTokens/tokens.ts";
            const selected = providers(Parts).at(0);
            runIsolated(() => String(selected.create().get()));`, [tokens.label],
            { source: 'capture.ts', main: true, refusal: /RILL0350.*capturing an object or function in an isolate/ });
        const native = spawnSync(client, ['provisions', entry.label],
            { encoding: 'utf8' });
        assert.equal(native.status, 0, native.error?.message ?? (native.stdout + native.stderr));
        const nativeJson = native.stdout.split('\n')[0];
        const expected = [
            { module: 'AlphaProvider', digest: contentDigest(alpha.bytes), type: 'gear.ts/Gear' },
            { module: 'ZetaProvider', digest: contentDigest(zeta.bytes), type: 'plate.ts/Plate' },
        ];
        assert.equal(nativeJson, JSON.stringify(expected));

        const result = await runtime.run(entry.bytes, {
            moduleLabel: entry.label,
            moduleFiles: [],
            providerToken: { module: 'ProvisionTokens', name: 'tokens.ts/Parts' },
            allow: 'all',
        });
        assert.equal(result.exitCode, 0, result.error);
        assert.equal(JSON.stringify(result.providers), nativeJson);

        const output = expected.map(key => `${key.module}@${key.digest}:${key.type}\n`).join('');
        const nativeGuest = runNative(entry, []);
        assert.equal(nativeGuest.status, 0, nativeGuest.error?.message ?? nativeGuest.stderr);
        assert.equal(nativeGuest.stdout, output);
        assert.equal(result.output, output);

        // Compare the raw UTF-8 ABI output without a parse/reserialize step.
        const ptr = vm._malloc(4);
        let program = 0;
        try {
            assert.equal(vm._rill_program_create(0, ptr), 0);
            const readLength = () => new DataView(vm.HEAPU8.buffer).getUint32(ptr, true);
            program = readLength();
            const read = (buffer, capacity, module = 'ProvisionTokens', token = 'tokens.ts/Parts') =>
                vm.ccall('rill_program_providers', 'number',
                    ['number', 'string', 'string', 'number', 'number', 'number'],
                    [program, module, token, buffer, capacity, ptr]);
            assert.equal(read(0, 0), 2);
            const bytes = vm._malloc(entry.bytes.length);
            try {
                vm.HEAPU8.set(entry.bytes, bytes);
                assert.equal(vm._rill_program_load_module(program, bytes, entry.bytes.length), 0);
            } finally {
                vm._free(bytes);
            }
            assert.equal(vm._rill_program_prepare(program, 0), 0);
            // spec: CONTRACT-HOST-006(5), RMOD-ORIGINS-001(3)
            // Every function index addresses the one image. Constructors and
            // methods still report the source library of their class.
            assert.equal(vm._rill_machine_create_from_program(program, 0, ptr), 0);
            const machine = readLength();
            const name = vm._malloc(256);
            try {
                assert.equal(vm._rill_module_count(machine, ptr), 0);
                assert.equal(readLength(), 1);
                assert.equal(vm._rill_module_name(machine, 0, name, 256, ptr), 0);
                assert.equal(vm.UTF8ToString(name), 'ProvisionEntry');
                assert.equal(vm._rill_function_count(machine, 0, ptr), 0);
                const count = readLength();
                const origins = new Set();
                for (let i = 0; i < count; i++) {
                    assert.equal(vm._rill_function_module_name(machine, 0, i, name, 256, ptr), 0);
                    origins.add(vm.UTF8ToString(name));
                }
                for (const library of ['ProvisionEntry', 'AlphaProvider', 'ZetaProvider'])
                    assert.ok(origins.has(library), library);
            } finally {
                vm._free(name);
                vm._rill_machine_destroy(machine);
            }
            for (const [module, token] of [['ProvisionTokens', 'tokens.ts/Service'], ['ProvisionTokens', 'tokens.ts/Missing'],
                ['AlphaProvider', 'gear.ts/Shared'], ['ZetaProvider', 'gear.ts/Extra']])
                assert.equal(read(0, 0, module, token), 4);
            assert.equal(read(0, 0), 5);
            const size = readLength();
            const buffer = vm._malloc(size + 1);
            try {
                for (const [module, token] of [['AlphaProvider', 'gear.ts/Extra'], ['ProvisionTokens', 'tokens.ts/Empty']]) {
                    assert.equal(read(0, 0, module, token), 5);
                    assert.equal(readLength(), 2);
                    assert.equal(read(buffer, 3, module, token), 0);
                    assert.deepEqual([...vm.HEAPU8.subarray(buffer, buffer + 3)], [91, 93, 0]);
                }
                assert.equal(read(buffer, size), 5);
                assert.equal(readLength(), size);
                assert.equal(read(buffer, size + 1), 0);
                assert.equal(vm.HEAPU8[buffer + size], 0);
                assert.deepEqual(Buffer.from(vm.HEAPU8.subarray(buffer, buffer + size)), Buffer.from(nativeJson));
            } finally {
                vm._free(buffer);
            }
        } finally {
            if (program) vm._rill_program_release(program);
            vm._free(ptr);
        }
    } finally { await rm(directory, { recursive: true, force: true }); }
});

// spec: CMP-TOKEN-003(2), CMP-TOKEN-003(3), CMP-TOKEN-003(4), CMP-TOKEN-003(5), OPCODE-008(3), VM-TRAP-001(10)
// Exercise escaped type names, constructor failures and missing keys.
test('TypeScript providers agree on native and browser VMs', async () => {
    const { executable, bin, runtime, runNative } = await providerFixture();
    const compiler = fileURLToPath(new URL(executable('caldril-compile'), bin));
    const directory = await mkdtemp(join(tmpdir(), 'caldril-provision-parity-'));
    try {
        const compile = providerCompiler(compiler, directory);
        const tokens = await compile('ProvisionTokens', `
            export interface Generator { get(): number; }
            export const Parts: Provision<Generator> = Symbol("parts");`, [], { source: 'tokens.ts' });
        const tsProvider = (name, source, type, get) => compile(name, `
            import { Parts, type Generator } from "ProvisionTokens/tokens.ts";
            export class ${type} implements Generator {
                constructor(private offset = 7) {}
                get(): number { ${get} }
            }
            provide(Parts, ${type});`, [tokens.label], { source });
        const gearSource = process.platform === 'win32' ? 'gear.ts' : 'gear"s.ts';
        const plates = await tsProvider('TsZetaProvider', 'plate.ts', 'Plate', 'return 1;');
        const gears = await tsProvider('TsAlphaProvider', gearSource, 'Gear', 'return this.offset++;');
        const tsExpected = [
            { module: 'TsAlphaProvider', digest: contentDigest(gears.bytes), type: gearSource + '/Gear' },
            { module: 'TsZetaProvider', digest: contentDigest(plates.bytes), type: 'plate.ts/Plate' },
        ];
        const tsOutput = tsExpected.map(key => `${key.module}@${key.digest}:${key.type}\n`).join('');
        const references = [tokens.label, plates.label, gears.label];
        const script = await compile('ProviderGuest', `
            import { Parts } from "ProvisionTokens/tokens.ts";
            // TS-LINK-001(5). Check the provider result against the member the client uses.
            interface Item { get(): number; }
            function read(instance: Item): number { return instance.get(); }
            const found = providers(Parts);
            if (found.count() !== 2) throw new Error("count");
            let index = 0;
            for (const provider of found) {
                const key = provider.key();
                const fromText = ProviderKey.fromText(key.moduleName(), key.digest(), key.typeName());
                const selected = found.get(fromText);
                if (!selected.key().equals(found.at(index).key())) throw new Error("order");
                console.log(key.toString());
                const instance = selected.create();
                if (read(instance) !== (index === 0 ? 7 : 1)) throw new Error("create");
                if (index === 0 && (read(instance) !== 8 || read(selected.create()) !== 7)) throw new Error("fresh");
                index++;
            }
            const key = found.at(0).key();
            const moduleName = key.moduleName(), digest = key.digest(), typeName = key.typeName();
            const child = runIsolated(() => String(read(providers(Parts).get(ProviderKey.fromText(moduleName, digest, typeName)).create())));
            if (child !== "7") throw new Error("child");
        `, references, { source: 'guest.ts', main: true });
        const nativeScript = runNative(script, []);
        assert.equal(nativeScript.status, 0, nativeScript.error?.message ?? nativeScript.stderr);
        assert.equal(nativeScript.stdout, tsOutput);
        const browserScript = await runtime.run(script.bytes, {
            moduleLabel: script.label, moduleFiles: [], allow: 'all',
            providerToken: { module: 'ProvisionTokens', name: 'tokens.ts/Parts' },
        });
        assert.equal(browserScript.exitCode, 0, browserScript.error);
        assert.equal(browserScript.output, tsOutput);
        assert.deepEqual(browserScript.providers, tsExpected);

        const wrongDigest = '0'.repeat(64);
        for (const [name, key] of [
            ['WrongDigest', { ...tsExpected[0], digest: wrongDigest }],
            ['UnknownKey', { module: 'MissingProvider', digest: wrongDigest, type: 'No/SuchType' }],
        ]) {
            const strings = [key.module, key.digest, key.type].map(value => JSON.stringify(value)).join(', ');
            const lookup = await compile(name, `
                import { Parts } from "ProvisionTokens/tokens.ts";
                try { providers(Parts).get(ProviderKey.fromText(${strings})); }
                catch (error) { if (!(error instanceof Error)) throw error; throw new Error("caught: " + error.message); }
            `, references, { source: name + '.ts', main: true });
            const nativeMiss = runNative(lookup, []);
            assert.equal(nativeMiss.status, 1, nativeMiss.error?.message ?? nativeMiss.stderr);
            assert.match(nativeMiss.stderr, /trap Caldril.TypeScript.Runtime.Error: caught: no provider /);
            assert.ok(nativeMiss.stderr.includes(`${key.module}@${key.digest}:${key.type}`), nativeMiss.stderr);
            assert.ok(nativeMiss.stderr.includes('ProvisionTokens:tokens.ts/Parts'), nativeMiss.stderr);
            const browserMiss = await runtime.run(lookup.bytes, { moduleLabel: lookup.label,
                moduleFiles: [], allow: 'all' });
            assert.equal(browserMiss.exitCode, nativeMiss.status, browserMiss.error);
            assert.equal(browserMiss.error, nativeMiss.stderr);
        }

        // spec: CMP-TOKEN-003(2), CMP-TOKEN-003(5)
        for (const [name, constructor, invoke, expectedTrap] of [
            ['ProviderThrows', 'throw new Error("failed");', `
                let message = "created";
                try { part.create(); } catch (error) { if (!(error instanceof Error)) throw error; message = error.message; }
                if (message !== "failed") throw new Error(message);`, null],
            // CMP-HIL-005(3). Level 3 checks the absent read in the provider constructor.
            ['ProviderTraps', 'const items: number[] = []; this.value = items[0];', 'part.create();',
                /trap InvalidArray: ProviderTrapsItem\/item\.ts:\d+:\d+: InRange/],
            ['ProviderHeap', 'this.value = new Uint8Array(600000).length;',
                `interface Readable { read(): number; }
                 function read(item: Readable): number { return item.read(); }
                 runIsolated(() => String(read(providers(Items).at(0).create())), { heapBytes: 262144 });`,
                /trap Caldril.TypeScript.Runtime.Error: heap byte budget exhausted/],
            ['ProviderDepth', 'this.value = recurse(1);', 'part.create();', /trap BudgetExhausted:.*call depth/],
            ['ProviderBounds', '', 'providers(Items).at(-1);', /trap Caldril.TypeScript.Runtime.Error: There is no provider -1/],
        ]) {
            const items = await compile(name + 'Items', `
                export interface Value { read(): number; }
                export const Items: Provision<Value> = Symbol("items");`, [], { source: 'items.ts' });
            const item = await compile(name + 'Item', `
                import { Items, type Value } from "${name}Items/items.ts";
                export function recurse(depth: number): number { return depth + recurse(depth + 1); }
                export class Item implements Value {
                    private value = 1;
                    constructor() { ${constructor} }
                    read(): number { return this.value; }
                }
                provide(Items, Item);`, [items.label], { source: 'item.ts', level: name === 'ProviderTraps' ? '3' : '4' });
            const fixture = await compile(name, `
                import { Items } from "${name}Items/items.ts";
                const part = providers(Items).at(0);
                ${invoke}`, [items.label, item.label], { source: name + '.ts', main: true, level: name === 'ProviderTraps' ? '3' : '4' });
            const traps = join(directory, name + '.jsonl');
            const native = runNative(fixture, [], ['--traps-out', traps]);
            const records = [];
            const browser = await runtime.run(fixture.bytes, {
                moduleLabel: fixture.label, moduleFiles: [], allow: 'all',
                onTrap: record => records.push(record),
            });
            assert.equal(native.status, expectedTrap ? 1 : 0, native.error?.message ?? native.stderr);
            if (expectedTrap) assert.match(native.stderr, expectedTrap);
            assert.equal(browser.exitCode, native.status, browser.error);
            if (name === 'ProviderHeap')
                assertJoinedChild(native.stderr, await readFile(traps, 'utf8'), browser, records);
            else
                assert.equal(browser.error, native.stderr);
        }
    } finally {
        await rm(directory, { recursive: true, force: true });
    }
});

function contentDigest(bytes) {
    // spec: RMOD-ORIGINS-001(1)
    return createHash('sha256').update(bytes).digest('hex');
}
