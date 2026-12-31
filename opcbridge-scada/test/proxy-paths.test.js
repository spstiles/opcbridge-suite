const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const source = fs.readFileSync(`${__dirname}/../server.js`, 'utf8');
const ctx = vm.createContext({});
const start = source.indexOf('function isAllowedOpcbridgePath(');
vm.runInContext(source.slice(start, source.indexOf('function needsWriteToken(', start)), ctx);

test('alarm CSV can read the saved workspace connection/tag snapshot through the proxy', () => {
  assert.equal(ctx.isAllowedOpcbridgePath('/workspace/config'), true);
  const client = fs.readFileSync(`${__dirname}/../public/app.js`, 'utf8');
  for (const [startMarker, endMarker] of [
    ['async function downloadAlarmsCsv(', 'function parseCsv('],
    ['async function importAlarmsCsv(', 'const TAG_DATATYPE_OPTIONS']
  ]) {
    const start = client.indexOf(startMarker);
    const calls = client.slice(start, client.indexOf(endMarker, start)).matchAll(/apiGet\('\/api\/opcbridge([^']+)'\)/g);
    let snapshotFound = false;
    for (const [, endpoint] of calls) {
      assert.equal(ctx.isAllowedOpcbridgePath(endpoint), true, endpoint);
      if (endpoint === '/workspace/config') snapshotFound = true;
    }
    assert.equal(snapshotFound, true, startMarker);
  }
});

test('permitting the snapshot does not open other workspace or arbitrary proxy paths', () => {
  for (const endpoint of ['/workspace', '/workspace/config/delete', '/workspace/save', '/admin', '/etc/passwd']) {
    assert.equal(ctx.isAllowedOpcbridgePath(endpoint), false, endpoint);
  }
});

test('tag write proxy checks session permission before sending privileged writes', async () => {
  let authStatus;
  let requestBody = { connection_id: 'lab', name: 'LabValue[0]', value: '42' };
  const responses = [];
  const writes = [];
  const responseHeaders = {};
  const res = { setHeader: (name, value) => { responseHeaders[name] = value; } };
  const proxyCtx = vm.createContext({
    ...require('../redundancy-edit-access'),
    URL,
    Buffer,
    editAccess: () => ({ allowed: true }),

    crypto: { randomUUID: () => "current-node" },
    ADMIN_TOKEN: 'internal-admin',
    WRITE_TOKEN: 'internal-write',
    fetchOpcbridgeAuthStatus: async (req) => {
      assert.equal(req.headers.cookie, 'session=test');
      if (authStatus instanceof Error) throw authStatus;
      return authStatus;
    },
    sendJson: (_res, status) => responses.push(status),
    readBody: async () => Buffer.from(JSON.stringify(requestBody)),
    http: {
      request: (options) => ({
        on() {},
        end: (body) => writes.push({ options, body: JSON.parse(body.toString()) })
      })
    }
  });
  const authStart = source.indexOf('function authStatusHasPerm(');
  vm.runInContext(source.slice(authStart, source.indexOf('function authStatusIsLoggedIn(', authStart)), proxyCtx);
  vm.runInContext(source.slice(start, source.indexOf('const server = http.createServer', start)), proxyCtx);

  const req = {
    url: '/api/opcbridge/write',
    method: 'POST',
    headers: { 'content-type': 'application/json', cookie: 'session=test' }
  };
  const target = { scheme: 'http', host: 'localhost', port: 8080 };

  for (const status of [{}, { user: { permissions: ['opcbridge.edit_config'] } }, new Error('offline')]) {
    authStatus = status;
    await proxyCtx.proxy(req, res, target, 'opcbridge');
  }
  assert.deepEqual(responses, [403, 403, 503]);
  assert.equal(writes.length, 0);

  authStatus = { user: { permissions: ['opcbridge.write_tags'] } };
  const instanceHeader = 'x-opcbridge-live-tags-instance';
  let probeStatus;
  await proxyCtx.proxy({ url: '/api/opcbridge/tags/query', method: 'HEAD' }, {
    ...res, writeHead: (status) => { probeStatus = status; }, end() {}
  }, target, 'opcbridge');
  assert.equal(probeStatus, 204);
  assert.equal(responseHeaders[instanceHeader], 'current-node');
  assert.equal(writes.length, 0);

  req.headers[instanceHeader] = 'former-node';
  await proxyCtx.proxy(req, res, target, 'opcbridge');
  assert.deepEqual(responses, [403, 403, 503, 409]);
  assert.equal(responseHeaders[instanceHeader], 'current-node');
  assert.equal(writes.length, 0);

  req.headers[instanceHeader] = responseHeaders[instanceHeader];
  await proxyCtx.proxy(req, res, target, 'opcbridge');
  assert.equal(writes.length, 1);
  assert.equal(writes[0].options.path, '/write');
  assert.equal(writes[0].options.headers['X-Admin-Token'], 'internal-admin');
  assert.deepEqual(writes[0].body, {
    connection_id: 'lab', name: 'LabValue[0]', value: '42', token: 'internal-write'
  });

  requestBody = { connection_id: '_system', name: 'System/Redundancy/RequestSwitchover', value: '1', token: 'must-not-override-operator' };
  await proxyCtx.proxy(req, res, target, 'opcbridge');
  assert.equal(writes[1].options.headers.Cookie, 'session=test');
  assert.equal(writes[1].options.headers['X-Admin-Token'], undefined);
  assert.equal(writes[1].body.token, undefined);
  assert.equal(writes[1].body.name, 'System/Redundancy/RequestSwitchover');
  assert.equal(writes[1].body.value, '1');

  await proxyCtx.proxy({
    ...req, url: '/api/opcbridge/auth/login',
    headers: { ...req.headers, host: '192.0.2.50:3010', 'x-opcbridge-login-host': 'untrusted' }
  }, res, target, 'opcbridge');
  assert.equal(writes[2].options.headers['X-OPCBridge-Login-Host'], '192.0.2.50:3010');
  assert.equal(writes[2].options.headers['X-Admin-Token'], undefined);
});

