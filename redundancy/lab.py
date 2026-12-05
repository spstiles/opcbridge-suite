#!/usr/bin/env python3
"""Bootstrap and inspect a three-member, read-only OPCBridge quorum lab."""

import argparse
import ipaddress
import json
import os
from pathlib import Path
import subprocess
import sys
import uuid


MEMBERS = ("peer1", "peer2", "witness")
PEER_PORT = 2380
CLIENT_URL = "https://127.0.0.1:2379"
PROBE_KEY = "/opcbridge/lab/quorum-probe"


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


def status(directory, etcdctl):
    config = json.loads((directory / "etcd.json").read_text(encoding="utf-8"))
    command = [etcdctl, f"--endpoints={config['listen-client-urls']}", "--cacert=ca.crt",
               "--cert=member.crt", "--key=member.key", "--dial-timeout=2s",
               "--command-timeout=3s", "--write-out=json"]
    env = {key: value for key, value in os.environ.items() if not key.startswith("ETCDCTL_")}
    env["ETCDCTL_API"] = "3"

    def request(*args):
        return subprocess.run([*command, *args], cwd=directory, check=False,
                              capture_output=True, text=True, env=env, timeout=5)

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
        "member": config["name"],
        "quorum_read_ok": has_quorum,
        "raft_leader_id": str(status_info["leader"]) if has_quorum and status_info.get("leader") else None,
    }
    if not has_quorum:
        result["error"] = probe.stderr.strip()
    print(json.dumps(result, indent=2))
    return 0 if has_quorum else 1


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
        return status(args.directory, args.etcdctl)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(getattr(error, "stderr", None) or str(error), file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
