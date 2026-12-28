#!/usr/bin/env python3
"""Install quorum membership through a local SCADA socket and paired HTTPS."""
import argparse
import hashlib
import hmac
import http.client
import ipaddress
import json
import os
from pathlib import Path
import pwd
import secrets
import shutil
import socket
import socketserver
import ssl
import subprocess
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = Path("/etc/opcbridge-quorum")
SOCKET = "/run/opcbridge-enrollment/control.sock"
PORT = 2383
PEER_SETUP_PORT = 2381
FILES = ("ca.crt", "member.crt", "member.key", "etcd.json")
LOCK = threading.Lock()


def command(*args, cwd=None, timeout=20):
    return subprocess.run(args, cwd=cwd, check=True, capture_output=True, text=True, timeout=timeout).stdout


def atomic_json(path, data):
    temporary = path.with_suffix(".tmp")
    with temporary.open("w") as output:
        json.dump(data, output)
        output.flush()
        os.fsync(output.fileno())
    temporary.replace(path)
    descriptor = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


def pairing_code():
    certificate = ssl.PEM_cert_to_DER_cert((ROOT / "enrollment/tls.crt").read_text())
    return hashlib.sha256(certificate).hexdigest() + "." + (ROOT / "enrollment/token").read_text().strip()


def paired_request(address, code, path, body=None, timeout=8):
    fingerprint, token = code.strip().split(".") if code is not None else (None, None)
    if code is not None and (len(fingerprint) != 64 or len(token) != 32):
        raise ValueError("Copy the complete pairing code from the other machine.")
    # The pairing code pins the certificate before any credentials are sent.
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    connection = http.client.HTTPSConnection(str(ipaddress.IPv4Address(address)), PORT, context=context, timeout=timeout)
    try:
        connection.connect()
        actual = hashlib.sha256(connection.sock.getpeercert(binary_form=True)).hexdigest()
        if fingerprint is not None and not hmac.compare_digest(actual, fingerprint):
            raise ValueError("The pairing code does not match this machine's certificate.")
        payload = json.dumps(body).encode() if body is not None else None
        connection.request("POST" if body is not None else "GET", path, body=payload,
                           headers={**({"Authorization": "Bearer " + token} if token else {}), "Content-Type": "application/json"})
        response = connection.getresponse()
        result = json.loads(response.read(256 * 1024))
        if response.status != 200:
            raise ValueError(result.get("error", "The machine rejected enrollment."))
        return result
    finally:
        connection.close()


def cluster_request(address, path, body, timeout=8):
    """Authenticate an enrolled peer with cluster certificates, before sending a request."""
    from urllib.parse import urlsplit
    directory = ROOT / "peer"
    config = json.loads((directory / "etcd.json").read_text())
    other = "peer2" if config["name"] == "peer1" else "peer1"
    members = dict(item.split("=", 1) for item in config["initial-cluster"].split(","))
    if str(ipaddress.IPv4Address(address)) != urlsplit(members[other]).hostname:
        raise ValueError("The request must target the other enrolled OPCBridge server.")
    if path not in ("/accounts-action", "/activation-check", "/activation-guard", "/activation-start"):
        raise ValueError("Unsupported enrolled peer action.")
    context = ssl.create_default_context(cafile=str(directory / "ca.crt"))
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    context.load_cert_chain(directory / "member.crt", directory / "member.key")
    connection = http.client.HTTPSConnection(address, PEER_SETUP_PORT, context=context, timeout=timeout)
    try:
        for attempt in range(10):
            try:
                connection.connect()
                break
            except ConnectionRefusedError:
                if attempt == 9:
                    raise ValueError("The enrolled peer service is unavailable. Install the updated core on both servers and allow TCP 2381 between them.")
                import time
                time.sleep(0.2)
        certificate = connection.sock.getpeercert()
        names = {value for item in certificate.get("subject", ()) for key, value in item if key == "commonName"}
        if names != {other}:
            raise ValueError("The peer certificate does not match the enrolled server.")
        connection.request("POST", path, json.dumps(body), {"Content-Type": "application/json"})
        response = connection.getresponse()
        result = json.loads(response.read(256 * 1024))
        if response.status != 200 or result.get("ok") is False:
            raise ValueError(result.get("error", "The enrolled peer rejected setup."))
        return result
    finally:
        connection.close()


