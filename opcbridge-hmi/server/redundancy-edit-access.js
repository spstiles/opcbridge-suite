const fs = require('fs');

// Use the accepted socket address, never Host or forwarded headers, to identify
// shared-IP access. Keep enforcing the policy while the role service is offline.
function editAccess(req, { read = file => fs.readFileSync(file, 'utf8'), exists = fs.existsSync } = {}) {
  let shared = '';
  let enabled = exists('/etc/opcbridge-quorum/role.env');
  try {
    const status = JSON.parse(read('/run/opcbridge-redundancy-role/status.json'));
    shared = String(status.shared_address || '');
    enabled ||= Boolean(shared);
  } catch {}
  if (!shared && enabled) {
    try { shared = read('/etc/opcbridge-quorum/role.env').match(/^OPCBRIDGE_SHARED_IP=["']?([^\s"']+)/m)?.[1] || ''; } catch {}
  }
  const address = String(req.socket?.localAddress || '').replace(/^::ffff:/, '');
  return { enabled, shared_address: shared, allowed: !enabled || Boolean(shared && address === shared) };
}
function editError(access) {
  return { ok: false, code: 'shared_address_required', shared_address: access.shared_address,
    error: access.shared_address ? `Edit the redundant configuration through the shared IP ${access.shared_address}.` : 'The shared IP could not be determined. Redundant configuration editing is unavailable.' };
}
module.exports = { editAccess, editError };
