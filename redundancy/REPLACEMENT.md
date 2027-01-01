# Failed-server replacement implementation

This is implementation tracking for work in progress, not an available recovery
procedure. The existing setup wizard must not be used to reenroll the surviving
cluster, and no Replace server execution button is enabled yet.

## Agreed operator workflow

Start from the surviving server's Redundancy card. Select the failed server,
provide the fresh installation's address and pairing code, review the source and
destination, and confirm. Support either reuse of the old address or a new address.
Discover the replacement hostname instead of requiring a peer identifier.

The survivor supplies the shared user accounts, applied Workspace, HMI screens,
images and startup selection. Reports and other deliberately standalone services
need their own restoration. The replacement must remain unable to poll, write or
own the shared IP until enrollment, synchronization and readiness are confirmed.
The survivor and witness must have quorum. A healthy current standby must not be
silently replaced. The old server must not be able to return as a participating
member after replacement.

## Implemented prerequisite: recoverable signing authority

Initial enrollment previously retained the CA private key only on the server
that created the cluster. Losing that server would leave the survivor unable to
issue a new member certificate. The new enrollment protocol gives both OPCBridge
servers a protected recovery authority record. It includes the current CA
certificate, its private signing key and the original three public member
certificates. The witness does not receive this private signing material.

The record is stored in `/etc/opcbridge-quorum/recovery/authority.json`, owned by
the native service user (root in an installed system), with directory mode 0700
and file mode 0600. It is separate from the group-readable operational quorum
credentials. CA/key matching, member identity, certificate signatures and storage
protections are validated. Status exposes only `recovery_ready`, never the key.
The protected public fingerprint registry is
`/etc/opcbridge-quorum/peer-identities.json`. Peer-service incoming and outgoing
TLS checks, plus quorum member health probes, enforce it once it is installed.
A CA-valid certificate with a retired fingerprint will therefore be rejected
when the replacement transaction updates that member identity. Older
installations retain their existing CA/name checks until this update installs
the registry. A corrupt installed registry fails closed.

Expired member certificates are retained so replacement can identify/revoke their
serials; retaining them does not authorize an expired certificate for TLS use.

For an existing installation, the original server can import its retained
`enrollment/cluster` signing material. A server without a recovery copy requests
it from the other server over the existing certificate-authenticated peer channel.
Browser-facing and bootstrap-token endpoints cannot export it. Peer-service
recovery requests use the privileged local enrollment socket behind that channel;
there is no unauthenticated loopback HTTP recovery export.

Both servers must receive this prerequisite update and synchronize while the
original signing material is still available. If that original server has already
been lost and no protected recovery copy or backup exists, this update cannot
reconstruct the missing private key. Replacement must report that limitation
rather than generate a different CA and pretend the old cluster still trusts it.

## Implemented: preview and preparation coordinator

The native coordinator provides preview, preparation, status and cancellation.
It is connected to the privileged local enrollment socket and the permission-
checked SCADA API. There is still no replacement execution button in the UI.
These operations do not remove a member, enroll the replacement, restart services,
overwrite live configuration or transfer active authority.

Preview requires a fresh confirmed local active role, live quorum and witness,
recoverable signing credentials, an unavailable other member, and a fresh
replacement reached with its pinned pairing code. It discovers the hostname and
checks that the replacement owns its address on a subnet usable by the survivor,
witness and shared IP. Both old-address reuse and a new address are accepted.
The current three-member quorum configuration must match the enrolled identities.

The preview captures the role revision, member IDs and membership digest, target
identity, source applied Workspace revision, saved Workspace catalog hash and
HMI collection revision. Confirmation rechecks those values and rejects changed
or expired previews. The source snapshot is provided by the running peer service,
so it uses that service's configured core and HMI ports.

Each preview's pairing code is retained only in its own protected local operation
file under `/etc/opcbridge-quorum/enrollment/replacement/`. The public proposal
contains its certificate fingerprint, not the pairing token. Previews expire
after five minutes; expired uncommitted preview files are cleaned up on subsequent
preview requests. Per-operation files keep one browser tab from overwriting the
credentials needed by another tab's prepared operation.