def control_request(path, body, timeout=100):
    class LocalConnection(http.client.HTTPConnection):
        def connect(self):
            self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            self.sock.settimeout(self.timeout)
            self.sock.connect(SOCKET)
    connection = LocalConnection("localhost", timeout=timeout)
    try:
        connection.request("POST", path, json.dumps(body), {"Content-Type": "application/json"})
        response = connection.getresponse()
        return response.status, json.loads(response.read(256 * 1024))
    finally:
        connection.close()


def installed(instance):
    directory = ROOT / instance
    return (directory / "etcd.json").exists()


def install_bundle(instance, body):
    member = body["member"]
    if member not in (("peer1", "peer2") if instance == "peer" else ("witness",)):
        raise ValueError("The selected machine has the wrong installation type.")
    files = body["files"]
    if set(files) != set(FILES) or any(not isinstance(data, str) for data in files.values()):
        raise ValueError("Invalid enrollment bundle.")
    destination = ROOT / instance
    config = json.loads(files["etcd.json"])
    expected_data = f"/var/lib/opcbridge-quorum/{instance}"
    if config["name"] != member or config["data-dir"] != expected_data:
        raise ValueError("Invalid quorum identity or storage path.")
    # Only generated, constrained etcd settings can enter a privileged service.
    allowed = {
        "name", "data-dir", "listen-peer-urls", "initial-advertise-peer-urls",
        "listen-client-urls", "advertise-client-urls", "initial-cluster",
        "initial-cluster-state", "initial-cluster-token", "client-transport-security",
        "peer-transport-security"
    }
    if set(config) != allowed or config["initial-cluster-state"] != "new":
        raise ValueError("Unsupported quorum configuration.")
    urls = dict(item.split("=", 1) for item in config["initial-cluster"].split(","))
    if set(urls) != {"peer1", "peer2", "witness"}:
        raise ValueError("Three quorum members are required.")
    for value in urls.values():
        from urllib.parse import urlsplit
        url = urlsplit(value)
        if url.scheme != "https" or url.port != 2380 or value != f"https://{ipaddress.IPv4Address(url.hostname)}:2380":
            raise ValueError("Invalid quorum peer address.")
    if len(set(urls.values())) != 3 or config["listen-peer-urls"] != urls[member] or config["initial-advertise-peer-urls"] != urls[member]:
        raise ValueError("Invalid quorum addresses.")
    for key in ("listen-client-urls", "advertise-client-urls"):
        if config[key] != "https://127.0.0.1:2379":
            raise ValueError("Quorum clients must use the local TLS endpoint.")
    tls = {"cert-file": "member.crt", "key-file": "member.key",
           "trusted-ca-file": "ca.crt", "client-cert-auth": True}
    if any(config[key] != tls for key in ("client-transport-security", "peer-transport-security")):
        raise ValueError("Quorum requires authenticated TLS.")
    if (ROOT / "role.env").exists() and not installed(instance):
        raise ValueError("An existing redundancy role setup requires review before enrollment.")
    if installed(instance):
        if any((destination / name).is_symlink() or (destination / name).read_text() != data
               for name, data in files.items()):
            raise ValueError("This machine is already enrolled in a different cluster.")
    else:
        if destination.is_symlink() or any(destination.iterdir()):
            raise ValueError("The quorum directory contains an earlier configuration.")
        if Path(expected_data).exists() and any(Path(expected_data).iterdir()):
            raise ValueError("Existing quorum data requires review before enrollment.")
        staging = Path(tempfile.mkdtemp(prefix=".enroll-", dir=ROOT))
        try:
            for name, data in files.items():
                (staging / name).write_text(data)
            from urllib.parse import urlsplit
            command("openssl", "verify", "-CAfile", "ca.crt", "-purpose", "sslserver",
                    "-verify_ip", urlsplit(urls[member]).hostname, "member.crt", cwd=staging)
            certificate_key = command("openssl", "x509", "-in", "member.crt", "-pubkey", "-noout", cwd=staging)
            private_key = command("openssl", "pkey", "-in", "member.key", "-pubout", cwd=staging)
            if certificate_key != private_key:
                raise ValueError("The quorum certificate and private key differ.")
            subject = command("openssl", "x509", "-in", "member.crt", "-noout", "-subject",
                              "-nameopt", "RFC2253", cwd=staging).strip()
            if subject != "subject=CN=" + member:
                raise ValueError("The quorum certificate has the wrong identity.")
            account = pwd.getpwnam("opcbridge-quorum")
            os.chown(staging, 0, account.pw_gid)
            staging.chmod(0o750)
            for file in staging.iterdir():
                os.chown(file, 0, account.pw_gid)
                file.chmod(0o640)
                with file.open("rb") as stream:
                    os.fsync(stream.fileno())
            # The service cannot start before the completed directory is installed.
            destination.rmdir()
            staging.rename(destination)
            descriptor = os.open(ROOT, os.O_RDONLY | os.O_DIRECTORY)
            try:
                os.fsync(descriptor)
            finally:
                os.close(descriptor)
        finally:
            if staging.exists():
                shutil.rmtree(staging)
    command("systemctl", "enable", "--now", f"opcbridge-quorum@{instance}.service")
    if instance == "peer":
        command("systemctl", "enable", "--now", "opcbridge-lab-screen-sync.service")
    return {"ok": True, "hostname": socket.gethostname(), "member": member}


