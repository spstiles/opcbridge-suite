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
LEASE_SECONDS = 10
RECOVERY_SECONDS = 5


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


def simulated_role(directory, etcdctl, shared_ip=None):
    member, request = local_client(directory, etcdctl)
    if member not in MEMBERS[:2]:
        raise ValueError("Run the simulated role on an OPCBridge peer.")

    if shared_ip is not None:
        from shared_ip import SharedIP
        shared_ip = SharedIP(shared_ip)

    lease = None
    vacant_since = None
    previous = None

    def checked(*args, input_text=None):
        result = request(*args, input_text=input_text)
        if result.returncode:
            raise ConnectionError(result.stderr.strip())
        return json.loads(result.stdout)

    def announce(role, active=None, preferred=None):
        nonlocal previous
        state = (role, active, preferred)
        if state != previous:
            print(json.dumps({"member": member, "simulated_role": role,
                              "active": active, "preferred": preferred,
                              **({"shared_ip": shared_ip.address if role == "active" else None}
                                 if shared_ip else {})}), flush=True)
            previous = state

    def renew(lease_id):
        started = time.monotonic()
        renewal = checked("lease", "keep-alive", "--once", f"{lease_id:x}")
        ttl = int(renewal.get("TTL", 0))
        if ttl <= 0:
            raise ConnectionError("Simulated role lease expired.")
        if shared_ip:
            shared_ip.refresh(started + ttl - 1)

    def revoke(lease_id):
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
                records = {
                    base64.b64decode(item["key"]).decode(): item
                    for item in checked("get", ROLE_PREFIX, "--prefix", "--consistency=l").get("kvs", [])
                }
                active = records.get(ACTIVE_KEY, {})
                last = records.get(LAST_ACTIVE_KEY, {})
                owner = base64.b64decode(active.get("value", "")).decode() or None
                preferred = base64.b64decode(last.get("value", "")).decode() or MEMBERS[0]
                if owner:
                    vacant_since = None
                    if lease is not None and int(active.get("lease", 0)) == lease:
                        renew(lease)
                        announce("active", owner, preferred)
                    else:
                        if shared_ip:
                            shared_ip.withdraw()
                        lease = None
                        announce("standby", owner, preferred)
                else:
                    if shared_ip:
                        shared_ip.withdraw()
                    lease = None
                    now = time.monotonic()
                    if vacant_since is None:
                        vacant_since = now
                    if member == preferred or now - vacant_since >= RECOVERY_SECONDS:
                        grant = checked("lease", "grant", str(LEASE_SECONDS))
                        lease = int(grant["ID"])
                        revision = int(last.get("mod_revision", 0))
                        transaction = (
                            f'create("{ACTIVE_KEY}") = "0"\n'
                            f'mod("{LAST_ACTIVE_KEY}") = "{revision}"\n\n'
                            f'put {ACTIVE_KEY} {member} --lease={lease:x}\n'
                            f'put {LAST_ACTIVE_KEY} {member}\n\n\n'
                        )
                        if checked("txn", input_text=transaction).get("succeeded"):
                            if shared_ip:
                                renew(lease)
                            announce("active", member, member)
                        else:
                            revoke(lease)
                            lease = None
                            vacant_since = None
                    else:
                        announce("waiting", preferred=preferred)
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
    check = commands.add_parser("status", help="Read local Raft status and test for quorum")
    check.add_argument("directory", type=Path)
    check.add_argument("--etcdctl", default="etcdctl")
    role = commands.add_parser("simulate-role", help="Run the lab-only active role on one peer")
    role.add_argument("directory", type=Path)
    role.add_argument("--etcdctl", default="etcdctl")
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
        if args.action == "simulate-role":
            return simulated_role(args.directory, args.etcdctl, args.shared_ip)
        if args.action == "compare-screens":
            from screen_sync import compare_screens
            return compare_screens(args.directory, args.port)
        if args.action == "sync-screens":
            from screen_sync import run_screen_sync
            _, request = local_client(args.directory, args.etcdctl)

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

            return run_screen_sync(args.directory, args.port, read_cluster, args.status_port)
        return status(args.directory, args.etcdctl)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(getattr(error, "stderr", None) or str(error), file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
