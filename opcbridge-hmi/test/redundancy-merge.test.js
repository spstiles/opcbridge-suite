const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const crypto = require('node:crypto');
const { createHmiMerge } = require('../server/redundancy-merge');
function fixture(t) {
  const base = fs.mkdtempSync(path.join(os.tmpdir(), 'hmi-merge-'));
  t.after(() => fs.rmSync(base, { recursive: true, force: true }));
  const root = path.join(base, 'storage'), images = path.join(base, 'application', 'img'), configPath = path.join(base, 'config.json');
  fs.mkdirSync(path.join(root, 'screens'), { recursive: true }); fs.mkdirSync(images, { recursive: true });
  fs.writeFileSync(path.join(root, 'screens', 'Old.screen'), '{"old":true}');
  fs.writeFileSync(path.join(images, 'old.svg'), '<svg/>');
  fs.writeFileSync(configPath, JSON.stringify({ opcbridge: { host: 'local-specific' }, hmi: { defaultScreen: 'Old', scale: 0.5 } }));
  return { ...createHmiMerge({ root, images, configPath }), root, images, configPath };
}
function candidate() {
  const files = { 'screens/Folder/New.screen': '{"name":"new"}', 'images/new.svg': '<svg>new</svg>' };
  const manifest = { files: Object.fromEntries(Object.entries(files).map(([key, value]) => [key, crypto.createHash('sha256').update(value).digest('hex')])), startup: 'Folder/New' };
  return { files, manifest, id: crypto.randomUUID() };
}
async function staged(f, c) {
  await f.prepare({ id: c.id, expected: f.inventory().revision, manifest: c.manifest });
  for (const [key, value] of Object.entries(c.files)) f.stage({ id: c.id, path: key, digest: c.manifest.files[key], data: Buffer.from(value).toString('base64') });
}
test('whole collection replaces both roots, retains originals and only changes startup settings', async t => {
  const f = fixture(t), c = candidate(); await staged(f, c);
  assert.equal(f.seal(c.id).phase, 'prepared');
  const applied = f.install(c.id); assert.equal(applied.phase, 'applied');
  assert.deepEqual(f.inventory().files, c.manifest.files);
  assert.equal(f.inventory().startup, 'Folder/New');
  const config = JSON.parse(fs.readFileSync(f.configPath));
  assert.equal(config.opcbridge.host, 'local-specific'); assert.equal(config.hmi.scale, 0.5);
  assert.ok(fs.existsSync(path.join(f.root, '.redundancy-merge', c.id, 'backup-screens', 'Old.screen')));
  assert.ok(fs.existsSync(path.join(path.dirname(f.images), `.img.before-${c.id}`, 'old.svg')));
  f.finish(c.id, false); f.finish(c.id, false); f.release(c.id); f.release(c.id);
  assert.equal(f.install(c.id).revision, applied.revision);
});
test('stale previews, path escapes, missing files and changed content fail before replacement', async t => {
  const f = fixture(t), c = candidate(); const before = f.inventory();
  await assert.rejects(f.prepare({ id: c.id, expected: '0'.repeat(64), manifest: c.manifest }), /changed/);
  const invalid = candidate(); invalid.manifest.files['screens/../escape.screen'] = 'a'.repeat(64);
  await assert.rejects(f.prepare({ id: invalid.id, expected: before.revision, manifest: invalid.manifest }), /Invalid/);
  const valid = candidate(); await f.prepare({ id: valid.id, expected: before.revision, manifest: valid.manifest });
  assert.throws(() => f.stage({ id: valid.id, path: 'screens/../escape.screen', digest: 'a'.repeat(64), data: '' }), /not part/);
  assert.throws(() => f.stage({ id: valid.id, path: 'images/new.svg', digest: valid.manifest.files['images/new.svg'], data: 'YQ==' }), /does not match/);
  assert.throws(() => f.seal(valid.id));
  f.finish(valid.id, true); assert.equal(f.inventory().revision, before.revision);
});
test('restart recovers an interrupted directory replacement and refuses cancellation after commit', async t => {
  const f = fixture(t), c = candidate(); await staged(f, c); f.seal(c.id);
  const original = fs.renameSync; let interrupted = false;
  fs.renameSync = (source, target) => {
    if (!interrupted && String(source).endsWith(`/${c.id}/screens`)) { interrupted = true; throw Error('simulated power loss'); }
    return original(source, target);
  };
  try { assert.throws(() => f.install(c.id), /power loss/); } finally { fs.renameSync = original; }
  const restarted = createHmiMerge({ root: f.root, images: f.images, configPath: f.configPath });
  assert.throws(() => restarted.finish(c.id, true), /must finish/);
  restarted.install(c.id); restarted.finish(c.id, false); restarted.release(c.id);
  assert.deepEqual(restarted.inventory().files, c.manifest.files);
});
test('merge locks reject editor writes and source symlinks are never followed', async t => {
  const f = fixture(t), c = candidate(); await staged(f, c);
  let next = false, code = 0;
  f.guard({ method: 'POST', path: '/api/img-files/upload' }, { status(value) { code = value; return this; }, json() {} }, () => { next = true; });
  assert.equal(code, 409); assert.equal(next, false);
  f.finish(c.id, true);
  fs.symlinkSync(f.configPath, path.join(f.root, 'screens', 'Linked.screen'));
  assert.throws(() => f.inventory(), /linked/);
});
test('interrupted preparation without a job record can be cancelled after restart', async t => {
  const f = fixture(t), id = crypto.randomUUID();
  const folder = path.join(f.root, '.redundancy-merge'); fs.mkdirSync(folder, { recursive: true });
  fs.writeFileSync(path.join(folder, 'active.json'), JSON.stringify({ id }));
  f.finish(id, true);
  assert.ok(!fs.existsSync(path.join(folder, 'active.json')));
  assert.ok(fs.existsSync(path.join(f.root, 'screens', 'Old.screen')));
});
test('local merge API rejects missing capabilities and verifies source file hashes', async t => {
  const f = fixture(t), express = require('express');
  const tokenPath = path.join(f.root, 'token'); fs.writeFileSync(tokenPath, 'test-capability');
  const api = createHmiMerge({ root: f.root, images: f.images, configPath: f.configPath, tokenPath });
  const app = express(); app.use('/merge', api.router);
  const server = app.listen(0, '127.0.0.1'); await new Promise(resolve => server.once('listening', resolve));
  t.after(() => { server.closeAllConnections(); server.close(); });
  const base = `http://127.0.0.1:${server.address().port}/merge`;
  assert.equal((await fetch(`${base}/catalog`)).status, 403);
  const headers = { 'X-OPCBridge-Redundancy-Token': 'test-capability' };
  const catalog = await (await fetch(`${base}/catalog`, { headers })).json();
  const digest = catalog.files['screens/Old.screen'];
  const file = await (await fetch(`${base}/file?path=screens%2FOld.screen&digest=${digest}`, { headers })).json();
  assert.equal(Buffer.from(file.data, 'base64').toString(), '{"old":true}');
  assert.equal((await fetch(`${base}/file?path=screens%2FOld.screen&digest=${'0'.repeat(64)}`, { headers })).status, 409);
  assert.equal((await fetch(`${base}/file?path=screens%2F..%2Fconfig.json&digest=${digest}`, { headers })).status, 409);
});
test('verified merge keeps editing locked until the shared decision has been recorded', async t => {
  const f = fixture(t), c = candidate(); await staged(f, c); f.seal(c.id); f.install(c.id); f.finish(c.id, false);
  let code;
  f.guard({ method: 'PUT', path: '/api/config' }, { status(value) { code = value; return this; }, json() {} }, () => assert.fail('editing was released early'));
  assert.equal(code, 409);
  const restarted = createHmiMerge({ root: f.root, images: f.images, configPath: f.configPath });
  restarted.install(c.id); restarted.finish(c.id, false); restarted.release(c.id);
  assert.equal(fs.existsSync(path.join(f.root, '.redundancy-merge', 'active.json')), false);
});
test('replacement snapshot survives restart, blocks all collection mutations and releases only its owner', async t => {
  const f = fixture(t), id = crypto.randomUUID(), other = crypto.randomUUID();
  const manifest = f.snapshotLock({ id });
  assert.deepEqual(manifest, f.inventory());
  const restarted = createHmiMerge({ root: f.root, images: f.images, configPath: f.configPath });
  assert.deepEqual(restarted.snapshotLock({ id }), manifest);
  for (const route of ['/api/screens/Old', '/api/img-files/upload', '/api/svg-files/remove', '/api/config']) {
    let code;
    restarted.guard({ method: 'POST', path: route }, { status(value) { code = value; return this; }, json(body) { assert.match(body.error, /replacement/); } }, () => assert.fail('source mutation allowed'));
    assert.equal(code, 409);
  }
  let readable = false;
  restarted.guard({ method: 'GET', path: '/api/screens/Old' }, {}, () => { readable = true; });
  assert.equal(readable, true);
  assert.throws(() => restarted.syncCatalog(), /replacement/);
  assert.throws(() => restarted.snapshotLock({ id: other }), /Another replacement/);
  assert.throws(() => restarted.snapshotRelease({ id: other }), /Another replacement/);
  const c = candidate();
  await assert.rejects(restarted.prepare({ id: c.id, expected: manifest.revision, manifest: c.manifest }), /replacement/);
  restarted.snapshotRelease({ id }); restarted.snapshotRelease({ id });
  assert.equal(restarted.syncCatalog().revision, manifest.revision);
  await restarted.prepare({ id: c.id, expected: manifest.revision, manifest: c.manifest });
  assert.throws(() => restarted.snapshotLock({ id }), /merging/);
});
test('replacement snapshot waits for in-flight edits and detects external changes', t => {
  const f = fixture(t), id = crypto.randomUUID();
  let end;
  f.guard({ method: 'PUT', path: '/api/screens/Old' }, { end() {}, once(event, listener) { if (event === 'finish') end = listener; } }, () => {});
  assert.throws(() => f.snapshotLock({ id }), /saves/);
  end();
  f.snapshotLock({ id });
  fs.writeFileSync(path.join(f.root, 'screens', 'Old.screen'), '{"changed":true}');
  assert.throws(() => f.snapshotLock({ id }), /source collection changed/);
  f.snapshotRelease({ id });
  assert.equal(f.snapshotLock({ id }).revision, f.inventory().revision);
});
test('replacement snapshot private API requires the local capability', async t => {
  const f = fixture(t), express = require('express'), id = crypto.randomUUID();
  const tokenPath = path.join(f.root, 'token'); fs.writeFileSync(tokenPath, 'replacement-capability');
  const api = createHmiMerge({ root: f.root, images: f.images, configPath: f.configPath, tokenPath });
  const app = express(); app.use('/merge', api.router);
  const server = app.listen(0, '127.0.0.1'); await new Promise(resolve => server.once('listening', resolve));
  t.after(() => { server.closeAllConnections(); server.close(); });
  const base = `http://127.0.0.1:${server.address().port}/merge`;
  const request = (action, authorized) => fetch(`${base}/${action}`, { method: 'POST', headers: { 'Content-Type': 'application/json', ...(authorized ? { 'X-OPCBridge-Redundancy-Token': 'replacement-capability' } : {}) }, body: JSON.stringify({ id }) });
  assert.equal((await request('snapshot-lock', false)).status, 403);
  const locked = await request('snapshot-lock', true); assert.equal(locked.status, 200);
  assert.equal((await locked.json()).revision, f.inventory().revision);
  assert.equal((await request('snapshot-release', false)).status, 403);
  assert.equal((await request('snapshot-release', true)).status, 200);
});
test('unrestorable or oversized source metadata fails before taking the source lock', t => {
  const f = fixture(t), id = crypto.randomUUID(), original = fs.readFileSync(f.configPath);
  const config = JSON.parse(original);
  config.hmi.defaultScreen = 'x'.repeat(512 * 1024);
  fs.writeFileSync(f.configPath, JSON.stringify(config));
  assert.throws(() => f.snapshotLock({ id }), /metadata exceeds/);
  config.hmi.defaultScreen = 'Missing';
  fs.writeFileSync(f.configPath, JSON.stringify(config));
  assert.throws(() => f.snapshotLock({ id }), /startup screen/);
  assert.equal(fs.existsSync(path.join(f.root, '.redundancy-merge', 'replacement-snapshot.json')), false);
  fs.writeFileSync(f.configPath, original);
  assert.equal(f.snapshotLock({ id }).startup, 'Old');
});
