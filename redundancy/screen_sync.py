"""Compare and replicate saved screens in the isolated redundancy lab."""

import hashlib
import json
import os
import re
import tempfile
from urllib.parse import parse_qs, urlencode, urlsplit
from urllib.request import HTTPRedirectHandler, ProxyHandler, build_opener


class DirectPeerRequests(HTTPRedirectHandler):
    def redirect_request(self, request, response, code, message, headers, location):
        # The comparison must read the selected peer, even if an HTTP redirect
        # points to a shared address or to the other peer.
        return None


def workspace_status(local_digest, peer_digest):
    for digest in (local_digest, peer_digest):
        if not isinstance(digest, str) or len(digest) != 64 or any(c not in "0123456789abcdef" for c in digest):
            return "unknown"
    return "matches" if local_digest == peer_digest else "differs"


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
STATUS_PORT = 2382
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


def run_screen_sync(directory, port, read_cluster, status_port=STATUS_PORT, *, workspace_plans=None):
    import ssl
    import threading
    import time
    from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
    from urllib.error import HTTPError
    from urllib.request import HTTPSHandler, Request

    if not 1 <= port <= 65535:
        raise ValueError("The HMI port must be between 1 and 65535.")
    config = json.loads((directory / "etcd.json").read_text(encoding="utf-8"))
    cluster_identity = hashlib.sha256((directory / "ca.crt").read_bytes()).hexdigest()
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

    def request(opener, url, data=None, timeout=6, max_bytes=None):
        req = Request(url, data=data, method="PUT" if data is not None else "GET")
        if data is not None:
            req.add_header("Content-Type", "application/json")
        with opener.open(req, timeout=timeout) as response:
            if max_bytes is not None:
                raw = response.read(max_bytes + 1)
                if len(raw) > max_bytes:
                    raise ValueError("Workspace catalog exceeds the preview size limit.")
                return json.loads(raw)
            return json.load(response)

    def workspace_catalog(opener, url):
        data = request(opener, url, max_bytes=16 * 1024 * 1024)
        if data.get("ok") is not True or data.get("complete") is not True:
            raise ValueError("A saved Workspace catalog could not be read completely.")
        catalog = {"connections": data["connections"], "tags": data["tags"]}
        if "applied_revision" in data:
            catalog["applied_revision"] = data["applied_revision"]
        return catalog

    def local_workspace_catalog():
        return workspace_catalog(local, "http://127.0.0.1:8080/workspace/config")

    def local_workspace_digest():
        try:
            return request(local, "http://127.0.0.1:8080/redundancy/workspace-revision", timeout=0.5).get("digest")
        except (OSError, ValueError, AttributeError):
            return None

    def local_workspace_status():
        return request(local, "http://127.0.0.1:8080/redundancy/workspace-revision", timeout=1)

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

    def get_active_role():
        return read_cluster()[1]

    def summary(quorum_ok=False, role=None, reachable=False, state="unknown", last_sync_ms=0,
                workspace="unknown"):
        return {
            "quorum_ok": quorum_ok,
            "active_node": role[0] if role else "",
            "revision": role[1] if role else None,
            "standby_reachable": reachable,
            "screen_sync_state": state,
            "last_sync_time_ms": last_sync_ms,
            "workspace_applied_state": workspace,
        }

    snapshot = (time.monotonic(), summary())

    def publish(**fields):
        nonlocal snapshot
        snapshot = (time.monotonic(), summary(**fields))

    def get_summary():
        sampled_at, current = snapshot
        return current if time.monotonic() - sampled_at <= 15 else summary()

    class PeerServer(ThreadingHTTPServer):
        def get_request(self):
            connection, address = super().get_request()
            connection.settimeout(6)
            return connection, address

    class StatusHandler(BaseHTTPRequestHandler):
        def log_message(self, *_args):
            pass

        def reply(self, payload, code=200):
            body = json.dumps(payload).encode()
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def apply_request(self, allow_relay):
            try:
                if self.path not in ("/workspace-apply", "/workspace-prepare", "/workspace-install"):
                    self.reply({"ok": False, "error": "Unsupported action."}, 404)
                    return
                token = self.headers.get("Cookie", "")
                if not re.fullmatch(r"OPCBRIDGE_ADMIN_TOKEN=r1-[0-9a-f]{64}", token):
                    self.reply({"ok": False, "error": "Sign in again through the shared IP."}, 403)
                    return
                length = int(self.headers.get("Content-Length", "0"))
                if not 0 < length <= 16 * 1024 * 1024:
                    self.reply({"ok": False, "error": "Invalid import size."}, 400)
                    return
                raw = self.rfile.read(length)
                body = json.loads(raw)
                target = body["target_peer"]
                if body["cluster_identity"] != cluster_identity or target not in peers:
                    self.reply({"ok": False, "error": "The import targets a different cluster."}, 409)
                    return
                if target == member:
                    quorum, _role = read_cluster()
                    if not quorum:
                        self.reply({"ok": False, "error": "The destination cannot confirm quorum."}, 409)
                        return
                    opener, url = local, "http://127.0.0.1:8080/redundancy" + self.path
                elif allow_relay:
                    opener, url = client, remote_url + self.path
                else:
                    self.reply({"ok": False, "error": "The import targets a different peer."}, 409)
                    return
                req = Request(url, data=raw, method="POST", headers={
                    "Content-Type": "application/json", "Cookie": token
                })
                try:
                    with opener.open(req, timeout=40) as result:
                        self.reply(json.load(result), result.status)
                except HTTPError as error:
                    try:
                        payload = json.load(error)
                    except ValueError:
                        payload = {"ok": False, "error": "The destination did not accept the import request."}
                    self.reply(payload, error.code)
            except (ValueError, KeyError, TypeError):
                self.reply({"ok": False, "error": "Invalid Workspace import."}, 400)
            except (OSError, TimeoutError):
                self.reply({"ok": False, "error": "The destination could not confirm the import. Check its Workspace before retrying."}, 502)

        def status_request(self, route):
            query = parse_qs(route.query)
            path = query.get("path", [""])[0]
            digest = query.get("revision", [""])[0]
            if not path or len(digest) != 64 or any(char not in "0123456789abcdef" for char in digest):
                raise ValueError("Invalid screen revision.")
            return path, digest

    class LocalStatus(StatusHandler):
        def do_POST(self):
            if self.path in ("/workspace-plan", "/workspace-commit", "/workspace-complete"):
                self.workspace_plan_request()
                return
            self.apply_request(allow_relay=True)

        def workspace_plan_request(self):
            if workspace_plans is None:
                self.reply({"ok": False, "error": "Workspace plan storage is unavailable."}, 503)
                return
            try:
                cookie = self.headers.get("Cookie", "")
                if not re.fullmatch(r"OPCBRIDGE_ADMIN_TOKEN=r1-[0-9a-f]{64}", cookie):
                    self.reply({"ok": False, "error": "Sign in again through the shared IP."}, 403)
                    return
                auth = Request("http://127.0.0.1:8080/auth/status", headers={"Cookie": cookie})
                with local.open(auth, timeout=5) as response:
                    status = json.load(response)
                if not status.get("user_logged_in") or "opcbridge.edit_config" not in status.get("user", {}).get("permissions", []):
                    self.reply({"ok": False, "error": "Workspace editing permission is required."}, 403)
                    return
                if urlsplit(self.path).path == "/workspace-authority":
                    quorum, role = read_cluster()
                    if not quorum or not role or role[0] != member:
                        raise RuntimeError("Open SCADA on the active peer before preparing this change.")
                    self.reply({"ok": True, "cluster_identity": cluster_identity, "revision": int(role[1])})
                    return
                if self.command == "GET":
                    self.reply({"ok": True, "peer": member, "plan": workspace_plans()})
                    return
                length = int(self.headers.get("Content-Length", "0"))
                if not 0 < length <= 4096:
                    raise ValueError("Invalid Workspace plan size.")
                intent = json.loads(self.rfile.read(length))
                if not isinstance(intent, dict) or intent.get("cluster_identity") != cluster_identity:
                    raise ValueError("The Workspace plan targets a different cluster.")
                if self.path == "/workspace-commit":
                    self.reply({"ok": True, "plan": workspace_plans(intent, "commit")})
                    return
                if self.path == "/workspace-complete":
                    plan = workspace_plans()
                    if not plan or plan["operation_id"] != intent["operation_id"] or plan["phase"] not in ("committed", "applied"):
                        raise RuntimeError("The committed Workspace operation changed.")
                    if plan["phase"] == "committed":
                        local_status = local_workspace_status()
                        peer_status = request(client, remote_url + "/workspace-revision", timeout=2)
                        if not all(status.get("ready_for_takeover") and status.get("digest") == plan["candidate_revision"]
                                   for status in (local_status, peer_status)):
                            self.reply({"ok": True, "pending": True}, 202)
                            return
                    self.reply({"ok": True, "plan": workspace_plans(intent, "complete")})
                    return
                self.reply({"ok": True, "plan": workspace_plans(intent)})
            except (ValueError, TypeError, KeyError) as error:
                self.reply({"ok": False, "error": str(error)}, 400)
            except RuntimeError as error:
                self.reply({"ok": False, "error": str(error)}, 409)
            except OSError:
                self.reply({"ok": False, "error": "Could not confirm the Workspace plan with quorum."}, 502)

        def do_GET(self):
            route = urlsplit(self.path)
            if route.path in ("/workspace-plan", "/workspace-authority"):
                self.workspace_plan_request()
                return
            if route.path == "/summary":
                self.reply(get_summary())
                return
            if route.path == "/workspace-preview":
                try:
                    source = workspace_catalog(client, remote_url + "/workspace-catalog")
                    target = local_workspace_catalog()
                    revisions = {other: source.pop("applied_revision", None), member: local_workspace_digest()}
                    names_file = directory.parent / "member-names.json"
                    names = json.loads(names_file.read_text()) if names_file.exists() else {}
                    self.reply({"source_peer": other, "target_peer": member, "target_host": host,
                                "cluster_identity": cluster_identity,
                                "source": source, "target": target, "applied_revisions": revisions,
                                "node_names": names})
                except (OSError, ValueError, KeyError, AttributeError, TypeError):
                    self.send_error(503, "The saved Workspace catalog is unavailable on one or both peers")
                return
            if route.path != "/status":
                self.send_error(404)
                return
            try:
                path, digest = self.status_request(route)
                role = get_active_role()
                if not role or role[0] != member:
                    self.reply({"state": "unavailable"})
                    return
                if local_digest(path) != digest:
                    self.reply({"state": "superseded"})
                    return
                query = urlencode({"path": path, "revision": digest})
                peer_result = request(client, remote_url + "/status?" + query)
                verified = peer_result.get("revision") == role[1] and get_active_role() == role
                self.reply({"state": peer_result["state"] if verified else "pending"})
            except (OSError, ValueError, KeyError, TypeError):
                self.reply({"state": "pending"})

    class ScreenSource(StatusHandler):
        def do_POST(self):
            cert = self.connection.getpeercert()
            names = {value for item in cert.get("subject", ()) for key, value in item if key == "commonName"}
            if names != {other}:
                self.send_error(403)
                return
            if self.path in ("/accounts-action", "/activation-check", "/activation-guard", "/activation-start"):
                try:
                    length = int(self.headers.get("Content-Length", "0"))
                    if not 0 < length <= 128 * 1024:
                        raise ValueError("Invalid peer setup request size.")
                    body = json.loads(self.rfile.read(length))
                    from enrollment import control_request
                    status, result = control_request(self.path, body)
                    self.reply(result, status)
                except (ValueError, TypeError):
                    self.reply({"ok": False, "error": "Invalid peer setup request."}, 400)
                except OSError:
                    self.reply({"ok": False, "error": "The peer enrollment service is unavailable."}, 503)
                return
            self.apply_request(allow_relay=False)

        def do_GET(self):
            cert = self.connection.getpeercert()
            names = {value for item in cert.get("subject", ()) for key, value in item if key == "commonName"}
            if names != {other}:
                self.send_error(403)
                return
            route = urlsplit(self.path)
            if route.path == "/workspace-revision":
                try:
                    self.reply(local_workspace_status())
                except (OSError, ValueError):
                    self.send_error(503, "The local Workspace revision is unavailable")
                return
            if route.path == "/workspace-catalog":
                try:
                    catalog = local_workspace_catalog()
                    catalog["applied_revision"] = local_workspace_digest()
                    self.reply({"ok": True, "complete": True, **catalog})
                except (OSError, ValueError, KeyError, AttributeError, TypeError):
                    self.send_error(503, "The local Workspace catalog is unavailable")
                return
            if route.path not in ("/api/screens", "/api/screens/file", "/status", "/summary"):
                self.send_error(404)
                return
            try:
                role = get_active_role()
                if route.path == "/summary":
                    if not role or role[0] != other:
                        self.send_error(409, "This peer is not the standby")
                        return
                    self.reply({**get_summary(), "workspace_digest": local_workspace_digest()})
                    return
                if route.path == "/status":
                    if not role or role[0] != other:
                        self.send_error(409, "This peer is not the standby")
                        return
                    path, digest = self.status_request(route)
                    decision = screen_sync_decision(revisions.get(path), local_digest(path), digest)
                    states = {"match": "synced", "copy": "pending", "conflict": "conflict"}
                    if get_active_role() != role:
                        self.send_error(409, "Active role changed")
                        return
                    self.reply({"revision": role[1], "state": states[decision]})
                    return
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
                result = {"revision": role[1], "data": payload}
                if route.path == "/api/screens":
                    result["workspace_digest"] = local_workspace_digest()
                self.reply(result)
            except (OSError, ValueError, KeyError, TypeError):
                self.send_error(503, "Screen source unavailable")

    tls = tls_context(ssl.Purpose.CLIENT_AUTH)
    tls.verify_mode = ssl.CERT_REQUIRED
    with (
        PeerServer((host, SYNC_PORT), ScreenSource) as server,
        PeerServer(("127.0.0.1", status_port), LocalStatus) as status_server,
    ):
        server.socket = tls.wrap_socket(server.socket, server_side=True, do_handshake_on_connect=False)
        for listener in (server, status_server):
            threading.Thread(target=listener.serve_forever, daemon=True).start()
        epoch = None
        previous = None
        last_matching_inventory = None
        last_sync_ms = 0

        def announce(message):
            nonlocal previous
            if message != previous:
                print(message, flush=True)
                previous = message

        announce(f"{member}: screen sync listening on TCP {SYNC_PORT}")
        try:
            while True:
                quorum_ok = False
                role = None
                try:
                    quorum_ok, role = read_cluster()
                    if role and role[0] == other:
                        payload = request(client, remote_url + "/api/screens")
                        if payload["revision"] != role[1]:
                            raise ValueError("Active role changed")
                        current = payload["data"]
                        peer_workspace = payload.get("workspace_digest")
                        local_inventory = read_inventory(local_url)
                        conflicted = bool(local_inventory.keys() - current.keys())
                        for path, digest in current.items():
                            existing = local_inventory.get(path)
                            decision = screen_sync_decision(revisions.get(path), existing, digest)
                            if decision == "match":
                                remember(path, digest)
                                continue
                            if decision == "conflict":
                                conflicted = True
                                announce(f"Conflict: {path} differs from the last matching revision. Keeping the standby copy.")
                                continue
                            publish(quorum_ok=True, role=role, reachable=True,
                                    state="conflict" if conflicted else "pending",
                                    last_sync_ms=last_sync_ms)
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
                        if get_active_role() != role:
                            raise ValueError("Active role changed")
                        if not conflicted and current != last_matching_inventory:
                            last_matching_inventory = current.copy()
                            last_sync_ms = time.time_ns() // 1_000_000
                        publish(quorum_ok=True, role=role, reachable=True,
                                state="conflict" if conflicted else "synced", last_sync_ms=last_sync_ms,
                                workspace=workspace_status(local_workspace_digest(), peer_workspace))
                        if role != epoch:
                            epoch = role
                            announce(f"Ready: following saves from {other}")
                    elif role and role[0] == member:
                        epoch = None
                        announce("Active: serving saved screens to the standby")
                        result = request(client, remote_url + "/summary")
                        workspace = workspace_status(local_workspace_digest(), result.get("workspace_digest"))
                        quorum_ok, fresh_role = read_cluster()
                        confirmed = fresh_role == role and result.get("revision") == role[1]
                        if confirmed:
                            last_sync_ms = max(last_sync_ms, result["last_sync_time_ms"])
                        publish(quorum_ok=quorum_ok, role=fresh_role, reachable=fresh_role == role,
                                state=result["screen_sync_state"] if confirmed else "unknown",
                                last_sync_ms=last_sync_ms, workspace=workspace if confirmed else "unknown")
                    else:
                        publish(quorum_ok=quorum_ok, last_sync_ms=last_sync_ms)
                        announce("Waiting for a confirmed active peer")
                except (OSError, ValueError, KeyError, TypeError):
                    # A failed peer read doesn't invalidate a successful quorum read.
                    publish(quorum_ok=quorum_ok, role=role, last_sync_ms=last_sync_ms)
                    if not role or role[0] != member:
                        announce("Screen sync waiting for the peer or quorum; will retry")
                time.sleep(SYNC_INTERVAL)
        except KeyboardInterrupt:
            return 0
        finally:
            status_server.shutdown()
            server.shutdown()
