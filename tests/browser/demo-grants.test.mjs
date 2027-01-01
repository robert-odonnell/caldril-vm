import test from 'node:test';
import assert from 'node:assert/strict';
import {readFile} from 'node:fs/promises';
import {runInNewContext} from 'node:vm';

// Execute the actual demo's runtime invocation with a recording runtime.
for (const [name, required] of [
  ['main', 'console:write'],
  ['typescript', 'console:write'],
]) {
  test(name + ' passes its minimum explicit service grants', async () => {
    const source = await readFile(new URL('../../../caldril-compiler/src/csharp/tools/caldril-browser/wwwroot/' + name + '.js', import.meta.url), 'utf8');
    const invocation = source.match(/runtime\.run\([\s\S]*?\);/)[0];
    let options;
    runInNewContext(invocation, {
      runtime: {run(_bytes, passed) { options = passed; }},
      compiled: {module: new Uint8Array()}, moduleBytes: new Uint8Array(), libraryBytes: new Uint8Array(),
      MODULE_NAME: 'smoke', files: {}, write() {}, IDLE_SLEEP_MS: 4,
    });
    // The invocation ran in another realm, whose arrays have their own prototype.
    assert.equal(JSON.stringify(options?.allow), JSON.stringify(required));
  });
}
