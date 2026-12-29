# Native redundancy migration

Production redundancy uses native C++ services. Python is restricted to the
historical lab and reference tools; no redundancy service or installer-generated
runtime command invokes it.

## Implemented

| Component | Native implementation |
| --- | --- |
| Enrollment socket and bootstrap TLS API | `enrollment_service.h` |
| Enrollment bundle validation and durable storage | `enrollment_store.h` |
| Account-source coordination and shared-login verification | `setup_coordinator.h`, using existing SCADA identity APIs |
| Guard preparation and activation | `setup_coordinator.h` |
| Authenticated peer API and HMI synchronization | `peer_service.h` |
| Workspace validation, commit and completion decisions | `workspace_plan.h` |
| Etcd client integration | `native_etcd.h`, invoking the established etcd client |
| Support-service executable | `services.cpp`, built by `build-services.sh` |

The active/standby authority and shared-session broker remain in their existing
native C++ implementation. The support-service migration does not replace the
consensus system or change that authority algorithm.

Both installers now launch the native support executable. They remove only the
known installed Python support files and their bytecode, preserving credentials,
cluster membership, etcd data, identity configuration and synchronization state.
The migration retains the existing API paths, ports, certificate trust,
service names and etcd record encoding so existing installations can upgrade
without reenrollment.

## Validation and release scope

Run `./tests/redundancy/run-native-tests.sh` for the native checks. They cover
bundle/certificate rejection, real TLS and Unix-socket enrollment, retries,
account-source choices, shared-login cleanup, activation guard ordering,
Workspace decision retries, mutual TLS peer permissions, screen copying,
conflict preservation, quorum loss, and installer cleanup/state preservation.

These tests use temporary state and loopback application fixtures. They do not
substitute for the three-VM reboot, failover, planned switchover and network
partition checks. The Linux VM checks confirmed so far are recorded in
[VM_VALIDATION.md](VM_VALIDATION.md). They do not constitute release approval;
remaining feature and acceptance work is still open. Windows witness packaging
remains separate platform work.

The dependency audit also found Python in the pre-existing GraphWorx import
feature. That separate feature was not changed by this redundancy migration.
Legacy lab modules remain in the repository solely for reference and are not
copied to the installed production runtime.
