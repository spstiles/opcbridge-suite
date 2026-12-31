const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const source = fs.readFileSync(`${__dirname}/../server.js`, 'utf8');
const start = source.indexOf("  if (url.pathname.startsWith('/api/redundancy/replacement/')");
const end = source.indexOf("  if (url.pathname === '/api/redundancy/enrollment'", start);
async function request({ action = 'preview', method = 'POST', allowed = true, permissions = true, body = '{}', type = 'application/json', witness = false } = {}) {
  const responses = [], calls = [];
  const context = vm.createContext({
    req: { method, headers: { 'content-type': type }, socket: {} }, res: {}, cfg: {},
    url: new URL('http://local/api/redundancy/' + (witness ? 'witness-replacement/' : 'replacement/') + action),
    editAccess: () => ({ allowed }), editError: () => ({ code: 'shared_address_required' }),
    fetchOpcbridgeAuthStatus: async () => ({}), authStatusHasPerm: (_auth, permission) => Array.isArray(permissions) ? permissions.includes(permission) : permissions,
    readBody: async () => Buffer.from(body),
    sendJson: (_res, status, data) => responses.push({ status, data }),
    redundancyEnrollmentRequest: async (...args) => { calls.push(args); return { status: 200, json: { ok: true, replacement: { phase: 'prepared' } } }; }
  });
  await vm.runInContext('(async () => {' + source.slice(start, end) + '})()', context);
  return { responses, calls };
}
test('replacement routes require shared-address access and all management permissions', async () => {
  for (const action of ['preview', 'prepare', 'cancel', 'execute', 'advance']) {
    const denied = await request({ action, allowed: false });
    assert.equal(denied.responses[0].status, 403); assert.equal(denied.calls.length, 0);
  }
  const denied = await request({ permissions: false });
  assert.equal(denied.responses[0].status, 403); assert.equal(denied.calls.length, 0);
});
test('replacement status is read-only and available from a direct address', async () => {
  const result = await request({ action: 'status', method: 'GET', allowed: false });
  assert.equal(result.responses[0].status, 200);
  assert.equal(result.calls[0][0], 'POST'); assert.equal(result.calls[0][1], '/replacement-status');
});
test('replacement preparation forwards the operation identifier to the native coordinator', async () => {
  const result = await request({ action: 'prepare', body: JSON.stringify({ operation_id: 'a'.repeat(32) }) });
  assert.equal(result.calls[0][1], '/replacement-prepare');
  assert.equal(result.calls[0][2].operation_id, 'a'.repeat(32));
  assert.equal(result.responses[0].data.replacement.phase, 'prepared');
});
test('unknown actions, incorrect methods and non-JSON requests do not reach native services', async () => {
  for (const [args, status] of [[{ action: 'unknown' }, 404], [{ method: 'GET' }, 405], [{ type: 'text/plain' }, 415]]) {
    const result = await request(args); assert.equal(result.responses[0].status, status); assert.equal(result.calls.length, 0);
  }
});

test('malformed bodies fail validation without reaching native services', async () => {
  for (const body of ['{broken', 'null', '[]']) {
    const result = await request({ body }); assert.equal(result.responses[0].status, 400); assert.equal(result.calls.length, 0);
  }
});

test('witness replacement forwards to its own native coordinator and enforces shared access', async () => {
  const result = await request({ witness: true });
  assert.equal(result.calls[0][1], '/witness-replacement-preview');
  assert.equal((await request({ witness: true, allowed: false })).responses[0].status, 403);
  assert.equal((await request({ witness: true, permissions: false })).responses[0].status, 403);
});

test('witness replacement needs server management without unrelated account or screen permissions', async () => {
  const permissions = ['suite.manage_server'];
  assert.equal((await request({ witness: true, permissions })).responses[0].status, 200);
  assert.equal((await request({ permissions })).responses[0].status, 403);
});
