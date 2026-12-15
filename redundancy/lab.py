#!/usr/bin/env python3
"""Bootstrap and inspect a three-member OPCBridge redundancy lab."""

import argparse
import base64
import ipaddress
import json
import os
from pathlib import Path
import subprocess
import sys
import time
import uuid


MEMBERS = ("peer1", "peer2", "witness")
PEER_PORT = 2380
CLIENT_URL = "https://127.0.0.1:2379"
PROBE_KEY = "/opcbridge/lab/quorum-probe"
ROLE_PREFIX = "/opcbridge/lab/role/"
ACTIVE_KEY = ROLE_PREFIX + "active"
LAST_ACTIVE_KEY = ROLE_PREFIX + "last-active"
HANDOFF_KEY = ROLE_PREFIX + "handoff"
HANDOFF_ACK_KEY = ROLE_PREFIX + "handoff-ack"
LEASE_SECONDS = 10
RECOVERY_SECONDS = 5
HANDOFF_SECONDS = 25
TEST_REGISTER_KEY = "/opcbridge/lab/test-plc/register"


def openssl(*args, directory):
    subprocess.run(["openssl", *args], cwd=directory, check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, text=True)


def save_json(path, value):
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def initialize(directory, addresses):
    if len(set(addresses)) != len(MEMBERS):
        raise ValueError("Each member needs a different IPv4 address.")
    if any(a.is_unspecified or a.is_multicast or a.is_loopback for a in addresses):
        raise ValueError("Use each member's VM network address.")
    os.umask(0o077)
    directory.mkdir(mode=0o700)
    openssl("req", "-x509", "-newkey", "rsa:3072", "-nodes", "-sha256",
            "-days", "365", "-subj", "/CN=OPCBridge quorum lab CA",
            "-addext", "basicConstraints=critical,CA:TRUE", "-addext",
            "keyUsage=critical,keyCertSign,cRLSign", "-keyout", "ca.key",
            "-out", "ca.crt", directory=directory)
    urls = {name: f"https://{address}:{PEER_PORT}" for name, address in zip(MEMBERS, addresses)}
    initial_cluster = ",".join(f"{name}={url}" for name, url in urls.items())
    token = f"opcbridge-lab-{uuid.uuid4()}"
    for name, address in zip(MEMBERS, addresses):
        bundle = directory / name
        bundle.mkdir(mode=0o700)
        openssl("req", "-new", "-newkey", "rsa:2048", "-nodes", "-subj",
                f"/CN={name}", "-keyout", f"{name}/member.key",
                "-out", f"{name}.csr", directory=directory)
        extensions = directory / f"{name}.extensions"
        extensions.write_text(
            "basicConstraints=critical,CA:FALSE\n"
            "keyUsage=critical,digitalSignature,keyEncipherment\n"
            "extendedKeyUsage=serverAuth,clientAuth\n"
            f"subjectAltName=IP:{address},IP:127.0.0.1\n", encoding="utf-8")
        openssl("x509", "-req", "-in", f"{name}.csr", "-CA", "ca.crt",
                "-CAkey", "ca.key", "-CAcreateserial", "-out", f"{name}/member.crt",
                "-days", "90", "-sha256", "-extfile", extensions.name, directory=directory)
        extensions.unlink()
        (directory / f"{name}.csr").unlink()
        (bundle / "ca.crt").write_bytes((directory / "ca.crt").read_bytes())
        tls = {"cert-file": "member.crt", "key-file": "member.key",
               "trusted-ca-file": "ca.crt", "client-cert-auth": True}
        save_json(bundle / "etcd.json", {
            "name": name,
            "data-dir": "data",
            "listen-peer-urls": urls[name],
            "initial-advertise-peer-urls": urls[name],
            "listen-client-urls": CLIENT_URL,
            "advertise-client-urls": CLIENT_URL,
            "initial-cluster": initial_cluster,
            "initial-cluster-state": "new",
            "initial-cluster-token": token,
            "client-transport-security": tls,
            "peer-transport-security": tls,
        })
    print("Created three member directories. Copy only the matching directory to each VM.")


