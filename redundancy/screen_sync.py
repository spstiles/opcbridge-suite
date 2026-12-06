"""Compare and replicate saved screens in the isolated redundancy lab."""

import hashlib
import json
import os
import tempfile
from urllib.parse import parse_qs, urlencode, urlsplit
from urllib.request import HTTPRedirectHandler, ProxyHandler, build_opener


class DirectPeerRequests(HTTPRedirectHandler):
    def redirect_request(self, request, response, code, message, headers, location):
        # The comparison must read the selected peer, even if an HTTP redirect
        # points to a shared address or to the other peer.
        return None


def read_inventory(base_url):
    opener = build_opener(ProxyHandler({}), DirectPeerRequests())

    def fetch(path):
        with opener.open(base_url + path, timeout=5) as response:
            return json.load(response)

    listed = fetch("/api/screens")
    inventory = {}
    for screen in listed["screens"]:
        path = screen["path"]
        query = urlencode({"path": path})
        payload = fetch(f"/api/screens/file?{query}")
        raw = payload.get("raw")
        if payload.get("path") != path or not isinstance(raw, str):
            raise ValueError(f"Unexpected response for screen {path!r}.")
        inventory[path] = hashlib.sha256(raw.encode("utf-8")).hexdigest()
    return inventory


def compare_screens(directory, port):
    if not 1 <= port <= 65535:
        raise ValueError("The HMI port must be between 1 and 65535.")
    config = json.loads((directory / "etcd.json").read_text(encoding="utf-8"))
    members = dict(entry.split("=", 1) for entry in config["initial-cluster"].split(","))
    inventories = []
    for name in ("peer1", "peer2"):
        host = urlsplit(members[name]).hostname
        try:
            inventories.append(read_inventory(f"http://{host}:{port}"))
        except (OSError, ValueError, KeyError, TypeError) as error:
            raise ValueError(f"Could not compare screens on {name}: {error}") from error

    peer1, peer2 = inventories
    result = {
        "matching": sum(peer1[path] == peer2[path] for path in peer1.keys() & peer2.keys()),
        "different": sorted(path for path in peer1.keys() & peer2.keys() if peer1[path] != peer2[path]),
        "only_on_peer1": sorted(peer1.keys() - peer2.keys()),
        "only_on_peer2": sorted(peer2.keys() - peer1.keys()),
    }
    print(json.dumps(result, indent=2))
    return 1 if result["different"] or result["only_on_peer1"] or result["only_on_peer2"] else 0


SYNC_PORT = 2381
SYNC_INTERVAL = 3


def load_screen_revisions(path):
    try:
        with path.open(encoding="utf-8") as stream:
            revisions = json.load(stream)
    except FileNotFoundError:
        return {}
    if not isinstance(revisions, dict) or not all(isinstance(value, str) for value in revisions.values()):
        raise ValueError("Invalid saved screen sync state.")
    return revisions


def save_screen_revisions(path, revisions):
    fd, temporary = tempfile.mkstemp(dir=path.parent)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as stream:
            json.dump(revisions, stream, sort_keys=True)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, path)
    finally:
        try:
            os.unlink(temporary)
        except FileNotFoundError:
            pass


def screen_sync_decision(previous, local, remote):
    if local == remote:
        return "match"
    if local == previous:
        return "copy"
    return "conflict"


