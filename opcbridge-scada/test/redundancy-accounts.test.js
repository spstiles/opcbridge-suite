const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const source = fs.readFileSync(`${__dirname}/../server.js`, 'utf8');
const start = source.indexOf('async function redundancyAccountsLocal(');
const end = source.indexOf('\nfunction redundancyNetworkAddresses()', start);

function harness(failImport = false) {
  const calls = [], saved = [];
  const context = vm.createContext({
    ADMIN_TOKEN: 'private-service-token', identitySyncRunning: false,
    localOpcbridgeCandidate: () => ({}),
    authStatusHasPerm: (status, permission) => status.user.permissions.includes(permission),
    crypto: require('node:crypto'),
    readIdentitySyncConfig: () => ({ mode: 'local' }),
    writeIdentitySyncConfig: value => saved.push(value),
    exportRemoteUserDirectory: async () => ({ file: 'source-directory', passphrase: 'transfer', users: 3, groups: 1 }),
    remoteUserDirectoryJson: async (_candidate, method, route, body, cookie, headers) => {
      calls.push({ method, route, body, cookie, headers });
      if (route === '/auth/logout') assert.equal(body.explicit, true, 'temporary sessions require explicit logout');
      if (route === '/auth/status') return { ok: true, json: { identity: { mode: 'local' },
        user_logged_in: true, users: [{}, {}, {}], groups: [{}],
        user: { permissions: ['auth.manage_users', 'opcbridge.edit_config'] } } };
      if (route === '/auth/login') return { ok: true, cookie: `OPCBRIDGE_ADMIN_TOKEN=r1-${'a'.repeat(64)}`, json: {} };
      if (route === '/auth/directory/export') return { ok: true, json: { file: 'original-directory' } };
      if (route === '/auth/directory/import' && body.file === 'source-directory' && failImport) {
        return { ok: false, json: { error: 'Import failed' } };
      }
      return { ok: true, json: {} };
    }
  });
  vm.runInContext(source.slice(start, end), context);
  return { context, calls, saved };
}

test('account setup synchronizes the central cache and saves ongoing synchronization', async () => {
  const { context, calls, saved } = harness();
  const result = await context.redundancyAccountsLocal({ action: 'configure', source_address: '192.0.2.1',
    source_name: 'lmde1', username: 'admin', password: 'secret' });
  assert.equal(result.users, 3);
  const imported = calls.find(call => call.route === '/auth/directory/import');
  assert.equal(imported.body.file, 'source-directory');
  const switched = calls.find(call => call.route === '/auth/identity');
  assert.equal(switched.body.mode, 'central');
  assert.equal(switched.headers['X-OPCBridge-Redundancy-Setup'], '1');
  assert.equal(saved[0].central_url, '192.0.2.1');
  assert.equal(saved[0].password, 'secret');
  assert.equal(context.identitySyncRunning, false);
});

test('failed account import restores the previous active directory and settings', async () => {
  const { context, calls, saved } = harness(true);
  await assert.rejects(context.redundancyAccountsLocal({ action: 'configure', source_address: '192.0.2.1',
    source_name: 'lmde1', username: 'admin', password: 'secret' }), /Import failed/);
  const imports = calls.filter(call => call.route === '/auth/directory/import');
  assert.equal(imports.at(-1).body.file, 'original-directory');
  const switches = calls.filter(call => call.route === '/auth/identity');
  assert.equal(switches.at(-1).body.mode, 'local');
  assert.equal(saved.at(-1).mode, 'local');
  assert.equal(context.identitySyncRunning, false);
});

test('source credential preflight logs out without returning a token', async () => {
  const { context, calls } = harness();
  const result = await context.redundancyAccountsLocal({ action: 'source-check', username: 'admin', password: 'secret' });
  assert.equal(result.cookie, undefined);
  assert.equal(calls.at(-1).route, '/auth/logout');
});

test('shared verification session cleanup sends explicit logout confirmation', async () => {
  const { context, calls } = harness();
  const result = await context.redundancyAccountsLocal({ action: 'logout', cookie: 'verification-cookie' });
  assert.equal(result.ok, true);
  assert.equal(calls.at(-1).route, '/auth/logout');
  assert.equal(calls.at(-1).body.explicit, true);
  assert.equal(calls.at(-1).cookie, 'verification-cookie');
});

