#pragma once
#include "control_apply.h"
#include "native_etcd.h"

namespace opcbridge::redundancy {

// NativeEtcd supplies linearizable reads and the existing mutually authenticated
// quorum transport. Other configuration/replacement writers must also honor this
// reservation before the production Apply endpoint can be enabled.
inline ControlApplyHooks nativeControlApplyHooks(NativeEtcd &etcd, const std::string &member,
    std::function<Json(const std::string &, const std::string &, const Json &)> peer)
{
    if (member != "peer1" && member != "peer2") throw std::invalid_argument("Only an OPCBridge peer can coordinate control installation.");
    ControlApplyHooks hooks;
    hooks.readPlan = [&etcd] { return readControlPlan(etcd.records()); };
    hooks.authority = [&etcd, member] {
        const auto role = currentRole(etcd);
        if (role.owner != member || role.revision <= 0) throw std::runtime_error("This server is not the confirmed active control coordinator.");
        return Json{{"member", member}, {"revision", role.revision}};
    };
    hooks.savePlan = [&etcd, member](const Json &before, const Json &next, const Json &authority) {
        const auto records = etcd.records();
        if (authority.at("member") != member || !ownsRevision(records.value(activeRoleKey, Json::object()), member, authority.at("revision")) || readControlPlan(records) != before)
            return false;
        if (replacementPending(records)) throw std::runtime_error("Finish the server or witness replacement before changing control configuration.");
        constexpr auto handoff = "/opcbridge/lab/role/handoff";
        if (records.contains(handoff)) throw std::runtime_error("Finish the planned switchover before changing control configuration.");
        const auto workspace = readWorkspacePlan(records.value(planKey, Json::object()));
        if (!workspace.is_null() && workspace.at("phase") != "applied" && workspace.at("phase") != "cancelled")
            throw std::runtime_error("Finish the pending Workspace operation before changing control configuration.");
        constexpr auto hmiKey = "/opcbridge/lab/role/hmi-plan";
        const auto hmi = readWorkspacePlan(records.value(hmiKey, Json::object()));
        if (!hmi.is_null() && hmi.at("phase") != "applied" && hmi.at("phase") != "cancelled")
            throw std::runtime_error("Finish the pending HMI operation before changing control configuration.");
        const auto phase = next.at("phase").get<std::string>();
        const auto previousPhase = before.is_null() ? "none" : before.at("phase").get<std::string>();
        const std::map<std::string, std::set<std::string>> transitions{
            {"none", {"preparing"}}, {"completed", {"preparing"}}, {"cancelled", {"preparing"}},
            {"preparing", {"prepared", "cancelling"}}, {"prepared", {"committed", "cancelling"}},
            {"committed", {"applied"}}, {"applied", {"completed"}}, {"cancelling", {"cancelled"}}};
        if (!transitions.count(previousPhase) || !transitions.at(previousPhase).count(phase)) throw std::invalid_argument("Invalid control installation transition.");
        if (phase == "preparing") {
            if (next.at("authority") != authority) throw std::invalid_argument("The control preparation role changed.");
        } else {
            auto original = before, proposed = next; original.erase("phase"); proposed.erase("phase");
            if (original != proposed) throw std::invalid_argument("A committed control collection cannot change during installation.");
            if ((previousPhase == "preparing" || previousPhase == "prepared") && phase != "cancelling" && before.at("authority") != authority)
                throw std::runtime_error("The active server changed before control commit.");
        }
        if (controlRevision(next.at("candidate")) != next.at("candidate_revision")) throw std::invalid_argument("The control collection revision is invalid.");
        // Keep the encoded etcd transaction bounded, below the usual 1.5 MiB
        // request limit. Large definitions will need chunked participant storage.
        const auto encoded = base64Encode(next.dump());
        if (encoded.size() > 1024 * 1024) throw std::invalid_argument("The control collection is too large for this quorum apply protocol.");
        std::vector<std::string> compares;
        for (const std::string &key : {std::string(activeRoleKey), std::string(controlPlanKey), std::string(replacementKey), std::string(planKey), std::string(hmiKey), std::string(handoff)})
            compares.push_back("mod(\"" + key + "\") = \"" + std::to_string(recordRevision(records.value(key, Json::object()))) + "\"");
        return etcd.transaction(compares, {"put " + std::string(controlPlanKey) + " " + encoded});
    };
    hooks.peer = std::move(peer); return hooks;
}
} // namespace opcbridge::redundancy
