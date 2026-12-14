import json
from pathlib import Path
from subprocess import CompletedProcess
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "redundancy"))
import boot_services as boot


class BootServicesTests(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory()
        self.addCleanup(scratch.cleanup)
        self.directory = Path(scratch.name) / "saved witness"
        self.directory.mkdir()
        (self.directory / "data" / "member").mkdir(parents=True)
        for filename in ("ca.crt", "member.crt", "member.key"):
            (self.directory / filename).touch()
        (self.directory / "etcd.json").write_text(json.dumps({
            "name": "witness", "data-dir": "data",
            "listen-client-urls": "https://127.0.0.1:2379",
            "listen-peer-urls": "https://192.0.2.53:2380"
        }))
        self.commands = []
        self.units = {}
        fixture = CompletedProcess([], 0, json.dumps([{
            "addr_info": [{"local": "127.0.0.1"}, {"local": "192.0.2.53"}]
        }]))
        mocks = (
            patch.object(boot.os, "geteuid", return_value=0),
            patch.object(boot.pwd, "getpwuid", return_value=type("Owner", (), {"pw_uid": 1000, "pw_name": "lab"})()),
            patch.object(boot.shutil, "which", return_value="/usr/bin/etcd"),
            patch.object(boot.subprocess, "run", return_value=fixture),
            patch.object(boot, "systemctl", side_effect=self.systemctl),
            patch.object(boot, "install_unit", side_effect=lambda name, content: self.units.update({name: content})),
            patch.object(boot, "service_pid", side_effect=lambda name: 123 if name == "etcd.service" else 0),
            patch.object(boot, "listener_pids", return_value={123}),
        )
        for mock in mocks:
            mock.start()
            self.addCleanup(mock.stop)

    def systemctl(self, *args, **_kwargs):
        self.commands.append(args)
        return CompletedProcess(args, 0, "enabled" if args[0] == "is-enabled" else "")

    def test_package_service_conflict_leaves_services_in_place_without_opt_in(self):
        with self.assertRaisesRegex(ValueError, "--replace-package-etcd"):
            boot.boot_services(self.directory, False)
        self.assertEqual(self.units, {})
        self.assertEqual(self.commands, [("is-enabled", "etcd.service")])

    def test_witness_service_uses_existing_bundle_and_replaces_only_opted_in_package(self):
        boot.boot_services(self.directory, True)
        self.assertEqual(list(self.units), [boot.ETCD_UNIT])
        self.assertIn(f"WorkingDirectory={self.directory}\n", self.units[boot.ETCD_UNIT])
        self.assertIn("ExecStart=/usr/bin/env etcd --config-file etcd.json", self.units[boot.ETCD_UNIT])
        self.assertIn(("disable", "--now", "etcd.service"), self.commands)
        self.assertIn(("enable", boot.ETCD_UNIT), self.commands)
        self.assertTrue((self.directory / "data" / "member").is_dir())

    def test_unidentified_listener_leaves_package_service_in_place(self):
        with patch.object(boot, "listener_pids", return_value={987}):
            with self.assertRaisesRegex(ValueError, "PID 987"):
                boot.boot_services(self.directory, True)
        self.assertEqual(self.units, {})
        self.assertEqual(self.commands, [])

    def test_peer_uses_saved_role_bundle_and_enables_screen_sync(self):
        config_path = self.directory / "etcd.json"
        config = json.loads(config_path.read_text())
        config["name"] = "peer1"
        config_path.write_text(json.dumps(config))
        enrollment = self.directory.parent / "role.env"
        enrollment.write_text(f'OPCBRIDGE_MEMBER_DIR="{self.directory}"\n')
        with patch.object(boot, "ROLE_CONFIG", enrollment), \
             patch.object(boot, "listener_pids", side_effect=[{123}, set()]):
            boot.boot_services(None, True)
        self.assertEqual(list(self.units), [boot.ETCD_UNIT, boot.SYNC_UNIT])
        self.assertIn(f'sync-screens "{self.directory}"', self.units[boot.SYNC_UNIT])
        self.assertIn(("enable", boot.SYNC_UNIT, "opcbridge-redundancy-role.service"), self.commands)