test('direct-address Workspace mutations are rejected while local alarm settings still proxy', async () => {
  let body = {}; const results = []; const forwarded = [];
  const context = vm.createContext({ ...require('../redundancy-edit-access'), URL, Buffer, path: require('node:path'), crypto: { randomUUID: () => 'test' },
    ADMIN_TOKEN: '', WRITE_TOKEN: '', editAccess: () => ({ allowed: false, shared_address: '192.168.217.140' }),
    editError: require('../redundancy-edit-access').editError,
    readBody: async () => Buffer.from(JSON.stringify(body)), sendJson: (_res, status) => results.push(status),
    http: { request: options => ({ on() {}, end() { forwarded.push(options.path); } }) }
  });
  vm.runInContext(source.slice(start, source.indexOf('const server = http.createServer', start)), context);
  const target = { scheme: 'http', host: 'localhost', port: 8080 };
  for (const endpoint of ['/config/tags', '/config/tags/import_csv', '/config/bundle', '/reload']) {
    await context.proxy({ url: '/api/opcbridge' + endpoint, method: 'POST', headers: {} }, {}, target, 'opcbridge');
  }
  for (const file of ['connections/test.json', 'tags/test.json', './tags/test.json', 'unused/../connections/test.json']) {
    body = { path: file };
    await context.proxy({ url: '/api/opcbridge/config/file', method: 'POST', headers: {} }, {}, target, 'opcbridge');
  }
  assert.equal(results.length, 8); assert.ok(results.every(status => status === 403));
  assert.equal(forwarded.length, 0);
  body = { path: 'alarms.json', content: '{}' };
  await context.proxy({ url: '/api/opcbridge/config/file', method: 'POST', headers: {} }, {}, target, 'opcbridge');
  assert.deepEqual(forwarded, ['/config/file']);
});
