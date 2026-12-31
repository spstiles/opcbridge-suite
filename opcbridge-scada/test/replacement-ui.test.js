const test = require('node:test');
const assert = require('node:assert/strict');
const vm = require('node:vm');
const source = require('node:fs').readFileSync(`${__dirname}/../public/app.js`, 'utf8');
const code = source.slice(source.indexOf('async function openReplacementSetup('), source.indexOf('function wireRedundancyAddressSetup()'));
const plan = phase => ({ operation_id: 'a'.repeat(32), phase, source_hostname: 'survivor', failed_hostname: 'failed', replacement_hostname: 'new-server', replacement_address: '192.0.2.4' });
function fixture(initial = null) {
  const elements = new Map(), calls = []; let overlay = null, interval, cleared = false, pending;
  const element = selector => {
    if (!elements.has(selector)) elements.set(selector, { hidden: false, disabled: false, textContent: '', value: '' });
    return elements.get(selector);
  };
  const ctx = vm.createContext({ URL, URLSearchParams,
    window: { location: { hostname: '192.0.2.50', search: '', assign() { assert.fail('unexpected navigation'); } } },
    document: { getElementById: () => overlay,
      createElement: () => ({ querySelector: element, querySelectorAll: () => [...elements].filter(([key]) => key.startsWith('[data-') && !['[data-status]', '[data-review]', '[data-inputs]'].includes(key)).map(([, item]) => item), remove() { overlay = null; } }),
      body: { append(value) { overlay = value; } } },
    els: { configureRedundancyStatus: element('card-status') }, refreshRedundancyStatus() {},
    setInterval: fn => { interval = fn; return 1; }, clearInterval: () => { cleared = true; },
    apiGet: async url => url === '/api/redundancy/status' ? { shared_address: '192.0.2.50', status: { quorum_ok: true, active_node: 'peer1' } } : { replacement: initial },
    apiPostJson: async (url, body) => {
      calls.push({ url, body });
      if (url.endsWith('/preview')) return new Promise(resolve => { pending = resolve; });
      return { replacement: plan(url.endsWith('/prepare') ? 'prepared' : url.endsWith('/cancel') ? 'cancelled' : 'committed') };
    }
  });
  vm.runInContext(code, ctx);
  return { ctx, element, calls, interval: () => interval, resolve: value => pending(value), cleared: () => cleared };
}
test('replacement review gives immediate feedback, clears the code and starts one prepared operation', async () => {
  const f = fixture(); await f.ctx.openReplacementSetup();
  f.element('#replacementAddress').value = '192.0.2.4'; f.element('#replacementCode').value = 'private-pairing-code';
  const reviewing = f.element('[data-preview]').onclick();
  assert.equal(f.element('[data-preview]').disabled, true);
  assert.match(f.element('[data-status]').textContent, /Checking/);
  f.resolve({ replacement: plan('preview') }); await reviewing;
  assert.equal(f.element('#replacementCode').value, '');
  assert.equal(f.element('[data-start]').hidden, false);
  assert.match(f.element('[data-review]').textContent, /survivor stays active/);
  await f.element('[data-start]').onclick();
  assert.deepEqual(f.calls.map(call => call.url.split('/').pop()), ['preview', 'prepare', 'execute']);
  assert.equal(f.calls[2].body.operation_id, 'a'.repeat(32));
  assert.equal(f.element('[data-start]').hidden, true);
  assert.match(f.element('[data-status]').textContent, /background/);
  f.element('[data-close]').onclick(); assert.equal(f.cleared(), true);
  assert.equal(f.calls.some(call => call.url.endsWith('/cancel')), false);
});
test('reopening a prepared replacement resumes without another pairing code', async () => {
  const f = fixture(plan('prepared')); await f.ctx.openReplacementSetup();
  assert.equal(f.element('[data-inputs]').hidden, true);
  await f.element('[data-start]').onclick();
  assert.deepEqual(f.calls.map(call => call.url.split('/').pop()), ['execute']);
});
test('in-flight status from before a review cannot replace the newly reviewed operation', async () => {
  const f = fixture(); await f.ctx.openReplacementSetup();
  let completeStatus;
  f.ctx.apiGet = async () => new Promise(resolve => { completeStatus = resolve; });
  f.interval()();
  const reviewing = f.element('[data-preview]').onclick(); f.resolve({ replacement: plan('preview') }); await reviewing;
  completeStatus({ replacement: { ...plan('completed'), operation_id: 'b'.repeat(32) } });
  await new Promise(resolve => setImmediate(resolve));
  await f.element('[data-start]').onclick();
  assert.equal(f.calls.find(call => call.url.endsWith('/execute')).body.operation_id, 'a'.repeat(32));
});
test('failed review remains visible across empty status refreshes and retains its pairing code', async () => {
  const f = fixture(); await f.ctx.openReplacementSetup();
  f.element('#replacementCode').value = 'private-pairing-code';
  f.ctx.apiPostJson = async () => { throw Error('The surviving server has no recovery signing material.'); };
  await f.element('[data-preview]').onclick();
  for (let tick = 0; tick < 3; tick++) { f.interval()(); await new Promise(resolve => setImmediate(resolve)); }
  assert.equal(f.element('[data-error]').hidden, false);
  assert.match(f.element('[data-error]').textContent, /no recovery signing material/);
  assert.equal(f.element('[data-status]').textContent, '');
  assert.equal(f.element('#replacementCode').value, 'private-pairing-code');
  f.ctx.apiPostJson = async () => ({ replacement: plan('preview') });
  await f.element('[data-preview]').onclick();
  assert.equal(f.element('[data-error]').hidden, true);
  assert.equal(f.element('#replacementCode').value, '');
  assert.match(f.element('[data-status]').textContent, /Review the servers/);
});
test('an incomplete success response is reported as an error and does not consume the pairing code', async () => {
  const f = fixture(); await f.ctx.openReplacementSetup();
  f.element('#replacementCode').value = 'private-pairing-code';
  f.ctx.apiPostJson = async () => ({ ok: true });
  await f.element('[data-preview]').onclick();
  assert.match(f.element('[data-error]').textContent, /did not return a review/);
  assert.equal(f.element('#replacementCode').value, 'private-pairing-code');
  f.interval()(); await new Promise(resolve => setImmediate(resolve));
  assert.equal(f.element('[data-error]').hidden, false);
});
test('a stale status error cannot overwrite a newer successful review', async () => {
  const f = fixture(); await f.ctx.openReplacementSetup();
  let rejectStatus;
  f.ctx.apiGet = async () => new Promise((_resolve, reject) => { rejectStatus = reject; });
  f.interval()();
  const reviewing = f.element('[data-preview]').onclick(); f.resolve({ replacement: plan('preview') }); await reviewing;
  rejectStatus(Error('Old request failed')); await new Promise(resolve => setImmediate(resolve));
  assert.match(f.element('[data-status]').textContent, /Review the servers/);
});

test('witness replacement uses the shared workflow without a pairing code', async () => {
  const f = fixture(); await f.ctx.openReplacementSetup(true);
  assert.match(f.element('[data-status]').textContent, /witness address/);
  f.element('#replacementAddress').value = '192.0.2.6';
  const reviewing = f.element('[data-preview]').onclick();
  f.resolve({ replacement: { ...plan('preview'), kind: 'witness', failed_hostname: 'old-witness', failed_address: '192.0.2.3' } });
  await reviewing;
  assert.equal(f.calls[0].url, '/api/redundancy/witness-replacement/preview');
  assert.equal(f.calls[0].body.replacement_address, '192.0.2.6');
  assert.equal(Object.hasOwn(f.calls[0].body, 'pairing_code'), false);
  assert.match(f.element('[data-review]').textContent, /Both OPCBridge servers remain/);
});
test('a pending server replacement cannot be acted on as a witness replacement', async () => {
  const f = fixture(plan('prepared')); await f.ctx.openReplacementSetup(true);
  assert.equal(f.element('[data-inputs]').hidden, true);
  assert.equal(f.element('[data-start]').hidden, true);
  assert.match(f.element('[data-status]').textContent, /different member replacement/);
});
