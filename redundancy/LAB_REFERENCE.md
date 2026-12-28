# Historical redundancy lab reference

This is a snapshot of the earlier lab instructions. It is retained for protocol
and test reference only. Its Python commands are not an installation or setup
workflow, and none of these Python modules are installed by the native runtime.
For supported setup instructions, use [README.md](README.md).

---

# Three-node quorum lab

## Linux service packaging

The suite installer registers `opcbridge-quorum@peer.service` whenever
it installs the OPCBridge component on a systemd host. On a separate
Linux witness, run `sudo ./install_witness.sh` from the checkout to register
`opcbridge-quorum@witness.service`. The witness installer sets up the quorum
unit, service account, and dependencies. The installers reuse existing quorum
executables or install missing dependencies from apt when available.
Use matching etcd releases on the two peers and witness.

The installers leave both instances inactive on a fresh install. The
instances expect an enrolled, TLS-configured `etcd.json` in
`/etc/opcbridge-quorum/peer` or `/etc/opcbridge-quorum/witness`. Use the
matching `/var/lib/opcbridge-quorum/peer` or
`/var/lib/opcbridge-quorum/witness` as its absolute data directory.
SCADA enrollment is available for new Linux clusters. Windows witness packaging
and activation from SCADA are still pending.
Use the procedure below to test the native role service with an existing
lab cluster.

### Enroll a new Linux cluster from SCADA

Install the updated OPCBridge core and SCADA on both servers and run the updated
witness installer on the third machine. These installers start the enrollment
service on TCP 2383. Allow that port between the machines during setup.
The two peers and witness also need TCP 2380 between them for quorum.
The two OPCBridge peers need TCP 2381 for their certificate-authenticated setup
and synchronization channel; it starts automatically after enrollment.

From the first server's direct SCADA address, open **Configure Server → Redundancy
→ Set up redundancy**. Check the server and shared addresses. Open the other
server's Redundancy card and select **Show this server's pairing code**. Copy
that code into the first server's enrollment form, enter the witness address, and select **Enroll servers and
witness**.

The other server’s pairing code pins the enrollment service's TLS certificate and authorizes
installation of the member bundle. Only the member's own certificate and key
are sent to each remote machine. The coordinator keeps the prepared cluster
privately so retrying after a partial installation uses the same certificates.
An already-enrolled machine rejects a different bundle. After enrollment,
account setup, activation, and recovery authenticate through the existing
cluster certificates on TCP 2381. They never require the pairing code again,
including after a browser refresh. The completed enrollment code field is
removed from the setup form.

Select **Check quorum** until the card confirms quorum. The **User accounts**
step lists both hostnames and their user/group counts. Choose **Use accounts from**,
enter an administrator username and password from that server, and select
**Use these accounts**. The selected source must use its local directory; this
avoids creating a cycle between central-directory clients. The other server
preserves its local directory and uses the existing central-directory cache and
periodic synchronization. The synchronization credentials are stored in that
server's protected identity-sync configuration, as with the Users panel.

Account setup can also be completed after activation through **Review redundancy
setup** at the shared IP. It works from either active server. After activation,
it creates a temporary shared login and checks that both cores accept it before
unlocking **Set up redundant Workspace**. The verification login is logged out
after the check. Each browser then signs in using the selected directory.

Below the account result, enter the desired shared IP, then select
**Enable redundancy**. The shared IP can be changed here before activation
without enrolling the cluster again.

Activation verifies cluster membership and quorum on both peers and probes
the shared address before configuring either bridge. It confirms the PLC I/O
guard on both bridges before starting roles, shared sessions and HMI screen
synchronization. OPCBridge restarts on both peers during this step. If a step
fails, retry the same shared IP. Once activation has started, changing that
IP requires a separate reconfiguration workflow.

**Check activation** confirms which server holds the role. Open SCADA or HMI
at the shared IP after a role is confirmed. Continue with Workspace setup to
reconcile existing configurations. Account synchronization and shared-login
verification must be complete before the Workspace setup button is available.

The witness accepts initial enrollment without a pairing code. Its bootstrap
HTTPS endpoint uses an unverified certificate during this initial exchange;
use the intended witness address on a trusted setup network. After enrollment,
it rejects different member bundles and accepts identical retries. Quorum
communication uses the enrolled cluster’s authenticated TLS certificates.
A witness serves one cluster.

### Test the native role service on enrolled Linux peers