def enroll_cluster(instance, body):
    if instance != "peer":
        raise ValueError("Start enrollment from an OPCBridge server.")
    addresses = [str(ipaddress.IPv4Address(body[key])) for key in
                 ("local_address", "other_address", "witness_address", "shared_address")]
    if len(set(addresses)) != 4:
        raise ValueError("Use four distinct server, witness and shared addresses.")
    local_addresses = set()
    interface_data = json.loads(command("ip", "-j", "-4", "address", "show"))
    local_addresses.update(item["local"] for interface in interface_data for item in interface.get("addr_info", []))
    if addresses[0] not in local_addresses or addresses[1] in local_addresses or addresses[2] in local_addresses or addresses[3] in local_addresses:
        raise ValueError("Verify this server's address and use an unassigned shared IP.")
    other = paired_request(addresses[1], body["other_code"], "/identity")
    witness = paired_request(addresses[2], None, "/identity")
    if other["instance"] != "peer" or witness["instance"] != "witness":
        raise ValueError("Choose an OPCBridge server and a dedicated witness.")
    plan_path = ROOT / "enrollment/plan.json"
    if plan_path.exists():
        plan = json.loads(plan_path.read_text())
        if plan["addresses"] != addresses:
            raise ValueError("An enrollment is already prepared for other addresses.")
    else:
        if installed(instance) or other["enrolled"] or witness["enrolled"]:
            raise ValueError("One of these machines is already enrolled. Use the existing cluster.")
        import lab
        directory = ROOT / "enrollment/cluster"
        if directory.exists():
            raise ValueError("An interrupted certificate preparation needs review before starting another.")
        lab.initialize(directory, [ipaddress.IPv4Address(value) for value in addresses[:3]])
        hostnames = {"peer1": socket.gethostname(), "peer2": other["hostname"], "witness": witness["hostname"]}
        for member in hostnames:
            bundle = directory / member
            config = json.loads((bundle / "etcd.json").read_text())
            kind = "witness" if member == "witness" else "peer"
            config["data-dir"] = f"/var/lib/opcbridge-quorum/{kind}"
            (bundle / "etcd.json").write_text(json.dumps(config, indent=2) + "\n")
        for file in directory.rglob("*"):
            if file.is_file():
                with file.open("rb") as stream:
                    os.fsync(stream.fileno())
        for folder in [directory / member for member in hostnames] + [directory]:
            descriptor = os.open(folder, os.O_RDONLY | os.O_DIRECTORY)
            try:
                os.fsync(descriptor)
            finally:
                os.close(descriptor)
        plan = {"addresses": addresses, "hostnames": hostnames}
        atomic_json(plan_path, plan)
    directory = ROOT / "enrollment/cluster"
    def bundle(member):
        return {"member": member, "files": {name: (directory / member / name).read_text() for name in FILES}}
    # Installs are idempotent. Each retry finishes the same prepared cluster.
    paired_request(addresses[2], None, "/enroll", bundle("witness"))
    paired_request(addresses[1], body["other_code"], "/enroll", bundle("peer2"))
    install_bundle(instance, bundle("peer1"))
    return enrollment_status(instance)


