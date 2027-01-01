// C0: the units a program is charged, and the step at which a
// limit stops it, are the same on the native VM and the WebAssembly one.
// These proofs count the units of single operations, most of which TypeScript does not reach one at a
// time, so they are saved compiled Caldril beside their sources.
// metering_shapes.ts exercises the shared work primitives and delivery.
// Different slice sizes report the same count and exhaustion boundary.
import test from 'node:test';
import assert from 'node:assert/strict';
import {existsSync} from 'node:fs';
import {readFile, mkdir, writeFile, mkdtemp, rm} from 'node:fs/promises';
import {execFile} from 'node:child_process';
import {promisify} from 'node:util';
import {fileURLToPath} from 'node:url';
import {join} from 'node:path';
import {tmpdir} from 'node:os';
import {RillRuntime} from '../../src/tools/browser/caldril-runtime.js';
const exec = promisify(execFile);
const root = new URL('../../../../', import.meta.url);
const exe = process.platform === 'win32' ? '.exe' : '';
const compiler = process.env.CALDRIL_COMPILE_PATH ?? fileURLToPath(new URL('bin/caldril-compile' + exe, root));
const runnerPath = process.env.CALDRIL_RUN_PATH ?? fileURLToPath(new URL('bin/caldril-run' + exe, root));
const savedStd = fileURLToPath(new URL('../natives/std/', import.meta.url));
const scratch = new URL('.tmp/vm-metering/', root);
await mkdir(scratch, {recursive: true});
const create = (await import('../../out/build/emscripten/caldril-vm.js')).default;

