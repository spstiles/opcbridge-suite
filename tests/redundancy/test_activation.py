import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "redundancy"))
import activation
import enrollment


class ActivationTests(unittest.TestCase):
    def test_both_bridges_are_guarded_before_either_role_starts(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "enrollment").mkdir()
            (root / "enrollment/accounts.json").write_text(json.dumps({"cluster_identity": "cluster", "source": "peer1", "shared_login_verified": True}))
            plan = {"addresses": ["192.168.217.143", "192.168.217.145", "192.168.217.146", "192.168.217.150"],
                    "hostnames": {"peer1": "lmde1", "peer2": "lmde2", "witness": "witness"}}
            (root / "enrollment/plan.json").write_text(json.dumps(plan))
            events = []

            def remote(_address, _code, route, body, **_kwargs):
                self.assertEqual(body["shared_address"], "192.168.217.140")
                events.append(route)
                return {"ok": True}

            with patch.object(enrollment, "ROOT", root),                     patch.object(activation, "cluster_identity", return_value=("cluster", {"name": "peer1"})),                     patch.object(activation, "activation_plan", return_value=({}, None)),                     patch.object(enrollment, "paired_request", side_effect=remote),                     patch.object(activation, "prepare_activation", side_effect=lambda _: events.append("local guard")),                     patch.object(activation, "start_activation", side_effect=lambda _: events.append("local start")):
                result = activation.activate_cluster({"shared_address": "192.168.217.140", "other_code": "code"})
            self.assertTrue(result["enabled"])
            self.assertEqual(events, ["/activation-check", "/activation-guard", "local guard",
                                      "/activation-start", "local start"])
            self.assertEqual(json.loads((root / "enrollment/plan.json").read_text())["addresses"][3],
                             "192.168.217.140")

    def test_failed_guard_prevents_starting_either_role(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "enrollment").mkdir()
            (root / "enrollment/accounts.json").write_text(json.dumps({"cluster_identity": "cluster", "source": "peer1", "shared_login_verified": True}))
            (root / "enrollment/plan.json").write_text(json.dumps({
                "addresses": ["192.0.2.1", "192.0.2.2", "192.0.2.3", "192.0.2.50"], "hostnames": {}
            }))

            def remote(_address, _code, route, _body, **_kwargs):
                if route == "/activation-guard":
                    raise ValueError("Guard failed")
                return {"ok": True}

            with patch.object(enrollment, "ROOT", root),                     patch.object(activation, "cluster_identity", return_value=("cluster", {"name": "peer1"})),                     patch.object(activation, "activation_plan", return_value=({}, None)),                     patch.object(enrollment, "paired_request", side_effect=remote),                     patch.object(activation, "start_activation") as start:
                with self.assertRaisesRegex(ValueError, "Guard failed"):
                    activation.activate_cluster({"shared_address": "192.0.2.60", "other_code": "code"})
                start.assert_not_called()

    def test_activation_requires_account_setup_before_starting_roles(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "enrollment").mkdir()
            (root / "enrollment/plan.json").write_text(json.dumps({
                "addresses": ["192.0.2.1", "192.0.2.2", "192.0.2.3", "192.0.2.50"], "hostnames": {}
            }))
            with patch.object(enrollment, "ROOT", root), \
                 patch.object(activation, "cluster_identity", return_value=("cluster", {"name": "peer1"})), \
                 patch.object(activation, "start_activation") as start:
                with self.assertRaisesRegex(ValueError, "account source"):
                    activation.activate_cluster({"shared_address": "192.0.2.50", "other_code": "code"})
                start.assert_not_called()

    def test_retry_with_another_shared_ip_is_rejected_after_activation_begins(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "enrollment").mkdir()
            (root / "enrollment/activation.json").write_text(json.dumps({
                "shared_address": "192.168.217.140", "phase": "guarded"
            }))
            config = {
                "name": "peer1", "listen-peer-urls": "https://192.168.217.143:2380",
                "initial-cluster": "peer1=https://192.168.217.143:2380,peer2=https://192.168.217.145:2380,witness=https://192.168.217.146:2380"
            }
            interfaces = [{"ifname": "ens33", "addr_info": [{"local": "192.168.217.143", "prefixlen": 24}]}]
            with patch.object(enrollment, "ROOT", root),                     patch.object(activation, "cluster_identity", return_value=("cluster", config)),                     patch.object(enrollment, "enrollment_status", return_value={"quorum": True}),                     patch.object(enrollment, "command", return_value=json.dumps(interfaces)):
                with self.assertRaisesRegex(ValueError, "another shared IP"):
                    activation.activation_plan({"cluster_identity": "cluster", "shared_address": "192.168.217.150"})


if __name__ == "__main__":
    unittest.main()
