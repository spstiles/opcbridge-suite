const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const policy = require('../redundancy-edit-access');
const server = fs.readFileSync(`${__dirname}/../server.js`, 'utf8');
const client = fs.readFileSync(`${__dirname}/../public/app.js`, 'utf8');

test('shared scope uses the accepted local address and survives a role-service outage', () => {
  const shared = '192.168.217.140';
  const options = { exists: () => true, read: file => {
    if (file.endsWith('status.json')) throw Error('role service offline');
    return `OPCBRIDGE_SHARED_IP=${shared}\n`;
  } };
  for (const address of [shared, `::ffff:${shared}`]) {
    const access = policy.editAccess({ socket: { localAddress: address } }, options);
    assert.equal(access.via_shared_address, true);
    assert.equal(policy.isSharedAccess(access), true);
  }
  const direct = policy.editAccess({ socket: { localAddress: '192.168.217.143' }, headers: { host: shared, 'x-forwarded-host': shared } }, options);
  assert.equal(policy.isSharedAccess(direct), false);
  assert.equal(policy.isSharedAccess(policy.editAccess({ socket: { localAddress: shared } }, { exists: () => false, read: () => { throw Error('standalone'); } })), false);
});

test('shared address blocks standalone pages and APIs before handlers run, for reads and writes', async () => {
  const from = server.indexOf('  const sharedEditAccess = editAccess(req);');
  const to = server.indexOf('  async function requireViewLogsPerm()', from);
  for (const pathname of ['/reports', '/reports/', '/api/reports/public', '/api/logger/config', '/api/reporter/reports',
    '/api/historian/query', '/api/data-entry/save', '/api/alarms/alarm/api/status',
    '/api/logs/query', '/api/hmi-audit/csv', '/api/backups', '/api/project/restore', '/api/scada/config',
    '/api/opcbridge/systemd', '/api/opcbridge/config/alarms', '/api/opcbridge/config/audio/upload', '/api/opcbridge/config/bundle']) {
    for (const method of ['GET', 'POST', 'DELETE']) {
      const results = [];
      const context = vm.createContext({ ...policy, editAccess: () => ({ enabled: true, allowed: true, shared_address: '192.168.217.140' }),
        req: { method }, res: {}, url: new URL('http://local' + pathname), sendJson: (_res, status, body) => results.push({ status, body }) });
      const denied = await vm.runInContext('(async () => {' + server.slice(from, to) + ';return false;})()', context);
      assert.equal(denied, undefined, pathname);
      assert.equal(results[0].status, 403, pathname);
      assert.equal(results[0].body.code, 'direct_address_required');
    }
  }
});

test('shared policy retains health, tag demand/write, Workspace, HMI, user accounts and redundancy setup', () => {
  for (const path of ['/api/config', '/api/components/status', '/api/opcbridge/health', '/api/opcbridge/metrics',
    '/api/opcbridge/tags/query', '/api/opcbridge/write', '/api/opcbridge/polling/demand/register',
    '/api/opcbridge/workspace/config', '/api/opcbridge/config/files', '/api/opcbridge/config/tags',
    '/api/opcbridge/config/opcua/browse', '/api/opcbridge/auth/users', '/api/hmi/api/files',
    '/api/users/identity-sync', '/api/redundancy/witness-replacement/execute']) assert.equal(policy.sharedApiAllowed(path), true, path);
  assert.deepEqual([...policy.sharedTabs], ['overview', 'configure', 'workspace', 'users', 'flow', 'logic']);
});

