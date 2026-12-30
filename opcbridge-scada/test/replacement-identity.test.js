const test = require('node:test');
const assert = require('node:assert/strict');
const vm = require('node:vm');
const source = require('node:fs').readFileSync(`${__dirname}/../server.js`, 'utf8');
const accounts = source.slice(source.indexOf('async function redundancyAccountsLocal('), source.indexOf('\nfunction redundancyNetworkAddresses('));
function fixture() {
  const writes = [];
  const ctx = vm.createContext({ identitySyncRunning: false, ADMIN_TOKEN: 'service', fs: { readFileSync: () => 'capability' },
    localOpcbridgeCandidate() {}, writeIdentitySyncConfig: value => writes.push(value),
    remoteUserDirectoryJson: async () => ({ ok: true, json: { ok: true, source: true, source_member: 'peer2', source_url: 'http://192.0.2.2:8080', source_name: 'survivor' } }) });
  vm.runInContext(accounts, ctx);
  return { ctx, writes };
}
test('replacement pauses credential-based synchronization only with current native authority', async () => {
  const { ctx, writes } = fixture();
  await ctx.redundancyAccountsLocal({ action: 'replacement-pause', operation_id: 'operation' });
  assert.equal(writes[0].transport, 'redundancy'); assert.equal(writes[0].mode, 'local');
  assert.equal(writes[0].password, undefined);
  ctx.remoteUserDirectoryJson = async () => ({ ok: false });
  await assert.rejects(ctx.redundancyAccountsLocal({ action: 'replacement-pause' }), /authority/);
  assert.equal(writes.length, 1);
});
test('an existing or newly started synchronization must finish before pausing it', async () => {
  const { ctx, writes } = fixture();
  ctx.identitySyncRunning = true;
  await assert.rejects(ctx.redundancyAccountsLocal({ action: 'replacement-pause' }), /current account/);
  ctx.identitySyncRunning = false;
  ctx.remoteUserDirectoryJson = async () => { ctx.identitySyncRunning = true; return { ok: true, json: { ok: true } }; };
  await assert.rejects(ctx.redundancyAccountsLocal({ action: 'replacement-pause' }), /current account/);
  assert.equal(writes.length, 0);
});
test('native directory synchronization does not also run the old password-based updater', async () => {
  const start = source.indexOf('let identitySyncRunning =');
  const ctx = vm.createContext({ readIdentitySyncConfig: () => ({ mode: 'central', transport: 'redundancy' }) });
  vm.runInContext(source.slice(start, source.indexOf('function reporterApiRequest(', start)), ctx);
  assert.equal((await ctx.synchronizeCentralIdentity({ force: true })).skipped, true);
});
test('manual account refresh uses native peer synchronization and still requires user-management permission', async () => {
  const start = source.indexOf("  if (url.pathname === '/api/users/identity-sync')");
  const end = source.indexOf("  if (url.pathname.startsWith('/api/opcbridge/'))", start);
  for (const allowed of [false, true]) {
    const calls = [], responses = [];
    const ctx = vm.createContext({ req: { method: 'POST', headers: {} }, res: {}, url: { pathname: '/api/users/identity-sync' },
      localCallerCanManageUsers: async () => allowed, readIdentitySyncConfig: () => ({ transport: 'redundancy' }),
      fs: { readFileSync: () => 'capability' }, remoteUserDirectoryJson: async (...args) => { calls.push(args); return { ok: true }; },
      sendJson: (_res, status, body) => responses.push({ status, body }) });
    await vm.runInContext('(async () => {' + source.slice(start, end) + '})()', ctx);
    assert.equal(responses[0].status, allowed ? 200 : 403);
    assert.equal(calls.length, allowed ? 1 : 0);
    if (allowed) { assert.equal(calls[0][2], '/replacement-account-refresh'); assert.equal(responses[0].body.transport, 'redundancy'); }
  }
});
