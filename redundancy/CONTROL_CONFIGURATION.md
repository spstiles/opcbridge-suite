# Flow and Automation configuration reconciliation

The in-development backend supports comparison, preparation and coordinated
installation through authenticated peer/runtime RPCs and quorum transactions.
SCADA exposes the source/result merge and coordinated apply workflow.
Flow and Automation redundancy are independent, explicit setup steps. Before a
feature is set up its editor remains at each direct SCADA address; after setup it
uses the shared address. Offline edit convergence and runtime-state takeover
remain unfinished.

## Source catalogs

The native peer service reads saved Automation definitions from the local core
and saved Flow definitions from the Flow service. Each setup reads only its
selected component. Failure to read a selected service fails the preview; unavailable data is never represented as an empty collection.
A fresh installation with genuinely empty collections is supported.

Automation includes both scripts and blocks and preserves their ordering and
root settings. Flow drafts and deployed definitions are separate collections.
Runtime counters, retained variables, queues and account data are not exported.
The Flow export serializes with save, delete, deploy and disable operations, so
it cannot observe a partly completed local configuration operation. Failed saves
and deletions leave both the previous saved collection and in-memory list intact.

Catalogs include friendly names, exact item hashes, content hashes and a full
configuration revision. Content comparison ignores only the top-level item ID
and a deployed Flow's `deployed_ms` timestamp. Graph node IDs, editor positions,
edges, disabled settings, code and unknown definition properties are preserved.
Names are labels, not authority to overwrite a same-named definition.
Flow collection order is normalized because the runtime indexes it by ID;
Automation array order remains significant because it affects execution order.

## Final collection preparation

`control_config.h` builds the final configuration from explicit source choices.
Each script or block names its source server, source ID and final ID. Each Flow
names a final ID and independently selects its draft and deployed source. Either
Flow source may explicitly be null; choosing a draft never creates a deployment.
An empty final collection is a valid proposal, not an implicit read failure.

Automation root settings come from an explicitly selected source and are kept,
including properties unknown to the reconciliation layer. A repeated source,
duplicate target ID, missing item, malformed collection, or changed source
revision rejects the candidate. No script text or connection ID is rewritten by
this preparation layer. These checks are not a substitute for the runtimes'
complete definition and reference validation before any future installation.

## Internal preview API

The peer service exposes local `GET/POST /control-merge-preview`. Its remote
`GET /control-merge-catalog` uses the existing enrolled-peer mutual TLS channel.
Both require a shared session with `opcbridge.edit_config` and
`suite.manage_server`, matching the current editors' access requirements. The
confirmed active server coordinates the preview and checks its role again
before returning. SCADA relays this as `GET/POST /api/redundancy/control-preview`.
Responses contain `apply_available: true` for the connected setup workflow.

GET returns both catalogs. POST accepts:

```json
{
  "expected_revisions": {"peer1": "<catalog revision>", "peer2": "<catalog revision>"},
  "automation_settings_peer": "peer1",
  "scripts": [{"target_id": "total", "source": {"peer": "peer1", "id": "existing-script"}}],
  "blocks": [],
  "flows": [{"target_id": "pump", "draft": {"peer": "peer2", "id": "pump-draft"}, "deployed": null}]
}
```

POST rereads both catalogs before building a candidate and checks the supplied
source revisions. It writes no local files or quorum records. The prepared
candidate will require source revalidation at the eventual commit boundary.
The native services accept `--flow-port` for a nondefault local Flow API port.

## Backend apply API

SCADA relays `GET/POST /api/redundancy/control-apply` to the confirmed active
peer's local `/control-merge-apply`. Apply requires the shared address, a shared
session, configuration editing permission and server management permission.
GET reads the durable operation. POST accepts `action: begin` with the same
`selection` object used in preview; SCADA supplies a new operation UUID.
The server rereads both source catalogs, checks their expected revisions and
requires both peers to have the same applied, takeover-ready Workspace before
recording the intent. POST `action: step` advances one bounded phase using the
returned `operation_id`; `action: cancel` starts cancellation before commit.
Retry and browser-refresh recovery use that existing operation ID.

The applied Workspace revision is captured in the operation and checked again
by runtime authorization. A pre-commit pending reload must finish before setup
can proceed; a changed applied Workspace requires review instead of silently
retargeting selected control definitions. Legacy tag/bundle writes and reload
requests respect the local pause. Actual reload work also holds an execution
lease, so in-progress reloads drain before a pause confirms and new reload work
waits until release. Reload HTTP requests release their enqueue lease before
waiting for the worker, avoiding a wait cycle during quiescence.

