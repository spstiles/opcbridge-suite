# Three-node quorum lab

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
