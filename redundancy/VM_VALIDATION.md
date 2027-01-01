# Redundancy VM validation and operating notes

Status updated 2026-12-30 on `feature/redundancy`.

Redundancy is still in development. This record captures the working Linux VM
baseline and the checks confirmed during development. It is not release approval
or a complete acceptance test plan. Further product work remains.

## Environment and boundaries

The test environment has two Linux OPCBridge servers and one dedicated Linux
witness, with a shared IP for the active server. The servers use the suite
installer; the witness uses `install_witness.sh`. Installed redundancy services
use native C++ and etcd. Historical Python lab commands are not the setup or
operating procedure.

The baseline covers polling/write authority, shared login sessions, Workspace
configuration, HMI screens, image resources and startup selection. It does not
establish redundancy for reports, logging, alarm evaluation/outputs, flows or
other automation services. Local service settings remain local. A separate
alarm server is not automatically a member of the pair.

## Setup through SCADA

1. Install both servers and the witness. Create the initial administrator account
   through SCADA on fresh servers.
2. On one server, open **Configure Server → Redundancy → Set up redundancy**.
   Select its network address and provide the other server, witness and unused
   shared IP. Use four distinct addresses.
3. Check connectivity, obtain the other server's pairing code from its Redundancy
   card, and enroll. The witness has no pairing-code step. Subsequent steps use
   the established cluster trust.
4. Choose which server supplies the user accounts, enter an administrator account
   from that source, and apply that choice. Complete activation and account
   verification. Check the result shown below the step.
5. Follow the shared SCADA link. Use **Set up redundant Workspace** to select the
   combined connections/tags and apply the result to both servers.
6. Use **Set up redundant HMI screens** to select the shared collection and startup
   screen. Identical files are compared by relative path and content hash;
   conflicting paths require a deliberate source choice or exclusion.
7. Confirm the active server, quorum and synchronization status before testing
   operation. Reboot testing is part of the baseline, not an installation step.

The setup card retains completed enrollment and activation state across browser
refreshes. Resume a partially completed setup through the card rather than
recreating certificates or cluster membership. The current setup does not provide
an activated-cluster address-change procedure.

## Editing after activation

Use the shared IP for Workspace and HMI changes. Direct-address SCADA hides
Workspace and sends its HMI link to the shared IP. Direct HMI viewing is still
available, but editing screens, images and SVG resources through that address is
blocked by server checks. These checks also reject saves from an older open tab.
Local server configuration and runtime tag writes retain their existing access
and permission rules.

Upload/manage images in the HMI File Manager. To place an image, choose the side
Image tool, draw its rectangle and select an existing image. The selected image's
properties allow changing the file, position, dimensions, rotation and fit.

A saved HMI change follows the active server to the standby. Synchronization
includes screen and image additions, updates and deletions, plus startup screen
selection. A returning standby catches up after being offline. Readiness and sync
status should be checked before a planned switch; a successful HTTP write alone
is not proof that a switch completed.

## Confirmed VM checks

The following results were reported by the tester. Each result describes the
scenario actually exercised, rather than every possible failure combination.

| Scenario | Confirmed result |
| --- | --- |
| Fresh web setup | Enrollment, account selection and activation completed using the top-to-bottom workflow. |
| Reboot all three VMs | Services recovered and the shared IP showed an active server. |
| Shared authentication | Login and explicit logout persisted across switchover. |
| Workspace merge | A common tag and tags unique to each server were combined successfully. |
| Shared Workspace edits | Added tags were available through the redundant setup. |
| Driver write authority | The tested writable PLC tag could be written from the active server; standby writes were rejected. |
| Initial HMI merge | Identical screens and screens unique to each server were combined successfully. |
| Unplanned active-server shutdown | The other server took over and HMI tag updates resumed. One observed interruption was approximately 21 seconds. |
| Witness loss | The tested witness-loss behavior matched the intended behavior; remaining servers continued with quorum. |
| Planned switchover | System-tag requests worked through Live Tags and an HMI button, in both directions. |
| Ongoing HMI changes | Image/screen changes remained present after switchover. |
| Standby offline during screen edit | Added text appeared after the standby returned and became active. |
| Standby offline during screen deletion | A deleted test screen stayed deleted after recovery and switchover. |
| Standby offline during image deletion | The corresponding disposable-image test passed. |
| Direct-address editing policy | The tester confirmed the Workspace visibility, shared HMI link and editing behavior worked and looked correct after installation. |