async function browserVm() {
  const vm = await create({noInitialRun: true, wasmBinary: await readFile(new URL('../../out/build/emscripten/caldril-vm.wasm', import.meta.url))});
  for (const dir of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(dir);
  for (const name of ['Std.rmod', 'Prelude.rmod']) vm.FS.writeFile('/caldril/std/' + name, await readFile(savedStd + name));
  return vm;
}

async function wasm(bytes, options) {
  return new RillRuntime(await browserVm(), [], []).run(bytes, {allow: 'console:write', ...options});
}

async function native(module, extra) {
  return exec(runnerPath, [module, '--module-path', savedStd, '--allow', 'console:write', ...extra])
    .then(result => ({...result, status: 0}))
    .catch(error => ({stdout: error.stdout, stderr: error.stderr, status: error.code}));
}

// VM-GC-003, VM-GC-006: weak entries return heap budget. Native and Wasm
// still produce the same output and metered work for the same weak program.
test('short-lived TypeScript keys fit a heap that the strong table exhausts', async () => {
  const directory = await mkdtemp(join(tmpdir(), 'caldril-weak-collections-'));
  try {
    const source = fileURLToPath(new URL('weak-collections.ts', import.meta.url));
    const module = join(directory, 'WeakCollections.rmod');
    const limits = ['--max-heap', '2097152', '--report-instructions'];
    await exec(compiler, ['compile', '--level', '4', source, '--output', module], {cwd: directory});
    const weak = await native(module, limits);
    assert.equal(weak.status, 0, weak.stderr);
    assert.equal(weak.stdout.replaceAll('\r\n', '\n'), '42 false\n');

    const browser = await new RillRuntime(await browserVm(), [], []).run(await readFile(module), {allow: 'console:write'});
    assert.equal(browser.exitCode, 0, browser.error);
    assert.equal(browser.output, weak.stdout.replaceAll('\r\n', '\n'));
    assert.equal(weak.stderr.trimEnd(), 'instructions: ' + browser.instructions);

    const strongSource = join(directory, 'strong.ts');
    const strongModule = join(directory, 'StrongCollections.rmod');
    await writeFile(strongSource, (await readFile(source, 'utf8')).replaceAll('WeakMap', 'Map'));
    await exec(compiler, ['compile', '--level', '4', strongSource, '--output', strongModule], {cwd: directory});
    const strong = await native(strongModule, limits);
    assert.notEqual(strong.status, 0);
    assert.match(strong.stderr, /BudgetExhausted.*heap byte budget exhausted/);
  } finally {
    await rm(directory, {recursive: true, force: true});
  }
});

async function nativeTestVm() {
  const module = new URL('../../out/build/emscripten/caldril-native-service-test.js', import.meta.url);
  const {default: createTest} = await import(module);
  return createTest({
    noInitialRun: true,
    wasmBinary: await readFile(new URL('caldril-native-service-test.wasm', module)),
  });
}

async function withNativeTestModule(bytes, check) {
  const vm = await nativeTestVm();
  const address = vm._malloc(bytes.length);
  try {
    vm.HEAPU8.set(bytes, address);
    check(vm, address, bytes.length);
  } finally {
    vm._free(address);
  }
}

// native_string_array and native_string_result are the native tests' modules.
function proofModule(name) {
  const beside = new URL('../portable/proofs/' + name + '.rmod', import.meta.url);
  return existsSync(beside) ? beside : new URL('../natives/' + name + '.rmod', import.meta.url);
}

async function compiledProof(name) {
  const module = fileURLToPath(new URL(name + '.rmod', scratch));
  await exec(compiler, ['compile', '--level', '4', fileURLToPath(new URL('../portable/proofs/' + name + '.ts', import.meta.url)), '--output', module]);
  return module;
}

// The compiler's output moves a total by a little with every change to it, so a recorded total is
// held to a tenth: enough to show that the work a proof is about is charged. The two VMs must
// agree exactly.
function assertNear(units, recorded) {
  assert.ok(Math.abs(units - recorded) <= recorded / 10, `${units} units, about ${recorded} expected`);
}

async function assertMeteredUnits(module, recorded, allow = 'console:write') {
  const counted = await native(fileURLToPath(module), ['--report-instructions', '--allow', allow]);
  assert.equal(counted.status, 0, counted.stderr);
  const units = Number(/^instructions: ([0-9]+)\n$/.exec(counted.stderr)?.[1]);
  assertNear(units, recorded);
  const browser = await wasm(await readFile(module), {allow});
  assert.equal(browser.exitCode, counted.status, browser.error);
  assert.equal(browser.instructions, String(units));
  assert.equal(browser.output, counted.stdout);
}

// spec: HOST-STEP-002(6), VM-ISO-001(3), VM-DIAG-014(2), VM-DIAG-014(3)
test('the browser and native drives charge deferred isolates to the root share', async () => {
  const name = 'metering_context_total';
  const bytes = await readFile(proofModule(name));
  const module = fileURLToPath(proofModule(name));
  const limit = 2048;
  const allow = 'spawn:invoke';
  const complete = await wasm(bytes, {allow});
  assert.equal(complete.exitCode, 0, complete.error);
  assert.ok(BigInt(complete.instructions) > BigInt(limit));

  const stopped = await wasm(bytes, {allow, maxInstructions: limit});
  const counted = await native(module, ['--allow', allow, '--max-instructions', String(limit)]);
  assert.equal(stopped.exitCode, 3);
  assert.equal(stopped.instructions, String(limit));
  assert.equal(counted.status, stopped.exitCode);
  assert.equal(counted.stderr, stopped.error);
});

// spec: CONTRACT-HOST-006(1)
test('a browser instruction limit checks ABI major 5 before calling the counted export', async () => {
  const vm = await browserVm();
  assert.equal(vm._rill_abi_version() >>> 16, 5);
  vm._rill_abi_version = () => 0x00040003;
  const ccall = vm.ccall;
  vm.ccall = (name, ...args) => {
    assert.notEqual(name, 'rill_browser_open_counted');
    return ccall(name, ...args);
  };
  const bytes = await readFile(proofModule('metering_context_total'));
  const result = await new RillRuntime(vm, [], []).run(bytes, {maxInstructions: 0});
  assert.equal(result.exitCode, 70);
  assert.match(result.error, /requires caldril_host ABI major 5 .*found 4\.3/);
});

// spec: OPCODE-006(2), OPCODE-006(3), VM-TRAP-012, VM-FIBER-011
test('an awaited fault preserves its message through repeated rethrows', async () => {
  const name = 'metering_exception_message';
  // The unhandled child fault materializes the 1 MiB report text once.
  // The parent catches and rethrows the shared message 2,000 times.
  await assertMeteredUnits(proofModule(name), 491230 + 1 + 65536);
});

// spec: OPCODE-006(2), OPCODE-006(5)
test('isolate startup charges for the argument bytes and captured array', async () => {
  const name = 'metering_spawn_arguments';
  await assertMeteredUnits(proofModule(name), 35127, 'spawn:invoke');
});

// spec: CONTRACT-NATIVES-008(2), CONTRACT-NATIVES-008(3), VM-NATIVE-003(4)
test('the native string array copy overdraws the same one-unit slice in WebAssembly', async () => {
  await withNativeTestModule(await readFile(proofModule('native_string_array')), (vm, address, length) => {
    // Same dispatch, allocations and bytes as NativeStringArrayTests on the native VM.
    assert.equal(vm._rill_test_string_array_boundary(address, length), 42);
  });
});

// spec: CONTRACT-HOST-006(1), CONTRACT-NATIVES-004(7)
test('callback contexts are i64 and counters saturate per machine in WebAssembly', async () => {
  const bytes = await readFile(new URL('../natives/native_string_array.rmod', import.meta.url));
  await withNativeTestModule(bytes, (vm, address, length) => {
    assert.equal(vm._rill_abi_version() >>> 16, 5);
    assert.equal(vm._rill_test_callback_context(address, length, 0x1_0000_0000n), 1);
  });
});

// spec: CONTRACT-NATIVES-004(4), VM-LAYOUT-003(1)
test('WebAssembly refuses malformed UTF-8 from a single native string return', async () => {
  await withNativeTestModule(await readFile(proofModule('native_string_result')), (vm, address, length) => {
    assert.equal(vm._rill_test_invalid_native_string(address, length), 1);
  });
});

// spec: CONTRACT-NATIVES-004(4), HOST-STEP-002(2)
test('a 1 MiB native string copy overdraws the same one-unit slice in WebAssembly', async () => {
  await withNativeTestModule(await readFile(proofModule('native_string_result')), (vm, address, length) => {
    assert.equal(vm._rill_test_native_string_boundary(address, length), 1);
  });
});

// spec: VM-GC-003(6), CONTRACT-NATIVES-004(1)
test('the browser publishes the allocation trap while allocation keeps failing', async () => {
  const vm = await nativeTestVm();
  vm.FS.writeFile('/fault.rmod', await readFile(proofModule('native_string_array')));
  assert.equal(vm._rill_test_add_collection_fault_library(), 0);
  assert.equal(vm.ccall('rill_browser_open', 'number', ['string', 'string', 'string'],
    ['/fault.rmod', '/', '']), 0);
  let remaining;
  try {
    assert.equal(vm._rill_browser_step(1), 3); // RILL_DRIVE_EXITED
    assert.equal(vm._rill_browser_exit_code(), 1);
    assert.equal(vm.UTF8ToString(vm._rill_browser_report()),
      'trap BudgetExhausted: allocation failed during native return collection\nstack:\n');
    assert.equal(vm.UTF8ToString(vm._rill_browser_instructions()), '19466');
  } finally {
    remaining = vm._rill_test_end_allocation_faults();
    vm._rill_browser_close();
  }
  assert.equal(remaining, 31);
});

// spec: OPCODE-006(4), INTRINSIC-004(5), HOST-STEP-002(1), HOST-STEP-002(2), VM-DIAG-014(2), VM-DIAG-014(3)
test('every shape of charge costs the same units, and a limit stops at the same step, on GCC and Emscripten', async () => {
  const module = await compiledProof('metering_shapes');
  const bytes = new Uint8Array(await readFile(module));

  const run = async (module, options) =>
    new RillRuntime(await browserVm(), [], []).run(module, {allow: 'console:write', ...options});
  const counted = await native(module, ['--report-instructions']);
  assert.equal(counted.status, 0, counted.stderr);
  assert.equal(counted.stdout, '65536 14 1999000 380 400 1.1111111111111112e+299 7 292 42 3\n');
  const units = /^instructions: ([0-9]+)$/m.exec(counted.stderr)?.[1];
  assertNear(Number(units), 252862);
  for (const budget of [7, 4096, 50000]) {
    const browser = await run(bytes, {budget});
    assert.equal(browser.exitCode, 0, browser.error);
    assert.equal(browser.output, counted.stdout);
    assert.equal(browser.instructions, units, `slices of ${budget}`);
  }

  // Limits in the middle of the run, one of them inside a concatenation's charge, which the step
  // that starts at it overdraws.
  for (const limit of [1000, 4200, Math.floor(Number(units) / 2)]) {
    const stopped = await native(module, ['--max-instructions', String(limit)]);
    assert.equal(stopped.status, 3, stopped.stderr);
    const browser = await run(bytes, {maxInstructions: limit});
    assert.equal(browser.exitCode, 3);
    assert.equal(browser.error, stopped.stderr);
    assert.equal(browser.output, stopped.stdout);
  }
});

// spec: VM-DIAG-014(3), HOST-STEP-002(2)
test('a limit reached while a parked receive is owed its message stops at the same count on GCC and Emscripten', async () => {
  const module = fileURLToPath(proofModule('metering_owed_delivery'));
  const bytes = new Uint8Array(await readFile(module));
  const counted = await native(module, ['--report-instructions']);
  assert.equal(counted.status, 0, counted.stderr);
  const units = Number(/^instructions: ([0-9]+)$/m.exec(counted.stderr)?.[1]);

  assert.equal(units, 1101);
  // A poll at this limit delivers the 4,000-byte message. It allocates
  // the result array and fills and copies its byte cells.
  const limit = 577;
  const reached = limit + 1 + 8 + 2 * (4000 / 16);
  const stopped = await native(module, ['--max-instructions', String(limit)]);
  assert.equal(stopped.stderr, `instruction budget ${limit} exhausted at ${reached}\n`);
  const browser = await wasm(bytes, {maxInstructions: limit});
  assert.equal(browser.exitCode, 3);
  assert.equal(browser.error, stopped.stderr);
  assert.equal(browser.instructions, String(reached));
});

// spec: HOST-STEP-005(2)
test('the browser VM requires a counted drive with a context share selector', async () => {
  const bytes = await readFile(proofModule('metering_exception_message'));
  await withNativeTestModule(bytes, (vm, address, length) => {
    assert.equal(vm._rill_test_share_selector_requires_counted_drive(address, length), 1);
  });
});

test('the browser exposes the entry module intrinsic grants before stepping', async () => {
  const vm = await browserVm();
  vm.FS.writeFile('/run/sleeper.rmod',
    await readFile(new URL('../../hosting/dotnet/Caldril.Hosting.Tests/Programs/sleeper.rmod', import.meta.url)));
  const open = vm.cwrap('rill_browser_open', 'number', ['string', 'string', 'string']);
  const current = vm.cwrap('rill_browser_current_machine', 'number', []);
  const moduleCount = vm.cwrap('rill_module_count', 'number', ['number', 'number']);
  const count = vm.cwrap('rill_module_required_grant_count', 'number', ['number', 'number', 'number']);
  const grant = vm.cwrap('rill_module_required_grant', 'number', ['number', 'number', 'number', 'number']);
  const close = vm.cwrap('rill_browser_close', null, []);
  const out = vm._malloc(12);
  try {
    assert.equal(open('/run/sleeper.rmod', '/caldril/std', ''), 0,
      vm.cwrap('rill_browser_diagnostic', 'string', [])());
    const machine = current();
    assert.ok(machine);
    const fields = () => new DataView(vm.HEAPU8.buffer, out, 12);
    assert.equal(moduleCount(machine, out), 0);
    assert.ok(fields().getUint32(0, true) >= 1);
    assert.equal(count(machine, 0, out), 0);
    assert.equal(fields().getUint32(0, true), 1);
    fields().setUint32(0, 12, true);
    assert.equal(grant(machine, 0, 0, out), 0);
    assert.equal(fields().getUint32(4, true), 3); // RILL_SERVICE_CLOCK
    assert.equal(fields().getUint32(8, true), 1 << 4); // RILL_RIGHT_INVOKE
  } finally {
    vm._free(out);
    close();
  }
});

// spec: HOST-STEP-002(7), VM-CAP-009(4), VM-CAP-009(5), VM-ISO-006(4)
test('a child allowance stops at the same boundary in an independent or deferred isolate', async () => {
  const name = 'child_unit_allowance';
  const module = fileURLToPath(proofModule(name));
  const bytes = await readFile(module);
  const allow = ['console:write', 'spawn:invoke'];
  const nativeGrants = allow.flatMap(grant => ['--allow', grant]);
  // The uncounted native drive uses independent threads. Fixed-share CLI
  // drives and the browser runner defer children to the root drive.
  const independent = await native(module, nativeGrants);
  assert.equal(independent.status, 0, independent.stderr);
  // Includes the full charge of the crossing 4 KiB allocation.
  const usedByChild = 282;
  assert.equal(independent.stdout,
    `isolate unit allowance 32 exhausted at ${usedByChild}\n`);

  const complete = await wasm(bytes, {allow, budget: 7});
  assert.equal(complete.exitCode, 0, complete.error);
  assert.equal(complete.output, independent.stdout);
  const limit = Number(complete.instructions);
  assert.ok(Number.isSafeInteger(limit) && limit > usedByChild);
  const deferred = await native(module, [...nativeGrants, '--report-instructions', '--max-instructions', String(limit)]);
  assert.equal(deferred.status, 0, deferred.stderr);
  assert.equal(deferred.stdout, independent.stdout);
  assert.equal(deferred.stderr, `instructions: ${limit}\n`);
  for (const budget of [1, 20000]) {
    const result = await wasm(bytes, {allow, budget, maxInstructions: limit});
    assert.equal(result.exitCode, 0, result.error);
    assert.equal(result.instructions, complete.instructions);
    assert.equal(result.output, independent.stdout);
  }
});

// OPCODE-006, INTRINSIC-007: both machines charge the same limb work,
// including the check that raises the program's catchable RangeError.
test('bigint arithmetic, traps and metered work agree on native and browser', async () => {
  const directory = await mkdtemp(join(tmpdir(), 'caldril-bigint-'));
  try {
    const source = join(directory, 'bigint.ts');
    const module = join(directory, 'BigInt.rmod');
    await writeFile(source, `
      const a = BigInt("0xffffffffffffffffffff");
      const b = 0x1234_5678_9abc_def0n;
      const product = a * b;
      console.log(product / a === b, (product % a).toString(36), Number(9007199254740993n));
      try { a << 1048576n; } catch (err) { console.log(err instanceof RangeError); }
    `);
    await exec(compiler, ['compile', '--level', '4', source, '--output', module], {cwd: directory});
    const counted = await native(module, ['--report-instructions']);
    assert.equal(counted.status, 0, counted.stderr);
    assert.equal(counted.stdout.replaceAll('\r\n', '\n'), 'true 0 9007199254740992\ntrue\n');
    const browser = await new RillRuntime(await browserVm(), [], []).run(await readFile(module), {allow: 'console:write'});
    assert.equal(browser.exitCode, 0, browser.error);
    assert.equal(browser.output, counted.stdout.replaceAll('\r\n', '\n'));
    assert.equal(counted.stderr.trimEnd(), 'instructions: ' + browser.instructions);
  } finally {
    await rm(directory, {recursive: true, force: true});
  }
});

// spec: INTRINSIC-013(3)
// spec: INTRINSIC-013(4)
// spec: INTRINSIC-013(5)
test('level 4 rejects a lost byte write and both VMs agree on valid views', async () => {
  const directory = await mkdtemp(join(tmpdir(), 'caldril-byte-views-'));
  try {
    for (const trap of [false, true]) {
      const source = join(directory, trap ? 'bounds.ts' : 'views.ts');
      const module = join(directory, trap ? 'Bounds.rmod' : 'Views.rmod');
      await writeFile(source, `
        const buffer = new ArrayBuffer(4096);
        const view = new Uint8Array(buffer);
        const alias = view.subarray(1, 17);
        const data = new DataView(buffer, 1, 10);
        view.fill(22);
        data.setBigUint64(1, 18446744073709551613n);
        if (alias.length <= 1) throw new Error("short alias");
        alias[0] = 22;
        console.log(alias[1], data.getBigInt64(1), view.buffer === alias.buffer);
        view.copyWithin(100, 0, 200);
        const copy = view.slice(100, 200);
        if (copy.length <= 2) throw new Error("short copy");
        console.log(copy[0], copy[1], copy[2], copy.byteLength);
        try { data.getFloat64(3); } catch (error) { console.log(error instanceof RangeError); }
        ${trap ? 'view[4096] = 1;' : ''}
      `);
      // CMP-HIL-005(6). A view cannot grow. Only the store should be refused.
      const build = () => exec(compiler, ['compile', '--level', '4', source, '--output', module], {cwd: directory});
      if (trap) {
        await assert.rejects(build(), error => {
          assert.equal(error.code, 1);
          assert.match(error.stderr, /RILL0400.*typed-array write.*level 4/);
          assert.equal(existsSync(module), false);
          return true;
        });
        continue;
      }
      await build();
      const counted = await native(module, ['--report-instructions']);
      const browser = await new RillRuntime(await browserVm(), [], []).run(
        await readFile(module), {allow: 'console:write'});
      assert.equal(browser.exitCode, counted.status);
      assert.equal(browser.output, '255 -3n true\n22 22 255 100\ntrue\n');
      assert.equal(browser.output, counted.stdout.replaceAll('\r\n', '\n'));
      assert.equal(counted.status, 0, counted.stderr);
      assert.equal(browser.error, '');
      assert.equal(counted.stderr.trimEnd(), 'instructions: ' + browser.instructions);
    }
  } finally {
    await rm(directory, {recursive: true, force: true});
  }
});