On both OPCBridge VMs, update the checkout and install the OPCBridge
component with `sudo ./install.sh --components opcbridge`. For an install
using `--no-build`, build the role binary first with
`./redundancy/build.sh` if it is missing or out of date.

Keep the existing etcd and screen-sync processes running. Stop
`simulate-role` on both peers. From each checkout, run:

```sh
sudo ./redundancy/enable_lab_role.sh MEMBER_DIRECTORY SHARED_IPV4 INTERFACE
```

Use the same member directory and shared IP that you used for
`simulate-role`. Supply the interface that carries the shared IP on that
VM, for example `ens33`. The script restarts OPCBridge with its I/O guard
enabled and starts the native role service. It uses the existing local
etcd instance and `etcdctl`. The witness and its simulator can stay as
they are for this test.

Watch the service on both peers with
`sudo journalctl -fu opcbridge-redundancy-role`. Verify a write to the
simulated PLC through the shared IP. Stop the role service on the active
peer with `sudo systemctl stop opcbridge-redundancy-role`. Wait for the
other peer to report active and write a different value through the
same SCADA address. Start the stopped service again with
`sudo systemctl start opcbridge-redundancy-role` and verify that it
returns as standby. Stopping the service leaves the bridge's I/O guard
enabled.

This service replaces the role simulator for the stop/start failover
test. The Python planned-switchover command still requires
`simulate-role`; native planned switchover and enrollment are separate
steps. If the existing etcd processes are started manually, bring them
back up after a reboot so the native role service can confirm quorum.

### Test shared-IP sign-in and logout

Install the updated OPCBridge and SCADA components on both peers. Update
the HMI component as well if testing sign-in from the HMI. On each
previously configured peer, run this from the checkout:

```sh
sudo ./redundancy/enable_lab_role.sh --shared-sessions
```

This reuses the peer's enrollment and shared IP, starts the session
broker, and restarts OPCBridge. Keep the existing etcd processes
running. LMDE3 needs no update.

Use a test account from the same identity directory on both peers. For
example, leave one peer on its Local Directory and use **Users → Identity
Source** on the other peer to select **Central Directory** and sync from
the first peer's regular address. The two account records must agree on
credentials, groups, and permissions. Independently creating users with
the same username and password produces different account records.

1. Sign out of any existing session at the shared IP, then sign in again.
2. Stop the active peer's role service and wait for the standby to take
   over. Verify SCADA still shows you signed in and accepts a fresh write
   to the simulated PLC through the shared IP.
3. Sign out, bring the first role service back, and switch back.
   Verify that SCADA remains signed out.

The opt-in broker uses the existing quorum over a restricted local Unix
socket. It stores a digest of the browser token in etcd. Each peer
checks the account against its current identity directory. Login and
logout through the shared IP require quorum. Logins through the regular
node addresses keep using local sessions.

## Lab overview

This lab runs a standalone etcd member on each of two OPCBridge machines
and one witness machine. It exercises Raft over mutually authenticated TLS.
The status probe only reads cluster state. No OPCBridge services, tag
configuration, IP addresses, or PLC write permissions are modified.

## Prepare the lab

Use three distinct, stable IPv4 addresses on an isolated lab subnet. Allow
TCP 2380 between the three members. Each member's etcd client listener uses
loopback TCP 2379. Use the same etcd version on all three machines. Put
`etcd` and `etcdctl` on PATH from a distribution package or the upstream
release. If using packaged binaries, run these lab instances independently
of any distribution-managed etcd service, since that service can already
occupy the client port.

On a machine with Python 3 and OpenSSL, run the following with the three
actual lab IPs substituted in peer1, peer2, witness order. Keep the generated directory outside the checkout.

```sh
python3 redundancy/lab.py init ~/opcbridge-quorum-lab 192.0.2.11 192.0.2.12 192.0.2.13
```

Transfer each member directory to its matching machine over an authenticated
channel. The directory contains that member's private key. Keep each directory
private to the service operator and leave the CA signing key at the bootstrap
machine. The lab certificates expire after 90 days.

## Start and observe

### Make an existing lab recover after reboot

Install the updated OPCBridge and SCADA components on LMDE1 and LMDE2.
Update the checkout on LMDE3 as well. Close any old foreground etcd and
screen-sync windows once. Keep the enrolled member directories and their
data in place. From the checkout on each VM run:

```sh
sudo python3 redundancy/lab.py boot-services
```

