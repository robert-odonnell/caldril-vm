import test from 'node:test';
import assert from 'node:assert/strict';
import {existsSync} from 'node:fs';
import {readFile, mkdir} from 'node:fs/promises';
import {execFile} from 'node:child_process';
import {promisify} from 'node:util';
import {fileURLToPath} from 'node:url';
import {RillRuntime} from '../../src/tools/browser/caldril-runtime.js';
import {assertHostResults} from './host-result-assertions.mjs';
const exec = promisify(execFile);
const root = new URL('../../../../', import.meta.url);
const exe = process.platform === 'win32' ? '.exe' : '';
const compiler = process.env.CALDRIL_COMPILE_PATH ?? fileURLToPath(new URL('bin/caldril-compile' + exe, root));
// The packaged caldril-run: the Release VM package.build copies into bin/.
const runnerPath = process.env.CALDRIL_RUN_PATH ?? fileURLToPath(new URL('bin/caldril-run' + exe, root));
const savedStd = fileURLToPath(new URL('../natives/std/', import.meta.url));
const scratch = new URL('.tmp/vm-hardening/', root);
await mkdir(scratch, {recursive:true});
const create = (await import('../../out/build/emscripten/caldril-vm.js')).default;
// A proof about records, fixed-width arrays or a right TypeScript never lacks is saved compiled Caldril
// beside its source; the others are TypeScript.
async function proof(name) {
  const saved = new URL('../portable/proofs/'+name+'.rmod',import.meta.url);
  if (existsSync(saved)) return fileURLToPath(saved);
  const output = fileURLToPath(new URL(name+'.rmod',scratch));
  await exec(compiler,['compile', '--level', '4',fileURLToPath(new URL('../portable/proofs/'+name+'.ts',import.meta.url)),'--output',output]);
  return output;
}
async function wasm(bytes, options = {allow:'console:write'}) {
  const vm = await create({noInitialRun:true, wasmBinary:await readFile(new URL('../../out/build/emscripten/caldril-vm.wasm', import.meta.url))});
  for (const dir of ['/caldril','/caldril/std','/run']) vm.FS.mkdir(dir);
  for (const name of ['Std.rmod','Prelude.rmod']) vm.FS.writeFile('/caldril/std/'+name, await readFile(savedStd+name));
  return new RillRuntime(vm,[],[]).run(bytes, options);
}
for (const [name, expected] of [
  ['gc_million','built\n'],
  ['record_graph','-1262240991 -769960839\n'],
  ['array_wrap','InvalidArray: array byte size exceeds portable limit'],
  ['deep_recursion','BudgetExhausted: call depth budget exhausted'],
  ['single_allocation','BudgetExhausted: single allocation byte budget exhausted'],
  ['timing_channel','GrantMissing: timer_wait_ms requires clock:invoke'],
]) {
  test(name+' agrees on GCC and Emscripten', async () => {
    const output = await proof(name);
    const native = await exec(runnerPath,[output,'--module-path',savedStd,'--allow','console:write']).then(result => ({...result, status:0, signal:null}))
      .catch(error => ({stdout:error.stdout, stderr:error.stderr, status:error.code, signal:error.signal ?? null}));
    const browser = await wasm(new Uint8Array(await readFile(output)));
    assertHostResults(native, browser, expected);
  });
}
test('browser defaults grant no console authority',async()=>{
  const output=await proof('console_authority');
  const bytes=new Uint8Array(await readFile(output));
  const denied=await wasm(bytes,{});
  assert.match(denied.error,/GrantMissing/); assert.equal(denied.output,'');
  const allowed=await wasm(bytes,{allow:'console:write'});
  assert.equal(allowed.output,'authority\n');
});