def local_client(directory, etcdctl):
    config = json.loads((directory / "etcd.json").read_text(encoding="utf-8"))
    command = [etcdctl, f"--endpoints={config['listen-client-urls']}", "--cacert=ca.crt",
               "--cert=member.crt", "--key=member.key", "--dial-timeout=2s",
               "--command-timeout=3s", "--write-out=json"]
    env = {key: value for key, value in os.environ.items() if not key.startswith("ETCDCTL_")}
    env["ETCDCTL_API"] = "3"

    def request(*args, input_text=None):
        return subprocess.run([*command, *args], cwd=directory, check=False,
                              capture_output=True, text=True, env=env, timeout=5, input=input_text)

    return config["name"], request


def status(directory, etcdctl):
    member, request = local_client(directory, etcdctl)
    # A local status response can contain a stale leader. First require a
    # linearizable read, then sample local status for the current leader ID.
    probe = request("get", PROBE_KEY, "--consistency=l")
    has_quorum = probe.returncode == 0
    status_info = {}
    if has_quorum:
        endpoint = request("endpoint", "status")
        if endpoint.returncode == 0:
            status_info = json.loads(endpoint.stdout)[0]["Status"]
    result = {
        "member": member,
        "quorum_read_ok": has_quorum,
        "raft_leader_id": str(status_info["leader"]) if has_quorum and status_info.get("leader") else None,
    }
    if not has_quorum:
        result["error"] = probe.stderr.strip()
    print(json.dumps(result, indent=2))
    return 0 if has_quorum else 1


def checked_etcd(request, *args, input_text=None):
    result = request(*args, input_text=input_text)
    if result.returncode:
        raise ConnectionError(result.stderr.strip())
    return json.loads(result.stdout)


def read_role_records(request):
    result = checked_etcd(request, "get", ROLE_PREFIX, "--prefix", "--consistency=l")
    return {base64.b64decode(item["key"]).decode(): item for item in result.get("kvs", [])}


def record_value(record):
    return base64.b64decode(record.get("value", "")).decode()


def role_transaction(request, compares, changes):
    body = "\n".join(compares) + "\n\n" + "\n".join(changes) + "\n\n\n"
    return checked_etcd(request, "txn", input_text=body).get("succeeded", False)


def record_revision(key, record):
    return f'mod("{key}") = "{int(record.get("mod_revision", 0))}"'


def screen_sync_ready(status_port, member, active):
    from urllib.request import ProxyHandler, build_opener

    opener = build_opener(ProxyHandler({}))
    try:
        with opener.open(f"http://127.0.0.1:{status_port}/summary", timeout=3) as response:
            summary = json.load(response)
    except (OSError, ValueError):
        return False
    return (
        summary.get("quorum_ok") and summary.get("active_node") == member
        and summary.get("revision") == active["mod_revision"]
        and summary.get("standby_reachable") and summary.get("screen_sync_state") == "synced"
    )


def planned_switchover(directory, etcdctl, status_port):
    member, request = local_client(directory, etcdctl)
    if member not in MEMBERS[:2]:
        raise ValueError("Request the switchover from the active OPCBridge peer.")
    target = next(peer for peer in MEMBERS[:2] if peer != member)
    active = read_role_records(request).get(ACTIVE_KEY, {})
    if record_value(active) != member:
        raise ValueError("Request the switchover from the active OPCBridge peer.")

    if not screen_sync_ready(status_port, member, active):
        raise ValueError("Switchover requires confirmed quorum and matching standby screens.")

    grant = checked_etcd(request, "lease", "grant", str(HANDOFF_SECONDS))
    deadline = time.monotonic() + HANDOFF_SECONDS + LEASE_SECONDS
    lease_id = int(grant["ID"])
    requested = False
    try:
        requested = role_transaction(request, [
            record_revision(ACTIVE_KEY, active), record_revision(HANDOFF_KEY, {})
        ], [f'put {HANDOFF_KEY} {target}:{active["mod_revision"]} --lease={lease_id:x}'])
        if not requested:
            raise ValueError("The active role changed or a switchover is already pending.")
        print(f"Requested switchover to {target}; waiting for the standby to acknowledge.", flush=True)
        while time.monotonic() < deadline:
            records = read_role_records(request)
            if record_value(records.get(ACTIVE_KEY, {})) == target:
                print(f"Switchover complete: {target} holds the simulated role.")
                return 0
            if HANDOFF_KEY not in records and record_value(records.get(ACTIVE_KEY, {})) == member:
                break
            time.sleep(1)
        raise ValueError("Switchover did not complete. Check both role terminals.")
    finally:
        if not requested:
            request("lease", "revoke", f"{lease_id:x}")


