const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const TagAudit = require('../public/tag-audit');

const app = fs.readFileSync(`${__dirname}/../public/app.js`, 'utf8');
const context = vm.createContext({});
vm.runInContext(app.slice(app.indexOf('function connectionPreviewName('),
  app.indexOf('async function openWorkspaceConnectionPreview(')), context);

test('preview keeps the receiving connection identity and compares exactly one tag group', () => {
  const incoming = { id: 'source', description: 'ControlLogix', gateway: '192.0.2.15' };
  const receiving = { id: 'local', description: 'ControlLogix', gateway: '192.0.2.15' };
  const source = { connections: [incoming], tags: [
    { connection_id: 'source', name: 'Same', plc_tag_name: 'A', source_file: 'source.json' },
    { connection_id: 'source', name: 'Moved', plc_tag_name: 'B_New' },
    { connection_id: 'source', name: 'New', plc_tag_name: 'C' },
    { connection_id: 'unselected', name: 'Ignore', plc_tag_name: 'E' }
  ] };
  const target = { connections: [receiving], tags: [
    { connection_id: 'local', name: 'Same', plc_tag_name: 'A', source_file: 'local.json' },
    { connection_id: 'local', name: 'Moved', plc_tag_name: 'B' },
    { connection_id: 'local', name: 'Remove', plc_tag_name: 'D' },
    { connection_id: 'unselected', name: 'Keep', plc_tag_name: 'F' }
  ] };

  const preview = context.connectionPreviewDiff(source, target, incoming.id, receiving.id);
  assert.equal(preview.receiving.id, 'local');
  assert.equal(preview.settingsChanged, false);
  assert.deepEqual(Array.from(preview.changes, row => [row.change, row.name]), [
    ['Change', 'Moved'], ['Add', 'New'], ['Remove', 'Remove']
  ]);

  incoming.gateway = '192.0.2.16';
  const moved = context.connectionPreviewDiff(source, target, incoming.id, receiving.id);
  assert.equal(moved.settingsChanged, true);
  assert.equal(moved.changes.find(row => row.name === 'Same').change, 'Review destination');

  const separate = context.connectionPreviewDiff(source, target, incoming.id, '');
  assert.ok(separate.changes.every(row => row.change === 'Add'));
  assert.equal(separate.warnings.length, 1);
});

test('reference review includes saved screen, alarm, flow, automation and array references', () => {
  const audit = TagAudit.create([
    { connection_id: 'local', name: 'Buffer' },
    { connection_id: 'local', name: 'Alarm' },
    { connection_id: 'other', name: 'Alias', source_connection_id: 'local', source_tag: 'Alarm' }
  ]);
  audit.scan({ connection_id: 'local', tag_name: 'Buffer[2]' }, 'HMI', 'Overview');
  audit.scan({ connection_id: 'local', tag_name: 'Alarm' }, 'Alarms', 'Light');
  audit.scan({ connection_id: 'local', tag_name: 'Alarm' }, 'Flows', 'Send message');
  audit.scan({ expression: 'tag("local", "Alarm")' }, 'Automation', 'Check alarm');
  const impacted = audit.affectedUses('local', ['Alarm', 'Buffer']);
  assert.deepEqual(impacted.get('Buffer').map(use => use.component), ['HMI']);
  assert.deepEqual(new Set(impacted.get('Alarm').map(use => use.component)),
    new Set(['Alarms', 'Flows', 'Automation', 'Tag Alias']));
});

test('the peer catalog proxy checks Workspace permission before reading the loopback agent', async () => {
  const source = fs.readFileSync(`${__dirname}/../server.js`, 'utf8');
  const start = source.indexOf("  if (url.pathname === '/api/redundancy/workspace-preview'");
  const end = source.indexOf("  if (url.pathname === '/api/redundancy/status'", start);
  let allowed = false;
  const requests = [];
  const responses = [];
  const ctx = vm.createContext({
    cfg: {}, url: { pathname: '/api/redundancy/workspace-preview' },
    LIVE_TAGS_INSTANCE: 'peer-a',
    fetchOpcbridgeAuthStatus: async () => ({ allowed }),
    authStatusHasPerm: (auth, permission) => auth.allowed && permission === 'opcbridge.edit_config',
    fetchUpstreamJson: async (_req, target, path) => {
      requests.push({ target, path });
      return { status: 200, json: { source: {}, target: {} } };
    },
    sendJson: (_res, status, data) => { responses.push({ status, data }); }
  });
  const handler = vm.runInContext(`(async (req, res) => {${source.slice(start, end)}})`, ctx);
  await handler({ method: 'GET' }, {});
  assert.equal(responses.at(-1).status, 403);
  assert.equal(requests.length, 0);
  allowed = true;
  await handler({ method: 'GET' }, {});
  assert.equal(responses.at(-1).status, 200);
  assert.equal(responses.at(-1).data.instance, 'peer-a');
  assert.equal(requests[0].target.host, '127.0.0.1');
  assert.equal(requests[0].path, '/workspace-preview');
});

