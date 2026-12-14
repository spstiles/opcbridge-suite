from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "redundancy"))
from screen_sync import workspace_status


class WorkspaceComparisonTests(unittest.TestCase):
    def test_requires_valid_revisions_from_both_peers(self):
        self.assertEqual(workspace_status("a" * 64, None), "unknown")
        self.assertEqual(workspace_status("a" * 64, "x" * 64), "unknown")
        self.assertEqual(workspace_status("a" * 64, "a" * 64), "matches")
        self.assertEqual(workspace_status("a" * 64, "b" * 64), "differs")
