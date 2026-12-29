const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');
const source = fs.readFileSync(require('node:path').join(__dirname, '../server/app.js'), 'utf8');

test('HMI blocks direct screen and resource mutations but permits viewing, reads and runtime writes', () => {
  let middleware; let allowed = false; let next = 0; const rejected = [];
  const start = source.indexOf('  app.use((req, res, next) => {', source.indexOf('app.use(hmiMerge.guard)'));
  const end = source.indexOf('  app.use(express.json', start);
  vm.runInNewContext(source.slice(start, end), { app: { use: fn => { middleware = fn; } },
    editAccess: () => ({ allowed }), editError: () => ({ code: 'shared_address_required' }) });
  const res = { status: status => ({ json: error => rejected.push({ status, error }) }) };
  for (const [method, path] of [['PUT', '/api/screens/file'], ['DELETE', '/api/screens/file'], ['POST', '/api/screens/rename'], ['POST', '/api/img-files/upload'], ['DELETE', '/api/img-files/test.png'], ['PUT', '/api/svg-files/test.svg']]) middleware({ method, path }, res, () => next++);
  assert.equal(rejected.length, 6); assert.equal(next, 0);
  for (const [method, path] of [['GET', '/api/screens/file'], ['GET', '/api/img-files'], ['POST', '/api/opc/write'], ['POST', '/api/opc/tags/query']]) middleware({ method, path }, res, () => next++);
  assert.equal(next, 4);
  allowed = true;
  middleware({ method: 'PUT', path: '/api/screens/file' }, res, () => next++);
  assert.equal(next, 5);
});
