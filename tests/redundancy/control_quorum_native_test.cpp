#include "../../redundancy/control_quorum.h"
#include <iostream>
using namespace opcbridge::redundancy;
static int checks = 0;
static void check(bool value) { ++checks; if (!value) throw std::runtime_error("Control quorum check failed: " + std::to_string(checks)); }
template<class Function> static void rejected(Function function) { bool failed = false; try { function(); } catch (const std::exception &) { failed = true; } check(failed); }
int main() {
    try {
        Json records{{activeRoleKey, {{"value", base64Encode("peer1")}, {"mod_revision", 7}}}};
        bool quorum = true, accept = true; int commits = 0;
        std::vector<std::string> compares;
        NativeEtcd etcd("/unused", [&] { if (!quorum) throw std::runtime_error("Quorum unavailable"); return records; },
            [&](const auto &conditions, const auto &writes) {
                compares = conditions; if (!accept) return false; ++commits;
                const auto prefix = "put " + std::string(controlPlanKey) + " ";
                check(writes.size() == 1 && writes.front().rfind(prefix, 0) == 0);
                records[controlPlanKey] = {{"value", base64Encode(writes.front().substr(prefix.size()))}, {"mod_revision", 8 + commits}};
                return true;
            });
        auto hooks = nativeControlApplyHooks(etcd, "peer1", [](const auto &, const auto &, const auto &) -> Json { throw std::runtime_error("Unexpected participant call"); });
        auto configuration = emptyControlConfiguration();
        Json candidate{{"configuration", configuration}, {"revision", controlRevision(configuration)},
            {"expected_revisions", {{"peer1", controlRevision(configuration)}, {"peer2", controlRevision(configuration)}}}};
        ControlApplyCoordinator coordinator(hooks);
        const auto plan = coordinator.begin("12345678-1234-1234-1234-123456789abc", candidate);
        check(readControlPlan(records) == plan && controlPlanPending(records));
        check(compares.size() == 6 && compares.front() == "mod(\"/opcbridge/lab/role/active\") = \"7\"");
        check(compares[1] == "mod(\"/opcbridge/lab/role/control-plan\") = \"0\"");
        check(commits == 1);
        check(coordinator.begin("12345678-1234-1234-1234-123456789abc", candidate) == plan && commits == 1);
        auto next = plan; next["phase"] = "prepared";
        check(hooks.savePlan(plan, next, hooks.authority()));
        check(compares[1] == "mod(\"/opcbridge/lab/role/control-plan\") = \"9\"");
        check(!hooks.savePlan(plan, next, hooks.authority())); // Stale plan.
        auto mutation = next; mutation["phase"] = "committed"; mutation["candidate"]["automation"]["unexpected"] = true;
        rejected([&] { hooks.savePlan(next, mutation, hooks.authority()); });
        auto committed = next; committed["phase"] = "committed";
        accept = false; check(!hooks.savePlan(next, committed, hooks.authority())); accept = true;
        records[replacementKey] = {{"value", base64Encode(base64Encode(Json{{"phase", "committed"}}.dump()))}, {"mod_revision", 20}};
        rejected([&] { hooks.savePlan(next, committed, hooks.authority()); }); records.erase(replacementKey);
        records[planKey] = {{"value", base64Encode(base64Encode(Json{{"phase", "committed"}}.dump()))}, {"mod_revision", 21}};
        rejected([&] { hooks.savePlan(next, committed, hooks.authority()); }); records.erase(planKey);
        records["/opcbridge/lab/role/hmi-plan"] = {{"value", base64Encode(base64Encode(Json{{"phase", "preparing"}}.dump()))}, {"mod_revision", 22}};
        rejected([&] { hooks.savePlan(next, committed, hooks.authority()); }); records.erase("/opcbridge/lab/role/hmi-plan");
        records["/opcbridge/lab/role/handoff"] = {{"value", base64Encode("peer2:7:test")}, {"mod_revision", 22}};
        rejected([&] { hooks.savePlan(next, committed, hooks.authority()); }); records.erase("/opcbridge/lab/role/handoff");
        check(hooks.savePlan(next, committed, hooks.authority()));
        records[activeRoleKey] = {{"value", base64Encode("peer2")}, {"mod_revision", 23}};
        rejected([&] { hooks.authority(); });
        check(!hooks.savePlan(committed, committed, {{"member", "peer1"}, {"revision", 7}}));
        auto second = nativeControlApplyHooks(etcd, "peer2", hooks.peer);
        auto applied = committed; applied["phase"] = "applied";
        check(second.savePlan(committed, applied, second.authority()));
        auto completed = applied; completed["phase"] = "completed";
        check(second.savePlan(applied, completed, second.authority())); check(!controlPlanPending(records));
        quorum = false; rejected([&] { second.readPlan(); }); rejected([&] { second.authority(); });
        rejected([&] { nativeControlApplyHooks(etcd, "witness", hooks.peer); });
        std::cout << checks << " native control quorum checks passed\n";
    } catch (const std::exception &error) { std::cerr << error.what() << '\n'; return 1; }
}