function draftFixture() {
  const incoming = { id: 'remote', gateway: '192.0.2.22', description: 'Remote PLC', __merge_complete: true };
  const receiving = { id: 'local', __path: 'connections/local.json', description: 'Local PLC', __merge_complete: true };
  const oldTag = { connection_id: 'local', name: 'Old', plc_tag_name: 'A', datatype: 'int32', __merge_complete: true };
  const sourceTag = { connection_id: 'remote', name: 'New', source_tag: 'Base', datatype: 'int32',
    source_connection_id: 'remote', __merge_complete: true, source_file: 'remote.json' };
  const unrelated = { connection_id: 'other', name: 'Keep', datatype: 'bool' };
  const catalog = {
    target_host: '192.0.2.42', target_peer: 'peer2', instance: 'current',
    source: { connections: [incoming], tags: [sourceTag, {
      connection_id: 'remote', name: 'Base', plc_tag_name: 'B', datatype: 'int32', __merge_complete: true
    }] },
    target: { connections: [receiving], tags: [oldTag] }
  };
  const state = {
    workspaceConfigLoaded: true,
    expanded: new Set(),
    connFiles: [{ path: receiving.__path }, { path: 'connections/other.json' }],
    workspaceConnDirty: new Map([['connections/other.json', { id: 'other' }]]),
    workspaceDeletePaths: new Set(),
    connObjCache: new Map(),
    tagConfigAll: [oldTag, unrelated],
    tagConfigLoadedAll: [oldTag, unrelated],
    tagConfigEdited: new Map([['other::Keep', { ...unrelated, writable: true }]]),
    tagConfigDirty: true
  };
  const window = { location: { hostname: catalog.target_host } };
  let latest = catalog;
  let draftWrites = 0;
  const context = vm.createContext({
    state, window, TagAudit,
    canEditConfig: () => true,
    workspaceIsDirty: () => true,
    apiGet: async (url) => {
      assert.equal(url, '/api/redundancy/workspace-preview');
      return latest;
    },
    refreshWorkspaceTab: () => assert.fail('existing draft must not be reloaded'),
    generateWorkspaceConnectionId: () => 'separate',
    connectionIdForConnFilePath: () => 'local',
    computeChangedTagConnectionIds: (before, after) => {
      const ids = new Set([...before, ...after].map(tag => tag.connection_id));
      return new Set([...ids].filter(id => JSON.stringify(before.filter(tag => tag.connection_id === id)) !==
        JSON.stringify(after.filter(tag => tag.connection_id === id))));
    },
    getEffectiveTagsAll: () => state.tagConfigAll.map(tag =>
      state.tagConfigEdited.get(`${tag.connection_id}::${tag.name}`) || tag),
    validateUniqueConnectionName: async () => {},
    markTagsDirty: value => { state.tagConfigDirty = value; },
    saveWorkspaceDraft: () => { draftWrites++; },
    renderWorkspaceTree: () => {},
    selectWorkspaceNodeById: () => {},
    setWorkspaceSaveStatus: () => {}
  });
  vm.runInContext(app.slice(app.indexOf('function connectionPreviewName('),
    app.indexOf('async function openWorkspaceConnectionPreview(')), context);
  return {
    catalog, state, context, window,
    setLatest: value => { latest = value; },
    draftWrites: () => draftWrites
  };
}

test('stage replacement keeps destination identity and unrelated Workspace drafts', async () => {
  const f = draftFixture();
  await f.context.stageWorkspaceConnectionImport(f.catalog, 'remote', 'local', '');
  const connection = f.state.workspaceConnDirty.get('connections/local.json');
  assert.equal(connection.id, 'local');
  assert.equal(connection.description, 'Local PLC');
  assert.equal(connection.gateway, '192.0.2.22');
  assert.equal(connection.__merge_complete, undefined);
  assert.equal(f.state.workspaceConnDirty.get('connections/other.json').id, 'other');
  assert.equal(f.state.tagConfigEdited.get('other::Keep').writable, true);
  assert.equal(f.state.tagConfigAll.some(tag => tag.name === 'Old'), false);
  const staged = f.state.tagConfigAll.find(tag => tag.name === 'New');
  assert.equal(staged.connection_id, 'local');
  assert.equal(staged.source_connection_id, 'local');
  assert.equal(staged.source_file, undefined);
  assert.equal(f.draftWrites(), 1);
});