test('internal account actions reject network requests and wrong local capabilities', async () => {
  const from = source.indexOf("  if (url.pathname === '/api/redundancy/accounts-local')");
  const to = source.indexOf("  if (['/api/redundancy/accounts-preview'", from);
  const responses = [];
  let actions = 0;
  const context = vm.createContext({
    url: { pathname: '/api/redundancy/accounts-local' }, fs: { readFileSync: () => 'secret' },
    timingSafeEqualStr: (a, b) => a === b,
    sendJson: (_res, status) => responses.push(status),
    readBody: async () => Buffer.from('{"action":"summary"}'),
    redundancyAccountsLocal: async () => { actions++; return { ok: true }; }
  });
  const handler = vm.runInContext(`(async (req,res)=>{${source.slice(from, to)}})`, context);
  for (const [remoteAddress, token, expected] of [
    ['192.0.2.5', 'secret', 403], ['127.0.0.1', 'wrong', 403], ['127.0.0.1', 'secret', 200]
  ]) {
    await handler({ socket: { remoteAddress }, method: 'POST',
      headers: { 'x-opcbridge-enrollment': token, 'content-type': 'application/json' } }, {});
    assert.equal(responses.at(-1), expected);
  }
  assert.equal(actions, 1);
});

test('card refresh keeps Workspace merging unavailable until shared account verification completes', async () => {
  const app = fs.readFileSync(`${__dirname}/../public/app.js`, 'utf8');
  const from = app.indexOf('function redundancyHealthIndicator(');
  const to = app.indexOf('\nfunction wireRedundancyAddressSetup()', from);
  for (const verified of [false, true]) {
    const els = Object.fromEntries(['overviewRedundancyStatus', 'configureRedundancyStatus',
      'overviewRedundancyDifferences', 'configureWorkspaceSetup', 'configureWorkspaceImport',
      'configureRedundancyStart', 'configureRedundancyAddresses', 'configureRedundancyWitnessNote']
      .map(name => [name, { hidden: true }]));
    const context = vm.createContext({
      state: {}, updateSharedScopeUi() {}, updateWorkspaceTabVisibility() {}, updateFlowTabVisibility() {}, updateLogicTabVisibility() {}, refreshTopLinks() {},
      els, hasPerm: () => true, document: { getElementById: () => null }, canEditConfig: () => true, canAccessConfigureTab: () => true,
      apiGet: async route => route.endsWith('/enrollment')
        ? { enrolled: true, accounts: { shared_login_verified: verified } }
        : { configured: true, status: { quorum_ok: true, active_hostname: 'lmde1', detail: 'active' } }
    });
    vm.runInContext(app.slice(from, to), context);
    await context.refreshRedundancyStatus();
    assert.equal(els.configureWorkspaceSetup.hidden, false);
    assert.equal(els.configureWorkspaceImport.hidden, false);
    assert.equal(els.configureWorkspaceSetup.disabled, !verified);
    assert.equal(els.configureWorkspaceImport.disabled, !verified);
    assert.equal(els.configureRedundancyStatus.textContent.includes('Workspace setup unavailable'), !verified);
    if (!verified) assert.match(els.configureWorkspaceSetup.title, /shared login has not been verified/);
  }
});

test('confirmed enrollment loads account source choices automatically without a review button', async () => {
  const app = fs.readFileSync(`${__dirname}/../public/app.js`, 'utf8');
  const html = fs.readFileSync(`${__dirname}/../public/index.html`, 'utf8');
  assert.equal(html.includes('redundancyAccountsReview'), false);
  const from = app.indexOf('  const describeQuorum = status => {');
  const to = app.indexOf("  accountsApply.addEventListener", from);
  const select = { value: '', options: [{ value: '' }], disabled: false,
    replaceChildren(...options) { this.options = options; }, add(option) { this.options.push(option); } };
  let requests = 0;
  const context = vm.createContext({
    accountState: null, accountSourcesLoaded: false, accountSourcesLoading: false, enrollmentComplete: false,
    accounts: { hidden: true }, accountsSource: select, accountsResult: {},
    accountsApply: { disabled: false }, accountsSourceStatus: {},
    accountsCompletionMessage: () => "Accounts configured",
    otherCode: { value: '', closest: () => ({ remove() {} }) },
    enrollment: {}, enroll: {}, activation: {}, activate: {}, activationAddress: { value: '' },
    activationCheck: {}, shared: { value: '192.0.2.50' },
    showAccountsResult() {}, showEnrollmentResult() {}, showActivationResult() {},
    document: { getElementById: () => ({}) },
    Option: function(text, value) { this.text = text; this.value = value; },
    apiPostJson: async () => {
      requests++;
      return { servers: { peer1: { hostname: 'lmde1', users: 3, groups: 1, mode: 'local' },
        peer2: { hostname: 'lmde2', users: 2, groups: 1, mode: 'local' } } };
    }
  });
  vm.runInContext(app.slice(from, to) + '\nglobalThis.describe = describeQuorum;', context);
  context.describe({ enrolled: true, quorum: true, member: 'peer1', hostnames: { peer1: 'lmde1', peer2: 'lmde2' } });
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(requests, 1);
  assert.equal(select.options.length, 3);
  assert.match(select.options[1].text, /lmde1 — 3 users/);
  assert.equal(select.disabled, false);
});

