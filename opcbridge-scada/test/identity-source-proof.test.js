const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const source = fs.readFileSync(`${__dirname}/../server.js`, 'utf8');
const helper = source.slice(source.indexOf('async function verifyRedundantIdentitySource('), source.indexOf('let identitySyncRunning ='));

test('redundant directory updates require a private peer identity proof; standalone updates do not', async () => {
  let enabled = true; const calls = [];
  const context = vm.createContext({ URL, editAccess: () => ({ enabled }), fs: { readFileSync: () => 'private-capability' },
    remoteUserDirectoryJson: async (...args) => { calls.push(args); return { ok: true, json: { ok: true } }; } });
  vm.runInContext(helper, context);
  await context.verifyRedundantIdentitySource('http://192.0.2.2:3010');
  assert.equal(calls.length, 1);
  assert.equal(calls[0][2], '/identity-source-proof');
  assert.equal(calls[0][3].source_address, '192.0.2.2');
  assert.equal(calls[0][5]['X-OPCBridge-Enrollment'], 'private-capability');
  enabled = false; await context.verifyRedundantIdentitySource('192.0.2.2'); assert.equal(calls.length, 1);
});
test('unconfirmed or replacing account source leaves the cached directory untouched', async () => {
  let exports = 0; const calls = []; let saved;
  const context = vm.createContext({
    readIdentitySyncConfig: () => ({ mode: 'central', central_url: '192.0.2.2', username: 'admin', password: 'not-disclosed', last_sync_ms: 123 }),
    verifyRedundantIdentitySource: async () => { throw Error('The source is being replaced. Keeping the cached accounts.'); },
    exportRemoteUserDirectory: async () => { exports++; return {}; },
    remoteUserDirectoryJson: async (...args) => { calls.push(args); return { ok: true }; },
    localOpcbridgeCandidate: () => ({ origin: 'http://127.0.0.1:8080', prefix: '' }), ADMIN_TOKEN: 'service',
    writeIdentitySyncConfig: value => { saved = value; }
  });
  const start = source.indexOf('let identitySyncRunning =');
  vm.runInContext(source.slice(start, source.indexOf('function reporterApiRequest(', start)), context);
  const result = await context.synchronizeCentralIdentity({ force: true });
  assert.equal(result.ok, false); assert.equal(exports, 0);
  assert.equal(calls.length, 1); assert.equal(calls[0][2], '/auth/identity/sync-status');
  assert.equal(saved.last_sync_ms, 123); assert.match(saved.last_error, /cached accounts/);
});
