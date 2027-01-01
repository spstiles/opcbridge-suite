# OPCBridge redundancy

**Development status:** This branch is not yet ready for deployment. The confirmed
VM baseline, current operating workflow and outstanding work are recorded in
[VM_VALIDATION.md](VM_VALIDATION.md).

The Linux redundancy runtime uses C++ services and etcd. Enrollment, account
setup, activation, Workspace reconciliation, and HMI synchronization run without
Python. Initial configuration and normal operation are driven by SCADA.

## Installation

Install the branch using the normal suite installer on both OPCBridge servers.
The core component includes the native redundancy executables and systemd units
on standalone installations, so redundancy can be configured later.

On a dedicated Linux witness, clone the same branch and run:

```sh
sudo ./install_witness.sh
```

The witness installer builds the native support executable, installs its quorum
dependency, and starts enrollment automatically. It requires no pairing code or
separate SCADA installation. A witness serves one pair. It accepts initial
enrollment, then retains that cluster's membership and rejects a different bundle.

Both servers and the witness need TCP 2380 for quorum. The two servers need
TCP 2381 for certificate-authenticated setup and synchronization. Initial
enrollment uses TCP 2383. The local peer status endpoint on TCP 2382 is bound to
loopback only. The witness's initial bootstrap endpoint is open by design;
use its intended address on the setup network.

## Web setup

On the first server, open **Configure Server → Redundancy → Set up redundancy**.
Work downward through the card:

1. Choose this server's address, enter the other server's address and an unused
   shared IP, and check the addresses.
2. Copy the other server's pairing code from its Redundancy card. Enter the
   witness address and enroll the servers and witness. The pairing code is used
   only for initial enrollment; subsequent setup uses cluster certificates.
3. Select the account source from the automatically loaded server list. Enter
   an administrator account from that source and choose **Use these accounts**.
   The other server preserves its original local directory and synchronizes a
   cached copy of the selected directory.
4. Enable redundancy. Both bridge I/O guards must be confirmed before either
   role starts. Shared login is verified on both peers before account setup is
   marked complete.
5. Use the shared SCADA link or **Set up redundant Workspace** below the activation
   result to reconcile the two Workspaces. The button carries the next action
   to the shared address; sign in there with the selected accounts if needed.

Choose a local directory as the account source. A server that already uses a
central directory cannot become the source of a directory cycle. Cached accounts
remain available while the selected source is offline. Original local accounts
can be restored through **Users → Identity Source**.

The shared IP may be changed before activation begins. Once activation has
started, finish that activation with the same IP; it is not an address-change
workflow. After a partial setup, reopen **Review redundancy setup** and continue
using the saved state. Do not reinitialize certificates to fix a failed step.

## Runtime and upgrade

| Service | Implementation |
| --- | --- |
| `opcbridge-quorum@peer.service` / `@witness.service` | etcd |
| `opcbridge-redundancy-role.service` | Native active/standby authority, shared IP and I/O grant |
| `opcbridge-redundancy-sessions.service` | Native shared-session broker |
| `opcbridge-enrollment.service` | `opcbridge-redundancy-services enrollment` |
| `opcbridge-lab-screen-sync.service` | `opcbridge-redundancy-services peer` |

The existing peer-service unit name is retained for upgrade compatibility.
Upgrading preserves `/etc/opcbridge-quorum`, certificates, etcd data, shared
identity configuration, and saved synchronization revisions. The installer
replaces the support-service commands with native executables and removes only
known retired runtime files from the old installation's `lib/redundancy`
directory. Unrelated user files and configuration are retained.

The existing C++ role and session broker continue to enforce authority. Losing
quorum cannot grant polling or write authority through the support services.
Screen synchronization preserves divergent standby edits instead of overwriting
them, and checks the active role revision before copying a saved screen.

## Failed-server replacement

The first VM-test workflow is available in **Configure Server → Redundancy →
Replace failed server**, through the shared address. It retires the failed member,
enrolls a fresh replacement, restores the survivor's applied connection/tag
Workspace, saved HMI collection and current accounts, and verifies the replacement
before making it eligible for standby authority. The witness must remain available.
Cached accounts are preserved if the failed peer was their source; the survivor
then supplies the pair's accounts. Separately managed external account sources
are rejected before retirement rather than silently replaced.

