const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const source = fs.readFileSync(require('node:path').join(__dirname, '../public/app.js'), 'utf8');
const context = vm.createContext({});
vm.runInContext(source.slice(source.indexOf('function redundancyHealthIndicator('), source.indexOf('function renderRedundancyHealth(')), context);
const healthy = { configured: true, status: { quorum_ok: true, active_node: 'peer1' }, standby_reachable: true,
  quorum_members: ['lmde1', 'lmde2', 'lmde3'].map((hostname, i) => ({ hostname, member: ['peer1', 'peer2', 'witness'][i], healthy: true })) };
test('health distinguishes full protection, member failure and quorum loss', () => {
  const evaluate = context.redundancyHealthIndicator;
  assert.equal(evaluate({ configured: false }), null);
  assert.equal(evaluate(healthy).severity, 'ok');
  for (let i = 0; i < 3; ++i) {
    const state = structuredClone(healthy);
    state.quorum_members[i].healthy = false;
    assert.equal(evaluate(state).severity, 'warn');
    assert.match(evaluate(state).text, new RegExp(`lmde${i + 1} unavailable`));
    assert.match(evaluate(state).text, /Quorum remains confirmed/);
  }
  assert.equal(evaluate({ ...healthy, status: { quorum_ok: false } }).severity, 'bad');
  assert.equal(evaluate({ ...healthy, status: { quorum_ok: true } }).severity, 'bad');
  assert.equal(evaluate({ ...healthy, status: null }).severity, 'warn');
  assert.equal(evaluate({ ...healthy, quorum_members: null }).severity, 'warn');
  assert.equal(evaluate({ ...healthy, standby_reachable: false }).severity, 'warn');
  assert.equal(evaluate({ ...healthy, workspace: 'differs' }).severity, 'warn');
  assert.equal(evaluate({ ...healthy, screen_sync: 'conflict' }).severity, 'warn');
});
