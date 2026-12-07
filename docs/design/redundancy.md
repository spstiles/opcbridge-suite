# OPCBridge redundancy

## Scope

Two OPCBridge installations form an active/standby pair on the control
network. One server owns the shared HMI IP, polls PLCs, and accepts operator
writes. Reporting stays local to the server where it is configured. An
independent alarm installation can use direct PLC polling or an OPC UA source
and can have its own failover pair in a later release.

## Quorum and recovery

Each OPCBridge server and the witness hold one vote. Two votes form quorum.
Only a healthy, eligible OPCBridge server can serve the shared IP. The witness
has no active OPCBridge role.

- An active server retains its role while it is healthy and has quorum.
- A server that loses quorum must relinquish its active role.
- Before granting control to any server again, establish that the old grant can
  no longer be used. Quorum alone does not revoke an isolated server's ability
  to reach a PLC.
- After a complete outage, prefer the last confirmed active server during a
  bounded recovery window. Use the configured primary for the initial election.
  A healthy peer can take over if the preferred server misses that window.
- Persist confirmed election state so a restart cannot discard the last-active
  preference or authorize an old grant. A returning peer does not preempt a
  healthy active server.

The quorum model under `tests/redundancy` uses a five-second recovery window
to make its scenarios deterministic. Production timing and the mechanism that
fences shared IP ownership and PLC traffic remain design decisions. The model
receives quorum partitions and proof of revocation as test inputs. It does
not exchange votes, persist state, or manage services.

## Driver request authority

In redundancy mode, both PLC reads and writes require a current active
grant. The local gate starts closed and uses a boot-time deadline so time
spent suspended counts toward grant expiry. When admitting queued work,
capture the election revision. Validate that same revision at driver
dispatch, after any wait for a connection or lifecycle lock. A new grant
does not authorize work queued under an old grant.

A request already sent under a valid grant may finish and report its
result. Discard an unsent queue entry once its grant expires or is
revoked. If a sent write loses its reply, report the outcome as unknown
and do not replay it on the newly active peer. Any follow-up read or
additional write still needs current authority.

The isolated Linux lab can opt in to an expiring local grant published
by the role process. The core checks it at driver dispatch, and queued
logic writes carry the original grant. The role process waits for the
last local deadline before releasing its cluster lease normally. Standby
value presentation and production service configuration are still pending.
The local check relies on the host and drivers obeying the gate. External fencing remains the protection against a
faulty node that continues transmitting.

## Witness delivery and VM testing

Ship the same witness protocol as a standalone service for Linux (systemd)
and Windows (Windows Service). Linux should support a witness-only suite
installation and offline bundle. Windows should have a standalone installer.
Enrollment must verify the witness identity and connectivity from both
servers. The service starts at boot and must retain the state required to
resume voting safely after a restart.

Use two OPCBridge VMs and a witness on the same isolated test subnet.
Give each a stable address. Reserve a separate unused address outside the DHCP pool for the
future shared IP. During isolation tests, keep the active VM able to reach
the simulated PLC where possible. This tests whether fencing works even
when losing the cluster network leaves the PLC network reachable.

The [quorum lab](../../redundancy/README.md) uses three standalone etcd
members to exercise voting over authenticated network connections.

The first VM milestone is installation, enrollment, and read-only visibility
into membership and election decisions. Test each host reboot, witness loss,
active loss, and total isolation with staggered recovery. Then test shared IP
movement, browser reconnect, and write fencing using simulated tags before
connecting to live equipment.

Run the current policy scenarios with:

```sh
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tests/redundancy -v
```
