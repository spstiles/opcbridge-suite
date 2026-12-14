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
