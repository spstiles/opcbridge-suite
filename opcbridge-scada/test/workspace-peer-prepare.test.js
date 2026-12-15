const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const vm = require('node:vm');

test('paired validation requires a matching candidate from both peers', async () => {
  const source = fs.readFileSync(`${__dirname}/../server.js`, 'utf8');
  const start = source.indexOf("  if (['/api/redundancy/workspace-apply'");
  const end = source.indexOf("  if (url.pathname === '/api/redundancy/workspace-preview'", start);
  const requests = [];
  const responses = [];
  const revision = 'a'.repeat(64);
  let peer2 = { ok: true, status: 200, json: { candidate_revision: revision } };
  const payload = {
    expected_revisions: { peer1: '1'.repeat(64), peer2: '2'.repeat(64) },
    cluster_identity: 'test', writes: {}, deletions: []
  };
  const ctx = vm.createContext({
    cfg: {}, url: { pathname: '/api/redundancy/workspace-prepare' },
    fetchOpcbridgeAuthStatus: async () => ({}), authStatusHasPerm: () => true,
    readBody: async () => Buffer.from(JSON.stringify(payload)),
    remoteUserDirectoryJson: async (_target, method, path, body) => {
      assert.equal(method, 'POST');
      assert.equal(path, '/workspace-prepare');
      assert.equal(body.expected_revision, payload.expected_revisions[body.target_peer]);
      requests.push(body.target_peer);
      return body.target_peer === 'peer2' ? peer2 : { ok: true, status: 200, json: { candidate_revision: revision } };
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
});
