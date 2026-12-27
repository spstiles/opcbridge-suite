"""Activate an enrolled pair only after both bridges enforce the I/O guard."""
import hashlib
import ipaddress
import json
import os
from pathlib import Path
import subprocess
import time
from urllib.parse import urlsplit
from urllib.request import ProxyHandler, build_opener

import enrollment

PREFIX = Path(__file__).resolve().parents[2]
DROPINS = Path("/etc/systemd/system/opcbridge.service.d")
ROLE_UNIT = "opcbridge-redundancy-role.service"


def cluster_identity():
    config = json.loads((enrollment.ROOT / "peer/etcd.json").read_text())
    material = {
        "ca": (enrollment.ROOT / "peer/ca.crt").read_text(),
        "members": config["initial-cluster"],
        "token": config["initial-cluster-token"],
    }
    return hashlib.sha256(json.dumps(material, sort_keys=True).encode()).hexdigest(), config


def activation_plan(body):
    identity, config = cluster_identity()
    if body["cluster_identity"] != identity:
        raise ValueError("This machine belongs to another quorum cluster.")
    if not enrollment.enrollment_status("peer")["quorum"]:
        raise ValueError("Confirm quorum before enabling redundancy.")
    shared = ipaddress.IPv4Address(body["shared_address"])
    members = dict(item.split("=", 1) for item in config["initial-cluster"].split(","))
    addresses = [ipaddress.IPv4Address(urlsplit(url).hostname) for url in members.values()]
    if shared.is_loopback or shared.is_multicast or shared.is_unspecified or shared in addresses:
        raise ValueError("Choose an unused shared IP, distinct from all three members.")
    local = ipaddress.IPv4Address(urlsplit(config["listen-peer-urls"]).hostname)
    interfaces = json.loads(enrollment.command("ip", "-j", "-4", "address", "show"))
    matches = [(interface["ifname"], row) for interface in interfaces
               for row in interface.get("addr_info", []) if row["local"] == str(local)]
    if len(matches) != 1:
        raise ValueError("Could not identify this server's enrolled network interface.")
    interface, row = matches[0]
    network = ipaddress.IPv4Network(f'{local}/{row["prefixlen"]}', strict=False)
    if shared not in network or shared in (network.network_address, network.broadcast_address):
        raise ValueError("The shared IP must be a usable address on the enrolled network.")
    if not interface or any(char not in "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-" for char in interface):
        raise ValueError("Unsupported network interface name.")
    state_path = enrollment.ROOT / "enrollment/activation.json"
    previous = json.loads(state_path.read_text()) if state_path.exists() else None
    if previous and previous["shared_address"] != str(shared):
        raise ValueError("Activation has already started with another shared IP. Finish that setup before changing it.")
    for name in ("opcbridge.service", ROLE_UNIT, "opcbridge-redundancy-sessions.service"):
        enrollment.command("systemctl", "cat", name)
    if not (PREFIX / "lib/redundancy/enable_lab_role.sh").is_file():
        raise ValueError("Install the updated OPCBridge core before activation.")
    return {"shared_address": str(shared), "interface": interface,
            "cluster_identity": identity, "member": config["name"]}, previous


def guard_ready():
    try:
        opener = build_opener(ProxyHandler({}))
        with opener.open("http://127.0.0.1:8080/redundancy/workspace-revision", timeout=1) as response:
            return response.status == 200 and bool(json.load(response).get("digest"))
    except (OSError, ValueError):
        return False


