import contextlib
import io
import ipaddress
import json
import os
from pathlib import Path
import sys
import tempfile
import threading
import types
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "redundancy"))
import enrollment
import lab


class EnrollmentTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory()
        cls.directory = Path(cls.temporary.name)
        cls.cluster = cls.directory / "cluster"
        with contextlib.redirect_stdout(io.StringIO()):
            lab.initialize(cls.cluster, [ipaddress.IPv4Address(address) for address in
                           ("192.0.2.11", "192.0.2.12", "192.0.2.13")])
        for member in lab.MEMBERS:
            file = cls.cluster / member / "etcd.json"
            config = json.loads(file.read_text())
            config["data-dir"] = "/var/lib/opcbridge-quorum/" + ("witness" if member == "witness" else "peer")
            file.write_text(json.dumps(config))

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def bundle(self, member="peer1"):
        return {"member": member, "files": {name: (self.cluster / member / name).read_text()
                                          for name in enrollment.FILES}}

    def test_persisted_membership_is_retryable_and_conflicting_replacement_is_rejected(self):
        with tempfile.TemporaryDirectory() as root:
            destination = Path(root) / "peer"
            destination.mkdir()
            real_command = enrollment.command
            calls = []

            def command(*args, **kwargs):
                if args[0] == "systemctl":
                    calls.append(args)
                    return ""
                return real_command(*args, **kwargs)

            with patch.object(enrollment, "ROOT", Path(root)),                     patch.object(enrollment, "command", command), patch.object(enrollment.os, "chown"),                     patch.object(enrollment.pwd, "getpwnam", return_value=types.SimpleNamespace(pw_gid=os.getgid())):
                bundle = self.bundle()
                enrollment.install_bundle("peer", bundle)
                enrollment.install_bundle("peer", bundle)
                self.assertEqual(len(calls), 4)
                self.assertEqual(sum(call[-1] == "opcbridge-lab-screen-sync.service" for call in calls), 2)
                self.assertEqual((destination / "member.key").read_text(), bundle["files"]["member.key"])
                with self.assertRaisesRegex(ValueError, "different cluster"):
                    enrollment.install_bundle("peer", self.bundle("peer2"))

    def test_wrong_peer_pairing_code_stops_before_any_membership_install(self):
        body = {"local_address": "192.0.2.11", "other_address": "192.0.2.12",
                "witness_address": "192.0.2.13", "shared_address": "192.0.2.14",
                "other_code": "incorrect"}
        interfaces = json.dumps([{"addr_info": [{"local": "192.0.2.11"}]}])
        with patch.object(enrollment, "command", return_value=interfaces), \
             patch.object(enrollment, "paired_request", side_effect=ValueError("The pairing code is incorrect.")) as request, \
             patch.object(enrollment, "install_bundle") as install:
            with self.assertRaisesRegex(ValueError, "pairing code"):
                enrollment.enroll_cluster("peer", body)
            request.assert_called_once_with("192.0.2.12", "incorrect", "/identity")
            install.assert_not_called()

    def test_witness_accepts_identical_retry_but_keeps_existing_membership(self):
        with tempfile.TemporaryDirectory() as root:
            (Path(root) / "witness").mkdir()
            real_command = enrollment.command
            def command(*args, **kwargs):
                return "" if args[0] == "systemctl" else real_command(*args, **kwargs)
            with patch.object(enrollment, "ROOT", Path(root)), patch.object(enrollment, "command", command), patch.object(enrollment.os, "chown"), patch.object(enrollment.pwd, "getpwnam", return_value=types.SimpleNamespace(pw_gid=os.getgid())):
                bundle = self.bundle("witness")
                enrollment.install_bundle("witness", bundle)
                enrollment.install_bundle("witness", bundle)
                changed = self.bundle("witness")
                config = json.loads(changed["files"]["etcd.json"])
                config["initial-cluster-token"] += "-different"
                changed["files"]["etcd.json"] = json.dumps(config)
                with self.assertRaisesRegex(ValueError, "different cluster"):
                    enrollment.install_bundle("witness", changed)
                self.assertEqual((Path(root) / "witness/etcd.json").read_text(), bundle["files"]["etcd.json"])

    def test_rejects_untrusted_paths_and_wrong_machine_type_before_installation(self):
        with tempfile.TemporaryDirectory() as root, patch.object(enrollment, "ROOT", Path(root)):
            with self.assertRaisesRegex(ValueError, "wrong installation type"):
                enrollment.install_bundle("witness", self.bundle())
            bundle = self.bundle()
            config = json.loads(bundle["files"]["etcd.json"])
            config["data-dir"] = "/tmp/arbitrary"
            bundle["files"]["etcd.json"] = json.dumps(config)
            with self.assertRaisesRegex(ValueError, "storage path"):
                enrollment.install_bundle("peer", bundle)
            self.assertFalse((Path(root) / "peer").exists())

    def test_wrong_certificate_key_pair_never_publishes_a_member(self):
        with tempfile.TemporaryDirectory() as root:
            (Path(root) / "peer").mkdir()
            bundle = self.bundle()
            bundle["files"]["member.key"] = self.bundle("peer2")["files"]["member.key"]
            with patch.object(enrollment, "ROOT", Path(root)):
                with self.assertRaisesRegex(ValueError, "private key differ"):
                    enrollment.install_bundle("peer", bundle)
            self.assertEqual(list((Path(root) / "peer").iterdir()), [])


    def test_enrolled_channel_requires_mutual_tls_and_the_other_peer_identity(self):
        import shutil
        for server_member in ("peer2", "witness"):
            with self.subTest(server_member=server_member), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                shutil.copytree(self.cluster / "peer1", root / "peer")
                config_path = root / "peer/etcd.json"
                config = json.loads(config_path.read_text())
                config["initial-cluster"] = config["initial-cluster"].replace("192.0.2.12", "127.0.0.1")
                config_path.write_text(json.dumps(config))
                received = []
                class Handler(enrollment.BaseHTTPRequestHandler):
                    def log_message(self, *_args):
                        pass
                    def do_POST(self):
                        names = {value for item in self.connection.getpeercert()["subject"]
                                 for key, value in item if key == "commonName"}
                        received.append((names, self.headers.get("Authorization")))
                        payload = b'{"ok":true}'
                        self.send_response(200)
                        self.send_header("Content-Length", str(len(payload)))
                        self.end_headers()
                        self.wfile.write(payload)
                context = enrollment.ssl.SSLContext(enrollment.ssl.PROTOCOL_TLS_SERVER)
                bundle = self.cluster / server_member
                context.load_cert_chain(bundle / "member.crt", bundle / "member.key")
                context.load_verify_locations(cafile=str(bundle / "ca.crt"))
                context.verify_mode = enrollment.ssl.CERT_REQUIRED
                with enrollment.ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
                    server.socket = context.wrap_socket(server.socket, server_side=True)
                    thread = threading.Thread(target=server.serve_forever, daemon=True)
                    thread.start()
                    try:
                        with patch.object(enrollment, "ROOT", root), \
                             patch.object(enrollment, "PEER_SETUP_PORT", server.server_port):
                            if server_member == "peer2":
                                self.assertTrue(enrollment.cluster_request("127.0.0.1", "/accounts-action", {"action": "summary"})["ok"])
                                self.assertEqual(received, [({"peer1"}, None)])
                            else:
                                with self.assertRaisesRegex(ValueError, "certificate"):
                                    enrollment.cluster_request("127.0.0.1", "/accounts-action", {"action": "summary"})
                                self.assertEqual(received, [])
                    finally:
                        server.shutdown()
                        thread.join()

    def test_pairing_pins_certificate_before_sending_authorization(self):
        requests = []
        class Handler(enrollment.BaseHTTPRequestHandler):
            def log_message(self, *_args):
                pass

            def do_GET(self):
                requests.append(self.headers.get("Authorization"))
                data = b'{"ok":true}'
                self.send_response(200)
                self.send_header("Content-Length", str(len(data)))
                self.end_headers()
                self.wfile.write(data)

        context = enrollment.ssl.SSLContext(enrollment.ssl.PROTOCOL_TLS_SERVER)
        bundle = self.cluster / "peer1"
        context.load_cert_chain(bundle / "member.crt", bundle / "member.key")
        with enrollment.ThreadingHTTPServer(("127.0.0.1", 0), Handler) as server:
            server.socket = context.wrap_socket(server.socket, server_side=True)
            thread = threading.Thread(target=server.serve_forever, daemon=True)
            thread.start()
            token = "a" * 32
            certificate = enrollment.ssl.PEM_cert_to_DER_cert((bundle / "member.crt").read_text())
            fingerprint = enrollment.hashlib.sha256(certificate).hexdigest()
            try:
                with patch.object(enrollment, "PORT", server.server_port):
                    with self.assertRaisesRegex(ValueError, "certificate"):
                        enrollment.paired_request("127.0.0.1", "0" * 64 + "." + token, "/identity")
                    self.assertEqual(requests, [])
                    self.assertTrue(enrollment.paired_request("127.0.0.1", fingerprint + "." + token, "/identity")["ok"])
                    self.assertEqual(requests, ["Bearer " + token])
                    self.assertTrue(enrollment.paired_request("127.0.0.1", None, "/identity")["ok"])
                    self.assertEqual(requests, ["Bearer " + token, None])
            finally:
                server.shutdown()
                thread.join()


if __name__ == "__main__":
    unittest.main()
