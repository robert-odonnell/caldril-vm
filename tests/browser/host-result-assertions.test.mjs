import test from 'node:test';
import assert from 'node:assert/strict';
import {assertHostResults} from './host-result-assertions.mjs';
const native = {status:0, signal:null, stdout:'ok\n', stderr:''};
const browser = {exitCode:0, output:'ok\n', error:''};
for (const [name, patch] of [
  ['nonzero status', {status:7}], ['signal', {signal:'SIGSEGV'}],
  ['unexpected stderr', {stderr:'failure'}],
]) {
  test('rejects correct output with '+name, () => {
    assert.throws(() => assertHostResults({...native, ...patch}, browser, 'ok\n'));
  });
}
test('rejects trap output contamination', () => {
  assert.throws(() => assertHostResults(
    {status:1, signal:null, stdout:'unexpected', stderr:'BudgetExhausted'},
    {exitCode:1, output:'', error:'BudgetExhausted'}, 'BudgetExhausted'));
});