Preparation records phase `prepared` in quorum with comparisons against the
active-role, replacement, Workspace, HMI merge and handoff revisions. Workspace
transactions, HMI collection merges and planned switches also check the
replacement revision, preventing concurrent coordinated changes from slipping
between validation and reservation. This is not yet a lock on individual HMI
editor saves; the execution stage must validate/lock the actual transfer snapshot.

Status survives a process restart. Repeated preparation is idempotent. An
uncommitted operation can be cancelled by the current active server even after a
role-service restart changes its revision. Cancellation records phase `cancelled`
and removes the operation's private pairing file; repeated cancellation retries
that cleanup. No cancellation is admitted once a future execution stage advances
beyond preparation.

SCADA exposes `POST /api/redundancy/replacement/preview`, `/prepare`, `/cancel`,
and `GET /api/redundancy/replacement/status`. Mutating requests must reach the
shared address. All actions require server, user-account, Workspace and HMI
management permissions. These are internal integration endpoints, not a
command-line workflow for operators.

## Implemented: native retirement, guarded enrollment and HMI restoration

The SCADA workflow is available under **Configure Server → Redundancy → Replace
failed server**, through the shared IP. It requires server, user-account,
Workspace and HMI management permissions. Preview/preparation alone never starts
replacement. The review identifies the survivor, retired server, replacement
hostname and address; the explicit replacement action starts native execution.
Progress appears below the actions and is recovered from native status after a
browser refresh. Closing the modal does not cancel a committed operation.

After explicit execution, the native coordinator:

1. Rechecks the prepared source/target proof, issues a fresh replacement key and
   member certificate, and persists the private bundle before a quorum commit.
2. Records `committed`, then removes the original member ID. The survivor and
   witness remain the two voting members. Lost replies are reconciled against the
   actual member list before another operation is attempted.
3. Records `awaiting_witness`. The existing witness enrollment service consumes
   the public manifest from quorum, updates only the intended member metadata,
   and acknowledges its manifest hash. No additional service, port or manual
   witness command is required. The witness does not receive private signing keys.
4. Applies the same metadata and replacement certificate identity on the survivor.
   Quorum-file mode, owner and group are preserved before the atomic rename so the
   dedicated etcd service can still read its configuration after reboot. Only the
   survivor's peer support service is restarted; its bridge, role controller and
   shared-session broker are left running.
5. Adds the replacement as a non-voting learner and records `enrolling`. A lost
   add reply is reconciled by the intended peer URL and new member identity,
   instead of adding a duplicate.
6. Uses the pinned pairing connection to install that same bundle on the fresh
   server with `initial-cluster-state=existing`. Before quorum/support services
   start, the replacement's I/O guard must be confirmed. Its role is disabled
   and protected by a persistent hold and systemd condition across reboot.
7. Records `restoration_required`, then `promoting` before asking etcd to promote
   the caught-up learner. Promotion refusal leaves the operation waiting; a lost
   reply is reconciled from membership. This only admits quorum participation:
   the persistent role hold and role-controller eligibility guard still prevent
   polling, writes or takeover by the replacement.
8. Records `restoring_hmi` and copies the survivor's saved screens, images and
   startup selection through the enrolled, certificate-pinned peer connection.
   The source collection is durably locked while runtime reads remain available.
   One file is staged per step, with a private journal for restart/retry. Existing
   HMI merge operations provide staging, hashes, recovery copies and atomic
   installation. Both collections are verified before the transfer is marked
   complete. No browser session is needed to resume the committed operation.
9. Records `workspace_restoration_required`, then `restoring_workspace`. The
   source exports its in-memory applied connection/tag snapshot without taking
   the polling driver lock or scanning disk. Its revision must still match the
   prepared source revision. The replacement saves a private candidate and uses
   the existing Workspace installation journal to replace connection/tag files,
   remove superseded files and resume interrupted writes. Only the replacement
   queues a reload. A lost reply retries the same candidate; a reload in progress
   waits without retransmitting the collection. Unrelated local configuration
   is not part of this transfer. The current transfer limit is 48 MB of JSON.