def run_screen_sync(directory, port, get_active_role):
    import ssl
    import threading
    import time
    from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
    from urllib.error import HTTPError
    from urllib.request import HTTPSHandler, Request

    if not 1 <= port <= 65535:
        raise ValueError("The HMI port must be between 1 and 65535.")
    config = json.loads((directory / "etcd.json").read_text(encoding="utf-8"))
    member = config["name"]
    peers = ("peer1", "peer2")
    if member not in peers:
        raise ValueError("Run screen synchronization on the two OPCBridge peers.")
    state_path = directory / "screen-sync-revisions.json"
    revisions = load_screen_revisions(state_path)

    def remember(path, digest):
        if revisions.get(path) != digest:
            updated = {**revisions, path: digest}
            save_screen_revisions(state_path, updated)
            revisions[path] = digest
    other = next(peer for peer in peers if peer != member)
    members = dict(entry.split("=", 1) for entry in config["initial-cluster"].split(","))
    host = urlsplit(members[member]).hostname
    other_host = urlsplit(members[other]).hostname
    local_url = f"http://127.0.0.1:{port}"
    remote_url = f"https://{other_host}:{SYNC_PORT}"
    local = build_opener(ProxyHandler({}), DirectPeerRequests())

    def tls_context(purpose):
        context = ssl.create_default_context(purpose, cafile=str(directory / "ca.crt"))
        context.minimum_version = ssl.TLSVersion.TLSv1_2
        context.load_cert_chain(directory / "member.crt", directory / "member.key")
        return context

    client = build_opener(ProxyHandler({}), DirectPeerRequests(),
                          HTTPSHandler(context=tls_context(ssl.Purpose.SERVER_AUTH)))

    def request(opener, url, data=None):
        req = Request(url, data=data, method="PUT" if data is not None else "GET")
        if data is not None:
            req.add_header("Content-Type", "application/json")
        with opener.open(req, timeout=6) as response:
            return json.load(response)

    def file_path(path):
        return "/api/screens/file?" + urlencode({"path": path})

    def screen_content(payload, path):
        raw = payload.get("raw")
        if payload.get("path") != path or not isinstance(raw, str):
            raise ValueError(f"Unexpected response for screen {path!r}.")
        return raw

    def local_digest(path):
        try:
            raw = screen_content(request(local, local_url + file_path(path)), path)
        except HTTPError as error:
            if error.code == 404:
                return None
            raise
        return hashlib.sha256(raw.encode("utf-8")).hexdigest()

    class PeerServer(ThreadingHTTPServer):
        def get_request(self):
            connection, address = super().get_request()
            connection.settimeout(6)
            return connection, address

    class ScreenSource(BaseHTTPRequestHandler):
        def log_message(self, *_args):
            pass

        def do_GET(self):
            cert = self.connection.getpeercert()
            names = {value for item in cert.get("subject", ()) for key, value in item if key == "commonName"}
            if names != {other}:
                self.send_error(403)
                return
            route = urlsplit(self.path)
            if route.path not in ("/api/screens", "/api/screens/file"):
                self.send_error(404)
                return
            try:
                role = get_active_role()
                if not role or role[0] != member:
                    self.send_error(409, "This peer is not active")
                    return
                if route.path == "/api/screens":
                    payload = read_inventory(local_url)
                else:
                    path = parse_qs(route.query).get("path", [""])[0]
                    listed = request(local, local_url + "/api/screens")
                    if not any(screen["path"] == path for screen in listed["screens"]):
                        self.send_error(404)
                        return
                    raw = screen_content(request(local, local_url + file_path(path)), path)
                    payload = {"path": path, "raw": raw}
                if get_active_role() != role:
                    self.send_error(409, "Active role changed")
                    return
                body = json.dumps({"revision": role[1], "data": payload}).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            except (OSError, ValueError, KeyError, TypeError):
                self.send_error(503, "Screen source unavailable")

    tls = tls_context(ssl.Purpose.CLIENT_AUTH)
    tls.verify_mode = ssl.CERT_REQUIRED
    with PeerServer((host, SYNC_PORT), ScreenSource) as server:
        server.socket = tls.wrap_socket(server.socket, server_side=True, do_handshake_on_connect=False)
        worker = threading.Thread(target=server.serve_forever, daemon=True)
        worker.start()
        epoch = None
        previous = None

        def announce(message):
            nonlocal previous
            if message != previous:
                print(message, flush=True)
                previous = message

        announce(f"{member}: screen sync listening on TCP {SYNC_PORT}")
        try:
            while True:
                try:
                    role = get_active_role()
                    if role and role[0] == other:
                        payload = request(client, remote_url + "/api/screens")
                        if payload["revision"] != role[1]:
                            raise ValueError("Active role changed")
                        current = payload["data"]
                        for path, digest in current.items():
                            existing = local_digest(path)
                            decision = screen_sync_decision(revisions.get(path), existing, digest)
                            if decision == "match":
                                remember(path, digest)
                                continue
                            if decision == "conflict":
                                announce(f"Conflict: {path} differs from the last matching revision. Keeping the standby copy.")
                                continue
                            payload = request(client, remote_url + file_path(path))
                            raw = screen_content(payload["data"], path)
                            if (
                                payload["revision"] != role[1]
                                or hashlib.sha256(raw.encode("utf-8")).hexdigest() != digest
                                or local_digest(path) != existing
                                or get_active_role() != role
                            ):
                                raise ValueError("Active role or screen changed")
                            request(local, local_url + file_path(path), json.dumps({"raw": raw}).encode())
                            remember(path, digest)
                            announce(f"Synced {path} from {other}")
                        if role != epoch:
                            epoch = role
                            announce(f"Ready: following saves from {other}")
                    elif role and role[0] == member:
                        epoch = None
                        announce("Active: serving saved screens to the standby")
                    else:
                        announce("Waiting for a confirmed active peer")
                except (OSError, ValueError, KeyError, TypeError):
                    announce("Screen sync waiting for the peer or quorum; will retry")
                time.sleep(SYNC_INTERVAL)
        except KeyboardInterrupt:
            return 0
        finally:
            server.shutdown()
