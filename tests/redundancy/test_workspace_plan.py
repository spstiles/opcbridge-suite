import base64
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "redundancy"))
from workspace_plan import (PLAN_KEY, REQUIRED_KEY, commit_workspace_plan, complete_workspace_plan,
                            read_workspace_plan, record_workspace_plan)


ACTIVE_KEY = "/opcbridge/lab/role/active"


class WorkspacePlanTests(unittest.TestCase):
    def setUp(self):
        self.intent = {
            "operation_id": "00000000-0000-0000-0000-000000000001",
            "authority_revision": 12,
            "expected_revisions": {"peer1": "a" * 64, "peer2": "b" * 64},
            "candidate_revision": "c" * 64,
            "writes": {"credentials": "not to be stored"},
        }
        self.records = {ACTIVE_KEY: {"mod_revision": 12, "value": base64.b64encode(b"peer1").decode()}}

    def test_records_revisions_in_a_compare_and_swap_without_persisting_files(self):
        def commit(compares, changes):
            self.assertEqual(compares, [f'mod("{ACTIVE_KEY}") = "12"', f'mod("{PLAN_KEY}") = "0"'])
            command, key, payload = changes[0].split()
            self.assertEqual((command, key), ("put", PLAN_KEY))
            self.records[key] = {"value": base64.b64encode(payload.encode()).decode(), "mod_revision": 13}
            return True

        plan = record_workspace_plan(self.intent, "peer1", ACTIVE_KEY, self.records, commit)
        restored = read_workspace_plan(self.records[PLAN_KEY])
        self.assertEqual(restored, plan)
        self.assertEqual(restored["phase"], "validated")
        self.assertNotIn("writes", restored)
        self.assertEqual(record_workspace_plan(self.intent, "peer1", ACTIVE_KEY, self.records,
                                               lambda *_: self.fail("Repeated plan should not write again")), plan)

    def test_refuses_an_old_leader_and_requires_the_authority_cas(self):
        with self.assertRaisesRegex(RuntimeError, "active peer changed"):
            record_workspace_plan(self.intent, "peer2", ACTIVE_KEY, self.records,
                                  lambda *_: self.fail("Standby should not publish"))
        with self.assertRaisesRegex(RuntimeError, "plan changed"):
            record_workspace_plan(self.intent, "peer1", ACTIVE_KEY, self.records, lambda *_: False)
        self.assertNotIn(PLAN_KEY, self.records)

    def test_commit_is_fenced_by_the_role_and_prepared_plan_revisions(self):
        def store(compares, changes):
            _, key, payload = changes[0].split()
            previous = self.records.get(key, {}).get("mod_revision", 0)
            expected = [f'mod("{PLAN_KEY}") = "{previous}"']
            if read_workspace_plan(self.records.get(key, {})) != committed_plan:
                expected.insert(0, f'mod("{ACTIVE_KEY}") = "12"')
            self.assertEqual(compares, expected)
            if len(changes) > 1:
                self.assertEqual(changes[1:], [f'put {REQUIRED_KEY} {self.intent["candidate_revision"]}'])
            self.records[key] = {
                "value": base64.b64encode(payload.encode()).decode(),
                "mod_revision": previous + 13,
            }
            return True

        def unexpected(*_):
            self.fail("The quorum record should not be written.")

        committed_plan = {}
        record_workspace_plan(self.intent, "peer1", ACTIVE_KEY, self.records, store)
        with self.assertRaisesRegex(RuntimeError, "proposal changed"):
            commit_workspace_plan({**self.intent, "candidate_revision": "d" * 64},
                                  "peer1", ACTIVE_KEY, self.records, unexpected)
        with self.assertRaisesRegex(RuntimeError, "active peer changed"):
            commit_workspace_plan(self.intent, "peer2", ACTIVE_KEY, self.records, unexpected)
        with self.assertRaisesRegex(RuntimeError, "before committing"):
            commit_workspace_plan(self.intent, "peer1", ACTIVE_KEY, self.records, lambda *_: False)
        self.assertEqual(read_workspace_plan(self.records[PLAN_KEY])["phase"], "validated")

        committed = commit_workspace_plan(self.intent, "peer1", ACTIVE_KEY, self.records, store)
        self.assertEqual(committed["phase"], "committed")
        self.assertEqual(read_workspace_plan(self.records[PLAN_KEY]), committed)
        with self.assertRaisesRegex(RuntimeError, "must finish"):
            record_workspace_plan({**self.intent, "operation_id": "00000000-0000-0000-0000-000000000002"},
                                  "peer1", ACTIVE_KEY, self.records, unexpected)
        self.records.pop(ACTIVE_KEY)
        self.assertEqual(commit_workspace_plan(self.intent, "peer1", ACTIVE_KEY, self.records, unexpected),
                         committed)
        committed_plan = committed
        applied = complete_workspace_plan(self.intent["operation_id"], self.records, store)
        self.assertEqual(applied["phase"], "applied")
