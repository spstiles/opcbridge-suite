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
  let control_features = {flow: false, automation: false};
  const scopeFile = '/etc/opcbridge/control-redundancy.json';
  if (enabled && exists(scopeFile)) {
    try {
      const value = JSON.parse(read(scopeFile));
      if (typeof value.flow !== 'boolean' || typeof value.automation !== 'boolean') throw Error('Invalid feature setup state');
      control_features = {flow: value.flow, automation: value.automation};
    } catch { control_features = {flow: true, automation: true}; }
  }
  const address = String(req.socket?.localAddress || '').replace(/^::ffff:/, '');
  return { enabled, control_features, shared_address: shared, via_shared_address: Boolean(enabled && shared && address === shared), allowed: !enabled || Boolean(shared && address === shared) };
}
function editError(access) {
  return { ok: false, code: 'shared_address_required', shared_address: access.shared_address,
    error: access.shared_address ? `Edit the redundant configuration through the shared IP ${access.shared_address}.` : 'The shared IP could not be determined. Redundant configuration editing is unavailable.' };
}
module.exports = { editAccess, editError };

// The shared address represents the pair, not the currently active computer.
const sharedTabs = Object.freeze(['overview', 'configure', 'workspace', 'users', 'flow', 'logic']);
function isSharedAccess(access) { return Boolean(access?.enabled && access?.allowed && access?.shared_address); }
function controlFeatureRedundant(access, component) { return Boolean(access?.enabled && access?.control_features?.[component]); }
function localFeatureError() {
  return { ok: false, code: 'direct_address_required',
    error: 'This feature belongs to an individual server. Open that computer’s direct SCADA address to use it.' };
}
function sharedApiAllowed(pathname) {
  if (pathname.startsWith('/api/opcbridge/')) return sharedCoreAllowed(pathname.slice('/api/opcbridge'.length));
  if (/^\/reports(?:\/|$)/.test(pathname)) return false;
  if (/^\/api\/(?:alarms|logger|reporter|historian|reports|data-entry|logs|hmi-audit|backups|project)(?:\/|$)/.test(pathname)) return false;
  if (/^\/api\/scada(?:\/|$)/.test(pathname)) return false;
  return true;
}
function sharedCoreAllowed(pathname) {
  return /^\/(?:auth(?:\/|$)|health$|metrics$|info$|metadata$|tags(?:\/|$)|write$|polling\/demand(?:\/|$)|workspace(?:\/|$)|reload(?:\/|$)|config\/(?:files$|file$|delete$|tags(?:\/|$)|connections(?:\/|$)|opcua\/browse$))/.test(pathname);
}
function sharedConfigFileAllowed(value) {
  const normalized = require('path').posix.normalize(String(value || '').replace(/\\/g, '/'));
  return !/[\x00-\x1f]/.test(normalized) && /^(?:connections|tags)\/.+/.test(normalized);
}
Object.assign(module.exports, { sharedTabs, isSharedAccess, localFeatureError, sharedApiAllowed, sharedCoreAllowed, sharedConfigFileAllowed, controlFeatureRedundant });