The active peer coordinates its own participant and sends the other participant
`/control-merge-step` over the enrolled mutual-TLS channel. Each participant uses
`control_participant.h` to bind its durable journal to both actual runtime
components. Participant requests must match the quorum candidate, original local
revision and operation. The coordinator does not accept a replacement candidate
from a step/retry request. The local journal lives in the peer service's private
directory, normally `/etc/opcbridge-quorum/peer/control-install`.
Concurrent step requests return a retryable busy response rather than occupying
the worker pool while the active step needs nested local authorization calls.

Core runtime RPCs use local-only `/redundancy/control-runtime`, with a shared
session and both permissions checked again. Before acting, the core obtains a
fresh `/control-runtime-proof` from its local peer service. The proof binds the
operation, exact candidate revision, target member, component, action and current
active-role revision. Pre-commit write/reload and premature release requests are
rejected. The core uses the candidate from this proof, not caller-supplied file
paths or definition contents.

The core forwards Flow steps over loopback using the installed admin service
credential; Flow's `/control-runtime` rejects remote requests and missing/wrong
credentials. Both components report protocol version 1, loaded definitions and
their pause fence. A missing/older component fails preparation instead of being
treated as an empty collection. No pairing code is needed for these operations.

Enabled Flow tag/MQTT bindings are checked against the applied Workspace before
component validation/write/reload. Missing or read-only bindings fail explicitly;
draft references are not promoted into active control. Setup offers explicit
per-node connection replacement for unresolved Flow versions. Retaining original
connection identities through Workspace merging remains unfinished.

Workspace plan, HMI merge, replacement and planned-switchover transactions now
check the control reservation and compare its revision in their commit
transactions. Control begin also refuses existing operations and compares their
revisions. This prevents two independently previewed setup operations from both
committing. Automatic active-role changes can still resume an already committed
control installation under the new confirmed coordinator.

## Durable installation engine

`control_install.h` provides a local participant journal; `control_apply.h`
provides the cluster apply state machine. Both require the runtime/quorum
adapters and cannot authorize output execution themselves. The authenticated
peer/runtime bindings now supply those adapters, and SCADA exposes review, apply,
resume and pre-commit cancellation.

The coordinator records an intent, prepares both participants and obtains their
confirmed execution pauses before committing. Only after the commit may files
be replaced. Each participant keeps the original collection and selected
candidate in a private, fsynced journal. It records installation intent before
writing files, so retry after a partial write replays the committed candidate.
Preparation, pause, install and release replies are bound to the operation,
candidate digest and original source revision. A stale or mismatched reply does
not advance the operation.

The local pause request is journaled before asking the runtime to stop. Runtime
startup adapters must honor `pause_required` before producing any outputs, and
must block configuration edits and drain/reject previously admitted output work
until release. Confirming a pause cannot simply set a flag while old writes,
MQTT publications or email requests remain able to begin dispatch.

Source revisions and runtime validation are checked again after pausing and
before commit. Installation checks the source revision once more before the
first write. A later unexpected external edit is an error; it is never silently
overwritten. Losing quorum, losing the pause proof, a disk failure, or a runtime
verification failure leaves the operation pending and execution paused.

After both participants report the selected configuration loaded by the runtime,
the coordinator records the applied decision. It re-verifies both runtimes before
releasing either, including when retrying after a lost reply or a reboot.
Only successful releases on both participants complete the operation. An
uncommitted operation may be cancelled; a committed one must resume to finish.
An active-role change before commit requires cancellation/review. After commit,
the next confirmed active coordinator can resume the same selected collection.

The coordinator's `savePlan` adapter must atomically compare the previous plan
and current active-role revision in quorum. A local JSON write is not sufficient
production authorization. Runtime adapters must perform the full definition and
reference validation, serialize configuration edits with installation, pause
execution durably, install idempotently without emitting events, and provide an
actual loaded-runtime digest. Tests use injected adapters to exercise these
requirements. Local RPC integration tests cover the connected peer protocol;
the complete installed path still needs acceptance testing on the VMs.

## Runtime bindings implemented

`opcbridge/control_execution_gate.h` provides a generation-bound execution lease.
A pause stops new admission, invalidates the previous generation and waits for
in-flight leases to finish. Resume retains the new generation, so queued work
from before the pause remains invalid even if the same active-role grant is
still current. Nested evaluation and dispatch preserve the original generation.