def simulated_role(directory, etcdctl, shared_ip=None, status_port=2382, io_authority_file=None):
    member, request = local_client(directory, etcdctl)
    if member not in MEMBERS[:2]:
        raise ValueError("Run the simulated role on an OPCBridge peer.")

    if shared_ip is not None:
        from shared_ip import SharedIP
        shared_ip = SharedIP(shared_ip)

    grant_file = None
    if io_authority_file is not None:
        from io_grant import IoGrant, boot_ms
        grant_file = IoGrant(io_authority_file)

    lease = None
    vacant_since = None
    previous = None

    def announce(role, active=None, preferred=None):
        nonlocal previous
        state = (role, active, preferred)
        if state != previous:
            print(json.dumps({"member": member, "simulated_role": role,
                              "active": active, "preferred": preferred,
                              **({"shared_ip": shared_ip.address if role == "active" else None}
                                 if shared_ip else {})}), flush=True)
            previous = state

    def renew(lease_id, revision):
        started = time.monotonic()
        boot_started = boot_ms() if grant_file else 0
        renewal = checked_etcd(request, "lease", "keep-alive", "--once", f"{lease_id:x}")
        ttl = int(renewal.get("TTL", 0))
        if ttl <= 0:
            raise ConnectionError("Simulated role lease expired.")
        if shared_ip:
            shared_ip.refresh(started + ttl - 1)
        if grant_file:
            grant_file.publish(revision, boot_started + (ttl - 1) * 1000)

    def revoke(lease_id):
        if grant_file:
            grant_file.withdraw()
        if shared_ip and not shared_ip.withdraw():
            return
        if lease_id is not None:
            try:
                request("lease", "revoke", f"{lease_id:x}")
            except subprocess.TimeoutExpired:
                pass  # The lab lease expires without keepalives.

    try:
        while True:
            try:
                records = read_role_records(request)
                active = records.get(ACTIVE_KEY, {})
                last = records.get(LAST_ACTIVE_KEY, {})
                handoff = records.get(HANDOFF_KEY, {})
                ack = records.get(HANDOFF_ACK_KEY, {})
                owner = record_value(active)
                preferred = record_value(last) or MEMBERS[0]
                target, _, source_revision = record_value(handoff).partition(":")
                if target not in MEMBERS[:2]:
                    target = ""
                handoff_from_owner = target and owner != target and source_revision == str(active.get("mod_revision"))
                if owner:
                    vacant_since = None
                    if lease is not None and int(active.get("lease", 0)) == lease:
                        if handoff_from_owner and record_value(ack) == record_value(handoff):
                            revoke(lease)
                            lease = None
                            announce("releasing", preferred=target)
                        else:
                            renew(lease, int(active["mod_revision"]))
                            announce("active", owner, preferred)
                    else:
                        if grant_file and grant_file.expires:
                            grant_file.withdraw()
                        if shared_ip:
                            shared_ip.withdraw()
                        lease = None
                        if (
                            handoff_from_owner and target == member and record_value(ack) != record_value(handoff)
                            and screen_sync_ready(status_port, owner, active)
                        ):
                            role_transaction(request, [
                                record_revision(ACTIVE_KEY, active), record_revision(HANDOFF_KEY, handoff)
                            ], [f'put {HANDOFF_ACK_KEY} {record_value(handoff)} --lease={int(handoff["lease"]):x}'])
                        announce("standby", owner, preferred)
                else:
                    if grant_file and grant_file.expires:
                        grant_file.withdraw()
                    if shared_ip:
                        shared_ip.withdraw()
                    lease = None
                    now = time.monotonic()
                    if vacant_since is None:
                        vacant_since = now
                    handoff_ready = target and record_value(ack) == record_value(handoff)
                    eligible = (member == target) if handoff_ready else (
                        member == preferred or now - vacant_since >= RECOVERY_SECONDS
                    )
                    if eligible:
                        grant = checked_etcd(request, "lease", "grant", str(LEASE_SECONDS))
                        lease = int(grant["ID"])
                        compares = [record_revision(ACTIVE_KEY, {}), record_revision(LAST_ACTIVE_KEY, last),
                                    record_revision(HANDOFF_KEY, handoff), record_revision(HANDOFF_ACK_KEY, ack)]
                        changes = [f"put {ACTIVE_KEY} {member} --lease={lease:x}", f"put {LAST_ACTIVE_KEY} {member}"]
                        if handoff:
                            changes.extend([f"del {HANDOFF_KEY}", f"del {HANDOFF_ACK_KEY}"])
                        if role_transaction(request, compares, changes):
                            if shared_ip or grant_file:
                                confirmed = read_role_records(request).get(ACTIVE_KEY, {})
                                if int(confirmed.get("lease", 0)) != lease:
                                    raise ConnectionError("The acquired active role could not be confirmed.")
                                renew(lease, int(confirmed["mod_revision"]))
                            announce("active", member, member)
                        else:
                            revoke(lease)
                            lease = None
                            vacant_since = None
                    else:
                        announce("waiting", preferred=target if handoff_ready else preferred)
            except (ConnectionError, subprocess.TimeoutExpired):
                # Do not renew after a failed read. A fresh transaction is
                # required to acquire a role after the existing lease is gone.
                announce("unavailable")
                revoke(lease)
                lease = None
                vacant_since = None
            time.sleep(1)
    except KeyboardInterrupt:
        return 0
    finally:
        revoke(lease)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="action", required=True)
    init = commands.add_parser("init", help="Generate a new lab CA and member bundles")
    init.add_argument("directory", type=Path)
    init.add_argument("addresses", nargs="*", type=ipaddress.IPv4Address,
                      metavar="IP", help="Addresses in peer1, peer2, witness order")
    for name in MEMBERS:
        init.add_argument(f"--{name}", type=ipaddress.IPv4Address)
    boot = commands.add_parser("boot-services", help="Register saved lab processes for automatic startup")
    boot.add_argument("directory", type=Path, nargs="?")
    boot.add_argument("--replace-package-etcd", action="store_true")
    boot.add_argument("--dry-run", action="store_true")
    check = commands.add_parser("status", help="Read local Raft status and test for quorum")
    check.add_argument("directory", type=Path)
    check.add_argument("--etcdctl", default="etcdctl")
    role = commands.add_parser("simulate-role", help="Run the lab-only active role on one peer")
    role.add_argument("directory", type=Path)
    role.add_argument("--etcdctl", default="etcdctl")
    role.add_argument("--io-authority-file", type=Path, help="Publish a local PLC I/O grant for the isolated lab")
    role.add_argument("--status-port", type=int, default=2382, help="Loopback screen sync status port")
    role.add_argument("--shared-ip", type=ipaddress.IPv4Address,
                      help="Move an unused IPv4 test address between Linux peers")
    compare = commands.add_parser("compare-screens", help="Compare saved screens on both HMI peers")
    compare.add_argument("directory", type=Path, help="Any existing lab member directory")
    compare.add_argument("--port", type=int, default=3000, help="HMI port on both peers")
    sync = commands.add_parser("sync-screens", help="Follow active peer screen saves in the lab")
    sync.add_argument("directory", type=Path)
    sync.add_argument("--port", type=int, default=3000, help="Local HMI port")
    sync.add_argument("--etcdctl", default="etcdctl")
    sync.add_argument("--status-port", type=int, default=2382, help="Loopback HMI status port")
    switch = commands.add_parser("switchover", help="Request a planned lab switchover from the active peer")
    switch.add_argument("directory", type=Path)
    switch.add_argument("--etcdctl", default="etcdctl")
    switch.add_argument("--status-port", type=int, default=2382)
    plc = commands.add_parser("simulate-plc", help="Serve a fenced test register on the witness")
    plc.add_argument("directory", type=Path)
    plc.add_argument("--etcdctl", default="etcdctl")
    write = commands.add_parser("test-write", help="Write to the simulated PLC using the peer certificate")
    write.add_argument("directory", type=Path)
    write.add_argument("value", type=int)
    write.add_argument("--revision", type=int, help="Replay a previously reported role revision")
    write.add_argument("--etcdctl", default="etcdctl")
    read = commands.add_parser("test-read", help="Read the simulated PLC test register")
    read.add_argument("directory", type=Path)
    args = parser.parse_args()
    try:
        if args.action == "init":
            named = [args.peer1, args.peer2, args.witness]
            if args.addresses:
                if len(args.addresses) != len(MEMBERS) or any(named):
                    init.error("Enter three IPs in peer1, peer2, witness order, or use the three named flags.")
                addresses = args.addresses
            else:
                if not all(named):
                    init.error("Enter three IPs in peer1, peer2, witness order, or use --peer1, --peer2, and --witness.")
                addresses = named
            initialize(args.directory, addresses)
            return 0
        if args.action == "boot-services":
            from boot_services import boot_services
            return boot_services(args.directory, args.replace_package_etcd, args.dry_run)
        if args.action == "simulate-role":
            return simulated_role(args.directory, args.etcdctl, args.shared_ip, args.status_port, args.io_authority_file)
        if args.action == "switchover":
            return planned_switchover(args.directory, args.etcdctl, args.status_port)
        if args.action == "compare-screens":
            from screen_sync import compare_screens
            return compare_screens(args.directory, args.port)
        if args.action == "simulate-plc":
            from simulated_plc import serve_register
            member, request = local_client(args.directory, args.etcdctl)
            if member != "witness":
                raise ValueError("Run the simulated PLC with the witness bundle.")

            def read_register():
                try:
                    result = checked_etcd(request, "get", TEST_REGISTER_KEY, "--consistency=l")
                except subprocess.TimeoutExpired as error:
                    raise ConnectionError("Timed out checking quorum.") from error
                rows = result.get("kvs", [])
                return int(record_value(rows[0])) if rows else None

            def write_register(peer, revision, value):
                try:
                    active = read_role_records(request).get(ACTIVE_KEY, {})
                    if record_value(active) != peer or int(active.get("mod_revision", 0)) != revision:
                        return False
                    # The protected test register and role predicate are in one
                    # quorum transaction. There is no check-then-write gap.
                    return role_transaction(request, [
                        f'value("{ACTIVE_KEY}") = "{peer}"',
                        record_revision(ACTIVE_KEY, {"mod_revision": revision}),
                    ], [f"put {TEST_REGISTER_KEY} {value}"])
                except subprocess.TimeoutExpired as error:
                    raise ConnectionError("Write confirmation timed out.") from error

            return serve_register(args.directory, read_register, write_register)
        if args.action in ("test-read", "test-write"):
            from simulated_plc import access_register
            if args.action == "test-read":
                return access_register(args.directory)
            revision = args.revision
            if revision is None:
                _, request = local_client(args.directory, args.etcdctl)
                active = read_role_records(request).get(ACTIVE_KEY, {})
                if not active:
                    raise ValueError("There is no active role to use for this test.")
                revision = int(active["mod_revision"])
            return access_register(args.directory, args.value, revision)
        if args.action == "sync-screens":
            from screen_sync import run_screen_sync
            member, request = local_client(args.directory, args.etcdctl)

            def read_cluster():
                try:
                    result = request("get", ACTIVE_KEY, "--consistency=l")
                except subprocess.TimeoutExpired:
                    return False, None
                if result.returncode:
                    return False, None
                rows = json.loads(result.stdout).get("kvs", [])
                if not rows:
                    return True, None
                row = rows[0]
                return True, (base64.b64decode(row["value"]).decode(), row["mod_revision"])

            from workspace_plan import (PLAN_KEY, commit_workspace_plan, complete_workspace_plan,
                                        read_workspace_plan, record_workspace_plan)

            def workspace_plans(intent=None, action="prepare"):
                records = read_role_records(request)
                if intent is None:
                    return read_workspace_plan(records.get(PLAN_KEY))
                txn = lambda compares, changes: role_transaction(request, compares, changes)
                if action == "complete":
                    return complete_workspace_plan(intent["operation_id"], records, txn)
                if action == "commit":
                    plan = read_workspace_plan(records.get(PLAN_KEY))
                    if not plan or plan["operation_id"] != intent["operation_id"]:
                        raise RuntimeError("The Workspace proposal changed. Prepare the change again.")
                    return commit_workspace_plan(plan, member, ACTIVE_KEY, records, txn)
                return record_workspace_plan(intent, member, ACTIVE_KEY, records, txn)

            return run_screen_sync(args.directory, args.port, read_cluster, args.status_port,
                                   workspace_plans=workspace_plans)
        return status(args.directory, args.etcdctl)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(getattr(error, "stderr", None) or str(error), file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
