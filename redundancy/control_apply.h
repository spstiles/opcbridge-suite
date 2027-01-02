#pragma once
#include "control_install.h"
#include "control_scope.h"

namespace opcbridge::redundancy {
struct ControlApplyHooks {
    std::function<Json()> readPlan;
    // Must atomically compare both the previous plan and confirmed role in
    // quorum before writing next. A local file write is not a commit proof.
    std::function<bool(const Json &, const Json &, const Json &)> savePlan;
    std::function<Json()> authority;
    std::function<Json(const std::string &, const std::string &, const Json &)> peer;
};
class ControlApplyCoordinator {
public:
    explicit ControlApplyCoordinator(ControlApplyHooks hooks) : hooks_(std::move(hooks)) {
        if (!hooks_.readPlan || !hooks_.savePlan || !hooks_.authority || !hooks_.peer)
            throw std::invalid_argument("Control apply requires quorum and peer adapters.");
    }
    Json begin(const std::string &operation, const Json &candidate) {
        if (!std::regex_match(operation, std::regex("[a-f0-9]{8}(-[a-f0-9]{4}){3}-[a-f0-9]{12}")))
            throw std::invalid_argument("Invalid control apply operation.");
        const auto configuration = normalizeControlConfiguration(candidate.at("configuration"));
        if (controlRevision(configuration) != candidate.at("revision")) throw std::invalid_argument("The prepared control collection changed.");
        const auto expected = candidate.at("expected_revisions");
        const auto components = controlComponents(candidate.value("components", Json::array({"automation", "flow"})));
        const bool draftOnly = candidate.value("draft_only", false);
        if (draftOnly && components != Json::array({"flow"})) throw std::invalid_argument("A draft-only operation must select only Flows.");
        const auto workspace = candidate.value("workspace_revision", Json(nullptr));
        if (!workspace.is_null() && (!workspace.is_string() || !std::regex_match(workspace.get<std::string>(), std::regex("[a-f0-9]{64}"))))
            throw std::invalid_argument("Invalid applied Workspace revision.");
        if (!expected.is_object() || expected.size() != 2) throw std::invalid_argument("Both control source revisions are required.");
        for (const std::string member : {"peer1", "peer2"})
            if (!expected.at(member).is_string() || !std::regex_match(expected.at(member).get<std::string>(), std::regex("[a-f0-9]{64}")))
                throw std::invalid_argument("Invalid control source revision.");
        const auto authority = confirmedAuthority(), previous = hooks_.readPlan();
        if (!previous.is_null() && previous.at("operation_id") == operation) {
            if (previous.at("candidate") != configuration || previous.at("expected_revisions") != expected || previous.value("workspace_revision", Json(nullptr)) != workspace || controlComponents(previous.value("components", Json::array({"automation", "flow"}))) != components || previous.value("draft_only", false) != draftOnly)
                throw std::runtime_error("That control operation already has a different collection.");
            return previous;
        }
        if (!previous.is_null() && previous.at("phase") != "completed" && previous.at("phase") != "cancelled")
            throw std::runtime_error("Finish the pending control installation before starting another.");
        Json plan{{"operation_id", operation}, {"phase", "preparing"}, {"candidate", configuration},
            {"candidate_revision", candidate.at("revision")}, {"expected_revisions", expected}, {"authority", authority}};
        plan["components"] = components;
        if (draftOnly) plan["draft_only"] = true;
        if (!workspace.is_null()) plan["workspace_revision"] = workspace;
        save(previous, plan, authority); return plan;
    }
    Json step(const std::string &operation) {
        auto plan = requirePlan(operation); const auto before = plan, authority = confirmedAuthority();
        const auto phase = plan.at("phase").get<std::string>();
        if (phase == "completed" || phase == "cancelled") return plan;
        if ((phase == "preparing" || phase == "prepared") && plan.at("authority") != authority)
            throw std::runtime_error("The active server changed before control commit. Cancel and reopen setup.");
        const auto payload = Json{{"operation_id", operation}, {"configuration", plan.at("candidate")}, {"revision", plan.at("candidate_revision")}};
        const auto call = [&](const std::string &member, const std::string &action) {
            auto request = payload; request["expected_revision"] = plan.at("expected_revisions").at(member);
            return hooks_.peer(member, action, request);
        };
        if (phase == "preparing") {
            for (const std::string member : {"peer1", "peer2"}) {
                const auto result = call(member, "prepare");
                requireReceipt(result, plan, member);
                if (result.at("phase") != "prepared") throw std::runtime_error("Both control collections must be prepared before commit.");
            }
            plan["phase"] = "prepared";
        } else if (phase == "prepared") {
            // Both runtimes must stop producing output before the durable
            // commit decision can permit any configuration file replacement.
            for (const std::string member : {"peer1", "peer2"}) {
                const auto result = call(member, "pause");
                requireReceipt(result, plan, member);
                if (result.at("phase") != "prepared" || !result.value("fenced", false)) throw std::runtime_error("Wait for both control runtimes to confirm their installation pause.");
            }
            plan["phase"] = "committed";
        } else if (phase == "committed") {
            const auto active = authority.at("member").get<std::string>();
            for (const std::string &member : {active == "peer1" ? std::string("peer2") : std::string("peer1"), active}) {
                const auto result = call(member, "install");
                requireReceipt(result, plan, member);
                if (result.at("phase") != "verified") throw std::runtime_error("Wait for both control runtimes to verify the installed collection.");
            }
            plan["phase"] = "applied";
        } else if (phase == "applied") {
            // A peer may have rebooted after verification, or one release reply
            // may have been lost. Re-establish runtime proof on both before
            // releasing either; local verification must not rely on stale RAM.
            for (const std::string member : {"peer1", "peer2"}) {
                const auto result = call(member, "install");
                requireReceipt(result, plan, member);
                if (result.at("phase") != "verified") throw std::runtime_error("Wait for both control runtimes to verify before release.");
            }
            for (const std::string member : {"peer1", "peer2"}) {
                const auto result = call(member, "release");
                requireReceipt(result, plan, member);
                if (result.at("phase") != "released") throw std::runtime_error("Control execution release has not finished.");
            }
            plan["phase"] = "completed";
        } else if (phase == "cancelling") {
            for (const std::string member : {"peer1", "peer2"}) {
                const auto result = call(member, "cancel");
                requireReceipt(result, plan, member);
                if (result.at("phase") != "cancelled") throw std::runtime_error("Control preparation cancellation has not finished.");
            }
            plan["phase"] = "cancelled";
        } else throw std::runtime_error("Unknown control apply phase.");
        save(before, plan, authority); return plan;
    }
    Json cancel(const std::string &operation) {
        auto plan = requirePlan(operation); const auto before = plan, authority = confirmedAuthority();
        if (plan.at("phase") == "cancelled" || plan.at("phase") == "cancelling") return plan;
        if (plan.at("phase") != "preparing" && plan.at("phase") != "prepared")
            throw std::runtime_error("A committed control apply must finish; it cannot be discarded.");
        plan["phase"] = "cancelling"; save(before, plan, authority); return plan;
    }
private:
    Json confirmedAuthority() const {
        const auto result = hooks_.authority();
        if (!result.is_object() || (result.at("member") != "peer1" && result.at("member") != "peer2") ||
            !result.at("revision").is_number_integer() || result.at("revision").is_boolean() || result.at("revision") <= 0)
            throw std::runtime_error("A confirmed active role is required for control apply.");
        return result;
    }
    Json requirePlan(const std::string &operation) const {
        const auto plan = hooks_.readPlan();
        if (plan.is_null() || plan.at("operation_id") != operation || controlRevision(plan.at("candidate")) != plan.at("candidate_revision"))
            throw std::runtime_error("The pending control installation changed.");
        return plan;
    }
    static void requireReceipt(const Json &result, const Json &plan, const std::string &member) {
        if (!result.is_object() || result.at("operation_id") != plan.at("operation_id") ||
            result.at("candidate_revision") != plan.at("candidate_revision") ||
            result.at("expected_revision") != plan.at("expected_revisions").at(member))
            throw std::runtime_error("A peer confirmed a different control installation.");
    }
    void save(const Json &before, const Json &next, const Json &authority) const {
        if (confirmedAuthority() != authority || !hooks_.savePlan(before, next, authority))
            throw std::runtime_error("Control apply authority changed. Retry the pending operation.");
    }
    ControlApplyHooks hooks_;
};
} // namespace opcbridge::redundancy