The core's Automation evaluations, queued writes and MQTT publications now use
this gate. Canonical writes, PLC dispatch wrappers and raw MQTT publishing take
leases so the pause can wait for real dispatch work. Ordinary canonical memory
writes are also denied during the installation pause. Core configuration-file
save/delete handlers hold an execution lease too: requests admitted before a
pause finish before it can confirm, and new requests are rejected while paused.

`opcbridge/automation_install.h` implements the local Automation install binding.
The core constructs it at startup and restores its durable pause before driver
creation, polling or Automation execution. Its mode-0600 record is
`<configuration root>/.automation-control-pause.json`. An invalid, unreadable or
unsafe record fails closed. Normal background/forced definition reloads honor
the pause; explicit installation/startup reads can load definitions for
verification while execution stays disabled.

Automation validation checks collection identity, source shape, execution
metadata, the existing source validator, enabled read references and writable
targets against the Workspace, including MQTT dynamic publication targets.
Disabled work-in-progress source stays disabled and does not need to execute or
pass enabled-source checks. Validation and installation emit no tag writes.
The runtime remembers the complete raw configuration accepted by its loader.
If a legacy load skips entries, it cannot supply a complete configuration proof.
Release requires the saved configuration to match that loaded proof and the
operation to own the pause. A selected configuration is durably written before
explicit reload. Installer reload resets retained variables, setup flags and
last-run timestamps; setup executes on the next eligible cycle after release.
Ordinary definition reloads keep their existing retained-state behavior. This
reset is initial setup behavior, not synchronized runtime-state takeover.

The Flow runtime implements local pause, validation, durable file installation,
reload and release methods. Pause drains current HTTP/MQTT/email dispatches,
discards queued/delayed work and disconnects MQTT. Normal save/deploy/disable/
delete operations are rejected during the pause. Installation requires a
confirmed local fence and validates both Flow collections with the runtime's
existing graph validator; drafts and deployed graphs remain independent. Reload
clears old transient runtime caches and emits no data event. This is setup
installation behavior, not runtime-state takeover.

Flow writes a mode-0600 pause record beside its configured runtime-state file,
using the suffix `.control-pause.json`. It records the operation before draining
execution. A restart honors a pending pause before starting workers or MQTT.
Malformed, unreadable or unsafe pause records fail closed. Release checks that
saved and loaded definitions match and that the operation owns the pause before
persisting release and allowing execution again. These methods are not exposed
as arbitrary public Flow HTTP operations; the authenticated local component RPC
is called through the core after quorum proof verification.

`control_quorum.h` supplies the coordinator's native `NativeEtcd` adapter. It
checks the confirmed owner and active-role revision, compares the previous plan,
rejects pending Workspace/HMI/replacement operations and commits with a quorum
transaction comparing all those record revisions. The candidate is immutable
after preparation. A post-commit active-role change may resume the same plan;
a pre-commit change requires cancellation/review. Encoded plans are bounded at
1 MiB; larger collections require a future chunked participant protocol.
Other setup writers now honor the control reservation. The adapter has been
locally tested with injected quorum responses; live etcd acceptance remains part
of later VM testing.

The storage directory is chosen by the peer binding. It must be owned
by the service user with mode 0700, and journal files use mode 0600. Status replies
contain metadata rather than source code or recovery contents. When the next
operation is prepared, the previous completed/cancelled journal is retained as
`<operation-id>.recovery.json`; these are deliberate recovery records, not active
configuration files. Retention management and a user-facing recovery workflow
remain to be integrated.

## Remaining integration

- Preserve source connection identities through Workspace merging, and provide
  deliberate handling of dynamic Automation references without replacing
  arbitrary strings in user code.
- Verify the installed setup UI path against live quorum on the VMs.
- Add offline edit convergence and standby catch-up for control definitions;
  online coordinated edits currently require both servers.
- Include this configuration and runtime readiness in standby admission,
  replacement and takeover handling.

## Local checks