The peers reuse the member directories saved in their native role settings.
The witness discovers its existing bundle in your home directory. If it
finds more than one, pass the correct member directory to `boot-services`.
If the OS package's `etcd.service` owns the port on a dedicated lab VM,
repeat the command with `--replace-package-etcd` to stop and disable that
service and use the enrolled member.

After reboot, open SCADA on either peer's regular address and check its
**Overview** for quorum, active peer and role errors. When quorum and an
active peer are confirmed, the shared IP should load again. Keep the
saved VM addresses stable so etcd can bind after reboot.

With updated OPCBridge, SCADA and screen-sync agents on both peers,
Overview also compares the connections and tags applied by each runtime.
Separately created connections can differ because their IDs are part of
the applied configuration. The comparison reports differences without
copying files or changing peer eligibility.

From the regular SCADA address of the intended destination, an account
with Workspace editing permission can open **Overview → Preview
connection import**. Choose one saved Allen-Bradley EtherNet/IP
connection from the other peer and preview it as a separate connection
or as a replacement. Replacement retains the destination connection's
identity and shows added, removed, and changed tags. The preview scans
saved references on the destination, including HMI, alarms, Flow and
Automation, and lists coverage gaps. After reviewing the preview, click
**Stage import** to put the selected connection and tags in that VM's
Workspace draft. Give a separate import a unique name. If the source or
destination changed, reopen the preview before staging. Review the draft
in Workspace before saving or applying it locally.

From the shared IP, the preview shows both peers side by side and lets
you choose either copy direction. Staging there creates a browser draft
for the selected peer. It stays assigned to that peer across failover.
Destination reference scanning is available when SCADA is serving from
the selected destination. Sign in through the shared IP with Workspace
editing permission on both peers, then use **Apply to Peer 1** or
**Apply to Peer 2** under the staged draft. Older browser drafts must be
restaged. The selected peer compares the current saved connection and
tags to the preview, rejects unrelated pending runtime changes, and
confirms the import after its runtime reload. This lab operation applies
to one peer at a time.

On the shared IP, **Save & Apply** coordinates connection and tag changes.
Its preflight checks both applied revisions and validates the same proposed
connection and tag file changes on each peer. It succeeds only when the
two candidate Workspaces match. Preflight does not save or reload either
peer. To record a plan in quorum, both peers first retain their validated
configuration files in private local storage. The peer that held the active
role throughout validation publishes the revision IDs and operation ID.
Before claiming a vacant role, the role service checks for a committed plan.
If there is one, the local bridge must report the matching applied revision
and be ready for takeover. The role claim also checks that the quorum plan
has not changed. The peer install endpoint checks the quorum decision before
saving the prepared files and requesting a reload. An interrupted file install
resumes from its local journal before drivers load on restart. SCADA reports
success after both peers confirm the applied revision. If confirmation remains
pending, retry **Save & Apply** in the same browser tab with the staged changes.
The last committed revision remains required for takeover while a newer plan
is being prepared. Install the matching bridge, SCADA, role service and sync
agent on both peers before testing coordinated changes.

### Start the lab in foreground terminals

On each machine, open a terminal in its member directory and start etcd in
the foreground. For a restart, use the same directory so etcd can reuse its
persisted member state.

```sh
etcd --config-file etcd.json
```

From another terminal on the same machine, with the repository checked out,
run the check below. Use the absolute path to that machine's member directory.

```sh
python3 redundancy/lab.py status /path/to/member-directory
```

`quorum_read_ok` indicates whether the local member completed a linearizable
read. `raft_leader_id` is the local view of the Raft leader after the read.
The witness can lead Raft. The lab has no OPCBridge active role.

1. Start all three members and check quorum from each VM.
2. Stop the witness using Ctrl+C. Check that each remaining peer can read.
3. Stop one peer. Check that the remaining peer can no longer complete the read.
4. Restart the witness from the same directory. Check that quorum returns.
5. Stop all members, then restart them in different orders. Confirm one member
   cannot complete the read and any connected pair can after election settles.

Windows service packaging and the OPCBridge role controller are pending.
The quorum probe does not validate shared IP takeover or write fencing.

## Simulate the OPCBridge active role

Use the existing etcd processes and member bundles. Install `etcdctl` on
both OPCBridge peers. From the checkout on each peer, open a second terminal
and run this with that peer's member directory:

```sh
python3 redundancy/lab.py simulate-role /path/to/member-directory
```

