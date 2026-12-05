"""Executable failover scenarios. This model is not a consensus implementation."""

import unittest
from dataclasses import dataclass, field


@dataclass
class Cluster:
    """Model the decisions a quorum and fencing implementation must enforce."""

    servers = frozenset({"primary", "standby"})
    voters = servers | {"witness"}

    active: str | None = None
    last_active: str | None = None
    unfenced: str | None = None
    recovery_started: float | None = None
    recovery_window: float = 5.0
    partitions: tuple[frozenset[str], ...] = (voters,)
    ready: set[str] = field(default_factory=lambda: {"primary", "standby"})

    def has_quorum(self, server: str) -> bool:
        return any(
            server in partition and len(partition) > len(self.voters) // 2
            for partition in self.partitions
        )

    def reconcile(self, now: float) -> None:
        eligible = {server for server in self.ready if self.has_quorum(server)}
        if self.active in eligible:
            return
        self.active = None
        if not eligible:
            self.recovery_started = None
            return
        if self.recovery_started is None:
            self.recovery_started = now

        preferred = self.last_active or "primary"
        if preferred in eligible:
            candidate = preferred
        elif now - self.recovery_started >= self.recovery_window:
            candidate = min(eligible)
        else:
            return

        # A quorum decision alone cannot prove the previous grant is revoked.
        if self.unfenced is not None:
            return
        self.active = self.last_active = self.unfenced = candidate
        self.recovery_started = None


class QuorumPolicyTests(unittest.TestCase):
    def setUp(self):
        self.cluster = Cluster()
        self.cluster.reconcile(0)
        self.assertEqual(self.cluster.active, "primary")

    def partition(self, *groups, now):
        self.cluster.partitions = tuple(frozenset(group) for group in groups)
        self.cluster.reconcile(now)

    def test_witness_offline_keeps_current_active(self):
        self.partition({"primary", "standby"}, now=1)
        self.assertEqual(self.cluster.active, "primary")

    def test_isolated_primary_requires_revocation_before_standby_can_take_over(self):
        self.partition({"primary"}, {"standby", "witness"}, now=1)
        self.assertIsNone(self.cluster.active)
        self.cluster.reconcile(20)
        self.assertIsNone(self.cluster.active)
        self.cluster.unfenced = None  # Independent proof of revocation.
        self.cluster.reconcile(21)
        self.assertEqual(self.cluster.active, "standby")

    def test_total_isolation_then_recovery_prefers_last_active(self):
        self.partition({"standby", "witness"}, now=1)
        self.cluster.unfenced = None
        self.cluster.reconcile(6)
        self.assertEqual(self.cluster.active, "standby")
        self.partition({"primary"}, {"standby"}, {"witness"}, now=7)
        self.assertIsNone(self.cluster.active)
        self.cluster.unfenced = None
        self.partition({"primary", "witness"}, now=8)
        self.assertIsNone(self.cluster.active)
        self.partition(Cluster.voters, now=10)
        self.assertEqual(self.cluster.active, "standby")

    def test_standby_stays_active_when_primary_returns_after_recovery_window(self):
        self.partition({"standby", "witness"}, now=1)
        self.cluster.unfenced = None
        self.cluster.reconcile(6)
        self.assertEqual(self.cluster.active, "standby")
        self.partition(Cluster.voters, now=7)
        self.assertEqual(self.cluster.active, "standby")

    def test_two_servers_can_recover_without_witness(self):
        self.partition({"primary"}, {"standby"}, now=1)
        self.assertIsNone(self.cluster.active)
        self.cluster.unfenced = None
        self.partition({"primary", "standby"}, now=2)
        self.assertEqual(self.cluster.active, "primary")

    def test_witness_cannot_make_an_unhealthy_server_active(self):
        self.cluster.ready.remove("standby")
        self.partition({"primary"}, {"standby", "witness"}, now=1)
        self.cluster.unfenced = None
        self.cluster.reconcile(20)
        self.assertIsNone(self.cluster.active)