test('generic config file paths cannot bypass the shared scope; tag and connection files remain accessible', async () => {
  let body; const results = [], forwarded = [];
  const context = vm.createContext({ ...policy, URL, Buffer, path: require('node:path'), crypto: { randomUUID: () => 'test' },
    ADMIN_TOKEN: '', WRITE_TOKEN: '', editAccess: () => ({ enabled: true, allowed: true, shared_address: '192.168.217.140' }),
    readBody: async () => Buffer.from(JSON.stringify(body)), sendJson: (_res, status) => results.push(status),
    http: { request: options => ({ on() {}, end() { forwarded.push(options.path); } }) }
  });
  const from = server.indexOf('function isAllowedOpcbridgePath(');
  vm.runInContext(server.slice(from, server.indexOf('const server = http.createServer', from)), context);
  const target = { scheme: 'http', host: 'localhost', port: 8080 };
  for (const path of ['alarms.json', 'historian.json', 'logic.json', 'connections/../alarms.json', '../tags/a.json', 'tags/../../config.json']) {
    body = { path, content: '{}' };
    await context.proxy({ url: '/api/opcbridge/config/file', method: 'POST', headers: {} }, {}, target, 'opcbridge');
    await context.proxy({ url: '/api/opcbridge/config/file?path=' + encodeURIComponent(path), method: 'GET', headers: {} }, {}, target, 'opcbridge');
  }
  assert.equal(results.length, 12); assert.equal(forwarded.length, 0); assert.ok(results.every(status => status === 403));
  for (const path of ['connections/test.json', 'tags/test.json', './tags/test.json', 'unused/../connections/test.json']) {
    body = { path, content: '{}' };
    await context.proxy({ url: '/api/opcbridge/config/file', method: 'POST', headers: {} }, {}, target, 'opcbridge');
  }
  assert.equal(forwarded.length, 4);
});

test('shared UI exposes only pair features; direct addresses retain their normal permission-based tabs', () => {
  const context = vm.createContext({ state: { sharedView: true, redundancyEditAccess: { enabled:true, allowed: true, control_features: {flow:true,automation:true} } }, hasPerm: () => true, canInitializeUsers: () => false });
  const from = client.indexOf('function canAccessUsersTab()');
  vm.runInContext(client.slice(from, client.indexOf('function canCreateReports()', from)), context);
  const entry = client.indexOf('function canAccessDataEntryTab()');
  vm.runInContext(client.slice(entry, client.indexOf('function canAdministerDataEntry()', entry)), context);
  const standalone = ['AlarmsEvents', 'Logs', 'Logger', 'Historian', 'Reports', 'DataEntry'];
  for (const name of standalone) assert.equal(context[`canAccess${name}Tab`](), false, name);
  for (const name of ['Configure', 'Workspace', 'Users', 'Logic', 'Flow']) assert.equal(context[`canAccess${name}Tab`](), true, name);
  context.state.sharedView = false;
  context.state.redundancyEditAccess = {enabled:false,allowed:true};
  for (const name of standalone) assert.equal(context[`canAccess${name}Tab`](), true, name);
});

test('a stale tab selection cannot reopen standalone features at the shared address', () => {
  let active = '';
  const tabs = ['overview', 'logger', 'historian', 'reports', 'flow', 'logic', 'alarms_events', 'data_entry', 'logs', 'hmi_audit'];
  const context = vm.createContext({ state: { sharedView: true }, REPORTS_PORTAL_MODE: false, renderLogicValidationStatus() {},
    document: { querySelectorAll: selector => tabs.map(name => ({ id: `tab-${name}`, dataset: { tab: name },
      classList: { toggle(_key, selected) { if (selector === '.panel' && selected) active = name; } } })), body: { classList: { toggle() {}, remove() {} } } }
  });
  for (const name of ['Configure', 'Workspace', 'Users', 'AlarmsEvents', 'Logger', 'Historian', 'Reports', 'DataEntry', 'Logic', 'Flow', 'Logs'])
    context[`canAccess${name}Tab`] = () => false;
  const from = client.indexOf('function setTab(id)');
  vm.runInContext(client.slice(from, client.indexOf("els.tabs?.addEventListener", from)), context);
  for (const tab of tabs.slice(1)) { context.setTab(tab); assert.equal(active, 'overview', tab); }
});