`control_config_native_test.cpp` exercises mixed-source selection, separate
draft/deployed versions, script order, preserved settings and stale/ambiguous
selection rejection. `peer_service_native_test.cpp` exercises the preview across
enrolled peers, including permissions, standby rejection, lost quorum, failed
source reads and stale revisions. The Flow execution fixture additionally
checks the saved-configuration export and storage-failure behavior.
`control_install_native_test.cpp` exercises the journal and coordinator against
real temporary files: partial multi-file writes, lost prepare/commit/release
replies, pause recovery, role changes, failed runtime verification, stale edits,
lost quorum, lost fencing, unsafe storage permissions and corrupt recovery data.
`control_quorum_native_test.cpp` checks role/plan comparisons, immutable candidates,
reservation conflicts and post-commit role changes through the native quorum
adapter. `test_control_execution_gate.cpp` checks actual draining and stale
generation rejection. The Flow fixture additionally exercises local installation,
editing rejection, restart while paused, operation ownership and corrupt pause
state, while the Automation fixture checks scheduler/memory-write suppression and
stale queued MQTT generations.
`opcbridge/test_automation_install.cpp` additionally exercises the actual core
loader and scheduler with local memory tags: durable install, paused reload
suppression, selected setup state, restart recovery, source/target validation,
failed file writes, incomplete legacy-load proofs and corrupt pause state. No
PLC connection is made by that fixture. Existing Automation reload ownership
tests verify that normal reload behavior is preserved.
The peer integration fixture exercises a partial component write, failed Flow
release, retry and loaded-definition verification over real local HTTP and
enrolled mutual-TLS peer RPCs. Runtime components in that fixture are controlled
test doubles; actual core/Flow methods are tested in their separate fixtures.
Retrying a lost release does not reload an already confirmed component and reset
Automation setup state again. The Flow fixture additionally exercises the real
local component HTTP binding, including token and phase rejection. SCADA relay
tests check shared-address/session permissions, server-generated operation IDs,
retry identity and error propagation.

## SCADA setup workflow

Configure Server → Redundancy provides **Set up Flows and Automation**, also
shown after activation. A direct-address visit continues at the shared address.
The combined source list uses hostnames, name search and pages of 50 definitions.
The result list selects Flow saved drafts and deployed graphs independently;
a draft-only Flow is never promoted to deployed by merging. Automation scripts
and blocks preserve execution order and offer Move up/Move down controls.
Conflicts require a source choice before review. Add/Remove and drag/drop update
the result without editing either source collection.

Review validates the selection against both source revisions. Apply replaces
both collections through the durable coordinator; status appears below the
buttons. Reopening an unfinished operation offers Resume and, before commit,
Cancel preparation. This initial definition merge does not enable later shared
editing or synchronize retained runtime variables. Unresolved Flow connections
can be replaced during review; preserving original identities through Workspace
merging remains an integration requirement.

## Reference review

Preview now reports missing/ambiguous Workspace connections and tags in the
selected result, including literal Automation reads, writes and discovery calls.
Apply repeats this check on the server before recording the operation. Unproven
Automation dependencies require manual review; this conservative lexical check
is not code execution and can flag otherwise valid dynamic code. Script source
is never rewritten. The Flow mapping helper changes only structured connection
fields on OPC input/write and MQTT subscribe/publish nodes in both versions;
labels, payloads and topics are preserved. The setup UI now offers replacement connections for unresolved Flow nodes and
shows the replacements in the reviewed result. Choices are scoped to the
selected Flow version and node; changing the selected definitions clears prior
choices. Apply reconstructs the mapped candidate and validates it again.
Retaining source identities from the Workspace merge remains unfinished.
Reference checking currently uses the saved Workspace catalog after confirming
that both applied Workspace digests match. Dynamic Automation code and
Automation `_system` references offer a manual review acknowledgement with the
selected code visible. The acknowledgement includes hashes of that code field, its Automation settings,
and the Workspace connection/tag catalog. Editing these invalidates it. Known
missing or ambiguous literal references remain blocking, even in an acknowledged
code field. The reviewed result lists manually reviewed code; source is never
rewritten. Source selection changes clear acknowledgements and replacement
choices. Runtime reference review is an operator assertion, not proof that a
system tag exists or that dynamic execution will succeed.

## Ongoing edit protocol

SCADA sends `{ "action": "run", "command": "edit", "change": { ... } }`.
The server supplies an operation ID and drives the durable prepare/commit/
reload/release phases. The browser only displays progress; disconnecting it does
not stop the native handler. GET status includes `running` and the durable plan.
After a service restart, an authenticated `run`/`resume` request with the saved
operation ID can continue the operation through Redundancy setup.

A change includes both `expected_revisions` and a `component`/`action` pair.
Flow **Save** accepts a whole `definition`, explicitly enables active output mode,
defaults `enabled` to true and updates both the editor and runtime definitions.
Clearing **Enabled** and saving stores a disabled graph. Delete removes both
versions in one coordinated operation. Automation Save accepts its complete
configuration. Existing internal `save_draft`, `deploy` and `disable` requests
remain compatible, but are not the normal editor workflow.

