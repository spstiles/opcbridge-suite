"""Read-only screen revision comparison for the isolated redundancy lab."""

import hashlib
import json
from urllib.parse import urlencode, urlsplit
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
