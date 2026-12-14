"""Register existing lab processes for reboot recovery on a Linux VM."""

import json
import os
from pathlib import Path
import pwd
import shlex
import shutil
import subprocess
import tempfile
from urllib.parse import urlsplit


ETCD_UNIT = "opcbridge-lab-etcd.service"
SYNC_UNIT = "opcbridge-lab-screen-sync.service"
ROLE_CONFIG = Path("/etc/opcbridge-quorum/role.env")


def systemctl(*args, check=True):
    return subprocess.run(["systemctl", *args], check=check, text=True,
                          capture_output=True)


def member_directory(directory):
    if directory:
        return directory.resolve(strict=True)
    if ROLE_CONFIG.is_file():
        for line in ROLE_CONFIG.read_text().splitlines():
            if line.startswith("OPCBRIDGE_MEMBER_DIR="):
                # Match the quoted path written by enable_lab_role.sh without evaluating it.
                fields = shlex.split(line.partition("=")[2])
                if len(fields) == 1:
                    return Path(fields[0]).resolve(strict=True)
        raise ValueError("The saved peer settings do not contain a member directory.")
    account = pwd.getpwnam(os.environ.get("SUDO_USER", "root"))
    matches = []
    for path in Path(account.pw_dir).rglob("etcd.json"):
        try:
            if json.loads(path.read_text()).get("name") == "witness":
                matches.append(path.parent)
        except (OSError, ValueError, AttributeError):
            continue
    if len(matches) == 1:
        return matches[0].resolve(strict=True)
    raise ValueError("Could not identify one witness bundle. Pass its member directory to boot-services.")


def unit_argument(value):
    return json.dumps(str(value).replace("%", "%%").replace("$", "$$"), ensure_ascii=False)


def install_unit(name, content):
    destination = Path("/etc/systemd/system") / name
    with tempfile.NamedTemporaryFile(mode="w", dir=destination.parent, delete=False) as file:
        temporary = Path(file.name)
        try:
            file.write(content)
            file.flush()
            os.fchmod(file.fileno(), 0o644)
            temporary.replace(destination)
        finally:
            temporary.unlink(missing_ok=True)


def service_pid(unit):
    value = systemctl("show", unit, "--property=MainPID", "--value", check=False).stdout.strip()
    return int(value) if value.isdigit() else 0


def listener_pids(ports):
    import re

    pids = set()
    for port in ports:
        output = subprocess.run(["ss", "-H", "-ltnp", f"sport = :{port}"],
                                check=True, text=True, capture_output=True).stdout
        for line in output.splitlines():
            found = re.findall(r"pid=(\d+)", line)
            if not found:
                raise ValueError(f"Port {port} is in use by an unidentified process.")
            pids.update(map(int, found))
    return pids