10. Records `accounts_restoration_required` only after the replacement's saved
    and applied Workspace revisions match the source and no reload remains
    pending. The source HMI lock and replacement role hold remain in place.
    It then advances to `restoring_accounts`. Credential-based SCADA directory
    synchronization is paused on both nodes, after any in-flight update finishes.
    The survivor promotes its currently active accounts to the local directory;
    this includes the cached directory if the old source failed. The original
    local directory never becomes temporarily active. The replacement receives
    the same password hashes, groups, permissions and timeout settings through
    enrolled peer TLS and uses the survivor as its directory source. Plaintext
    administrator passwords are not needed for this recovery.
11. Records `verifying` and checks the restored Workspace, HMI and account
    revisions again on both nodes. A changed account revision repeats account
    transfer. The replacement starts its shared-session broker and confirms a
    quorum-backed session read before admission. Existing shared-session records
    remain in quorum; their user identities and password hashes are preserved.
12. Records `admitting`, then removes the replacement's persistent service hold
    and enables its role controller. The quorum replacement record still makes
    it ineligible for I/O authority. Its fresh status must confirm that it is
    waiting for replacement restoration. Lost startup replies resume the same
    operation. The survivor then makes the final authority-checked quorum commit
    to `completed`; only that commit makes the replacement eligible for standby
    participation or later takeover.
13. Releases the source HMI edit lock, records completion, and deletes temporary
    pairing/bundle material and the source transfer journal. Cleanup retries
    after service restarts. Protected recovery originals remain intentionally
    retained. The selected survivor continues to supply account updates through
    native peer synchronization; cached accounts remain usable if it is offline.

The private core Workspace endpoint requires the local enrollment capability
and confirms the committed operation and source authority with the native peer
service. The source may only export; the held replacement may only install or
report readiness. Peer transfer uses the existing certificate-pinned connection.
Source changes, stale authority, a missing role hold or a mismatched candidate
stop advancement. Credentials contained in connection files stay within this
private transfer and the protected installation journal, not public progress.

The role controller also checks the quorum replacement record before renewing
or acquiring authority. The replacement member is ineligible during committed
replacement phases, even if its role service is launched separately from the
normal guarded startup. A prepared but uncommitted proposal does not change
ordinary role eligibility. Role acquisition compares the replacement record
revision to prevent a concurrent commit from slipping past that check.

This follows etcd's [runtime replacement and learner procedure](https://etcd.io/docs/v3.5/op-guide/runtime-configuration/).
The retired member ID cannot rejoin using its previous etcd data; peer-service
certificate pinning separately rejects its retired certificate after metadata is
updated. This does not claim a general-purpose cluster CA/CRL lifecycle feature.

Both peers and the witness require the current native support. The witness
publishes a leased capability record, so preview/execution reject missing or
outdated witness management support even when ordinary quorum is healthy. The
existing enrollment service performs background advancement after commit and
resumes from the durable operation after a service restart. Public status includes
controlled running/waiting/paused messages; private credentials are never included.
Status reads are not serialized behind a long guard/enrollment request.

Background account synchronization verifies the enrolled peer identity before
accepting a directory from the configured redundant server. An uninitialized
replacement at the failed source's IP must not overwrite the survivor's cached
accounts. The native identity proof rejects a replacement source while it is
held; standalone identity synchronization keeps its existing behavior. Full
account-source promotion and replacement cache restoration remain to be connected.