The two simulated contenders share a single etcd key. Each acquisition is
an atomic transaction that reserves the key under a ten-second lease and
records the last active peer in a separate persistent key. A peer that
cannot confirm quorum reports `unavailable`. The nonpreferred peer waits
five seconds after first seeing a vacant role, giving the last active peer
an opportunity to return. The witness participates in etcd quorum without
running a contender.

1. Start both contenders and check that one reports `active` and the other
   reports `standby`. A fresh lab prefers `peer1`.
2. Stop etcd on the active peer while leaving its contender running. Check that
   it reports `unavailable` and the other peer eventually becomes `active`.
3. Stop all etcd instances and check that neither contender reports `active`.
   Restart the three etcd instances from their original directories. Check
   that the last active peer regains the role when both peers return together.
4. Stop both contenders with Ctrl+C when finished.

The lease and recovery timings are lab defaults. The simulated role does not
grant HMI or PLC control and does not validate fencing.

## Move a test HMI address

Use this mode on an isolated Linux lab with simulated tags. The existing
HMI is reachable at the test IP while that peer owns it, with the same
permissions and controls as at its individual address. This mode does not
fence PLC writes.

1. Reserve an unused IPv4 address on the three VMs' subnet, outside its
   DHCP range. Do not configure it as a static address on either VM.
2. On both peers, install `iputils-arping` and stop the earlier
   `simulate-role` commands with Ctrl+C. Keep all etcd instances running.
3. Start the following command on both peers. Substitute that peer's
   member directory and the **same** shared IPv4 address on both.

```sh
sudo python3 redundancy/lab.py simulate-role /path/to/member-directory --shared-ip 192.0.2.50
```

4. From the VMware host, open `http://<shared-ip>:3000/`. Use distinguishable
   HMI content on the two peers so you can tell which one answered.
5. Stop etcd on the active peer. The address should leave that peer and
   appear on the other peer after it claims the role. Keep the browser
   open to see whether it reconnects on its own.
6. Restart etcd on the former active peer. It should return as standby.
   Ctrl+C on both role commands ends the shared-IP test.

The contender attaches the address with a four-second Linux kernel lifetime
and refreshes it only after a quorum-backed read and lease renewal. On a
clean stop, it removes the address before revoking the lease. If it cannot
remove the address, it lets the address and lease expire. On acquisition it
attempts to announce the new IP-to-MAC mapping using gratuitous ARP.
The VMware network still needs to deliver traffic for the shared address.

HMI content and sessions are local to each peer in this test. The shared URL,
address movement, and browser behavior can be tested independently of screen
or session replication. Production fencing is a separate milestone.

## Compare saved screens on the peers

From either peer, use its existing lab member directory. The command reads
the two fixed HMI addresses from the bundle, so there are no IPs to retype.

```sh
python3 redundancy/lab.py compare-screens /path/to/member-directory
```

Run the comparison after screen saves finish. It reports matching files,
files with different saved contents, and paths found on only one peer.
An unavailable peer produces an error instead of appearing to have no
screens. The command does not download certificates, change screens, or
copy HMI settings or images. It uses the existing HTTP screen API on the
isolated lab network and may read large screen files.

## Replicate a screen save in the lab

Keep all etcd members and both role contenders running. Allow TCP 2381
between the two peers on the isolated lab network. The witness needs no
screen sync process or additional port.

Start the sync command from the checkout on **both** peers in a separate
terminal. Use each peer's existing bundle directory. No `sudo` is needed
when your account can read the member key.

```sh
python3 redundancy/lab.py sync-screens /path/to/member-directory
```

First confirm both peers have the same starting screens with
`compare-screens`. Wait for the standby's **Ready** message. Then edit and
save a label on the active HMI through the shared URL. The standby should
print **Synced**. Rerun the comparison and then switch the active peer to
verify that the saved label appears there.

The standby polls every three seconds and retrieves saved screen data
directly from the active peer over mutually authenticated TLS. It checks the
quorum role and revision before applying a change. The agent records matching
screen revisions in `screen-sync-revisions.json` in the member directory.
This lets a returning standby catch up after an agent restart. If both
copies differ and the standby cannot prove its copy is the last matching
revision, the agent reports a conflict and keeps the standby copy.

To test catch-up, wait for **Ready** while the peers still match. Stop the
standby's sync process or take the standby VM offline, save a label change
on the active HMI, then restart the standby and its sync process from the
same member directory. The active peer needs the witness to retain quorum
while the other peer is offline. Check for **Synced** on the returning peer
and run the comparison again. First-time catch-up of an existing mismatched
screen requires a matching baseline, since older agents did not record one.

