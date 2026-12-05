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
actual lab IPs substituted. Keep the generated directory outside the checkout.

```sh
python3 redundancy/lab.py init ~/opcbridge-quorum-lab \
  --peer1 <peer1-ip> --peer2 <peer2-ip> --witness <witness-ip>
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
The lab does not validate last-active preference, shared IP takeover, or
write fencing over the network.
