"""Coordinate one account source through the enrolled, pinned peer channel."""
import http.client
import ipaddress
import json
from pathlib import Path
import time

import activation
import enrollment


def local_action(body):
    secret = (Path(enrollment.SOCKET).parent / "accounts-token").read_text().strip()
    connection = http.client.HTTPConnection("127.0.0.1", 3010, timeout=90)
    try:
        connection.request("POST", "/api/redundancy/accounts-local", json.dumps(body),
                           {"Content-Type": "application/json", "X-OPCBridge-Enrollment": secret})
        response = connection.getresponse()
        result = json.loads(response.read(256 * 1024))
        if response.status != 200 or not result.get("ok"):
            raise ValueError(result.get("error", "Account setup could not finish."))
        return result
    finally:
        connection.close()


def peer_action(body):
    identity, config = activation.cluster_identity()
    if body.get("cluster_identity") != identity:
        raise ValueError("Account setup targets a different cluster.")
    members = dict(item.split("=", 1) for item in config["initial-cluster"].split(","))
    from urllib.parse import urlsplit
    addresses = {name: str(ipaddress.IPv4Address(urlsplit(url).hostname)) for name, url in members.items()}
    action = body.get("action")
    source = body.get("source")
    if action not in ("summary", "source-check", "configure", "login", "verify", "logout", "complete", "invalidate"):
        raise ValueError("Unsupported account setup action.")
    if action != "summary" and source not in ("peer1", "peer2"):
        raise ValueError("Choose one of the enrolled servers as the account source.")
    if action in ("source-check", "login", "logout") and source != config["name"]:
        raise ValueError("This action must run on the selected account source.")
    if action == "configure" and source == config["name"]:
        raise ValueError("The account source cannot synchronize from itself.")
    if action == "invalidate":
        (enrollment.ROOT / "enrollment/accounts.json").unlink(missing_ok=True)
        return {"ok": True}
    if action == "complete":
        record = {"cluster_identity": identity, "source": source,
                  "source_address": addresses[source], "shared_login_verified": body.get("shared_login_verified") is True,
                  "updated_ms": int(time.time() * 1000)}
        enrollment.atomic_json(enrollment.ROOT / "enrollment/accounts.json", record)
        return {"ok": True, **record}
    request = {**body, "source_address": addresses.get(source)}
    if action == "login":
        # Host recognition uses the selected shared IP; it never becomes the directory source.
        shared = str(ipaddress.IPv4Address(body["shared_address"]))
        if shared in addresses.values():
            raise ValueError("The shared IP must differ from all members.")
        request["shared_address"] = shared
    return local_action(request)


def setup(body, preview=False):
    identity, config = activation.cluster_identity()
    local_member = config["name"]
    if local_member not in ("peer1", "peer2"):
        raise ValueError("Account setup must run on an OPCBridge server.")
    from urllib.parse import urlsplit
    members = dict(item.split("=", 1) for item in config["initial-cluster"].split(","))
    addresses = {peer: str(ipaddress.IPv4Address(urlsplit(url).hostname)) for peer, url in members.items()}
    plan_path = enrollment.ROOT / "enrollment/plan.json"
    names_path = enrollment.ROOT / "member-names.json"
    if plan_path.exists():
        names = json.loads(plan_path.read_text())["hostnames"]
    elif names_path.exists():
        names = json.loads(names_path.read_text())
    else:
        names = addresses
    other = "peer2" if local_member == "peer1" else "peer1"
    code = body["other_code"]
    def perform(peer, action, **fields):
        request = {"cluster_identity": identity, "action": action, **fields}
        if peer == local_member:
            return peer_action(request)
        return enrollment.paired_request(addresses[other], code, "/accounts-action", request, timeout=95)
    summaries = {peer: perform(peer, "summary") for peer in ("peer1", "peer2")}
    if preview:
        result = {"ok": True, "servers": {peer: {**summary, "hostname": names[peer]}
                  for peer, summary in summaries.items()}}
        # A failed final cleanup can leave a working directory pair without its acknowledgment.
        # Recover only from the configured source relationship and a real shared login on both cores.
        import re
        cookie = body.get("cookie", "")
        if re.fullmatch(r"OPCBRIDGE_ADMIN_TOKEN=r1-[0-9a-f]{64}", cookie):
            sources = [peer for peer, summary in summaries.items() if summary.get("mode") == "local"]
            if len(sources) == 1:
                source = sources[0]
                target = "peer2" if source == "peer1" else "peer1"
                central_url = summaries[target].get("central_url", "")
                central_host = urlsplit(central_url if "://" in central_url else "http://" + central_url).hostname
                if summaries[target].get("mode") == "central" and central_host == addresses[source]:
                    try:
                        for peer in (source, target):
                            perform(peer, "verify", source=source, cookie=cookie)
                        for peer in (target, source):
                            perform(peer, "complete", source=source, shared_login_verified=True)
                        result["accounts"] = {"source": source, "source_address": addresses[source],
                                              "shared_login_verified": True}
                    except ValueError as error:
                        result["verification_error"] = str(error)
        return result
    source = body["source"]
    if source not in summaries:
        raise ValueError("Choose one of the enrolled servers as the account source.")
    target = "peer2" if source == "peer1" else "peer1"
    credentials = {"source": source, "username": body["username"], "password": body["password"]}
    # Authenticate and check source mode before changing either server.
    perform(source, "source-check", **credentials)
    for peer in ("peer1", "peer2"):
        perform(peer, "invalidate", source=source)
    perform(target, "configure", source_name=names[source], **credentials)
    active_path = enrollment.ROOT / "enrollment/activation.json"
    activated = active_path.exists() and json.loads(active_path.read_text()).get("phase") == "enabled"
    if activated:
        shared = json.loads(active_path.read_text())["shared_address"]
        login = perform(source, "login", shared_address=shared, **credentials)
        cookie = login["cookie"]
        try:
            for peer in (source, target):
                perform(peer, "verify", source=source, cookie=cookie)
        finally:
            perform(source, "logout", source=source, cookie=cookie)
    for peer in (target, source):
        perform(peer, "complete", source=source, shared_login_verified=activated)
    return {"ok": True, "source": source, "hostname": names[source],
            "users": summaries[source]["users"], "shared_login_verified": activated}
