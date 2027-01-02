# Flow and Automation execution authority

Flow and Automation have independent setup and execution scope. Definition
merging and coordinated online editing are implemented; stateful takeover and
offline/replacement integration are still unfinished.

## Current execution boundary

Only features explicitly set up for redundancy require the existing local role
grant. A configured redundant feature may start work only with a current
confirmed active grant. Local-only feature execution remains independent of the
pair role. Physical bridge polling and PLC writes retain their primary-only
authority check in all modes. The core and Flow
also detect installed `/etc/opcbridge-quorum/role.env`, so enabling redundancy
cannot leave an already-configured redundant Flow executing as standalone merely
because it did not inherit the bridge's service environment. Once detected,
removal or unreadable role configuration cannot silently release the guard in
that process. The grant still requires the existing root ownership, boot ID,
revision and bounded boot-time expiration checks.

Automation admits each evaluation cycle under one authority ticket. It rechecks
before evaluating each script, before memory/MQTT/physical writes and before
committing retained evaluation state. Async writes retain that cycle's ticket and
recheck at dispatch, including memory writes. Queued core MQTT publications also
retain their original ticket; raw MQTT dispatch checks authority before sending.

Flow admits each polling cycle or external/manual input event under a ticket.
Chained and delayed events carry that same ticket. OPC writes, MQTT publications
and each email recipient are checked again immediately before dispatch. An old
event cannot acquire a later election grant. Standby rejects manual injection,
releases demand registrations, stops evaluating inputs and stops MQTT clients
when the worker observes loss of authority. Save/deploy operations do not create
data events. Flow health exposes `execution.authorized` for diagnosis.

An operation already dispatched while authority was valid may finish afterward.
These guards do not cancel a PLC write, MQTT packet or email already handed to an
external service, and they do not claim exactly-once delivery.

## Work still required

Read-only configuration catalogs and final-collection preparation are described
in [CONTROL_CONFIGURATION.md](CONTROL_CONFIGURATION.md). Applying and ongoing
synchronization remain unfinished.

- Reconcile Automation definitions and both Flow drafts and deployed versions
  using the Workspace-style source collection/final collection workflow.
- Keep configuration changes synchronized without deploying a draft implicitly.
- Define and implement takeover handling for retained variables, input baselines,
  combine/compute values, trigger state, delays and pending outputs.
- Integrate configuration/state readiness with standby admission and replacement.
- Enable the shared-IP Flows/Automation tabs only after that integration.

Currently, stale queued/delayed events are rejected or removed after authority
loss; they are not transferred to the other peer. Existing runtime caches are
local. In particular, timed releases are not yet guaranteed across takeover.
This stage must not be mistaken for completed control continuity.

## Automated validation

`tests/flow/run-execution-tests.sh` exercises the real Flow runtime against
loopback HTTP fixtures: standby rejection, active writes, expiry, stale delayed
events across election changes, fan-out and email-recipient fencing, and
standalone operation. Pass an executable `mosquitto` broker path to additionally
check real MQTT publications, standby suppression and connection recovery.
The broker fixture binds loopback and uses a temporary configuration.

`opcbridge/test_automation_authority.cpp` exercises the actual scheduler and
canonical memory-write path with a mocked physical-write queue. Running normally
checks standalone operation; running with
`OPCBRIDGE_REDUNDANCY_AUTHORITY_FILE` pointing to a missing test file checks
standby rejection, including direct memory evaluation and dynamic MQTT writes.
No PLC connection is made by that fixture. Existing authority-unit checks cover
expiry, revocation and stale queued tickets; the role-detection test checks
fail-closed mode detection. Existing Automation reload tests remain applicable.

No release versions are bumped for this feature-branch work. VM acceptance of
Flow/Automation failover remains pending the configuration and state stages.

Local validation on 2026-12-31 passed the Flow fixtures, including a real
loopback MQTT broker, Automation standalone/standby fixtures, authority expiry
and stale-ticket checks, role detection, and the Automation reload regression.

Configuration installation now has a separate local execution generation gate.
Pausing drains dispatched work and invalidates queued work even without a role
change. Core/Flow generation checks and the Flow local install/reboot binding are
covered by the additional tests in CONTROL_CONFIGURATION.md. The cluster Apply
backend is now connected, while the setup UI remains unfinished. Both local runtime install bindings exist;
Automation's installer also restores the durable pause at core startup and
requires a complete loaded-definition proof before release.
