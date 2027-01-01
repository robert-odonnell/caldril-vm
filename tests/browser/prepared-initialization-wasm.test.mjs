import test from 'node:test';
import assert from 'node:assert/strict';
import {mkdir, readFile} from 'node:fs/promises';
import {execFile} from 'node:child_process';
import {promisify} from 'node:util';
import {fileURLToPath} from 'node:url';

const exec = promisify(execFile);
const root = new URL('../../../../', import.meta.url);
const exe = process.platform === 'win32' ? '.exe' : '';
const compiler = process.env.CALDRIL_COMPILE_PATH ?? fileURLToPath(new URL('bin/caldril-compile' + exe, root));
const runnerPath = process.env.CALDRIL_RUN_PATH ?? fileURLToPath(new URL('bin/caldril-run' + exe, root));
const bundle = new URL('../../out/build/emscripten/', import.meta.url);

function runVm(vm, modules, entry, prepared) {
  const scratch = vm._malloc(144);
  assert.ok(scratch);
  const options = scratch;
  const out = scratch + 8;
  const mode = out + 4;
  const units = out + 8;
  const drive = out + 16;
  const exit = drive + 32;
  const usage = exit + 24;
  const view = () => new DataView(vm.HEAPU8.buffer);
  let program = 0, machine = 0;
  try {
    view().setUint32(options, 8, true);
    view().setUint32(options + 4, 8, true); // Collect during initialization.
    assert.equal(prepared ? vm._rill_program_create(options, out)
                          : vm._rill_machine_create(options, out), 0);
    if (prepared) program = view().getUint32(out, true);
    else machine = view().getUint32(out, true);

    for (const bytes of modules) {
      const input = vm._malloc(bytes.length);
      assert.ok(input);
      try {
        vm.HEAPU8.set(bytes, input);
        assert.equal(prepared ? vm._rill_program_load_module(program, input, bytes.length)
                              : vm._rill_machine_load_module(machine, input, bytes.length), 0);
      } finally {
        vm._free(input);
      }
    }
    const select = prepared ? 'rill_program_prepare' : 'rill_machine_select_entry';
    assert.equal(vm.ccall(select, 'number', ['number', 'string'],
      [prepared ? program : machine, entry]), 0);
    if (prepared) {
      assert.equal(vm._rill_program_initialization(program, mode, units), 0);
      assert.equal(view().getUint32(mode, true), 1); // RILL_PROGRAM_INIT_SNAPSHOT
      assert.ok(view().getBigUint64(units, true) > 0n);
      assert.equal(vm._rill_machine_create_from_program(program, 0, out), 0);
      machine = view().getUint32(out, true);
    }

    assert.equal(vm._rill_stdhost_register_console(machine, 0), 0);
    assert.equal(vm._rill_grant_root(machine, 1, 1 << 6), 0); // console:write
    assert.equal(vm._rill_machine_begin(machine), 0);
    view().setUint32(drive, 32, true);
    for (let i = 0; i < 20; ++i) {
      assert.equal(vm._rill_machine_step(machine, 50000n, drive), 0);
      if (view().getUint32(drive + 4, true) === 3) break; // RILL_DRIVE_EXITED
    }
    view().setUint32(exit, 20, true);
    assert.equal(vm._rill_machine_exit(machine, exit), 0);
    assert.equal(view().getUint32(exit + 4, true), 0); // RILL_EXIT_RETURNED
    view().setUint32(usage, 64, true);
    assert.equal(vm._rill_machine_accounting(machine, usage), 0);
    return vm.HEAPU8.slice(usage, usage + 64);
  } finally {
    if (machine) vm._rill_machine_destroy(machine);
    if (program) vm._rill_program_release(program);
    vm._free(scratch);
  }
}

// spec: CONTRACT-HOST-012(3), OPCODE-007(1), CONTRACT-HOST-004(9)
for (const [project, expected] of [['prepared_initialization', 'first:42:2'], ['library_entry', '1:state,added,own']])
test(`a WebAssembly snapshot of ${project} preserves fresh output and resource accounting`, async () => {
  const scratch = new URL('.tmp/prepared-initialization-wasm/', root);
  await mkdir(scratch, {recursive: true});
  const entry = `${project}.ts.verify`;
  const library = fileURLToPath(new URL(`${project}.rhil`, scratch));
  const module = fileURLToPath(new URL(`${project}.Host.rmod`, scratch));
  await exec(compiler, ['compile', '--level', '4',
    fileURLToPath(new URL(`../portable/proofs/${project}.rproj`, import.meta.url)),
    '--output', library]);
  await exec(compiler, ['link', '--level', '4', '--host', project, '--entry', entry, '-r', library, '-o', module]);
  const modules = [await readFile(module)];
  const {stdout, stderr} = await exec(runnerPath,
    [module, '--entry', entry, '--allow', 'console:write', '--report-instructions']);
  assert.equal(stdout, expected + '\n');
  const units = BigInt(/^instructions: (\d+)$/m.exec(stderr)[1]);

  const create = (await import(new URL('caldril-vm.js', bundle))).default;
  const wasmBinary = await readFile(new URL('caldril-vm.wasm', bundle));
  const run = async prepared => {
    const output = [];
    const vm = await create({noInitialRun: true, wasmBinary, print: line => output.push(line)});
    const accounting = runVm(vm, modules, entry, prepared);
    assert.deepEqual(output, [stdout.trimEnd()]);
    assert.equal(new DataView(accounting.buffer).getBigUint64(8, true), units);
    return accounting;
  };
  assert.deepEqual(await run(true), await run(false));
});