def boot_services(directory, replace_package_etcd, dry_run=False):
    if os.geteuid() != 0:
        raise ValueError("Run boot-services with sudo.")
    directory = member_directory(directory)
    config = json.loads((directory / "etcd.json").read_text())
    member = config["name"]
    if member not in ("peer1", "peer2", "witness"):
        raise ValueError("Expected a saved peer1, peer2 or witness lab bundle.")
    peer = member != "witness"
    if peer and (not ROLE_CONFIG.is_file() or
                 member_directory(None) != directory or
                 systemctl("cat", "opcbridge-redundancy-role.service", check=False).returncode):
        raise ValueError("Install and enable the native lab role for this peer before registering boot services.")
    for filename in ("ca.crt", "member.crt", "member.key"):
        if not (directory / filename).is_file():
            raise ValueError(f"The saved {member} bundle is missing {filename}.")
    if not (directory / config["data-dir"] / "member").is_dir():
        raise ValueError(f"The saved etcd data for {member} is missing. Verify the existing bundle path.")

    owner = pwd.getpwuid(directory.stat().st_uid)
    if owner.pw_uid == 0:
        raise ValueError("Use the existing member bundle owned by your lab user.")
    service_path = "/usr/local/bin:/usr/bin:/bin:/usr/local/sbin:/usr/sbin:/sbin"
    if not shutil.which("etcd", path=service_path) or (peer and not shutil.which("etcdctl", path=service_path)):
        raise ValueError("Install etcd and, on both peers, etcdctl in the system PATH.")
    addresses = json.loads(subprocess.run(["ip", "-j", "address", "show"], check=True,
                                         text=True, capture_output=True).stdout)
    local_ips = {row["local"] for interface in addresses for row in interface.get("addr_info", [])}
    endpoints = [urlsplit(url) for key in ("listen-client-urls", "listen-peer-urls")
                 for url in config[key].split(",")]
    for endpoint in endpoints:
        if endpoint.hostname not in local_ips:
            raise ValueError(f"Saved etcd address {endpoint.hostname} is missing from this VM. Restore its lab IP first.")
    ports = {endpoint.port for endpoint in endpoints}
    pids = listener_pids(ports)
    package_pid = service_pid("etcd.service")
    active_pid = service_pid(ETCD_UNIT)
    other_pids = pids - {active_pid, package_pid}
    if other_pids:
        blockers = ", ".join(map(str, sorted(other_pids)))
        raise ValueError(f"An existing process is using an etcd port (PID {blockers}). "
                         "Close the old foreground etcd window and run this command again.")
    if peer and listener_pids({2381, 2382}) - {service_pid(SYNC_UNIT)}:
        raise ValueError("Close the old sync-screens window and run this command again.")
    package_enabled = systemctl("is-enabled", "etcd.service", check=False).stdout.strip()
    package_conflict = package_pid != 0 or package_enabled in {"enabled", "enabled-runtime"}
    if package_conflict and not replace_package_etcd:
        raise ValueError("The package etcd.service can occupy the lab port. On this dedicated VM, "
                         "rerun with --replace-package-etcd to disable it and use the saved lab member.")

    working_directory = str(directory).replace("%", "%%")
    if any(ord(character) < 32 for character in working_directory):
        raise ValueError("The member directory cannot contain control characters.")
    common = f"""User={owner.pw_name}
WorkingDirectory={working_directory}
Environment=PATH={service_path}
Restart=on-failure
RestartSec=5
UMask=0077
"""
    startup = "[Unit]\nWants=network-online.target\nAfter=network-online.target\nStartLimitIntervalSec=0\n"
    install = "\n[Install]\nWantedBy=multi-user.target\n"
    etcd = startup + f"Description=OPCBridge lab quorum member ({member})\n\n[Service]\n" + common + \
        "ExecStart=/usr/bin/env etcd --config-file etcd.json\n" + install
    lab = unit_argument(Path(__file__).with_name("lab.py"))
    sync = startup + f"Description=OPCBridge lab screen sync\nAfter={ETCD_UNIT}\n\n[Service]\n" + common + \
        f"ExecStart=/usr/bin/python3 {lab} sync-screens {unit_argument(directory)}\n" + install

    print(f"{member}: {directory}")
    if dry_run:
        print(f"Would enable {ETCD_UNIT}" + (f" and {SYNC_UNIT}" if peer else ""))
        if package_conflict:
            print("Would stop and disable the package etcd.service.")
        return 0

    install_unit(ETCD_UNIT, etcd)
    if peer:
        install_unit(SYNC_UNIT, sync)
    systemctl("daemon-reload")
    if package_conflict:
        systemctl("disable", "--now", "etcd.service")
    systemctl("enable", ETCD_UNIT)
    systemctl("restart", ETCD_UNIT)
    if peer:
        systemctl("enable", SYNC_UNIT, "opcbridge-redundancy-role.service")
        systemctl("restart", SYNC_UNIT, "opcbridge-redundancy-role.service")
    print("Saved lab services are enabled for automatic startup.")
    return 0