This opt-in test handles new and updated screen files. Deletes, images,
and settings are outside this milestone.

### See the result in the HMI editor

With the updated HMI installed and `sync-screens` running on both peers,
save a screen through the shared address. The message beside Save reflects
the exact revision saved. It changes from **Saved · standby sync pending**
to **Saved · synced to standby** after the standby confirms its copy.
A divergent standby file shows **Saved · standby conflict**. The agent
provides this check to the local HMI via loopback TCP 2382. Runtime mode
does not show the message.

### Display pair status on a screen

After rebuilding and installing OPCBridge on both peers, restart both
`sync-screens` agents. The bridge reads the agent summary over loopback
TCP 2382 and publishes it on the `_system` connection as
`System/Redundancy/*`. For example, bind a text display to
`System/Redundancy/ActiveNode` and an indicator to
`System/Redundancy/QuorumOK`. These tags report the last confirmed
lab sample. The HMI editor's per-save message still confirms a specific
revision.

### Test a planned switchover

Run the updated `simulate-role` and `sync-screens` commands on both peers.
Keep etcd and both agents running. Verify the saved screens match and finish
editing before starting the test. From the current active peer's checkout,
run this with its existing bundle directory:

```sh
python3 redundancy/lab.py switchover /path/to/member-directory
```

The command checks quorum and matching standby screens. The standby contender
must acknowledge the request before the active contender withdraws the test
address and releases its lease. Once the standby terminal shows `active`,
check the same HMI URL. The former active terminal should show `standby`.
This can be tested without stopping etcd or either role process.

An unacknowledged request expires without a planned release. If the standby
disappears after acknowledging, the request eventually expires and ordinary
quorum-based recovery resumes. This command operates on the simulated role.
A permission-controlled HMI action and production write fencing are pending.

### Test writes against a simulated PLC

Run the simulator on the witness using its existing member bundle. It needs
the repo checkout and `etcdctl` from `etcd-client`. Allow TCP 2383 from the
two peers to the witness on the lab subnet. Leave the existing etcd and role
processes running.

```sh
python3 redundancy/lab.py simulate-plc /path/to/witness-directory
```

From each peer, run the following with its own member directory.

```sh
python3 redundancy/lab.py test-write /path/to/member-directory 101
python3 redundancy/lab.py test-read /path/to/member-directory
```

The active peer's write should succeed and print its role revision. The
standby's write should be rejected. Save the active peer's revision for the
next check.

1. Stop etcd on the active peer only. Leave its network and the simulator
   running. Wait for the other peer to become active.
2. From the new active peer, write `202` to the register.
3. From the former active peer, repeat the write with a different number
   and append `--revision OLD_REVISION`, substituting the revision from its
   earlier accepted write. Expect a rejection. The explicit revision lets
   that peer send the test request while its local etcd is down.
4. From either peer, read the register. It should still contain `202`.

The simulator authenticates the sender with its certificate and confirms
quorum before proposing a write. It checks both the active peer and role
revision again in the same Raft transaction that changes the test register.
If quorum is lost during a proposed write, a timeout means the result is
unknown. Read the register after quorum returns to check the outcome. The register itself is stored in the lab's etcd cluster.
This demonstrates resource-side fencing with a simulated target. It does not
fence OPCBridge's ordinary writes to actual PLCs.

### Opt in to local PLC dispatch testing

Use an isolated Linux lab with simulated upstream devices. Both bridge
instances must use the updated core and the same local grant path on
their respective hosts. For a throwaway bridge launched in a terminal,
set `OPCBRIDGE_REDUNDANCY_AUTHORITY_FILE=/run/opcbridge-io-grant` in its
environment. The option is off when the environment variable is absent.
A bridge with the option enabled starts with PLC I/O blocked until a
valid grant appears.

Start each peer's usual `simulate-role` command as root and append
`--io-authority-file /run/opcbridge-io-grant`. Keep the existing shared-IP
argument if you are also testing the HMI URL. The per-host grant is valid
for at most four seconds and is refreshed only after a successful active
lease renewal. On normal relinquishment, the controller removes the
grant and waits out its final deadline before releasing its etcd lease.
Keep the simulator reachable from both peers during testing.

This mode gates normal Modbus, EtherNet/IP, and remote OPC UA driver
dispatch in the lab. It cannot stop a previously submitted library
operation from completing or enforce the rule against a faulty host.
PLC data already cached on a standby can still appear in a client.