test('account apply shows progress, persistent success and an explicit next step', async () => {
  const app = fs.readFileSync(`${__dirname}/../public/app.js`, 'utf8');
  const from = app.indexOf("  accountsApply.addEventListener('click'");
  const to = app.indexOf('  const checkActivation = ', from);
  const completionFrom = app.indexOf('  const accountsCompletionMessage = ');
  const completionTo = app.indexOf('  const activation = ', completionFrom);
  for (const outcome of ['success', 'setup-failure', 'login-failure']) {
    let handler, finish;
    const messages = [];
    const button = { disabled: false, attributes: {},
      addEventListener(_event, callback) { handler = callback; },
      setAttribute(name, value) { this.attributes[name] = value; },
      removeAttribute(name) { delete this.attributes[name]; } };
    const context = vm.createContext({
      accountSourcesLoading: false, enrollmentComplete: true,
      accountsApply: button, accountsSource: { value: 'peer1' },
      accountsUsername: { value: 'admin' }, accountsPassword: { value: 'password' },
      otherCode: { value: 'pairing-code' }, activate: {}, enroll: {}, cancel: {}, activationAddress: {},
      showAccountsResult: (message, state) => messages.push({ message, state }),
      apiPostJson: async route => {
        if (route.endsWith('/accounts-setup')) {
          await new Promise(resolve => { finish = resolve; });
          if (outcome === 'setup-failure') throw Error('Credentials rejected');
          return { hostname: 'lmde1', shared_login_verified: true };
        }
        if (outcome === 'login-failure') throw Error('Login unavailable');
        return {};
      },
      apiGet: async () => ({}), describeQuorum() {}, refreshRedundancyStatus: async () => {}
    });
    context.accountRequiredFields = [context.accountsSource, context.accountsUsername, context.accountsPassword, context.otherCode]
      .map(control => { control.setCustomValidity = () => {}; return [control, 'Required field']; });
    vm.runInContext(app.slice(completionFrom, completionTo) + app.slice(from, to), context);
    const pending = handler();
    assert.equal(button.disabled, true);
    assert.equal(button.textContent, 'Applying accounts…');
    assert.equal(button.attributes['aria-busy'], 'true');
    finish();
    await pending;
    const result = messages.at(-1);
    if (outcome === 'success') {
      assert.equal(result.state, 'success');
      assert.match(result.message, /configured successfully.*lmde1.*Next: Set up redundant Workspace/);
    } else if (outcome === 'setup-failure') {
      assert.equal(result.state, 'error');
      assert.match(result.message, /did not complete.*Credentials rejected/);
    } else {
      assert.equal(result.state, 'warning');
      assert.match(result.message, /were configured from lmde1.*could not refresh.*Login unavailable/);
    }
    assert.equal(button.disabled, false);
    assert.equal(button.attributes['aria-busy'], undefined);
    assert.equal(button.textContent, 'Use these accounts');
  }
});

test('missing account setup fields identify and focus the specific input before any request', async () => {
  const app = fs.readFileSync(`${__dirname}/../public/app.js`, 'utf8');
  const from = app.indexOf("  accountsApply.addEventListener('click'");
  const to = app.indexOf('  const checkActivation = ', from);
  for (const missing of ['accountsSource', 'accountsUsername', 'accountsPassword']) {
    let handler, focused, message, requests = 0;
    const context = {
      accountSourcesLoading: false,
      accountsApply: { addEventListener(_event, callback) { handler = callback; } },
      showAccountsResult: (text, state) => { message = { text, state }; },
      apiPostJson: async () => { requests++; }
    };
    for (const name of ['accountsSource', 'accountsUsername', 'accountsPassword']) {
      context[name] = { value: name === missing ? '' : 'value',
        setCustomValidity(value) { this.validationMessage = value; },
        focus() { focused = name; }, reportValidity() { return false; } };
    }
    context.accountRequiredFields = Object.entries(context).filter(([name]) =>
      ['accountsSource', 'accountsUsername', 'accountsPassword'].includes(name))
      .map(([name, control]) => [control, `Missing ${name}`]);
    vm.createContext(context);
    vm.runInContext(app.slice(from, to), context);
    await handler();
    assert.equal(focused, missing);
    assert.equal(context[missing].validationMessage, `Missing ${missing}`);
    assert.equal(message.state, 'error');
    assert.equal(requests, 0);
  }
});