The 21-second observation is a single test result, not a promised failover time.
The final direct-address policy result was confirmed after commit `390fdd8`.
These notes do not claim an extended production soak, every PLC driver, every
network partition, or every interrupted setup/merge stage has been tested in VMs.

## Confirmed failed-peer replacement checks

On 2026-12-30 the tester replaced the powered-off LMDE1 with a fresh LMDE4,
keeping LMDE2 as the survivor and LMDE3 as the witness. The successful run followed
the review-feedback fix `caafe01` and unsigned quorum member-ID fix `95a1ab1`.
The survivor's cluster was retained; the other VMs were not reset or reenrolled.

| Scenario | Confirmed result |
| --- | --- |
| Guided replacement | The tester reported that the cluster rebuilt successfully. |
| Planned switch to replacement | LMDE4 became primary. |
| Reboot replacement while primary | LMDE2 became active and tags continued updating after switchover. |
| Replacement returns after reboot | LMDE4 returned in standby; the shared-IP session remained logged in. |
| Account updates after replacement | A temporary SCADA user created at LMDE2 was able to log in through the shared IP after switching to LMDE4 and allowing synchronization. |
| PLC write through replacement | With LMDE4 primary, a write through the shared IP to the existing disposable PLC test tag succeeded from the administrator session. |
| Standby write after replacement | With LMDE4 primary, the same test-tag write through LMDE2's direct OPCBridge Dashboard was rejected: `PLC write denied: no confirmed active role.` |
| Retired server boots again | After booting the original LMDE1 without reenrollment, its direct Dashboard rejected the test-tag write with `PLC write denied: no confirmed active role.` |
| Cluster health with retired server online | While LMDE1 was still running, shared SCADA continued to report LMDE4 active, redundancy active and all configured members available. |
| Full restart of rebuilt cluster | After rebooting LMDE2, LMDE3 and LMDE4, shared SCADA reported LMDE4 active, quorum confirmed and all three members available. Applied Workspace matched on both peers, HMI files/startup settings were in sync, and the test PLC had a good recent active read with 0% stale/bad. The existing shared-IP login remained accepted without signing in again. |

In a second run, LMDE4 stayed active while a fresh LMDE2 replaced the previous
LMDE2 at the same address, `192.168.217.145`. The tester rebooted the fresh LMDE2
during HMI file restoration and confirmed restoration resumed after reboot.
The operation then reported replacement completed, with Workspace, HMI files,
user accounts and standby services ready. This confirms the opposite replacement
direction, address reuse and recovery from a target reboot during HMI restoration.
On 2026-12-31 the tester also confirmed LMDE2 became ready, a planned switchover
made it active, live tags updated and the existing shared-IP login stayed signed
in. The tester then confirmed a write to the disposable PLC test tag through
the shared IP succeeded with LMDE2 active.

