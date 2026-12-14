const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

test('identity settings authorize against the configured local OPCBridge', async () => {
  const source = fs.readFileSync(`${__dirname}/../server.js`, 'utf8');
  const calls = [];
  let permissions = ['auth.manage_users'];
  const context = vm.createContext({
    readConfig: () => ({ opcbridge: { scheme: 'https', host: '::1', port: 8443 } }),
    remoteUserDirectoryJson: async (...args) => {
      calls.push(args);
      return { ok: true, json: { user_logged_in: true, user: { permissions } } };
    }
  });
  vm.runInContext(source.slice(source.indexOf('async function localCallerCanManageUsers('),
    source.indexOf('let identitySyncRunning')), context);
  assert.equal(await context.localCallerCanManageUsers(''), false);
  assert.equal(calls.length, 0);
  assert.equal(await context.localCallerCanManageUsers('session=example'), true);
  assert.equal(calls[0][0].origin, 'https://[::1]:8443');
  assert.deepEqual(calls[0].slice(1), ['GET', '/auth/status', null, 'session=example']);
  permissions = [];
  assert.equal(await context.localCallerCanManageUsers('session=example'), false);
});