Both peers must already have matching definitions. Stale revisions and known
missing bindings are rejected before commit. Normal Automation Save approves
that submitted code version, as on a standalone server; runtime syntax checks,
known binding checks and primary-only physical write authority remain enforced.
The editor reports progress and errors inline, retaining unsaved edits.

Unchanged Automation installation now skips reload after validating its saved
and loaded definitions, preserving retained variables and setup state. An
incomplete loaded snapshot still reloads and must verify before release. A Flow
installation with unchanged deployments updates drafts without clearing running
node state. Installation pauses still discard work stamped before the pause;
this does not provide queue/state transfer between active servers. The worker's
unauthorized branch now discards only stale events after stopping MQTT, so it
cannot erase a newly admitted event if authority resumes during that stop.
The shared-IP Flow and Automation tabs use this protocol without a routine
progress dialog. The initial merge still provides a review dialog. Once started,
the server owns that operation too. Interrupted operations remain available in
Redundancy setup for authenticated resume or cancellation before commit.

Each editor retains the full control revision it loaded, even during background
Flow runtime refreshes. Saving in a second editor requires reloading if another
change has already been accepted. Extra Automation settings and per-item metadata
are preserved by editor normalization. Direct SCADA addresses hide both editors
when redundancy is enabled; legacy single-server Flow writes and Automation
file writes through SCADA are rejected for the pair. Shared runtime test injection
continues using the active Flow service. These are SCADA editing restrictions;
this does not add a general-purpose firewall for the component's native ports.

Both servers must be reachable and already have matching control definitions.
This is not continuous background convergence or runtime-state takeover yet.

## Independent setup and empty results

SCADA has separate **Set up redundant Flows** and **Set up redundant Automation**
actions. Neither feature is implicitly enabled by enrolling the server pair.
The setup selection is authoritative: an empty result is valid even when source
items exist, and when both sources are empty. Applying an empty result completes
that feature's setup and enables creating new shared definitions. Workspace and
HMI setup accept empty results too; an empty HMI collection has no startup screen.
There is no separate start-empty action. Existing recovery copies are retained.

A control plan records immutable `components`. Catalog revisions, participant
backups and runtime verification cover only those components. A Flow-only setup
does not validate, pause, replace or reload local Automation, and Automation-only
setup does not contact the Flow service. Online edits use the same component
boundary. Native edit requests require that feature's setup on both peers.

The runtimes persist their completed feature state in
`/etc/opcbridge/control-redundancy.json` before releasing the installation pause.
Atomic updates use a process-shared file lock so enabling one feature preserves
the other. Invalid state fails closed; a running process cannot lose a detected
enabled state when the file disappears. SCADA reads this state for tab visibility
and API editing restrictions, including after browser refresh or process restart.
This internal state is monotonic in this draft: reverting a configured feature
to local mode is not an exposed action.

Local Flow execution and local Automation evaluation continue without a pair
role grant. Local Automation memory/MQTT work is distinguished from redundant
execution, including queued MQTT publications. Physical PLC polling and writes
still require the confirmed active core role; making a feature local does not
authorize a standby bridge to control the same PLC. Inputs obtained through the
local bridge therefore still follow that bridge's polling role. Independently
connected Flow MQTT inputs and email outputs follow the local Flow feature.

Feature-state restoration and definition catch-up on replacement/offline peers
still need integration. Existing pre-feature-scope test installations should
review and complete each feature's setup explicitly. This is not production
admission/stateful takeover validation.

## Legacy draft-save reference validation

Coordinated `save_draft` edits carry a server-derived, immutable `draft_only`
intent. They change neither deployed graphs nor Automation, so preview and the
core runtime proof do not require those unchanged live bindings to be repaired
before saving editor work. The Flow service still checks graph structure and
metadata; missing OPC/MQTT connection selections may remain in a saved draft.
Deploy has no draft-only intent and validates complete bindings before commit.

Memory tags are validated as the `_memory` namespace without requiring a saved
connection file. Flow system inputs are checked by the core against its runtime
system tag catalog before deployment; system writes remain prohibited. MQTT write
topics follow the configured MQTT connection rather than requiring a static tag
record. These changes do not bypass physical write authority or deployment
validation. The normal editor uses one-step Save with live-reference validation
and inline failures; cancellation cannot be reported as a completed save.
