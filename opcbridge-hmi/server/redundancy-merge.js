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
function createHmiMerge({ root, images, configPath, configExamplePath, tokenPath = '/run/opcbridge-enrollment/accounts-token' }) {
  const directory = path.join(root, '.redundancy-merge');
  const activePath = path.join(directory, 'active.json');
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
  const inventory = () => {
    const files = {};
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
            files[`${kind}/${rel}`] = hash(fs.readFileSync(file));
          } else throw Error('HMI storage contains an unsupported file.');
        }
      };
      walk(base);
    }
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
  const saveJob = (id, job) => atomic(path.join(jobDir(id), 'job.json'), JSON.stringify(job));
  const loadJob = id => read(path.join(jobDir(id), 'job.json'));
  const requireJob = id => { if (active() !== id) throw Error('This HMI merge is not active.'); return loadJob(id); };
  const prepare = async body => {
    const id = body.id; jobDir(id); validateManifest(body.manifest);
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
  router.get('/catalog', (_req, res) => { try { res.json(inventory()); } catch (error) { res.status(409).json({ error: error.message }); } });
  router.get('/file', (req, res) => {
    try {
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
      if (hash(data) !== req.query.digest) throw Error('Source HMI file changed.');
      res.json({ data: data.toString('base64'), digest: req.query.digest });
    } catch (error) { res.status(409).json({ error: error.message }); }
  });
  let queue = Promise.resolve();
  router.post('/:action', (req, res) => {
    const run = async () => {
      try {
        let result;
        switch (req.params.action) {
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
      } catch (error) { res.status(409).json({ error: error.message }); }
    };
    queue = queue.then(run, run);
  });
  const guard = (req, res, next) => {
    if (!['POST', 'PUT', 'PATCH', 'DELETE'].includes(req.method) || !/^\/api\/(screens(?:\/|$)|img-files(?:\/|$)|svg-files(?:\/|$)|images?(?:\/|$)|config$)/.test(req.path)) return next();
    if (active()) return res.status(409).json({ error: 'HMI setup merge is in progress. Finish or cancel it in SCADA before editing.' });
    writes++;
    let released = false;
    const release = () => { if (!released) { released = true; writes--; } };
    res.once('finish', release); res.once('close', release); next();
  };
  return { router, guard, inventory, prepare, stage, seal, install, finish, release };
}
module.exports = { createHmiMerge, revision };
