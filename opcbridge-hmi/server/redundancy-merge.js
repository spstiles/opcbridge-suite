const fs = require('node:fs');
const path = require('node:path');
const crypto = require('node:crypto');
const express = require('express');
const stripJsonComments = require('strip-json-comments');
const MAX_FILE = 40 * 1024 * 1024;
const hash = data => crypto.createHash('sha256').update(data).digest('hex');
const idPattern = /^[a-f0-9]{8}(?:-[a-f0-9]{4}){3}-[a-f0-9]{12}$/;
const digestPattern = /^[a-f0-9]{64}$/;
const safePath = value => typeof value === 'string' && value.length <= 1024 &&
  !value.includes('\\') && value.split('/').every(part => part && part !== '.' && part !== '..' && !part.startsWith('.') && !/[\x00-\x1f:]/.test(part));
const revision = manifest => hash(JSON.stringify([Object.entries(manifest.files).sort(([a], [b]) => a < b ? -1 : a > b ? 1 : 0), manifest.startup]));
function createHmiMerge({ root, images, configPath, configExamplePath, tokenPath = '/run/opcbridge-enrollment/accounts-token', verifySyncAuthority, syncAuthorityPort = 2382 }) {
  const directory = path.join(root, '.redundancy-merge');
  const activePath = path.join(directory, 'active.json');
  const snapshotPath = path.join(directory, 'replacement-snapshot.json');
  const snapshotHeld = () => fs.existsSync(snapshotPath);
  const roots = { screens: path.join(root, 'screens'), images };
  let writes = 0;
  const atomic = (file, data) => {
    fs.mkdirSync(path.dirname(file), { recursive: true });
    const temporary = `${file}.${crypto.randomUUID()}.tmp`;
    const fd = fs.openSync(temporary, 'wx', 0o600);
    try { fs.writeFileSync(fd, data); fs.fsyncSync(fd); } finally { fs.closeSync(fd); }
    fs.renameSync(temporary, file);
    const parent = fs.openSync(path.dirname(file), 'r');
    try { fs.fsyncSync(parent); } finally { fs.closeSync(parent); }
  };
  const read = file => JSON.parse(fs.readFileSync(file, 'utf8'));
  const jobDir = id => { if (!idPattern.test(id)) throw Error('Invalid HMI merge operation.'); return path.join(directory, id); };
  const stagedDir = (id, kind) => kind === 'images' ? path.join(path.dirname(images), `.${path.basename(images)}.merge-${id}`) : path.join(jobDir(id), kind);
  const backupDir = (id, kind) => kind === 'images' ? path.join(path.dirname(images), `.${path.basename(images)}.before-${id}`) : path.join(jobDir(id), `backup-${kind}`);
  const stagedFile = (id, key) => { const [kind, ...parts] = key.split('/'); return path.join(stagedDir(id, kind), ...parts); };
  const active = () => {
    if (!fs.existsSync(activePath)) return null;
    const id = read(activePath).id;
    if (!idPattern.test(id)) throw Error('HMI merge recovery state is invalid.');
    return id;
  };
  const syncDir = directoryPath => { const fd = fs.openSync(directoryPath, 'r'); try { fs.fsyncSync(fd); } finally { fs.closeSync(fd); } };
  const rename = (source, target) => { fs.renameSync(source, target); syncDir(path.dirname(source)); if (path.dirname(source) !== path.dirname(target)) syncDir(path.dirname(target)); };
  const config = () => {
    const file = fs.existsSync(configPath) ? configPath : configExamplePath;
    return JSON.parse(stripJsonComments(fs.readFileSync(file, 'utf8')));
  };
  const checkedRoot = dir => {
    if (fs.existsSync(dir) && (!fs.lstatSync(dir).isDirectory() || fs.lstatSync(dir).isSymbolicLink())) throw Error('HMI storage contains a linked directory.');
  };
  const digestCache = new Map();
  const digestFile = file => {
    const stat = fs.statSync(file, { bigint: true });
    if (stat.size > BigInt(MAX_FILE)) throw Error(`File exceeds the 40 MB HMI synchronization limit: ${path.basename(file)}`);
    const identity = `${stat.dev}:${stat.ino}:${stat.size}:${stat.mtimeNs}:${stat.ctimeNs}`;
    if (digestCache.get(file)?.identity === identity) return digestCache.get(file).digest;
    const digest = hash(fs.readFileSync(file)); digestCache.set(file, { identity, digest }); return digest;
  };
  const inventory = () => {
    const files = {};
    const seen = new Set();
    for (const [kind, base] of Object.entries(roots)) {
      checkedRoot(base);
      const walk = (dir, prefix = '') => {
        if (!fs.existsSync(dir)) return;
        for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
          if (entry.name.startsWith('.')) continue;
          const rel = prefix + entry.name;
          if (!safePath(rel) || entry.isSymbolicLink()) throw Error('HMI storage has an unsupported or linked path.');
          const file = path.join(dir, entry.name);
          if (entry.isDirectory()) walk(file, rel + '/');
          else if (entry.isFile()) {
            if (kind === 'screens' && !/\.(screen|jsonc)$/i.test(rel)) throw Error(`Unsupported file in screen storage: ${rel}`);
            const size = fs.statSync(file).size;
            if (size > MAX_FILE) throw Error(`File exceeds the 40 MB HMI merge limit: ${rel}`);
            files[`${kind}/${rel}`] = digestFile(file); seen.add(file);
          } else throw Error('HMI storage contains an unsupported file.');
        }
      };
      walk(base);
    }
    for (const key of digestCache.keys()) if (!seen.has(key)) digestCache.delete(key);
    const manifest = { files, startup: String(config().hmi?.defaultScreen || '') };
    return { ...manifest, revision: revision(manifest) };
  };
  const validateManifest = manifest => {
    if (!manifest || !manifest.files || Array.isArray(manifest.files) || typeof manifest.files !== 'object' || typeof manifest.startup !== 'string') throw Error('Invalid HMI collection.');
    if (Object.keys(manifest.files).length > 20000) throw Error('Too many HMI files.');
    for (const [key, digest] of Object.entries(manifest.files)) {
      const [kind, ...parts] = key.split('/');
      if (!Object.hasOwn(roots, kind) || !safePath(parts.join('/')) || !digestPattern.test(digest) ||
        (kind === 'screens' && !/\.(screen|jsonc)$/i.test(key))) throw Error('Invalid HMI file selection.');
    }
    if (manifest.startup && !Object.keys(manifest.files).some(key => key.startsWith('screens/') &&
      key.slice(8).replace(/\.(screen|jsonc)$/i, '') === manifest.startup.replace(/\.(screen|jsonc)$/i, ''))) throw Error('Choose a startup screen included in the result.');
  };
  // A durable source lock keeps the collection stable across controller/HMI
  // restarts while a replacement copies it. Runtime reads remain available.
  const snapshotLock = body => {
    jobDir(body.id);
    if (active() || writes) throw Error('Wait for HMI saves or setup merging to finish.');
    const manifest = inventory();
    if (Buffer.byteLength(JSON.stringify(manifest)) > 512 * 1024) throw Error('HMI collection metadata exceeds the replacement limit.');
    validateManifest(manifest);
    if (snapshotHeld()) {
      const saved = read(snapshotPath);
      if (saved.id !== body.id) throw Error('Another replacement holds the HMI collection.');
      if (saved.manifest.revision !== manifest.revision) throw Error('The replacement source collection changed.');
      return saved.manifest;
    }
    atomic(snapshotPath, JSON.stringify({ id: body.id, manifest }));
    return manifest;
  };
  const snapshotRelease = body => {
    jobDir(body.id);
    if (!snapshotHeld()) return { ok: true };
    if (read(snapshotPath).id !== body.id) throw Error('Another replacement holds the HMI collection.');
    fs.rmSync(snapshotPath); syncDir(directory);
    return { ok: true };
  };
  const syncError = (message, code) => Object.assign(Error(message), { code });
  const statePath = path.join(root, '.redundancy-sync.json');
  const validateKey = key => {
    if (typeof key !== 'string') throw Error('Invalid HMI file path.');
    const [kind, ...parts] = key.split('/');
    if (!Object.hasOwn(roots, kind) || !safePath(parts.join('/')) || (kind === 'screens' && !/\.(screen|jsonc)$/i.test(key))) throw Error('Invalid HMI file path.');
    return { kind, parts };
  };
  const targetFile = key => {
    const { kind, parts } = validateKey(key);
    let file = roots[kind]; checkedRoot(file);
    for (const part of parts) {
      file = path.join(file, part);
      if (fs.existsSync(file) && fs.lstatSync(file).isSymbolicLink()) throw Error('Linked HMI paths cannot be synchronized.');
    }
    return file;
  };
  const localDigest = key => {
    const file = targetFile(key);
    if (!fs.existsSync(file)) return null;
    if (!fs.statSync(file).isFile()) throw Error('The HMI path is not a file.');
    return digestFile(file);
  };
  const saveState = state => atomic(statePath, JSON.stringify(state));
  const loadState = () => {
    const state = fs.existsSync(statePath) ? read(statePath) : { files: {}, startup_known: false, startup: '' };
    if (!state || !state.files || Array.isArray(state.files) || typeof state.files !== 'object' || typeof state.startup_known !== 'boolean' || typeof state.startup !== 'string') throw Error('HMI synchronization history is invalid.');
    for (const [key, digest] of Object.entries(state.files)) {
      validateKey(key);
      if (digest !== null && (typeof digest !== 'string' || !digestPattern.test(digest))) throw Error('HMI synchronization history is invalid.');
    }
    if (state.pending) {
      const pending = state.pending;
      const actual = pending.kind === 'startup' ? String(config().hmi?.defaultScreen || '') : localDigest(pending.path);
      if (actual === pending.desired) {
        if (pending.kind === 'startup') { state.startup_known = true; state.startup = pending.desired; }
        else state.files[pending.path] = pending.desired;
      }
      // If the mutation did not finish, keep the old baseline. If somebody edited
      // the file during recovery, the next comparison retains it as a conflict.
      delete state.pending; saveState(state);
    }
    return state;
  };
  const authorizeSync = async (body, allowActive = false) => {
    const epoch = body.epoch;
    if (!epoch || !['peer1', 'peer2'].includes(epoch.active_node) || !Number.isSafeInteger(epoch.revision) || epoch.revision <= 0) throw Error('Invalid HMI synchronization authority.');
    if (verifySyncAuthority) { if (await verifySyncAuthority(epoch, allowActive) !== true) throw Error('HMI synchronization authority is unavailable.'); }
    else {
      const token = fs.readFileSync(tokenPath, 'utf8').trim();
      const response = await fetch(`http://127.0.0.1:${syncAuthorityPort}/hmi-sync-authority`, {
        method: 'POST', headers: { 'Content-Type': 'application/json', 'X-OPCBridge-Redundancy-Token': token },
        body: JSON.stringify({ ...epoch, allow_active: allowActive }), signal: AbortSignal.timeout(3000)
      });
      if (!response.ok || !(await response.json()).ok) throw Error('HMI synchronization authority changed or quorum is unavailable.');
    }
    if (active() || writes || snapshotHeld()) throw syncError('Wait for HMI edits, merging or replacement restoration to finish before synchronizing.', 'hmi_busy');
  };
  const syncDecision = (known, baseline, local, desired, startup = false) => {
    if (local === desired) return 'match';
    if ((known && local === baseline) || (!known && (startup ? local === '' : local === null) && desired !== null)) return 'copy';
    return 'conflict';
  };
  const syncCatalog = () => {
    if (active() || writes || snapshotHeld()) throw syncError('Wait for saved HMI changes, merging or replacement restoration to finish.', 'hmi_busy');
    const state = loadState();
    return { ...inventory(), sync_base: { files: state.files, startup_known: state.startup_known, startup: state.startup } };
  };
  const syncFile = async body => {
    validateKey(body.path);
    for (const digest of [body.expected, body.digest]) if (digest !== null && (typeof digest !== 'string' || !digestPattern.test(digest))) throw Error('Invalid HMI synchronization revision.');
    let data;
    if (body.digest !== null) {
      if (typeof body.data !== 'string' || body.data.length > Math.ceil(MAX_FILE / 3) * 4) throw Error('HMI file exceeds the synchronization limit.');
      data = Buffer.from(body.data, 'base64');
      if (data.toString('base64') !== body.data || hash(data) !== body.digest) throw Error('HMI file content does not match its revision.');
    }
    await authorizeSync(body);
    const state = loadState(), actual = localDigest(body.path);
    if (actual !== body.expected) throw syncError('The standby HMI file changed during synchronization.', 'concurrent_edit');
    const decision = syncDecision(Object.hasOwn(state.files, body.path), state.files[body.path], actual, body.digest);
    if (decision === 'conflict') return { state: 'conflict' };
    if (body.digest === null && body.path.startsWith('screens/')) {
      const selected = String(config().hmi?.defaultScreen || '').replace(/\.(screen|jsonc)$/i, '');
      if (selected && body.path.slice(8).replace(/\.(screen|jsonc)$/i, '') === selected) return { state: 'conflict' };
    }
    if (decision === 'copy') {
      state.pending = { kind: 'file', path: body.path, desired: body.digest }; saveState(state);
      const file = targetFile(body.path);
      if (body.digest === null) { fs.unlinkSync(file); syncDir(path.dirname(file)); digestCache.delete(file); }
      else atomic(file, data);
    }
    if (state.files[body.path] !== body.digest || !Object.hasOwn(state.files, body.path) || state.pending) {
      state.files[body.path] = body.digest; delete state.pending; saveState(state);
    }
    return { state: 'synced' };
  };
  const syncStartup = async body => {
    if (typeof body.startup !== 'string' || typeof body.expected !== 'string') throw Error('Invalid startup screen selection.');
    await authorizeSync(body);
    const state = loadState(), next = config(), actual = String(next.hmi?.defaultScreen || '');
    if (actual !== body.expected) throw syncError('The standby startup screen changed during synchronization.', 'concurrent_edit');
    if (syncDecision(state.startup_known, state.startup, actual, body.startup, true) === 'conflict') return { state: 'conflict' };
    validateManifest({ files: inventory().files, startup: body.startup });
    if (actual !== body.startup) {
      state.pending = { kind: 'startup', desired: body.startup }; saveState(state);
      next.hmi = { ...next.hmi, defaultScreen: body.startup }; atomic(configPath, JSON.stringify(next, null, 2) + '\n');
    }
    if (!state.startup_known || state.startup !== body.startup || state.pending) {
      state.startup_known = true; state.startup = body.startup; delete state.pending; saveState(state);
    }
    return { state: 'synced' };
  };
  const syncImport = async body => {
    if (!body.files || Array.isArray(body.files) || typeof body.files !== 'object') throw Error('Invalid legacy synchronization history.');
    for (const [key, digest] of Object.entries(body.files)) { validateKey(key); if (typeof digest !== 'string' || !digestPattern.test(digest)) throw Error('Invalid legacy synchronization revision.'); }
    await authorizeSync(body, true);
    const state = loadState(); let changed = false;
    for (const [key, digest] of Object.entries(body.files)) if (!Object.hasOwn(state.files, key)) { state.files[key] = digest; changed = true; }
    if (changed) saveState(state);
    return { state: 'synced' };
  };
  const syncAck = async body => {
    await authorizeSync(body, true);
    const current = inventory();
    if (current.revision !== body.revision) throw syncError('The HMI collection changed before synchronization could be confirmed.', 'concurrent_edit');
    const state = loadState();
    let changed = !state.startup_known || state.startup !== current.startup;
    for (const key of new Set([...Object.keys(state.files), ...Object.keys(current.files)])) {
      const desired = current.files[key] ?? null;
      if (!Object.hasOwn(state.files, key) || state.files[key] !== desired) { state.files[key] = desired; changed = true; }
    }
    if (changed) { state.startup_known = true; state.startup = current.startup; saveState(state); }
    return { state: 'synced' };
  };
  const saveJob = (id, job) => atomic(path.join(jobDir(id), 'job.json'), JSON.stringify(job));
  const loadJob = id => read(path.join(jobDir(id), 'job.json'));
  const requireJob = id => { if (active() !== id) throw Error('This HMI merge is not active.'); return loadJob(id); };
  const prepare = async body => {
    const id = body.id; jobDir(id); validateManifest(body.manifest);
    if (snapshotHeld()) throw Error('The HMI collection is reserved for replacement restoration.');
    const existing = active();
    if (existing && existing !== id) throw Error('Finish or cancel the pending HMI merge first.');
    if (existing) {
      const job = loadJob(id);
      if (job.expected !== body.expected || revision(job.manifest) !== revision(body.manifest)) throw Error('This operation belongs to a different selection.');
      return { revision: revision(job.manifest), phase: job.phase };
    }
    if (fs.existsSync(jobDir(id))) throw Error('This HMI merge operation has already finished. Reopen setup.');
    fs.mkdirSync(directory, { recursive: true });
    atomic(activePath, JSON.stringify({ id }));
    try {
      // Existing editor requests finish before the base revision is checked.
      const deadline = Date.now() + 10000;
      while (writes && Date.now() < deadline) await new Promise(resolve => setTimeout(resolve, 25));
      if (writes) throw Error('Wait for HMI saves to finish and try again.');
      if (inventory().revision !== body.expected) throw Error('HMI files changed after preview. Reopen setup.');
      fs.mkdirSync(jobDir(id), { recursive: true }); syncDir(directory);
      for (const kind of Object.keys(roots)) { fs.mkdirSync(stagedDir(id, kind), { recursive: true }); syncDir(path.dirname(stagedDir(id, kind))); }
      saveJob(id, { expected: body.expected, manifest: body.manifest, phase: 'staging' });
    } catch (error) { fs.rmSync(activePath, { force: true }); throw error; }
    return { revision: revision(body.manifest), phase: 'staging' };
  };
  const stage = body => {
    const job = requireJob(body.id);
    if (job.phase !== 'staging' || job.manifest.files[body.path] !== body.digest) throw Error('File is not part of this HMI merge.');
    if (typeof body.data !== 'string' || body.data.length > Math.ceil(MAX_FILE / 3) * 4) throw Error('HMI file exceeds the merge limit.');
    const data = Buffer.from(body.data, 'base64');
    if (data.toString('base64') !== body.data || hash(data) !== body.digest) throw Error('HMI file content does not match its revision.');
    // The manifest is validated at prepare; never allow caller paths outside it.
    atomic(stagedFile(body.id, body.path), data);
    return { ok: true };
  };
  const seal = id => {
    const job = requireJob(id);
    if (job.phase !== 'staging') return { phase: job.phase };
    for (const [key, digest] of Object.entries(job.manifest.files)) if (hash(fs.readFileSync(stagedFile(id, key))) !== digest) throw Error('A staged HMI file is missing or changed.');
    if (inventory().revision !== job.expected) throw Error('HMI files changed during preparation. Reopen setup.');
    job.phase = 'prepared'; saveJob(id, job); return { phase: job.phase };
  };
  const install = id => {
    const job = active() === id ? requireJob(id) : loadJob(id), dir = jobDir(id);
    if (['verified', 'complete'].includes(job.phase)) {
      if (inventory().revision !== revision(job.manifest)) throw Error('The completed HMI collection has changed. Reopen setup.');
      return { phase: 'applied', revision: revision(job.manifest) };
    }
    if (active() !== id) throw Error('This HMI merge is not active.');
    if (!['prepared', 'installing', 'applied'].includes(job.phase)) throw Error('HMI collection has not been prepared.');
    if (job.phase === 'prepared') {
      if (inventory().revision !== job.expected) throw Error('HMI files changed before apply.');
      atomic(path.join(dir, 'config-before.json'), JSON.stringify(config()));
      job.phase = 'installing'; saveJob(id, job);
    }
    if (job.phase === 'installing') {
      for (const [kind, target] of Object.entries(roots)) {
        checkedRoot(target);
        const staged = stagedDir(id, kind), backup = backupDir(id, kind);
        // Each rename can be resumed after a restart. Never remove the originals.
        if (fs.existsSync(staged)) {
          if (fs.existsSync(target)) {
            if (fs.existsSync(backup)) throw Error('HMI storage changed during recovery. Original files were retained.');
            rename(target, backup);
          }
          rename(staged, target);
          const parent = fs.openSync(path.dirname(target), 'r');
          try { fs.fsyncSync(parent); } finally { fs.closeSync(parent); }
        }
      }
      const next = config(); next.hmi = { ...next.hmi, defaultScreen: job.manifest.startup };
      atomic(configPath, JSON.stringify(next, null, 2) + '\n');
      if (inventory().revision !== revision(job.manifest)) throw Error('Applied HMI collection did not verify. Retry to finish applying.');
      job.phase = 'applied'; saveJob(id, job);
    }
    return { phase: job.phase, revision: revision(job.manifest) };
  };
  const finish = (id, cancel) => {
    if (cancel && active() === id && !fs.existsSync(path.join(jobDir(id), 'job.json'))) { fs.rmSync(activePath); syncDir(directory); return { ok: true }; }
    if (!active()) {
      const exists = fs.existsSync(path.join(jobDir(id), 'job.json'));
      if (cancel && (!exists || loadJob(id).phase === 'cancelled')) {
        if (Object.keys(roots).some(kind => fs.existsSync(backupDir(id, kind)))) throw Error('Recovery copies must be retained.');
        for (const kind of Object.keys(roots)) fs.rmSync(stagedDir(id, kind), { recursive: true, force: true });
        fs.rmSync(jobDir(id), { recursive: true, force: true }); return { ok: true };
      }
      if (!cancel && exists && loadJob(id).phase === 'complete') return { ok: true };
    }
    const job = requireJob(id);
    if (cancel && ['installing', 'applied', 'verified', 'complete'].includes(job.phase)) throw Error('An HMI merge being applied must finish.');
    if (!cancel && ['verified', 'complete'].includes(job.phase)) return { ok: true };
    if (!cancel && job.phase !== 'applied') throw Error('HMI merge has not finished.');
    job.phase = cancel ? 'cancelled' : 'verified'; saveJob(id, job);
    if (cancel) {
      fs.rmSync(activePath); syncDir(directory);
      for (const kind of Object.keys(roots)) fs.rmSync(stagedDir(id, kind), { recursive: true, force: true });
      fs.rmSync(jobDir(id), { recursive: true, force: true });
    }
    return { ok: true };
  };
  const release = id => {
    jobDir(id);
    if (!active()) return { ok: true };
    const job = requireJob(id);
    if (!['verified', 'complete'].includes(job.phase)) throw Error('HMI merge has not been verified on this server.');
    saveState({ files: { ...job.manifest.files }, startup_known: true, startup: job.manifest.startup });
    job.phase = 'complete'; saveJob(id, job);
    fs.rmSync(activePath); syncDir(directory); return { ok: true };
  };
  const router = express.Router();
  router.use((req, res, next) => {
    const remote = String(req.socket.remoteAddress || '').replace(/^::ffff:/, '');
    let token = ''; try { token = fs.readFileSync(tokenPath, 'utf8').trim(); } catch {}
    const supplied = String(req.headers['x-opcbridge-redundancy-token'] || '');
    if (!['127.0.0.1', '::1'].includes(remote) || !token || Buffer.byteLength(token) !== Buffer.byteLength(supplied) ||
      !crypto.timingSafeEqual(Buffer.from(token), Buffer.from(supplied))) return res.status(403).json({ error: 'Local redundancy authorization required.' });
    next();
  });
  router.use(express.json({ limit: '56mb' }));
  router.get('/sync-catalog', (_req, res) => { try { res.json(syncCatalog()); } catch (error) { res.status(409).json({ error: error.message, code: error.code }); } });
  router.get('/catalog', (_req, res) => { try { res.json(inventory()); } catch (error) { res.status(409).json({ error: error.message, code: error.code }); } });
  router.get('/file', (req, res) => {
    try {
      if (writes) throw syncError('Wait for the HMI save to finish.', 'hmi_busy');
      const key = req.query.path;
      if (typeof key !== 'string') throw Error('Invalid HMI file path.');
      const [kind, ...parts] = key.split('/');
      if (!Object.hasOwn(roots, kind) || !safePath(parts.join('/')) || !digestPattern.test(req.query.digest)) throw Error('Invalid HMI file path.');
      let file = roots[kind]; checkedRoot(file);
      for (const part of parts) {
        file = path.join(file, part);
        if (fs.lstatSync(file).isSymbolicLink()) throw Error('Linked HMI files cannot be copied.');
      }
      const stat = fs.statSync(file);
      if (!stat.isFile() || stat.size > MAX_FILE) throw Error('HMI file exceeds the merge limit.');
      const data = fs.readFileSync(file);
      if (hash(data) !== req.query.digest) throw syncError('Source HMI file changed.', 'source_changed');
      res.json({ data: data.toString('base64'), digest: req.query.digest });
    } catch (error) { res.status(409).json({ error: error.message, code: error.code === 'ENOENT' ? 'source_changed' : error.code }); }
  });
  let queue = Promise.resolve();
  router.post('/:action', (req, res) => {
    const run = async () => {
      try {
        let result;
        switch (req.params.action) {
          case 'snapshot-lock': result = snapshotLock(req.body); break;
          case 'snapshot-release': result = snapshotRelease(req.body); break;
          case 'sync-file': result = await syncFile(req.body); break;
          case 'sync-startup': result = await syncStartup(req.body); break;
          case 'sync-ack': result = await syncAck(req.body); break;
          case 'sync-import': result = await syncImport(req.body); break;
          case 'prepare': result = await prepare(req.body); break;
          case 'stage': result = stage(req.body); break;
          case 'seal': result = seal(req.body.id); break;
          case 'install': result = install(req.body.id); break;
          case 'finish': result = finish(req.body.id, false); break;
          case 'release': result = release(req.body.id); break;
          case 'cancel': result = finish(req.body.id, true); break;
          default: return res.status(404).json({ error: 'Unknown HMI merge action.' });
        }
        res.json({ ok: true, ...result });
      } catch (error) { res.status(409).json({ error: error.message, code: error.code }); }
    };
    queue = queue.then(run, run);
  });
  const guard = (req, res, next) => {
    if (!['POST', 'PUT', 'PATCH', 'DELETE'].includes(req.method) || !/^\/api\/(screens(?:\/|$)|img-files(?:\/|$)|svg-files(?:\/|$)|images?(?:\/|$)|config$)/.test(req.path)) return next();
    if (active()) return res.status(409).json({ error: 'HMI setup merge is in progress. Finish or cancel it in SCADA before editing.' });
    if (snapshotHeld()) return res.status(409).json({ error: 'Screen edits are paused while the replacement is restored.' });
    writes++;
    let released = false;
    const release = () => { if (!released) { released = true; writes--; } };
    const end = res.end;
    res.end = function (...args) { release(); return end.apply(this, args); };
    res.once('finish', release); next();
  };
  return { router, guard, inventory, prepare, stage, seal, install, finish, release, snapshotLock, snapshotRelease, syncCatalog, syncFile, syncStartup, syncAck, syncImport };
}
module.exports = { createHmiMerge, revision };