test('activation offers shared SCADA and Workspace setup directly below its result', async () => {
  const app = fs.readFileSync(`${__dirname}/../public/app.js`, 'utf8');
  const html = fs.readFileSync(`${__dirname}/../public/index.html`, 'utf8');
  assert(html.indexOf('id="redundancyNextSteps"') > html.indexOf('id="redundancyActivationResult"'));
  const from = app.indexOf('function sharedScadaUrl(');
  const to = app.indexOf('async function refreshRedundancyStatus()', from);
  let navigated, opened = 0;
  const location = { href: 'https://192.0.2.1:3010/?tab=configure', hostname: '192.0.2.1',
    assign(value) { navigated = value; } };
  const context = vm.createContext({
    URL, window: { location, history: { replaceState(_state, _title, value) { location.href = value; } } },
    apiGet: async () => ({ shared_address: '192.0.2.50', status: { quorum_ok: true, active_node: 'peer1' } }),
    openRedundantWorkspaceSetup: async () => { opened++; }, setTab() {},
    els: { configureRedundancyStatus: {} }
  });
  vm.runInContext(app.slice(from, to), context);
  assert.equal(context.sharedScadaUrl('192.0.2.50'), 'https://192.0.2.50:3010/');
  await context.continueRedundantWorkspaceSetup();
  assert.equal(navigated, 'https://192.0.2.50:3010/?tab=configure&setup=redundant-workspace');
  assert.equal(opened, 0);
  location.href = navigated;
  location.hostname = '192.0.2.50';
  await context.resumeRedundantWorkspaceSetup('192.0.2.50');
  await context.resumeRedundantWorkspaceSetup('192.0.2.50');
  assert.equal(opened, 1);
  assert.equal(new URL(location.href).searchParams.has('setup'), false);
  await context.continueRedundantWorkspaceSetup();
  assert.equal(opened, 2);
});

test('next-step actions appear only after confirmed activation and retain account prerequisites', async () => {
  const app = fs.readFileSync(`${__dirname}/../public/app.js`, 'utf8');
  const from = app.indexOf('function redundancyHealthIndicator(');
  const to = app.indexOf('\nfunction wireRedundancyAddressSetup()', from);
  for (const [active, verified] of [[false, false], [true, false], [true, true]]) {
    const els = Object.fromEntries(['overviewRedundancyStatus', 'configureRedundancyStatus',
      'overviewRedundancyDifferences', 'configureWorkspaceSetup', 'configureWorkspaceImport',
      'configureRedundancyStart', 'configureRedundancyAddresses', 'configureRedundancyWitnessNote',
      'redundancyNextSteps', 'redundancySharedScadaLink', 'configureWorkspaceSetupNext']
      .map(name => [name, { hidden: true }]));
    const context = vm.createContext({
      state: {}, updateSharedScopeUi() {}, updateWorkspaceTabVisibility() {}, updateFlowTabVisibility() {}, updateLogicTabVisibility() {}, refreshTopLinks() {},
      els, hasPerm: () => true, document: { getElementById: () => null }, canEditConfig: () => true, canAccessConfigureTab: () => true,
      sharedScadaUrl: () => 'http://192.0.2.50:3010/', resumeRedundantWorkspaceSetup: async () => {},
      apiGet: async route => route.endsWith('/enrollment')
        ? { enrolled: true, accounts: { shared_login_verified: verified } }
        : { configured: true, shared_address: '192.0.2.50',
            status: { quorum_ok: active, active_node: active ? 'peer1' : null, detail: 'status' } }
    });
    vm.runInContext(app.slice(from, to), context);
    await context.refreshRedundancyStatus();
    assert.equal(els.redundancyNextSteps.hidden, !active);
    assert.equal(els.configureWorkspaceSetupNext.disabled, !verified);
    if (active) assert.equal(els.redundancySharedScadaLink.href, 'http://192.0.2.50:3010/');
  }
});
