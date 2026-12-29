const { test } = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { spawnSync } = require('node:child_process');
const installer = fs.readFileSync(path.join(__dirname, '../../install.sh'), 'utf8');
for (const method of ['rsync', 'tar']) test(`HMI ${method} update retains merge recovery data and an intentionally absent image directory`, t => {
  if (spawnSync(method, ['--version']).error) return t.skip(`${method} unavailable`);
  const temporary = fs.mkdtempSync(path.join(os.tmpdir(), 'hmi-merge-install-'));
  t.after(() => fs.rmSync(temporary, { recursive: true, force: true }));
  const source = path.join(temporary, 'source'), target = path.join(temporary, 'target');
  fs.mkdirSync(path.join(source, 'opcbridge-hmi/public/img'), { recursive: true });
  fs.writeFileSync(path.join(source, 'opcbridge-hmi/public/img/builtin.svg'), 'new default');
  fs.mkdirSync(path.join(target, 'hmi/public/.img.merge-operation'), { recursive: true });
  fs.mkdirSync(path.join(target, 'hmi/public/.img.before-operation'), { recursive: true });
  fs.writeFileSync(path.join(target, 'hmi/public/.img.merge-operation/staged.svg'), 'staged');
  fs.writeFileSync(path.join(target, 'hmi/public/.img.before-operation/original.svg'), 'original');
  fs.writeFileSync(path.join(source, 'opcbridge-hmi/.redundancy-sync.json'), 'source history must not be installed');
  fs.writeFileSync(path.join(target, 'hmi/.redundancy-sync.json'), 'local deletion history');
  const start = installer.indexOf('  # Preserve a prepared image collection');
  const middle = installer.indexOf('  if have_cmd rsync; then', start);
  const setup = installer.slice(start, middle);
  let copy;
  if (method === 'rsync') copy = installer.slice(middle + '  if have_cmd rsync; then'.length, installer.indexOf('  elif have_cmd tar; then', middle));
  else {
    const branch = installer.indexOf('  elif have_cmd tar; then', middle);
    copy = installer.slice(installer.indexOf('    (', branch), installer.indexOf('\n  else', branch));
  }
  const result = spawnSync('bash', ['-c', `set -e\nrun_copy() {\n${setup}\n${copy}\n}\nrun_copy`], {
    env: { ...process.env, PREFIX: target, ROOT_DIR: source }, encoding: 'utf8'
  });
  assert.equal(result.status, 0, result.stderr);
  assert.equal(fs.readFileSync(path.join(target, 'hmi/public/.img.merge-operation/staged.svg'), 'utf8'), 'staged');
  assert.equal(fs.readFileSync(path.join(target, 'hmi/public/.img.before-operation/original.svg'), 'utf8'), 'original');
  assert.equal(fs.existsSync(path.join(target, 'hmi/public/img')), false);
  assert.equal(fs.readFileSync(path.join(target, 'hmi/.redundancy-sync.json'), 'utf8'), 'local deletion history');
});