Native checks use real certificates and TLS enrollment with simulated membership
commands and service hooks. They exercise either survivor, same/new address,
lost commit/remove/add replies, guard failure and retry, retained role holds,
retired certificate rejection, and preservation of quorum configuration ownership.
Additional tests exercise learner catch-up refusal and a lost promotion reply,
interrupted HMI transfers, source/target changes, capability checks, stale
authority, role-hold checks, and the private transfer over enrolled peer TLS.
Workspace checks cover interrupted file installation and retry, removal of
superseded connection/tag files, preservation of unrelated local settings,
invalid paths/revisions, immutable prepared candidates, waiting for reload,
and rejection of mismatched readiness before account restoration.
Identity tests cover interrupted source-mode transitions, preservation of the
active cached accounts and original local directory, immutable recovery backups,
password updates, capability/role checks and continued peer synchronization.
Admission tests cover data mismatch, session-broker readiness, role startup
failure/retry, lost replies, account changes during verification, and the quorum
eligibility boundary before and after completion. SCADA tests cover permission
checks, immediate progress feedback and dialog recovery after refresh.
They do not yet constitute a VM replacement test.

## Recovery storage and boundaries

Identity recovery uses `<core configuration root>/.identity-recovery/<operation>.json`
with a private directory and 0600 files. It retains the original local directory,
cached directory and identity settings. Source promotion writes the preserved
active accounts before switching identity mode, so interrupted recovery cannot
expose the unrelated original local accounts. Normal identity mutations are
serialized with this transition. Native account transfer accepts at most 4 MB
of directory JSON. A separately managed external account source is not promoted;
preview rejects that configuration before retiring the old peer.

The source becomes the pair's account source even after a later switchover.
Account changes are made there and copied to the central cache on the other peer
approximately every ten seconds. Existing HTTP/password-based synchronization
is disabled for this transport. If the peer's identity configuration is changed
outside this workflow, native synchronization retains the last cache rather than
overwriting the new configuration. **Synchronize now** requests the same native
peer transfer and reports success only after matching directory digests verify.

The private HMI merge API provides `snapshot-lock` and `snapshot-release`
for the restoration controller. A snapshot contains the screens,
images and startup selection, and holds source edits across HMI restarts while
runtime reads remain available. The lock excludes normal synchronization and
setup merging, waits for in-flight editor saves by refusing acquisition until
they finish, and detects external changes on retry. Only its operation can
release it. Invalid or oversized metadata is rejected before taking the lock.
These actions require the existing local capability; they are not browser APIs.
The native replacement controller acquires this lock through the local peer
service. Target actions additionally require the committed operation, current
source authority, enrolled peer identity and matching persistent role hold.

## VM acceptance checks

