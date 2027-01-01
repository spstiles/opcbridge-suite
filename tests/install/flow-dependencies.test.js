const { test } = require('node:test');
const assert = require('node:assert/strict');
const { spawnSync } = require('node:child_process');
const fs = require('node:fs');
const path = require('node:path');
const source = fs.readFileSync(path.join(__dirname, '../../install.sh'), 'utf8');
const functions = source.slice(source.indexOf('install_deps() {'), source.indexOf('\nprompt() {')) + '\n' +
 source.slice(source.indexOf('maybe_prompt_install_deps() {'), source.indexOf('\ngen_token() {'));
function run(command) {
 const result = spawnSync('bash', [], {encoding:'utf8', input:`set -euo pipefail
COMPONENTS=(flow)
BUILD=1 INSTALL_DEPS=0 ASSUME_YES=1 WITH_ODBC=0 ODBC_DRIVER='' WITH_PJSIP=0 WITH_NODE_DEPS=0
HEADERS_PRESENT=0
have_cmd() { return 0; }
is_debian_like() { return 0; }
pkg-config() { [[ "$HEADERS_PRESENT" == 1 ]]; }
apt_install() { printf 'PACKAGE %s\\n' "$@"; }
${functions}
${command}
`});
 assert.equal(result.status, 0, result.stderr);
 return result.stdout;
}
test('Flow-only dependency installation includes libcurl development headers',()=>{
 const output=run('install_deps');
 assert.match(output,/PACKAGE libcurl4-openssl-dev/);
 assert.doesNotMatch(output,/PACKAGE unixodbc/);
});
test('a build detects missing curl headers and enables the normal dependency step',()=>{
 assert.match(run('maybe_prompt_install_deps; echo "DEPS=$INSTALL_DEPS"'),/DEPS=1/);
});
test('available curl headers and no-build installs avoid unnecessary dependency prompts',()=>{
 assert.match(run('HEADERS_PRESENT=1; maybe_prompt_install_deps; echo "DEPS=$INSTALL_DEPS"'),/DEPS=0/);
 assert.match(run('BUILD=0; maybe_prompt_install_deps; echo "DEPS=$INSTALL_DEPS"'),/DEPS=0/);
});
