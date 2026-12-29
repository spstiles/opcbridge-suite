const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const source = fs.readFileSync(`${__dirname}/../server/app.js`, 'utf8');
test('HMI command writes forward the interactive session while ordinary PLC writes retain their existing token workflow', async () => {
  let handler; const requests = [];
  const context = vm.createContext({
    app: { post: (_path, fn) => { handler = fn; } },
    readConfig: async () => ({ config: { opcbridge: { writeToken: 'configured-token' }, hmi: {} } }),
    appendAudit: async () => {},
    fetch: async (url, options) => { requests.push({ url, options }); return { ok: true, text: async () => '{"ok":true,"message":"Request accepted"}' }; }
  });
  const start = source.indexOf('  app.post("/api/opc/write",');
  const end = source.indexOf('  app.use("/api/trends",', start);
  vm.runInContext(source.slice(start, end), context);
  const response = { json() {}, status() { return this; } };
  const cookie = 'OPCBRIDGE_ADMIN_TOKEN=interactive-session';
  await handler({ headers: { cookie }, body: { connection_id: '_system', name: 'System/Redundancy/RequestSwitchover', value: 1 } }, response);
  const command = requests.pop();
  assert.equal(command.options.headers.Cookie, cookie);
  assert.equal(JSON.parse(command.options.body).value, '1');
  await handler({ headers: { cookie }, body: { connection_id: 'PLC', name: 'Test', value: 42 } }, response);
  const ordinary = requests.pop();
  assert.equal(ordinary.options.headers.Cookie, undefined);
  assert.equal(JSON.parse(ordinary.options.body).token, 'configured-token');
  await handler({ headers: {}, body: { connection_id: '_system', name: 'System/Redundancy/RequestSwitchover', value: 1 } }, response);
  assert.equal(requests.pop().options.headers.Cookie, undefined); // Core still rejects an anonymous command regardless of configured write token.
});