def enrollment_status(instance):
    result = {"ok": True, "enrolled": installed(instance), "quorum": False, "hostname": socket.gethostname()}
    if result["enrolled"]:
        config = json.loads((ROOT / instance / "etcd.json").read_text())
        result["member"] = config["name"]
        from urllib.parse import urlsplit
        urls = dict(item.split("=", 1) for item in config["initial-cluster"].split(","))
        result["addresses"] = [urlsplit(urls[member]).hostname for member in ("peer1", "peer2", "witness")] + [""]
        names_path = ROOT / "member-names.json"
        if names_path.exists():
            result["hostnames"] = json.loads(names_path.read_text())
        try:
            raw = command("etcdctl", "--endpoints=https://127.0.0.1:2379",
                          "--cacert=ca.crt", "--cert=member.crt", "--key=member.key",
                          "--dial-timeout=2s", "--command-timeout=3s", "endpoint", "health", "-w", "json",
                          cwd=ROOT / instance)
            rows = json.loads(raw)
            result["quorum"] = bool(rows) and all(row.get("health") for row in rows)
        except subprocess.SubprocessError:
            pass
    plan_path = ROOT / "enrollment/plan.json"
    if plan_path.exists():
        plan = json.loads(plan_path.read_text())
        result["hostnames"] = plan["hostnames"]
        result["addresses"] = plan["addresses"]
    activation_path = ROOT / "enrollment/activation.json"
    if activation_path.exists():
        result["activation"] = json.loads(activation_path.read_text())
        if result.get("addresses"):
            result["addresses"][3] = result["activation"]["shared_address"]
    accounts_path = ROOT / "enrollment/accounts.json"
    if accounts_path.exists():
        result["accounts"] = json.loads(accounts_path.read_text())
    return result


