// Run after building rill_host_conformance, caldril-compile and rill_vm_browser.
import test from 'node:test';
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { execFile } from 'node:child_process';
import { promisify } from 'node:util';
import { fileURLToPath } from 'node:url';
import { RillRuntime } from '../../src/tools/browser/caldril-runtime.js';

const root = new URL('../../../../', import.meta.url);
const run = promisify(execFile);
function sections(bytes) {
  const result = new Map();
  for (let i = 0; i < bytes.readUInt32LE(8); i++) {
    const entry = bytes.readUInt32LE(12) + i * 12;
    result.set(bytes.readUInt32LE(entry), bytes.subarray(bytes.readUInt32LE(entry + 4), bytes.readUInt32LE(entry + 4) + bytes.readUInt32LE(entry + 8)));
  }
  return result;
}
function forgeTogether(bytes) {
  const forged = Buffer.from(bytes), table = sections(forged), witness = table.get(24), itables = table.get(14);
  const klass = witness.readUInt32LE(10), iface = witness.readUInt32LE(14), constructor = witness.readUInt32LE(18);
  witness.writeUInt32LE(constructor, 27);
  let offset = 4, changed = false;
  const count = () => { let value = 0, shift = 0, part; do { part = itables[offset++]; value |= (part & 127) << shift; shift += 7; } while (part & 128); return value; };
  const classes = count();
  for (let c = 0; c < classes; c++) {
    const owner = itables.readUInt32LE(offset); offset += 4;
    const interfaces = count();
    for (let i = 0; i < interfaces; i++) {
      const contract = itables.readUInt32LE(offset); offset += 4;
      const methods = count();
      for (let m = 0; m < methods; m++) {
        const parameters = count(); offset += parameters * 7 + 5;
        if (owner === klass && contract === iface && m === 0) { itables.writeUInt32LE(constructor, offset); changed = true; }
        offset += 4;
      }
    }
  }
  assert.equal(changed, true);
  return forged;
}

test('C ABI and browser host refuse a joint witness/dispatch signature forgery', async () => {
  // TypeScript writes this witness only for a provider, so the module is saved compiled Caldril.
  const program = new URL('./saved/metadata-conformance.rmod', import.meta.url);
  const valid = await readFile(program);
  // The Debug build's conformance client (rl run vm.build), as the VM's own suite runs it.
  const abi = process.env.RILL_HOST_CONFORMANCE_PATH ?? fileURLToPath(new URL(process.platform === 'win32'
    ? 'components/caldril-vm/out/build/windows-msvc/Debug/rill_host_conformance.exe' : 'components/caldril-vm/out/build/linux-gcc/Debug/rill_host_conformance', root));
  const result = await run(abi, ['interface-conformance', fileURLToPath(program)]);
  assert.match(result.stdout, /joint witness\/dispatch signature forgery refused/);
  const create = (await import(new URL('../../out/build/emscripten/caldril-vm.js', import.meta.url))).default;
  const vm = await create({ noInitialRun: true, wasmBinary: await readFile(new URL('../../out/build/emscripten/caldril-vm.wasm', import.meta.url)) });
  for (const directory of ['/caldril', '/caldril/std', '/run']) vm.FS.mkdir(directory);
  const runtime = new RillRuntime(vm, [], []);
  const accepted = await runtime.run(valid);
  assert.equal(accepted.loadDetails, undefined, accepted.error);
  assert.equal(accepted.exitCode, 42, accepted.error);
  const refused = await runtime.run(forgeTogether(valid));
  assert.match(refused.error, /closed interface dispatch signature mismatch/);
  assert.equal(refused.loadDetails?.code, 'module-invalid');
});
