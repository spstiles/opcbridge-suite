const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

test('paired validation requires a matching candidate from both peers', async () => {
  const source = fs.readFileSync(`${__dirname}/../server.js`, 'utf8');
  const start = source.indexOf("  if ((req.method === 'POST' && ['/api/redundancy/workspace-apply'");
  const end = source.indexOf("  if (url.pathname === '/api/redundancy/workspace-preview'", start);
  const requests = [];
  const responses = [];
  const revision = 'a'.repeat(64);
  let peer2 = { ok: true, status: 200, json: { candidate_revision: revision } };
  let recorded;
  let complete = false;
  let authorityAvailable = true;
  const payload = {
    expected_revisions: { peer1: '1'.repeat(64), peer2: '2'.repeat(64) },
    cluster_identity: 'test', operation_id: '00000000-0000-0000-0000-000000000001', writes: {}, deletions: []
  };
  const ctx = vm.createContext({
    cfg: {}, url: { pathname: '/api/redundancy/workspace-prepare' },
    fetchOpcbridgeAuthStatus: async () => ({}), authStatusHasPerm: () => true,
    readBody: async () => Buffer.from(JSON.stringify(payload)),
    remoteUserDirectoryJson: async (_target, method, path, body) => {
      if (path === '/workspace-authority' && method === 'GET') {
        requests.push('authority');
        if (!authorityAvailable) return { ok: false, status: 404, json: null };
        return { ok: true, status: 200, json: { cluster_identity: 'test', revision: 12 } };
      }
      if (path === '/workspace-plan' && method === 'POST') {
        requests.push('record');
        recorded = body;
        return { ok: true, status: 200, json: { ok: true, plan: body } };
      }
      if (path === '/workspace-commit') {
        requests.push('commit');
        return { ok: true, status: 200, json: { plan: { ...recorded, phase: 'committed' } } };
      }
      if (path === '/workspace-install') {
        requests.push(`install ${body.target_peer}`);
        return { ok: true, status: 202, json: { message: 'Reloading' } };
      }
      if (path === '/workspace-complete') {
        requests.push('complete');
        return complete
          ? { ok: true, status: 200, json: { plan: { ...recorded, phase: 'applied' } } }
          : { ok: true, status: 202, json: { pending: true } };
      }
      assert.equal(method, 'POST');
      assert.equal(path, '/workspace-prepare');
      assert.equal(body.expected_revision, payload.expected_revisions[body.target_peer]);
      requests.push(body.target_peer);
      return body.target_peer === 'peer2' ? peer2 : { ok: true, status: 200, json: {
        candidate_revision: revision, prepared_operation: body.operation_id
      } };
    },
    sendJson: (_res, status, data) => responses.push({ status, data })
  });
  const handler = vm.runInContext(`(async (req, res) => { ${source.slice(start, end)} })`, ctx);
  const req = { method: 'POST', headers: {
    'content-type': 'application/json', cookie: 'OPCBRIDGE_ADMIN_TOKEN=r1-' + 'b'.repeat(64)
  } };
  await handler(req, {});
  assert.deepEqual(requests, ['peer1', 'peer2']);
  assert.equal(responses.at(-1).status, 200);
  assert.equal(responses.at(-1).data.candidate_revision, revision);

  peer2 = { ok: true, status: 200, json: { candidate_revision: 'c'.repeat(64) } };
  await handler(req, {});
  assert.equal(responses.at(-1).status, 409);
  assert.match(responses.at(-1).data.error, /different Workspace/);

  peer2 = { ok: false, status: 409, json: { error: 'Peer is stale.' } };
  await handler(req, {});
  assert.equal(responses.at(-1).status, 409);
  assert.equal(responses.at(-1).data.peer, 'peer2');
  assert.equal(responses.at(-1).data.error, 'Peer is stale.');

  ctx.url.pathname = '/api/redundancy/workspace-plan';
  requests.length = 0;
  await handler(req, {});
  assert.deepEqual(requests, ['authority', 'peer1', 'peer2']);
  assert.equal(recorded, undefined);

  requests.length = 0;
  peer2 = { ok: true, status: 200, json: { candidate_revision: revision } };
  await handler(req, {});
  assert.deepEqual(requests, ['authority', 'peer1', 'peer2']);
  assert.equal(recorded, undefined);
  assert.equal(responses.at(-1).status, 502);

  peer2.json.prepared_operation = payload.operation_id;
  requests.length = 0;
  await handler(req, {});
  assert.deepEqual(requests, ['authority', 'peer1', 'peer2', 'record']);
  assert.equal(recorded.authority_revision, 12);
  assert.equal(recorded.candidate_revision, revision);
  assert.equal(recorded.writes, undefined);

  ctx.url.pathname = '/api/redundancy/workspace-save-apply';
  requests.length = 0;
  await handler(req, {});
  assert.deepEqual(requests, ['authority', 'peer1', 'peer2', 'record', 'commit', 'install peer1', 'install peer2', 'complete']);
  assert.equal(responses.at(-1).status, 202);
  assert.equal(responses.at(-1).data.pending, true);
  payload.resume = true;
  complete = true;
  requests.length = 0;
  await handler(req, {});
  assert.deepEqual(requests, ['commit', 'install peer1', 'install peer2', 'complete']);
  assert.equal(responses.at(-1).data.plan.phase, 'applied');

  payload.resume = false;
  authorityAvailable = false;
  requests.length = 0;
  await handler(req, {});
  assert.deepEqual(requests, ['authority']);
  assert.equal(responses.at(-1).status, 404);
  assert.match(responses.at(-1).data.error, /verify the active Workspace peer.*sync agent/);
});