The first replacement run, planned takeover, replacement reboot/standby return,
shared-login continuity, subsequent account update, a PLC test-tag write
through the replacement, rejected standby writes and a rejected write from the
rebooted retired server were confirmed on
2026-12-30. See [the reported VM results](VM_VALIDATION.md#confirmed-failed-peer-replacement-checks)
for the exercised scenario and checks still outstanding.
With the retired VM online, shared SCADA also continued to report LMDE4 active,
redundancy active and all configured members available.
After a full reboot of the rebuilt cluster, the reported status again showed
LMDE4 active, healthy quorum, matching Workspace, synchronized HMI files/startup
settings and a good recent PLC read. The tester also confirmed the existing
shared-IP login remained accepted without signing in again after this full reboot.

A second run kept LMDE4 active and replaced LMDE2 with a fresh installation at
the same address, `192.168.217.145`. The tester rebooted the replacement during
HMI file restoration; restoration resumed after reboot and replacement completed.
This covers the opposite replacement direction and target restart recovery during
HMI copying. On 2026-12-31 the tester confirmed the replacement became ready,
planned switchover made LMDE2 active, live tags updated and the shared-IP login
remained signed in. A subsequent write to the disposable PLC test tag through
the shared IP also succeeded with LMDE2 active.

Keep the existing survivor and witness running. Keep the failed VM powered off
and use a fresh replacement installation; do not reset the surviving cluster.
Update both peers and the witness to the branch under test.

1. From the shared SCADA address, open **Configure Server → Redundancy → Replace
   failed server**. Enter the replacement's address and pairing code, review the
   identified servers, then start replacement. Confirm progress appears below
   the actions and the survivor continues polling throughout.
2. Close/reopen the modal or refresh SCADA while it is running. Confirm the same
   operation resumes without another pairing code or a duplicate quorum member.
3. Confirm completion, a healthy standby and matching Workspace/HMI files. Test
   the existing shared login, logout, and a new login from a separate browser.
4. Perform a planned switchover. Confirm live PLC data, a test write, images and
   startup screen on the shared address. Reboot the replacement and verify it
   returns to normal redundancy participation.
5. Repeat with the other peer as survivor, and include loss of the original user
   account source. Check that a current cached user still works and an unrelated
   old local user does not become the active account directory. Make a test
   account change at the survivor/account source and verify cache synchronization.
6. Exercise new and reused replacement addresses, bad pairing codes, an already
   enrolled target, witness/quorum loss, interrupted services and retry. Booting
   the retired server should not restore its old authority. Test that only when
   its address is distinct from the replacement; never boot two VMs with the
   same address.

Automated checks do not replace these VM acceptance checks or establish readiness
for an existing plant installation.

## Replacing a failed witness

A temporary witness outage does not require replacement. With both OPCBridge
servers communicating, they retain quorum together; the original witness rejoins
when it returns with its existing data intact.

For a permanently failed witness or lost quorum data, use **Configure Redundancy
→ Redundancy → Replace witness** through the shared SCADA address. Keep the old
witness powered off. Install the current witness software on a fresh replacement;
enter its IP address, review the old/new hostnames and addresses, then confirm.
A witness pairing code is not required. Both peers must have the current core
support installed and must be available with confirmed quorum. The replacement
can reuse the old witness address or use a different reachable address. Never
boot the old and new computers together with the same address.

The native coordinator:

1. Checks current authority, both peer identities, witness absence and fresh
   replacement support before preparing a change.
2. Saves a private resume journal on both peers and commits one replacement
   decision in quorum. Workspace/HMI merges and planned switchover cannot overlap
   the membership change. Both existing peers remain eligible for authority.
3. Removes only the old witness's exact quorum member ID, then updates membership,
   certificate pins and recovery metadata on both peers. Existing peer identities,
   account sources and shared-login verification are preserved.
4. Adds the new witness as a learner, installs only its witness certificate/key
   and quorum configuration, and waits for etcd to permit promotion after catch-up.
5. Confirms the new voting member and both peers are reachable before reporting
   completion. Private transfer keys/journals are then removed on both peers.

The bridge, HMI, role controller and shared-session services are not restarted.
Peer support reloads its cached membership. The witness receives no CA signing
key, Workspace, HMI collection or account directory. Public operation status
contains certificates and membership evidence, never private keys.

Closing the browser does not stop committed replacement. Reopen **Replace
witness** to see progress. A paused step can be retried without removing/readding
members. Lost retirement, learner-add, enrollment and promotion responses are
reconciled against quorum. The private checkpoints let whichever peer has current
active authority resume after reboot/failover, once both peers are available.
Only uncommitted preparation can be discarded. If either peer is unavailable,
replacement pauses rather than risking the remaining quorum.

### Witness replacement VM checks

The tester confirmed on 2026-12-31 that shutting down LMDE3 left the two-peer
installation working. Replacing LMDE3 with fresh LMDE1 subsequently completed
after fix `ce75c43` corrected final verification of an omitted learner flag.
The tester then confirmed a planned switchover, continued live tag updates,
shared-login continuity and a successful disposable PLC test-tag write.
Rebooting the new LMDE1 witness with both peers running also passed: the shared
HMI stayed current and redundancy returned to healthy after witness recovery.
Booting retired LMDE3 at its original, distinct address also passed: it did not
regain membership or disrupt the healthy pair.
The remaining VM acceptance coverage includes:

- Repeat shared-login, PLC write and planned-switchover checks after the additional
  recovery scenarios below.
- Reboot the replacement during joining and reopen progress; confirm it resumes
  without duplicate members. Repeat with a reused witness address.
- Interrupt a peer during replacement. Confirm safe loss of authority when quorum
  cannot be met, and continued replacement by the confirmed active peer once both
  peers are available again.