These results do not yet confirm polling isolation of the retired VM, interruptions
at other replacement stages, or quorum-loss recovery during replacement in VMs.
The broader acceptance matrix remains in
[REPLACEMENT.md](REPLACEMENT.md#vm-acceptance-checks).

## Witness outage and replacement

On 2026-12-31 the tester shut down LMDE3 and confirmed the pair continued working.
This confirms the temporary-outage behavior with both OPCBridge peers available.
Further witness-replacement VM checks are listed in
[REPLACEMENT.md](REPLACEMENT.md#witness-replacement-vm-checks).

The first replacement attempt used fresh LMDE1 to replace LMDE3 and stopped at
final verification: “Waiting for the promoted witness to become available.”
The verifier incorrectly defaulted an omitted `isLearner` JSON field to true;
etcd omits this false field for voters. The regression reproduces the stall with
the previous verifier and passes after correcting the default. After installing
fix `ce75c43`, the tester confirmed the saved replacement completed successfully.
This confirms the first guided witness replacement, from LMDE3 to fresh LMDE1.
The tester subsequently confirmed a planned switchover through the shared IP,
continued live tag updates, preservation of the existing login and a successful
write to the disposable PLC test tag. The tester also rebooted the new witness,
LMDE1, with both peers running: the shared HMI remained current and redundancy
returned to healthy after the witness came back. Booting the retired LMDE3 witness
at its original, distinct address also passed: the pair remained healthy and
LMDE3 did not regain membership. Interrupted replacement and reused witness
address checks remain outstanding.

## Shared-address feature scope: pending VM checks

The shared SCADA view now limits navigation and APIs to the pair's supported
features. Automated checks cover shared/direct address detection, role-service
outage fallback, standalone route rejection, config-file bypass attempts,
permission-based tab visibility, stale selections and custom HMI port startup.
This change still needs VM confirmation: compare shared and direct navigation,
perform a switchover and confirm the shared feature list stays the same. Standalone
services should remain available through the intended computer's direct address.

## Recovery and diagnosis

- If the standby was offline, let it reconnect and inspect synchronization and
  readiness before requesting a planned switch. The tested catch-up cases did
  not require manually copying screen files.
- If a synchronization conflict is reported, review the intended collection with
  **Set up redundant HMI screens**. Normal shared-IP editing prevents divergent
  browser edits, but restored or externally modified files can still differ.
  Do not delete synchronization history as a repair step.
- Initial HMI merge originals are retained under
  `<HMI files root>/.redundancy-merge/<operation>/`; images are retained in a hidden
  `.img.before-<operation>` sibling of the image directory. These are retained
  recovery copies, not a documented one-click restore workflow.
- Ongoing HMI history is `<HMI files root>/.redundancy-sync.json`. It includes
  deletion tracking needed to prevent old files from returning.
- During an interrupted initial HMI merge, reopen setup: cancel uncommitted
  preparation, or use **Finish Applying** after a committed decision. For details,
  see the [initial merge procedure](README.md#initial-hmi-collection-merge).
- For planned-switch rejection or failure, inspect `StandbyNotReadyReason`,
  `SwitchoverState` and `SwitchoverMessage` under `System/Redundancy/`. Acceptance
  of the request and completion of the switch are separate results.

Update the standby before the active server. Install the components changed by
that update on both peers; a frontend-only HMI/SCADA update does not require a
witness update. Core updates may restart running role/session services. Do not
reenroll a functioning cluster as an ordinary upgrade step.

## Work still to define or finish

These are outstanding topics, not a commitment to implement all of them next:

- Agree the remaining product scope and acceptance criteria before calling the
  feature ready for a real installation.
- Broaden replacement/rebuild validation beyond the first confirmed VM path;
  define decommissioning, address changes and practical backup/restore procedures
  for enrolled systems.
- Review partition, total-outage, interrupted-operation and upgrade failure
  coverage against the intended installation. Automated tests and the VM checks
  above are separate forms of evidence.
- Decide how alarms and, later, flows/automation participate in redundancy.
  Reports and other standalone services must retain their intentional scope.
- Finish Windows witness delivery and its platform validation; Linux results do
  not validate a Windows installer or service.
- Define any remaining operator indications and recovery actions based on the
  final workflow, without requiring historical lab scripts.

See [README.md](README.md) for current runtime details and
[NATIVE_MIGRATION.md](NATIVE_MIGRATION.md) for implementation migration status.
