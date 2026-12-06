"""One lab-only test register. This service never connects to a PLC."""

from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import ssl
from urllib.error import HTTPError
from urllib.parse import urlsplit
from urllib.request import HTTPSHandler, ProxyHandler, Request, build_opener

from screen_sync import DirectPeerRequests


PORT = 2383
REGISTER = "/register"


def register_value(value):
    if type(value) is not int or not -(2 ** 31) <= value < 2 ** 31:
        raise ValueError("The test register requires a signed 32-bit integer.")
    return value


def role_revision(value):
    if type(value) is not int or not 1 <= value < 2 ** 63:
        raise ValueError("The active role revision must be a positive integer.")
    return value


def tls_context(directory, purpose):
    context = ssl.create_default_context(purpose, cafile=str(directory / "ca.crt"))
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    context.load_cert_chain(directory / "member.crt", directory / "member.key")
    return context


def witness_address(directory):
    config = json.loads((directory / "etcd.json").read_text(encoding="utf-8"))
    members = dict(entry.split("=", 1) for entry in config["initial-cluster"].split(","))
    return urlsplit(members["witness"]).hostname


def serve_register(directory, read_register, write_register):
    address = witness_address(directory)

    class RegisterServer(ThreadingHTTPServer):
        def get_request(self):
            connection, remote = super().get_request()
            connection.settimeout(6)
            return connection, remote

    class RegisterHandler(BaseHTTPRequestHandler):
        def log_message(self, *_args):
            pass

        def reply(self, status, payload):
            body = json.dumps(payload).encode()
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def peer(self):
            cert = self.connection.getpeercert()
            names = tuple(value for item in cert.get("subject", ()) for key, value in item
                          if key == "commonName")
            if names in (("peer1",), ("peer2",)):
                return names[0]
            self.reply(403, {"error": "An OPCBridge peer certificate is required."})
            return None

        def do_GET(self):
            if self.path != REGISTER:
                self.send_error(404)
                return
            if not self.peer():
                return
            try:
                value = read_register()
            except (OSError, ValueError):
                self.reply(503, {"error": "Test register quorum unavailable."})
                return
            self.reply(200, {"value": value})

        def do_PUT(self):
            if self.path != REGISTER:
                self.send_error(404)
                return
            peer = self.peer()
            if not peer:
                return
            try:
                length = int(self.headers.get("Content-Length", 0))
                if not 0 < length <= 1024:
                    raise ValueError("Invalid test register request size.")
                payload = json.loads(self.rfile.read(length))
                if not isinstance(payload, dict):
                    raise ValueError("Expected a test register request object.")
                value = register_value(payload.get("value"))
                revision = role_revision(payload.get("revision"))
            except (OSError, ValueError) as error:
                self.reply(400, {"error": str(error)})
                return
            try:
                accepted = write_register(peer, revision, value)
            except (OSError, ValueError):
                self.reply(503, {"error": "Write not confirmed: quorum unavailable."})
                return
            if not accepted:
                self.reply(409, {"error": "Write rejected: this peer no longer holds that active role.",
                                 "peer": peer, "revision": revision})
                return
            self.reply(200, {"accepted": True, "peer": peer, "revision": revision, "value": value})

    context = tls_context(directory, ssl.Purpose.CLIENT_AUTH)
    context.verify_mode = ssl.CERT_REQUIRED
    with RegisterServer((address, PORT), RegisterHandler) as server:
        server.socket = context.wrap_socket(server.socket, server_side=True, do_handshake_on_connect=False)
        print(f"Simulated PLC listening on TCP {PORT}.", flush=True)
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            return 0


def access_register(directory, value=None, revision=None):
    opener = build_opener(ProxyHandler({}), DirectPeerRequests(),
                          HTTPSHandler(context=tls_context(directory, ssl.Purpose.SERVER_AUTH)))
    url = f"https://{witness_address(directory)}:{PORT}{REGISTER}"
    request = Request(url)
    if value is not None:
        data = {"value": register_value(value), "revision": role_revision(revision)}
        request = Request(url, data=json.dumps(data).encode(), method="PUT",
                          headers={"Content-Type": "application/json"})
    try:
        with opener.open(request, timeout=6) as response:
            print(json.dumps(json.load(response), indent=2))
        return 0
    except HTTPError as error:
        print(json.dumps(json.load(error), indent=2))
        return 1
