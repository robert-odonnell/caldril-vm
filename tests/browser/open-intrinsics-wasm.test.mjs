// An ordinary module may call any public intrinsic, on the native VM and in WebAssembly. What each
// operation refuses, it refuses for every caller.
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
const exe = process.platform === 'win32' ? '.exe' : '';
const compiler = process.env.CALDRIL_COMPILE_PATH ?? fileURLToPath(new URL('bin/caldril-compile' + exe, root));
const runnerPath = process.env.CALDRIL_RUN_PATH ?? fileURLToPath(new URL('bin/caldril-run' + exe, root));
const savedStd = fileURLToPath(new URL('../natives/std/', import.meta.url));

async function browser(bytes) {
    const build = new URL('../../out/build/emscripten/', import.meta.url);
    const create = (await import(new URL('caldril-vm.js', build))).default;
    const vm = await create({ noInitialRun: true, wasmBinary: await readFile(new URL('caldril-vm.wasm', build)) });
    for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);
    for (const name of ['Std.rmod', 'Prelude.rmod'])
        vm.FS.writeFile('/caldril/std/' + name, await readFile(join(savedStd, name)));
    return new RillRuntime(vm, [], []).run(bytes, { allow: ['console:write', 'spawn:invoke'] });
}

// Runs a module on both VMs, which must agree on everything.
async function agree(module) {
    const native = await run(runnerPath, [module, '--module-path', savedStd, '--allow', 'console:write',
        '--allow', 'spawn:invoke', '--report-instructions']).then(result => ({ ...result, code: 0 }), error => error);
    const wasm = await browser(await readFile(module));
    assert.equal(wasm.exitCode, native.code, wasm.error);
    assert.equal(wasm.output, native.stdout.replaceAll('\r\n', '\n'));
    assert.equal(native.stderr.replaceAll('\r\n', '\n').trimEnd(),
        (wasm.error ? wasm.error.trimEnd() + '\n' : '') + 'instructions: ' + wasm.instructions);
    return wasm;
}

// Compiles TypeScript and runs it on both VMs.
async function both(name, source) {
    const directory = await mkdtemp(join(tmpdir(), 'open-intrinsics-'));
    try {
        const input = join(directory, name + '.ts');
        const module = join(directory, name + '.rmod');
        await writeFile(input, source);
        await run(compiler, ['compile', '--level', '4', input, '--output', module], { cwd: directory });
        return await agree(module);
    } finally {
        await rm(directory, { recursive: true, force: true });
    }
}

// The compiler reserves generic intrinsic declarations for the runtime. Saved modules
// exercise the VM checks independently of which declarations TypeScript accepts.
const saved = name => agree(fileURLToPath(new URL(`./saved/${name}.rmod`, import.meta.url)));

// spec: INTRINSIC-002(6), INTRINSIC-008(1), INTRINSIC-008(4), INTRINSIC-010(1), INTRINSIC-011(1), INTRINSIC-012(1), VM-ISO-006(4)
test('a TypeScript module calls the intrinsics it declares on both VMs', async () => {
    const result = await both('Open', await readFile(new URL('open-intrinsics.ts', import.meta.url), 'utf8'));
    assert.equal(result.exitCode, 0, result.error);
    assert.equal(result.output, '{"b":[1,true],"a":null}\n2\n2a true true\ntrue false 3 3 4\n');
});

// spec: INTRINSIC-002(6), INTRINSIC-008(1), INTRINSIC-008(4), INTRINSIC-011(1), INTRINSIC-012(1), VM-ISO-006(4)
test('an ordinary module calls the intrinsics itself on both VMs', async () => {
    const result = await saved('open-intrinsics');
    assert.equal(result.exitCode, 0, result.error);
    assert.equal(result.output,
        'true kept true false\n2a 1 42 true\ntrue false 3 3 4\n' +
        'STRASSE οδος\n42\n3 0, 3 0\n');
});

// spec: INTRINSIC-008(2)
test('an ordinary module reports a verified provider miss on both VMs', async () => {
    const result = await saved('Miss');
    assert.match(result.error, /ProviderNotFound: no provider none@d:t for Miss:Parts/);
});

// spec: INTRINSIC-008(2)
test('TypeScript cannot redeclare the generic provider factory', async () => {
    await assert.rejects(both('Provider', `/** @intrinsic provider_create */
declare function call<T>(data: string[], index: number): T;
call<object>(["", "", "", "", ""], 0);
`), { stderr: /RILL0400.*generic intrinsic 'provider_create'/ });
});

const refusals = [
    ['ProviderMiss', 'provider_not_found', '(data: string[], moduleName: string, digest: string, typeName: string): void',
        '(["", "", "", "", ""], "a", "b", "c")', /InvalidArray: expected a VM-issued provider collection/],
    ['RegexStart', 'regex_match', '(pattern: string, flags: string, text: string, start: number, mode: number): number[] | undefined',
        '("a", "", "é", 1, 0)', /InvalidString: regex start is not a code-point boundary/],
    ['RegexMode', 'regex_match', '(pattern: string, flags: string, text: string, start: number, mode: number): number[] | undefined',
        '("a", "", "a", 0, 9)', /TypeMismatch: invalid regex match mode/],
    ['BigInt', 'bigint_unary', '(value: bigint, operation: number): bigint | undefined', '(1n, 7)',
        /InvalidCallArgs: unknown bigint unary operation/],
];
for (const [name, intrinsic, signature, operands, trap] of refusals) {
    // spec: INTRINSIC-002(6)
    test(`${name}: an intrinsic refuses a wrong operand from a TypeScript module on both VMs`, async () => {
        const result = await both(name, `/** @intrinsic ${intrinsic} */\ndeclare function call${signature};\ncall${operands};\n`);
        assert.notEqual(result.exitCode, 0);
        assert.match(result.error, trap);
    });
}

const savedRefusals = [
    // Caldril.Backend.Tests.LinkedOriginTests.AForgedProviderCollectionCannotCreateAnObject
    ['refuse-provider-collection', /InvalidArray: expected a VM-issued provider collection/],
    ['refuse-weak-table', /InvalidHandle: .*handle/],
    ['refuse-weak-key', /InvalidHandle: invalid weak table key/],
    ['refuse-outcome-code', /InvalidCallArgs: invalid isolate outcome code buffer/],
    ['refuse-outcome-details', /InvalidCallArgs: invalid isolate outcome buffers/],
    ['refuse-byte-view', /InvalidHandle/],
];
for (const [name, trap] of savedRefusals) {
    // spec: INTRINSIC-002(6)
    test(`${name}: an intrinsic refuses a wrong operand from an ordinary module on both VMs`, async () => {
        const result = await saved(name);
        assert.notEqual(result.exitCode, 0);
        assert.match(result.error, trap);
    });
}
