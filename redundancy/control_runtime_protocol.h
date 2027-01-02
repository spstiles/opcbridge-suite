#pragma once
#include "control_scope.h"
namespace opcbridge::redundancy {
inline bool controlRuntimePhaseAllowed(const std::string &phase, const std::string &action) {
    if (action == "status") return true;
    if (action == "cancel") return phase == "cancelling" || phase == "cancelled";
    if (action == "resume") return phase == "applied" || phase == "completed";
    if (action == "validate") return phase == "preparing" || phase == "prepared" || phase == "committed" || phase == "applied";
    if (action == "pause") return phase == "prepared" || phase == "committed" || phase == "applied";
    if (action == "write" || action == "reload") return phase == "committed" || phase == "applied";
    return false;
}
inline Json controlRuntimeProof(const Json &plan, const std::string &member, const Json &authority, const Json &request) {
    if (plan.is_null() || (member != "peer1" && member != "peer2") || request.at("member") != member ||
        request.at("operation_id") != plan.at("operation_id") || request.at("candidate_revision") != plan.at("candidate_revision") ||
        controlRevision(plan.at("candidate")) != plan.at("candidate_revision") || request.at("authority") != authority ||
        (authority.at("member") != "peer1" && authority.at("member") != "peer2") ||
        !authority.at("revision").is_number_integer() || authority.at("revision").is_boolean() || authority.at("revision") <= 0)
        throw std::runtime_error("The control operation or active authority changed.");
    const auto action = request.at("action").get<std::string>(), phase = plan.at("phase").get<std::string>();
    if (!controlRuntimePhaseAllowed(phase, action)) throw std::runtime_error("That control runtime step is not authorized in the current phase.");
    if ((phase == "preparing" || phase == "prepared") && action != "status" && plan.at("authority") != authority)
        throw std::runtime_error("The active server changed before control commit.");
    const auto component = request.at("component").get<std::string>();
    if (!controlIncludes(plan, component)) throw std::runtime_error("This component is not part of the control operation.");
    Json configuration;
    if (component == "automation") configuration = plan.at("candidate").at("automation");
    else if (component == "flow") configuration = {{"drafts", plan.at("candidate").at("drafts")}, {"deployed", plan.at("candidate").at("deployed")}};
    else throw std::invalid_argument("Unknown control runtime component.");
    Json result{{"ok", true}, {"protocol", 1}, {"operation_id", plan.at("operation_id")}, {"candidate_revision", plan.at("candidate_revision")},
        {"member", member}, {"authority", authority}, {"phase", phase}, {"action", action}, {"component", component}, {"configuration", configuration}};
    if (plan.value("draft_only", false)) {
        if (component != "flow" || controlComponents(plan.value("components", Json::array({"automation", "flow"}))) != Json::array({"flow"})) throw std::runtime_error("Invalid draft-only control operation.");
        result["draft_only"] = true;
    }
    return result;
}
} // namespace opcbridge::redundancy