test('stage separate creates a distinct destination identity without replacing the local tags', async () => {
  const f = draftFixture();
  await f.context.stageWorkspaceConnectionImport(f.catalog, 'remote', '', 'Added PLC');
  assert.equal(f.state.workspaceConnDirty.get('connections/separate.json').description, 'Added PLC');
  assert.equal(f.state.tagConfigAll.find(tag => tag.name === 'New').connection_id, 'separate');
  assert.equal(f.state.tagConfigAll.find(tag => tag.name === 'Old').connection_id, 'local');
});

test('stage rejects stale catalogs, unsupported fields and the shared browser address', async () => {
  const f = draftFixture();
  f.setLatest({ ...f.catalog, instance: 'other-instance' });
  await assert.rejects(f.context.stageWorkspaceConnectionImport(f.catalog, 'remote', 'local', ''), /changed/);
  f.setLatest(f.catalog);
  f.catalog.source.connections[0].__merge_complete = false;
  await assert.rejects(f.context.stageWorkspaceConnectionImport(f.catalog, 'remote', 'local', ''), /cannot copy safely/);
  f.window.location.hostname = '192.0.2.50';
  await assert.rejects(f.context.stageWorkspaceConnectionImport(f.catalog, 'remote', 'local', ''), /Open SCADA/);
  assert.equal(f.draftWrites(), 0);
  assert.equal(f.state.workspaceConnDirty.size, 1);
});

test('stage leaves the draft untouched when a selected alias has no source', async () => {
  const f = draftFixture();
  f.catalog.source.tags[0].source_tag = 'Missing';
  await assert.rejects(f.context.stageWorkspaceConnectionImport(f.catalog, 'remote', 'local', ''), /Alias source not found/);
  assert.equal(f.draftWrites(), 0);
  assert.equal(f.state.tagConfigAll.length, 2);
});

test('a shared-IP import keeps its selected destination after the serving peer changes', async () => {
  const f = draftFixture();
  f.catalog.cluster_identity = 'a'.repeat(64);
  const drafts = new Map();
  f.window.localStorage = {
    getItem: key => drafts.get(key) || null,
    setItem: (key, value) => drafts.set(key, value)
  };
  f.window.location.hostname = '192.0.2.50';
  f.setLatest({
    ...f.catalog, instance: 'failover',
    source_peer: f.catalog.target_peer, target_peer: 'peer1',
    source: f.catalog.target, target: f.catalog.source
  });
  f.catalog.source_peer = 'peer1';
  await f.context.stagePeerConnectionImport(f.catalog, 'remote', 'local', '');
  const [[key, raw]] = drafts;
  assert.match(key, /:peer2$/);
  assert.equal(JSON.parse(raw).connection.id, 'local');
  assert.equal(JSON.parse(raw).sourcePeer, 'peer1');
  assert.equal(f.draftWrites(), 0);
  await assert.rejects(f.context.stagePeerConnectionImport(f.catalog, 'remote', 'local', ''), /existing staged import/);
});

test('redundancy alignment stages the source identity for a same-name destination', async () => {
  const f = draftFixture();
  f.catalog.cluster_identity = 'a'.repeat(64);
  f.catalog.source_peer = 'peer1';
  const drafts = new Map();
  f.window.localStorage = {
    getItem: key => drafts.get(key) || null, setItem: (key, value) => drafts.set(key, value)
  };
  f.setLatest(f.catalog);
  f.catalog.target.connections[0].description = f.catalog.source.connections[0].description;
  await f.context.stagePeerConnectionImport(f.catalog, 'remote', 'local', '');
  const draft = JSON.parse([...drafts.values()][0]);
  assert.equal(draft.connection.id, 'remote');
  assert.equal(draft.targetId, 'local');
  assert.equal(draft.alignIdentity, true);
  assert.ok(draft.tags.every(tag => tag.connection_id === 'remote'));
});

