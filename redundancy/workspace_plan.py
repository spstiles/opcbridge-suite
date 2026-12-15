"""Durable validation and commit decisions for a lab Workspace proposal."""

import base64
import json
import re


PEERS = {"peer1", "peer2"}
PLAN_KEY = "/opcbridge/lab/role/workspace-plan"
REQUIRED_KEY = "/opcbridge/lab/role/workspace-required"
ID = re.compile(r"[a-f0-9]{8}(?:-[a-f0-9]{4}){3}-[a-f0-9]{12}")
DIGEST = re.compile(r"[a-f0-9]{64}")


def workspace_plan_payload(intent):
    bases = intent.get("expected_revisions")
    if not isinstance(bases, dict) or set(bases) != PEERS:
        raise ValueError("The applied revision of each peer is required.")
    if not isinstance(intent.get("operation_id"), str) or not ID.fullmatch(intent["operation_id"]):
        raise ValueError("A valid Workspace operation ID is required.")
    for digest in (*bases.values(), intent.get("candidate_revision")):
        if not isinstance(digest, str) or not DIGEST.fullmatch(digest):
            raise ValueError("The Workspace revision is invalid.")
    epoch = intent.get("authority_revision")
    if isinstance(epoch, bool) or not isinstance(epoch, int) or epoch <= 0:
        raise ValueError("The active role revision is required.")
    return {
        "operation_id": intent["operation_id"],
        "authority_revision": epoch,
        "expected_revisions": bases,
        "candidate_revision": intent["candidate_revision"],
    }


def read_workspace_plan(record):
    if not record:
        return None
    # etcdctl JSON wraps the base64 value used by the transaction parser.
    return json.loads(base64.b64decode(base64.b64decode(record["value"], validate=True), validate=True))


def record_workspace_plan(intent, member, active_key, records, transaction):
    """Publish validation evidence only while this member still holds its role."""
    plan = workspace_plan_payload(intent)
    previous = records.get(PLAN_KEY, {})
    if not owns_revision(records.get(active_key, {}), member, plan["authority_revision"]):
        raise RuntimeError("The active peer changed during validation. Prepare the change again.")

    plan.update({"validated_by": member, "phase": "validated"})
    current = read_workspace_plan(previous)
    if current and current.get("operation_id") == plan["operation_id"]:
        if {**current, "phase": "validated"} != plan:
            raise RuntimeError("That Workspace operation ID already belongs to another proposal.")
        return current
    if current and current.get("phase") == "committed":
        raise RuntimeError("The committed Workspace change must finish before preparing another.")

    if not compare_and_store(plan, active_key, previous, transaction):
        raise RuntimeError("The active peer or Workspace plan changed during validation. Try again.")
    return plan


def commit_workspace_plan(intent, member, active_key, records, transaction):
    """Record the irreversible decision for exactly the validated proposal."""
    proposal = workspace_plan_payload(intent)
    previous = records.get(PLAN_KEY, {})
    current = read_workspace_plan(previous)
    if not current or any(current.get(key) != value for key, value in proposal.items()):
        raise RuntimeError("The Workspace proposal changed. Prepare the change again.")
    if current.get("phase") in ("committed", "applied"):
        # A retry after a lost response can observe the durable decision even
        # if the originating peer no longer holds the active lease.
        return current
    if (current.get("phase") != "validated" or current.get("validated_by") != member or
            not owns_revision(records.get(active_key, {}), member, proposal["authority_revision"])):
        raise RuntimeError("The active peer changed before committing. Prepare the change again.")
    committed = {**current, "phase": "committed"}
    if not compare_and_store(committed, active_key, previous, transaction,
                             [f'put {REQUIRED_KEY} {proposal["candidate_revision"]}']):
        raise RuntimeError("The active peer or Workspace plan changed before committing. Try again.")
    return committed


def owns_revision(active, member, revision):
    owner = base64.b64decode(active.get("value", "")).decode()
    return owner == member and int(active.get("mod_revision", 0)) == revision


def complete_workspace_plan(operation, records, transaction):
    previous = records.get(PLAN_KEY, {})
    current = read_workspace_plan(previous)
    if not current or current["operation_id"] != operation or current["phase"] not in ("committed", "applied"):
        raise RuntimeError("The committed Workspace operation changed.")
    if current["phase"] == "applied":
        return current
    completed = {**current, "phase": "applied"}
    if not compare_and_store(completed, None, previous, transaction):
        raise RuntimeError("The committed Workspace operation changed. Check its status and retry.")
    return completed


def compare_and_store(plan, active_key, previous, transaction, extra_writes=()):
    compares = [
        f'mod("{PLAN_KEY}") = "{int(previous.get("mod_revision", 0))}"',
    ]
    if active_key:
        compares.insert(0, f'mod("{active_key}") = "{plan["authority_revision"]}"')
    encoded = base64.b64encode(json.dumps(plan, separators=(",", ":")).encode()).decode()
    return transaction(compares, [f"put {PLAN_KEY} {encoded}", *extra_writes])