test('shared bootstrap keeps a custom HMI port without fetching node-local server settings', async () => {
  const els = { scadaHmiPort: { value: '3000' }, topLinkHmi: {}, topLinkOpcbridge: {} };
  const context = vm.createContext({ URL, els, state: { sharedView: true },
    apiGet: async path => {
      assert.equal(path, '/api/config');
      return { config: { hmi: { port: 3100 } }, edit_access: { enabled: true, allowed: true, via_shared_address: true, shared_address: '192.168.217.140' } };
    },
    opcbridgeUrlFromForm: () => 'http://127.0.0.1:8080',
    hmiUrlFromForm: () => `http://127.0.0.1:${els.scadaHmiPort.value}`,
    updateSharedScopeUi() {}, updateWorkspaceTabVisibility() {}, refreshApiQuickRef() {}, renderComponentVersions() {},
    refreshComponentVersions: async () => {}
  });
  let from = client.indexOf('function refreshTopLinks()');
  vm.runInContext(client.slice(from, client.indexOf('function fillSharedSessionTimeout(', from)), context);
  from = client.indexOf('async function loadBootstrapConfig()');
  vm.runInContext(client.slice(from, client.indexOf('async function refreshUserAuthLine(', from)), context);
  await context.loadBootstrapConfig();
  assert.equal(els.topLinkHmi.href, 'http://192.168.217.140:3100/');
});
test('direct SCADA cannot change Automation through generic file routes once redundancy is enabled',async()=>{
 let body;const results=[],forwarded=[];
 const context=vm.createContext({...policy,URL,Buffer,path:require('node:path'),crypto:{randomUUID:()=> 'test'},ADMIN_TOKEN:'',WRITE_TOKEN:'',
  editAccess:()=>({enabled:true,allowed:false,shared_address:'192.168.217.140',control_features:{automation:true}}),readBody:async()=>Buffer.from(JSON.stringify(body)),
  sendJson:(_res,status)=>results.push(status),http:{request:options=>({on(){},end(){forwarded.push(options.path);}})}});
 const from=server.indexOf('function isAllowedOpcbridgePath(');vm.runInContext(server.slice(from,server.indexOf('const server = http.createServer',from)),context);
 for(const [route,value] of [['file',{path:'logic.json',content:'{}'}],['delete',{path:'logic.json'}],['rename',{from:'logic.json',to:'old.json'}]]){
  body=value;await context.proxy({url:'/api/opcbridge/config/'+route,method:'POST',headers:{}},{},{scheme:'http',host:'localhost',port:8080},'opcbridge');
 }
 assert.deepEqual(results,[403,403,403]);assert.equal(forwarded.length,0);
});
test('Flow and Automation tabs follow independent setup state, including empty setup',()=>{
 const context=vm.createContext({state:{},hasPerm:()=>true});
 const start=client.indexOf('function redundantControlFeature(');
 vm.runInContext(client.slice(start,client.indexOf('function canAccessLoggerTab()',start)),context);
 for(const flow of [false,true]) for(const automation of [false,true]) for(const shared of [false,true]){
  context.state.sharedView=shared;
  context.state.redundancyEditAccess={enabled:true,allowed:shared,control_features:{flow,automation}};
  assert.equal(context.canAccessFlowTab(),flow===shared,`flow ${flow}, shared ${shared}`);
  assert.equal(context.canAccessLogicTab(),automation===shared,`automation ${automation}, shared ${shared}`);
 }
});
test('feature setup state is durable independently of the role grant',()=>{
 const req={socket:{localAddress:'shared'}};
 const options={exists:()=>true,read:file=>file.endsWith('status.json')?JSON.stringify({shared_address:'shared'}):file.endsWith('control-redundancy.json')?JSON.stringify({flow:true,automation:false}):''};
 const access=policy.editAccess(req,options);
 assert.equal(policy.controlFeatureRedundant(access,'flow'),true);
 assert.equal(policy.controlFeatureRedundant(access,'automation'),false);
 assert.equal(policy.controlFeatureRedundant({...access,enabled:false},'flow'),false);
});