def persist_text(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(".tmp")
    with temporary.open("w") as output:
        output.write(text)
        output.flush()
        os.fsync(output.fileno())
    temporary.replace(path)
    descriptor = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


def prepare_activation(body):
    plan, previous = activation_plan(body)
    hostnames = body.get("hostnames")
    if hostnames is not None:
        if set(hostnames) != {"peer1", "peer2", "witness"} or any(
                not isinstance(value, str) or not value or len(value) > 255 or
                any(ord(char) < 32 for char in value) for value in hostnames.values()):
            raise ValueError("Invalid hostnames for the enrolled members.")
        enrollment.atomic_json(enrollment.ROOT / "member-names.json", hostnames)
        (enrollment.ROOT / "member-names.json").chmod(0o644)
    if previous and guard_ready():
        return {"ok": True, "guarded": True, **plan}
    interface = plan["interface"]
    shared = plan["shared_address"]
    # Do this before installing the guard or stopping any working service.
    try:
        enrollment.command("arping", "-D", "-q", "-I", interface, "-c", "2", "-w", "3", shared)
    except subprocess.CalledProcessError:
        raise ValueError("The shared IP answered an address probe. Choose an unused address.")
    enrollment.atomic_json(enrollment.ROOT / "enrollment/activation.json", {**plan, "phase": "guarding"})
    enrollment.command("systemctl", "stop", ROLE_UNIT)
    persist_text(DROPINS / "30-redundancy-lab.conf",
                 "[Service]\nEnvironment=OPCBRIDGE_REDUNDANCY_AUTHORITY_FILE=/run/opcbridge-io-grant\n")
    enrollment.command("systemctl", "daemon-reload")
    enrollment.command("systemctl", "restart", "opcbridge.service")
    for _ in range(15):
        if guard_ready():
            enrollment.atomic_json(enrollment.ROOT / "enrollment/activation.json", {**plan, "phase": "guarded"})
            return {"ok": True, "guarded": True, **plan}
        time.sleep(1)
    raise ValueError("The bridge restarted, but its I/O guard could not be confirmed. Retry Enable redundancy.")


def start_activation(body):
    plan, previous = activation_plan(body)
    if not previous or not guard_ready():
        raise ValueError("Both bridges must have their I/O guards prepared before roles start.")
    if previous["phase"] == "enabled":
        enrollment.command("systemctl", "start", ROLE_UNIT)
        return {"ok": True, **plan}
    # This script is also used by the existing, tested lab activation path.
    enrollment.command("bash", str(PREFIX / "lib/redundancy/enable_lab_role.sh"),
                       str(enrollment.ROOT / "peer"), plan["shared_address"], plan["interface"], "--shared-sessions",
                       timeout=90)
    sync_unit = Path("/etc/systemd/system/opcbridge-lab-screen-sync.service")
    persist_text(sync_unit, f"""[Unit]
Description=OPCBridge redundant HMI synchronization
Wants=network-online.target opcbridge-quorum@peer.service
After=network-online.target opcbridge-quorum@peer.service opcbridge.service

[Service]
Type=exec
Environment=PATH=/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
ExecStart=/usr/bin/python3 "{PREFIX}/lib/redundancy/lab.py" sync-screens /etc/opcbridge-quorum/peer
Restart=on-failure
RestartSec=3
UMask=0077

[Install]
WantedBy=multi-user.target
""")
    enrollment.command("systemctl", "daemon-reload")
    enrollment.command("systemctl", "enable", "--now", sync_unit.name)
    enrollment.atomic_json(enrollment.ROOT / "enrollment/activation.json", {**plan, "phase": "enabled"})
    return {"ok": True, **plan}


def activate_cluster(body):
    plan_path = enrollment.ROOT / "enrollment/plan.json"
    if not plan_path.exists():
        raise ValueError("Enable redundancy from the server that enrolled the cluster.")
    saved = json.loads(plan_path.read_text())
    local_address, other_address, witness_address, _old_shared = saved["addresses"]
    identity, config = cluster_identity()
    if config["name"] != "peer1":
        raise ValueError("Enable redundancy from the server that enrolled the cluster.")
    accounts_path = enrollment.ROOT / "enrollment/accounts.json"
    if not accounts_path.exists():
        raise ValueError("Choose and synchronize the user account source before enabling redundancy.")
    account_state = json.loads(accounts_path.read_text())
    if account_state.get("cluster_identity") != identity:
        raise ValueError("The account setup belongs to a different cluster.")
    if not account_state.get("shared_login_verified") and not all(body.get(key) for key in ("username", "password")):
        raise ValueError("Enter the selected account source’s credentials to verify login after activation.")
    shared = str(ipaddress.IPv4Address(body["shared_address"]))
    if shared in (local_address, other_address, witness_address):
        raise ValueError("The shared IP must differ from all three machine addresses.")
    request = {"cluster_identity": identity, "shared_address": shared, "hostnames": saved["hostnames"]}
    # Both sides validate membership, quorum and IP before either bridge changes.
    activation_plan(request)
    code = body["other_code"]
    enrollment.paired_request(other_address, code, "/activation-check", request)
    enrollment.paired_request(other_address, code, "/activation-guard", request, timeout=60)
    prepare_activation(request)
    # At this point neither standalone bridge can dispatch unguarded PLC I/O.
    enrollment.paired_request(other_address, code, "/activation-start", request, timeout=90)
    start_activation(request)
    saved["addresses"][3] = shared
    enrollment.atomic_json(plan_path, saved)
    if not account_state.get("shared_login_verified"):
        import accounts
        try:
            accounts.setup({"source": account_state["source"], "username": body["username"],
                            "password": body["password"], "other_code": code})
        except ValueError as error:
            raise ValueError(f"Redundancy roles are enabled, but account verification failed: {error}") from error
    return {"ok": True, "enabled": True, "shared_address": shared, "hostnames": saved["hostnames"]}