test('redundant setup applies only the tags selected in the target draft', () => {
  const context = vm.createContext({ MEMORY_CONNECTION_ID: '_memory' });
  vm.runInContext(app.slice(app.indexOf('function connectionPreviewName('),
    app.indexOf('function connectionPreviewDiff(')), context);
  vm.runInContext(app.slice(app.indexOf('function redundantWorkspaceDraft('),
    app.indexOf('async function openRedundantWorkspaceSetup(')), context);
  const workspace = (id, scan, name) => ({
    connections: [{ id, description: 'TestPLC', gateway: '192.0.2.10', __path: `connections/${id}.json` }],
    tags: [
      { name: 'TestInt', connection_id: id, source_file: `${id}.json`, scan_ms: scan },
      { name, connection_id: id, source_file: `${id}.json` }
    ]
  });
  const draft = context.redundantWorkspaceDraft({
    source_peer: 'peer2', target_peer: 'peer1', source: workspace('second', 4000, 'TestReal'),
    target: workspace('first', 1000, 'TestDint')
  });
  const group = draft.groups.get('testplc');
  const target = new Map([['testplc', { name: group.name, connection: group.connections.peer1, tags: new Map([
    ['TestInt', { tag: group.tags.get('TestInt').sources.peer2 }],
    ['TestDint', { tag: group.tags.get('TestDint').sources.peer1 }]
  ]) }]]);
  const { peerChanges, review } = draft.proposal(target);
  const tags = peerChanges.peer1.writes['tags/first.json'];
  assert.equal(tags.tags.length, 2);
  assert.equal(tags.tags.find(tag => tag.name === 'TestInt').scan_ms, 4000);
  assert.deepEqual(peerChanges.peer2.writes['tags/first.json'], tags);
  assert.ok(peerChanges.peer2.deletions.includes('connections/second.json'));
  assert.ok(review.peer2.some(line => /Remove 1 from TestPLC tags/.test(line)));
  assert.equal(group.tags.get('TestInt').sources.peer1.scan_ms, 1000);
  const empty = draft.proposal(new Map());
  for (const peer of ['peer1', 'peer2']) {
    assert.equal(Object.keys(empty.peerChanges[peer].writes).length, 0);
    assert.ok(empty.peerChanges[peer].deletions.some(file => file.startsWith('connections/')));
    assert.ok(empty.peerChanges[peer].deletions.some(file => file.startsWith('tags/')));
  }
});

test('Apply sends the staged destination and its expected saved config even after a peer change', async () => {
  const f = draftFixture();
  f.catalog.cluster_identity = 'a'.repeat(64);
  f.catalog.source_peer = 'peer1';
  const drafts = new Map();
  f.window.localStorage = {
    getItem: key => drafts.get(key) || null, setItem: (key, value) => drafts.set(key, value)
  };
  await f.context.stagePeerConnectionImport(f.catalog, 'remote', 'local', '');
  const draft = JSON.parse([...drafts.values()][0]);
  const changedServingPeer = {
    ...f.catalog, source_peer: 'peer2', target_peer: 'peer1',
    applied_revisions: { peer1: '1'.repeat(64), peer2: '2'.repeat(64) },
    source: f.catalog.target, target: f.catalog.source, instance: 'after-failover'
  };
  f.setLatest(changedServingPeer);
  let submitted = 0;
  f.context.apiPostJson = async (url, body) => {
    submitted++;
    assert.equal(url, '/api/redundancy/workspace-apply');
    assert.equal(body.target_peer, 'peer2');
    assert.equal(body.expected_revision, '2'.repeat(64));
    assert.equal(body.expected_connection_path, f.catalog.target.connections[0].__path);
    assert.equal(body.expected_connection.id, 'local');
    assert.equal(body.expected_connection.__path, undefined);
    assert.equal(body.expected_tags[0].name, 'Old');
    assert.equal(body.connection.gateway, '192.0.2.22');
    f.setLatest({
      ...changedServingPeer,
      source: { connections: [body.connection], tags: body.tags }
    });
    return { ok: true };
  };
  assert.equal((await f.context.applyPeerConnectionImport(f.catalog, draft)).ok, true);
  changedServingPeer.source = {
    ...changedServingPeer.source,
    tags: [{ ...changedServingPeer.source.tags[0], plc_tag_name: 'ChangedElsewhere' }]
  };
  f.setLatest(changedServingPeer);
  await assert.rejects(f.context.applyPeerConnectionImport(f.catalog, draft), /source or destination changed/);
  assert.equal(submitted, 1);
});
