import assert from 'node:assert/strict';
export function assertHostResults(native, browser, expected) {
  const success = expected.endsWith('\n');
  assert.equal(native.signal, null, 'native process signal');
  assert.equal(native.status, success ? 0 : 1, 'native process exit status');
  assert.equal(browser.exitCode, success ? 0 : 1, 'wasm exit status');
  assert.equal(native.stdout, success ? expected : '', 'native stdout');
  assert.equal(browser.output, native.stdout, 'wasm stdout');
  assert.equal(browser.error, native.stderr, 'native/wasm stderr');
  if (success) assert.equal(native.stderr, '', 'success stderr');
  else assert.ok(native.stderr.includes(expected), 'expected trap diagnostic');
}

// spec: VM-DIAG-009(8)
// caldril-run prints the cause after the VM's report. The browser
// exposes the same cause as data. Check the complete text and both streams.
export function assertJoinedChild(nativeError, nativeStream, browser, records) {
  assert.deepEqual(records, nativeStream.trimEnd().split(/\r?\n/).map(line => JSON.parse(line)));
  const joined = browser.trapDetails.joined;
  assert.ok(joined !== null);
  const child = records.find(record => record.isolate === joined);
  assert.ok(child);
  assert.equal(child.joined, null);
  let cause = `caused by isolate ${joined}:\n${child.name}: ${child.message}\n`;
  for (const frame of child.frames) {
    const { module, function: name, pc, source } = frame;
    const location = source ? `${source.file}:${source.start}..${source.end}` : '<unknown>';
    cause += `  at ${module}!${name} pc=0x${pc.toString(16).padStart(4, '0')} ${location}\n`;
  }
  assert.equal(nativeError, browser.error + cause, 'native/wasm report and cause');
}
