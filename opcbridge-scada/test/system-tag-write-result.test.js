const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
test('Live Tags shows the accepted command message without claiming that switchover completed', async () => {
  const source = fs.readFileSync(`${__dirname}/../public/app.js`, 'utf8');
  const status = { textContent: '' };
  let target;
  const context = vm.createContext({
    window: { prompt: () => '1' }, hasPerm: () => true,
    document: { getElementById: () => status },
    els: { workspaceLiveTagsTbody: { querySelectorAll: () => [] } },
    apiPostJson: async (_path, body) => { target = body; return { ok: true, message: 'Waiting for the standby to acknowledge the switchover.' }; },
    loadVisibleLiveTags: async () => ({}), renderLiveTags() {}
  });
  const start = source.indexOf("const LIVE_TAGS_INSTANCE_HEADER =");
  vm.runInContext(source.slice(start, source.indexOf('function renderLiveTagsInto(', start)), context);
  await context.writeLiveTag('_system', 'System/Redundancy/RequestSwitchover', 'System', 'node');
  assert.equal(target.value, '1');
  assert.match(status.textContent, /Waiting for the standby/);
  assert.doesNotMatch(status.textContent, /successful|completed/i);
});
