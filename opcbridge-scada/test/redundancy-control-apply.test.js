const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const source = fs.readFileSync(`${__dirname}/../server.js`, 'utf8');
const start = source.indexOf("  if (['GET', 'POST'].includes(req.method) && ['/api/redundancy/control-preview'");
const end = source.indexOf("  if ((req.method === 'GET' && url.pathname === '/api/redundancy/hmi-preview')", start);
const cookie = `OPCBRIDGE_ADMIN_TOKEN=r1-${'a'.repeat(64)}`;
function harness() {
  assert.ok(start >= 0 && end > start);
  const calls = [], replies = [], permissions = new Set(['opcbridge.edit_config', 'suite.manage_server']);
  let payload = {}, upstream = { status: 200, json: { ok: true, phase: 'prepared' } };
  const context = vm.createContext({
    cfg: {}, Buffer, crypto: require('node:crypto'), sharedEditAccess: { shared: true },
    isSharedAccess: access => access.shared,
    fetchOpcbridgeAuthStatus: async () => ({}), authStatusHasPerm: (_auth, permission) => permissions.has(permission),
    readBody: async () => Buffer.from(typeof payload === 'string' ? payload : JSON.stringify(payload)),
    remoteUserDirectoryJson: async (_origin, method, route, body, forwardedCookie, _headers, timeout) => {
      calls.push({ method, route, body, cookie: forwardedCookie, timeout }); return upstream;
    },
    sendJson: (_res, status, body) => replies.push({ status, body }), url: { pathname: '/api/redundancy/control-apply' }
  });
  const handler = vm.runInContext(`(async (req, res) => { ${source.slice(start, end)} })`, context);
  return { context, calls, replies, permissions, payload: value => { payload = value; }, upstream: value => { upstream = value; },
    request: (method = 'POST', headers = {}) => handler({ method, headers: { cookie, 'content-type': 'application/json', ...headers } }, {}) };
}
test('control apply requires the shared address, shared session and both permissions', async () => {
  const h = harness(); h.context.sharedEditAccess.shared = false;
  await h.request(); assert.equal(h.replies.pop().status, 403); assert.equal(h.calls.length, 0);
  h.context.sharedEditAccess.shared = true; h.permissions.delete('suite.manage_server');
  await h.request(); assert.equal(h.replies.pop().status, 403); assert.equal(h.calls.length, 0);
  h.permissions.add('suite.manage_server');
  await h.request('POST', { cookie: 'OPCBRIDGE_ADMIN_TOKEN=local-session' });
  assert.equal(h.replies.pop().status, 403); assert.equal(h.calls.length, 0);
});
test('begin uses a server operation ID while retries preserve the committed operation', async () => {
  const h = harness();
  h.payload({ action: 'begin', operation_id: 'client-supplied', selection: { scripts: [], blocks: [], flows: [] } });
  await h.request('POST', { cookie: `unrelated=1; ${cookie}` });
  const first = h.calls.pop();
  assert.equal(first.route, '/control-merge-apply'); assert.equal(first.cookie, cookie);
  assert.match(first.body.operation_id, /^[a-f0-9]{8}(?:-[a-f0-9]{4}){3}-[a-f0-9]{12}$/);
  assert.notEqual(first.body.operation_id, 'client-supplied'); assert.equal(first.timeout, 600000);
  h.payload({ action: 'step', operation_id: first.body.operation_id }); await h.request();
  assert.equal(h.calls.pop().body.operation_id, first.body.operation_id);
  await h.request('GET'); const status = h.calls.pop();
  assert.equal(status.method, 'GET'); assert.equal(status.route, '/control-merge-apply'); assert.equal(status.body, null);
});
test('invalid input and upstream failure cannot be reported as successful apply', async () => {
  const h = harness(); await h.request('POST', { 'content-type': 'text/plain' });
  assert.equal(h.replies.pop().status, 415); assert.equal(h.calls.length, 0);
  h.payload('{invalid'); await h.request();
  assert.equal(h.replies.pop().status, 400); assert.equal(h.calls.length, 0);
  h.payload({ action: 'step', operation_id: 'pending' }); h.upstream({ status: 409, json: { ok: false, error: 'Active role changed' } });
  await h.request(); const failure = h.replies.pop();
  assert.equal(failure.status, 409); assert.equal(failure.body.ok, false); assert.equal(failure.body.error, 'Active role changed');
});

test('editor operations receive server identities and preserve their expected revisions', async () => {
  const h = harness();
  h.payload({ action: 'edit', operation_id: 'client-supplied', change: { expected_revisions: {peer1:'one',peer2:'one'}, component:'flow',action:'save_draft' } });
  await h.request(); const call = h.calls.pop();
  assert.notEqual(call.body.operation_id,'client-supplied');
  assert.match(call.body.operation_id,/^[a-f0-9]{8}(?:-[a-f0-9]{4}){3}-[a-f0-9]{12}$/);
  assert.equal(call.body.change.expected_revisions.peer1,'one');
});

test('backend-owned runs receive new identities while resuming keeps the saved identity',async()=>{
 const h=harness();h.payload({action:'run',command:'edit',operation_id:'browser',change:{component:'flow',action:'save'}});
 await h.request();const first=h.calls.pop().body;assert.notEqual(first.operation_id,'browser');
 h.payload({action:'run',command:'resume',operation_id:first.operation_id});await h.request();
 assert.equal(h.calls.pop().body.operation_id,first.operation_id);
});
