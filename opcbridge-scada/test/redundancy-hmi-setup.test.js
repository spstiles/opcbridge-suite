const { test } = require('node:test');
const assert = require('node:assert/strict');
const vm = require('node:vm');
const fs = require('node:fs');
const source = fs.readFileSync(`${__dirname}/../public/app.js`, 'utf8');
const context = vm.createContext({ Map, Set });
vm.runInContext(source.slice(source.indexOf('function redundantHmiDraft('), source.indexOf('async function continueRedundantHmiSetup(')), context);
test('HMI merge matches complete relative paths and hashes, preserving explicit conflicts', () => {
  const catalog = { catalogs: {
    peer1: { files: { 'screens/Same.screen': 'a', 'screens/Conflict.screen': 'b', 'screens/First.screen': 'x', 'screens/Folder/Same.screen': 'a', 'images/pump.svg': 'p' } },
    peer2: { files: { 'screens/Same.screen': 'a', 'screens/Conflict.screen': 'c', 'screens/Second.screen': 'y', 'images/pump.svg': 'q' } }
  } };
  const draft = context.redundantHmiDraft(catalog);
  const selected = Object.fromEntries(draft.files.map(file => [file.path, file.selected]));
  assert.equal(draft.files.length, 6);
  assert.equal(selected['screens/Same.screen'], 'peer1');
  assert.equal(selected['screens/Folder/Same.screen'], 'peer1');
  assert.equal(selected['screens/First.screen'], 'peer1');
  assert.equal(selected['screens/Second.screen'], 'peer2');
  assert.equal(selected['screens/Conflict.screen'], null);
  assert.equal(selected['images/pump.svg'], null);
});
test('HMI setup relay requires shared login and both editing permissions, generating operation IDs on the server', async () => {
  const server = fs.readFileSync(`${__dirname}/../server.js`, 'utf8');
  const from = server.indexOf("  if ((req.method === 'GET' && url.pathname === '/api/redundancy/hmi-preview')");
  const to = server.indexOf("  if ((req.method === 'POST' && ['/api/redundancy/workspace-apply'", from);
  const relay = [];
  const replies = [];
  const permissions = new Set(['opcbridge.edit_config', 'hmi.edit_screens']);
  const ctx = vm.createContext({
    cfg: {}, Buffer, crypto: require('node:crypto'),
    fetchOpcbridgeAuthStatus: async () => ({}), authStatusHasPerm: (_auth, perm) => permissions.has(perm),
    readBody: async () => Buffer.from(JSON.stringify({ choices: { 'screens/Test.screen': 'peer1' }, startup: 'Test', expected: {} })),
    remoteUserDirectoryJson: async (_origin, method, route, body, cookie) => {
      relay.push({ method, route, body, cookie }); return { status: 200, json: { ok: true, phase: 'applied' } };
    },
    sendJson: (_res, status, body) => replies.push({ status, body }),
    url: { pathname: '/api/redundancy/hmi-preview' }
  });
  const handler = vm.runInContext(`(async (req, res) => { ${server.slice(from, to)} })`, ctx);
  const cookie = `OPCBRIDGE_ADMIN_TOKEN=r1-${'a'.repeat(64)}`;
  await handler({ method: 'GET', headers: { cookie: 'OPCBRIDGE_ADMIN_TOKEN=local' } }, {});
  assert.equal(replies.pop().status, 403); assert.equal(relay.length, 0);
  permissions.delete('hmi.edit_screens');
  await handler({ method: 'GET', headers: { cookie } }, {});
  assert.equal(replies.pop().status, 403); assert.equal(relay.length, 0);
  permissions.add('hmi.edit_screens');
  await handler({ method: 'GET', headers: { cookie } }, {});
  assert.equal(relay.pop().route, '/hmi-merge-preview');
  ctx.url.pathname = '/api/redundancy/hmi-apply';
  await handler({ method: 'POST', headers: { cookie, 'content-type': 'text/plain' } }, {});
  assert.equal(replies.pop().status, 415); assert.equal(relay.length, 0);
  await handler({ method: 'POST', headers: { cookie, 'content-type': 'application/json' } }, {});
  const applied = relay.pop();
  assert.equal(applied.route, '/hmi-merge-apply'); assert.equal(applied.cookie, cookie);
  assert.match(applied.body.id, /^[a-f0-9]{8}(?:-[a-f0-9]{4}){3}-[a-f0-9]{12}$/);
});
