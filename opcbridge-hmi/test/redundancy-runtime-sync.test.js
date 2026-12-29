const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const os = require('node:os');
const crypto = require('node:crypto');
const { createHmiMerge } = require('../server/redundancy-merge');
const digest = text => crypto.createHash('sha256').update(text).digest('hex');
const epoch = { active_node: 'peer1', revision: 7 };
function fixture(t) {
  const dir = fs.mkdtempSync(path.join(os.tmpdir(), 'opcbridge-runtime-sync-'));
  t.after(() => fs.rmSync(dir, { recursive: true, force: true }));
  const root = path.join(dir, 'hmi'), images = path.join(dir, 'application/img'), configPath = path.join(dir, 'config.json');
  fs.mkdirSync(path.join(root, 'screens'), { recursive: true }); fs.mkdirSync(images, { recursive: true });
  fs.writeFileSync(path.join(root, 'screens/Main.screen'), '{"name":"Main"}');
  fs.writeFileSync(path.join(root, 'screens/Other.screen'), '{"name":"Other"}');
  fs.writeFileSync(path.join(images, 'pump.svg'), '<svg>old</svg>');
  fs.writeFileSync(configPath, JSON.stringify({ opcbridge: { host: 'local' }, hmi: { defaultScreen: 'Main', scale: 0.75 } }));
  let allowed = true;
  const options = { root, images, configPath, verifySyncAuthority: async () => allowed };
  const api = createHmiMerge(options);
  return { ...api, options, root, images, configPath, allow: value => { allowed = value; } };
}
async function acknowledge(f) { await f.syncAck({ revision: f.inventory().revision, epoch }); }
function update(key, old, text) { return { path: key, expected: old, digest: text == null ? null : digest(text), data: text == null ? undefined : Buffer.from(text).toString('base64'), epoch }; }
test('image updates, additions and deletions are durable and do not resurrect after restart', async t => {
  const f = fixture(t); await acknowledge(f);
  const old = digest('<svg>old</svg>');
  assert.equal((await f.syncFile(update('images/pump.svg', old, '<svg>new</svg>'))).state, 'synced');
  assert.equal(fs.readFileSync(path.join(f.images, 'pump.svg'), 'utf8'), '<svg>new</svg>');
  await f.syncFile(update('images/pump.svg', digest('<svg>new</svg>'), null));
  assert.equal(fs.existsSync(path.join(f.images, 'pump.svg')), false);
  const restarted = createHmiMerge(f.options);
  assert.equal(restarted.syncCatalog().sync_base.files['images/pump.svg'], null);
  await restarted.syncFile(update('images/added.png', null, 'new image'));
  assert.equal(fs.readFileSync(path.join(f.images, 'added.png'), 'utf8'), 'new image');
});
test('independent standby edits, deletions and new files are preserved as conflicts', async t => {
  const f = fixture(t); await acknowledge(f);
  fs.writeFileSync(path.join(f.images, 'pump.svg'), 'standby edit');
  assert.equal((await f.syncFile(update('images/pump.svg', digest('standby edit'), 'source edit'))).state, 'conflict');
  assert.equal((await f.syncFile(update('images/pump.svg', digest('standby edit'), null))).state, 'conflict');
  assert.equal(fs.readFileSync(path.join(f.images, 'pump.svg'), 'utf8'), 'standby edit');
  fs.unlinkSync(path.join(f.images, 'pump.svg'));
  assert.equal((await f.syncFile(update('images/pump.svg', null, 'source edit'))).state, 'conflict');
  fs.writeFileSync(path.join(f.images, 'local.svg'), 'local addition');
  assert.equal((await f.syncFile(update('images/local.svg', digest('local addition'), null))).state, 'conflict');
  assert.equal(fs.readFileSync(path.join(f.images, 'local.svg'), 'utf8'), 'local addition');
});
test('startup synchronization changes only the selected startup screen and retains conflicting choices', async t => {
  const f = fixture(t); await acknowledge(f);
  assert.equal((await f.syncStartup({ expected: 'Main', startup: 'Other', epoch })).state, 'synced');
  const config = JSON.parse(fs.readFileSync(f.configPath));
  assert.equal(config.hmi.defaultScreen, 'Other'); assert.equal(config.hmi.scale, 0.75); assert.equal(config.opcbridge.host, 'local');
  config.hmi.defaultScreen = 'Main'; fs.writeFileSync(f.configPath, JSON.stringify(config));
  assert.equal((await f.syncStartup({ expected: 'Main', startup: '', epoch })).state, 'conflict');
  assert.equal(JSON.parse(fs.readFileSync(f.configPath)).hmi.defaultScreen, 'Main');
});
test('epoch loss, stale previews, invalid bytes and paths cannot mutate live HMI files', async t => {
  const f = fixture(t); await acknowledge(f);
  const before = f.inventory().revision;
  f.allow(false);
  await assert.rejects(f.syncFile(update('images/pump.svg', digest('<svg>old</svg>'), 'new')), /authority/);
  f.allow(true);
  await assert.rejects(f.syncFile(update('images/pump.svg', digest('outdated'), 'new')), /changed/);
  await assert.rejects(f.syncFile(update('images/../escape.svg', null, 'new')), /Invalid/);
  const bad = update('images/pump.svg', digest('<svg>old</svg>'), 'new'); bad.data = Buffer.from('corrupt').toString('base64');
  await assert.rejects(f.syncFile(bad), /content/);
  assert.equal(f.inventory().revision, before);
});
test('a crash after mutation recovers its baseline before the next source change', async t => {
  const f = fixture(t); await acknowledge(f);
  const before = f.syncCatalog().sync_base;
  fs.writeFileSync(path.join(f.images, 'pump.svg'), 'first update');
  fs.writeFileSync(path.join(f.root, '.redundancy-sync.json'), JSON.stringify({ ...before, pending: { kind: 'file', path: 'images/pump.svg', desired: digest('first update') } }));
  const restarted = createHmiMerge(f.options);
  assert.equal(restarted.syncCatalog().sync_base.files['images/pump.svg'], digest('first update'));
  assert.equal((await restarted.syncFile(update('images/pump.svg', digest('first update'), 'second update'))).state, 'synced');
});
test('legacy history import is additive, and matching collections retain deletion tombstones', async t => {
  const f = fixture(t); await acknowledge(f);
  await f.syncImport({ files: { 'images/pump.svg': digest('must not replace known baseline'), 'screens/Old.screen': digest('deleted before upgrade') }, epoch });
  assert.equal(f.syncCatalog().sync_base.files['images/pump.svg'], digest('<svg>old</svg>'));
  await acknowledge(f);
  assert.equal(f.syncCatalog().sync_base.files['screens/Old.screen'], null);
  await assert.rejects(f.syncAck({ revision: digest('stale collection'), epoch }), /changed/);
});
test('startup changes must precede deleting the selected startup screen', async t => {
  const f = fixture(t); await acknowledge(f);
  const before = digest('{"name":"Main"}');
  assert.equal((await f.syncFile(update('screens/Main.screen', before, null))).state, 'conflict');
  await f.syncStartup({ expected: 'Main', startup: 'Other', epoch });
  assert.equal((await f.syncFile(update('screens/Main.screen', before, null))).state, 'synced');
  assert.equal(fs.existsSync(path.join(f.root, 'screens/Main.screen')), false);
});
test('runtime authority is checked over local IPC immediately before changing a file', async t => {
  const f = fixture(t), express = require('express');
  const tokenPath = path.join(f.root, 'token'); fs.writeFileSync(tokenPath, 'capability');
  let valid = true; const requests = [];
  const app = express(); app.use(express.json());
  app.post('/hmi-sync-authority', (req, res) => {
    requests.push(req.body); assert.equal(req.headers['x-opcbridge-redundancy-token'], 'capability');
    res.status(valid ? 200 : 409).json({ ok: valid });
  });
  const server = app.listen(0, '127.0.0.1'); await new Promise(resolve => server.once('listening', resolve));
  t.after(() => { server.closeAllConnections(); server.close(); });
  const api = createHmiMerge({ ...f.options, verifySyncAuthority: undefined, syncAuthorityPort: server.address().port, tokenPath });
  await acknowledge(api);
  await api.syncFile(update('images/pump.svg', digest('<svg>old</svg>'), 'updated'));
  assert.equal(requests.at(-1).allow_active, false); assert.equal(requests[0].allow_active, true);
  valid = false;
  await assert.rejects(api.syncFile(update('images/pump.svg', digest('updated'), 'must not write')), /authority/);
  assert.equal(fs.readFileSync(path.join(f.images, 'pump.svg'), 'utf8'), 'updated');
});
test('digest cache invalidates when an existing file changes without a size change', t => {
  const f = fixture(t), file = path.join(f.images, 'pump.svg');
  assert.equal(f.inventory().files['images/pump.svg'], digest('<svg>old</svg>'));
  fs.writeFileSync(file, '<svg>new</svg>');
  assert.equal(f.inventory().files['images/pump.svg'], digest('<svg>new</svg>'));
});
test('a disconnected editor request remains protected until its handler finishes', async t => {
  const f = fixture(t); await acknowledge(f);
  const { EventEmitter } = require('node:events');
  const response = new EventEmitter(); response.end = () => {};
  f.guard({ method: 'PUT', path: '/api/config' }, response, () => {});
  response.emit('close');
  assert.throws(() => f.syncCatalog(), /saved HMI changes/);
  await assert.rejects(f.syncFile(update('images/pump.svg', digest('<svg>old</svg>'), 'source')), /edits/);
  response.end();
  assert.equal((await f.syncFile(update('images/pump.svg', digest('<svg>old</svg>'), 'source'))).state, 'synced');
});
test('binary image bytes are transferred without text conversion', async t => {
  const f = fixture(t), bytes = Buffer.from([0, 255, 128, 10, 13, 0, 200]);
  await acknowledge(f);
  await f.syncFile(update('images/binary.png', null, bytes));
  assert.deepEqual(fs.readFileSync(path.join(f.images, 'binary.png')), bytes);
});
