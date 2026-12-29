const test = require('node:test');
const assert = require('node:assert/strict');
const path = require('node:path');
for (const modulePath of ['../redundancy-edit-access', '../../opcbridge-hmi/server/redundancy-edit-access']) {
  const { editAccess } = require(modulePath);
  const shared = '192.168.217.140';
  const req = address => ({ socket: { localAddress: address }, headers: { host: shared, 'x-forwarded-host': shared } });
  const options = (enabled, status) => ({ exists: () => enabled, read: file => {
    if (file.endsWith('status.json')) { if (!status) throw Error('offline'); return JSON.stringify(status); }
    return `OPCBRIDGE_SHARED_IP=${shared}\n`;
  } });
  test(`${path.basename(path.dirname(modulePath))}: standalone and shared socket can edit; Host cannot bypass direct restriction`, () => {
    assert.equal(editAccess(req('127.0.0.1'), options(false)).allowed, true);
    assert.equal(editAccess(req(shared), options(true, { shared_address: shared })).allowed, true);
    assert.equal(editAccess(req('::ffff:' + shared), options(true, { shared_address: shared })).allowed, true);
    assert.equal(editAccess(req('192.168.217.143'), options(true, { shared_address: shared })).allowed, false);
    assert.equal(editAccess(req('127.0.0.1'), options(true, { shared_address: shared })).allowed, false);
  });
  test(`${modulePath}: restriction survives role-service outage using installed role configuration`, () => {
    assert.equal(editAccess(req('192.168.217.143'), options(true)).allowed, false);
    assert.equal(editAccess(req(shared), options(true)).allowed, true);
    assert.equal(editAccess(req(shared), { exists: () => true, read: () => { throw Error('unreadable'); } }).allowed, false);
  });
}

test('direct SCADA hides Workspace and routes the HMI link to the shared address with its configured port', () => {
  const fs = require('node:fs'); const vm = require('node:vm');
  const source = fs.readFileSync(require('node:path').join(__dirname, '../public/app.js'), 'utf8');
  const els = { topLinkHmi: {}, topLinkOpcbridge: {} };
  const state = { redundancyEditAccess: { enabled: true, allowed: false, shared_address: '192.168.217.140' } };
  const context = vm.createContext({ state, els, URL, hasPerm: () => true, hmiUrlFromForm: () => 'http://192.168.217.143:3000', opcbridgeUrlFromForm: () => 'http://192.168.217.143:8080' });
  for (const [start, end] of [['function canAccessWorkspaceTab()', 'function canAccessAlarmsEventsTab()'], ['function refreshTopLinks()', 'function fillScadaSettings(']]) {
    vm.runInContext(source.slice(source.indexOf(start), source.indexOf(end, source.indexOf(start))), context);
  }
  assert.equal(context.canAccessWorkspaceTab(), false);
  context.refreshTopLinks();
  assert.equal(els.topLinkHmi.href, 'http://192.168.217.140:3000/');
  state.redundancyEditAccess.allowed = true;
  assert.equal(context.canAccessWorkspaceTab(), true);
  state.redundancyEditAccess = { enabled: false, allowed: true };
  context.refreshTopLinks();
  assert.equal(els.topLinkHmi.href, 'http://192.168.217.143:3000/');
});
