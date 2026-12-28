const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const app = fs.readFileSync(`${__dirname}/../public/app.js`, 'utf8');

test('first administrator setup is accessible only for a confirmed uninitialized store', () => {
  const from = app.indexOf('function canInitializeUsers()');
  const to = app.indexOf('\nfunction canAccessConfigureTab()', from);
  const context = vm.createContext({ state: {}, hasPerm: () => false });
  vm.runInContext(app.slice(from, to), context);
  for (const [status, allowed] of [
    [null, false], [{}, false],
    [{ configured: false, initialized: false }, true],
    [{ configured: true, initialized: true }, false],
    [{ configured: false, initialized: false, legacy_admin_auth_configured: true }, false],
    [{ configured: false, initialized: false, passwords_store: { exists: true, load_ok: false } }, false]
  ]) {
    context.state.opcbridgeAuthStatus = status;
    assert.equal(context.canInitializeUsers(), allowed);
    assert.equal(context.canAccessUsersTab(), allowed);
  }
  context.state.opcbridgeAuthStatus = { configured: true, initialized: true };
  context.hasPerm = permission => permission === 'auth.manage_users';
  assert.equal(context.canAccessUsersTab(), true);
  assert.equal(context.canInitializeUsers(), false);
});

test('fresh SCADA shows a Create administrator action that opens the existing Users form', () => {
  const from = app.indexOf('    if (!configured) {', app.indexOf('async function refreshUserAuthLine('));
  const to = app.indexOf('    if (loggedIn) {', from);
  let click, selected, focused = false;
  const context = vm.createContext({
    configured: false, canInitializeUsers: () => true,
    els: { authLine: {}, usersInitUsername: { focus() { focused = true; } } },
    document: { getElementById: () => ({ addEventListener(_event, handler) { click = handler; } }) },
    setTab: tab => { selected = tab; }
  });
  vm.runInContext(`(function(){${app.slice(from, to)}})()`, context);
  assert.match(context.els.authLine.innerHTML, /Create administrator/);
  click();
  assert.equal(selected, 'users');
  assert.equal(focused, true);
});

test('SCADA creates and signs into the first administrator, with a clear fallback if login fails', async () => {
  const from = app.indexOf('  if (els.usersInitBtn) {', app.indexOf('function wireUsersUi()'));
  const to = app.indexOf('  if (els.usersTimeoutSaveBtn)', from);
  for (const outcome of ['success', 'login-failure', 'already-initialized']) {
    let handler, modalOpened = false, status = '';
    const requests = [];
    const context = vm.createContext({
      els: {
        usersInitBtn: { disabled: false, addEventListener(_event, callback) { handler = callback; } },
        usersInitUsername: { value: 'operator-admin' }, usersInitFirstName: { value: 'Operator' },
        usersInitLastName: { value: '' }, usersInitPassword: { value: 'test-secret' },
        usersInitConfirm: { value: 'test-secret' }, usersInitTimeout: { value: '0' },
        loginUsername: {}, loginStatus: {}
      },
      canInitializeUsers: () => outcome !== 'already-initialized',
      setUsersInitStatus: value => { status = value; }, setUsersStatus: value => { status = value; },
      apiPostJson: async (route, body) => {
        requests.push({ route, body });
        if (outcome === 'login-failure' && route.endsWith('/login')) throw Error('Login unavailable');
        return { ok: true };
      },
      refreshUserAuthLine: async () => {}, refreshUsersPanel: async () => {},
      openLoginModal: () => { modalOpened = true; }
    });
    vm.runInContext(app.slice(from, to), context);
    await handler();
    if (outcome === 'already-initialized') {
      assert.equal(requests.length, 0);
      assert.match(status, /not available/);
    } else {
      assert.deepEqual(requests.map(request => request.route), ['/api/opcbridge/auth/init', '/api/opcbridge/auth/login']);
      assert.equal(requests[0].body.username, 'operator-admin');
      assert.equal(context.els.usersInitPassword.value, '');
      assert.equal(context.els.usersInitConfirm.value, '');
      assert.equal(context.els.usersInitBtn.disabled, false);
      if (outcome === 'success') {
        assert.match(status, /Administrator created.*signed in/);
        assert.equal(modalOpened, false);
      } else {
        assert.equal(modalOpened, true);
        assert.match(context.els.loginStatus.textContent, /Administrator created.*Automatic sign-in failed/);
      }
    }
  }
});