The modal shows progress below the actions and can be reopened after refresh.
Restoration continues without an open browser. See [REPLACEMENT.md](REPLACEMENT.md)
for recovery details and the VM acceptance checks. The first replacement path,
planned takeover, replacement reboot and subsequent account synchronization
have been confirmed in VMs. A second run confirmed replacement in the opposite
direction at the same address, including resumed HMI restoration after rebooting
the replacement during copying. Broader failure coverage remains. See
[VM_VALIDATION.md](VM_VALIDATION.md#confirmed-failed-peer-replacement-checks).
Do not treat these VM results as deployment acceptance. Do not
reenroll the surviving pair to replace a failed server.

## Shared and direct SCADA addresses

The shared address presents the redundant pair: **Overview**, **Configure
Redundancy**, **Workspace**, **Users**, and the **HMI** link. Configure Redundancy
shows the Redundancy card; standalone server settings, notification outputs,
service ports and backups remain at each computer's direct address. Shared user
management remains available, while changing a node's identity-source settings
requires its direct address or the guided pair setup.

Alarms & Events, Flows, Automation, Data Logger, Historian, Reports, Data Entry,
Logs and HMI Audit are currently node-local. Their tabs and API routes are
unavailable at the shared address, including public report links. The Overview
shows shared components without querying standalone service health. These
features retain their normal permissions and behavior at direct addresses.
Workspace editing remains restricted to the shared address once redundancy is
enabled, and the HMI link continues pointing to that address.

The backend identifies shared access from the accepted socket address, with
installed role settings as a fallback during role-service outages. Host and
forwarded headers cannot change this scope. Generic config-file access at the
shared address is limited to connection/tag files, so old links cannot edit
standalone configuration on whichever peer happens to be active. The interface
labels direct SCADA with its hostname and shared SCADA as the redundant system.

## Witness recovery and replacement

If the original witness returns with its enrollment/data intact, let it rejoin.
The tester confirmed that shutting down LMDE3 left the two peers operating.
For a permanently failed witness, use **Configure Server → Redundancy → Replace
witness** from the shared address. Install the current witness software on a fresh
replacement, then enter its address and review/confirm the change. Both peers
must be available. The replacement can reuse the old address or use a new one;
no witness pairing code, Workspace merge or HMI merge is needed.

The coordinator retires the old member, updates both peers, adds a learner and
waits for catch-up/promotion before confirming health. Progress survives browser
closure and is checkpointed on both peers for restart/failover recovery. This
workflow still requires VM testing; see
[the witness replacement procedure](REPLACEMENT.md#replacing-a-failed-witness).

## Flow and Automation redundancy in development

Execution fencing now covers Automation evaluation and memory writes, Flow tag
writes/MQTT/email, and stale queued output work. Standalone operation remains
available without a role grant. Configuration comparison, preparation and the
coordinated install backend are in place. The setup UI, ongoing synchronization
and runtime-state takeover remain unfinished, so Flows and Automation remain unavailable at
the shared address. See [EXECUTION.md](EXECUTION.md) for the implemented boundary,
remaining work and tests.
See [CONTROL_CONFIGURATION.md](CONTROL_CONFIGURATION.md) for the configuration
preparation boundary and integration work still required.

## Development validation

```sh
./tests/redundancy/run-native-tests.sh
./redundancy/build-services.sh
```

Native tests use temporary configuration trees and loopback listeners, with
mock service commands and quorum records. They do not modify installed OPCBridge
configuration or start real quorum/PLC services. Physical reboot, failover and
network partition checks still belong in the VM test environment.

The native migration status is tracked in [NATIVE_MIGRATION.md](NATIVE_MIGRATION.md).
Earlier Python lab instructions remain in [LAB_REFERENCE.md](LAB_REFERENCE.md)
for reference only; they are not the installed runtime or the user workflow.

### Initial HMI collection merge

After enrollment, account setup and activation, open SCADA at the shared IP and
choose **Set up redundant HMI screens** in Configure Server. This requires both
Workspace configuration and HMI editing permissions. Both peers need the current
SCADA, HMI and native redundancy services; the witness needs no HMI update.

The combined source list identifies files by relative path and SHA-256 content
hash. Identical files and unique files are initially included. Conflicting screen
or image paths require an explicit source choice or exclusion. Select the shared
startup screen, review the counts, then apply to both servers. The merge selects
whole files; it does not merge objects inside screens or rewrite tag references.
Files above 40 MB are rejected before replacement. HMI connection addresses and
other node-specific settings are preserved.

The native peer service records the preparation and commit decision in quorum.
Both HMI services stage and verify every selected file before either collection
is installed. Editor mutations and automatic screen copying pause during the
operation. If preparation is interrupted, reopen setup and cancel it; live files
have not been replaced. After commitment, reopen setup and use **Finish Applying**
to complete the same collection. Standby installation precedes active installation.
This is a recoverable coordinated replacement, not an instantaneous atomic swap
across two machines.

Original screens and the prior HMI configuration remain under
`<HMI files root>/.redundancy-merge/<operation>/`; original images remain in the
hidden `.img.before-<operation>` sibling of the HMI image directory. These recovery
copies are intentionally retained. Cancelled staging data is removed. The initial
merge includes images and startup selection. Ongoing automatic synchronization
also covers those resources and settings, as described below.

### HMI status and planned switchover

Use the normal HMI tag picker under the **System** connection. Existing
`System/Redundancy/ActiveNode`, `QuorumOK`, `AgentConnected`, `StandbyReachable`,
`ScreenSyncState`, and `LastSyncTimeMs` bindings remain compatible.

Additional status tags are:

| Tag under `System/Redundancy/` | Use |
| --- | --- |
| `ActiveServer` | Active server hostname; falls back to its address. |
| `StandbyServer` | Standby server hostname; falls back to its address. |
| `StandbyReady` | Standby has recent role confirmation, matching applied Workspace and matching HMI screens, images and startup selection. |
| `StandbyNotReadyReason` | Explanation when a planned switch cannot be confirmed ready. |
| `RequestSwitchover` | Momentary boolean command. Write `true` or `1` to request the other server; it always reads `false`. Writing `false`/`0` does nothing. |
| `SwitchoverInProgress` | A request is awaiting completion. |
| `SwitchoverState` | `idle`, `requested`, `completed`, `rejected`, `failed`, or `unavailable`. |
| `SwitchoverMessage` | Last request's result or rejection reason. |
| `SwitchoverRequestId` | Correlation ID for the last request. |
| `SwitchoverTimeMs` | Last result update as Unix milliseconds. |

For an HMI button, select the existing tag-write click action, choose
`_system::System/Redundancy/RequestSwitchover`, and write `1`. Enable **Require
Confirmation** on that action. Bind indicators/text to readiness, active server,
and result tags. The successful write means **request accepted**, not that the
switchover has already completed. Read the result tags for completion.

The command requires an interactive login with the existing **Write tags**
permission, like other HMI operations. A configured PLC write token alone cannot
request a switchover. Only the HTTP/HMI command path is writable; the corresponding
OPC UA system node remains read-only, as do all other system tags.

The server checks readiness again when a request is made. The standby checks it
before acknowledging and again before takeover. The active role controller first
withdraws the shared IP and drains admitted I/O tickets, then releases its role
lease. The target acquires authority through the existing quorum transaction; it
cannot be forced active. Missing acknowledgements expire, leaving the active
server polling normally. Accepted and rejected results are recorded in quorum
and remain visible across a switch. A second request while one is in progress
is rejected without replacing that request's result.

Readiness is cached for status displays and refreshed on a command. It confirms
configuration and service readiness, not PLC connectivity from the standby;
that can only be established when the standby becomes active and polls. This
feature does not change the existing unplanned-failover lease or recovery timing.

Core upgrades activate the new role-controller and session-broker executables by
restarting those services if they are already running. Standalone installations,
stopped redundancy services and `--no-start` are preserved. Update the standby
before the active server. Planned-switch readiness requires both controllers to
advertise support for the handoff protocol; an older running controller is
reported as an update that has not been activated, rather than accepting a
request it cannot acknowledge.


### Editing addresses after activation

Use the shared IP for Workspace and HMI edits. Direct-address SCADA hides the
Workspace tab and routes its HMI link to the shared IP. Server checks reject
direct-address Workspace mutations and screen/image/SVG changes, including saves
from already-open tabs. Direct viewing, runtime writes and local server settings
remain subject to their existing permissions. Standalone systems remain editable
before redundancy activation.

### Ongoing HMI synchronization

After setup, saved screen files, uploaded/edited image resources (including SVGs),
and the startup screen selection follow the confirmed active server. Screen and
image deletions are tracked, including across restart and failover. Other HMI
configuration, such as each server's OPCBridge address, remains local.

New or changed resources are copied before screens that use them; startup
selection follows the screen copies. Obsolete files are deleted last. A standby
startup selection that was changed independently is retained, and its selected
screen is not automatically deleted underneath it. Conflicts require review
through **Set up redundant HMI screens** or matching the intended contents on
both peers. The existing `ScreenSyncState` and `LastSyncTimeMs` tags now cover the
whole synchronized HMI collection. SCADA Health uses the same aggregate status.

The HMI stores the last confirmed hashes, startup value and deletion tombstones in
`<HMI files root>/.redundancy-sync.json`. A small journal in this file recovers
interrupted file changes before the next comparison. Existing native screen hash
history is imported once and its retired cache file is removed. The installer
preserves the new history. Do not delete it to resolve a conflict; use the setup
merge to make an explicit choice instead.

Before each mutation the HMI verifies the current active-role revision with the
local native peer service. Files changed by an independent standby edit are kept;
normal editor saves finish before a sync reads or changes their files. A changing
source is retried as pending synchronization. If authority is lost, no new
mutations are admitted. Unchanged file hashes are cached by file identity, size,
and high-resolution modification/change timestamps; file contents are not cached.
The existing 40 MB per-file transfer limit still applies.