def serve(instance, group):
    os.umask(0o077)
    state = ROOT / "enrollment"
    state.mkdir(exist_ok=True, mode=0o700)
    if not (state / "tls.crt").exists():
        command("openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "365",
                "-subj", "/CN=OPCBridge enrollment", "-keyout", str(state / "tls.key"), "-out", str(state / "tls.crt"))
    if not (state / "token").exists():
        (state / "token").write_text(secrets.token_hex(16))
    token = (state / "token").read_text().strip()

    class Handler(BaseHTTPRequestHandler):
        def setup(self):
            super().setup()
            self.connection.settimeout(100)

        def log_message(self, *_args):
            pass

        def handle_request(self):
            try:
                local = isinstance(self.server, socketserver.UnixStreamServer)
                open_witness_enrollment = instance == "witness" and (
                    (self.command == "GET" and self.path == "/identity") or
                    (self.command == "POST" and self.path == "/enroll"))
                if not local and not open_witness_enrollment and not hmac.compare_digest(self.headers.get("Authorization", ""), "Bearer " + token):
                    self.reply(403, {"ok": False, "error": "The pairing code is incorrect."})
                    return
                if self.command == "GET" and self.path == "/identity":
                    self.reply(200, {"ok": True, "hostname": socket.gethostname(),
                                     "instance": instance, "enrolled": installed(instance)})
                    return
                if local and self.command == "GET" and self.path == "/status":
                    self.reply(200, {**enrollment_status(instance), "pairing_code": pairing_code()})
                    return
                length = int(self.headers.get("Content-Length", "0"))
                if self.command != "POST" or not 0 < length <= 128 * 1024:
                    raise ValueError("Invalid enrollment request.")
                body = json.loads(self.rfile.read(length))
                with LOCK:
                    if self.path == "/enroll":
                        result = install_bundle(instance, body)
                    elif local and self.path == "/cluster":
                        result = enroll_cluster(instance, body)
                    elif instance == "peer" and self.path.startswith("/accounts"):
                        import accounts
                        if local and self.path in ("/accounts-preview", "/accounts-setup"):
                            result = accounts.setup(body, preview=self.path == "/accounts-preview")
                        elif local and self.path == "/accounts-action":
                            result = accounts.peer_action(body)
                        else:
                            raise ValueError("Unsupported account setup action.")
                    elif instance == "peer" and self.path.startswith("/activation"):
                        import activation
                        if local and self.path == "/activation":
                            result = activation.activate_cluster(body)
                        elif local and self.path == "/activation-check":
                            plan, _previous = activation.activation_plan(body)
                            result = {"ok": True, **plan}
                        elif local and self.path == "/activation-guard":
                            result = activation.prepare_activation(body)
                        elif local and self.path == "/activation-start":
                            result = activation.start_activation(body)
                        else:
                            raise ValueError("Unsupported activation action.")
                    else:
                        raise ValueError("Unsupported enrollment action.")
                self.reply(200, result)
            except ValueError as error:
                self.reply(400, {"ok": False, "error": str(error)})
            except (KeyError, TypeError):
                self.reply(400, {"ok": False, "error": "The enrollment request has missing or invalid fields."})
            except (OSError, subprocess.SubprocessError):
                message = ("Activation could not finish. Verify both servers are reachable on TCP 2381 and retry with the same shared IP."
                           if self.path.startswith("/activation") else
                           "Account setup could not confirm the enrolled peer. Verify both servers are updated and reachable on TCP 2381."
                           if self.path.startswith("/accounts") else
                           "Enrollment could not finish. Verify both machines are reachable on TCP 2383, then retry the same setup.")
                self.reply(503, {"ok": False, "error": message})

        def do_GET(self):
            self.handle_request()

        def do_POST(self):
            self.handle_request()

        def reply(self, status, data):
            raw = json.dumps(data).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

    class UnixServer(socketserver.ThreadingMixIn, socketserver.UnixStreamServer):
        daemon_threads = True

    class EnrollmentServer(ThreadingHTTPServer):
        def get_request(self):
            connection, address = super().get_request()
            connection.settimeout(5)
            try:
                return self.context.wrap_socket(connection, server_side=True), address
            except OSError:
                connection.close()
                raise

    path = Path(SOCKET)
    path.unlink(missing_ok=True)
    with UnixServer(SOCKET, Handler) as control, EnrollmentServer(("0.0.0.0", PORT), Handler) as remote:
        import grp
        os.chown(SOCKET, 0, grp.getgrnam(group).gr_gid)
        path.chmod(0o660)
        if instance == "peer":
            secret_path = path.parent / "accounts-token"
            secret_path.write_text(secrets.token_hex(32))
            os.chown(secret_path, 0, grp.getgrnam(group).gr_gid)
            secret_path.chmod(0o640)
        tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        tls.minimum_version = ssl.TLSVersion.TLSv1_2
        tls.load_cert_chain(state / "tls.crt", state / "tls.key")
        remote.context = tls
        threading.Thread(target=control.serve_forever, daemon=True).start()
        remote.serve_forever()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--instance", choices=("peer", "witness"), required=True)
    parser.add_argument("--group", default="opcbridge")
    parser.add_argument("--show-code", action="store_true")
    args = parser.parse_args()
    if args.show_code:
        print(pairing_code())
    else:
        serve(args.instance, args.group)
